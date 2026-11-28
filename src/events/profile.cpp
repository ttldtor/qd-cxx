// Copyright (c) 2026 ttldtor.
// SPDX-License-Identifier: BSL-1.0
#include "qd/events/profile.hpp"
#include "market_event_symbols.hpp"
#include "owned_event_fields.hpp"
#include "receiver_projection_fields.hpp"

#include "decimal_projection.hpp"

#include <new>
#include <stdexcept>
#include <utility>

namespace org::ttldtor::qdcxx::events {
namespace {
/// Required Description selection in the declared Profile property order.
constexpr std::size_t DESCRIPTION_INDEX = 14;
/** Measured property lookup names in default logical order. */
constexpr std::array<std::u16string_view, 16> PROPERTY_NAMES{
    u"Beta",        u"Eps",    u"DivFreq",     u"ExdDivAmount",   u"ExdDivDate",    u"HighPrice52",
    u"LowPrice52",  u"Shares", u"FreeFloat",   u"HighLimitPrice", u"LowLimitPrice", u"HaltStartTime",
    u"HaltEndTime", u"Flags",  u"Description", u"StatusReason"};
/** Measured local lookup names in default logical order. */
constexpr std::array<std::u16string_view, 16> LOCAL_NAMES{
    u"Beta",         u"Eps",    u"DivFreq",     u"ExdDiv.Amount",  u"ExdDiv.Date",   u"52High.Price",
    u"52Low.Price",  u"Shares", u"FreeFloat",   u"HighLimitPrice", u"LowLimitPrice", u"Halt.StartTime",
    u"Halt.EndTime", u"Flags",  u"Description", u"StatusReason"};
} // namespace

double Profile::getBeta() const noexcept {
    return detail::businessValue(beta, businessNumericSnapshot, 0);
}

double Profile::getEarningsPerShare() const noexcept {
    return detail::businessValue(earningsPerShare, businessNumericSnapshot, 1);
}

double Profile::getDividendFrequency() const noexcept {
    return detail::businessValue(dividendFrequency, businessNumericSnapshot, 2);
}

double Profile::getExDividendAmount() const noexcept {
    return detail::businessValue(exDividendAmount, businessNumericSnapshot, 3);
}

double Profile::getHigh52WeekPrice() const noexcept {
    return detail::businessValue(high52WeekPrice, businessNumericSnapshot, 4);
}

double Profile::getLow52WeekPrice() const noexcept {
    return detail::businessValue(low52WeekPrice, businessNumericSnapshot, 5);
}

double Profile::getShares() const noexcept {
    return detail::businessValue(shares, businessNumericSnapshot, 6);
}

double Profile::getFreeFloat() const noexcept {
    return detail::businessValue(freeFloat, businessNumericSnapshot, 7);
}

double Profile::getHighLimitPrice() const noexcept {
    return detail::businessValue(highLimitPrice, businessNumericSnapshot, 8);
}

double Profile::getLowLimitPrice() const noexcept {
    return detail::businessValue(lowLimitPrice, businessNumericSnapshot, 9);
}

TradingStatus Profile::tradingStatus() const noexcept {
    constexpr std::uint32_t STATUS_MASK = 3;
    const auto code = static_cast<std::uint32_t>(flags) & STATUS_MASK;

    return code <= std::to_underlying(TradingStatus::ACTIVE) ? static_cast<TradingStatus>(code)
                                                             : TradingStatus::UNDEFINED;
}

ShortSaleRestriction Profile::shortSaleRestriction() const noexcept {
    constexpr unsigned RESTRICTION_SHIFT = 2;
    constexpr std::uint32_t RESTRICTION_MASK = 3;
    const auto code = (static_cast<std::uint32_t>(flags) >> RESTRICTION_SHIFT) & RESTRICTION_MASK;

    return code <= std::to_underlying(ShortSaleRestriction::INACTIVE) ? static_cast<ShortSaleRestriction>(code)
                                                                      : ShortSaleRestriction::UNDEFINED;
}

bool Profile::isTradingHalted() const noexcept {
    return tradingStatus() == TradingStatus::HALTED;
}

bool Profile::isShortSaleRestricted() const noexcept {
    return shortSaleRestriction() == ShortSaleRestriction::ACTIVE;
}

std::expected<core::LocalSchema, core::SchemaError> defaultProfileSchema(core::SchemaLimits limits) {
    try {
        core::LocalRecord record{0, u"Profile", false, {}, {}};

        for (std::size_t i = 0; i < PROFILE_FIELD_TYPES.size(); ++i) {
            record.fields.push_back({std::to_underlying(PROFILE_FIELD_TYPES[i])});
            record.lookups.push_back({std::u16string(LOCAL_NAMES[i]), i});
            record.lookups.push_back({u"Profile." + std::u16string(LOCAL_NAMES[i]), i});

            if (LOCAL_NAMES[i] != PROPERTY_NAMES[i]) {
                record.lookups.push_back({std::u16string(PROPERTY_NAMES[i]), i});
            }
        }

        return core::LocalSchema::create(std::span(&record, 1), limits, core::LocalProfile::EXTENDED_FIELDS_V1);
    } catch (const std::bad_alloc &) {
        return std::unexpected(core::SchemaError::ALLOCATION_FAILURE);
    } catch (const std::length_error &) {
        return std::unexpected(core::SchemaError::ALLOCATION_FAILURE);
    }
}

PreparedProfile::PreparedProfile(EventMapping mapping) : mapping_(std::move(mapping)) {
}

std::expected<PreparedProfile, MappingError> PreparedProfile::prepare(const core::LocalSchema &schema,
                                                                      std::int32_t localId, MappingLimits limits) {
    using Type = core::SerialFieldType;
    constexpr auto numericTypes = detail::NUMERIC_TYPES;
    constexpr auto dateTypes = detail::RAW_INT_TYPES;
    constexpr auto timeTypes = detail::RAW_INT_TYPES;
    constexpr auto flagTypes = detail::RAW_INT_TYPES;
    constexpr std::array stringTypes{Type::UTF_CHAR_ARRAY, Type::STRING};
    std::array<std::array<std::u16string_view, 2>, PROFILE_FIELD_TYPES.size()> keys{};
    std::array<FieldRequest, PROFILE_FIELD_TYPES.size()> requests{};

    for (std::size_t i = 0; i < requests.size(); ++i) {
        keys[i] = {LOCAL_NAMES[i], PROPERTY_NAMES[i]};
        const auto keyCount = LOCAL_NAMES[i] == PROPERTY_NAMES[i] ? 1U : 2U;
        std::span<const Type> types;

        switch (PROFILE_FIELD_TYPES[i]) {
        case Type::WIDE_DECIMAL:
            types = numericTypes;
            break;
        case Type::DATE:
            types = dateTypes;
            break;
        case Type::TIME_SECONDS:
            types = timeTypes;
            break;
        case Type::COMPACT_INT:
            types = flagTypes;
            break;
        default:
            types = stringTypes;
            break;
        }

        requests[i] = {std::span(keys[i]).first(keyCount), types, i == DESCRIPTION_INDEX};
    }

    auto mapping = EventMapping::prepare(schema, localId, requests, limits);

    if (!mapping) {
        return std::unexpected(mapping.error());
    }

    return PreparedProfile(std::move(*mapping));
}

const core::RecordContext &PreparedProfile::context() const noexcept {
    return mapping_.context();
}

namespace {
/** Borrow a nullable string from either field representation without retaining its storage.
 * @tparam Field Canonical core FieldValue or FieldValueView.
 * @param field Validated field containing a nullable UTF-16 payload.
 * @return Nullable exact string view, with engaged empty preserved.
 */
template <typename Field> std::optional<std::u16string_view> borrowText(const Field &field) noexcept {
    if (!field.units) {
        return std::nullopt;
    }

    return std::u16string_view(*field.units);
}

/** Project validated Profile fields, copying text only into the complete owned event.
 * @tparam Field Canonical core FieldValue or FieldValueView.
 * @param symbol Borrowed exact UTF-16 symbol.
 * @param fields Complete validated local fields in schema order.
 * @param selections Immutable prepared Profile property positions.
 * @param limits Maximum copied symbol, per-string and aggregate UTF-16 units.
 * @param eventTime Explicit caller metadata milliseconds, independent of business fields.
 * @return Complete owned Profile or resource/allocation error.
 * @tparam Price Select field pricing or construction after the same validation.
 */
template <bool Price = false, typename Field>
detail::ProjectionResult<Price, Profile> projectProfileFields(std::u16string_view symbol, std::span<const Field> fields,
                                                              std::span<const std::optional<std::size_t>> selections,
                                                              EventValueLimits limits, std::int64_t eventTime) {
    constexpr std::size_t STATUS_REASON_INDEX = 15;
    constexpr std::int64_t MILLISECONDS_PER_SECOND = 1000;
    const auto description = borrowText(fields[*selections[DESCRIPTION_INDEX]]);
    const auto statusReason =
        selections[STATUS_REASON_INDEX] ? borrowText(fields[*selections[STATUS_REASON_INDEX]]) : std::nullopt;

    if (symbol.size() > limits.symbolUnits || symbol.size() > limits.totalUnits) {
        return std::unexpected(MappingError::RESOURCE_LIMIT);
    }

    auto remainingUnits = limits.totalUnits - symbol.size();

    for (const auto text : {description, statusReason}) {
        const auto count = text ? text->size() : 0;

        if (count > limits.stringUnits || count > remainingUnits) {
            return std::unexpected(MappingError::RESOURCE_LIMIT);
        }

        remainingUnits -= count;
    }

    const auto primary = market_symbols::detail::BorrowedMarketSymbolConstruction::literal(symbol);

    if constexpr (Price) {
        return detail::priceFields(primary, description, statusReason);
    } else {
        const auto raw = [&](std::size_t selection) -> std::int64_t {
            if (!selections[selection]) {
                return 0;
            }

            const auto &field = fields[*selections[selection]];

            return detail::projectPhysicalInt(field.type, field.raw);
        };
        std::array<detail::BusinessNumericSnapshot, 10> businessValues{};
        const auto decimal = [&](std::size_t selection, std::size_t numericIndex) -> core::WideDecimal {
            if (!selections[selection]) {
                return {0};
            }

            const auto &field = fields[*selections[selection]];
            const auto raw = field.raw;
            const auto projected = detail::projectPresentDecimal(field.type, raw);
            businessValues[numericIndex] = {projected.raw, detail::projectPresentBusinessDouble(field.type, raw)};

            return projected;
        };

        try {
            // Selection numbers follow the default declarations, independently of schema field positions.
            Profile result{primary.materialize(),
                           decimal(0, 0),
                           decimal(1, 1),
                           decimal(2, 2),
                           decimal(3, 3),
                           static_cast<std::int32_t>(raw(4)),
                           decimal(5, 4),
                           decimal(6, 5),
                           decimal(7, 6),
                           decimal(8, 7),
                           decimal(9, 8),
                           decimal(10, 9),
                           raw(11) * MILLISECONDS_PER_SECOND,
                           raw(12) * MILLISECONDS_PER_SECOND,
                           static_cast<std::int32_t>(raw(13)),
                           detail::owned_fields::ownNullableText(description),
                           detail::owned_fields::ownNullableText(statusReason),
                           eventTime};
            result.businessNumericSnapshot = businessValues;

            return result;
        } catch (const std::bad_alloc &) {
            return std::unexpected(MappingError::ALLOCATION_FAILURE);
        } catch (const std::length_error &) {
            return std::unexpected(MappingError::ALLOCATION_FAILURE);
        }
    }
}
} // namespace

std::expected<Profile, MappingError> PreparedProfile::map(std::u16string_view symbol, RecordValueView values,
                                                          EventValueLimits limits, std::int64_t eventTime) const {
    const auto validation = mapping_.validate(values);

    if (!validation) {
        return std::unexpected(validation.error());
    }

    return projectProfileFields(symbol, values.values, mapping_.selections(), limits, eventTime);
}

template <> struct detail::ProjectionFieldAccess::Mapper<PreparedProfile> {
    /** @copydetails ProjectionFieldAccess::price(const PreparedProfile &, std::u16string_view, BorrowedRecordValueView,
     * EventValueLimits, std::int64_t)
     * @tparam Price Select pricing or ordinary DTO construction.
     * @return Owning DTO or exact field backing, preserving original mapper refusals.
     */
    template <bool Price>
    static detail::ProjectionResult<Price, Profile>
    projectView(const PreparedProfile &prepared, std::u16string_view symbol, BorrowedRecordValueView values,
                EventValueLimits limits, std::int64_t eventTime) {
        const auto validation = prepared.mapping_.validateView(values);

        if (!validation) {
            return std::unexpected(validation.error());
        }

        return projectProfileFields<Price>(symbol, values.values, prepared.mapping_.selections(), limits, eventTime);
    }
};

std::expected<Profile, MappingError> PreparedProfile::mapView(std::u16string_view symbol,
                                                              BorrowedRecordValueView values, EventValueLimits limits,
                                                              std::int64_t eventTime) const {
    return detail::ProjectionFieldAccess::Mapper<PreparedProfile>::projectView<false>(*this, symbol, std::move(values),
                                                                                      limits, eventTime);
}

detail::ProjectionFieldPrice detail::ProjectionFieldAccess::price(const PreparedProfile &prepared,
                                                                  std::u16string_view symbol,
                                                                  BorrowedRecordValueView values,
                                                                  EventValueLimits limits, std::int64_t eventTime) {
    return Mapper<PreparedProfile>::projectView<true>(prepared, symbol, std::move(values), limits, eventTime);
}
} // namespace org::ttldtor::qdcxx::events
