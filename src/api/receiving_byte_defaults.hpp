// Copyright (c) 2026 ttldtor.
// SPDX-License-Identifier: BSL-1.0
#pragma once

#include "qd/api/feed.hpp"
#include <cstddef>
#include <expected>

namespace org::ttldtor::qdcxx::api::detail {
inline constexpr std::size_t DEFAULT_RECEIVING_BASE_INPUT_BYTES = 64 * 1024 * 1024;
/** Conditional resolver backing from the pinned DNS adapter; capacity alone does not allocate it. */
extern const std::size_t DEFAULT_RECEIVING_DNS_INPUT_BYTES;
inline constexpr std::size_t DEFAULT_RECEIVING_RUNTIME_RETAINED_BYTES = 32 * 1024 * 1024;

/** Resolved local policy; the configuration's original requested optional is never changed. */
struct ResolvedReceivingPolicy {
    ReceivingResourcePolicy policy;
    bool defaultSelected = false;
};

/** Resolve omission to finite receiving bytes without allocating, calling providers or entering an SDK.
 * Explicit named legacy is returned unchanged. Byte admission refuses conflicting legacy receiving settings.
 * Default catalogs require the actual linked factory certificate; external registries keep their separate path.
 * The default initially has INPUT only: the producer attaches the returned network allowance on first network
 * intent, before publishing that intent. Tape never constructs OUTPUT. INPUT includes operational backing and
 * the DNS envelope because the route is selected later; numeric routes leave the DNS capacity unallocated.
 * TLS adds its supplied validated instance envelope and exact source C++ fee, independently of the shared host.
 */
[[nodiscard]] std::expected<ResolvedReceivingPolicy, Diagnostic>
resolveReceivingPolicy(const RuntimeOptions &runtime, const EndpointOptions &options) noexcept;

/** Separate allowance used only on a default endpoint's first network or OnDemand source intent. */
[[nodiscard]] ReceivingOutputBytes defaultReceivingNetworkOutput() noexcept;
} // namespace org::ttldtor::qdcxx::api::detail
