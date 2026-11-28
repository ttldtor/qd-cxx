// Copyright (c) 2026 ttldtor.
// SPDX-License-Identifier: BSL-1.0
#include "tape_file_source.hpp"
#include "../protocol/tape_data_limits.hpp"

#include <algorithm>
#include <limits>
#include <system_error>
#include <utility>

namespace org::ttldtor::qdcxx::api::detail {
namespace {
constexpr std::int32_t RAW_DATA = 5;
constexpr std::int32_t TICKER_DATA = 10;
constexpr std::int32_t STREAM_DATA = 15;
constexpr std::int32_t HISTORY_DATA = 20;
constexpr std::size_t SNAPSHOT_UNIT_FACTOR = 4;

/** Keep envelope admission atomic. Its latest FIELD or inherited MESSAGE time sets its deadline. */
template <class Rows>
std::optional<std::int64_t> playbackTimestamp(const Rows &rows, std::optional<std::int64_t> message) noexcept {
    std::optional<std::int64_t> latest;

    for (const auto &record : rows) {
        const auto time = record.fieldTime ? std::optional{record.fieldTime->eventTimeMs()} : message;

        if (time && (!latest || *time > *latest)) {
            latest = time;
        }
    }

    return latest;
}

std::size_t checkedProduct(std::size_t count, std::size_t units) {
    if (units != 0 && count > std::numeric_limits<std::size_t>::max() / units) {
        throw Error({ErrorCode::RESOURCE_LIMIT, "tape-limit-product"});
    }

    return count * units;
}

std::ifstream openFile(const std::filesystem::path &path, std::size_t maximumBytes) {
    std::error_code error;

    if (!std::filesystem::is_regular_file(path, error)) {
        throw Error({ErrorCode::TAPE_IO_FAILURE, "tape-regular-file", error.value()});
    }

    const auto size = std::filesystem::file_size(path, error);

    if (error) {
        throw Error({ErrorCode::TAPE_IO_FAILURE, "tape-file-size", error.value()});
    }

    if (size > maximumBytes) {
        throw Error({ErrorCode::RESOURCE_LIMIT, "tape-file-size"});
    }

    std::ifstream stream(path, std::ios::binary);

    if (!stream.is_open()) {
        throw Error({ErrorCode::TAPE_IO_FAILURE, "tape-open"});
    }

    return stream;
}

protocol::TapeLimits readerLimits(protocol::LiveLimits limits, TapeSourceOptions options) {
    auto data = limits.data;

    for (const auto member : protocol::detail::TAPE_DATA_TOTALS) {
        data.*member = checkedProduct(data.*member, options.maximumFrames);
    }

    return {limits.frame,
            options.maximumFileBytes,
            options.maximumFrames,
            limits.protocol,
            limits.context,
            checkedProduct(limits.snapshotBytes, options.maximumFrames),
            data,
            options.maximumFrames,
            checkedProduct(limits.snapshotBytes, SNAPSHOT_UNIT_FACTOR)};
}

protocol::TapeReader fixedReader(const core::LocalSchema &schema, protocol::LiveLimits limits,
                                 TapeSourceOptions options, bool byteFrames) {
    if (byteFrames) {
        const auto body = limits.frame.maximumBodyBytes;
        const auto payload = body == 0 ? 0 : body - 1;
        const auto rows = payload / 2;
        const auto attempts = rows + 1; // A trailing byte can begin an incomplete record.
        std::size_t maximumFields = 0;

        for (const auto &record : schema.records())
            maximumFields = std::max(maximumFields, record.fields.size());

        auto &data = limits.data;
        data.payloadBytes = data.symbol.inputBytes = payload;
        data.processedRecords = attempts;
        data.emittedRecords = data.ownedFieldTimeRecords = rows;
        // Tape accepts complete wire descriptions under this bound, including unmapped and zero-width fields.
        data.wireFields = checkedProduct(attempts, limits.context.bindings.fields);
        data.emittedValues = checkedProduct(rows, maximumFields);
        data.ownedSymbolUnits = checkedProduct(rows, data.symbol.codeUnits);
        data.fieldBytes = data.fieldUnits = data.payloadEncodedBytes = data.payloadWorkBytes = payload;
        data.ownedFieldUnits = std::max(data.ownedFieldUnits, payload);
        data.ownedPayloadBytes = std::max(data.ownedPayloadBytes, payload);
    }

    return protocol::detail::TapeEventBridge::makeFixedSchemaReader(schema, readerLimits(limits, options), limits.data,
                                                                    limits.fieldTime);
}

Diagnostic bridgeFailure(protocol::LiveError error) noexcept {
    const auto code = error == protocol::LiveError::WORK_LIMIT           ? ErrorCode::WORK_LIMIT
                      : error == protocol::LiveError::RESOURCE_LIMIT     ? ErrorCode::RESOURCE_LIMIT
                      : error == protocol::LiveError::ALLOCATION_FAILURE ? ErrorCode::ALLOCATION_FAILURE
                                                                         : ErrorCode::PROTOCOL_FAILURE;

    return {code, "tape-event-owner", 0, static_cast<std::uint32_t>(error)};
}

Diagnostic readerFailure(const protocol::TapeDiagnostic &failure) noexcept {
    const auto code = failure.error == protocol::TapeError::RESOURCE_LIMIT       ? ErrorCode::RESOURCE_LIMIT
                      : failure.error == protocol::TapeError::ALLOCATION_FAILURE ? ErrorCode::ALLOCATION_FAILURE
                      : failure.error == protocol::TapeError::UNSUPPORTED        ? ErrorCode::UNSUPPORTED_PROFILE
                                                                                 : ErrorCode::PROTOCOL_FAILURE;

    return {code, failure.stage, 0, static_cast<std::uint32_t>(failure.error)};
}

protocol::detail::TapeEventBridge makeBridge(protocol::LiveLimits limits, protocol::LiveWork &work) {
    auto bridge = protocol::detail::TapeEventBridge::create(limits, work);

