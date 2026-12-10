// Copyright (c) 2026 ttldtor.
// SPDX-License-Identifier: BSL-1.0
#pragma once

#include "qd/api/feed.hpp"

namespace receiving_byte_endpoint_test {
namespace q = org::ttldtor::qdcxx;

/** Explicit numeric-loopback runtime; all legacy receiving count fields retain their defaults. */
inline q::api::RuntimeOptions runtimeOptions() {
    q::api::RuntimeOptions result;
    result.dnsServers.push_back({{127, 0, 0, 1}});
    result.maximumRetainedBytes = 16 * 1024 * 1024;
    result.maximumCallbackBytes = 16 * 1024 * 1024;

    return result;
}

/** Independent byte grants for controlled public Endpoint reception; no legacy count overrides. */
inline q::api::EndpointOptions byteEndpointOptions(q::api::DeliveryContract contract) {
    constexpr std::size_t MEBIBYTE = 1024 * 1024;
    q::api::EndpointOptions result;
    result.contract = contract;
    result.maximumAttempts = 1;
    result.readTimeout = std::chrono::seconds(60);
    result.drainTimeout = std::chrono::milliseconds(100);
    q::api::ReceivingByteResourcePolicy policy;
    policy.inputBytes = 64 * MEBIBYTE;
    policy.decodedFrameBytes = 4 * MEBIBYTE;
    const q::api::ReceivingLaneBytes lane{32 * MEBIBYTE, 32 * MEBIBYTE, 16 * MEBIBYTE, 32 * MEBIBYTE};

    if (contract == q::api::DeliveryContract::TICKER || contract == q::api::DeliveryContract::MIXED)
        policy.ticker = lane;

    if (contract == q::api::DeliveryContract::STREAM || contract == q::api::DeliveryContract::MIXED)
        policy.stream = lane;

    if (contract == q::api::DeliveryContract::HISTORY || contract == q::api::DeliveryContract::MIXED)
        policy.history = lane;

    policy.consumer = {MEBIBYTE, 8 * MEBIBYTE, 4 * MEBIBYTE, 4 * MEBIBYTE, 4 * MEBIBYTE};
    policy.output = q::api::ReceivingOutputBytes{64 * 1024, 4 * MEBIBYTE};
    policy.work = {64 * 1024, 64 * 1024, 64 * 1024};
    policy.desiredSubscriptionBytes = 8 * MEBIBYTE;
    result.receivingResourcePolicy = policy;

    return result;
}
} // namespace receiving_byte_endpoint_test
