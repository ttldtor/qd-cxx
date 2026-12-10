// Copyright (c) 2026 ttldtor.
// SPDX-License-Identifier: BSL-1.0
#include "../../src/api/receiving_byte_catalog.hpp"
#include "../../src/collectors/ticker_transaction.hpp"
#include "../../src/mux/native_lane_bytes.hpp"
#include "../../src/protocol/local_event_owner.hpp"
#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <doctest/doctest.h>
#include <limits>
#include <span>
#include <utility>
#include <vector>

namespace {
namespace c = org::ttldtor::qdcxx::core;
namespace p = org::ttldtor::qdcxx::protocol;
namespace s = org::ttldtor::qdcxx::collectors;
namespace api = org::ttldtor::qdcxx::api;
namespace mux = org::ttldtor::qdcxx::mux;
using Clock = std::chrono::steady_clock;

void runTickerPopulation(std::size_t count) {
    // This profile belongs to the workload; none of these limits is a collector policy default.
    constexpr std::size_t MIB = 1024 * 1024;
    const auto chunk = count / 8;
    const auto visits = 4096 * count + 65536;
    const auto text = 8192 * count + 65536;
    const auto bytes =
        static_cast<std::size_t>(std::min<std::uint64_t>(64ULL * 1024 * MIB, std::numeric_limits<std::size_t>::max()));
    const auto operations = 10 * count + 128;
    s::TickerWork work{operations, visits, text, bytes};
    c::SubscriptionWork commands{16, visits, text};
    p::LiveWork sourceWork{operations, visits, text, bytes};
    const auto begin = Clock::now();
    auto phase = begin;
    const auto mark = [&](const char *name) {
        const auto now = Clock::now();
        std::printf("phase=%s symbols=%zu ms=%lld remaining_visits=%zu remaining_text=%zu\n", name, count,
                    static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(now - phase).count()),
                    work.visits, work.textUnits);
        std::fflush(stdout);
        phase = now;
    };
    const c::LocalRecord record{0, u"Tick", false, {{8}}, {{u"Value", 0}}, {}};
    const auto schema =
        c::LocalSchema::create(std::span(&record, 1), {1, 1, 1, 8, 16}, c::LocalProfile::BINARY_FIELDS_V1);
    REQUIRE(schema);
    api::EventRegistryWork registryWork{};
    const auto registry = api::EventRegistry::create(*schema, {}, {}, registryWork);
    REQUIRE(registry);
    c::detail::RecordByteBudget input(4 * MIB);
    const auto catalog = api::detail::retainReceivingRegistry(*registry, input.state());
    REQUIRE(catalog);
    auto lane = mux::detail::NativeLaneByteDomains::create(512 * MIB, 3072ULL * MIB, 768 * MIB, MIB);
    REQUIRE(lane);
    auto collector = s::detail::TickerCollectorAccess::createBytes(
        {api::detail::receivingSchemaOrigin(*catalog), input.state()}, lane->collector,
        {true, 100, c::SubscriptionSelectorPolicy::EXACT_ONLY, {}}, work);
    REQUIRE(collector);
    const auto context = schema->recordContext(0);
    p::LiveLimits limits{};
    limits.residentBytes = 896 * MIB;
    limits.eventBytes = 128 * MIB;
    limits.owners = count + 16;
    auto source = p::detail::LocalEventOwner::create(limits, sourceWork);
    REQUIRE(source);
    std::vector<std::array<char16_t, 6>> symbols(count);
    const auto name = [&](std::size_t id) {
        return std::u16string_view(symbols[id].data(), symbols[id].size());
    };

    for (std::size_t id = 0; id < count; ++id) {
        auto value = id;

        for (auto i = symbols[id].rbegin(); i != symbols[id].rend(); ++i) {
            *i = static_cast<char16_t>(u'0' + value % 10);
            value /= 10;
        }
    }

    const auto wireId = [count](std::size_t ordinal) {
        return (ordinal * 65537 + 17) % count;
    };
    const auto desiredId = [count](std::size_t ordinal) {
        return (ordinal * 31 + 7) % count;
    };
    const auto publish = [&](std::size_t offset, bool equal) {
        std::vector<p::detail::LocalStreamRow> rows(chunk);
        std::vector<c::FieldValueView> values(chunk);

        for (std::size_t since = 0; since < count; since += chunk) {
            for (std::size_t i = 0; i < chunk; ++i) {
                const auto id = wireId(since + i);
                values[i] = {c::SerialFieldType::COMPACT_INT, static_cast<std::int64_t>(id + offset), {}, {}};
                rows[i] = {0, context, name(id), std::span(&values[i], 1)};
            }

            auto event = source->stream(rows, sourceWork, true, p::LiveDataMessage::TICKER_DATA);
            REQUIRE(event);
            const auto result = collector->stage(std::move(*event), work);
            REQUIRE(result);
            REQUIRE(result->changed == (equal ? 0 : chunk));
            REQUIRE(result->equal == (equal ? chunk : 0));
            REQUIRE(result->retained == !equal);
        }
    };
    publish(0, false);
    REQUIRE(collector->cachedKeys() == count);
    mark("populate");
    auto view = collector->openView(work);
    REQUIRE(view);
    std::vector<c::SubscriptionRequest> desired;
    desired.reserve(count);

