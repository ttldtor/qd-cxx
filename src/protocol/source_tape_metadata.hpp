// Copyright (c) 2026 ttldtor.
// SPDX-License-Identifier: BSL-1.0
#pragma once

#include "field_time_binding.hpp"
#include "live_decode.hpp"
#include "source_arena_allocation.hpp"
#include "source_frame_storage.hpp"

namespace org::ttldtor::qdcxx::protocol::detail {

/** A tape stores only the effective, validated descriptor properties and send flags. */
struct SourceTapeDescriptor {
    std::optional<std::pmr::u16string> version, options, time;
    bool explicitTimeNone = false;
    bool explicitRawSend = false;
    bool explicitTickerSend = false;
    bool explicitStreamSend = false;
    bool explicitHistorySend = false;
};

/** Owns each live and staging allocator request under the same INPUT as the frame and its decoder. */
class SourceTapeMetadata final : public std::pmr::memory_resource {
    SourceFrameStorage &framing_;
    std::size_t pendingPayload_ = 0;

    void *do_allocate(std::size_t bytes, std::size_t alignment) override {
        framing_.reserveMetadata(bytes, pendingPayload_);
        try {
            return allocateArenaBlock(bytes, alignment);
        } catch (...) {
            framing_.releaseMetadata(bytes);
            throw;
        }
    }

    void do_deallocate(void *pointer, std::size_t bytes, std::size_t alignment) override {
        releaseArenaBlock(pointer, alignment);
        framing_.releaseMetadata(bytes);
    }

    bool do_is_equal(const std::pmr::memory_resource &other) const noexcept override {
        return this == &other;
    }

    /** Allocator for candidate backing which survives publication. Scratch uses the outer resource directly. */
    class RetainedResource final : public std::pmr::memory_resource {
        SourceTapeMetadata &owner_;
        std::optional<std::size_t> remaining_;

        void *do_allocate(std::size_t bytes, std::size_t alignment) override {
            if (remaining_ && bytes > *remaining_)
                throw core::detail::RecordBlockError::CAPACITY_EXCEEDED;

            auto *pointer = owner_.allocate(bytes, alignment);

            if (remaining_)
                *remaining_ -= bytes;

            return pointer;
        }

        void do_deallocate(void *pointer, std::size_t bytes, std::size_t alignment) override {
            owner_.deallocate(pointer, bytes, alignment);

            if (remaining_)
                *remaining_ += bytes;
        }

        bool do_is_equal(const std::pmr::memory_resource &other) const noexcept override {
            return this == &other;
        }

        public:
        explicit RetainedResource(SourceTapeMetadata &owner) noexcept : owner_(owner) {
        }

        void begin(std::size_t bytes) noexcept {
            remaining_ = bytes;
        }

        void end() noexcept {
            remaining_.reset();
        }
    } retained_;

    public:
    std::optional<SourceTapeDescriptor> descriptor;
    std::pmr::vector<PmrWireRecordDescription> descriptions;
    PmrStreamDataContext context;

    SourceTapeMetadata(const SourceTapeMetadata &) = delete;
    SourceTapeMetadata &operator=(const SourceTapeMetadata &) = delete;

    explicit SourceTapeMetadata(SourceFrameStorage &framing)
        : framing_(framing), retained_(*this), descriptions(&retained_),
          context(core::LocalProfile::BINARY_FIELDS_V1, retained_) {
    }

    std::pmr::memory_resource &retained() noexcept {
        return retained_;
    }

    void beginCandidate(std::size_t bytes) noexcept {
        retained_.begin(bytes);
    }

    void endCandidate() noexcept {
        retained_.end();
    }

    void setPayloadBytes(std::size_t bytes) noexcept {
        pendingPayload_ = bytes;
    }

    /** Local defaults never change in a fixed-schema file, even when a wire record is redefined. */
    void initialize(const core::LocalSchema &schema) {
        context.shapes.reserve(schema.records().size());

        for (const auto &record : schema.records()) {
            context.shapes.emplace_back(*this);
            auto &values = context.shapes.back().values;
            values.reserve(record.fields.size());

            for (const auto &field : record.fields)
                values.emplace_back(static_cast<core::SerialFieldType>(field.serialTypeId), 0);
        }
    }
};

} // namespace org::ttldtor::qdcxx::protocol::detail
