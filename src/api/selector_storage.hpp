// Copyright (c) 2026 ttldtor.
// SPDX-License-Identifier: BSL-1.0
#pragma once

#include "../core/shared_record_block.hpp"
#include "qd/api/feed.hpp"

#include <algorithm>
#include <limits>
#include <span>
#include <utility>

namespace org::ttldtor::qdcxx::api::detail {
using DesiredByteState = core::detail::RecordByteState;
using DesiredReservation = core::detail::RecordByteReservation;

[[noreturn]] inline void refuseDesiredBytes(ReceivingResourceCause cause) {
    throw Error({ErrorCode::RESOURCE_LIMIT, "subscription-desired-bytes", 0, 0,
                 ReceivingResourceRefusal{ReceivingResourceDomain::DESIRED_SUBSCRIPTION, cause}});
}

inline std::size_t desiredSum(std::size_t left, std::size_t right) {
    if (right > std::numeric_limits<std::size_t>::max() - left)
        refuseDesiredBytes(ReceivingResourceCause::OVERSIZED);

    return left + right;
}

template <class T> std::size_t desiredArrayBytes(std::size_t count) {
    if (count > std::numeric_limits<std::size_t>::max() / sizeof(T))
        refuseDesiredBytes(ReceivingResourceCause::OVERSIZED);

    return count * sizeof(T);
}

/** Prepay one overlap peak. Backing owners adopt their shares before allocation and refund after destruction. */
class DesiredCredit final {
    std::shared_ptr<DesiredByteState> state_;
    std::size_t remaining_;

    void transfer(std::size_t bytes) noexcept {
        if (bytes > remaining_)
            std::terminate();

        remaining_ -= bytes;
    }

    public:
    DesiredCredit(std::shared_ptr<DesiredByteState> state, std::size_t unavoidable, std::size_t bytes)
        : state_(std::move(state)), remaining_(bytes) {
        if (!state_)
            return;

        if (desiredSum(unavoidable, bytes) > state_->capacity)
            refuseDesiredBytes(ReceivingResourceCause::OVERSIZED);

        if (!state_->tryReserve(bytes))
            refuseDesiredBytes(ReceivingResourceCause::OCCUPIED);
    }

    DesiredCredit(const DesiredCredit &) = delete;
    DesiredCredit &operator=(const DesiredCredit &) = delete;

    ~DesiredCredit() {
        if (state_)
            state_->used.fetch_sub(remaining_, std::memory_order_relaxed);
    }

    DesiredReservation backing(std::size_t bytes) noexcept {
        transfer(bytes);

        return DesiredReservation::adopt(state_, bytes);
    }

    template <class T> std::shared_ptr<T> control() {
        transfer(core::detail::recordControlBytes<T>());

        return std::allocate_shared<T>(core::detail::RecordBlockAllocator<T>{state_, false, true});
    }
};

/** Internal aliases own the entire UTF-16 backing. Normal selector copies always detach their text. */
struct SelectorStorageAccess {
    static SubscriptionSelector alias(SubscriptionSymbolKind kind, std::int32_t source, std::int64_t fromTime,
                                      std::shared_ptr<const char16_t> text, std::size_t length) noexcept {
        SubscriptionSelector result(kind, {}, source, fromTime);
        result.symbol_.emplace<SubscriptionSelector::BankText>(std::move(text), length);

        return result;
    }

    static SubscriptionSelector share(const SubscriptionSelector &symbol) noexcept {
        const auto &slice = std::get<SubscriptionSelector::BankText>(symbol.symbol_);

        return alias(symbol.kind_, symbol.sourceId_, symbol.fromTime_, slice.data, slice.units);
    }
};

struct SelectorTextBank {
    DesiredReservation backing;
    std::vector<char16_t> units;

