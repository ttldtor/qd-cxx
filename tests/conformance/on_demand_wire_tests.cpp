// Copyright (c) 2026 ttldtor.
// SPDX-License-Identifier: BSL-1.0
#include "../../src/api/on_demand_wire.hpp"
#include "../../src/detail/owned_storage_geometry.hpp"
#include "../fixtures/ondemand/fixture.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <new>
#include <vector>
#ifdef _WIN32
#    include <malloc.h>
#endif

namespace {
namespace q = org::ttldtor::qdcxx;
namespace api = q::api::detail;
namespace fixture = q::test::ondemand;
thread_local bool measuring = false;
thread_local std::size_t allocations = 0;

/** Decode the checked synthetic oracle fixture before observing the operation under test. */
std::vector<std::byte> unhex(std::string_view text) {
    std::vector<std::byte> bytes;
    const auto digit = [](char value) {
        return value <= '9' ? value - '0' : value - 'a' + 10;
    };

    for (std::size_t index = 0; index < text.size(); index += 2)
        bytes.push_back(static_cast<std::byte>(16 * digit(text[index]) + digit(text[index + 1])));

    return bytes;
}

/** Count only replaceable C++ allocation calls made by the synchronous wire operation. */
struct AllocationScope {
    AllocationScope() {
        allocations = 0;
        measuring = true;
    }

    ~AllocationScope() {
        measuring = false;
    }
};

/** Report a failed standalone conformance check without allocating an error string. */
void require(bool value, const char *message) {
    if (!value) {
        std::fprintf(stderr, "%s\n", message);
        std::exit(1);
    }
}
} // namespace

void *operator new(std::size_t bytes) {
    if (measuring)
        ++allocations;

    if (auto *result = std::malloc(bytes ? bytes : 1))
        return result;

    throw std::bad_alloc();
}

void operator delete(void *value) noexcept {
    std::free(value);
}

void operator delete(void *value, std::size_t) noexcept {
    std::free(value);
}

void *operator new[](std::size_t bytes) {
    return ::operator new(bytes);
}

void operator delete[](void *value) noexcept {
    ::operator delete(value);
}

void operator delete[](void *value, std::size_t) noexcept {
    ::operator delete(value);
}

void *operator new(std::size_t bytes, const std::nothrow_t &) noexcept {
    try {
        return ::operator new(bytes);
    } catch (...) {
        return nullptr;
    }
}

void *operator new[](std::size_t bytes, const std::nothrow_t &) noexcept {
    try {
        return ::operator new[](bytes);
    } catch (...) {
        return nullptr;
    }
}

void operator delete(void *value, const std::nothrow_t &) noexcept {
    ::operator delete(value);
}

void operator delete[](void *value, const std::nothrow_t &) noexcept {
    ::operator delete[](value);
}

void *operator new(std::size_t bytes, std::align_val_t alignment) {
    if (measuring)
        ++allocations;

#ifdef _WIN32

    if (auto *result = _aligned_malloc(bytes ? bytes : 1, static_cast<std::size_t>(alignment)))
        return result;

#else
    void *result = nullptr;

    if (posix_memalign(&result, static_cast<std::size_t>(alignment), bytes ? bytes : 1) == 0)
        return result;

#endif
    throw std::bad_alloc();
}

void operator delete(void *value, std::align_val_t) noexcept {
#ifdef _WIN32
    _aligned_free(value);
#else
    std::free(value);
#endif
}

void operator delete(void *value, std::size_t, std::align_val_t alignment) noexcept {
    ::operator delete(value, alignment);
}

void *operator new[](std::size_t bytes, std::align_val_t alignment) {
    return ::operator new(bytes, alignment);
}

void operator delete[](void *value, std::align_val_t alignment) noexcept {
    ::operator delete(value, alignment);
}

void operator delete[](void *value, std::size_t, std::align_val_t alignment) noexcept {
    ::operator delete(value, alignment);
}

