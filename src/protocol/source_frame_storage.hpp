// Copyright (c) 2026 ttldtor.
// SPDX-License-Identifier: BSL-1.0
#pragma once

#include <algorithm>

#include "../core/shared_record_block.hpp"
#include "../encoding/compact_limits.hpp"
#include "qd/protocol/frame_reader.hpp"

namespace org::ttldtor::qdcxx::protocol::detail {

/** One framed delivery and its physical payload reservation, destroyed in backing-before-credit order. */
struct SourceFrameResult {
    core::detail::RecordByteReservation payload;
    FeedResult feed{};
    std::optional<core::detail::RecordBlockError> pressure;

    SourceFrameResult() = default;
    SourceFrameResult(SourceFrameResult &&) noexcept = default;

    SourceFrameResult &operator=(SourceFrameResult &&other) noexcept {
        if (this != &other) {
            feed = std::move(other.feed);
            payload = std::move(other.payload);
            pressure = other.pressure;
        }

        return *this;
    }
};

/** Elastic framing sidecar. The owning source destroys the reader before its sidecar. */
class SourceFrameStorage {
    using Credit = core::detail::RecordByteReservation;
    friend class SourceTapeMetadata;
    friend class ::org::ttldtor::qdcxx::protocol::FrameReader;
    static constexpr auto PREFIX_BYTES = encoding::detail::MAX_COMPACT_LONG_BYTES;
    Credit prefix_;
    Credit body_;
    std::shared_ptr<core::detail::RecordByteState> physical_;
    std::size_t fixedBytes_; ///< Permanently resident source requests, including the prefix.
    std::unique_ptr<std::byte[]> savedPrefix_;
    const FrameReader *reader_ = nullptr; ///< The unique nonmovable reader funded by this sidecar.

    /** Classify the indivisible current-frame overlap separately from external reservations. */
    [[nodiscard]] std::expected<void, core::detail::RecordBlockError> admit(std::size_t bytes) const noexcept {
        if (bytes > physical_->capacity - fixedBytes_ - body_.size())
            return std::unexpected(core::detail::RecordBlockError::CAPACITY_EXCEEDED);

        return physical_->tryReserve(bytes);
    }

    void reserveMetadata(std::size_t bytes, std::size_t payload) {
        if (bytes > decodedCapacity(payload))
            throw core::detail::RecordBlockError::CAPACITY_EXCEEDED;

        physical_->reserve(bytes);
        fixedBytes_ += bytes;
    }

    void releaseMetadata(std::size_t bytes) noexcept {
        fixedBytes_ -= bytes;
        physical_->used.fetch_sub(bytes, std::memory_order_relaxed);
    }

    /** Admit prefix plus declared body while retaining the smaller prefix allocation for reuse. */
    [[nodiscard]] bool grow(FrameReader &reader, std::size_t target, SourceFrameResult &result) {
        if (target <= reader.storageBytes_)
            return true;

        const auto admitted = admit(target);

        if (!admitted) {
            result.pressure = admitted.error();

            return false;
        }

        auto credit = Credit::adopt(physical_, target);
        auto storage = std::make_unique_for_overwrite<std::byte[]>(target);
        std::copy_n(reader.storage_.get(), reader.pendingBytes_, storage.get());
        savedPrefix_ = std::move(reader.storage_);
        reader.storage_ = std::move(storage);
        reader.storageBytes_ = target;
        body_ = std::move(credit);

        return true;
    }

    /** Return the paid prefix buffer and relinquish the actual body allocation. */
    void releaseBody(FrameReader &reader) noexcept {
        if (savedPrefix_) {
            reader.storage_ = std::move(savedPrefix_);
            reader.storageBytes_ = PREFIX_BYTES;
            body_ = {};
        }
    }

    public:
    SourceFrameStorage(std::shared_ptr<core::detail::RecordByteState> physical, std::size_t permanentBytes)
        : physical_(std::move(physical)), fixedBytes_(core::detail::recordByteSum(permanentBytes, PREFIX_BYTES)) {
        if (fixedBytes_ > physical_->capacity)
            throw core::detail::RecordBlockError::CAPACITY_EXCEEDED;

        prefix_ = Credit(physical_, PREFIX_BYTES);
    }

    /** @return Absolute mandatory source backing, including current metadata and its reusable prefix. */
    [[nodiscard]] std::size_t fixedBytes() const noexcept {
        return fixedBytes_;
    }

    /** Bytes available for the decoded owner when this source and its completed wire payload are alone. */
    [[nodiscard]] std::size_t decodedCapacity(std::size_t payloadBytes) const noexcept {
        const auto available = physical_->capacity - fixedBytes_;

        return payloadBytes <= available ? available - payloadBytes : 0;
    }

    /** Follow the current peer snapshot in the source's unavoidable INPUT floor. */
    void replaceSnapshotBacking(std::size_t oldBytes, std::size_t newBytes) noexcept {
        fixedBytes_ = fixedBytes_ - oldBytes + newBytes;
    }

    /** Construct into final storage without copying/moving the nonmovable reader. */
    [[nodiscard]] FrameReader reader(FrameLimits limits) {
        return FrameReader(limits, this);
    }

    [[nodiscard]] std::unique_ptr<FrameReader> allocatedReader(FrameLimits limits) {
        return std::unique_ptr<FrameReader>(new FrameReader(limits, this));
    }

    /** Extract one frame. Pressure preserves accepted bytes and allows retry with the remaining suffix. */
    [[nodiscard]] SourceFrameResult read(FrameReader &reader, std::span<const std::byte> input) {
        SourceFrameResult result;

        if (!physical_ || reader_ != &reader) {
            result.pressure = core::detail::RecordBlockError::WRONG_CONTEXT;

            return result;
        }

        result.feed = reader.feedImpl(input, this, &result);

        return result;
    }
};

} // namespace org::ttldtor::qdcxx::protocol::detail
