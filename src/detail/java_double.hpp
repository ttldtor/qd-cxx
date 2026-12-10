// Copyright (c) 2026 ttldtor.
// SPDX-License-Identifier: BSL-1.0
#pragma once
#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace org::ttldtor::qdcxx::detail {
/** Decimal digits and the exponent of the leading digit for a positive finite binary64. */
struct DecimalDigits {
    std::string digits; ///< Significant decimal digits without a point or sign.
    int exponent;       ///< Power of ten of the leading digit.
};

/** Generate the reference binary64 decimal digits without choosing a consumer's rendering policy.
 * @param value Positive finite nonzero binary64 value.
 * @return Exact reference digit sequence and its leading decimal exponent.
 * @throws std::bad_alloc String allocation fails.
 */
DecimalDigits decimalDigits(double value);
/** Compare a positive finite normal binary64 with complete fixed-point decimal text.
 * @param value Positive finite normal binary64 value.
 * @param text Unsigned decimal digits with at most one point, without exponent.
 * @return Negative, zero or positive when the binary value is below, equal or above the text.
 */
int compareBinaryToDecimal(double value, std::string_view text);
/** Parse Java binary64 text, including trimming, hexadecimal literals and overflow.
 * @param value Borrowed UTF-16 text, not retained.
 * @return Parsed value, preserving signed zero; nullopt for invalid syntax.
 * @throws std::bad_alloc Temporary ASCII allocation fails; never converted into a syntax error.
 * @throws std::length_error Temporary string exceeds its maximum size.
 */
std::optional<double> parseJavaDouble(std::u16string_view value);
/** Parse through the same numeric implementation using previously funded storage.
 * @param value Borrowed UTF-16 text, not retained.
 * @param scratch Caller-owned ASCII storage with at least value.size() slots; borrowed through return.
 * @return Parsed reference value or nullopt for invalid syntax; performs no allocation.
 * @throws std::length_error The supplied storage is too small.
 */
std::optional<double> parseJavaDouble(std::u16string_view value, std::span<char> scratch);
/** @param value Any binary64 value.
 * @return Java signed64 narrowing: NaN zero, saturated overflow, truncation otherwise.
 */
std::int64_t javaLong(double value) noexcept;
/** @param value Any binary64 value.
 * @return Owned Candle numeric text with Java integer-first rendering and Java 8 double digits.
 * @throws std::bad_alloc Output allocation fails.
 * @throws std::length_error Output exceeds string capacity.
 */
std::u16string formatCandleDouble(double value);

/** The digit engine emits at most 20 digits. Scientific notation adds a sign, point, E,
 * exponent sign and at most three exponent digits (-324 through 308, plus rounding).
 * Fixed notation has at most two leading fractional zeroes in the chosen magnitude interval.
 * The extra two code units allow a Candle period's longest unit suffix.
 */
struct CandleNumberText {
    static constexpr std::size_t DIGIT_ITERATIONS = 20;
    static constexpr std::size_t NUMBER_UNITS = DIGIT_ITERATIONS + 7;
    static constexpr std::size_t MAX_TYPE_SUFFIX = 2;
    static constexpr std::size_t CAPACITY = NUMBER_UNITS + MAX_TYPE_SUFFIX;
    std::array<char16_t, CAPACITY> units{};
    std::size_t size = 0;

    std::u16string_view view() const noexcept {
        return {units.data(), size};
    }
};

/** Render without allocations, using the same integer branch and digit engine as the owning adapter. */
CandleNumberText renderCandleDouble(double value) noexcept;
} // namespace org::ttldtor::qdcxx::detail
