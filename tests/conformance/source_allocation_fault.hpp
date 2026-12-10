// Copyright (c) 2026 ttldtor.
// SPDX-License-Identifier: BSL-1.0
#pragma once

#include <cstdint>
#include <cstdlib>
#include <new>
#include <optional>
#ifdef _WIN32
#    include <malloc.h>
#endif

// Included once in each standalone conformance executable that checks source allocation ordinals.
namespace source_allocation_test {
inline thread_local std::optional<std::size_t> remaining;

struct Fault {
    explicit Fault(std::size_t ordinal) noexcept {
        remaining = ordinal;
    }

    ~Fault() {
        remaining.reset();
    }
};

inline void beforeRequest() {
    if (remaining) {
        if (*remaining == 0) {
            remaining.reset();
            throw std::bad_alloc{};
        }

        --*remaining;
    }
}

/** Observe ordinary storage deallocation only while an isolated test has a live observer. */
inline thread_local void (*ordinaryDeleteObserver)(std::uintptr_t, bool) noexcept = nullptr;

inline void freeOrdinary(void *memory) noexcept {
    const auto observer = ordinaryDeleteObserver;
    const auto address = reinterpret_cast<std::uintptr_t>(memory);

    if (observer)
        observer(address, false);

    std::free(memory);

    if (observer)
        observer(address, true);
}

inline void freeAligned(void *memory) noexcept {
#ifdef _WIN32
    _aligned_free(memory);
#else
    std::free(memory);
#endif
}
} // namespace source_allocation_test

void *operator new(std::size_t bytes) {
    source_allocation_test::beforeRequest();

    if (auto *memory = std::malloc(bytes ? bytes : 1))
        return memory;

    throw std::bad_alloc{};
}

void *operator new[](std::size_t bytes) {
    return ::operator new(bytes);
}

void operator delete(void *memory) noexcept {
    source_allocation_test::freeOrdinary(memory);
}

void operator delete[](void *memory) noexcept {
    source_allocation_test::freeOrdinary(memory);
}

void operator delete(void *memory, std::size_t) noexcept {
    source_allocation_test::freeOrdinary(memory);
}

void operator delete[](void *memory, std::size_t) noexcept {
    source_allocation_test::freeOrdinary(memory);
}

void *operator new(std::size_t bytes, std::align_val_t alignment) {
    source_allocation_test::beforeRequest();
    const auto align = static_cast<std::size_t>(alignment);
#ifdef _WIN32

    if (auto *memory = _aligned_malloc(bytes ? bytes : 1, align))
        return memory;

#else
    void *memory = nullptr;

    if (posix_memalign(&memory, align < sizeof(void *) ? sizeof(void *) : align, bytes ? bytes : 1) == 0)
        return memory;

#endif
    throw std::bad_alloc{};
}

void *operator new[](std::size_t bytes, std::align_val_t alignment) {
    return ::operator new(bytes, alignment);
}

void operator delete(void *memory, std::align_val_t) noexcept {
    source_allocation_test::freeAligned(memory);
}

void operator delete[](void *memory, std::align_val_t) noexcept {
    source_allocation_test::freeAligned(memory);
}

void operator delete(void *memory, std::size_t, std::align_val_t) noexcept {
    source_allocation_test::freeAligned(memory);
}

void operator delete[](void *memory, std::size_t, std::align_val_t) noexcept {
    source_allocation_test::freeAligned(memory);
}

/** Route nothrow scalar storage through the same fault and deallocation family.
 * @param bytes Requested storage size; zero retains the ordinary replacement behavior.
 * @param tag Standard nothrow dispatch marker.
 * @return Ordinary storage, or null after a failed allocation without propagating an exception.
 */
void *operator new(std::size_t bytes, const std::nothrow_t &tag) noexcept {
    static_cast<void>(tag);
    try {
        return ::operator new(bytes);
    } catch (...) {
        return nullptr;
    }
}

/** Route nothrow array storage through the ordinary replaced array allocator.
 * @param bytes Complete array request, including any implementation cookie.
 * @param tag Standard nothrow dispatch marker.
 * @return Matching array storage, or null on allocation failure.
 */
void *operator new[](std::size_t bytes, const std::nothrow_t &tag) noexcept {
    static_cast<void>(tag);
    try {
        return ::operator new[](bytes);
    } catch (...) {
        return nullptr;
    }
}

/** Match scalar nothrow construction failure without bypassing the delete observer.
 * @param memory Storage from the corresponding scalar nothrow allocator, or null.
 * @param tag Standard nothrow dispatch marker.
 */
void operator delete(void *memory, const std::nothrow_t &tag) noexcept {
    static_cast<void>(tag);
    ::operator delete(memory);
}

/** Match array nothrow construction failure through the existing ordinary observer.
 * @param memory Array allocation start, before any implementation cookie, or null.
 * @param tag Standard nothrow dispatch marker.
 */
void operator delete[](void *memory, const std::nothrow_t &tag) noexcept {
    static_cast<void>(tag);
    ::operator delete[](memory);
}

/** Route aligned nothrow scalar storage through the same aligned fault hook.
 * @param bytes Requested storage size, with ordinary zero-size handling.
 * @param alignment Required allocation alignment.
 * @param tag Standard nothrow dispatch marker.
 * @return Matching aligned storage, or null on allocation failure.
 */
void *operator new(std::size_t bytes, std::align_val_t alignment, const std::nothrow_t &tag) noexcept {
    static_cast<void>(tag);
    try {
        return ::operator new(bytes, alignment);
    } catch (...) {
        return nullptr;
    }
}

/** Route aligned nothrow arrays through the same aligned array fault hook.
 * @param bytes Complete array request, including any implementation cookie.
 * @param alignment Required allocation alignment.
 * @param tag Standard nothrow dispatch marker.
 * @return Matching aligned array storage, or null on allocation failure.
 */
void *operator new[](std::size_t bytes, std::align_val_t alignment, const std::nothrow_t &tag) noexcept {
    static_cast<void>(tag);
    try {
        return ::operator new[](bytes, alignment);
    } catch (...) {
        return nullptr;
    }
}

/** Match aligned scalar nothrow construction failure through the platform's existing aligned free.
 * @param memory Corresponding aligned allocation, or null.
 * @param alignment Alignment supplied to the matching allocator.
 * @param tag Standard nothrow dispatch marker.
 */
void operator delete(void *memory, std::align_val_t alignment, const std::nothrow_t &tag) noexcept {
    static_cast<void>(tag);
    ::operator delete(memory, alignment);
}

/** Match aligned array nothrow construction failure through the existing aligned array deleter.
 * @param memory Array allocation start, before any implementation cookie, or null.
 * @param alignment Alignment supplied to the matching allocator.
 * @param tag Standard nothrow dispatch marker.
 */
void operator delete[](void *memory, std::align_val_t alignment, const std::nothrow_t &tag) noexcept {
    static_cast<void>(tag);
    ::operator delete[](memory, alignment);
}
