// Copyright (c) 2026 ttldtor.
// SPDX-License-Identifier: BSL-1.0
#pragma once

#include "qd/api/feed.hpp"

#include <algorithm>
#include <array>
#include <span>
#include <string_view>

namespace org::ttldtor::qdcxx::api::detail {

inline constexpr std::size_t ON_DEMAND_MAXIMUM_SYMBOL = 16;
inline constexpr std::size_t ON_DEMAND_MAXIMUM_REQUEST = 512;
inline constexpr std::size_t ON_DEMAND_MAXIMUM_HEADER = 2048;
inline constexpr std::size_t ON_DEMAND_MAXIMUM_BODY = 8192;
inline constexpr std::size_t ON_DEMAND_MAXIMUM_EVENTS = 64;
inline constexpr auto ON_DEMAND_NETWORK_DEADLINE = std::chrono::seconds{5};
inline constexpr auto ON_DEMAND_MAXIMUM_WINDOW = std::chrono::milliseconds{60000};

/** One bounded owning request; copying it never allocates or borrows another request's symbol. */
class OnDemandRequest {
    std::array<char16_t, ON_DEMAND_MAXIMUM_SYMBOL> symbol_{};
    std::size_t symbolUnits_ = 0;

    public:
    std::chrono::sys_time<std::chrono::milliseconds> from{}; ///< Inclusive requested replay start.
    std::uint16_t port = 0;                                  ///< Explicit loopback endpoint; zero remains invalid.

    OnDemandRequest() = default;

    /** Own the existing wire profile's exact bounded symbol without heap backing.
     * @param symbol Borrowed exact UTF-16 through this call; oversized input remains an invalid empty request.
     * @param start Inclusive replay start, validated by validOnDemandRequest.
     * @param loopbackPort Explicit loopback service port, validated before network entry.
     */
    OnDemandRequest(std::u16string_view symbol, std::chrono::sys_time<std::chrono::milliseconds> start,
                    std::uint16_t loopbackPort) noexcept
        : from(start), port(loopbackPort) {
        if (symbol.size() <= symbol_.size()) {
            std::copy(symbol.begin(), symbol.end(), symbol_.begin());
            symbolUnits_ = symbol.size();
        }
    }

    /** @return Exact owned symbol until this request is assigned or destroyed; empty is invalid. */
    [[nodiscard]] std::u16string_view symbol() const noexcept {
        return {symbol_.data(), symbolUnits_};
    }
};

struct OnDemandWireRequest {
    std::array<std::byte, ON_DEMAND_MAXIMUM_REQUEST> bytes{};
    std::size_t size = 0;
};

struct OnDemandRecord {
    std::int64_t time;
    std::array<std::int32_t, 8> fields;
};

struct OnDemandResponse {
    std::array<OnDemandRecord, ON_DEMAND_MAXIMUM_EVENTS> records{};
    std::size_t size = 0;
};

bool validOnDemandRequest(const OnDemandRequest &request) noexcept;

std::expected<OnDemandWireRequest, Diagnostic> encodeOnDemandRequest(const OnDemandRequest &request);

std::expected<std::optional<std::span<const std::byte>>, Diagnostic> readOnDemandHttp(std::span<const std::byte> bytes);

std::expected<OnDemandResponse, Diagnostic> decodeOnDemandResponse(std::span<const std::byte> bytes,
                                                                   const OnDemandRequest &request);

} // namespace org::ttldtor::qdcxx::api::detail
