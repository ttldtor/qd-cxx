// Copyright (c) 2026 ttldtor.
// SPDX-License-Identifier: BSL-1.0
#pragma once

#include "../core/subscription_state_access.hpp"
#include "native_family_bytes.hpp"
#include "qd/collectors/stream.hpp"

namespace org::ttldtor::qdcxx::collectors::detail {
/** Stage and publish the union for a serialized STREAM collector. */
struct StreamReplaceAccess {
    using Candidate = core::detail::SubscriptionStateAccess::PreparedReplace;

    /** Inspect a bounded current prefix without creating or invalidating a delivery offer.
     * The visitor is synchronous and must not retain the borrowed record or reenter the collector.
     * @param owner Serialized source FIFO; its offer and cursor remain unchanged.
     * @param maximum Maximum number of currently eligible occurrences to visit.
     * @param context Borrowed synchronous visitor state.
     * @param visit Non-null visitor; exceptions propagate without changing the FIFO.
     * @param work Caller operation and traversal credits.
     * @return Success or the original source/work failure.
     */
    static std::expected<void, StreamError> inspectPrefix(const StreamCollector &owner, std::size_t maximum,
                                                          void *context,
                                                          void (*visit)(void *, const protocol::LiveRecordView &),
                                                          StreamWork &work);

    /** Construct an empty FIFO over the existing immutable catalog and persistent lane funds. */
    [[nodiscard]] static std::expected<StreamCollector, StreamError>
    createBytes(const NativeFamilyCatalog &catalog, const NativeCollectorDomains &domains,
                core::SubscriptionSelectorPolicy policy, StreamWork &work,
                core::detail::RecordBlockError *pressure = nullptr);

    /** Stage one complete event, preserving exact native byte pressure for the queue owner. */
    [[nodiscard]] static std::expected<StreamStage, StreamError>
    stage(StreamCollector &owner, protocol::LiveEvent &&event, StreamWork &work,
          core::detail::RecordBlockError *pressure = nullptr);

    /** Prepare the complete desired union without publishing or invalidating the current offer.
     * @param owner Serialized collector with no outstanding candidate.
     * @param requests Borrowed desired inputs, copied before return.
     * @param work Remaining desired preparation and disposal credits.
     * @param pressure Optional precise native byte rejection.
     * @param intrinsicSiblingBytes Disjoint sibling backing required on the same INDEX through this transaction;
     * exclude independently releasable foreign occupancy. Zero preserves standalone collector admission.
     * @return Owning candidate or typed rejection preserving published state and the current offer.
     */
    [[nodiscard]] static std::expected<Candidate, core::SubscriptionError>
    prepare(StreamCollector &owner, std::span<const core::SubscriptionRequest> requests, core::SubscriptionWork &work,
            core::detail::RecordBlockError *pressure = nullptr, std::size_t intrinsicSiblingBytes = 0);

    [[nodiscard]] static std::expected<core::SubscriptionChange, core::SubscriptionError>
    commit(StreamCollector &owner, Candidate candidate) noexcept;
};
} // namespace org::ttldtor::qdcxx::collectors::detail
