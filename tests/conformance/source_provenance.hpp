// Copyright (c) 2026 ttldtor.
// SPDX-License-Identifier: BSL-1.0
#pragma once

#include "../../src/protocol/shared_record_access.hpp"
#include <algorithm>
#include <doctest/doctest.h>
#include <vector>

namespace source_provenance_test {
/** Collect the two real owner graphs into one independent quota and exercise its exact byte boundary. */
inline void check(std::span<const std::optional<org::ttldtor::qdcxx::protocol::LiveEvent>> events, const void *identity,
                  std::size_t fee) {
    namespace p = org::ttldtor::qdcxx::protocol::detail;
    namespace d = org::ttldtor::qdcxx::core::detail;
    using Edges = std::vector<p::RetainedBacking>;
    Edges unique;

    for (const auto &event : events) {
        if (!event)
            continue;

        p::SharedRecordAccess::visitRetainedBacking(*event, &unique, [](void *ctx, const auto &edge) {
            auto &seen = *static_cast<Edges *>(ctx);
            const auto current = std::ranges::find_if(seen, [&](const auto &other) {
                return other.kind == edge.kind && other.identity == edge.identity;
            });

            if (current == seen.end())
                seen.push_back(edge);
            else
                CHECK(current->bytes == edge.bytes);
        });
    }

    auto known = std::ranges::find_if(unique, [&](const auto &edge) {
        return edge.identity == identity && edge.kind == p::RetainedBacking::Kind::FIXED_SOURCE;
    });
    REQUIRE(known != unique.end());
    REQUIRE(known->bytes == fee);
    std::size_t other = 0;

    for (const auto &edge : unique)
        if (&edge != &*known)
            other += edge.bytes;

    for (std::size_t missing : {0U, 1U}) {
        d::RecordByteBudget consumer(other + fee - missing);
        d::RecordByteReservation parents(consumer.state(), other);
        CHECK(consumer.state()->tryReserve(fee).has_value() == !missing);

        if (!missing) {
            auto provenance = d::RecordByteReservation::adopt(consumer.state(), fee);
            CHECK(consumer.usedBytes() == other + fee);
        }
    }
}
} // namespace source_provenance_test
