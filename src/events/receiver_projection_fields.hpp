// Copyright (c) 2026 ttldtor.
// SPDX-License-Identifier: BSL-1.0
#pragma once
#include "market_event_symbols.hpp"
#include "qd/events/event_mapping.hpp"
#include <cstddef>
#include <expected>
#include <initializer_list>
#include <limits>
#include <optional>
#include <span>
#include <string_view>
#include <type_traits>
#include <variant>

namespace org::ttldtor::qdcxx::events {
enum class DerivedOrderRole;
struct AttachmentEventLimits;
class PreparedAnalyticOrder;
class PreparedDerivedOrder;
class PreparedGreeks;
class PreparedMarketMaker;
class PreparedMessage;
class PreparedConfiguration;
class PreparedNuamOrder;
class PreparedNuamTrade;
class PreparedOptionSale;
class PreparedOrder;
class PreparedOrderImbalance;
class PreparedOtcMarketsOrder;
class PreparedProfile;
class PreparedQuote;
class PreparedSeries;
class PreparedSpreadOrder;
class PreparedSummary;
class PreparedTextMessage;
class PreparedTextConfiguration;
class PreparedTheoPrice;
class PreparedTimeAndSale;
class PreparedNuamTimeAndSale;
class PreparedTrade;
class PreparedTradeETH;
class PreparedUnderlying;

namespace detail {
/** Geometry failures after ordinary mapping validation. */
enum class ProjectionPricingError {
    UNSUPPORTED_PROFILE, ///< The compiled ABI has no qualified allocator geometry.
    SIZE_OVERFLOW        ///< A single request or their sum is unrepresentable.
};
/** The original mapper refusal or a geometry failure after successful validation. */
using ProjectionFieldFailure = std::variant<MappingError, ProjectionPricingError>;
/** Final owned-field allocator element bytes, excluding DTO storage and alignment overhead. */
using ProjectionFieldPrice = std::expected<std::size_t, ProjectionFieldFailure>;
/** @tparam Price Select allocation-free pricing or ordinary DTO construction.
 * @tparam Event Concrete owning output of the mapper.
 */
template <bool Price, class Event>
using ProjectionResult = std::conditional_t<Price, ProjectionFieldPrice, std::expected<Event, MappingError>>;

/** @param primary Exact normalized or literal operation used by the mapper.
 * @return Compiled-profile allocator element bytes, or an unrepresentable request.
 */
inline std::optional<std::size_t>
fieldRequest(owned_fields::Profile, const market_symbols::detail::BorrowedMarketSymbolConstruction &primary) noexcept {
    return primary.allocatorRequest();
}

/** @param profile Qualified compiled allocator profile.
 * @param text Borrowed nullable text for a fresh range constructor.
 * @return Exact allocator element bytes, or an unrepresentable request.
 */
inline std::optional<std::size_t> fieldRequest(owned_fields::Profile profile,
                                               std::optional<std::u16string_view> text) noexcept {
    return owned_fields::textRequest(profile, text ? text->size() : 0);
}

/** @param profile Qualified compiled allocator profile.
 * @param packed Signed packed ShortString, already decoded into inline storage.
 * @return Exact allocator element bytes, or an unrepresentable request.
 */
inline std::optional<std::size_t> fieldRequest(owned_fields::Profile profile,
                                               const owned_fields::PackedShortString &packed) noexcept {
    return owned_fields::textRequest(profile, packed.size());
}

/** @param profile Qualified compiled allocator profile.
 * @param bytes Borrowed opaque body, preserving null and present-empty.
 * @return Exact allocator element bytes, or an unrepresentable request.
 */
inline std::optional<std::size_t> fieldRequest(owned_fields::Profile profile,
                                               std::optional<std::span<const std::byte>> bytes) noexcept {
    return owned_fields::byteRequest(profile, bytes ? bytes->size() : 0);
}

/** @param total Already qualified live element bytes.
 * @param request Next request in construction order.
 * @return Checked live total or size overflow.
 */
inline ProjectionFieldPrice addFieldRequest(std::size_t total, std::optional<std::size_t> request) noexcept {
    if (!request || *request > std::numeric_limits<std::size_t>::max() - total) {
        return std::unexpected(ProjectionPricingError::SIZE_OVERFLOW);
    }

    return total + *request;
}

/** @tparam Fields Actual borrowed or inline owning-field operands.
 * @param fields Operands in allocation order, with no owning backing constructed.
 * @return Allocator element bytes of the complete DTO field backing, or a geometry refusal.
 */
template <class... Fields> ProjectionFieldPrice priceFields(const Fields &...fields) noexcept {
    const auto profile = owned_fields::buildProfile();

    if (profile == owned_fields::Profile::UNKNOWN) {
        return std::unexpected(ProjectionPricingError::UNSUPPORTED_PROFILE);
    }

    std::size_t total = 0;

    for (const auto request : {fieldRequest(profile, fields)...}) {
        const auto added = addFieldRequest(total, request);

        if (!added) {
            return added;
        }

        total = *added;
    }

    return total;
}

/** @param total Already qualified field backing inherited from the base DTO.
 * @param texts Actual nullable extension fields in output order.
 * @return Combined allocator element bytes or size overflow.
 */
inline ProjectionFieldPrice priceAdditionalFields(std::size_t total,
                                                  std::span<const std::optional<std::u16string_view>> texts) noexcept {
    const auto profile = owned_fields::buildProfile();

    for (const auto text : texts) {
        const auto added = addFieldRequest(total, fieldRequest(profile, text));

        if (!added) {
            return added;
        }

        total = *added;
    }

    return total;
}

/** Synchronous borrowed-input pricing. Each overload has the same validation and selected operands as mapView. */
struct ProjectionFieldAccess {
    /** Borrowed mapping implementation specialized beside each concrete projection.
     * @tparam Prepared Exact immutable native or derived mapper.
     */
    template <class Prepared> struct Mapper;

