// Copyright (c) 2026 ttldtor.
// SPDX-License-Identifier: BSL-1.0
#pragma once

#include "../collectors/native_family_bytes.hpp"
#include "../core/qualified_record_control.hpp"
#include <limits>
#include <mutex>
#include <utility>

namespace org::ttldtor::qdcxx::mux::detail {
/** Persistent queue quota. Its provenance is the SDK's scalar schema identity, detached from the registry.
 * One operational queue or its remaining allocation leases contributes a reference. Counters and provenance
 * are shared across reconnects. A separate operational stop gate belongs to each ContextLedger.
 */
class NativeQueueLane final : public core::detail::RecordByteState {
    std::mutex mutex_;
    std::shared_ptr<const void> provenance_;
    std::size_t provenanceBytes_ = 0;
    std::size_t contexts_ = 0;

    void releaseContext() noexcept {
        std::lock_guard lock(mutex_);

        if (--contexts_ == 0) {
            // LocalSchema's private provenance owns scalar identity metadata only.
            provenance_.reset();
            used.fetch_sub(std::exchange(provenanceBytes_, 0), std::memory_order_relaxed);
        }
    }

    public:
    explicit NativeQueueLane(std::size_t capacity) noexcept : RecordByteState(capacity) {
    }

    /** The last context returns its identity after every queue allocation holding that context is physically freed. */
    class Context {
        friend class NativeQueueLane;
        std::shared_ptr<NativeQueueLane> owner_;

        explicit Context(std::shared_ptr<NativeQueueLane> owner) noexcept : owner_(std::move(owner)) {
        }

        public:
        Context() noexcept = default;
        Context(const Context &) = delete;
        Context &operator=(const Context &) = delete;
        Context(Context &&) noexcept = default;

        Context &operator=(Context &&other) noexcept {
            Context moved(std::move(other));
            owner_.swap(moved.owner_);

            return *this;
        }

        ~Context() {
            if (owner_) {
                owner_->releaseContext();
            }
        }
    };

    struct Opening {
        Context context;
        core::detail::RecordByteReservation fixed;
    };

    /** Admit exact owner storage and the first identity in one reservation. The configured total always covers both. */
    static Opening open(const std::shared_ptr<NativeQueueLane> &owner, const core::LocalSchema &schema,
                        std::size_t fixed) {
        using namespace core::detail;
        const auto bytes = FundedSchemaFactory::identityBytes(schema);
        const auto key = FundedSchemaFactory::identityKey(schema);

        if (!bytes || !key) {
            throw RecordBlockError::WRONG_CONTEXT;
        }

        std::lock_guard lock(owner->mutex_);

        if (owner->contexts_ && (owner->provenance_.get() != key || owner->provenanceBytes_ != bytes)) {
            throw RecordBlockError::WRONG_CONTEXT;
        }

        if (bytes > owner->capacity || fixed > owner->capacity - bytes) {
            throw RecordBlockError::CAPACITY_EXCEEDED;
        }

        if (owner->contexts_ == std::numeric_limits<std::size_t>::max()) {
            throw RecordBlockError::CAPACITY_EXCEEDED;
        }

        RecordByteReservation funding(owner, fixed + (owner->contexts_ ? 0 : bytes));

        if (!owner->contexts_) {
            owner->provenance_ = FundedSchemaFactory::weakIdentity(schema).lock();

            if (owner->provenance_.get() != key) {
                throw RecordBlockError::WRONG_CONTEXT;
            }

            owner->provenanceBytes_ = bytes;
            (void)funding.transferToAllocator(bytes);
        }

        ++owner->contexts_;

        return {Context(owner), std::move(funding)};
    }
};

/** Detached lane counters, shared across operational queues and source epochs.
 * Each configured total includes one qualified counter control. The usable capacity excludes that fixed
 * request before any allocation. Consequently a normal refusal can distinguish intrinsic oversize from old debt.
 * The control remains physically allocated through its last weak reference. No reservation refers to itself.
 */
enum class NativeLaneDomain { COLLECTOR, QUEUE };

struct NativeLaneByteDomains {
    collectors::detail::NativeCollectorDomains collector;
    std::shared_ptr<NativeQueueLane> queue;
    std::size_t controlBytes;
    std::size_t queueControlBytes;

    struct Usage {
        std::size_t capacity;
        std::size_t used;
        std::size_t peak;
    };

    /** Persistent quota statistics include the domain's own fixed control across every source generation. */
    [[nodiscard]] Usage usage(const core::detail::RecordByteState &domain) const noexcept {
        const auto fixed = &domain == queue.get() ? queueControlBytes : controlBytes;

        return {fixed + domain.capacity, fixed + domain.used.load(std::memory_order_relaxed),
                fixed + domain.peak.load(std::memory_order_relaxed)};
    }