    if (!bridge) {
        throw Error(bridgeFailure(bridge.error()));
    }

    return std::move(*bridge);
}
} // namespace

TapeFileSource::TapeFileSource(const std::filesystem::path &path, TapeSourceOptions options,
                               const core::LocalSchema &schema, protocol::LiveLimits limits,
                               core::SubscriptionFamily family, protocol::LiveWork &work,
                               std::optional<std::size_t> decodedFrameBytes)
    : file_(openFile(path, options.maximumFileBytes)),
      reader_(fixedReader(schema, limits, options, decodedFrameBytes.has_value())), bridge_(makeBridge(limits, work)),
      clock_(options), decodedFrameBytes_(decodedFrameBytes), maximumBytes_(options.maximumFileBytes),
      familyMessage_(family == core::SubscriptionFamily::TICKER    ? TICKER_DATA
                     : family == core::SubscriptionFamily::HISTORY ? HISTORY_DATA
                                                                   : STREAM_DATA) {
}

std::expected<void, Diagnostic> TapeFileSource::read(protocol::LiveWork &work) {
    if (file_.eof()) {
        return {};
    }

    const auto count = std::min(bytes_.size(), maximumBytes_ - readBytes_);
    const auto charge = std::max(count, std::size_t{1});

    if (work.operations == 0 || charge > work.bytes) {
        return std::unexpected(Diagnostic{ErrorCode::WORK_LIMIT, "tape-file-read"});
    }

    --work.operations;
    work.bytes -= charge;

    if (count == 0) {
        if (file_.peek() != std::char_traits<char>::eof()) {
            return std::unexpected(Diagnostic{ErrorCode::RESOURCE_LIMIT, "tape-file-size"});
        }
    } else {
        file_.read(reinterpret_cast<char *>(bytes_.data()), static_cast<std::streamsize>(count));
    }

    if (file_.bad() || (file_.fail() && !file_.eof())) {
        return std::unexpected(Diagnostic{ErrorCode::TAPE_IO_FAILURE, "tape-file-read"});
    }

    first_ = 0;
    last_ = count == 0 ? 0 : static_cast<std::size_t>(file_.gcount());
    readBytes_ += last_;

    return {};
}

std::expected<std::optional<protocol::LiveEvent>, Diagnostic>
TapeFileSource::next(protocol::LiveWork &work, std::chrono::steady_clock::time_point now) {
    if (finished_ || !clock_.ready(now)) {
        return std::optional<protocol::LiveEvent>{};
    }

    if (!pending_ && !framed_ && !decoded_) {
        if (first_ == last_) {
            const auto filled = read(work);

            if (!filled) {
                return std::unexpected(filled.error());
            }
        }

        if (first_ == last_ && file_.eof()) {
            if (reader_.finish() != protocol::TapeStatus::FINISHED) {
                return std::unexpected(readerFailure(reader_.diagnostic()));
            }

            finished_ = true;
            stop();

            return std::optional<protocol::LiveEvent>{};
        }

        if (work.operations == 0 || last_ - first_ > work.bytes) {
            return std::unexpected(Diagnostic{ErrorCode::WORK_LIMIT, "tape-frame-read"});
        }

        --work.operations;
        auto input = bridge_.frame(reader_, std::span(bytes_).subspan(first_, last_ - first_));
        first_ += input.accepted;
        work.bytes -= input.accepted;

        if (input.status == protocol::TapeStatus::FAILED) {
            return std::unexpected(readerFailure(reader_.diagnostic()));
        }

        if (!input.frame) {
            return std::optional<protocol::LiveEvent>{};
        }

        framed_.emplace(std::move(input));
    }

    if (framed_) {
        const auto type = framed_->frame->type;
        const bool data = type == RAW_DATA || type == TICKER_DATA || type == STREAM_DATA || type == HISTORY_DATA;
        const bool selected = type == RAW_DATA || type == familyMessage_;

        if (decodedFrameBytes_ && data) {
            auto event = bridge_.decodeData(reader_, *framed_->frame, type == RAW_DATA ? familyMessage_ : *type,
                                            *decodedFrameBytes_, work);

            if (!event) {
                if (reader_.diagnostic().error != protocol::TapeError::NONE)
                    return std::unexpected(readerFailure(reader_.diagnostic()));

                auto failure = bridgeFailure(event.error().error);

                if (failure.code == ErrorCode::RESOURCE_LIMIT || failure.code == ErrorCode::WORK_LIMIT) {
                    const auto cause = failure.code == ErrorCode::WORK_LIMIT ? ReceivingResourceCause::WORK_EXHAUSTED
                                       : event.error().occupied              ? ReceivingResourceCause::OCCUPIED
                                                                             : ReceivingResourceCause::OVERSIZED;
                    failure.receivingResource = ReceivingResourceRefusal{ReceivingResourceDomain::INPUT, cause};
                }

                return std::unexpected(failure);
            }

            if (selected && !event->records().empty())
                decoded_.emplace(std::move(*event));
        } else {
            bridge_.dispatchFramed(reader_, *framed_);

            if (framed_->status == protocol::TapeStatus::FAILED)
                return std::unexpected(readerFailure(reader_.diagnostic()));

            if (selected && !framed_->records.empty())
                pending_.emplace(std::move(*framed_));
        }

        framed_.reset();

        if (!pending_ && !decoded_)
            return std::optional<protocol::LiveEvent>{};
    }

    if (clock_.paced() && !pendingTimingPlanned_) {
        const auto rows = decoded_ ? decoded_->records().size() : pending_->records.size();

        if (rows > work.visits) {
            return std::unexpected(Diagnostic{ErrorCode::WORK_LIMIT, "tape-playback-time"});
        }

        work.visits -= rows;

        const auto messageTime = reader_.timing().timestampMs;
        const auto timestamp = decoded_ ? playbackTimestamp(decoded_->records(), messageTime)
                                        : playbackTimestamp(pending_->records, messageTime);

        if (!clock_.schedule(timestamp, now)) {
            return std::unexpected(Diagnostic{ErrorCode::TAPE_TIMING_RANGE, "tape-playback-time"});
        }

        pendingTimingPlanned_ = true;
    }

    if (!clock_.ready(now)) {
        return std::optional<protocol::LiveEvent>{};
    }

    if (decoded_) {
        auto event = std::move(decoded_);
        decoded_.reset();
        pendingTimingPlanned_ = false;
        clock_.delivered();

        return event;
    }

    auto event = bridge_.copy(*pending_, familyMessage_, work);

    if (!event) {
        return std::unexpected(bridgeFailure(event.error()));
    }

    pending_.reset();
    pendingTimingPlanned_ = false;
    clock_.delivered();

    return std::optional<protocol::LiveEvent>(std::move(*event));
}

bool TapeFileSource::setPaused(bool paused, std::chrono::steady_clock::time_point now) noexcept {
    return clock_.setPaused(paused, now);
}

bool TapeFileSource::ready(std::chrono::steady_clock::time_point now) const noexcept {
    return clock_.ready(now);
}

std::optional<std::chrono::steady_clock::time_point> TapeFileSource::deadline() const noexcept {
    return clock_.deadline();
}

bool TapeFileSource::finished() const noexcept {
    return finished_;
}

void TapeFileSource::stop() noexcept {
    framed_.reset();
    decoded_.reset();
    pending_.reset();

    if (file_.is_open()) {
        file_.close();
    }
}

} // namespace org::ttldtor::qdcxx::api::detail
