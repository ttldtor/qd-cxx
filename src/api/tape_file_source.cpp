// Copyright (c) 2026 ttldtor.
// SPDX-License-Identifier: BSL-1.0
#include "tape_file_source.hpp"
#include "../protocol/source_data_limits.hpp"
#include "../protocol/tape_data_limits.hpp"

#include <algorithm>
#include <limits>
#include <system_error>
#include <utility>

#ifdef _WIN32
#    ifndef NOMINMAX
#        define NOMINMAX
#    endif
#    include <windows.h>
#else
#    include <cerrno>
#    include <fcntl.h>
#    include <sys/stat.h>
#    include <unistd.h>
#endif

namespace org::ttldtor::qdcxx::api::detail {
TapeInputFile::~TapeInputFile() {
#ifdef _WIN32

    if (handle_ != -1)
        CloseHandle(reinterpret_cast<HANDLE>(handle_));

#else

    if (handle_ >= 0)
        ::close(static_cast<int>(handle_));

#endif
}

/** Inspect the same opened file that supplies the bytes, with no path re-open after validation. */
TapeInputFile TapeInputFile::open(const std::filesystem::path &path, std::size_t maximumBytes) {
    TapeInputFile file;
#ifdef _WIN32
    file.handle_ = reinterpret_cast<std::intptr_t>(
        CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                    OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr));

    if (file.handle_ == -1)
        throw Error({ErrorCode::TAPE_IO_FAILURE, "tape-open", static_cast<int>(GetLastError())});

    BY_HANDLE_FILE_INFORMATION metadata{};

    if (GetFileType(reinterpret_cast<HANDLE>(file.handle_)) != FILE_TYPE_DISK ||
        !GetFileInformationByHandle(reinterpret_cast<HANDLE>(file.handle_), &metadata) ||
        (metadata.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY))
        throw Error({ErrorCode::TAPE_IO_FAILURE, "tape-regular-file"});

    const auto bytes = (static_cast<std::uint64_t>(metadata.nFileSizeHigh) << 32) | metadata.nFileSizeLow;
#else
    file.handle_ = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK);

    if (file.handle_ < 0)
        throw Error({ErrorCode::TAPE_IO_FAILURE, "tape-open", errno});

    struct stat metadata{};

    if (::fstat(static_cast<int>(file.handle_), &metadata) < 0 || !S_ISREG(metadata.st_mode))
        throw Error({ErrorCode::TAPE_IO_FAILURE, "tape-regular-file"});

    const auto bytes = static_cast<std::uint64_t>(metadata.st_size);
#endif

    if (bytes > maximumBytes)
        throw Error({ErrorCode::RESOURCE_LIMIT, "tape-file-size"});

    return file;
}

/** Read into the caller's small fixed buffer; zero bytes reports EOF. */
std::expected<std::size_t, Diagnostic> TapeInputFile::read(std::span<std::byte> output) noexcept {
#ifdef _WIN32
    DWORD count{};

    if (!ReadFile(reinterpret_cast<HANDLE>(handle_), output.data(), static_cast<DWORD>(output.size()), &count, nullptr))
        return std::unexpected(
            Diagnostic{ErrorCode::TAPE_IO_FAILURE, "tape-file-read", static_cast<int>(GetLastError())});

#else
    ssize_t count;

    do {
        count = ::read(static_cast<int>(handle_), output.data(), output.size());
    } while (count < 0 && errno == EINTR);

    if (count < 0)
        return std::unexpected(Diagnostic{ErrorCode::TAPE_IO_FAILURE, "tape-file-read", errno});

#endif

    return static_cast<std::size_t>(count);
}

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

protocol::TapeLimits readerLimits(protocol::LiveLimits limits, TapeSourceOptions options,
                                  std::optional<std::size_t> metadataBasis) {
    auto data = limits.data;

    for (const auto member : protocol::detail::TAPE_DATA_TOTALS) {
        data.*member = metadataBasis ? protocol::detail::sourceCountProduct(data.*member, options.maximumFrames)
                                     : checkedProduct(data.*member, options.maximumFrames);
    }

    // Funded metadata grows against the actual INPUT domain; its legacy fixed arena is intentionally zero.
    const auto metadataUnits = metadataBasis.value_or(limits.snapshotBytes);

    return {limits.frame,
            options.maximumFileBytes,
            options.maximumFrames,
            limits.protocol,
            limits.context,
            checkedProduct(metadataUnits, options.maximumFrames),
            data,
            options.maximumFrames,
            checkedProduct(metadataUnits, SNAPSHOT_UNIT_FACTOR)};
}