    /** @param prepared Immutable native or derived mapper with its actual property selections.
     * @param symbol Borrowed physical symbol used by the prepared mapper.
     * @param values Immutable record context and field views, valid through return.
     * @param limits Finite output limits of the actual route.
     * @param eventTime Independent event metadata in milliseconds.
     * @param eventFlags Actual indexed delivery flags.
     * @return Qualified field backing bytes, original mapping refusal or geometry failure.
     */
    static ProjectionFieldPrice price(const PreparedAnalyticOrder &prepared, std::u16string_view symbol,
                                      BorrowedRecordValueView values, EventValueLimits limits,
                                      std::int64_t eventTime = 0, std::int32_t eventFlags = 0);
    /** @param prepared Immutable native or derived mapper with its actual property selections.
     * @param symbol Borrowed physical symbol used by the prepared mapper.
     * @param values Immutable record context and field views, valid through return.
     * @param role Actual separate or unitary derived delegate selected by the receiver.
     * @param limits Finite output limits of the actual route.
     * @param eventTime Independent event metadata in milliseconds.
     * @param eventFlags Actual indexed delivery flags.
     * @param indexedRemovalTime Optional physical removal identity for the retained indexed layout.
     * @return Qualified field backing bytes, original mapping refusal or geometry failure.
     */
    static ProjectionFieldPrice price(const PreparedDerivedOrder &prepared, std::u16string_view symbol,
                                      BorrowedRecordValueView values, DerivedOrderRole role, EventValueLimits limits,
                                      std::int64_t eventTime = 0, std::int32_t eventFlags = 0,
                                      std::optional<std::int64_t> indexedRemovalTime = std::nullopt);
    /** @param prepared Immutable native or derived mapper with its actual property selections.
     * @param symbol Borrowed physical symbol used by the prepared mapper.
     * @param values Immutable record context and field views, valid through return.
     * @param symbolUnits Finite symbol unit allowance of the actual route.
     * @param eventTime Independent event metadata in milliseconds.
     * @param eventFlags Actual indexed delivery flags.
     * @param indexedRemovalTime Optional physical removal identity for the retained indexed layout.
     * @return Qualified field backing bytes, original mapping refusal or geometry failure.
     */
    static ProjectionFieldPrice price(const PreparedGreeks &prepared, std::u16string_view symbol,
                                      BorrowedRecordValueView values, std::size_t symbolUnits,
                                      std::int64_t eventTime = 0, std::int32_t eventFlags = 0,
                                      std::optional<std::int64_t> indexedRemovalTime = std::nullopt);
    /** @param prepared Immutable native or derived mapper with its actual property selections.
     * @param symbol Borrowed physical symbol used by the prepared mapper.
     * @param values Immutable record context and field views, valid through return.
     * @param limits Finite output limits of the actual route.
     * @param eventTime Independent event metadata in milliseconds.
     * @param eventFlags Actual indexed delivery flags.
     * @param indexedRemovalTime Optional physical removal identity for the retained indexed layout.
     * @return Qualified field backing bytes, original mapping refusal or geometry failure.
     */
    static ProjectionFieldPrice price(const PreparedMarketMaker &prepared, std::u16string_view symbol,
                                      BorrowedRecordValueView values, EventValueLimits limits,
                                      std::int64_t eventTime = 0, std::int32_t eventFlags = 0,
                                      std::optional<std::int64_t> indexedRemovalTime = std::nullopt);
    /** @param prepared Immutable native or derived mapper with its actual property selections.
     * @param symbol Borrowed physical symbol used by the prepared mapper.
     * @param values Immutable record context and field views, valid through return.
     * @param limits Finite output limits of the actual route.
     * @param eventTime Independent event metadata in milliseconds.
     * @return Qualified field backing bytes, original mapping refusal or geometry failure.
     */
    static ProjectionFieldPrice price(const PreparedMessage &prepared, std::u16string_view symbol,
                                      BorrowedRecordValueView values, AttachmentEventLimits limits,
                                      std::int64_t eventTime = 0);
    /** @copydoc price(const PreparedMessage &, std::u16string_view, BorrowedRecordValueView, AttachmentEventLimits,
     * std::int64_t) */
    static ProjectionFieldPrice price(const PreparedConfiguration &prepared, std::u16string_view symbol,
                                      BorrowedRecordValueView values, AttachmentEventLimits limits,
                                      std::int64_t eventTime = 0);
    /** @copydoc price(const PreparedAnalyticOrder &, std::u16string_view, BorrowedRecordValueView, EventValueLimits,
     * std::int64_t, std::int32_t) */
    static ProjectionFieldPrice price(const PreparedNuamOrder &prepared, std::u16string_view symbol,
                                      BorrowedRecordValueView values, EventValueLimits limits,
                                      std::int64_t eventTime = 0, std::int32_t eventFlags = 0);
    /** @param prepared Immutable native or derived mapper with its actual property selections.
     * @param symbol Borrowed physical symbol used by the prepared mapper.
     * @param values Immutable record context and field views, valid through return.
     * @param symbolUnits Finite symbol unit allowance of the actual route.
     * @param eventTime Independent event metadata in milliseconds.
     * @return Qualified field backing bytes, original mapping refusal or geometry failure.
     */
    static ProjectionFieldPrice price(const PreparedNuamTrade &prepared, std::u16string_view symbol,
                                      BorrowedRecordValueView values, std::size_t symbolUnits,
                                      std::int64_t eventTime = 0);
    /** @copydoc price(const PreparedMarketMaker &, std::u16string_view, BorrowedRecordValueView, EventValueLimits,
     * std::int64_t, std::int32_t, std::optional<std::int64_t>) */
    static ProjectionFieldPrice price(const PreparedOptionSale &prepared, std::u16string_view symbol,
                                      BorrowedRecordValueView values, EventValueLimits limits,
                                      std::int64_t eventTime = 0, std::int32_t eventFlags = 0,
                                      std::optional<std::int64_t> indexedRemovalTime = std::nullopt);
    /** @copydoc price(const PreparedAnalyticOrder &, std::u16string_view, BorrowedRecordValueView, EventValueLimits,
     * std::int64_t, std::int32_t) */
    static ProjectionFieldPrice price(const PreparedOrder &prepared, std::u16string_view symbol,
                                      BorrowedRecordValueView values, EventValueLimits limits,
                                      std::int64_t eventTime = 0, std::int32_t eventFlags = 0);
    /** @param prepared Immutable native or derived mapper with its actual property selections.
     * @param symbol Borrowed physical symbol used by the prepared mapper.
     * @param values Immutable record context and field views, valid through return.
     * @param limits Finite output limits of the actual route.
     * @param eventTime Independent event metadata in milliseconds.
     * @return Qualified field backing bytes, original mapping refusal or geometry failure.
     */
    static ProjectionFieldPrice price(const PreparedOrderImbalance &prepared, std::u16string_view symbol,
                                      BorrowedRecordValueView values, EventValueLimits limits,
                                      std::int64_t eventTime = 0);
    /** @copydoc price(const PreparedAnalyticOrder &, std::u16string_view, BorrowedRecordValueView, EventValueLimits,
     * std::int64_t, std::int32_t) */
    static ProjectionFieldPrice price(const PreparedOtcMarketsOrder &prepared, std::u16string_view symbol,
                                      BorrowedRecordValueView values, EventValueLimits limits,
                                      std::int64_t eventTime = 0, std::int32_t eventFlags = 0);
    /** @copydoc price(const PreparedOrderImbalance &, std::u16string_view, BorrowedRecordValueView, EventValueLimits,
     * std::int64_t) */
    static ProjectionFieldPrice price(const PreparedProfile &prepared, std::u16string_view symbol,
                                      BorrowedRecordValueView values, EventValueLimits limits,
                                      std::int64_t eventTime = 0);
    /** @copydoc price(const PreparedNuamTrade &, std::u16string_view, BorrowedRecordValueView, std::size_t,
     * std::int64_t) */
    static ProjectionFieldPrice price(const PreparedQuote &prepared, std::u16string_view symbol,
                                      BorrowedRecordValueView values, std::size_t symbolUnits,
                                      std::int64_t eventTime = 0);
    /** @param prepared Immutable native or derived mapper with its actual property selections.
     * @param symbol Borrowed physical symbol used by the prepared mapper.
     * @param values Immutable record context and field views, valid through return.
     * @param symbolUnits Finite symbol unit allowance of the actual route.
     * @param eventTime Independent event metadata in milliseconds.
     * @param eventFlags Actual indexed delivery flags.
     * @return Qualified field backing bytes, original mapping refusal or geometry failure.
     */
    static ProjectionFieldPrice price(const PreparedSeries &prepared, std::u16string_view symbol,
                                      BorrowedRecordValueView values, std::size_t symbolUnits,
                                      std::int64_t eventTime = 0, std::int32_t eventFlags = 0);
    /** @copydoc price(const PreparedAnalyticOrder &, std::u16string_view, BorrowedRecordValueView, EventValueLimits,
     * std::int64_t, std::int32_t) */
    static ProjectionFieldPrice price(const PreparedSpreadOrder &prepared, std::u16string_view symbol,
                                      BorrowedRecordValueView values, EventValueLimits limits,
                                      std::int64_t eventTime = 0, std::int32_t eventFlags = 0);
    /** @copydoc price(const PreparedNuamTrade &, std::u16string_view, BorrowedRecordValueView, std::size_t,
     * std::int64_t) */
    static ProjectionFieldPrice price(const PreparedSummary &prepared, std::u16string_view symbol,
                                      BorrowedRecordValueView values, std::size_t symbolUnits,
                                      std::int64_t eventTime = 0);
    /** @copydoc price(const PreparedOrderImbalance &, std::u16string_view, BorrowedRecordValueView, EventValueLimits,
     * std::int64_t) */
    static ProjectionFieldPrice price(const PreparedTextMessage &prepared, std::u16string_view symbol,
                                      BorrowedRecordValueView values, EventValueLimits limits,
                                      std::int64_t eventTime = 0);
    /** @copydoc price(const PreparedOrderImbalance &, std::u16string_view, BorrowedRecordValueView, EventValueLimits,
     * std::int64_t) */
    static ProjectionFieldPrice price(const PreparedTextConfiguration &prepared, std::u16string_view symbol,
                                      BorrowedRecordValueView values, EventValueLimits limits,
                                      std::int64_t eventTime = 0);
    /** @copydoc price(const PreparedGreeks &, std::u16string_view, BorrowedRecordValueView, std::size_t, std::int64_t,
     * std::int32_t, std::optional<std::int64_t>) */
    static ProjectionFieldPrice price(const PreparedTheoPrice &prepared, std::u16string_view symbol,
                                      BorrowedRecordValueView values, std::size_t symbolUnits,
                                      std::int64_t eventTime = 0, std::int32_t eventFlags = 0,
                                      std::optional<std::int64_t> indexedRemovalTime = std::nullopt);
    /** @copydoc price(const PreparedMarketMaker &, std::u16string_view, BorrowedRecordValueView, EventValueLimits,
     * std::int64_t, std::int32_t, std::optional<std::int64_t>) */
    static ProjectionFieldPrice price(const PreparedTimeAndSale &prepared, std::u16string_view symbol,
                                      BorrowedRecordValueView values, EventValueLimits limits,
                                      std::int64_t eventTime = 0, std::int32_t eventFlags = 0,
                                      std::optional<std::int64_t> indexedRemovalTime = std::nullopt);
    /** @copydoc price(const PreparedMarketMaker &, std::u16string_view, BorrowedRecordValueView, EventValueLimits,
     * std::int64_t, std::int32_t, std::optional<std::int64_t>) */
    static ProjectionFieldPrice price(const PreparedNuamTimeAndSale &prepared, std::u16string_view symbol,
                                      BorrowedRecordValueView values, EventValueLimits limits,
                                      std::int64_t eventTime = 0, std::int32_t eventFlags = 0,
                                      std::optional<std::int64_t> indexedRemovalTime = std::nullopt);
    /** @copydoc price(const PreparedNuamTrade &, std::u16string_view, BorrowedRecordValueView, std::size_t,
     * std::int64_t) */
    static ProjectionFieldPrice price(const PreparedTrade &prepared, std::u16string_view symbol,
                                      BorrowedRecordValueView values, std::size_t symbolUnits,
                                      std::int64_t eventTime = 0);
    /** @copydoc price(const PreparedNuamTrade &, std::u16string_view, BorrowedRecordValueView, std::size_t,
     * std::int64_t) */
    static ProjectionFieldPrice price(const PreparedTradeETH &prepared, std::u16string_view symbol,
                                      BorrowedRecordValueView values, std::size_t symbolUnits,
                                      std::int64_t eventTime = 0);
    /** @copydoc price(const PreparedGreeks &, std::u16string_view, BorrowedRecordValueView, std::size_t, std::int64_t,
     * std::int32_t, std::optional<std::int64_t>) */
    static ProjectionFieldPrice price(const PreparedUnderlying &prepared, std::u16string_view symbol,
                                      BorrowedRecordValueView values, std::size_t symbolUnits,
                                      std::int64_t eventTime = 0, std::int32_t eventFlags = 0,
                                      std::optional<std::int64_t> indexedRemovalTime = std::nullopt);
};
} // namespace detail
} // namespace org::ttldtor::qdcxx::events
