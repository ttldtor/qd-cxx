// Copyright (c) 2026 ttldtor.
// SPDX-License-Identifier: BSL-1.0
#pragma once

#include "../core/funded_schema_copy.hpp"
#include "../protocol/tape_event_bridge.hpp"
#include "qd/api/feed.hpp"
#include "tape_playback_clock.hpp"
#include <utility>

#include <array>
#include <fstream>

namespace org::ttldtor::qdcxx::api::detail {

/** A regular file reading only into the enclosing source's existing buffer. */
class TapeInputFile {
    std::intptr_t handle_ = -1;

    public:
    TapeInputFile() = default;
    TapeInputFile(const TapeInputFile &) = delete;
    TapeInputFile &operator=(const TapeInputFile &) = delete;

    TapeInputFile(TapeInputFile &&other) noexcept : handle_(std::exchange(other.handle_, -1)) {
    }

    ~TapeInputFile();

    static TapeInputFile open(const std::filesystem::path &path, std::size_t maximumBytes);
    [[nodiscard]] std::expected<std::size_t, Diagnostic> read(std::span<std::byte> output) noexcept;
};

/** Outer TapeFileSource storage is already admitted by its enclosing worker owner. */
struct TapeSourceInput {
    const core::detail::RecordByteBudget &inputBudget; ///< Existing INPUT; tape has no outgoing domain.
    core::detail::FundedSchemaCopy &copy;
    std::size_t fixedBytes; ///< All non-releasable source backing apart from bridge, frame storage and schema copy.
};

/** Worker-owned immediate reader for one binary local file and one local collector epoch. */
class TapeFileSource {
    static constexpr std::size_t READ_BYTES = 4096;
    std::optional<std::ifstream> file_;
    std::optional<TapeInputFile> native_;
    core::detail::RecordByteReservation schemaBacking_;
    std::shared_ptr<const core::LocalSchema> schemaOrigin_;
    std::optional<protocol::detail::SourceFrameStorage> frameStorage_;
    std::optional<protocol::detail::SourceTapeMetadata> metadata_;
    core::detail::RecordByteReservation payloadBacking_;
    bool nativeEof_ = false;
    bool retryFrame_ = false;
    protocol::TapeReader reader_;
    protocol::detail::TapeEventBridge bridge_;
    TapePlaybackClock clock_;
    std::array<std::byte, READ_BYTES> bytes_{};
    std::optional<protocol::TapeFeedResult> framed_; ///< Owns one envelope across decode admission/work yields.
    std::optional<protocol::TapeFeedResult> pending_;
    std::optional<protocol::LiveEvent> decoded_; ///< Byte profile owns the completed event directly through pacing.
    std::optional<std::size_t> decodedFrameBytes_;
    std::size_t first_ = 0;
    std::size_t last_ = 0;
    std::size_t readBytes_ = 0;
    std::size_t maximumBytes_;
    std::int32_t familyMessage_;
    bool stopped_ = false;
    bool finished_ = false;
    bool pendingTimingPlanned_ = false;

    /** Fill one bounded chunk when the previous buffer is exhausted.
     * @param work Mutable turn credits.
     * @return Success, including physical EOF, or exact bounded refusal.
     */
    std::expected<void, Diagnostic> read(protocol::LiveWork &work);

    public:
    /** @return This local epoch's absolute mandatory INPUT floor; zero in legacy count mode. */
    [[nodiscard]] std::size_t fixedInputBytes() const noexcept {
        return frameStorage_ ? frameStorage_->fixedBytes() : 0;
    }

    /** Open one stable regular file, with exact schema provenance and no socket or peer state.
     * @param path Source path, borrowed during this worker-side open.
     * @param options Finite file allowances.
     * @param schema Validated immutable receiving schema.
     * @param limits Shared per-frame and event backing policy.
     * @param family Configured local delivery family; the same family is used for RAW data.
     * @param work Remaining epoch construction credits.
     * @param decodedFrameBytes Maximum newly retained representation of one decoded envelope.
     * @param input Optional prepaid source configuration sharing the endpoint INPUT domain.
     */
    TapeFileSource(const std::filesystem::path &path, TapeSourceOptions options, const core::LocalSchema &schema,
                   protocol::LiveLimits limits, core::SubscriptionFamily family, protocol::LiveWork &work,
                   std::optional<std::size_t> decodedFrameBytes = {}, TapeSourceInput *input = nullptr);

    /** Progress one bounded file read and at most one complete envelope.
     * @param work Remaining source credits for the worker turn.
     * @param now Current monotonic worker sample, also used for the playback deadline.
     * @return At most one counted local event, or an explicit parse, work or I/O failure.
     */
    [[nodiscard]] std::expected<std::optional<protocol::LiveEvent>, Diagnostic>
    next(protocol::LiveWork &work, std::chrono::steady_clock::time_point now);

    /** @return False when a resumed deadline cannot be represented. */
    bool setPaused(bool paused, std::chrono::steady_clock::time_point now) noexcept;

    /** @return True when the current time and pause state permit a new intake. */
    [[nodiscard]] bool ready(std::chrono::steady_clock::time_point now) const noexcept;

    /** @return Next due source time for the worker wake, when a timed envelope is held. */
    [[nodiscard]] std::optional<std::chrono::steady_clock::time_point> deadline() const noexcept;

    /** @return True after actual clean parser EOF. */
    [[nodiscard]] bool finished() const noexcept;

    /** Cumulative construction work, including attempts refused by physical admission. */
    [[nodiscard]] std::size_t constructionUnits() const noexcept {
        return reader_.constructionUnits();
    }

    /** Retire the file and unadmitted complete reader result without performing more reads. */
    void stop() noexcept;
};

} // namespace org::ttldtor::qdcxx::api::detail
