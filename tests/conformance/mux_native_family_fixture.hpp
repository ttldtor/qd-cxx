// Copyright (c) 2026 ttldtor.
// SPDX-License-Identifier: BSL-1.0
#pragma once

#include "qd/mux/queue.hpp"

namespace org::ttldtor::qdcxx::test {
/** The same actual decoder, source provenance and allocator interception used by the Mux conformance suite. */
struct NativeFamilySource {
    core::LocalSchema schema;
    protocol::LiveSession session;
    bool &fault;
    std::size_t &allowance;
    std::size_t &allocations;
};

std::pair<protocol::LiveEvent, protocol::LiveEvent> nativeHistoryPendingFrames(protocol::LiveSession &session);
NativeFamilySource nativeFamilySource();
std::pair<mux::MuxQueue, mux::ClientLimits> nativeFamilyStream(const core::LocalSchema &, mux::ClientLimits,
                                                               std::size_t);
mux::QueueWork nativeFamilyWork();
mux::QueueSubmitWork nativeFamilySubmit();
protocol::LiveEvent nativeBoundEvent(const core::LocalSchema &schema, core::SubscriptionFamily family, bool separate);
protocol::LiveEvent nativeFamilyEvent(protocol::LiveSession &session, core::SubscriptionFamily family,
                                      std::u16string_view symbol, std::int64_t time, std::int32_t value,
                                      std::int32_t flags = 0);
} // namespace org::ttldtor::qdcxx::test