    /** Validate the complete four-control bootstrap, including the resident identity book, before any allocation. */
    [[nodiscard]] static std::expected<NativeLaneByteDomains, core::detail::RecordBlockError>
    create(std::size_t indexTotal, std::size_t residentTotal, std::size_t payloadTotal, std::size_t queueTotal,
           NativeLaneDomain *refusedDomain = nullptr) {
        using namespace core::detail;
        constexpr auto control = qualifiedRecordControlBytes<RecordByteState>();
        constexpr auto queueControl = qualifiedRecordControlBytes<NativeQueueLane>();
        const auto book = collectors::detail::nativeFrameBookBytes();

        if (refusedDomain)
            *refusedDomain = NativeLaneDomain::COLLECTOR;

        if (!control || !queueControl || !book) {
            return std::unexpected(RecordBlockError::WRONG_CONTEXT);
        }

        if (indexTotal < *control || residentTotal < *control || payloadTotal < *control ||
            *book > residentTotal - *control) {
            return std::unexpected(RecordBlockError::CAPACITY_EXCEEDED);
        }

        if (queueTotal < *queueControl) {
            if (refusedDomain)
                *refusedDomain = NativeLaneDomain::QUEUE;

            return std::unexpected(RecordBlockError::CAPACITY_EXCEEDED);
        }

        try {
            RecordByteBudget index(indexTotal - *control);
            RecordByteBudget resident(residentTotal - *control);
            RecordByteBudget payload(payloadTotal - *control);

            if (refusedDomain)
                *refusedDomain = NativeLaneDomain::QUEUE;

            auto queue = std::allocate_shared<NativeQueueLane>(RecordBlockAllocator<NativeQueueLane>{},
                                                               queueTotal - *queueControl);

            if (refusedDomain)
                *refusedDomain = NativeLaneDomain::COLLECTOR;

            auto scopes =
                collectors::detail::makeNativeCollectorDomains(index.state(), resident.state(), payload.state());

            return NativeLaneByteDomains{std::move(scopes), std::move(queue), *control, *queueControl};
        } catch (RecordBlockError error) {
            return std::unexpected(error);
        } catch (const std::bad_alloc &) {
            return std::unexpected(RecordBlockError::ALLOCATION_FAILURE);
        }
    }
};

/** The three queue quotas of one logical registration. A lane holds only its actual allocations.
 * This owner contains no port, callback, worker, session or stop state. Its allocating lane remains
 * charged for its control block until the last weak reference disappears.
 */
struct NativeConsumerBytes {
    using State = core::detail::RecordByteState;
    using Error = core::detail::RecordBlockError;
    using Owner = std::shared_ptr<NativeConsumerBytes>;
    State metadata;
    State records;
    State batches;
    const State *controlLane; ///< Identity only; the allocating control retains this lane through deallocation.

    /** Construct pure quotas after the allocating control was admitted.
     * @param metadataBytes Usable metadata bytes after subtracting the control request.
     * @param recordBytes Independent retained-record byte quota.
     * @param batchBytes Independent composite-batch byte quota.
     * @param payingLane Borrowed identity retained by this object's allocating control through deallocation.
     */
    NativeConsumerBytes(std::size_t metadataBytes, std::size_t recordBytes, std::size_t batchBytes,
                        const State *payingLane) noexcept
        : metadata(metadataBytes), records(recordBytes), batches(batchBytes), controlLane(payingLane) {
    }

    /** The caller names the lane paying the one shared control, even when only sibling lanes retain the owner. */
    [[nodiscard]] static std::expected<Owner, Error> create(const std::shared_ptr<State> &controlLane,
                                                            std::size_t metadataTotal, std::size_t records,
                                                            std::size_t batches) {
        using namespace core::detail;
        constexpr auto fee = qualifiedRecordControlBytes<NativeConsumerBytes>();

        if (!fee || !controlLane) {
            return std::unexpected(Error::WRONG_CONTEXT);
        }

        if (*fee > metadataTotal) {
            return std::unexpected(Error::CAPACITY_EXCEEDED);
        }

        try {
            return std::allocate_shared<NativeConsumerBytes>(RecordBlockAllocator<NativeConsumerBytes>{controlLane},
                                                             metadataTotal - *fee, records, batches, controlLane.get());
        } catch (Error error) {
            return std::unexpected(error);
        } catch (const std::bad_alloc &) {
            return std::unexpected(Error::ALLOCATION_FAILURE);
        }
    }
};

/** A real request owns both credits until its storage has been freed. Consecutive admissions roll back together. */
struct NativeBytePair {
    using Loan = core::detail::RecordByteReservation;
    Loan consumer;
    Loan lane;

    [[nodiscard]] static NativeBytePair reserve(const std::shared_ptr<NativeConsumerBytes> &owner,
                                                core::detail::RecordByteState &metric,
                                                const std::shared_ptr<core::detail::RecordByteState> &lane,
                                                std::size_t bytes) {
        return {Loan({owner, &metric}, bytes), Loan(lane, bytes)};
    }

    /** Split a known prepaid fixed request. Both balances always have the same size. */
    [[nodiscard]] NativeBytePair split(std::size_t bytes) {
        if (bytes > consumer.size() || bytes > lane.size()) {
            throw core::detail::RecordBlockError::INVALID_RANGE;
        }

        return {std::move(*consumer.split(bytes)), std::move(*lane.split(bytes))};
    }

    /** Subsequent raw deallocation performs the refund; this pair no longer owns any credit. */
    void handToAllocator() noexcept {
        if (consumer.size()) {
            (void)consumer.transferToAllocator(consumer.size());
            (void)lane.transferToAllocator(lane.size());
        }
    }
};

} // namespace org::ttldtor::qdcxx::mux::detail
