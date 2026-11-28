// Copyright (c) 2026 ttldtor.
// SPDX-License-Identifier: BSL-1.0
#pragma once

#include <atomic>
#include <cstddef>
#include <memory>

namespace org::ttldtor::qdcxx::core::detail {
struct RecordByteState;
} // namespace org::ttldtor::qdcxx::core::detail

namespace org::ttldtor::qdcxx::mux::detail {
struct RetainedIndex;
enum class RetentionRefusal { NONE, OCCUPIED, OVERSIZED, SCRATCH_OCCUPIED, SCRATCH_OVERSIZED };

/** Pure generation discovery. Only preparations enter the single-writer section. */
struct RetainedRegistry {
    std::weak_ptr<core::detail::RecordByteState> child; ///< Bound once before the first native registration.

    bool matches(const std::shared_ptr<core::detail::RecordByteState> &candidate) const noexcept {
        return candidate && !candidate.owner_before(child) && !child.owner_before(candidate) &&
               child.lock() == candidate;
    }

    std::atomic_flag preparing = ATOMIC_FLAG_INIT;
    std::atomic<std::weak_ptr<RetainedIndex>> active;
};

/** Same generation and isolated work-storage budget for every lane of one generic receiver. */
struct QueueRetention {
    std::shared_ptr<core::detail::RecordByteState> child;
    std::shared_ptr<RetainedRegistry> registry;
    std::shared_ptr<core::detail::RecordByteState> scratch;
    std::size_t scratchFloor = 0; ///< Fixed storage of the active lane, live through every callback.
};
} // namespace org::ttldtor::qdcxx::mux::detail
