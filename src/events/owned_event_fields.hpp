// Copyright (c) 2026 ttldtor.
// SPDX-License-Identifier: BSL-1.0
#pragma once

#include "../detail/owned_storage_geometry.hpp"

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
using qdcxx::detail::storage_geometry::byteRequest;
using qdcxx::detail::storage_geometry::Profile;
using qdcxx::detail::storage_geometry::StringBuilder;
using qdcxx::detail::storage_geometry::textRequest;
Profile buildProfile() noexcept;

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
