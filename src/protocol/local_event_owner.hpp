// Copyright (c) 2026 ttldtor.
// SPDX-License-Identifier: BSL-1.0
#pragma once

#include "../core/funded_schema_copy.hpp"
#include "../core/shared_record_block.hpp"
#include "qd/protocol/live_session.hpp"

namespace org::ttldtor::qdcxx::protocol::detail {

/** Contiguous immutable portion of one published block, in commit order. */
struct BoundLocalRange {
    std::shared_ptr<const core::detail::BoundRecordBatch> block; ///< Immutable payload, metadata and schema binding.
    std::size_t first;                                           ///< First selected row in the block.
    std::size_t count;                                           ///< Positive number of contiguous selected rows.
};

/** Borrowed local STREAM row for one bounded event owner. */
struct LocalStreamRow {
    std::int32_t localId;
    core::RecordContext context;
    std::u16string_view symbol;
    std::span<const core::FieldValueView> fields;
    std::shared_ptr<const core::detail::SharedRecordPayload> shared{};
    std::int32_t flags = 0;                  ///< Exact physical indexed controls for the selected family.
    std::optional<std::int64_t> removalTime; ///< Explicit raw removal key; logical fields are absent.
};

/** Exact requested storage of one compact local event; aliased backing overlaps its original owner's domain. */
struct LocalStreamStorage {
    std::size_t ownerBytes;    ///< Complete serialized State allocation, including its embedded control.
    std::size_t arenaBytes;    ///< Actual view/shared-reference arrays, copied payloads and alignment.
    std::size_t retainedBytes; ///< Complete aliased backing reservation, independent of selected-row work.
    std::size_t totalBytes;    ///< Checked sum admitted by the source epoch.
};

/** Source event capacity after its once-held epoch/binding, and currently unreserved bytes. */
struct LocalStreamCapacity {
    std::size_t capacityBytes;  ///< Largest event in an otherwise empty source epoch.
    std::size_t availableBytes; ///< Current atomic headroom; detached release can only increase it during selection.
};

/** One private synthetic source epoch with the usual counted event backing. */
class LocalEventOwner {
    LiveSnapshot epoch_;
    std::size_t eventBytes_;
    std::size_t fixedBytes_;

    LocalEventOwner(LiveSnapshot epoch, std::size_t eventBytes) noexcept;

    /** Fund and reserve the exact stable view arrays and retained payloads of one local event.
     * @param rows Number of record descriptors.
     * @param fields Total logical field descriptors.
     * @param units UTF-16 units copied into the event, excluding retained payloads.
     * @param opaque Byte payload copied into the event.
     * @param retained Retained external backing charge.
     * @param type Existing local data family.
     * @param work Mutable construction credits.
     * @return Counted local event state with stable construction capacity.
     */
    std::unique_ptr<LiveEvent::State> compactEvent(std::size_t rows, std::size_t fields, std::size_t units,
                                                   std::size_t opaque, std::size_t retained, LiveDataMessage type,
                                                   LiveWork &work) const;

    template <typename Field>
    static void appendRecord(LiveEvent::State &event, std::int32_t localId, const core::RecordContext &context,
                             std::u16string_view symbol, std::span<const Field> fields, std::int32_t flags,
                             std::optional<std::int64_t> removalTime, std::optional<FieldEventTime> eventTime,
                             LiveWork &work);

    /** Adopt validated values into an ordinary local owner.
     * @tparam Field Borrowed or owned tagged representation.
     * @param type Data family carried by the row.
     * @param localId Validated local record ID.
     * @param context Owning provenance of that local record.
     * @param symbol Exact borrowed symbol.
     * @param fields Validated tagged fields in local order.
     * @param flags Physical indexed control flags.
     * @param removalTime Signed physical removal key, if present.
     * @param eventTime Inherited local event time, if present.
     * @param work Mutable work allowance.
     * @return Owned local row or storage/work failure.
     */
    template <typename Field>
    [[nodiscard]] std::expected<LiveEvent, LiveError>
    copyRecord(LiveDataMessage type, std::int32_t localId, const core::RecordContext &context,
               std::u16string_view symbol, std::span<const Field> fields, std::int32_t flags,
               std::optional<std::int64_t> removalTime, std::optional<FieldEventTime> eventTime, LiveWork &work) const;

    public:
    /** Create a pure source epoch, optionally reserving shared immutable binding metadata once.
     * @param limits Independent finite epoch and per-event capacities.
     * @param work Mutable creation work credits.
     * @param binding Exact detached metadata owner required by payload-only rows; empty preserves ordinary behavior.
     * @return Pure source owner or atomic creation/reservation failure.
     */
    [[nodiscard]] static std::expected<LocalEventOwner, LiveError>
    create(LiveLimits limits, LiveWork &work, std::shared_ptr<const core::detail::RecordBlockBinding> binding = {});

    /** @return Exact opaque ledger and empty snapshot requests used by createForSource, without allocation. */
    [[nodiscard]] static std::size_t sourcePreparationBytes() noexcept;

    /** Create a local epoch using an existing endpoint INPUT counter, without a second budget control.
     * @param origin Immutable schema whose exact record contexts the source may publish.
     * @param input Shared endpoint INPUT budget, retained by every resulting epoch and event.
     * @param permanentInputBytes Other cold source backing, including the endpoint's input counter.
     * @param decodedFrameBytes Maximum complete additional local event request, including its owner and arena.
     * @param limits Existing finite session settings; source byte admission replaces residentBytes.
     * @param work Actual preparation credits, without refunds.
     * @param pressure Optional synchronous physical refusal discriminator; never retained.
     * @return Prepared pure epoch or typed configuration/work/storage failure before native entry.
     */
    [[nodiscard]] static std::expected<LocalEventOwner, LiveError>
    createForSource(const core::detail::FundedSchemaOrigin &origin, const core::detail::RecordByteBudget &input,
                    std::size_t permanentInputBytes, std::size_t decodedFrameBytes, LiveLimits limits, LiveWork &work,
                    core::detail::RecordBlockError *pressure = nullptr);

