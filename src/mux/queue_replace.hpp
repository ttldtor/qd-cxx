// Copyright (c) 2026 ttldtor.
// SPDX-License-Identifier: BSL-1.0
#pragma once

#include "native_lane_bytes.hpp"
#include "qd/mux/queue.hpp"
#include "queue_schedule.hpp"

namespace org::ttldtor::qdcxx::mux::detail {
/** One participating queue and its complete replacement, borrowed for a serialized owner call. */
struct QueueReplacement {
    MuxQueue *queue;
    const MuxHandle *handle;
    std::span<const core::SubscriptionRequest> requests;
    QueueWork *work;
};

/** The registration owner supplies the persistent lane root paying for this queue's physical allocations. */
struct NativeQueueOpen {
    MuxQueue *queue;
    std::shared_ptr<core::detail::RecordByteState> lane;
    ClientLimits limits;
};

/** Per-lane fixed client storage in a logical open transaction. Only the owning scheduler may consume a slice. */
struct NativeOpenSlice {
    std::shared_ptr<const void> queueIdentity; ///< Stable queue provenance throughout this synchronous open attempt.
    NativeConsumerBytes::Owner consumer;
    std::shared_ptr<core::detail::RecordByteState> physical;
    NativeBytePair backing;
    core::detail::RecordByteReservation ownerArrays; ///< Concurrent old and replacement client-directory backing.
    ClientLimits limits;                             ///< Exact per-lane geometry validated by the all-lane admission.
    std::size_t fixedTotal = 0; ///< Permanent client requests for this logical open across the selected lanes.
};

struct QueueReplaceAccess {
    /** Price the actual QueueAllocator controls before a registration or any constructing STL call. */
    [[nodiscard]] static std::expected<QueueClientStorageGeometry, QueueFailure>
    nativeStorageGeometry(std::size_t contexts, std::size_t entries, const ClientLimits &limits, bool stream) noexcept;
    /** Reserve every participating lane's fixed client geometry before publishing the first provisional handle.
     * A failed open invalidates this attempt. The owner discards all provisional handles before exposing readiness.
     * One entry per family; the returned array is indexed in input order.
     */
    [[nodiscard]] static std::expected<std::array<NativeOpenSlice, 3>, QueueFailure>
    prepareOpen(std::span<const NativeQueueOpen> lanes, const NativeConsumerBytes::Owner &logical);
    [[nodiscard]] static std::expected<MuxHandle, QueueFailure>
    openPrepared(MuxQueue &queue, NativeOpenSlice &slice, const std::shared_ptr<MuxConsumer> &consumer, QueueWork &work,
                 const std::shared_ptr<QueuePreOffer> &preparation = {});
    /** Construct an owner over existing lane accounts and immutable prepaid declarations. */
    [[nodiscard]] static std::expected<MuxQueue, QueueFailure>
    createStreamBytes(const collectors::detail::NativeFamilyCatalog &catalog, const NativeLaneByteDomains &lane,
                      core::SubscriptionSelectorPolicy policy, QueueByteResourcePolicy quanta, QueueWork &work,
                      core::detail::RecordBlockError *pressure = nullptr);
    [[nodiscard]] static std::expected<MuxQueue, QueueFailure>
    createTickerBytes(const collectors::detail::NativeFamilyCatalog &catalog, const NativeLaneByteDomains &lane,
                      collectors::TickerOptions options, QueueByteResourcePolicy quanta, QueueWork &work,
                      core::detail::RecordBlockError *pressure = nullptr);
    [[nodiscard]] static std::expected<MuxQueue, QueueFailure>
    createHistoryBytes(const collectors::detail::NativeFamilyCatalog &catalog, const NativeLaneByteDomains &lane,
                       collectors::HistoryOptions options, QueueByteResourcePolicy quanta, QueueWork &work,
                       core::detail::RecordBlockError *pressure = nullptr);

    /** Synchronous pre-publication observer; may stage a copy or refuse without publishing any candidate.
     * Candidate spans are valid only during the callback. The callback may not reenter any participating queue.
     */
    using PrepareAggregate = std::expected<void, QueueFailure> (*)(void *, std::size_t,
                                                                   std::span<const core::SubscriptionRequest>);

    /** Prepare every lane, then publish all before invoking callbacks or yielding to recovery. */
    [[nodiscard]] static std::expected<void, QueueFailure> replace(std::span<const QueueReplacement> replacements,
                                                                   std::size_t selectors, std::uint64_t revision,
                                                                   PrepareAggregate prepareAggregate = nullptr,
                                                                   void *argument = nullptr);
};
} // namespace org::ttldtor::qdcxx::mux::detail
