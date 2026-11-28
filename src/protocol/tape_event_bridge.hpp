// Copyright (c) 2026 ttldtor.
// SPDX-License-Identifier: BSL-1.0
#pragma once

#include "../core/source_byte_domains.hpp"
#include "qd/protocol/live_session.hpp"
#include "qd/protocol/tape_reader.hpp"
#include "source_tape_metadata.hpp"

namespace org::ttldtor::qdcxx::protocol::detail {

/** A tape DATA attempt distinguishes an occupied epoch from a permanently oversized event arena. */
struct TapeDecodeFailure {
    LiveError error;
    bool occupied = false;
};

/** Convert whole successful tape results into counted collector event owners, with a private local epoch. */
class TapeEventBridge {
    LiveSnapshot epoch_;
    std::size_t eventBytes_;
    std::size_t fixedEpochBytes_; ///< Empty physical epoch, including the bridge snapshot and allocation controls.

    bool dataOwnerFits_; ///< Whether the permanent bridge epoch leaves a slot for one DATA owner.

    TapeEventBridge(LiveSnapshot epoch, std::size_t eventBytes, std::size_t permanentBytes) noexcept;

    static std::expected<TapeEventBridge, LiveError> open(LiveLimits limits, LiveWork &work,
                                                          const core::detail::RecordByteBudget *inputBudget);

    public:
    /** Create this generation inside the supplied endpoint's physical input domain. */
    [[nodiscard]] static std::expected<TapeEventBridge, LiveError>
    create(LiveLimits limits, LiveWork &work, const core::detail::RecordByteBudget &inputBudget) {
        return open(limits, work, &inputBudget);
    }

    [[nodiscard]] static std::size_t sourceEpochBytes() noexcept;

    /** Accept bytes through one complete frame, leaving its payload and cumulative decode state untouched. */
    [[nodiscard]] static TapeFeedResult frame(TapeReader &reader, std::span<const std::byte> input,
                                              SourceFrameStorage *storage = nullptr,
                                              SourceFrameResult *funded = nullptr) {
        return reader.frame(input, storage, funded);
    }

    /** Dispatch the single owning frame previously extracted by the same reader. */
    static void dispatchFramed(TapeReader &reader, TapeFeedResult &result, SourceTapeMetadata *metadata = nullptr) {
        reader.dispatchFramed(result, metadata);
    }

    static TapeStatus finish(TapeReader &reader, const SourceTapeMetadata *metadata) noexcept {
        return reader.finish(metadata && (metadata->descriptor || !metadata->descriptions.empty()));
    }

    /** Decode one complete fixed-schema DATA envelope into its funded event without intermediate owning records.
     * The caller retains the frame and read suffix across occupied/work refusal. A successful attempt advances all
     * DATA totals once. frameBytes includes the event control and its complete fixed arena.
     */
    [[nodiscard]] std::expected<LiveEvent, TapeDecodeFailure>
    decodeData(TapeReader &reader, const Frame &frame, std::int32_t messageType, std::size_t frameBytes, LiveWork &work,
               std::optional<std::size_t> sourceCapacity = {}, const SourceTapeMetadata *metadata = nullptr) const;

    /** Open a catalog parser sharing the exact fixed local schema used by the collector.
     * @param schema Validated receiving schema, copied with its original provenance.
     * @param limits Finite parser and cumulative allowances.
     * @param dataPerFrame Additional decoding allowances for each individual frame.
     * @param fieldTime Selected FIELD decoding policy.
     * @return The owning reader; wire descriptions can change without replacing local schema identity.
     */
    static TapeReader makeFixedSchemaReader(const core::LocalSchema &schema, TapeLimits limits,
                                            StreamDataLimits dataPerFrame, FieldTimePolicy fieldTime,
                                            SourceFrameStorage *storage = nullptr,
                                            core::LocalSchema *preparedSchema = nullptr,
                                            SourceTapeMetadata *metadata = nullptr);

    /** Create a local epoch with an empty descriptor, no peer or network policy.
     * @param limits Exact shared event backing and ownership allowances.
     * @param work Remaining preparation credits.
     * @return Complete local epoch or typed refusal.
     */
    static std::expected<TapeEventBridge, LiveError> create(LiveLimits limits, LiveWork &work);

    /** Copy one whole successful source data result into the fixed arena.
     * @param result Complete successful TapeReader data result.
     * @param messageType Selected collector family message ID; RAW_DATA can select any one family.
     * @param work Remaining bounded copy/view credits.
     * @return Complete independent event or a refusal preserving input and older owners.
     */
    std::expected<LiveEvent, LiveError> copy(const TapeFeedResult &result, std::int32_t messageType,
                                             LiveWork &work) const;
};

} // namespace org::ttldtor::qdcxx::protocol::detail
