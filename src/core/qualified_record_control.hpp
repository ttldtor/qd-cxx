// Copyright (c) 2026 ttldtor.
// SPDX-License-Identifier: BSL-1.0
#pragma once

#include "../detail/owned_storage_geometry.hpp"
#include "shared_record_block.hpp"

namespace org::ttldtor::qdcxx::core::detail {
/** Size of the actual non-array allocate_shared control for the exact allocator supplied at the call site.
 * Constructor arguments are absent from both STL control types. Unknown implementations refuse without a probe.
 */
template <class T, class Allocator>
[[nodiscard]] static constexpr std::optional<std::size_t> qualifiedAllocatorControlBytes() noexcept {
    static_assert(!std::is_array_v<T>);
    namespace geometry = qdcxx::detail::storage_geometry;

    if constexpr (geometry::translationUnitProfile() == geometry::Profile::UNKNOWN)
        return std::nullopt;

#if defined(_MSC_VER) && _MSC_VER == 1942 && defined(_MSVC_STL_VERSION) && _MSVC_STL_UPDATE == 202408L
    using Control = std::_Ref_count_obj_alloc3<std::remove_cv_t<T>, Allocator>;

    return sizeof(Control);
#elif defined(__GLIBCXX__) && defined(_GLIBCXX_RELEASE) && _GLIBCXX_RELEASE == 13
    using Control = std::_Sp_counted_ptr_inplace<T, Allocator, __gnu_cxx::__default_lock_policy>;

    return sizeof(Control);
#else

    return std::nullopt;
#endif
}

/** Qualified control for the default immutable-record allocator. */
template <class T> [[nodiscard]] static constexpr std::optional<std::size_t> qualifiedRecordControlBytes() noexcept {
    return qualifiedAllocatorControlBytes<T, RecordBlockAllocator<T>>();
}
} // namespace org::ttldtor::qdcxx::core::detail