protocol::TapeReader fixedReader(const core::LocalSchema &schema, protocol::LiveLimits limits,
                                 TapeSourceOptions options, bool byteFrames,
                                 protocol::detail::SourceFrameStorage *storage, core::LocalSchema *preparedSchema,
                                 protocol::detail::SourceTapeMetadata *metadata,
                                 std::optional<std::size_t> metadataBasis = {}) {
    if (byteFrames) {
        const auto body = limits.frame.maximumBodyBytes;
        const auto payload = body == 0 ? 0 : body - 1;
        std::size_t maximumFields = 0;

        for (const auto &record : schema.records())
            maximumFields = std::max(maximumFields, record.fields.size());

        if (metadata) {
            limits.data =
                protocol::detail::sourceDataLimits(limits.data, payload, limits.context.bindings.fields, maximumFields);
        } else {
            const auto rows = payload / 2;
            const auto attempts = rows + 1;
            auto &data = limits.data;
            data.payloadBytes = data.symbol.inputBytes = payload;
            data.processedRecords = attempts;
            data.emittedRecords = data.ownedFieldTimeRecords = rows;
            data.wireFields = checkedProduct(attempts, limits.context.bindings.fields);
            data.emittedValues = checkedProduct(rows, maximumFields);
            data.ownedSymbolUnits = checkedProduct(rows, data.symbol.codeUnits);
            data.fieldBytes = data.fieldUnits = data.payloadEncodedBytes = data.payloadWorkBytes = payload;
            data.ownedFieldUnits = std::max(data.ownedFieldUnits, payload);
            data.ownedPayloadBytes = std::max(data.ownedPayloadBytes, payload);
        }
    }

    return protocol::detail::TapeEventBridge::makeFixedSchemaReader(
        schema, readerLimits(limits, options, metadataBasis), limits.data, limits.fieldTime, storage, preparedSchema,
        metadata);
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

Diagnostic inputPressure(core::detail::RecordBlockError failure, std::string_view stage) noexcept {
    Diagnostic diagnostic{ErrorCode::RESOURCE_LIMIT, stage};
    diagnostic.receivingResource =
        ReceivingResourceRefusal{ReceivingResourceDomain::INPUT, failure == core::detail::RecordBlockError::WOULD_BLOCK
                                                                     ? ReceivingResourceCause::OCCUPIED
                                                                     : ReceivingResourceCause::OVERSIZED};

    return diagnostic;
}

protocol::detail::TapeEventBridge makeBridge(protocol::LiveLimits limits, protocol::LiveWork &work,
                                             TapeSourceInput *input) {
    auto bridge = input ? protocol::detail::TapeEventBridge::create(limits, work, input->inputBudget)
                        : protocol::detail::TapeEventBridge::create(limits, work);

    if (!bridge) {
        if (input && bridge.error() == protocol::LiveError::RESOURCE_LIMIT)
            throw Error(inputPressure(limits.owners ? core::detail::RecordBlockError::WOULD_BLOCK
                                                    : core::detail::RecordBlockError::CAPACITY_EXCEEDED,
                                      "tape-epoch"));

        throw Error(bridgeFailure(bridge.error()));
    }

    return std::move(*bridge);
}
} // namespace

