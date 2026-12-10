// Copyright (c) 2026 ttldtor.
// SPDX-License-Identifier: BSL-1.0
#include "qd/events/candle_symbol.hpp"
#include "../core/qualified_record_control.hpp"
#include "../core/shared_record_block.hpp"
#include "../detail/java_double.hpp"
#include "candle_restore_plan.hpp"
#include "market_event_symbols.hpp"
#include "qd/events/market_event_symbols.hpp"

#include <array>
#include <bit>
#include <cmath>
#include <stdexcept>
#include <utility>

namespace org::ttldtor::qdcxx::events {
namespace {
using Symbol = std::optional<std::u16string_view>;
using OwnedSymbol = std::optional<std::u16string>;
constexpr std::size_t EXCHANGE_ATTRIBUTE = 0;
constexpr std::size_t PRICE_ATTRIBUTE = 1;
constexpr std::size_t SESSION_ATTRIBUTE = 2;
constexpr std::size_t PERIOD_ATTRIBUTE = 3;
constexpr std::size_t ALIGNMENT_ATTRIBUTE = 4;
constexpr std::size_t PRICE_LEVEL_ATTRIBUTE = 5;
constexpr std::size_t DATA_TYPE_ATTRIBUTE = 6;

/** @param text Owned nullable text borrowed for this call.
 * @return Optional view valid while text remains unchanged.
 */
Symbol view(const OwnedSymbol &text) noexcept {
    return text ? Symbol(*text) : std::nullopt;
}

/** @param symbol Borrowed nullable text, not retained.
 * @return Independent copy preserving null.
 */
OwnedSymbol copy(Symbol symbol) {
    return symbol ? OwnedSymbol(std::in_place, *symbol) : std::nullopt;
}

/** @param symbol Borrowed nullable symbol.
 * @param value Independent period to set.
 * @return Owned changed symbol; the default removes the period key.
 */
OwnedSymbol changePeriod(Symbol symbol, CandlePeriod value) {
    return value == CandlePeriod{} ? market_symbols::removeAttributeStringByKey(symbol, u"")
                                   : market_symbols::changeAttributeStringByKey(symbol, u"", value.toString());
}

/** @param symbol Borrowed nullable symbol.
 * @return Independent period-normalized symbol, preserving the discarded default-removal result.
 */
OwnedSymbol normalizePeriod(Symbol symbol) {
    auto text = market_symbols::getAttributeStringByKey(symbol, u"");

    if (!text) {
        return copy(symbol);
    }

    try {
        auto value = CandlePeriod::parse(*text);

        if (value == CandlePeriod{}) {
            (void)market_symbols::removeAttributeStringByKey(symbol, u"");
        }

        auto canonical = value.toString();

        return *text == canonical ? copy(symbol) : market_symbols::changeAttributeStringByKey(symbol, u"", canonical);
    } catch (const std::invalid_argument &) {
        return copy(symbol);
    }
}

/** @param symbol Borrowed nullable input.
 * @return Owned result after the six reference normalization passes in their actual order.
 */
OwnedSymbol normalize(Symbol symbol) {
    auto result = normalizeCandlePrice(symbol);
    result = normalizeCandleSession(view(result));
    result = normalizePeriod(view(result));
    result = normalizeCandleAlignment(view(result));
    result = CandlePriceLevel::normalizeAttributeForSymbol(view(result));

    return CandleDataType::normalizeAttributeForSymbol(view(result));
}

/** @param symbol Borrowed nullable symbol.
 * @param attribute Independent attribute value.
 * @return Owned result after applying exactly this attribute.
 */
OwnedSymbol change(Symbol symbol, const CandleAttribute &attribute) {
    return std::visit(
        [&](const auto &value) -> OwnedSymbol {
            using Value = std::decay_t<decltype(value)>;

            if constexpr (std::is_same_v<Value, CandlePrice>) {
                return changeCandlePrice(symbol, value);
            } else if constexpr (std::is_same_v<Value, CandleSession>) {
                return changeCandleSession(symbol, value);
            } else if constexpr (std::is_same_v<Value, CandleAlignment>) {
                return changeCandleAlignment(symbol, value);
            } else if constexpr (std::is_same_v<Value, CandlePeriod>) {
                return changePeriod(symbol, value);
            } else {
                return value.changeAttributeForSymbol(symbol);
            }
        },
        attribute);
}
namespace bytes = core::detail;
namespace attributes = market_symbols::detail;
namespace numeric = qdcxx::detail;
using detail::CandleFunding;

struct ParsedCandle {
    std::u16string_view canonical, base;
    Symbol dataType;
    CandleExchange exchange;
    CandlePrice price = DEFAULT_CANDLE_PRICE;
    CandleSession session = DEFAULT_CANDLE_SESSION;
    CandlePeriod period;
    CandleAlignment alignment = DEFAULT_CANDLE_ALIGNMENT;
    CandlePriceLevel level;
};

numeric::CandleNumberText periodText(CandlePeriod period) noexcept {
    auto text = period.getValue() == 1 ? numeric::CandleNumberText{} : numeric::renderCandleDouble(period.getValue());

    for (auto unit : candleTypeShortName(period.getType()))
        text.units[text.size++] = unit;

    return text;
}

/** One exact native allocation, returned before its allocator releases the detached credit. */
template <class T> struct Scratch {
    bytes::RecordBlockAllocator<T> allocator;
    T *address = nullptr;
    std::size_t count = 0;

    explicit Scratch(const CandleFunding &funding) : allocator(funding.packet ? nullptr : funding.child) {
    }

    Scratch(const Scratch &) = delete;
    Scratch &operator=(const Scratch &) = delete;

    ~Scratch() {
        if (address)
            allocator.deallocate(address, count);
    }

    T *allocate(std::size_t n, const CandleFunding &funding, std::size_t live) {
        if (n > std::numeric_limits<std::size_t>::max() / sizeof(T))
            throw bytes::RecordBlockError::SIZE_OVERFLOW;

        if (!funding.check(live, n * sizeof(T)))
            return nullptr;

        address = allocator.allocate(n);
        count = n;

        return address;
    }
};

class RestoreWorkspace {
    const CandleFunding &funding_;
    std::u16string_view text_;
    std::array<char16_t, 192> local_{};
    Scratch<char16_t> heap_;
    char16_t *writable_ = nullptr;
    std::size_t capacity_;

