// Copyright (c) 2026 ttldtor.
// SPDX-License-Identifier: BSL-1.0
#pragma once
#include "qd/events/candle.hpp"
#include "qd/events/candle_routes.hpp"
#include <algorithm>

namespace org::ttldtor::qdcxx::core::detail {
struct RecordByteState;
enum class RecordBlockError;
class RecordByteReservation;
} // namespace org::ttldtor::qdcxx::core::detail

namespace org::ttldtor::qdcxx::events::detail {
/** Packet-local scratch reuses already reserved bytes. Only a final State detaches credit. */
struct CandlePacketCredit {
    core::detail::RecordByteReservation &loan;
    std::size_t preceding; ///< Backing simultaneously live before this row, excluding previously detached States.
    std::size_t peak = 0;  ///< Maximum simultaneous scratch and final backing within this row.
    bool sealed = false;   ///< A construction pass may consume only the prefix reserved by pricing.
};

struct CandleFieldPrice {
    std::size_t bytes;
    std::size_t symbolUnits;
};

/** One private, explicitly funded projection. The child's detached counters may outlive registration. */
struct CandleFunding {
    const std::shared_ptr<core::detail::RecordByteState> &child;
    std::size_t fixedBytes; ///< Intrinsic backing already used by this live logical registration.
    CandlePacketCredit *packet = nullptr;
    std::optional<core::detail::RecordBlockError> *refusal =
        nullptr; ///< Synchronous status for an explicitly funded routing attempt.
    [[nodiscard]] std::expected<void, core::detail::RecordBlockError> tryCheck(std::size_t ownScratch,
                                                                               std::size_t next) const noexcept;
    [[nodiscard]] bool check(std::size_t ownScratch, std::size_t next) const;

    [[nodiscard]] bool refused() const noexcept {
        return refusal && refusal->has_value();
    }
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
    static std::expected<CandleFieldPrice, CandleRouteFailure> price(const PreparedCandleRoutes &routes,
                                                                     std::int32_t recordId,
                                                                     std::u16string_view physical,
                                                                     const CandleFunding &funding);
    static std::expected<void, MappingError> validate(const PreparedCandle &mapper, BorrowedRecordValueView values,
                                                      std::int32_t flags, std::optional<std::int64_t> removal);

    template <bool Price>
    using Result = std::expected<std::conditional_t<Price, CandleFieldPrice, CandleSymbol>, CandleRouteFailure>;
    template <bool Price>
    static Result<Price> restoreImpl(const PreparedCandleRoutes &routes, std::int32_t recordId,
                                     std::u16string_view physical, const CandleFunding &funding);
    template <bool Price>
    static Result<Price> buildImpl(std::u16string_view physical, std::optional<CandlePeriod> period,
                                   std::optional<CandlePrice> price, std::size_t limit, std::int32_t recordId,
                                   const CandleFunding &funding);
    struct Storage;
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
