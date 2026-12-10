// Copyright (c) 2026 ttldtor.
// SPDX-License-Identifier: BSL-1.0
#pragma once

#include "native_family_bytes.hpp"
#include "qd/collectors/history.hpp"

#include <limits>
#include <new>
#include <type_traits>
#include <vector>

namespace org::ttldtor::qdcxx::collectors::detail {
/** Borrowed exclusively by a serialized history collector's vectors, all destroyed before this state. */
struct HistoryArrayFunding {
    NativeCollectorDomains domains;
    const void *generation = nullptr;
    std::size_t fixed = 0;
    std::size_t arrays = 0;
    std::size_t fifoArrays = 0;                 ///< Physical storage in both published and candidate local FIFO arrays.
    std::size_t drainableFifo = 0;              ///< Old backlog which a successful ordinary acknowledgement can retire.
    std::optional<std::size_t> avoidableGrowth; ///< Array total before staging an owner-slot growth avoidable by drain.

    std::size_t fixedMinimum() const {
        auto metadata = arrays - std::min(fifoArrays, drainableFifo);

        if (avoidableGrowth) {
            metadata -= arrays - *avoidableGrowth;
        }

        return core::detail::recordByteSum(fixed, metadata);
    }

    std::optional<core::detail::RecordBlockError> pressure;

    [[noreturn]] void refused(core::detail::RecordBlockError reason) {
        pressure = reason;
        throw HistoryError::RESOURCE_LIMIT;
    }

    HistoryWork *work = nullptr; ///< Installed only while an owner operation can allocate.

    /** Require the complete intrinsic overlap and charge each actual allocation before requesting storage. */
    void admit(std::size_t bytes, std::size_t slots, bool fifo) {
        using core::detail::recordByteSum;

        if (!work || !generation) {
            throw HistoryError::INVALID_STATE;
        }

        std::size_t floor;
        try {
            floor = recordByteSum(fixedMinimum(), nativeSourceMinimum(domains, generation, work->visits));
        } catch (const NativeFrameWorkLimit &) {
            throw HistoryError::WORK_LIMIT;
        } catch (core::detail::RecordBlockError error) {
            refused(error);
        }
        const auto intrinsic = avoidableGrowth ? 0 : fifo ? bytes - std::min(bytes, drainableFifo / 2) : bytes;

        if (floor > domains.resident->capacity || intrinsic > domains.resident->capacity - floor) {
            refused(core::detail::RecordBlockError::CAPACITY_EXCEEDED);
        }

        if (slots > work->visits || bytes > work->bytes) {
            throw HistoryError::WORK_LIMIT;
        }

        work->visits -= slots;
        work->bytes -= bytes;
        const auto paid = domains.resident->tryReserve(bytes);

        if (!paid) {
            refused(core::detail::RecordBlockError::WOULD_BLOCK);
        }

        arrays += bytes;

        if (fifo) {
            fifoArrays += bytes;
        }
    }

    void release(std::size_t bytes, bool fifo) noexcept {
        if (fifo) {
            fifoArrays -= bytes;
        }

        arrays -= bytes;
        domains.resident->used.fetch_sub(bytes, std::memory_order_relaxed);
    }
};

/** An ordinary legacy allocator or a strict allocator for an operational vector. Its state never escapes the owner. */
template <class T> struct HistoryAllocator {
    using value_type = T;
    using propagate_on_container_move_assignment = std::true_type;
    using propagate_on_container_swap = std::true_type;
    HistoryArrayFunding *funding = nullptr;
    bool fifo = false;

    HistoryAllocator() = default;

    explicit HistoryAllocator(HistoryArrayFunding *source, bool paysFifo = false) noexcept
        : funding(source), fifo(paysFifo) {
    }

    template <class U>
    HistoryAllocator(const HistoryAllocator<U> &other) noexcept : funding(other.funding), fifo(other.fifo) {
    }

    [[nodiscard]] T *allocate(std::size_t count) {
        if (!funding) {
            return std::allocator<T>{}.allocate(count);
        }

        static_assert(alignof(T) <= __STDCPP_DEFAULT_NEW_ALIGNMENT__);

        if (count > std::numeric_limits<std::size_t>::max() / sizeof(T)) {
            funding->refused(core::detail::RecordBlockError::SIZE_OVERFLOW);
        }

        const auto bytes = count * sizeof(T);
        funding->admit(bytes, count, fifo);
        try {
            return static_cast<T *>(::operator new(bytes));
        } catch (const std::bad_alloc &) {
            funding->release(bytes, fifo);
            throw HistoryError::ALLOCATION_FAILURE;
        }
    }

    void deallocate(T *pointer, std::size_t count) noexcept {
        if (!funding) {
            std::allocator<T>{}.deallocate(pointer, count);

            return;
        }

        ::operator delete(pointer);
        funding->release(count * sizeof(T), fifo);
    }

    template <class U> bool operator==(const HistoryAllocator<U> &other) const noexcept {
        return funding == other.funding && fifo == other.fifo;
    }
};

template <class T> using HistorySlots = std::vector<T, HistoryAllocator<T>>;

/** Scope all allocating bank operations to the current caller's continuing credits, without retaining them. */
class HistoryArrayTurn {
    HistoryArrayFunding *funding_;
    HistoryWork *previous_;

    public:
    HistoryArrayTurn(HistoryArrayFunding *funding, HistoryWork &work) noexcept
        : funding_(funding), previous_(funding ? std::exchange(funding->work, &work) : nullptr) {
        if (funding && !previous_) {
            funding->pressure.reset();
        }
    }

    ~HistoryArrayTurn() {
        if (funding_) {
            funding_->work = previous_;

            if (!previous_) {
                funding_->drainableFifo = 0;
                funding_->avoidableGrowth.reset();
            }
        }
    }

    HistoryArrayTurn(const HistoryArrayTurn &) = delete;
    HistoryArrayTurn &operator=(const HistoryArrayTurn &) = delete;
};
} // namespace org::ttldtor::qdcxx::collectors::detail
