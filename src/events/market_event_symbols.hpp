// Copyright (c) 2026 ttldtor.
// SPDX-License-Identifier: BSL-1.0
#pragma once

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>

namespace org::ttldtor::qdcxx::events::market_symbols::detail {
/** How a fresh owning string receives its characters. */
enum class SymbolBuilder {
    RANGE,         ///< Construct from one contiguous UTF-16 range.
    RESERVED_PARTS ///< Reserve the final length, then append slices and an optional regional suffix.
};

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
    static BorrowedMarketSymbolConstruction literal(std::optional<std::u16string_view> symbol) noexcept;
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
                                                                         std::size_t limit) noexcept;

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
    std::u16string materialize() const;
    /** Preserve the absent result of nullable public operations.
     * @return Fresh owning string for a present construction, otherwise nullopt.
     * @throws std::length_error The final size exceeds string capacity.
     * @throws std::bad_alloc Backing allocation failed.
     */
    std::optional<std::u16string> materializeOptional() const;

    private:
    BorrowedMarketSymbolConstruction(std::optional<std::u16string_view> prefix, char16_t exchange,
                                     std::u16string_view tail) noexcept;
    SymbolBuilder builder() const noexcept;
    std::optional<std::u16string_view> prefix_;
    char16_t exchange_;
    std::u16string_view tail_;
    std::optional<std::size_t> units_;
};
} // namespace org::ttldtor::qdcxx::events::market_symbols::detail
