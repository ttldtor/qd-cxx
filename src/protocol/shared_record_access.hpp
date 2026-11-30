// Copyright (c) 2026 ttldtor.
// SPDX-License-Identifier: BSL-1.0
#pragma once

#include "../core/shared_record_block.hpp"
#include "../core/shared_record_payload.hpp"
#include "qd/protocol/live_session.hpp"

namespace org::ttldtor::qdcxx::protocol::detail {
/** Serialized event rows; only the effective context, never an empty deferred slot, may escape. */
struct EventRecordRows {
    std::span<const LiveRecordView> records; ///< Stable slots borrowed from the event for serialized access.
    const core::LocalSchema *schema;         ///< Borrowed from this event's immutable epoch for bound local rows.

    /** Match an owning subscription or queue key without creating an owning row context.
     * @param row Element of this event's record array.
     * @param key Owning subscription or queue record context.
     * @return Whether the schema identity and local record ID match.
     */
    [[nodiscard]] bool matches(const LiveRecordView &row, const core::RecordContext &key) const noexcept {
        return schema ? schema->recordId(key) == row.localId : row.context.matches(key);
    }

    /** Compare two rows from this same serialized event.
     * @param left First element to compare from this event's record array.
     * @param right Second element to compare from the same array.
     * @return Whether both rows refer to the same schema record.
     */
    [[nodiscard]] bool sameRecord(const LiveRecordView &left, const LiveRecordView &right) const noexcept {
        return schema ? left.localId == right.localId : left.context.matches(right.context);
    }
};

/** Retain only immutable local bytes; the event and its snapshot remain serialized. */
struct SharedRecordAccess {
    /** Inspect private rows and their effective provenance while the event stays alive.
     * @param event Serialized owner of the record slots and their payload views.
     * @return Borrowed rows and the schema used to resolve deferred contexts, if present.
     */
    [[nodiscard]] static EventRecordRows rows(const LiveEvent &event) noexcept;
    /** Project a stable event row for public access.
     * @param event Serialized owner of the record array.
     * @param row Reference to an element of this exact event's stable record array.
     * @return Reference to the same slot. Its payload views borrow event storage. Copying its context independently
     * retains the schema identity.
     */
    [[nodiscard]] static const LiveRecordView &publicRow(const LiveEvent &event, const LiveRecordView &row) noexcept;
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
