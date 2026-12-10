// Copyright (c) 2026 ttldtor.
// SPDX-License-Identifier: BSL-1.0
#pragma once
#include "../client/receiver_grants.hpp"
#include "../transport/callback_retirement.hpp"
#include "qd/api/feed.hpp"
#include "qd/core/delivery_projection.hpp"
#include <limits>
#include <mutex>

namespace org::ttldtor::qdcxx::mux::detail {
class QueuePreOfferCommit;
} // namespace org::ttldtor::qdcxx::mux::detail

namespace org::ttldtor::qdcxx::api::detail {
struct SubscriptionChangeDomain;
struct RuntimeControl;
struct SubscriptionPort;

/** One callback ceiling for fixed identity storage, legacy packet allowances and byte-generation grants.
 * Only the pool lock accesses assignedPolicies; the underlying byte domain is safe for detached release.
 */
struct RuntimeCallbackBytes : core::detail::RecordByteState {
    const std::size_t slots;
    const std::size_t maximumPolicies;
    std::size_t assignedPolicies = 0;
    std::atomic<std::size_t> fixedBytes{0}; ///< Irreducible fixed pool footprint while its shared control is live.

    RuntimeCallbackBytes(std::size_t bytes, std::size_t identities, std::size_t policies) noexcept
        : RecordByteState(bytes), slots(identities), maximumPolicies(policies) {
    }
};

/** Apply one atomic executor change. Caller holds the policy gate and every affected port lock. */
void applyCallbackPolicies(RuntimeControl &control, std::span<SubscriptionPort *const> targets, bool custom,
                           bool bytePolicy);

/** Prepay both applicable children before publishing a logical consumer. */
[[nodiscard]] client::detail::ReceiverGrants
grantReceiverGeneration(const std::shared_ptr<core::detail::RecordByteState> &callback,
                        const std::shared_ptr<core::detail::RecordByteState> &retained,
                        const ReceivingConsumerBytes &limits, bool exposesRetention,
                        std::size_t fixedCallbackBytes = 0);
[[noreturn]] void refuseRegistrationBytes(ReceivingResourceDomain domain, core::detail::RecordBlockError error);

/** Reserve one detached per-consumer callback bank and its actual shared-control allocation together.
 * The returned state owns the grant without retaining any runtime, callable or subscription.
 */
[[nodiscard]] std::expected<std::shared_ptr<core::detail::RecordByteState>, core::detail::RecordBlockError>
grantCallbackBytes(const std::shared_ptr<core::detail::RecordByteState> &parent, std::size_t bytes,
                   std::size_t fixedBytes = 0);

/** Acquire the complete measured packet before any projection, allocation, queue acknowledgement or host post. */
[[nodiscard]] std::expected<core::detail::RecordByteReservation, core::detail::RecordBlockError>
reserveCallbackPacket(const std::shared_ptr<core::detail::RecordByteState> &grant, std::size_t bytes) noexcept;

/** Pure packet lifetime outside host task identity; all application references retire outside locks. */
class CallbackInvocation {
    public:
    virtual ~CallbackInvocation() = default;
    virtual void prepare() = 0;
    virtual CallbackPostResult post(CallbackTask task) = 0;
    virtual void execute() noexcept = 0;
    virtual void finish(Diagnostic diagnostic) noexcept = 0;
};

/** Passive coherent completion cut, consumed by qualified history publication. */
struct CallbackRetirementSnapshot {
    bool quiescent = true;
    std::uint64_t retirementRevision = 0;
};

/** Passive completion fence, without native progress or waiting. */
[[nodiscard]] CallbackRetirementSnapshot callbackRetirementSnapshot(const SubscriptionPort &port) noexcept;
/** Same coherent cut while caller already holds the subscription mutex (endpoint-before-sub order). */
[[nodiscard]] CallbackRetirementSnapshot callbackRetirementSnapshotLocked(const SubscriptionPort &port) noexcept;

/** All cross-thread packet leases, detached from any native progress owner. */
struct CallbackPacketLease {
    std::shared_ptr<SubscriptionChangeDomain> domain;
    transport::detail::CallbackRetirementFence *endpoint =
        nullptr; ///< Registry/native owner outlives all counted packets.
    std::weak_ptr<RuntimeControl> control;
    core::detail::RecordByteReservation packetBytes{}; ///< Outlives invocation storage and every selected capture.
};

/** Outcome of the private queue-consume/slot-arm transaction; every refusal preserves the lease. */
enum class CallbackSlotCommitResult {
    ARMED,         ///< One selection consumed and one completion armed.
    OCCUPIED,      ///< An earlier packet still owns the slot.
    INACTIVE,      ///< Reservation or assignment was withdrawn before commit.
    EXHAUSTED,     ///< A permanent generation or retirement revision limit was reached.
    INVALID_LEASE, ///< A required detached domain or endpoint fence is absent.
    TOKEN_REFUSED  ///< Queue consumption refused; no completion was armed.
};

/** Stable finite identities; stale host stubs retain this one fixed allocation, not packets. */
class CallbackSlotPool final : public std::enable_shared_from_this<CallbackSlotPool> {
    struct Slot {
        std::unique_ptr<CallbackInvocation> packet;
        CallbackPacketLease lease;
        std::uint64_t generation = 0;
        std::uint64_t retirementRevision = 0;
        Diagnostic diagnostic;
        bool legacyPacket = false;
        bool assigned = false;
        bool desired = false;
        bool reserved = false;
        bool preparing = false;
        bool started = false;
        bool posting = false;
        bool running = false;
        bool claimed = false;
        bool finished = false;
        bool retiring = false;
        bool release = false;
    };