    void replace(std::size_t position, std::size_t removed, std::initializer_list<std::u16string_view> parts) {
        if (!writable_) {
            writable_ = capacity_ <= local_.size() ? local_.data() : heap_.allocate(capacity_, funding_, 0);

            if (!writable_)
                return;

            std::ranges::copy(text_, writable_);
        }

        std::size_t inserted = 0;

        for (auto part : parts)
            inserted = bytes::recordByteSum(inserted, part.size());

        const auto size = bytes::recordByteSum(text_.size() - removed, inserted);

        if (size > capacity_)
            throw bytes::RecordBlockError::SIZE_OVERFLOW;

        std::char_traits<char16_t>::move(writable_ + position + inserted, writable_ + position + removed,
                                         text_.size() - position - removed);

        for (auto part : parts) {
            std::ranges::copy(part, writable_ + position);
            position += part.size();
        }

        text_ = {writable_, size};
    }

    public:
    RestoreWorkspace(std::u16string_view physical, std::optional<CandlePeriod> period, std::optional<CandlePrice> price,
                     const CandleFunding &funding)
        : funding_(funding), text_(physical), heap_(funding), capacity_(physical.size()) {
        // A change inserts at most one key and value, '=' and two delimiters. Later duplicate removals only shrink it.
        const auto allow = [&](std::u16string_view key, std::size_t valueUnits) {
            capacity_ = bytes::recordByteSum(capacity_, key.size() + valueUnits + 3);
        };

        if (period && *period != CandlePeriod{})
            allow(u"", periodText(*period).size);

        if (price && *price != DEFAULT_CANDLE_PRICE)
            allow(CANDLE_PRICE_ATTRIBUTE_KEY, candlePriceText(*price).size());

        allow(CANDLE_PRICE_ATTRIBUTE_KEY, 4);            // longest selection: "last" or "mark"
        allow(CANDLE_SESSION_ATTRIBUTE_KEY, 4);          // only "true" is rewritten
        allow(u"", numeric::CandleNumberText::CAPACITY); // includes short unit suffix
        allow(CANDLE_ALIGNMENT_ATTRIBUTE_KEY, 1);
        allow(CandlePriceLevel::ATTRIBUTE_KEY, numeric::CandleNumberText::NUMBER_UNITS);
        // An empty data type is removed, never inserted during normalization.
    }

    std::size_t heapBytes() const noexcept {
        return heap_.count * sizeof(char16_t);
    }

