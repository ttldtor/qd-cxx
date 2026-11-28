// Copyright (c) 2026 ttldtor.
// SPDX-License-Identifier: BSL-1.0
#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace org::ttldtor::qdcxx::events::detail::owned_fields {
/** Explicit geometry of a qualified native allocator and STL. */
enum class Profile {
    UNKNOWN,     ///< No proven physical request.
    MSVC_1442,   ///< x64 Release /MD.
    LIBSTDCXX_13 ///< x86-64 C++11 string ABI.
};
/** Operation used to allocate the final UTF-16 character sequence. */
enum class StringBuilder {
    RANGE,         ///< Fresh contiguous range constructor.
    RESERVED_PARTS ///< Fresh reserve followed by bounded appends.
};
/** @return The supported profile of the compiled event-symbol library, or UNKNOWN. */
Profile buildProfile() noexcept;

/** @param profile Qualified target profile.
 * @param units Exact final UTF-16 length excluding the terminator.
 * @param builder Actual fresh string construction operation.
 * @return Requested allocator element bytes, or nullopt for unsupported or unrepresentable geometry.
 */
inline constexpr std::optional<std::size_t> textRequest(Profile profile, std::size_t units,
                                                        StringBuilder builder = StringBuilder::RANGE) noexcept {
    if (profile == Profile::UNKNOWN) {
        return std::nullopt;
    }

    constexpr std::size_t LOCAL_CAPACITY = 7;

    if (units <= LOCAL_CAPACITY) {
        return 0;
    }

    constexpr auto ALLOC_MAX = std::numeric_limits<std::size_t>::max() / sizeof(char16_t);
    // Both ABIs reserve the terminator; C++23 libstdc++ additionally halves this upper bound.
    const auto maxUnits = profile == Profile::MSVC_1442 ? ALLOC_MAX - 1 : (ALLOC_MAX - 1) / 2;

    if (units > maxUnits) {
        return std::nullopt;
    }

    auto capacity = units;

    if (profile == Profile::MSVC_1442) {
        constexpr std::size_t CAPACITY_MASK = 7;
        capacity = std::min(units | CAPACITY_MASK, maxUnits);
    } else if (builder == StringBuilder::RESERVED_PARTS) {
        capacity = std::max(units, 2 * LOCAL_CAPACITY);
    }

    return (capacity + 1) * sizeof(char16_t);
}

/** @param profile Qualified target profile.
 * @param bytes Number of byte elements in the contiguous range.
 * @return Exact byte-vector allocator request, or nullopt on unsupported or unrepresentable geometry.
 */
inline constexpr std::optional<std::size_t> byteRequest(Profile profile, std::size_t bytes) noexcept {
    if (profile == Profile::UNKNOWN || bytes > static_cast<std::size_t>(std::numeric_limits<std::ptrdiff_t>::max())) {
        return std::nullopt;
    }

    return bytes;
}

/** @param text Borrowed unchanged UTF-16 range.
 * @return Independent literal copy, preserving all code units.
 * @throws std::length_error The string exceeds max_size().
 * @throws std::bad_alloc The allocator cannot provide backing.
 */
inline std::u16string ownText(std::u16string_view text) {
    return std::u16string(text);
}

/** @param text Borrowed optional literal range.
 * @return Independent nullable string. Present empty input stays present.
 * @throws std::length_error The string exceeds max_size().
 * @throws std::bad_alloc The allocator cannot provide backing.
 */
inline std::optional<std::u16string> ownNullableText(std::optional<std::u16string_view> text) {
    return text ? std::optional<std::u16string>(std::in_place, *text) : std::nullopt;
}

/** @param bytes Borrowed nullable wire body; no decoding occurs.
 * @return Fresh byte vector constructed from a contiguous range, or null for absent input.
 * @throws std::length_error The range exceeds vector capacity.
 * @throws std::bad_alloc The allocator cannot provide backing.
 */
inline std::optional<std::vector<std::byte>> ownBytes(std::optional<std::span<const std::byte>> bytes) {
    return bytes ? std::optional<std::vector<std::byte>>(std::in_place, bytes->begin(), bytes->end()) : std::nullopt;
}

/** Decoded packed ShortString; all eight code units live in this value and no pointer is retained. */
class PackedShortString {
    public:
    /** @param code Full signed Java long; a signed int caller must preserve sign extension. */
    explicit constexpr PackedShortString(std::int64_t code) noexcept {
        auto bits = static_cast<std::uint64_t>(code);
        constexpr std::uint64_t BYTE_MASK = 0xff;
        constexpr unsigned BITS_PER_BYTE = 8;

        while (bits) {
            const auto byte = static_cast<char16_t>(bits & BYTE_MASK);

            if (byte) {
                units_[--begin_] = byte;
            }

            bits >>= BITS_PER_BYTE;
        }
    }

    /** @return Decoded UTF-16 length. Zero represents a null ShortString. */
    constexpr std::size_t size() const noexcept {
        return units_.size() - begin_;
    }

    /** @return Fresh nullable decoded string.
     * @throws std::bad_alloc The allocator cannot provide non-SSO backing.
     */
    std::optional<std::u16string> materialize() const {
        if (size() == 0) {
            return std::nullopt;
        }

        return ownText({units_.data() + begin_, size()});
    }

    private:
    std::array<char16_t, sizeof(std::uint64_t)> units_{};
    std::size_t begin_ = units_.size();
};
} // namespace org::ttldtor::qdcxx::events::detail::owned_fields
