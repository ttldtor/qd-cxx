// Copyright (c) 2026 ttldtor.
// SPDX-License-Identifier: BSL-1.0
#pragma once

#include "owned_event_fields.hpp"
#include <cstddef>
#include <initializer_list>
#include <optional>
#include <string>
#include <string_view>

namespace org::ttldtor::qdcxx::events::market_symbols::detail {
namespace fields = events::detail::owned_fields;
using SymbolBuilder = fields::StringBuilder;

/** Shared physical symbol boundaries and Java attribute scanner for caller-owned editing storage. */
std::size_t attributeOffset(std::u16string_view symbol) noexcept;
std::u16string_view baseView(std::u16string_view symbol) noexcept;
std::size_t nextAttribute(std::u16string_view symbol, std::size_t equals) noexcept;
std::optional<std::u16string_view> attributeView(std::u16string_view symbol, std::u16string_view key);

/** Scan the current text after each edit. Replacements consist solely of independent borrowed parts.
 * Positions deliberately follow Java's ordering, including a search for '=' across commas.
 */
template <class Read, class Replace>
void editAttribute(Read read, Replace replace, std::u16string_view key, std::optional<std::u16string_view> value) {
    const auto offset = attributeOffset(read());

    if (offset == read().size()) {
        if (value)
            replace(offset, 0, {u"{", key, u"=", *value, u"}"});

        return;
    }

    auto position = offset + 1;
    bool added = false;

    while (position < read().size()) {
        const auto text = read();
        const auto equals = text.find(u'=', position);

        if (equals == text.npos)
            break;

        const auto next = nextAttribute(text, equals);
        const auto comparison = text.substr(position, equals - position).compare(key);

        if (comparison == 0 && (!value || added)) {
            if (next != text.size())
                replace(position, next - position, {});
            else if (position == offset + 1)
                replace(offset, text.size() - offset, {});
            else
                replace(position - 1, next - position, {});
        } else if (value && (comparison == 0 || (comparison > 0 && !added))) {
            if (comparison == 0)
                replace(position, next - position - 1, {key, u"=", *value});
            else
                replace(position, 0, {key, u"=", *value, u","});

            added = true;
            position += key.size() + value->size() + 2;
        } else {
            position = next;
        }
    }

    if (value && !added)
        replace(position - 1, 0, {u",", key, u"=", *value});
}

/** Count prefix, regional suffix and tail without wrapping.
 * @param prefix First slice length in UTF-16 units.
 * @param exchange Nonzero code inserts two units, an ampersand and the code itself.
 * @param tail Last slice length in UTF-16 units.
 * @return Total units, or nullopt if size_t cannot represent the sum.
 */
std::optional<std::size_t> checkedSymbolUnits(std::size_t prefix, char16_t exchange, std::size_t tail) noexcept;

/** Exact allocator element bytes including the terminator on a qualified profile.
 * @param units Final number of UTF-16 code units, excluding the terminator.
 * @param builder Actual fresh-string construction operation.
 * @return Allocator element bytes, excluding internal alignment, or nullopt for unknown or unrepresentable requests.
 */
std::optional<std::size_t> symbolAllocatorRequest(std::size_t units, SymbolBuilder builder) noexcept;

/** Borrows immutable UTF-16 slices until materialization. Copies and moves retain only external views. */
class BorrowedMarketSymbolConstruction {
    public:
    /** Copy literally, including existing exchange codes and uninterpreted attributes.
     * @param symbol Borrowed nullable input.
     * @return Description of the unchanged symbol, including its presence.
     */
    static BorrowedMarketSymbolConstruction literal(std::optional<std::u16string_view> symbol) noexcept {
        return BorrowedMarketSymbolConstruction(symbol);
    }

    /** Replace or remove the exchange code, preserving trailing attributes.
     * @param symbol Borrowed nullable input.
     * @param exchange Nonzero replacement code, or zero for removal.
     * @return Description borrowing any preserved input slices.
     */
    static BorrowedMarketSymbolConstruction regional(std::optional<std::u16string_view> symbol,
                                                     char16_t exchange) noexcept;
    /** Keep only the base before the exchange code and attributes.
     * @param symbol Borrowed nullable input.
     * @return Nullable prefix before any recognized exchange code and attributes.
     */
    static BorrowedMarketSymbolConstruction base(std::optional<std::u16string_view> symbol) noexcept;
    /** Replace the base using the Java null concatenation rules.
     * @param symbol Borrowed nullable symbol providing the suffix.
     * @param replacement Borrowed nullable replacement base.
     * @return Description borrowing the replacement and suffix, substituting literal null during concatenation.
     */
    static BorrowedMarketSymbolConstruction replaceBase(std::optional<std::u16string_view> symbol,
                                                        std::optional<std::u16string_view> replacement) noexcept;

    /** Select literal or regional construction under the mapper's physical and final symbol limits.
     * @param symbol Borrowed present physical symbol.
     * @param exchange Record exchange; zero requests literal copying.
     * @param limit Maximum accepted input and resulting lengths in UTF-16 units.
     * @return Present construction if both lengths fit, otherwise nullopt.
     */
    static std::optional<BorrowedMarketSymbolConstruction> forProjection(std::u16string_view symbol, char16_t exchange,
                                                                         std::size_t limit) noexcept {
        if (symbol.size() > limit) {
            return std::nullopt;
        }

        if (!exchange) {
            return literal(symbol);
        }

        auto result = regional(symbol, exchange);

        if (!result.units_ || *result.units_ > limit) {
            return std::nullopt;
        }

        return result;
    }

    /** @return Final UTF-16 units, zero for absent input, or nullopt on arithmetic overflow.
     */
    std::optional<std::size_t> units() const noexcept {
        return units_;
    }

    /** Price this construction without reading the symbol or allocating.
     * @return Exact allocator element bytes, or nullopt when the request cannot be qualified.
     */
    std::optional<std::size_t> allocatorRequest() const noexcept;

    /** Build an independent fresh string for a present symbol. Throws length_error or bad_alloc on failure.
     * @return Independent owning string, empty for an absent symbol.
     * @throws std::length_error The final size exceeds string capacity.
     * @throws std::bad_alloc Backing allocation failed.
     */
    std::u16string materialize() const {
        return builder() == SymbolBuilder::RANGE ? fields::ownText(prefix_.value_or(u"")) : materializeParts();
    }

    /** Preserve the absent result of nullable public operations.
     * @return Fresh owning string for a present construction, otherwise nullopt.
     * @throws std::length_error The final size exceeds string capacity.
     * @throws std::bad_alloc Backing allocation failed.
     */
    std::optional<std::u16string> materializeOptional() const;

    private:
    BorrowedMarketSymbolConstruction(std::optional<std::u16string_view> prefix, char16_t exchange,
                                     std::u16string_view tail) noexcept;

    explicit BorrowedMarketSymbolConstruction(std::optional<std::u16string_view> symbol) noexcept
        : prefix_(symbol), exchange_(0), units_(symbol ? symbol->size() : 0) {
    }

    SymbolBuilder builder() const noexcept {
        return exchange_ || !tail_.empty() ? SymbolBuilder::RESERVED_PARTS : SymbolBuilder::RANGE;
    }

    std::u16string materializeParts() const;
    std::optional<std::u16string_view> prefix_;
    char16_t exchange_;
    std::u16string_view tail_;
    std::optional<std::size_t> units_;
};
} // namespace org::ttldtor::qdcxx::events::market_symbols::detail