    Symbol get(std::u16string_view key) const {
        return funding_.refused() ? Symbol{} : attributes::attributeView(text_, key);
    }

    void change(std::u16string_view key, Symbol value) {
        if (funding_.refused())
            return;

        attributes::editAttribute(
            [&] {
                // A refused edit ends the attribute scan before another mutation.
                return funding_.refused() ? std::u16string_view{} : text_;
            },
            [&](std::size_t at, std::size_t count, std::initializer_list<std::u16string_view> parts) {
                replace(at, count, parts);
            },
            key, value);
    }

    std::optional<double> number(std::u16string_view value) const {
        std::array<char, 96> local;

        if (value.size() <= local.size())
            return numeric::parseJavaDouble(value, local);

        Scratch<char> scratch(funding_);

        auto *data = scratch.allocate(value.size(), funding_, heapBytes());

        if (!data)
            return {};

        return numeric::parseJavaDouble(value, {data, value.size()});
    }

    std::optional<CandlePeriod> parsePeriod(std::u16string_view value) const {
        const auto n = detail::periodNumberUnits(value);
        auto multiplier = n == 0 ? std::optional<double>{1} : number(value.substr(0, n));

        if (!multiplier)
            return std::nullopt;

        auto type = detail::tryCandleType(value.substr(n));

        if (!type)
            return std::nullopt;

        return CandlePeriod(*multiplier, *type);
    }

    std::optional<CandlePriceLevel> parseLevel(std::u16string_view text) const {
        const auto value = number(text);

        if (!value || (!std::isnan(*value) && (std::signbit(*value) || !std::isfinite(*value))))
            return std::nullopt;

        return CandlePriceLevel(*value);
    }

    void normalize(std::optional<CandlePeriod> period, std::optional<CandlePrice> price) {
        if (period)
            change(u"", *period == CandlePeriod{} ? Symbol{} : Symbol(periodText(*period).view()));

        if (price)
            change(CANDLE_PRICE_ATTRIBUTE_KEY,
                   *price == DEFAULT_CANDLE_PRICE ? Symbol{} : Symbol(candlePriceText(*price)));

        // The reference discards its default-removal result. Its erase-only scan cannot invalidate a scanner offset.
        const auto canonical = [&](std::u16string_view key, std::u16string_view original, std::u16string_view next) {
            if (original != next)
                change(key, next);
        };

        if (auto v = get(CANDLE_PRICE_ATTRIBUTE_KEY))
            if (auto parsed = detail::tryPrice(*v))
                canonical(CANDLE_PRICE_ATTRIBUTE_KEY, *v, candlePriceText(*parsed));

        if (auto v = get(CANDLE_SESSION_ATTRIBUTE_KEY); v && detail::regularSession(*v))
            canonical(CANDLE_SESSION_ATTRIBUTE_KEY, *v, u"true");

        if (auto v = get(u""))
            if (auto parsed = parsePeriod(*v))
                canonical(u"", *v, periodText(*parsed).view());

        if (auto v = get(CANDLE_ALIGNMENT_ATTRIBUTE_KEY))
            if (auto parsed = detail::tryAlignment(*v))
                canonical(CANDLE_ALIGNMENT_ATTRIBUTE_KEY, *v, candleAlignmentText(*parsed));

        if (auto v = get(CandlePriceLevel::ATTRIBUTE_KEY))
            if (auto parsed = parseLevel(*v))
                canonical(CandlePriceLevel::ATTRIBUTE_KEY, *v, numeric::renderCandleDouble(parsed->getValue()).view());

        if (auto v = get(CandleDataType::ATTRIBUTE_KEY); v && v->empty())
            change(CandleDataType::ATTRIBUTE_KEY, {});
    }