void *operator new(std::size_t bytes, std::align_val_t alignment, const std::nothrow_t &) noexcept {
    try {
        return ::operator new(bytes, alignment);
    } catch (...) {
        return nullptr;
    }
}

void *operator new[](std::size_t bytes, std::align_val_t alignment, const std::nothrow_t &) noexcept {
    try {
        return ::operator new[](bytes, alignment);
    } catch (...) {
        return nullptr;
    }
}

void operator delete(void *value, std::align_val_t alignment, const std::nothrow_t &) noexcept {
    ::operator delete(value, alignment);
}

void operator delete[](void *value, std::align_val_t alignment, const std::nothrow_t &) noexcept {
    ::operator delete[](value, alignment);
}

/** Verify oracle bytes and the maximum existing symbol without wire-side string allocations. */
int main() {
    const auto reference = unhex(fixture::REQUEST);
    auto response = unhex(fixture::RESPONSE_750MS);
    api::OnDemandRequest request{u"MOCK", std::chrono::sys_time{std::chrono::milliseconds{1707748205000}}, 1234};
    {
        AllocationScope scope;
        const auto encoded = api::encodeOnDemandRequest(request);
        require(encoded.has_value(), "valid replay request refused");
        require(allocations == 0, "replay request encoding allocated string backing");
        const auto body = std::span(encoded->bytes).first(encoded->size).last(reference.size());
        require(std::ranges::equal(body, reference), "replay request differs from the Java fixture");
    }

    const std::array marker{std::byte{4}, std::byte{'M'}, std::byte{'O'}, std::byte{'C'}, std::byte{'K'}};
    const auto at = std::ranges::search(response, marker).begin();
    require(at != response.end(), "fixture symbol missing");
    const auto offset = static_cast<std::size_t>(at - response.begin());
    const auto extra = api::ON_DEMAND_MAXIMUM_SYMBOL - 4;

    // These three one-byte compact lengths enclose the symbol in the uncompressed oracle response.
    for (const auto index : {std::size_t{0}, offset - 3, offset - 2})
        response[index] = static_cast<std::byte>(std::to_integer<unsigned>(response[index]) + extra);

    response[offset] = static_cast<std::byte>(api::ON_DEMAND_MAXIMUM_SYMBOL);
    response.insert(response.begin() + static_cast<std::ptrdiff_t>(offset + marker.size()), extra, std::byte{'K'});
    std::array<char16_t, api::ON_DEMAND_MAXIMUM_SYMBOL> maximumSymbol;
    std::ranges::fill(maximumSymbol, u'K');
    std::ranges::copy(std::u16string_view(u"MOCK"), maximumSymbol.begin());

    {
        AllocationScope scope;
        request = api::OnDemandRequest(std::u16string_view(maximumSymbol.data(), maximumSymbol.size()), request.from,
                                       request.port);
        const auto independent = request;
        require(allocations == 0, "bounded request construction or copying allocated symbol storage");
        require(independent.symbol() == request.symbol(), "request copy changed the exact symbol");
        require(independent.symbol().data() != request.symbol().data(), "request copy borrowed source text");
    }

    {
        AllocationScope scope;
        const auto decoded = api::decodeOnDemandResponse(response, request);
        require(decoded.has_value() && decoded->size == 2, "maximum-symbol replay response refused");

        if constexpr (q::detail::storage_geometry::translationUnitProfile() !=
                      q::detail::storage_geometry::Profile::UNKNOWN)
            require(allocations == 0, "replay response decoding allocated string backing");

        require(decoded->records[1].time - decoded->records[0].time == 750, "replay event timing changed");
    }

    std::puts("OnDemand wire: oracle request, maximum symbol and timing passed");

    if constexpr (q::detail::storage_geometry::translationUnitProfile() !=
                  q::detail::storage_geometry::Profile::UNKNOWN)
        std::puts("Qualified storage: zero request and response string allocations");
}