TapeFileSource::TapeFileSource(const std::filesystem::path &path, TapeSourceOptions options,
                               const core::LocalSchema &schema, protocol::LiveLimits limits,
                               core::SubscriptionFamily family, protocol::LiveWork &work,
                               std::optional<std::size_t> decodedFrameBytes, TapeSourceInput *input) try
    : file_(input ? std::nullopt : std::optional{openFile(path, options.maximumFileBytes)}),
      native_([&]() -> std::optional<TapeInputFile> {
          if (!input)
              return std::nullopt;

          if (!decodedFrameBytes || !*decodedFrameBytes || !input->copy.origin ||
              !input->copy.schema.sharesIdentityWith(schema) ||
              !input->copy.backing.belongsTo(input->inputBudget.state()) ||
              !core::detail::validateSchemaCopy(input->copy.schema, limits.context.schema))
              throw Error({ErrorCode::INVALID_ARGUMENT, "tape-source-owner"});

          return TapeInputFile::open(path, options.maximumFileBytes);
      }()),
      frameStorage_([&]() -> std::optional<protocol::detail::SourceFrameStorage> {
          if (!input)
              return {};

          const auto fixed = core::detail::recordByteSum(input->fixedBytes, input->copy.backing.size());

          return std::optional<protocol::detail::SourceFrameStorage>(
              std::in_place, input->inputBudget.state(),
              core::detail::recordByteSum(fixed, protocol::detail::TapeEventBridge::sourceEpochBytes()));
      }()),
      metadata_([&]() -> std::optional<protocol::detail::SourceTapeMetadata> {
          if (frameStorage_)
              return std::optional<protocol::detail::SourceTapeMetadata>(std::in_place, *frameStorage_);

          return {};
      }()),
      reader_([&]() -> protocol::TapeReader {
          if (!input)
              return fixedReader(schema, limits, options, decodedFrameBytes.has_value(), nullptr, nullptr, nullptr);

          // Transfer declarations with their credit only after the framing sidecar has been admitted.
          auto prepared = std::move(input->copy);
          schemaBacking_ = std::move(prepared.backing);
          schemaOrigin_ = std::move(prepared.origin);

          return fixedReader(prepared.schema, limits, options, true, &*frameStorage_, &prepared.schema, &*metadata_,
                             input->inputBudget.state()->capacity);
      }()),
      bridge_(makeBridge(limits, work, input)), clock_(options), decodedFrameBytes_(decodedFrameBytes),
      maximumBytes_(options.maximumFileBytes),
      familyMessage_(family == core::SubscriptionFamily::TICKER    ? TICKER_DATA
                     : family == core::SubscriptionFamily::HISTORY ? HISTORY_DATA
                                                                   : STREAM_DATA) {
} catch (core::detail::RecordBlockError failure) {
    throw Error(inputPressure(failure, "tape-source-initialization"));
}

std::expected<void, Diagnostic> TapeFileSource::read(protocol::LiveWork &work) {
    if (nativeEof_ || (file_ && file_->eof())) {
        return {};
    }

    const auto count = std::min(bytes_.size(), maximumBytes_ - readBytes_);
    const auto charge = std::max(count, std::size_t{1});

    if (work.operations == 0 || charge > work.bytes) {
        return std::unexpected(Diagnostic{ErrorCode::WORK_LIMIT, "tape-file-read"});
    }

    --work.operations;
    work.bytes -= charge;

    if (native_) {
        auto received = native_->read(std::span(bytes_).first(count ? count : 1));

        if (!received)
            return std::unexpected(received.error());

        if (count == 0 && *received != 0)
            return std::unexpected(Diagnostic{ErrorCode::RESOURCE_LIMIT, "tape-file-size"});

        first_ = 0;
        last_ = *received;
        readBytes_ += last_;
        nativeEof_ = last_ == 0;

        return {};
    }

    if (count == 0) {
        if (file_->peek() != std::char_traits<char>::eof()) {
            return std::unexpected(Diagnostic{ErrorCode::RESOURCE_LIMIT, "tape-file-size"});
        }
    } else {
        file_->read(reinterpret_cast<char *>(bytes_.data()), static_cast<std::streamsize>(count));
    }

    if (file_->bad() || (file_->fail() && !file_->eof())) {
        return std::unexpected(Diagnostic{ErrorCode::TAPE_IO_FAILURE, "tape-file-read"});
    }

    first_ = 0;
    last_ = count == 0 ? 0 : static_cast<std::size_t>(file_->gcount());
    readBytes_ += last_;

    return {};
}

