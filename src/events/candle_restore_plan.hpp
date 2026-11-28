// Copyright (c) 2026 ttldtor.
// SPDX-License-Identifier: BSL-1.0
#pragma once
#include "qd/events/candle_routes.hpp"
#include <algorithm>

namespace org::ttldtor::qdcxx::core::detail {
struct RecordByteState;
}

namespace org::ttldtor::qdcxx::events::detail {
/** One private, explicitly funded projection. The child's detached counters may outlive registration. */
struct CandleFunding {
    const std::shared_ptr<core::detail::RecordByteState> &child;
    std::size_t fixedBytes; ///< Intrinsic backing already used by this live logical registration.
    void check(std::size_t ownScratch, std::size_t next) const;
};

/** Reference parsers returning status without creating exception text for ordinary invalid input. */
std::optional<CandlePrice> tryPrice(std::u16string_view text) noexcept;
bool regularSession(std::u16string_view text) noexcept;
std::optional<CandleAlignment> tryAlignment(std::u16string_view text) noexcept;
std::optional<CandleType> tryCandleType(std::u16string_view text) noexcept;
std::size_t periodNumberUnits(std::u16string_view text) noexcept;

/** A route symbol must be nonempty printable ASCII and start with a literal non-wildcard unit. */
inline bool validPhysicalCandle(std::u16string_view text) noexcept {
    return !text.empty() && text.front() != u'*' && std::ranges::all_of(text, [](char16_t unit) {
        return unit >= 0x20 && unit <= 0x7e;
    });
}

struct CandleRestore {
    static std::expected<CandleSymbol, CandleRouteFailure> restore(const PreparedCandleRoutes &routes,
                                                                   std::int32_t recordId, std::u16string_view physical,
                                                                   const CandleFunding &funding);
    static std::expected<CandleSymbol, CandleRouteFailure> build(std::u16string_view physical,
                                                                 std::optional<CandlePeriod> period,
                                                                 std::optional<CandlePrice> price, std::size_t limit,
                                                                 std::int32_t recordId, const CandleFunding &funding);

    /** Observe the actual coallocation for lifetime qualification without retaining the State. */
    static std::weak_ptr<const void> weakOwner(const CandleSymbol &value) noexcept {
        return value.state_;
    }
};
} // namespace org::ttldtor::qdcxx::events::detail