    mutable std::mutex mutex_;
    std::vector<Slot> slots_;
    std::shared_ptr<RuntimeCallbackBytes> capacity_;
    void unreserve(Slot &slot) noexcept;
    /** Only an explicit preparation abort may atomically claim an unpublished preparing lease. */
    enum class RetirementMode { NORMAL, ABORTED_PREPARATION };

    static void arm(Slot &slot, CallbackPacketLease &&lease) noexcept;
    void submitImpl(std::size_t index, std::unique_ptr<CallbackInvocation> packet, bool prepared);
    void retire(std::size_t index, std::uint64_t generation, RetirementMode mode = RetirementMode::NORMAL) noexcept;
    CallbackTaskRunResult execute(std::size_t index, std::uint64_t generation, bool deferred) noexcept;

    public:
    static constexpr std::size_t NO_SLOT = std::numeric_limits<std::size_t>::max();
    // Four physical rows, at most five outputs each. Even charging every output the independent
    // maximum symbol (128), two selected text fields (8192 each), terminators and opaque body
    // (16384) remains below the prepaid one-MiB payload allowance. No source batch is retained.
    static constexpr std::size_t PHYSICAL_RECORDS = EndpointOptions::MAXIMUM_BATCH_RECORDS;
    static constexpr std::size_t MAXIMUM_EVENTS = PHYSICAL_RECORDS * core::MAX_DELIVERY_PROJECTIONS;
    static_assert(MAXIMUM_EVENTS * (2 * (128 + 2 * 8192 + 3) + 16384) <= 1024 * 1024);
    static constexpr std::size_t PACKET_BYTES = 1024 * 1024 + 4096 + MAXIMUM_EVENTS * sizeof(RegisteredEvent);
    [[nodiscard]] static std::size_t storageBytes(std::size_t slots);
    CallbackSlotPool(std::size_t slots, std::size_t reservations);
    explicit CallbackSlotPool(std::shared_ptr<RuntimeCallbackBytes> capacity);
    [[nodiscard]] static std::shared_ptr<CallbackSlotPool> create(const std::shared_ptr<RuntimeCallbackBytes> &capacity,
                                                                  std::span<SubscriptionPort *const> targets = {});
    /** Applies one policy transaction while the caller holds all affected port locks. */
    void applyPolicy(std::span<SubscriptionPort *const> ports, bool desired);
    [[nodiscard]] std::size_t assign();
    void reserve(std::size_t index, bool desired);
    void release(std::size_t index) noexcept;
    [[nodiscard]] bool reserved(std::size_t index) const noexcept;
    void begin(std::size_t index, CallbackPacketLease lease);
    /** Consume a prospective FIFO selection and arm its already paid completion under one pool lock.
     * Caller holds endpoint-before-subscription fences and has prepaid all packet/projection storage.
     * No callback, host post, allocation or selected capture destruction occurs here.
     * @param index Assigned finite slot identity.
     * @param lease Prepared detached lifetime; moved only after successful consumption.
     * @param token Current stack-only Mux transaction, never retained.
     * @return Exact refusal, preserving slot/lease, or ARMED after one successful consume.
     */
    [[nodiscard]] CallbackSlotCommitResult beginPreOffer(std::size_t index, CallbackPacketLease &lease,
                                                         mux::detail::QueuePreOfferCommit &token) noexcept;
    void abortPreparation(std::size_t index) noexcept;
    void submit(std::size_t index, std::unique_ptr<CallbackInvocation> packet);
    /** Publish a completely materialized packet after successful beginPreOffer, without projecting it again.
     * The caller owns the preparing slot until publication; cancellation retains the normal retirement path.
     * @param index Assigned slot whose completion has already been armed.
     * @param packet Owning prepared invocation; no borrowed queue input may remain.
     */
    void submitPrepared(std::size_t index, std::unique_ptr<CallbackInvocation> packet);
    void cancel(std::size_t index, Diagnostic reason) noexcept;
    void abandon(std::size_t index, std::uint64_t generation) noexcept;
    [[nodiscard]] CallbackTaskRunResult run(std::size_t index, std::uint64_t generation) noexcept;
    [[nodiscard]] CallbackTaskRunResult resume(std::size_t index, std::uint64_t generation) noexcept;
    [[nodiscard]] bool outstanding(std::size_t index, std::uint64_t generation) const noexcept;
    [[nodiscard]] CallbackRetirementSnapshot snapshot(std::size_t index) const noexcept;
};
} // namespace org::ttldtor::qdcxx::api::detail