std::expected<std::optional<protocol::LiveEvent>, Diagnostic>
TapeFileSource::next(protocol::LiveWork &work, std::chrono::steady_clock::time_point now) {
    if (stopped_ || !clock_.ready(now)) {
        return std::optional<protocol::LiveEvent>{};
    }

    if (!pending_ && !framed_ && !decoded_) {
        if (first_ == last_ && !retryFrame_) {
            const auto filled = read(work);

            if (!filled) {
                return std::unexpected(filled.error());
            }
        }

        if (first_ == last_ && !retryFrame_ && (nativeEof_ || (file_ && file_->eof()))) {
            if (bridge_.finish(reader_, metadata_ ? &*metadata_ : nullptr) != protocol::TapeStatus::FINISHED) {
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
        protocol::detail::SourceFrameResult funded;
        auto input = bridge_.frame(reader_, std::span(bytes_).subspan(first_, last_ - first_),
                                   frameStorage_ ? &*frameStorage_ : nullptr, &funded);
        first_ += input.accepted;
        work.bytes -= input.accepted;
        retryFrame_ = funded.pressure.has_value();

        if (funded.pressure) {
            return std::unexpected(inputPressure(*funded.pressure, "tape-frame"));
        }

        if (input.status == protocol::TapeStatus::FAILED) {
            return std::unexpected(readerFailure(reader_.diagnostic()));
        }

        if (!input.frame) {
            return std::optional<protocol::LiveEvent>{};
        }

        payloadBacking_ = std::move(funded.payload);
        framed_.emplace(std::move(input));
    }

    if (framed_) {
        const auto type = framed_->frame->type;
        const bool data = type == RAW_DATA || type == TICKER_DATA || type == STREAM_DATA || type == HISTORY_DATA;
        const bool selected = type == RAW_DATA || type == familyMessage_;

        if (decodedFrameBytes_ && data) {
            auto event = bridge_.decodeData(
                reader_, *framed_->frame, type == RAW_DATA ? familyMessage_ : *type, *decodedFrameBytes_, work,
                frameStorage_ ? std::optional{frameStorage_->decodedCapacity(payloadBacking_.size())} : std::nullopt,
                metadata_ ? &*metadata_ : nullptr);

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
            struct Candidate {
                protocol::detail::SourceTapeMetadata *metadata;

                ~Candidate() {
                    if (metadata)
                        metadata->endCandidate();
                }
            } candidate{metadata_ ? &*metadata_ : nullptr};

            if (metadata_) {
                const auto payload = framed_->frame->payload.size();

                if (!work.operations || work.bytes < payload) {
                    Diagnostic failure{ErrorCode::WORK_LIMIT, "tape-metadata-work"};
                    failure.receivingResource = ReceivingResourceRefusal{ReceivingResourceDomain::INPUT,
                                                                         ReceivingResourceCause::WORK_EXHAUSTED};

                    return std::unexpected(failure);
                }

                --work.operations;
                work.bytes -= payload;
                metadata_->setPayloadBytes(payloadBacking_.size());
                metadata_->beginCandidate(*decodedFrameBytes_);
            }

            try {
                bridge_.dispatchFramed(reader_, *framed_, metadata_ ? &*metadata_ : nullptr);
            } catch (core::detail::RecordBlockError failure) {
                return std::unexpected(inputPressure(failure, "tape-metadata"));
            }

            if (framed_->status == protocol::TapeStatus::FAILED)
                return std::unexpected(readerFailure(reader_.diagnostic()));

            if (selected && !framed_->records.empty())
                pending_.emplace(std::move(*framed_));
        }

        framed_.reset();

        if (!pending_)
            payloadBacking_ = {};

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
    payloadBacking_ = {};
    pendingTimingPlanned_ = false;
    clock_.delivered();

    return std::optional<protocol::LiveEvent>(std::move(*event));
}

bool TapeFileSource::setPaused(bool paused, std::chrono::steady_clock::time_point now) noexcept {
    return clock_.setPaused(paused, now);
}

bool TapeFileSource::ready(std::chrono::steady_clock::time_point now) const noexcept {
    return !stopped_ && clock_.ready(now);
}

std::optional<std::chrono::steady_clock::time_point> TapeFileSource::deadline() const noexcept {
    return stopped_ ? std::nullopt : clock_.deadline();
}

bool TapeFileSource::finished() const noexcept {
    return finished_;
}

void TapeFileSource::stop() noexcept {
    stopped_ = true;
    retryFrame_ = false;
    first_ = last_;
    framed_.reset();
    decoded_.reset();
    pending_.reset();
    payloadBacking_ = {};
    native_.reset();

    if (file_ && file_->is_open())
        file_->close();
}

} // namespace org::ttldtor::qdcxx::api::detail
