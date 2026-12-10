// Copyright (c) 2026 ttldtor.
// SPDX-License-Identifier: BSL-1.0
#include "callback_execution.hpp"
#include "../core/delivery_statistics.hpp"
#include "../core/qualified_record_control.hpp"
#include "../mux/queue_schedule.hpp"
#include "feed_internal.hpp"
#include "subscription_observer.hpp"
#include <algorithm>
#include <utility>

namespace org::ttldtor::qdcxx::api {
CallbackTask::CallbackTask(std::shared_ptr<detail::CallbackSlotPool> pool, std::size_t index,
                           std::uint64_t generation) noexcept
    : pool_(std::move(pool)), index_(index), generation_(generation) {
}

CallbackTask::CallbackTask(CallbackTask &&other) noexcept
    : pool_(std::move(other.pool_)), index_(other.index_), generation_(other.generation_) {
}

CallbackTask &CallbackTask::operator=(CallbackTask &&other) noexcept {
    if (this != &other) {
        if (pool_)
            pool_->abandon(index_, generation_);

        pool_ = std::move(other.pool_);
        index_ = other.index_;
        generation_ = other.generation_;
    }

    return *this;
}

CallbackTask::~CallbackTask() {
    if (pool_)
        pool_->abandon(index_, generation_);
}

CallbackTaskRunResult CallbackTask::run() const noexcept {
    return pool_ ? pool_->run(index_, generation_) : CallbackTaskRunResult::CANCELLED;
}

namespace detail {
namespace {
struct PostingContext {
    CallbackSlotPool *pool;
    std::size_t index;
    bool nested;
    SubscriptionCallbackBarrier source;
    PostingContext *previous;
};

thread_local PostingContext *postingContext = nullptr;

/** Allocate the shared identity control and the slot array against the same parent.
 * The slot array ends with the last strong pool reference. The control can survive in a weak observer.
 */
template <class T> struct PoolAllocator {
    using value_type = T;
    std::shared_ptr<RuntimeCallbackBytes> parent;

    explicit PoolAllocator(std::shared_ptr<RuntimeCallbackBytes> value) noexcept : parent(std::move(value)) {
    }

    template <class U> PoolAllocator(const PoolAllocator<U> &other) noexcept : parent(other.parent) {
    }

    void reserve(std::size_t bytes) {
        const auto admission = parent->tryReserve(bytes);

        if (!admission)
            throw admission.error();

        parent->fixedBytes.fetch_add(bytes, std::memory_order_relaxed);
    }

    void refund(std::size_t bytes) noexcept {
        parent->fixedBytes.fetch_sub(bytes, std::memory_order_relaxed);
        parent->used.fetch_sub(bytes, std::memory_order_relaxed);
    }

    [[nodiscard]] std::size_t controlBytes(std::size_t count) const {
        if (count > SIZE_MAX / sizeof(T))
            throw std::bad_alloc{};

        return std::max(CallbackSlotPool::storageBytes(0), count * sizeof(T));
    }

    [[nodiscard]] std::size_t slotBytes() const {
        return CallbackSlotPool::storageBytes(parent->slots) - CallbackSlotPool::storageBytes(0);
    }

    T *allocate(std::size_t count) {
        const auto bytes = controlBytes(count);

        if (!parent)
            throw core::detail::RecordAllocationMeasurement{bytes};

        if (bytes > parent->capacity || slotBytes() > parent->capacity - bytes)
            throw core::detail::RecordBlockError::CAPACITY_EXCEEDED;

        reserve(bytes);
        try {
            return std::allocator<T>{}.allocate(count);
        } catch (...) {
            refund(bytes);
            throw;
        }
    }

    void deallocate(T *storage, std::size_t count) noexcept {
        std::allocator<T>{}.deallocate(storage, count);
        refund(controlBytes(count));
    }

    template <class... Args> void construct(CallbackSlotPool *pool, Args &&...args) {
        const auto bytes = slotBytes();
        reserve(bytes);
        try {
            std::construct_at(pool, std::forward<Args>(args)...);
        } catch (...) {
            refund(bytes);
            throw;
        }
    }

    void destroy(CallbackSlotPool *pool) noexcept {
        std::destroy_at(pool);
        refund(slotBytes());
    }

    template <class U> bool operator==(const PoolAllocator<U> &other) const noexcept {
        return parent == other.parent;
    }
};

/** The aliasing child handle owns both its parent grant and these detached counters. */
struct CallbackGrant {
    core::detail::RecordByteReservation parent;
    core::detail::RecordByteState packets;

