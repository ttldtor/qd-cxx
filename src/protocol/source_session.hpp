// Copyright (c) 2026 ttldtor.
// SPDX-License-Identifier: BSL-1.0
#pragma once

#include "qd/protocol/live_session.hpp"
#include "source_writer.hpp"

namespace org::ttldtor::qdcxx::protocol::detail {

/** Prepared configuration for one generation drawing on the endpoint's physical capacity. */
struct SourceSession {
    const core::detail::SourceByteDomains &domains;
    SourceWriter &writer;
    std::size_t decodedFrameBytes;
    std::size_t outputFrameBytes;
    std::size_t permanentInputBytes; ///< Other fixed source backing, including the input counter.

    std::size_t otherOutputBytes = 0;  ///< Persistent endpoint OUTPUT in addition to its root and this epoch's writer.
    std::size_t startupInputBytes = 0; ///< Resolver backing held during creation and retired before receiving DATA.
    core::detail::RecordBlockError *pressure = nullptr; ///< Synchronous output written only on physical refusal.
    bool outputPressure = false; ///< Identifies the domain when the current creation encounters output refusal.

    /** Borrowed only by create(), after both domains pass their intrinsic size checks. */
    struct StartupBacking {
        std::size_t bytes;
        core::detail::RecordByteReservation credit{};
    };

    StartupBacking *startupBacking = nullptr;

    [[nodiscard]] std::expected<LiveSession, LiveError> create(LiveLimits limits, LiveWork &work);
    [[nodiscard]] static SourceOutputQuota *outputQuota(LiveSession &session) noexcept;
    [[nodiscard]] static bool retryInput(const LiveSession &session) noexcept;
    /** @return This epoch's absolute mandatory INPUT floor, excluding other owners and the current frame body. */
    [[nodiscard]] static std::size_t fixedInputBytes(const LiveSession &session) noexcept;
};

} // namespace org::ttldtor::qdcxx::protocol::detail