    std::optional<ParsedCandle> parse(std::optional<CandlePeriod> period, std::optional<CandlePrice> price) const {
        ParsedCandle out;
        out.canonical = text_;
        out.base = attributes::baseView(text_);
        out.exchange = CandleExchange::getAttributeForSymbol(text_);

        if (auto v = price ? Symbol{} : get(CANDLE_PRICE_ATTRIBUTE_KEY)) {
            price = detail::tryPrice(*v);

            if (!price)
                return std::nullopt;
        }

        out.price = price.value_or(DEFAULT_CANDLE_PRICE);

        if (auto v = get(CANDLE_SESSION_ATTRIBUTE_KEY); v && detail::regularSession(*v))
            out.session = CandleSession::REGULAR;

        if (auto v = period ? Symbol{} : get(u"")) {
            period = parsePeriod(*v);

            if (!period)
                return std::nullopt;
        }

        out.period = period.value_or(CandlePeriod{});

        if (auto v = get(CANDLE_ALIGNMENT_ATTRIBUTE_KEY)) {
            auto parsed = detail::tryAlignment(*v);

            if (!parsed)
                return std::nullopt;

            out.alignment = *parsed;
        }

        if (auto v = get(CandlePriceLevel::ATTRIBUTE_KEY)) {
            auto parsed = parseLevel(*v);

            if (!parsed)
                return std::nullopt;

            out.level = *parsed;
        }

        out.dataType = get(CandleDataType::ATTRIBUTE_KEY);

        return out;
    }
};
} // namespace

struct CandleSymbol::State {
    OwnedSymbol symbol;
    OwnedSymbol base;
    CandleExchange exchange;
    CandlePrice price = DEFAULT_CANDLE_PRICE;
    CandleSession session = DEFAULT_CANDLE_SESSION;
    CandlePeriod period;
    CandleAlignment alignment = DEFAULT_CANDLE_ALIGNMENT;
    CandlePriceLevel level;
    CandleDataType dataType;

    explicit State(const ParsedCandle &parsed)
        : symbol(std::in_place, parsed.canonical), base(std::in_place, parsed.base), exchange(parsed.exchange),
          price(parsed.price), session(parsed.session), period(parsed.period), alignment(parsed.alignment),
          level(parsed.level), dataType(parsed.dataType) {
    }

    /** @param text Fully normalized nullable owned text.
     * @param attributes Complete explicit attribute list, borrowed only during construction.
     * @throws std::invalid_argument Duplicate attribute kinds or invalid remaining attributes.
     */
    State(OwnedSymbol text, std::span<const CandleAttribute> attributes) : symbol(std::move(text)) {
        std::array<bool, std::variant_size_v<CandleAttribute>> supplied{};

        for (const auto &attribute : attributes) {
            auto kind = attribute.index();

            if (supplied[kind]) {
                throw std::invalid_argument("Duplicate candle attribute");
            }

            supplied[kind] = true;
            std::visit(
                [&](const auto &value) {
                    using Value = std::decay_t<decltype(value)>;

                    if constexpr (std::is_same_v<Value, CandleExchange>) {
                        exchange = value;
                    } else if constexpr (std::is_same_v<Value, CandlePrice>) {
                        price = value;
                    } else if constexpr (std::is_same_v<Value, CandleSession>) {
                        session = value;
                    } else if constexpr (std::is_same_v<Value, CandlePeriod>) {
                        period = value;
                    } else if constexpr (std::is_same_v<Value, CandleAlignment>) {
                        alignment = value;
                    } else if constexpr (std::is_same_v<Value, CandlePriceLevel>) {
                        level = value;
                    } else {
                        dataType = value;
                    }
                },
                attribute);
        }

        auto source = view(symbol);
        base = market_symbols::getBaseSymbol(source);

        if (!supplied[EXCHANGE_ATTRIBUTE]) {
            exchange = CandleExchange::getAttributeForSymbol(source);
        }

        if (!supplied[PRICE_ATTRIBUTE]) {
            price = getCandlePrice(source);
        }

        if (!supplied[SESSION_ATTRIBUTE]) {
            session = getCandleSession(source);
        }

        if (!supplied[PERIOD_ATTRIBUTE]) {
            auto textValue = market_symbols::getAttributeStringByKey(source, u"");
            period = textValue ? CandlePeriod::parse(*textValue) : CandlePeriod{};
        }

        if (!supplied[ALIGNMENT_ATTRIBUTE]) {
            alignment = getCandleAlignment(source);
        }

        if (!supplied[PRICE_LEVEL_ATTRIBUTE]) {
            level = CandlePriceLevel::getAttributeForSymbol(source);
        }

        if (!supplied[DATA_TYPE_ATTRIBUTE]) {
            dataType = CandleDataType::getAttributeForSymbol(source);
        }
    }
};

struct detail::CandleRestore::Storage {
    bytes::RecordByteReservation backing;
    CandleSymbol::State state;

