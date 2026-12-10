// Copyright (c) 2026 ttldtor.
// SPDX-License-Identifier: BSL-1.0
#pragma once

#include "../core/shared_record_payload.hpp"
#include "qd/collectors/stream.hpp"

namespace org::ttldtor::qdcxx::collectors::detail {
/** Borrowed homogeneous window; both spans expire when the collector offer is invalidated. */
struct StreamRangeDelivery {
    std::span<const protocol::LiveRecordView> records;
    std::span<const std::shared_ptr<const core::detail::SharedRecordPayload>> payloads;
    std::uint64_t revision;
    std::uint64_t bindingGeneration;
    core::RecordContext context; ///< Effective owning provenance for every row, including a partial-ACK suffix.
};

/** Retain the payloads of an already prepared prefix before its atomic acknowledgement. */
struct StreamRetentionAccess {
    /** Prepare an eligible homogeneous prefix; absence leaves the public fallback offer untouched. */
    static std::expected<std::optional<StreamRangeDelivery>, StreamError>
    prepareRange(StreamCollector &collector, std::size_t maximum, StreamWork &work);
    static void retainPrepared(const StreamCollector &collector, std::span<const StreamDelivery> offers,
                               std::span<std::shared_ptr<const core::detail::SharedRecordPayload>> storage) noexcept;
    /** Consume a prepared byte-profile prefix while preserving its still-owned suffix; never reprepare after commit.
     * @param collector Serialized owner with a current byte-profile batch offer; desired mutation remains fenced.
     * @param eligibleRows Eligible offered rows consumed by every participating client, at most the remaining offer.
     * Zero consumes a prepared leading withdrawn prefix; the final eligible prefix includes trailing withdrawals.
     * @param work Explicit acknowledgement/disposal credits, debited before any source owner or offer changes.
     * @return Exact eligible/withdrawn consumption, or unchanged suffix on failure. Advance caller offer indices only
     * by records; never dereference consumed views after success because their owning Frame may have been released.
     */
    static std::expected<StreamAcknowledged, StreamError>
    acknowledgePreparedPrefix(StreamCollector &collector, std::size_t eligibleRows, StreamWork &work);
};
} // namespace org::ttldtor::qdcxx::collectors::detail
