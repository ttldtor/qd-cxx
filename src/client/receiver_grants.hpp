// Copyright (c) 2026 ttldtor.
// SPDX-License-Identifier: BSL-1.0
#pragma once

#include "../core/shared_record_block.hpp"

namespace org::ttldtor::qdcxx::client::detail {
/** Pure allowances for one logical registration. Native lanes share the same callback capacity. */
struct ReceiverGrants {
    std::shared_ptr<core::detail::RecordByteState> callback;
    std::shared_ptr<core::detail::RecordByteState> retained;
};

/** Stack-owned allowance for the fixed controls of all still-unopened native lanes. */
class ReceiverFixedReservation {
    std::shared_ptr<core::detail::RecordByteState> state_;
    std::size_t remaining_;

    public:
    ReceiverFixedReservation(std::shared_ptr<core::detail::RecordByteState> state, std::size_t bytes)
        : state_(std::move(state)), remaining_(bytes) {
        state_->reserve(bytes);
    }

    ReceiverFixedReservation(const ReceiverFixedReservation &) = delete;
    ReceiverFixedReservation &operator=(const ReceiverFixedReservation &) = delete;

    ~ReceiverFixedReservation() {
        state_->used.fetch_sub(remaining_, std::memory_order_relaxed);
    }

    /** Transfer one measured control to the allocator, which refunds allocation failure or actual deallocation. */
    template <class T, class... Args> std::shared_ptr<T> allocate(Args &&...args) {
        const auto bytes = core::detail::recordControlBytes<T>(std::forward<Args>(args)...);

        if (bytes > remaining_)
            throw core::detail::RecordBlockError::INVALID_RANGE;

        remaining_ -= bytes;

        return std::allocate_shared<T>(core::detail::RecordBlockAllocator<T>{state_, false, true},
                                       std::forward<Args>(args)...);
    }
};

/** One synchronous open attempt; preserve a byte-allocation refusal across the existing receiver error type. */
struct ReceiverGrantOpen {
    const ReceiverGrants &grants;
    std::optional<core::detail::RecordBlockError> failure{};
    ReceiverFixedReservation *fixed = nullptr; ///< Borrowed for this synchronous open only.

    template <class T, class... Args> std::shared_ptr<T> allocate(Args &&...args) const {
        if (fixed)
            return fixed->allocate<T>(std::forward<Args>(args)...);

        return std::allocate_shared<T>(core::detail::RecordBlockAllocator<T>{grants.callback},
                                       std::forward<Args>(args)...);
    }
};
} // namespace org::ttldtor::qdcxx::client::detail