    Storage(bytes::RecordByteReservation &&reservation, const ParsedCandle &plan)
        : backing(std::move(reservation)), state(plan) {
    }
};

std::expected<void, bytes::RecordBlockError> detail::CandleFunding::tryCheck(std::size_t scratch,
                                                                             std::size_t next) const noexcept {
    using Error = bytes::RecordBlockError;

    if (!child)
        return std::unexpected(Error::INVALID_RANGE);

    if (packet && !packet->loan.belongsTo(child))
        return std::unexpected(Error::WRONG_CONTEXT);

    constexpr auto maximum = std::numeric_limits<std::size_t>::max();

    if (next > maximum - scratch)
        return std::unexpected(Error::SIZE_OVERFLOW);

    const auto row = scratch + next;
    const auto preceding = packet ? packet->preceding : 0;

    if (preceding > maximum - row)
        return std::unexpected(Error::SIZE_OVERFLOW);

    const auto total = preceding + row;

    if (fixedBytes > maximum - total)
        return std::unexpected(Error::SIZE_OVERFLOW);

    if (fixedBytes + total > child->capacity)
        return std::unexpected(Error::CAPACITY_EXCEEDED);

    if (packet) {
        if (total > packet->loan.size()) {
            if (packet->sealed)
                return std::unexpected(Error::INVALID_RANGE);

            if (auto result = packet->loan.tryGrowTo(total); !result)
                return result;
        }

        packet->peak = std::max(packet->peak, row);
    }

    return {};
}

bool detail::CandleFunding::check(std::size_t scratch, std::size_t next) const {
    if (auto admitted = tryCheck(scratch, next); !admitted) {
        if (!refusal)
            throw admitted.error();

        *refusal = admitted.error();

        return false;
    }

    return true;
}

std::expected<CandleSymbol, CandleRouteFailure> detail::CandleRestore::build(std::u16string_view physical,
                                                                             std::optional<CandlePeriod> period,
                                                                             std::optional<CandlePrice> price,
                                                                             std::size_t limit, std::int32_t recordId,
                                                                             const CandleFunding &funding) {
    return buildImpl<false>(physical, period, price, limit, recordId, funding);
}

template <bool Price>
detail::CandleRestore::Result<Price>
detail::CandleRestore::buildImpl(std::u16string_view physical, std::optional<CandlePeriod> period,
                                 std::optional<CandlePrice> price, std::size_t limit, std::int32_t recordId,
                                 const CandleFunding &funding) {
    const auto failure = [&](CandleRouteError error) {
        return std::unexpected(CandleRouteFailure{error, recordId, {}});
    };
    const auto profile = owned_fields::buildProfile();

    if (profile == owned_fields::Profile::UNKNOWN)
        return failure(CandleRouteError::RESOURCE_LIMIT);

    try {
        RestoreWorkspace workspace(physical, period, price, funding);
        workspace.normalize(period, price);

        if (funding.refused())
            return failure(CandleRouteError::RESOURCE_LIMIT);

        const auto parsed = workspace.parse(period, price);

        if (funding.refused())
            return failure(CandleRouteError::RESOURCE_LIMIT);

        if (!parsed || !validPhysicalCandle(parsed->canonical))
            return failure(CandleRouteError::INVALID_INPUT);

        if (parsed->canonical.size() > limit)
            return failure(CandleRouteError::RESOURCE_LIMIT);

        const auto fee = [&](std::size_t units) {
            auto result = owned_fields::textRequest(profile, units);

            if (!result)
                throw bytes::RecordBlockError::SIZE_OVERFLOW;

            return *result;
        };
        const auto strings =
            bytes::recordByteSum(bytes::recordByteSum(fee(parsed->canonical.size()), fee(parsed->base.size())),
                                 fee(parsed->dataType.value_or(u"").size()));

        static_assert(std::is_nothrow_move_constructible_v<bytes::RecordByteReservation>);
        const auto size = bytes::qualifiedRecordControlBytes<Storage>();

        if (!size)
            return failure(CandleRouteError::RESOURCE_LIMIT);

        const auto control = *size;
        const auto total = bytes::recordByteSum(strings, control);

        if (!funding.check(workspace.heapBytes(), total))
            return failure(CandleRouteError::RESOURCE_LIMIT);

        if constexpr (Price) {
            return CandleFieldPrice{total, parsed->canonical.size()};
        } else {
            bytes::RecordByteReservation backing;

            if (funding.packet) {
                auto stringsCredit = funding.packet->loan.split(strings);

                if (!stringsCredit)
                    throw stringsCredit.error();

                backing = std::move(*stringsCredit);
                auto controlCredit = funding.packet->loan.transferToAllocator(control);

                if (!controlCredit)
                    throw controlCredit.error();
            } else {
                funding.child->reserve(total);
                backing = bytes::RecordByteReservation::adopt(funding.child, strings);
            }

            auto owner = std::allocate_shared<Storage>(bytes::RecordBlockAllocator<Storage>{funding.child, false, true},
                                                       std::move(backing), *parsed);
            const auto *state = &owner->state;

            return CandleSymbol(std::shared_ptr<const CandleSymbol::State>(std::move(owner), state));
        }
    } catch (const std::bad_alloc &) {
        return failure(CandleRouteError::ALLOCATION_FAILURE);
    } catch (const std::length_error &) {
        return failure(CandleRouteError::ALLOCATION_FAILURE);
    }
}

template detail::CandleRestore::Result<true>
detail::CandleRestore::buildImpl<true>(std::u16string_view, std::optional<CandlePeriod>, std::optional<CandlePrice>,
                                       std::size_t, std::int32_t, const CandleFunding &);
template detail::CandleRestore::Result<false>
detail::CandleRestore::buildImpl<false>(std::u16string_view, std::optional<CandlePeriod>, std::optional<CandlePrice>,
                                        std::size_t, std::int32_t, const CandleFunding &);

CandleSymbol::CandleSymbol(std::shared_ptr<const State> state) noexcept : state_(std::move(state)) {
}

CandleSymbol::CandleSymbol(CandleSymbol &&other) noexcept : state_(other.state_) {
}

CandleSymbol &CandleSymbol::operator=(CandleSymbol &&other) noexcept {
    state_ = other.state_;

    return *this;
}

CandleSymbol CandleSymbol::create(Symbol symbol, std::span<const CandleAttribute> attributes) {
    auto text = copy(symbol);

    for (const auto &attribute : attributes) {
        if (attribute.valueless_by_exception()) {
            throw std::invalid_argument("Invalid candle attribute");
        }

        text = change(view(text), attribute);
    }

    return CandleSymbol(std::make_shared<const State>(normalize(view(text)), attributes));
}

CandleSymbol CandleSymbol::valueOf(Symbol symbol) {
    return create(symbol, {});
}

CandleSymbol CandleSymbol::valueOf(Symbol symbol, std::initializer_list<CandleAttribute> attributes) {
    return create(symbol, std::span(attributes.begin(), attributes.size()));
}

Symbol CandleSymbol::getSymbol() const noexcept {
    return view(state_->symbol);
}

OwnedSymbol CandleSymbol::toString() const {
    return state_->symbol;
}

Symbol CandleSymbol::getBaseSymbol() const noexcept {
    return view(state_->base);
}

CandleExchange CandleSymbol::getExchange() const noexcept {
    return state_->exchange;
}

CandlePrice CandleSymbol::getPrice() const noexcept {
    return state_->price;
}

CandleSession CandleSymbol::getSession() const noexcept {
    return state_->session;
}

CandlePeriod CandleSymbol::getPeriod() const noexcept {
    return state_->period;
}

CandleAlignment CandleSymbol::getAlignment() const noexcept {
    return state_->alignment;
}

CandlePriceLevel CandleSymbol::getPriceLevel() const noexcept {
    return state_->level;
}

const CandleDataType &CandleSymbol::getDataType() const noexcept {
    return state_->dataType;
}

std::int32_t CandleSymbol::hashCode() const {
    if (!state_->symbol) {
        throw std::invalid_argument("Null candle symbol hash");
    }

    constexpr std::uint32_t JAVA_STRING_HASH_MULTIPLIER = 31;
    std::uint32_t hash = 0;

    for (char16_t unit : *state_->symbol) {
        hash = JAVA_STRING_HASH_MULTIPLIER * hash + unit;
    }

    return std::bit_cast<std::int32_t>(hash);
}

bool CandleSymbol::equals(const CandleSymbol &other) const {
    if (this == &other) {
        return true;
    }

    if (!state_->symbol) {
        throw std::invalid_argument("Null candle symbol equality");
    }

    return state_->symbol == other.state_->symbol;
}

bool CandleSymbol::operator==(const CandleSymbol &other) const noexcept {
    return state_->symbol == other.state_->symbol;
}
} // namespace org::ttldtor::qdcxx::events
