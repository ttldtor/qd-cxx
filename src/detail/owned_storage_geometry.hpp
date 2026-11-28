// Copyright (c) 2026 ttldtor.
// SPDX-License-Identifier: BSL-1.0
#pragma once

#include <algorithm>
#include <cstddef>
#include <limits>
#include <optional>
#include <string>

namespace org::ttldtor::qdcxx::detail::storage_geometry {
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

[[maybe_unused]] static constexpr Profile translationUnitProfile() noexcept {
#if defined(_MSC_VER) && _MSC_VER == 1942 && defined(_M_X64) && defined(_DLL) && !defined(_DEBUG) &&                   \
    defined(NDEBUG) && _MSVC_STL_VERSION == 143 && _MSVC_STL_UPDATE == 202408L && _ITERATOR_DEBUG_LEVEL == 0 &&        \
    !defined(__clang__)

    return Profile::MSVC_1442;
#elif defined(__linux__) && defined(__x86_64__) && __SIZEOF_SIZE_T__ == 8 && defined(__GNUC__) && __GNUC__ == 13 &&    \
    __GNUC_MINOR__ == 3 && !defined(__clang__) && __GLIBCXX__ == 20240904 && _GLIBCXX_USE_CXX11_ABI == 1 &&            \
    !defined(_GLIBCXX_DEBUG)

    return Profile::LIBSTDCXX_13;
#else

    return Profile::UNKNOWN;
#endif
}
} // namespace org::ttldtor::qdcxx::detail::storage_geometry
