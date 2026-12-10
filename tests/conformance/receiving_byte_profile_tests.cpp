// Copyright (c) 2026 ttldtor.
// SPDX-License-Identifier: BSL-1.0
// Internal CTest: exercise profile construction, retry, publication and detached ownership.
#include "../../src/api/receiving_byte_profile.hpp"
#include "qd/events/candle.hpp"
#include "qd/events/quote.hpp"
#include "schedule_allocations.hpp"

#include <cstdio>
#include <cstdlib>
#include <source_location>

namespace {
namespace q = org::ttldtor::qdcxx;
namespace api = q::api;
namespace d = api::detail;
namespace core = q::core::detail;
namespace allocations = q::schedule::allocation_test;
using Contract = api::DeliveryContract;
using Cause = d::ByteCatalogError;
using Profile = d::ReceivingByteProfile;

constexpr std::size_t ROOM = 8 * 1024 * 1024;
constexpr std::size_t QUOTES = 60;
constexpr d::ByteReceivingLimits LIMITS{{128, 256, 1024}, 4096};
constexpr std::array FAMILIES{Contract::TICKER, Contract::STREAM, Contract::HISTORY};

void check(bool value, std::source_location location = std::source_location::current()) {
    if (!value) {
        std::fprintf(stderr, "Receiving byte profile invariant failed at %u\n", location.line());
        std::exit(EXIT_FAILURE);
    }
}

api::EventRegistry customRegistry(bool includeCandles) {
    constexpr q::core::SchemaLimits bounds{256, 32768, 65536, 512, 1024 * 1024};
    auto quote = q::events::defaultQuoteSchema(bounds);
    check(quote.has_value());
    std::vector<q::core::LocalRecord> records;
    std::vector<api::EventRegistration> routes;

    for (std::size_t i = 0; i < QUOTES; ++i) {
        auto record = quote->records().front();
        record.id = static_cast<std::int32_t>(i);
        record.name = u"QuoteRegion";
        record.name.push_back(static_cast<char16_t>(u'A' + i / 10));
        record.name.push_back(static_cast<char16_t>(u'0' + i % 10));
        record.name.append(u"&Q");
        routes.push_back({api::EventType::QUOTE, record.id});
        api::EventRegistration derived{api::EventType::ORDER, record.id};
        derived.projection = q::events::EventProjection::QUOTE_ORDERS;
        routes.push_back(derived);
        records.push_back(std::move(record));
    }

    if (includeCandles) {
        auto candle = q::events::defaultCandleSchema(bounds);
        check(candle.has_value());

        for (auto name : {u"Candle", u"Candle{=m}"}) {
            auto record = candle->records().front();
            record.id = static_cast<std::int32_t>(records.size());
            record.name = name;
            routes.push_back({api::EventType::CANDLE, record.id});
            records.push_back(std::move(record));
        }
    }

    auto schema = q::core::LocalSchema::create(records, bounds, q::core::LocalProfile::BINARY_FIELDS_V1);
    check(schema.has_value());
    api::EventRegistryWork work{10000000, 1000000000};
    auto registry = api::EventRegistry::create(*schema, routes, {bounds, routes.size(), ROOM}, work);
    check(registry.has_value());

    return std::move(*registry);
}

void controls(bool network) {
    const auto root = *core::qualifiedRecordControlBytes<core::RecordByteState>();
    const auto owner = *core::qualifiedRecordControlBytes<Profile>();
    const auto output = network ? std::optional{root} : std::nullopt;
    allocations::arm(0);
    auto shortInput = Profile::create(root + owner - 1, output);
    const auto refusedAllocations = allocations::disarm();
    check(!shortInput && shortInput.error().cause == Cause::OVERSIZED && refusedAllocations == 0);

    if (network) {
        allocations::arm(0);
        auto shortOutput = Profile::create(root + owner, root - 1);
        const auto requests = allocations::disarm();
        check(!shortOutput && shortOutput.error().cause == Cause::OVERSIZED && requests == 0);
    }

    allocations::arm(0);
    auto exact = Profile::create(root + owner, output);
    const auto count = allocations::disarm();
    check(exact.has_value());
    check(count == (network ? 3U : 2U));
    const auto input = (*exact)->inputBudget().state();
    check(input->used == root + owner && (*exact)->permanentInputBytes() == root + owner);
    check(static_cast<bool>((*exact)->networkDomains()) == network);

    if (network) {
        const auto &domains = *(*exact)->networkDomains();
        check(domains.input() == input && domains.output() != input);
        check(domains.output()->capacity == root && domains.output()->used == root);
    }

    std::weak_ptr<Profile> weak = *exact;
    exact->reset();
    check(weak.expired() && input->used == root + owner);
    weak.reset();
    check(input->used == root);

    for (std::size_t ordinal = 1; ordinal <= count; ++ordinal) {
        allocations::arm(ordinal);
        auto failed = Profile::create(root + owner, output);
        const auto attempted = allocations::disarm();
        check(attempted == ordinal && !failed && failed.error().cause == Cause::ALLOCATION_FAILURE);
    }
}

void checkCustom(bool includeCandles) {
    std::optional registry{customRegistry(includeCandles)};
    const auto recordCount = registry->schema().records().size();
    const auto routeCount = registry->registrations().size();
    check(recordCount == QUOTES + (includeCandles ? 2 : 0));
    check(routeCount == 2 * QUOTES + (includeCandles ? 2 : 0));
    auto weak = core::FundedSchemaFactory::weakIdentity(registry->schema());
    auto ample = Profile::create(ROOM, std::nullopt);
    check(ample.has_value());
    allocations::arm(0);
    const auto prepared = (*ample)->prepare(Contract::TICKER, &*registry, LIMITS);
    const auto allocationsToPrepare = allocations::disarm();
    check(prepared.has_value() && allocationsToPrepare > 0);
    const auto exact = (*ample)->inputBudget().state()->peak.load();
    check((*ample)->permanentInputBytes() == (*ample)->inputBudget().usedBytes());
    auto clipped = Profile::create(exact - 1, std::nullopt);
    check(clipped.has_value());
    const auto shortInput = (*clipped)->inputBudget().state();
    const auto shortFloor = (*clipped)->permanentInputBytes();
    const auto assertIntrinsic = [&] {
        const auto previous = shortInput->used.load();
        allocations::arm(0);
        auto refused = (*clipped)->prepare(Contract::TICKER, &*registry, LIMITS);
        const auto calls = allocations::disarm();
        check(!refused && refused.error().cause == Cause::OVERSIZED);
        check(calls == 0 && shortInput->used == previous && (*clipped)->permanentInputBytes() == shortFloor);
        check(!(*clipped)->catalog(Contract::TICKER));
    };
    {
        core::RecordByteReservation occupied(shortInput, shortInput->capacity - shortFloor);
        assertIntrinsic();
    }
    assertIntrinsic();

    auto receiving = Profile::create(exact, std::nullopt);
    check(receiving.has_value());
    auto &profile = **receiving;
    const auto input = profile.inputBudget().state();
    const auto base = profile.permanentInputBytes();
    {
        core::RecordByteReservation foreign(input, input->capacity - base);
        allocations::arm(0);
        auto occupied = profile.prepare(Contract::TICKER, &*registry, LIMITS);
        const auto calls = allocations::disarm();
        check(calls == 0 && !occupied && occupied.error().cause == Cause::OCCUPIED);
        check(!profile.catalog(Contract::TICKER) && input->used == input->capacity);
        check(profile.permanentInputBytes() == base);
    }

    {
        core::RecordByteReservation foreign(input, 1);
        auto occupied = profile.prepare(Contract::TICKER, &*registry, LIMITS);
        check(!occupied && occupied.error().cause == Cause::OCCUPIED);
        check(input->used == base + 1 && !profile.catalog(Contract::TICKER));
        check(profile.permanentInputBytes() == base);
    }

    for (std::size_t ordinal = 1; ordinal <= allocationsToPrepare; ++ordinal) {
        allocations::arm(ordinal);
        auto failed = profile.prepare(Contract::TICKER, &*registry, LIMITS);
        const auto attempted = allocations::disarm();
        check(attempted >= ordinal && !failed && failed.error().cause == Cause::ALLOCATION_FAILURE);
        check(input->used == base && !profile.catalog(Contract::TICKER));
    }

    check(profile.prepare(Contract::TICKER, &*registry, LIMITS).has_value());
    auto held = profile.catalog(Contract::TICKER);
    const auto floor = profile.permanentInputBytes();
    check(floor == input->used && input->peak == exact);
    check(includeCandles ? exact > floor : exact == floor);
    check(held->bindings.size() == routeCount && held->source->registry.schema().records().size() == recordCount);
    check(&held->source->registry.schema() == &registry->schema());
    check(!profile.catalog(Contract::STREAM) && !profile.catalog(Contract::MIXED));
    {
        core::RecordByteReservation foreign(input, exact - floor);
        check(profile.permanentInputBytes() == floor);
        allocations::arm(0);

        for (int epoch = 0; epoch < 3; ++epoch) {
            auto borrowed = profile.catalog(Contract::TICKER);
            auto all = d::selectReceivingBytePlan(borrowed, d::EventSelection::ALL);
            check(all && all->count == routeCount && borrowed == held && borrowed->source->input == input);
        }

        check(allocations::disarm() == 0);
    }

    auto repeated = profile.prepare(Contract::STREAM, &*registry, LIMITS);
    check(!repeated && repeated.error().cause == Cause::INVALID_INPUT);
    check(profile.catalog(Contract::TICKER) == held && floor == profile.permanentInputBytes());
    std::printf("external registry %zu routes, %zu allocation ordinals, peak %zu, fixed %zu\n", routeCount,
                allocationsToPrepare, exact, floor);
    ample->reset();
    registry.reset();
    receiving->reset();
    check(!weak.expired() && held->bindings.size() == routeCount);
    held.reset();
    check(weak.expired());
}

void checkDefaults(Contract contract) {
    auto profile = Profile::create(ROOM, ROOM);
    check(profile.has_value());
    auto &value = **profile;
    const auto initial = value.permanentInputBytes();

    if (!d::qualifiedDefaultReceivingPeak(contract)) {
        allocations::arm(0);
        const auto result = value.prepare(contract, nullptr, LIMITS);
        const auto calls = allocations::disarm();
        check(calls == 0);
        std::printf("default family %u: unknown certificate refused before allocation\n",
                    static_cast<unsigned>(contract));
        check(!result && result.error().cause == Cause::UNSUPPORTED_PROFILE);
        check(value.inputBudget().usedBytes() == initial);

        return;
    }

    const auto result = value.prepare(contract, nullptr, LIMITS);
    check(result.has_value());
    const auto input = value.inputBudget().state();
    check(value.permanentInputBytes() == input->used);
    std::optional<q::core::SchemaIdentity> identity;

    for (const auto family : FAMILIES) {
        const auto catalog = value.catalog(family);

        if (contract != Contract::MIXED && contract != family) {
            check(!catalog);
            continue;
        }

        check(catalog && catalog->family == family && catalog->source->input == input);
        check(!catalog->bindings.empty());
        const auto &schema = catalog->source->registry.schema();

        if (identity)
            check(identity->matches(schema.identity()));

        identity = schema.identity();

        allocations::arm(0);

        for (int epoch = 0; epoch < 3; ++epoch) {
            check(value.catalog(family) == catalog);
            check(value.networkDomains()->input() == input);
        }

        check(allocations::disarm() == 0);
    }

    if (contract == Contract::MIXED) {
        auto exact = Profile::create(input->peak, ROOM);
        auto shortSize = Profile::create(input->peak - 1, ROOM);
        check(exact && shortSize);
        const auto denied = (*shortSize)->prepare(contract, nullptr, LIMITS);
        check(!denied && denied.error().cause == Cause::OVERSIZED);
        check((*shortSize)->inputBudget().usedBytes() == initial);

        for (const auto family : FAMILIES)
            check(!(*shortSize)->catalog(family));

        // Isolate the additional allocations made after the already-qualified default registry factory.
        std::size_t registryCalls = 0;
        {
            allocations::arm(0);
            auto registries = d::prepareDefaultReceivingRegistries(contract, (*exact)->inputBudget().state(), initial);
            registryCalls = allocations::disarm();
            check(registries.has_value());
        }
        allocations::arm(0);
        const auto accepted = (*exact)->prepare(contract, nullptr, LIMITS);
        const auto allCalls = allocations::disarm();
        check(accepted && allCalls > registryCalls);
        check((*exact)->permanentInputBytes() == value.permanentInputBytes());

        auto retry = Profile::create(input->peak, ROOM);
        check(retry.has_value());

        for (std::size_t ordinal = registryCalls + 1; ordinal <= allCalls; ++ordinal) {
            allocations::arm(ordinal);
            auto failed = (*retry)->prepare(contract, nullptr, LIMITS);
            const auto attempts = allocations::disarm();
            check(attempts >= ordinal && !failed && failed.error().cause == Cause::ALLOCATION_FAILURE);
            check((*retry)->inputBudget().usedBytes() == initial);

            for (const auto family : FAMILIES)
                check(!(*retry)->catalog(family));
        }

        check((*retry)->prepare(contract, nullptr, LIMITS).has_value());
        std::printf("MIXED post-registry allocation ordinals %zu..%zu\n", registryCalls + 1, allCalls);
    }

    std::printf("default family %u, fixed %zu, peak %zu\n", static_cast<unsigned>(contract),
                value.permanentInputBytes(), input->peak.load());
}
} // namespace

int main() {
    if (!core::qualifiedRecordControlBytes<Profile>()) {
        const auto refused = Profile::create(ROOM, std::nullopt);
        check(!refused && refused.error().cause == Cause::UNSUPPORTED_PROFILE);

        return 0;
    }

    controls(false);
    controls(true);
    checkCustom(false);
    checkCustom(true);

    for (const auto family : FAMILIES)
        checkDefaults(family);

    checkDefaults(Contract::MIXED);
}
