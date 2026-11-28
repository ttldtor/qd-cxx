// Copyright (c) 2026 ttldtor.
// SPDX-License-Identifier: BSL-1.0
#pragma once

#include "shared_record_block.hpp"

#include <memory>
#include <new>

namespace org::ttldtor::qdcxx::core::detail {

/** Allocation argument for array new. The compiler supplies the full request including its array cookie. */
struct RecordArrayRequest {
    std::size_t prepaid;      ///< Exact bytes the caller holds until deletion of the resulting array.
    bool measure;             ///< Report the request without allocating or constructing the first element.
    std::size_t observed = 0; ///< Written by the allocation function; all actual calls have a positive element count.
};

} // namespace org::ttldtor::qdcxx::core::detail

/** Measure or allocate one normally aligned array with the caller's prepaid geometry.
 * @param bytes Compiler-generated allocation size including array overhead.
 * @param request Whether to measure or verify the already reserved amount.
 * @return Null for measurement, insufficient prepayment or allocation failure. Otherwise, ordinary array storage.
 */
inline void *operator new[](std::size_t bytes,
                            org::ttldtor::qdcxx::core::detail::RecordArrayRequest &request) noexcept {
    request.observed = bytes;

    if (request.measure || bytes != request.prepaid) {
        return nullptr;
    }

    return ::operator new[](bytes, std::nothrow);
}

/** Release a failed construction through the matching ordinary array allocation function.
 * @param pointer Start of the allocation, before any implementation array cookie.
 * @param request Admission argument from the corresponding array new expression.
 */
inline void operator delete[](void *pointer, org::ttldtor::qdcxx::core::detail::RecordArrayRequest &request) noexcept {
    static_cast<void>(request);
    ::operator delete[](pointer);
}

namespace org::ttldtor::qdcxx::core::detail {

/** Element types compatible with global array allocation and the ordinary array deleter used by unique_ptr.
 * @tparam T Complete array element from the SDK, with default alignment and no class-specific array delete.
 */
template <class T>
concept FundedArrayElement =
    alignof(T) <= __STDCPP_DEFAULT_NEW_ALIGNMENT__ && !requires(void *p) { T::operator delete[](p); } &&
    !requires(void *p, std::size_t n) { T::operator delete[](p, n); } &&
    !requires(void *p, std::align_val_t a) { T::operator delete[](p, a); } &&
    !requires(void *p, std::size_t n, std::align_val_t a) { T::operator delete[](p, n, a); };

/** Use the same array new expression for qualification and materialization.
 * @tparam T Element supported by the global array allocation/deallocation pair.
 * @param request Measure or verify the prepaid allocation geometry.
 * @param count Positive number of elements.
 * @return Array compatible with ordinary array delete, or a pre-allocation measurement/error.
 */
template <FundedArrayElement T>
std::unique_ptr<T[]> requestRecordArray(RecordArrayRequest &request, std::size_t count) {
    if (count > std::numeric_limits<std::size_t>::max() / sizeof(T)) {
        throw RecordBlockError::SIZE_OVERFLOW;
    }

    std::unique_ptr<T[]> result(::new (request) T[count]);

    if (!request.observed || (!request.measure && request.observed != request.prepaid)) {
        throw RecordBlockError::SIZE_OVERFLOW;
    }

    if (!request.measure && !result) {
        throw std::bad_alloc{};
    }

    return result;
}

/** Measure a concrete array new expression without constructing elements or allocating backing.
 * @tparam T Normally aligned, default-constructible array element.
 * @param count Number of elements. Zero selects an absent array.
 * @return Complete compiler allocation request for the selected count.
 */
template <FundedArrayElement T> std::size_t recordArrayBytes(std::size_t count) {
    if (!count) {
        return 0;
    }

    RecordArrayRequest request{0, true};
    (void)requestRecordArray<T>(request, count);

    return request.observed;
}

/** Default-initialize an exact array after admission. Scalar elements must be written before use.
 * @tparam T Normally aligned, default-constructible array element.
 * @param count Number of elements in the measured request.
 * @param bytes Its pre-admitted compiler allocation size.
 * @return Owning array, empty for zero elements. The caller releases its grant after resetting this owner.
 */
template <FundedArrayElement T> std::unique_ptr<T[]> prepaidRecordArray(std::size_t count, std::size_t bytes) {
    if (!count) {
        return {};
    }

    RecordArrayRequest request{bytes, false};

    return requestRecordArray<T>(request, count);
}

} // namespace org::ttldtor::qdcxx::core::detail
