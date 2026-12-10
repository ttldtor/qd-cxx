// Copyright (c) 2026 ttldtor.
// SPDX-License-Identifier: BSL-1.0
#pragma once

namespace org::ttldtor::qdcxx::transport::detail {
/** Synchronous recovery admission immediately before constructing the first native SDK object. */
struct SourceSdkEntry {
    void *context{};
    bool (*tryEnter)(void *) noexcept {};
};
} // namespace org::ttldtor::qdcxx::transport::detail