    /** @return Complete cold INPUT floor, including this epoch and the caller's permanent source backing. */
    [[nodiscard]] std::size_t fixedInputBytes() const noexcept {
        return fixedBytes_;
    }

    /** Copy one exact local Quote into compact source-funded backing.
     * @param localId Exact selected Quote local identity, independent of its ordinal in another registry.
     * @param context Owning provenance from origin supplied to createForSource.
     * @param symbol Borrowed exact symbol copied before return.
     * @param fields Borrowed complete logical fields copied before return.
     * @param eventTime Exact replay timestamp and cursor sequence.
     * @param work Actual metadata/text/allocation credits, without refunds.
     * @param pressure Optional synchronous physical refusal discriminator; never retained.
     * @return Complete immutable TICKER event or refusal without publishing a prefix.
     */
    [[nodiscard]] std::expected<LiveEvent, LiveError>
    quoteForSource(std::int32_t localId, const core::RecordContext &context, std::u16string_view symbol,
                   std::span<const core::FieldValueView> fields, std::optional<FieldEventTime> eventTime,
                   LiveWork &work, core::detail::RecordBlockError *pressure = nullptr) const;
    /** Measure the same requests used by compact construction without allocation or input traversal.
     * @param rows Complete record-view count.
     * @param fields Complete logical field-view count.
     * @param textUnits UTF16 units actually copied; shared payloads contribute zero.
     * @param opaqueBytes Opaque bytes actually copied; shared payloads contribute zero.
     * @param shared Whether the event needs its shared-payload reference array.
     * @param retainedBytes Complete aliased backing reservation.
     * @return Exact checked source-domain requests or representability failure.
     */
    [[nodiscard]] static std::expected<LocalStreamStorage, LiveError>
    compactStorage(std::size_t rows, std::size_t fields, std::size_t textUnits, std::size_t opaqueBytes, bool shared,
                   std::size_t retainedBytes) noexcept;

    /** Inspect the actual source-domain hard limits; this is not a service quantum or process RSS.
     * @return Empty-epoch event capacity and current headroom, excluding once-held epoch/binding storage.
     */
    [[nodiscard]] LocalStreamCapacity streamCapacity() const noexcept;

    /** Retain ready ranges from this epoch's fixed schema without constructing per-row provenance.
     * @param ranges Nonempty immutable publication portions in source order.
     * @param type Existing local data family.
     * @param work Mutable construction credits, including later public row projection.
     * @return Fully owned event or atomic range, binding, work or storage failure.
     */
    [[nodiscard]] std::expected<LiveEvent, LiveError> boundStream(std::span<const BoundLocalRange> ranges,
                                                                  LiveDataMessage type, LiveWork &work) const;

    /** Project an ordered selection into one ordinary event, retaining matching shared payloads.
     * @param rows Borrowed rows with exact owning payload aliases, if supplied.
     * @param work Mutable allocation/visit/text credits.
     * @param compact Size the arena from actual rows and retain compatible shared backing.
     * @param type Existing data family; STREAM remains the default for old callers.
     * @param pressure Optional synchronous physical refusal discriminator; never retained.
     * @return Complete event or atomic shape, fixed-binding, work or storage failure.
     */
    [[nodiscard]] std::expected<LiveEvent, LiveError> stream(std::span<const LocalStreamRow> rows, LiveWork &work,
                                                             bool compact = false,
                                                             LiveDataMessage type = LiveDataMessage::STREAM_DATA,
                                                             core::detail::RecordBlockError *pressure = nullptr) const;

    /** Own one local TICKER record and optional explicit event-time metadata. */
    [[nodiscard]] std::expected<LiveEvent, LiveError>
    quote(const core::RecordContext &context, std::u16string_view symbol, std::span<const core::FieldValue> fields,
          std::optional<FieldEventTime> eventTime, LiveWork &work) const;

    /** Build an owning row from a source view, copying nullable logical field payloads into its bounded arena.
     * @param type Data family carried by the row.
     * @param localId Validated local record ID.
     * @param context Owning provenance of that local record.
     * @param symbol Exact borrowed symbol.
     * @param fields Validated tagged fields in local order, borrowed through the call.
     * @param flags Validated indexed control flags.
     * @param removalTime Exact signed indexed removal key, if present.
     * @param work Mutable work allowance.
     * @return Owned local row or storage/work failure.
     */
    [[nodiscard]] std::expected<LiveEvent, LiveError>
    record(LiveDataMessage type, std::int32_t localId, const core::RecordContext &context, std::u16string_view symbol,
           std::span<const core::FieldValueView> fields, std::int32_t flags, std::optional<std::int64_t> removalTime,
           LiveWork &work) const;

    /** Own one local record with its selected contract and physical indexed controls. */
    [[nodiscard]] std::expected<LiveEvent, LiveError>
    record(LiveDataMessage type, std::int32_t localId, const core::RecordContext &context, std::u16string_view symbol,
           std::span<const core::FieldValue> fields, std::int32_t flags, std::optional<std::int64_t> removalTime,
           std::optional<FieldEventTime> eventTime, LiveWork &work) const;
};

} // namespace org::ttldtor::qdcxx::protocol::detail
