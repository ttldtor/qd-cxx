// Copyright (c) 2026 ttldtor.
// SPDX-License-Identifier: BSL-1.0
#include "qd/events/market_event_symbols.hpp"
#include "market_event_symbols.hpp"
#include <algorithm>
#include <limits>
#include <stdexcept>

namespace org::ttldtor::qdcxx::events::market_symbols {
namespace {
/** Locate a nonempty trailing brace block without interpreting its contents.
 * @param symbol Borrowed exact UTF-16 input.
 * @return Block offset, or the complete input length when no block is recognized.
 */
std::size_t lengthWithoutAttributes(std::u16string_view symbol) noexcept {
    if (symbol.size() >= 3 && symbol.back() == u'}') {
        const auto open = symbol.rfind(u'{', symbol.size() - 2);

        if (open != std::u16string_view::npos && open < symbol.size() - 2) {
            return open;
        }
    }

    return symbol.size();
}

/** Inspect the regional suffix within an already located prefix.
 * @param symbol Borrowed exact input.
 * @param length Prefix length within symbol, excluding any recognized block.
 * @return True when the prefix ends with an ampersand and one code unit.
 */
bool hasCode(std::u16string_view symbol, std::size_t length) noexcept {
    return length >= 2 && symbol[length - 2] == u'&';
}

/** Find the base prefix without allocating.
 * @param symbol Borrowed exact input.
 * @param length Prefix length within symbol, excluding any recognized block.
 * @return Prefix length without its regional suffix when present.
 */
std::size_t baseLength(std::u16string_view symbol, std::size_t length) noexcept {
    return hasCode(symbol, length) ? length - 2 : length;
}
} // namespace

bool hasExchangeCode(std::optional<std::u16string_view> symbol) noexcept {
    return symbol && hasCode(*symbol, lengthWithoutAttributes(*symbol));
}

char16_t getExchangeCode(std::optional<std::u16string_view> symbol) noexcept {
    return hasExchangeCode(symbol) ? (*symbol)[lengthWithoutAttributes(*symbol) - 1] : 0;
}

namespace detail {
std::optional<std::size_t> checkedSymbolUnits(std::size_t prefix, char16_t exchange, std::size_t tail) noexcept {
    constexpr auto MAX_UNITS = std::numeric_limits<std::size_t>::max();
    constexpr std::size_t EXCHANGE_UNITS = 2;
    const auto suffix = exchange ? EXCHANGE_UNITS : 0;

    if (prefix > MAX_UNITS - tail || prefix + tail > MAX_UNITS - suffix) {
        return std::nullopt;
    }

    return prefix + tail + suffix;
}

namespace {
enum class StringProfile { UNKNOWN, MSVC_1442, LIBSTDCXX_13 };

constexpr StringProfile stringProfile() noexcept {
#if defined(_MSC_VER) && _MSC_VER == 1942 && defined(_M_X64) && defined(_DLL) && !defined(_DEBUG) &&                   \
    defined(NDEBUG) && _MSVC_STL_VERSION == 143 && _MSVC_STL_UPDATE == 202408L && _ITERATOR_DEBUG_LEVEL == 0 &&        \
    !defined(__clang__)

    return StringProfile::MSVC_1442;
#elif defined(__linux__) && defined(__x86_64__) && __SIZEOF_SIZE_T__ == 8 && defined(__GNUC__) && __GNUC__ == 13 &&    \
    __GNUC_MINOR__ == 3 && !defined(__clang__) && __GLIBCXX__ == 20240904 && _GLIBCXX_USE_CXX11_ABI == 1 &&            \
    !defined(_GLIBCXX_DEBUG)

    return StringProfile::LIBSTDCXX_13;
#else

    return StringProfile::UNKNOWN;
#endif
}
} // namespace

std::optional<std::size_t> symbolAllocatorRequest(std::size_t units, SymbolBuilder builder) noexcept {
    if constexpr (stringProfile() == StringProfile::UNKNOWN) {
        return std::nullopt;
    }

    constexpr std::size_t LOCAL_CAPACITY = 7;

    if (units <= LOCAL_CAPACITY) {
        return 0;
    }

    const auto maxUnits = std::u16string{}.max_size();

    if (units > maxUnits) {
        return std::nullopt;
    }

    auto capacity = units;

    if constexpr (stringProfile() == StringProfile::MSVC_1442) {
        // xstring: the UTF-16 mask dominates 7 + 7 / 2 on both fresh construction paths.
        constexpr std::size_t CAPACITY_MASK = 7;
        capacity = std::min(units | CAPACITY_MASK, maxUnits);
    } else if (builder == SymbolBuilder::RESERVED_PARTS) {
        // basic_string.tcc: _M_create sees old capacity 7 for fresh reserve, 0 for range construction.
        capacity = std::max(units, 2 * LOCAL_CAPACITY);
    }

    if (capacity >= std::numeric_limits<std::size_t>::max() / sizeof(char16_t)) {
        return std::nullopt;
    }

    return (capacity + 1) * sizeof(char16_t);
}

BorrowedMarketSymbolConstruction::BorrowedMarketSymbolConstruction(std::optional<std::u16string_view> prefix,
                                                                   char16_t exchange, std::u16string_view tail) noexcept
    : prefix_(prefix), exchange_(exchange), tail_(tail),
      units_(checkedSymbolUnits(prefix ? prefix->size() : 0, exchange, tail.size())) {
}

BorrowedMarketSymbolConstruction
BorrowedMarketSymbolConstruction::literal(std::optional<std::u16string_view> symbol) noexcept {
    return {symbol, 0, {}};
}

BorrowedMarketSymbolConstruction BorrowedMarketSymbolConstruction::regional(std::optional<std::u16string_view> symbol,
                                                                            char16_t exchange) noexcept {
    if (!symbol && !exchange) {
        return literal(std::nullopt);
    }

    const auto input = symbol.value_or(u"");
    const auto length = lengthWithoutAttributes(input);
    const auto base = baseLength(input, length);

    if (!exchange && base == length) {
        return literal(symbol);
    }

    return {input.substr(0, base), exchange, input.substr(length)};
}

BorrowedMarketSymbolConstruction
BorrowedMarketSymbolConstruction::base(std::optional<std::u16string_view> symbol) noexcept {
    if (!symbol) {
        return literal(std::nullopt);
    }

    return literal(symbol->substr(0, baseLength(*symbol, lengthWithoutAttributes(*symbol))));
}

BorrowedMarketSymbolConstruction
BorrowedMarketSymbolConstruction::replaceBase(std::optional<std::u16string_view> symbol,
                                              std::optional<std::u16string_view> replacement) noexcept {
    const auto input = symbol.value_or(u"");
    const auto tail = input.substr(baseLength(input, lengthWithoutAttributes(input)));

    if (tail.empty()) {
        return literal(replacement);
    }

    return {replacement.value_or(u"null"), 0, tail};
}

std::optional<BorrowedMarketSymbolConstruction>
BorrowedMarketSymbolConstruction::forProjection(std::u16string_view symbol, char16_t exchange,
                                                std::size_t limit) noexcept {
    if (symbol.size() > limit) {
        return std::nullopt;
    }

    auto result = exchange ? regional(symbol, exchange) : literal(symbol);

    if (!result.units_ || *result.units_ > limit) {
        return std::nullopt;
    }

    return result;
}

SymbolBuilder BorrowedMarketSymbolConstruction::builder() const noexcept {
    return exchange_ || !tail_.empty() ? SymbolBuilder::RESERVED_PARTS : SymbolBuilder::RANGE;
}

std::optional<std::size_t> BorrowedMarketSymbolConstruction::allocatorRequest() const noexcept {
    return units_ ? symbolAllocatorRequest(*units_, builder()) : std::nullopt;
}

std::u16string BorrowedMarketSymbolConstruction::materialize() const {
    const auto prefix = prefix_.value_or(u"");

    if (builder() == SymbolBuilder::RANGE) {
        return std::u16string(prefix);
    }

    if (!units_) {
        throw std::length_error("Market symbol exceeds string capacity");
    }

    std::u16string result;
    result.reserve(*units_);
    result.append(prefix);

    if (exchange_) {
        result.push_back(u'&');
        result.push_back(exchange_);
    }

    result.append(tail_);

    return result;
}

std::optional<std::u16string> BorrowedMarketSymbolConstruction::materializeOptional() const {
    return prefix_ ? std::optional(materialize()) : std::nullopt;
}
} // namespace detail

std::optional<std::u16string> getBaseSymbol(std::optional<std::u16string_view> symbol) {
    return detail::BorrowedMarketSymbolConstruction::base(symbol).materializeOptional();
}

std::optional<std::u16string> changeExchangeCode(std::optional<std::u16string_view> symbol, char16_t exchangeCode) {
    return detail::BorrowedMarketSymbolConstruction::regional(symbol, exchangeCode).materializeOptional();
}

std::optional<std::u16string> changeBaseSymbol(std::optional<std::u16string_view> symbol,
                                               std::optional<std::u16string_view> baseSymbol) {
    return detail::BorrowedMarketSymbolConstruction::replaceBase(symbol, baseSymbol).materializeOptional();
}

bool hasAttributes(std::optional<std::u16string_view> symbol) noexcept {
    return symbol && lengthWithoutAttributes(*symbol) < symbol->size();
}

namespace {
/** Locate the next attribute after an already found value separator.
 * Attribute scanning deliberately searches past commas for '=' as Java does.
 * @param symbol Borrowed exact UTF-16 input; no storage is retained.
 * @param equals Offset of an existing '=' within symbol, found by the caller.
 * @return Offset after the next comma, or symbol.size() when no comma follows.
 */
std::size_t nextAttribute(std::u16string_view symbol, std::size_t equals) noexcept {
    const auto comma = symbol.find(u',', equals + 1);

    return comma == std::u16string_view::npos ? symbol.size() : comma + 1;
}

/** Erase a scanned attribute and its adjoining separator, or the sole attribute block.
 * @param symbol Caller-owned mutable UTF-16 string; no reference is retained.
 * @param length Recognized opening-brace offset, preserved while removing attributes.
 * @param begin Scanned key offset, at least length + 1 and within symbol.
 * @param next Scanned next-key offset, at most symbol.size() and greater than begin.
 * @throws std::out_of_range A supplied erase offset is outside symbol; valid scanner offsets cannot cause this.
 */
void dropAttribute(std::u16string &symbol, std::size_t length, std::size_t begin, std::size_t next) {
    if (next == symbol.size()) {
        if (begin == length + 1) {
            symbol.resize(length);
        } else {
            symbol.erase(begin - 1, next - begin);
        }
    } else {
        symbol.erase(begin, next - begin);
    }
}

/** Check key presence before inspecting a symbol or allocating its result.
 * @param key Optional borrowed UTF-16 key; empty is valid and nullopt is invalid.
 * @return Borrowed key view with the same lifetime as the caller's input; no storage is retained.
 * @throws std::invalid_argument The key is null.
 */
std::u16string_view requireKey(std::optional<std::u16string_view> key) {
    if (!key) {
        throw std::invalid_argument("Attribute key must not be null");
    }

    return *key;
}
} // namespace

std::optional<std::u16string> getAttributeStringByKey(std::optional<std::u16string_view> symbol,
                                                      std::optional<std::u16string_view> key) {
    const auto requiredKey = requireKey(key);

    if (!hasAttributes(symbol)) {
        return std::nullopt;
    }

    auto position = lengthWithoutAttributes(*symbol) + 1;

    while (position < symbol->size()) {
        const auto equals = symbol->find(u'=', position);

        if (equals == std::u16string_view::npos) {
            break;
        }

        const auto next = nextAttribute(*symbol, equals);

        if (symbol->substr(position, equals - position) == requiredKey) {
            if (next - 1 < equals + 1) {
                throw std::out_of_range("Invalid attribute value substring range");
            }

            return std::u16string(symbol->substr(equals + 1, next - equals - 2));
        }

        position = next;
    }

    return std::nullopt;
}

std::optional<std::u16string> changeAttributeStringByKey(std::optional<std::u16string_view> symbol,
                                                         std::optional<std::u16string_view> key,
                                                         std::optional<std::u16string_view> value) {
    const auto requiredKey = requireKey(key);

    if (!symbol && !value) {
        return std::nullopt;
    }

    std::u16string result(symbol.value_or(u""));
    const auto length = lengthWithoutAttributes(result);

    if (length == result.size()) {
        if (value) {
            result.append(u"{").append(requiredKey).append(u"=").append(*value).append(u"}");
        }

        return result;
    }

    auto position = length + 1;
    bool added = false;

    while (position < result.size()) {
        const auto equals = result.find(u'=', position);

        if (equals == std::u16string::npos) {
            break;
        }

        const auto next = nextAttribute(result, equals);
        const auto comparison = std::u16string_view(result).substr(position, equals - position).compare(requiredKey);

        if (comparison == 0 && (!value || added)) {
            dropAttribute(result, length, position, next);
        } else if (value && (comparison == 0 || (comparison > 0 && !added))) {
            std::u16string attribute(requiredKey);
            attribute.append(u"=").append(*value);
            const auto advance = attribute.size() + 1;

            if (comparison == 0) {
                result.replace(position, next - position - 1, attribute);
            } else {
                attribute.push_back(u',');
                result.insert(position, attribute);
            }

            added = true;
            position += advance;
        } else {
            position = next;
        }
    }

    if (value && !added) {
        std::u16string attribute(u",");
        attribute.append(requiredKey).append(u"=").append(*value);
        result.insert(position - 1, attribute);
    }

    return result;
}

std::optional<std::u16string> removeAttributeStringByKey(std::optional<std::u16string_view> symbol,
                                                         std::optional<std::u16string_view> key) {
    return changeAttributeStringByKey(symbol, key, std::nullopt);
}
} // namespace org::ttldtor::qdcxx::events::market_symbols