    for (std::size_t i = 0; i < count; ++i) {
        desired.push_back({{context, name(desiredId(i))}, {}});
    }

    const auto changed = collector->replace(*view, desired, commands, work);
    REQUIRE(changed);
    mark("replace");
    const auto drain = [&](s::TickerDeliveryKind kind, std::size_t offset) {
        std::uint64_t sum = 0;

        for (std::size_t i = 0; i < count; ++i) {
            const auto id = kind == s::TickerDeliveryKind::INITIAL ? desiredId(i) : wireId(i);
            const auto delivery = collector->front(*view, work);

            if (!delivery || !*delivery) {
                FAIL("missing delivery at ordinal " << i);
            }

            const auto &actual = **delivery;
            const auto *r = actual.value.sourceRecord;

            if (actual.kind != kind || !r || r->symbol != name(id) || r->typedValues.size() != 1 ||
                r->typedValues.front().raw != static_cast<std::int64_t>(id + offset) || !r->context.matches(context)) {
                FAIL("incorrect delivery at ordinal " << i);
            }

            sum += static_cast<std::uint64_t>(r->typedValues.front().raw);

            if (!collector->pop(*view, work)) {
                FAIL("incorrect acknowledgment at ordinal " << i);
            }
        }

        REQUIRE(sum == count * (count - 1) / 2 + count * offset);
        const auto none = collector->front(*view, work);
        REQUIRE(none);
        REQUIRE_FALSE(*none);
        std::printf("drain_checksum=%llu\n", static_cast<unsigned long long>(sum));
    };
    drain(s::TickerDeliveryKind::INITIAL, 0);
    mark("first_send");
    publish(count, false);
    drain(s::TickerDeliveryKind::LIVE, count);
    mark("updates");
    publish(count, true);
    const auto none = collector->front(*view, work);
    REQUIRE(none);
    REQUIRE_FALSE(*none);
    mark("equal_replay");
    const auto latestVisits = work.visits;
    std::uint64_t checksum = 0;

    for (std::size_t i = 0; i < count; ++i) {
        const auto id = (count - 1) - i;
        const auto latest = collector->latest({context, name(id)}, work);

        if (!latest || !*latest || !(**latest).current || !(**latest).sourceRecord ||
            (**latest).sourceRecord->symbol != name(id) || (**latest).sourceRecord->typedValues.size() != 1 ||
            (**latest).sourceRecord->typedValues.front().raw != static_cast<std::int64_t>(id + count)) {
            FAIL("incorrect latest at key " << id);
        }

        checksum += static_cast<std::uint64_t>((**latest).sourceRecord->typedValues.front().raw);
    }

    REQUIRE(checksum == count * (count - 1) / 2 + count * count);
    REQUIRE(latestVisits - work.visits <= count * (2 + std::bit_width(count)));
    mark("latest");

    for (const auto &[label, scope] :
         std::array{std::pair{"index", lane->collector.index}, std::pair{"resident", lane->collector.resident},
                    std::pair{"payload", lane->collector.payload}}) {
        const auto usage = lane->usage(*scope);
        REQUIRE(usage.peak <= usage.capacity);
        std::printf("account=%s used=%zu peak=%zu configured=%zu\n", label, usage.used, usage.peak, usage.capacity);
    }

    std::printf("checked=%zu checksum=%llu collector_visits=%zu core_visits=%zu latest_visits=%zu\n", count,
                static_cast<unsigned long long>(checksum), visits - work.visits, visits - commands.keyVisits,
                latestVisits - work.visits);
}
} // namespace

TEST_CASE("byte TICKER population checks first send repeated updates and indexed latest" *
          doctest::skip(!c::detail::qualifiedRecordControlBytes<int>().has_value())) {
    runTickerPopulation(1024);
}

// Explicit scale qualification, selected with --no-skip --test-case="byte TICKER million population".
TEST_CASE("byte TICKER million population" * doctest::skip()) {
    runTickerPopulation(1000000);
}