    std::size_t bytes() const {
        return desiredSum(core::detail::recordControlBytes<SelectorTextBank>(),
                          desiredArrayBytes<char16_t>(units.capacity()));
    }
};

struct SelectorBank {
    DesiredReservation backing;
    std::vector<SubscriptionSelector> values;
    std::vector<std::size_t> positions;
    std::shared_ptr<const SelectorTextBank> text;

    std::size_t bytes() const {
        const auto arrays = desiredSum(desiredArrayBytes<SubscriptionSelector>(values.capacity()),
                                       desiredArrayBytes<std::size_t>(positions.capacity()));

        return desiredSum(desiredSum(core::detail::recordControlBytes<SelectorBank>(), arrays),
                          text ? text->bytes() : 0);
    }
};

/** The accepted order and its sorted-position identity index are captured together in constant time. */
struct DesiredSelectors {
    std::shared_ptr<const SelectorBank> bank;

    std::span<const SubscriptionSelector> view() const noexcept {
        return bank ? std::span<const SubscriptionSelector>(bank->values) : std::span<const SubscriptionSelector>{};
    }

    auto begin() const noexcept {
        return view().begin();
    }

    auto end() const noexcept {
        return view().end();
    }

    std::size_t size() const noexcept {
        return view().size();
    }

    bool empty() const noexcept {
        return view().empty();
    }

    const SubscriptionSelector &operator[](std::size_t i) const noexcept {
        return view()[i];
    }

    std::size_t bytes() const {
        return bank ? bank->bytes() : 0;
    }
};

/** Borrowed validated UTF-16 selector or exact narrow ASCII. No input is retained after the transaction. */
struct DesiredInput {
    SubscriptionSymbolKind kind = SubscriptionSymbolKind::PLAIN;
    std::int32_t source = 0;
    std::int64_t time = 0;
    std::u16string_view text;
    std::string_view ascii;

    static DesiredInput from(const SubscriptionSelector &selector) noexcept {
        return {selector.kind(),
                selector.sourceId().value_or(0),
                selector.fromTime().value_or(0),
                selector.eventSymbol(),
                {}};
    }

    std::size_t size() const noexcept {
        return ascii.empty() ? text.size() : ascii.size();
    }

    char16_t unit(std::size_t i) const noexcept {
        return ascii.empty() ? text[i] : static_cast<unsigned char>(ascii[i]);
    }

    int compare(const DesiredInput &other) const noexcept {
        if (kind != other.kind)
            return kind < other.kind ? -1 : 1;

        if (source != other.source)
            return source < other.source ? -1 : 1;

        if (ascii.empty() && other.ascii.empty())
            return text.compare(other.text);

        const auto common = std::min(size(), other.size());

        for (std::size_t i = 0; i < common; ++i) {
            if (unit(i) != other.unit(i))
                return unit(i) < other.unit(i) ? -1 : 1;
        }

        return size() < other.size() ? -1 : size() != other.size();
    }
};

inline const SubscriptionSelector *findDesired(const DesiredSelectors &set, const DesiredInput &value) noexcept {
    if (!set.bank)
        return nullptr;

    const auto &index = set.bank->positions;
    const auto it = std::lower_bound(index.begin(), index.end(), value, [&](auto i, const auto &key) {
        return DesiredInput::from(set[i]).compare(key) < 0;
    });

    return it != index.end() && DesiredInput::from(set[*it]).compare(value) == 0 ? &set[*it] : nullptr;
}

enum class SymbolMutation { ADD, REMOVE, REPLACE };

/** Synchronous indexed access keeps caller storage borrowed and avoids building a second parsed collection. */
struct DesiredInputs {
    const void *data;
    std::size_t size;
    DesiredInput (*at)(const void *, std::size_t);
};

template <class T, DesiredInput (*Read)(const T &)> DesiredInputs desiredInputs(std::span<const T> inputs) noexcept {
    return {inputs.data(), inputs.size(), [](const void *data, std::size_t i) {
                return Read(static_cast<const T *>(data)[i]);
            }};
}
} // namespace org::ttldtor::qdcxx::api::detail