    CallbackGrant(core::detail::RecordByteReservation reservation, std::size_t bytes) noexcept
        : parent(std::move(reservation)), packets(bytes) {
    }
};

/** Only generic generations carry a directory for detached retained packets. */
struct RetainedGrant : CallbackGrant {
    mux::detail::RetainedRegistry registry;
    using CallbackGrant::CallbackGrant;
};

std::size_t grantCharge(std::size_t payload) {
    constexpr auto qualified = core::detail::qualifiedRecordControlBytes<CallbackGrant>();

    if constexpr (qualified.has_value())
        return core::detail::recordByteSum(*qualified, payload);
    else
        return core::detail::recordByteSum(
            core::detail::recordControlBytes<CallbackGrant>(core::detail::RecordByteReservation{}, payload), payload);
}
} // namespace

std::expected<std::shared_ptr<core::detail::RecordByteState>, core::detail::RecordBlockError>
grantCallbackBytes(const std::shared_ptr<core::detail::RecordByteState> &parent, std::size_t bytes,
                   std::size_t fixedBytes) {
    using namespace core::detail;

    if (!parent || bytes == 0)
        return std::unexpected(RecordBlockError::INVALID_RANGE);

    try {
        const auto total = grantCharge(bytes);

        if (fixedBytes > parent->capacity || total > parent->capacity - fixedBytes)
            return std::unexpected(RecordBlockError::CAPACITY_EXCEEDED);

        const auto reserved = parent->tryReserve(total);

        if (!reserved)
            return std::unexpected(reserved.error());

        auto payload = RecordByteReservation::adopt(parent, bytes);
        auto grant = std::allocate_shared<CallbackGrant>(RecordBlockAllocator<CallbackGrant>{parent, false, true},
                                                         std::move(payload), bytes);
        auto *packets = &grant->packets;

        return std::shared_ptr<RecordByteState>{std::move(grant), packets};
    } catch (RecordBlockError error) {
        return std::unexpected(error);
    } catch (const std::bad_alloc &) {
        return std::unexpected(RecordBlockError::ALLOCATION_FAILURE);
    }
}

std::expected<core::detail::RecordByteReservation, core::detail::RecordBlockError>
reserveCallbackPacket(const std::shared_ptr<core::detail::RecordByteState> &grant, std::size_t bytes) noexcept {
    using namespace core::detail;

    if (!grant || bytes == 0)
        return std::unexpected(RecordBlockError::INVALID_RANGE);

    const auto reserved = grant->tryReserve(bytes);

    if (!reserved)
        return std::unexpected(reserved.error());

    return RecordByteReservation::adopt(grant, bytes);
}

void refuseRegistrationBytes(ReceivingResourceDomain domain, core::detail::RecordBlockError error) {
    using enum core::detail::RecordBlockError;
    const auto stage = domain == ReceivingResourceDomain::CALLBACK_DELIVERY ? "receiving-byte-callback-grant"
                       : domain == ReceivingResourceDomain::INPUT           ? "receiving-byte-input"
                       : domain == ReceivingResourceDomain::CONSUMER_QUEUE  ? "receiving-byte-consumer-queue"
                       : domain == ReceivingResourceDomain::OUTPUT          ? "receiving-byte-output"
                                                                            : "receiving-byte-retained-grant";

    if (error == ALLOCATION_FAILURE)
        throw Error({ErrorCode::ALLOCATION_FAILURE, stage});

    if (error == INVALID_RANGE)
        throw Error({ErrorCode::INVALID_ARGUMENT, stage});

    const auto cause = error == WOULD_BLOCK ? ReceivingResourceCause::OCCUPIED : ReceivingResourceCause::OVERSIZED;
    throw Error({ErrorCode::RESOURCE_LIMIT, stage, 0, 0, ReceivingResourceRefusal{domain, cause}});
}

client::detail::ReceiverGrants grantReceiverGeneration(const std::shared_ptr<core::detail::RecordByteState> &callback,
                                                       const std::shared_ptr<core::detail::RecordByteState> &retained,
                                                       const ReceivingConsumerBytes &limits, bool exposesRetention,
                                                       std::size_t fixedCallbackBytes) {
    constexpr auto retainedControl = core::detail::qualifiedRecordControlBytes<RetainedGrant>();

    if (exposesRetention && !retainedControl)
        refuseRegistrationBytes(ReceivingResourceDomain::RETAINED, core::detail::RecordBlockError::INVALID_RANGE);

    client::detail::ReceiverGrants result;
    auto grant = grantCallbackBytes(callback, limits.callbackBytes, fixedCallbackBytes);

    if (!grant)
        refuseRegistrationBytes(ReceivingResourceDomain::CALLBACK_DELIVERY, grant.error());

    result.callback = std::move(*grant);

    if (exposesRetention) {
        using namespace core::detail;

        if (!retained || !limits.retainedBytes)
            refuseRegistrationBytes(ReceivingResourceDomain::RETAINED, RecordBlockError::INVALID_RANGE);

        try {
            const auto bytes = recordByteSum(limits.retainedBytes, *retainedControl);
            RecordByteReservation reservation(retained, bytes);
            auto provider = reservation.transferToAllocator(*retainedControl);
            auto owner =
                std::allocate_shared<RetainedGrant>(RecordBlockAllocator<RetainedGrant>{*provider, false, true},
                                                    std::move(reservation), limits.retainedBytes);
            result.retained = {owner, &owner->packets};
            owner->registry.child = result.retained;
            result.retentionRegistry = {owner, &owner->registry};
        } catch (RecordBlockError error) {
            refuseRegistrationBytes(ReceivingResourceDomain::RETAINED, error);
        } catch (const std::bad_alloc &) {
            refuseRegistrationBytes(ReceivingResourceDomain::RETAINED, RecordBlockError::ALLOCATION_FAILURE);
        }
    }

    return result;
}

std::size_t CallbackSlotPool::storageBytes(std::size_t slots) {
    constexpr auto controlAllowance = 4 * sizeof(void *);

    if (slots > (std::numeric_limits<std::size_t>::max() - sizeof(CallbackSlotPool) - controlAllowance) / sizeof(Slot))
        throw Error({ErrorCode::RESOURCE_LIMIT, "callback-pool-bytes"});

    return sizeof(CallbackSlotPool) + controlAllowance + slots * sizeof(Slot);
}

CallbackRetirementSnapshot callbackRetirementSnapshot(const SubscriptionPort &port) noexcept {
    std::lock_guard lock(port.mutex);

    return callbackRetirementSnapshotLocked(port);
}

CallbackRetirementSnapshot callbackRetirementSnapshotLocked(const SubscriptionPort &port) noexcept {
    auto result = port.callbackPool ? port.callbackPool->snapshot(port.callbackSlot) : CallbackRetirementSnapshot{};
    // Queue selection precedes adapter entry. Its actual in-flight gauge closes that admission window,
    // including an obsolete/listener-free offer that is immediately discarded by the adapter.
    result.quiescent =
        result.quiescent && !port.callbackSynchronousExecuting && port.statistics->snapshot().inFlightEvents == 0;
    result.retirementRevision = result.retirementRevision > UINT64_MAX - port.callbackSynchronousRetirementRevision
                                    ? UINT64_MAX
                                    : result.retirementRevision + port.callbackSynchronousRetirementRevision;

    return result;
}

CallbackSlotPool::CallbackSlotPool(std::size_t slots, std::size_t reservations)
    : CallbackSlotPool(std::make_shared<RuntimeCallbackBytes>(SIZE_MAX, slots, reservations)) {
}

CallbackSlotPool::CallbackSlotPool(std::shared_ptr<RuntimeCallbackBytes> capacity)
    : slots_(capacity->slots), capacity_(std::move(capacity)) {
}

std::shared_ptr<CallbackSlotPool> CallbackSlotPool::create(const std::shared_ptr<RuntimeCallbackBytes> &capacity,
                                                           std::span<SubscriptionPort *const> targets) {
    if (!targets.empty()) {
        // A null measuring allocator throws before allocating storage or constructing the pool.
        static const auto controlBytes = []() -> std::size_t {
            try {
                (void)std::allocate_shared<CallbackSlotPool>(PoolAllocator<CallbackSlotPool>{nullptr},
                                                             std::shared_ptr<RuntimeCallbackBytes>{});
            } catch (const core::detail::RecordAllocationMeasurement &request) {
                return request.bytes;
            }
            throw std::bad_alloc{};
        }();
        auto required = core::detail::recordByteSum(controlBytes, storageBytes(capacity->slots) - storageBytes(0));

        for (const auto *target : targets) {
            const auto &child = target->receivingGrants.callback;
            required = core::detail::recordByteSum(required, child ? grantCharge(child->capacity) : PACKET_BYTES);
        }

        if (required > capacity->capacity)
            throw core::detail::RecordBlockError::CAPACITY_EXCEEDED;
    }

    return std::allocate_shared<CallbackSlotPool>(PoolAllocator<CallbackSlotPool>{capacity}, capacity);
}

std::size_t CallbackSlotPool::assign() {
    std::lock_guard lock(mutex_);

    for (std::size_t i = 0; i < slots_.size(); ++i) {
        if (!slots_[i].assigned && !slots_[i].retiring && !slots_[i].packet && !slots_[i].preparing) {
            slots_[i].assigned = true;
            slots_[i].release = false;

            return i;
        }
    }

    throw Error({ErrorCode::RESOURCE_LIMIT, "callback-slots"});
}

bool CallbackSlotPool::reserved(std::size_t index) const noexcept {
    std::lock_guard lock(mutex_);

    return slots_[index].reserved;
}

void CallbackSlotPool::reserve(std::size_t index, bool desired) {
    std::lock_guard lock(mutex_);
    auto &slot = slots_[index];

    if (desired && !slot.reserved) {
        if (capacity_->assignedPolicies == capacity_->maximumPolicies || !capacity_->tryReserve(PACKET_BYTES))
            throw Error({ErrorCode::RESOURCE_LIMIT, "callback-packet-budget"});

        ++capacity_->assignedPolicies;
        slot.legacyPacket = true;
        slot.reserved = true;
    }

    slot.desired = desired;

    if (!desired && slot.reserved && !slot.packet && !slot.retiring && !slot.preparing) {
        unreserve(slot);
    }
}

void CallbackSlotPool::unreserve(Slot &slot) noexcept {
    --capacity_->assignedPolicies;

    if (slot.legacyPacket)
        capacity_->used.fetch_sub(PACKET_BYTES, std::memory_order_relaxed);

    slot.legacyPacket = slot.reserved = false;
}

void CallbackSlotPool::applyPolicy(std::span<SubscriptionPort *const> ports, bool desired) {
    std::lock_guard lock(mutex_);
    const auto self = shared_from_this();
    std::size_t identities = 0, policies = 0, legacy = 0;

    if (desired) {
        for (const auto *port : ports) {
            if (!port->callbackPool)
                ++identities;

            if (!port->callbackPool || !slots_[port->callbackSlot].reserved) {
                ++policies;

                if (!port->receivingGrants.callback)
                    ++legacy;
            }
        }

        if (policies > capacity_->maximumPolicies - capacity_->assignedPolicies)
            throw Error({ErrorCode::RESOURCE_LIMIT, "callback-packet-budget"});

        const auto free = [](const Slot &slot) {
            return !slot.assigned && !slot.retiring && !slot.preparing && !slot.packet;
        };

        if (identities && identities > static_cast<std::size_t>(std::ranges::count_if(slots_, free)))
            throw Error({ErrorCode::RESOURCE_LIMIT, "callback-slots"});

        if (legacy > SIZE_MAX / PACKET_BYTES || (legacy && !capacity_->tryReserve(legacy * PACKET_BYTES)))
            throw Error({ErrorCode::RESOURCE_LIMIT, "callback-packet-budget"});
    }

    // All admissions succeeded. Only existing storage and nonthrowing identity references change below.
    auto next = slots_.begin();

    for (auto *port : ports) {
        if (!port->callbackPool) {
            if (!desired)
                continue;

            while (next->assigned || next->retiring || next->preparing || next->packet)
                ++next;

            next->assigned = true;
            next->release = false;
            port->callbackSlot = static_cast<std::size_t>(next - slots_.begin());
            port->callbackPool = self;
            ++next;
        }

        auto &slot = slots_[port->callbackSlot];

        if (desired && !slot.reserved) {
            slot.reserved = true;
            slot.legacyPacket = !port->receivingGrants.callback;
            ++capacity_->assignedPolicies;
        }

        slot.desired = desired;

        if (!desired && slot.reserved && !slot.packet && !slot.preparing && !slot.retiring)
            unreserve(slot);
    }
}

void CallbackSlotPool::release(std::size_t index) noexcept {
    std::lock_guard lock(mutex_);
    auto &slot = slots_[index];
    slot.desired = false;
    slot.release = true;

    if (!slot.packet && !slot.retiring && !slot.preparing) {
        if (slot.reserved)
            unreserve(slot);

        slot.assigned = false;
    }
}

void CallbackSlotPool::begin(std::size_t index, CallbackPacketLease lease) {
    std::lock_guard lock(mutex_);
    auto &slot = slots_[index];

    if (!slot.reserved || slot.packet || slot.preparing || slot.retiring || slot.generation == UINT64_MAX ||
        slot.retirementRevision == UINT64_MAX)
        throw Error({ErrorCode::RESOURCE_LIMIT, "callback-slot-admission"});

    arm(slot, std::move(lease));
}

CallbackSlotCommitResult CallbackSlotPool::beginPreOffer(std::size_t index, CallbackPacketLease &lease,
                                                         mux::detail::QueuePreOfferCommit &token) noexcept {
    std::lock_guard lock(mutex_);
    auto &slot = slots_[index];

    if (slot.packet || slot.preparing || slot.retiring) {
        return CallbackSlotCommitResult::OCCUPIED;
    }

    if (!slot.assigned || !slot.reserved || slot.release) {
        return CallbackSlotCommitResult::INACTIVE;
    }

    if (slot.generation == UINT64_MAX || slot.retirementRevision == UINT64_MAX) {
        return CallbackSlotCommitResult::EXHAUSTED;
    }

    if (!lease.domain || !lease.endpoint) {
        return CallbackSlotCommitResult::INVALID_LEASE;
    }

    if (!token.consume()) {
        return CallbackSlotCommitResult::TOKEN_REFUSED;
    }

    arm(slot, std::move(lease));

    return CallbackSlotCommitResult::ARMED;
}

void CallbackSlotPool::arm(Slot &slot, CallbackPacketLease &&lease) noexcept {
    // A reusable slot has no owning captures. Moves cannot retire application state under this lock.
    ++slot.generation;
    slot.preparing = true;
    slot.finished = slot.started = slot.claimed = slot.running = slot.posting = false;
    slot.diagnostic = {};
    slot.lease = std::move(lease);
    slot.lease.endpoint->outstanding.fetch_add(1, std::memory_order_acq_rel);
}

void CallbackSlotPool::abortPreparation(std::size_t index) noexcept {
    std::uint64_t generation;
    {
        std::lock_guard lock(mutex_);
        auto &slot = slots_[index];

        if (!slot.preparing || slot.packet) {
            return;
        }

        generation = slot.generation;
        slot.finished = true;
        // Keep the preparation occupied until retire atomically takes ownership of its lease.
    }
    retire(index, generation, RetirementMode::ABORTED_PREPARATION);
}

void CallbackSlotPool::submit(std::size_t index, std::unique_ptr<CallbackInvocation> packet) {
    submitImpl(index, std::move(packet), false);
}

void CallbackSlotPool::submitPrepared(std::size_t index, std::unique_ptr<CallbackInvocation> packet) {
    submitImpl(index, std::move(packet), true);
}

void CallbackSlotPool::submitImpl(std::size_t index, std::unique_ptr<CallbackInvocation> packet, bool prepared) {
    std::uint64_t generation;
    CallbackInvocation *invocation;
    std::shared_ptr<SubscriptionChangeDomain> domain;
    {
        std::lock_guard lock(mutex_);
        auto &slot = slots_[index];
        generation = slot.generation;
        slot.packet = std::move(packet);
        // Cancellation can win during projection/allocation, but cannot destroy a preparing caller's storage.
        slot.posting = true;
        invocation = slot.packet.get();
        domain = slot.lease.domain;
    }
    Diagnostic preparation;

    if (!prepared) {
        try {
            invocation->prepare();
        } catch (const Error &error) {
            preparation = error.diagnostic();
        } catch (const std::bad_alloc &) {
            preparation = {ErrorCode::ALLOCATION_FAILURE, "callback-prepare"};
        } catch (...) {
            preparation = {ErrorCode::RESOURCE_LIMIT, "callback-prepare"};
        }
    }

    {
        std::lock_guard lock(mutex_);
        auto &slot = slots_[index];
        slot.preparing = false;

        if (preparation.code != ErrorCode::NONE) {
            slot.diagnostic = preparation;
            slot.finished = true;
        }

        if (slot.finished) {
            slot.posting = false;
            invocation = nullptr;
        }
    }

    if (!invocation) {
        retire(index, generation);

        return;
    }

    // A posting lease prevents inline/concurrent completion from retiring the selected policy early.
    CallbackPostResult result = CallbackPostResult::REJECTED;
    bool threw = false;
    PostingContext posting{this, index, subscriptionObserverCallbackActive(), currentSubscriptionCallbackBarrier(),
                           postingContext};
    postingContext = &posting;
    try {
        SubscriptionDataCallbackScope scope(domain, shared_from_this(), index, generation);
        result = invocation->post(CallbackTask(shared_from_this(), index, generation));
    } catch (...) {
        threw = true;
    }
    postingContext = posting.previous;
    {
        std::lock_guard lock(mutex_);
        auto &slot = slots_[index];

        if (threw || result == CallbackPostResult::REJECTED) {
            slot.diagnostic = {slot.started ? ErrorCode::EXECUTOR_CONTRACT
                               : threw      ? ErrorCode::EXECUTOR_FAILURE
                                            : ErrorCode::EXECUTOR_REJECTED,
                               "callback-post"};

            if (!slot.running)
                slot.finished = true;
        }

        slot.posting = false;
    }
    retire(index, generation);
}

void CallbackSlotPool::cancel(std::size_t index, Diagnostic reason) noexcept {
    std::uint64_t generation;
    {
        std::lock_guard lock(mutex_);
        auto &slot = slots_[index];

        if ((!slot.packet && !slot.preparing) || slot.running || slot.finished)
            return;

        slot.diagnostic = reason;
        slot.finished = true;
        slot.claimed = true;
        generation = slot.generation;
    }
    retire(index, generation);
}

void CallbackSlotPool::abandon(std::size_t index, std::uint64_t generation) noexcept {
    {
        std::lock_guard lock(mutex_);
        auto &slot = slots_[index];

        if (slot.generation != generation || !slot.packet || slot.claimed || slot.finished)
            return;

        slot.diagnostic = {ErrorCode::EXECUTOR_DROPPED, "callback-task-drop"};
        slot.finished = true;
    }
    retire(index, generation);
}

CallbackTaskRunResult CallbackSlotPool::run(std::size_t index, std::uint64_t generation) noexcept {
    return execute(index, generation, false);
}

CallbackTaskRunResult CallbackSlotPool::resume(std::size_t index, std::uint64_t generation) noexcept {
    return execute(index, generation, true);
}

CallbackTaskRunResult CallbackSlotPool::execute(std::size_t index, std::uint64_t generation, bool deferred) noexcept {
    CallbackInvocation *invocation;
    std::shared_ptr<SubscriptionChangeDomain> domain;
    {
        std::lock_guard lock(mutex_);
        auto &slot = slots_[index];

        if (slot.generation != generation || !slot.packet || slot.finished || slot.running ||
            (slot.claimed && !deferred))
            return CallbackTaskRunResult::CANCELLED;

        slot.claimed = true;

        if (!deferred && subscriptionObserverCallbackActive() &&
            !(postingContext && postingContext->pool == this && postingContext->index == index &&
              !postingContext->nested)) {
            // No pool lock is taken by the pure observer-active query.
            invocation = nullptr;
        } else {
            slot.running = true;
            slot.started = true;
            invocation = slot.packet.get();
            domain = slot.lease.domain;
        }
    }

    if (!invocation) {
        try {
            const auto *source = postingContext && postingContext->pool == this && postingContext->index == index &&
                                         postingContext->nested
                                     ? &postingContext->source
                                     : nullptr;
            deferCallbackTask(shared_from_this(), index, generation, source);

            return CallbackTaskRunResult::DEFERRED;
        } catch (const Error &error) {
            cancel(index, error.diagnostic());
        } catch (...) {
            cancel(index, {ErrorCode::ALLOCATION_FAILURE, "callback-defer"});
        }

        return CallbackTaskRunResult::CANCELLED;
    }

    {
        SubscriptionDataCallbackScope scope(std::move(domain), shared_from_this(), index, generation);
        invocation->execute();
    }
    {
        std::lock_guard lock(mutex_);
        auto &slot = slots_[index];
        slot.running = false;
        slot.finished = true;
    }
    retire(index, generation);

    return CallbackTaskRunResult::COMPLETED;
}

void CallbackSlotPool::retire(std::size_t index, std::uint64_t generation, RetirementMode mode) noexcept {
    std::unique_ptr<CallbackInvocation> packet;
    CallbackPacketLease lease;
    Diagnostic diagnostic;
    {
        std::lock_guard lock(mutex_);
        auto &slot = slots_[index];

        if (slot.generation != generation || !slot.lease.domain || (!slot.packet && !slot.finished) || !slot.finished ||
            slot.posting || slot.running || slot.retiring)
            return;

        if (mode == RetirementMode::ABORTED_PREPARATION) {
            if (!slot.preparing || slot.packet) {
                return;
            }

            slot.preparing = false;
        } else if (slot.preparing) {
            return;
        }

        slot.retiring = true;
        packet = std::move(slot.packet);
        lease = std::move(slot.lease);
        diagnostic = slot.diagnostic;
    }
    {
        SubscriptionDataCallbackScope scope(lease.domain, shared_from_this(), index, generation);

        if (packet)
            packet->finish(diagnostic);

        packet.reset();         // Final user captures and policy destructors run under the same after-return barrier.
        lease.packetBytes = {}; // Refund the selected packet before allowing this generation to retire.
        std::lock_guard lock(mutex_);
        auto &slot = slots_[index];
        ++slot.retirementRevision;
        slot.retiring = false;
        // Registry replacement/terminal publication must first obtain this same quiescence lock.
        // Release the borrowed embedded fence here, before allowing its endpoint owner to retire.
        lease.endpoint->outstanding.fetch_sub(1, std::memory_order_acq_rel);

        if (!slot.desired && slot.reserved) {
            unreserve(slot);
        }

        if (slot.release)
            slot.assigned = false;
    }

    if (auto control = lease.control.lock()) {
        {
            std::lock_guard lock(control->mutex);
            ++control->wakeSequence;
        }
        control->condition.notify_one();
    }
}

bool CallbackSlotPool::outstanding(std::size_t index, std::uint64_t generation) const noexcept {
    std::lock_guard lock(mutex_);
    const auto &slot = slots_[index];

    return slot.generation == generation && (slot.preparing || slot.packet || slot.retiring);
}

CallbackRetirementSnapshot CallbackSlotPool::snapshot(std::size_t index) const noexcept {
    std::lock_guard lock(mutex_);
    const auto &slot = slots_[index];

    return {!slot.packet && !slot.retiring && !slot.preparing, slot.retirementRevision};
}
} // namespace detail
} // namespace org::ttldtor::qdcxx::api
