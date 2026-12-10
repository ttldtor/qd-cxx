// Copyright (c) 2026 ttldtor.
// SPDX-License-Identifier: BSL-1.0
#pragma once

#include "../core/shared_record_block.hpp"
#include "../mux/queue_retention.hpp"

#include <array>

namespace org::ttldtor::qdcxx::mux::detail {
struct NativeOpenSlice;
}

namespace org::ttldtor::qdcxx::client::detail {
/** Pure allowances for one logical registration. Native lanes share the same callback capacity. */
struct ReceiverPreOffer;

struct ReceiverGrants {
    std::shared_ptr<core::detail::RecordByteState> callback;
    std::shared_ptr<core::detail::RecordByteState> retained;
    std::shared_ptr<mux::detail::RetainedRegistry> retentionRegistry;
};

/** Stack-owned allowance for the controls and mapper arrays of all still-unopened native lanes. */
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

    /** Split prepaid array backing from this admission into its actual plan owner. */
    core::detail::RecordByteReservation takePlan(std::size_t bytes) {
        if (bytes > remaining_)
            throw core::detail::RecordBlockError::INVALID_RANGE;

        remaining_ -= bytes;

        return core::detail::RecordByteReservation::adopt(state_, bytes);
    }

    /** Transfer one measured control to the allocator, which refunds allocation failure or actual deallocation. */
    template <class T, class... Args> std::shared_ptr<T> allocate(Args &&...args) {
        const auto bytes = core::detail::recordControlBytes<T>(std::forward<Args>(args)...);

        return allocatePriced<T>(bytes, std::forward<Args>(args)...);
    }

    /** Transfer a previously qualified allocator request from the fixed registration reservation. */
    template <class T, class... Args> std::shared_ptr<T> allocatePriced(std::size_t bytes, Args &&...args) {
        if (bytes > remaining_)
            throw core::detail::RecordBlockError::INVALID_RANGE;

        remaining_ -= bytes;

        return std::allocate_shared<T>(core::detail::RecordBlockAllocator<T>{state_, false, true},
                                       std::forward<Args>(args)...);
    }
};

/** Reserve all missing native controls/arrays in one admission before constructing the logical holder.
 * @param fixed Empty destination; constructs the nonmovable stack escrow in place.
 * @param child Shared callback domain of this logical generation.
 * @param selected Stable TICKER, STREAM and HISTORY selections.
 * @param present Whether this logical owner already holds the lane.
 * @param price Exact fixed/control and array backing for one selected lane.
 * @param additionalAll Shared logical holder backing required alongside all selected lanes.
 * @param additionalMissing Unconstructed part of that holder admitted in this attempt.
 */
template <class Selection, class Present, class Price>
std::size_t reserveMissingReceiverLanes(std::optional<ReceiverFixedReservation> &fixed,
                                        const std::shared_ptr<core::detail::RecordByteState> &child,
                                        const std::array<Selection, 3> &selected, Present present, Price price,
                                        std::size_t additionalAll = 0, std::size_t additionalMissing = 0) {
    std::size_t allBytes = additionalAll;
    std::size_t missingBytes = additionalMissing;

    for (std::size_t family = 0; family < selected.size(); ++family) {
        if (!static_cast<bool>(selected[family]))
            continue;

        const auto bytes = price(family);
        allBytes = core::detail::recordByteSum(allBytes, bytes);

        if (!present(family))
            missingBytes = core::detail::recordByteSum(missingBytes, bytes);
    }

    if (allBytes > child->capacity)
        throw core::detail::RecordBlockError::CAPACITY_EXCEEDED;

    fixed.emplace(child, missingBytes);

    return allBytes;
}

/** Keep each successful native lane immediately, including on a subsequent temporary or permanent refusal.
 * @param selected Stable family selections.
 * @param lanes Owning slots of this same logical registration.
 * @param open Open a missing lane; empty denotes an independently fenced queue, exceptions retain their cause.
 * @return Whether every selected lane now has an owner.
 */
template <class Selection, class Lane, class Open>
bool continueReceiverLaneOpens(const std::array<Selection, 3> &selected, std::array<Lane, 3> &lanes, Open open) {
    for (std::size_t family = 0; family < selected.size(); ++family) {
        if (!static_cast<bool>(selected[family]) || lanes[family])
            continue;

        lanes[family] = open(family);

        if (!lanes[family])
            return false;
    }

    return true;
}

/** One synchronous open attempt; preserve a byte-allocation refusal across the existing receiver error type. */
struct ReceiverGrantOpen {
    const ReceiverGrants &grants;
    std::optional<core::detail::RecordBlockError> failure{};
    ReceiverFixedReservation *fixed = nullptr; ///< Borrowed for this synchronous open only.

    std::shared_ptr<ReceiverPreOffer> preparation;       ///< Same paid control as the typed consumer.
    mux::detail::NativeOpenSlice *nativeSlice = nullptr; ///< Borrowed only through this synchronous native open.

    template <class T, class... Args> std::shared_ptr<T> allocate(Args &&...args) const {
        if (fixed)
            return fixed->allocate<T>(std::forward<Args>(args)...);

        return std::allocate_shared<T>(core::detail::RecordBlockAllocator<T>{grants.callback},
                                       std::forward<Args>(args)...);
    }
};
} // namespace org::ttldtor::qdcxx::client::detail
