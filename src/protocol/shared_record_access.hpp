// Copyright (c) 2026 ttldtor.
// SPDX-License-Identifier: BSL-1.0
#pragma once

#include "../core/shared_record_block.hpp"
#include "../core/shared_record_payload.hpp"
#include "qd/protocol/live_session.hpp"

namespace org::ttldtor::qdcxx::core::detail {
struct FundedSchemaOrigin;
}

namespace org::ttldtor::qdcxx::protocol::detail {
/** One borrowed physical ownership edge. Keys remain usable while the caller pins the event or backing. */
struct RetainedBacking {
    enum class Kind { EVENT, BATCH, CATALOG, FIXED_SOURCE };
    Kind kind;
    const void *identity;
    std::size_t bytes;
};

/** Retain only immutable local bytes; the event and its snapshot remain serialized. */
struct SharedRecordAccess {
    /** Visit individual owners synchronously without allocating or deduplicating repeated references. */
    static void visitRetainedBacking(const LiveEvent &event, void *context,
                                     void (*visit)(void *, const RetainedBacking &));

    /** Visit only the serialized epoch ledger and pure counters pinned by this identity. */
    static void visitRetainedBacking(const LiveIdentity &identity, void *context,
                                     void (*visit)(void *, const RetainedBacking &));

    /** Visit the prepaid registry, its independently retained identity and owning input counter. */
    static void visitRetainedBacking(const core::detail::FundedSchemaOrigin &origin,
                                     const core::detail::RecordByteState *input, void *context,
                                     void (*visit)(void *, const RetainedBacking &));

    /** Visit only backing actually held by this detached row, including its source catalog if present. */
    static void visitRetainedBacking(const core::detail::SharedRecordPayload &row, void *context,
                                     void (*visit)(void *, const RetainedBacking &));

    [[nodiscard]] static bool hasSharedRecords(const LiveEvent &event) noexcept;
    [[nodiscard]] static std::span<const std::shared_ptr<const core::detail::SharedRecordPayload>>
    payloads(const LiveEvent &event, std::span<const LiveRecordView> records) noexcept;
    [[nodiscard]] static std::shared_ptr<const core::detail::SharedRecordPayload>
    retain(const LiveEvent &event, const LiveRecordView &record) noexcept;

    /** Retain pure physical accounting, without retaining the serialized event or session.
     * @param event Existing admitted owner.
     * @return Atomic byte-domain state, or an empty pointer for an empty event.
     */
    [[nodiscard]] static std::shared_ptr<core::detail::RecordByteState> physicalState(const LiveEvent &event) noexcept;
};
} // namespace org::ttldtor::qdcxx::protocol::detail
