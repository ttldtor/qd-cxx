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
