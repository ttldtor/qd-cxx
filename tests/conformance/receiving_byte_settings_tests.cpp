// Copyright (c) 2026 ttldtor.
// SPDX-License-Identifier: BSL-1.0
// Internal CTest: exercise funded settings preparation, refusal precedence and alias lifetimes.
#include "../../src/api/event_registry_defaults.hpp"
#include "../../src/api/receiving_byte_endpoint.hpp"
#include "../../src/api/receiving_byte_settings.hpp"
#include "../../src/client/funded_endpoint_options.hpp"

#include "qd/events/candle.hpp"
#include "qd/events/quote.hpp"
#include "schedule_allocations.hpp"

#include <cstdio>
#include <cstdlib>
#include <limits>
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
        std::fprintf(stderr, "Receiving byte settings invariant failed at %u\n", location.line());
        std::exit(EXIT_FAILURE);
    }
}

api::EventRegistry customRegistry(bool candleRoute = false) {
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

    if (candleRoute) {
        auto candle = q::events::defaultCandleSchema(bounds);
        check(candle.has_value());
        auto record = candle->records().front();
        record.id = static_cast<std::int32_t>(records.size());
        routes.push_back({api::EventType::CANDLE, record.id});
        records.push_back(std::move(record));
    }

    auto schema = q::core::LocalSchema::create(records, bounds, q::core::LocalProfile::BINARY_FIELDS_V1);
    check(schema.has_value());
    api::EventRegistryWork work{10000000, 1000000000};
    auto registry = api::EventRegistry::create(*schema, routes, {bounds, routes.size(), ROOM}, work);
    check(registry.has_value());

    return std::move(*registry);
}

struct NeverCalled final : q::client::CredentialProvider {
    std::size_t calls{};

    std::expected<std::size_t, q::client::CredentialError> basicToken(std::span<char16_t>) override {
        ++calls;

        return std::unexpected(q::client::CredentialError::REJECTED);
    }
};

api::EndpointOptions optionsFor(std::size_t input, std::size_t output) {
    api::EndpointOptions options;
    options.contract = Contract::TICKER;
    options.unitaryOrderSources = true;
    // A large real TLS copy makes the network join the peak, beyond transient catalog preparation.
    options.tls.emplace();
    options.tls->trustPem.assign(32768, 'x');
    options.tls->referenceIdentity = "named.qualified.example.org";
    options.tls->credentials.emplace();
    options.tls->credentials->provider = std::make_shared<NeverCalled>();
    options.tls->sdkInstanceBytes = 71;
    options.tls->sdkSharedBytes = 19;
    options.tls->residentBytes = 117;
    api::ReceivingByteResourcePolicy p;
    p.inputBytes = input;
    p.decodedFrameBytes = 4096;
    p.output = api::ReceivingOutputBytes{2048, output};
    p.ticker = api::ReceivingLaneBytes{32 * 1024, 256 * 1024, 64 * 1024, 128 * 1024};
    p.consumer = {512, 2048, 4096, 8192, 1024};
    p.work = {1, 2, 3};
    p.desiredSubscriptionBytes = 8192;
    options.receivingResourcePolicy = p;

    return options;
}

constexpr std::string_view HOST = "market.receiver.example.org";

api::RuntimeOptions runtime() {
    api::RuntimeOptions r;
    r.dnsServers.push_back({{192, 0, 2, 1}});
    r.dnsPort = 5353;
    r.maximumSymbolsPerSubscription = 1;
    r.maximumSubscriptionsPerEndpoint = 1;

    return r;
}

auto makeProfile(const api::EventRegistry &registry, std::size_t input, std::size_t output) {
    auto profile = Profile::create(input, output);
    check(profile.has_value());
    check((*profile)->prepare(Contract::TICKER, &registry, LIMITS).has_value());

    return std::move(*profile);
}

struct Demand {
    std::size_t input, output, allocations;
};

Demand measured(const api::EventRegistry &registry) {
    auto p = makeProfile(registry, ROOM, ROOM);
    auto options = optionsFor(ROOM, ROOM);
    auto r = runtime();
    auto lane = d::selectReceivingByteLane(*p, options, Contract::TICKER, d::EventSelection::ALL);
    check(lane && lane->plan.count == 2 * QUOTES && lane->selected.bindings().size() == 2 * QUOTES);
    check(lane->selected.bindings().data() == p->catalog(Contract::TICKER)->bindings.data());
    check(lane->origin.schema.get() == &p->catalog(Contract::TICKER)->source->registry.schema());
    check(lane->tickerOptions().versionBindings.data() == lane->plan.catalog->versions.data());
    check(lane->unitaryOrderSources && lane->work.routeBytes == 1 && lane->work.cleanupBytes == 3);
    check(!d::selectReceivingByteLane(*p, options, Contract::HISTORY, d::EventSelection::ALL));
    auto input = p->networkDomains()->input();
    auto output = p->networkDomains()->output();
    const auto before = input->used.load();
    const auto root = output->used.load();
    auto provider = std::static_pointer_cast<NeverCalled>(options.tls->credentials->provider);
    allocations::arm(0);
    auto network = d::prepareReceivingByteNetwork(p, r, options, HOST, 3210);
    auto count = allocations::disarm();
    check(network && count && provider->calls == 0);
    auto n = *network;
    check(n->origin.schema.get() == &n->endpoint.schema() && n->blueprint.records.size() == QUOTES);
    check(n->endpoint.settings().tls->credentials == provider &&
          n->endpoint.settings().tls->trustPem == options.tls->trustPem);
    check(n->tls && n->tls->sdkInstanceBytes == 71 && n->tls->sdkSharedBytes == 19 && n->tls->residentBytes == 117);
    check(n->recovery.dns.serverCount == 1 && n->recovery.dns.servers[0].address == r.dnsServers[0].address &&
          n->recovery.dns.port == 5353 && !n->recovery.requireAllContracts);
    const auto &b = n->endpoint.settings().budgets;
    check(b.schema.records == QUOTES && b.session.context.schema.records == QUOTES && b.session.owners == ROOM);
    check(b.session.historySnapshot == false && b.session.events == q::protocol::DataEventPolicy::BINARY_CATALOG_V1);
    check(b.session.frame.maximumBodyBytes == options.maximumReceiveMessageBytes && n->decodedFrameBytes == 4096 &&
          n->outputFrameBytes == 2048);
    const auto amount = [](const std::string &s) {
        return s.capacity() <= 15 ? std::size_t{0} : s.capacity() + 1;
    };
    const auto &s = n->endpoint.settings();
    const auto text = amount(s.host) + amount(s.tls->referenceIdentity) + amount(s.tls->trustPem);
    const auto state = *q::client::detail::FundedEndpointOptions::controlBytes();
    const auto owner = *core::qualifiedRecordControlBytes<d::ReceivingByteNetwork>();
    Demand result{before + text + state + owner, root + n->blueprint.backing.size(), count};
    check(result.input == input->used && result.output == output->used && n->permanentInputBytes == result.input);
    auto handoff = d::receivingSourceRecoveryProfile(n);
    check(handoff.domains.input() == input && handoff.domains.output() == output);
    check(handoff.origin.schema == n->origin.schema && &handoff.endpoint.settings() == &n->endpoint.settings());
    check(handoff.permanentInputBytes == result.input && handoff.permanentOutputBytes == n->blueprint.backing.size());
    check(handoff.decodedFrameBytes == 4096 && handoff.outputFrameBytes == 2048 && lane->bindingCopyBytes == 0);
    auto layout = std::move(handoff.blueprint);
    auto endpoint = n->endpoint;
    std::weak_ptr<const d::ReceivingByteNetwork> weak = n;
    n.reset();
    network->reset();
    check(!weak.expired() && layout->records[0].wireName == registry.schema().records()[0].name);
    layout.reset();
    check(weak.expired() && output->used == root && input->used == result.input);
    weak.reset();
    check(input->used == before + text + state && endpoint.settings().host == HOST);

    return result;
}

using Failure = q::protocol::detail::SourceLayoutError;
using Domain = d::ReceivingSettingsDomain;

void pressure(const api::EventRegistry &registry, Demand dmd) {
    auto r = runtime();
    auto attempt = [&](std::size_t inputCap, std::size_t outputCap, bool inputOccupied, bool outputOccupied,
                       Failure cause, Domain domain, bool intrinsic) {
        auto p = makeProfile(registry, inputCap, outputCap);
        auto options = optionsFor(inputCap, outputCap);
        auto &dms = *p->networkDomains();
        const auto floor = p->permanentInputBytes();
        const auto root = dms.output()->used.load();
        {
            core::RecordByteReservation in(dms.input(), inputOccupied ? inputCap - floor : 0);
            core::RecordByteReservation out(dms.output(), outputOccupied ? outputCap - root : 0);
            allocations::arm(0);
            auto refused = d::prepareReceivingByteNetwork(p, r, options, HOST, 3210);
            const auto requests = allocations::disarm();
            check(!refused && refused.error().cause == cause && refused.error().domain == domain &&
                  (!intrinsic || requests == 0));
            check(dms.input()->used == floor + in.size() && dms.output()->used == root + out.size());
        }
        auto retry = d::prepareReceivingByteNetwork(p, r, options, HOST, 3210);

        if (intrinsic) {
            check(!retry && retry.error().cause == Failure::OVERSIZED && retry.error().domain == domain);
        } else {
            check(retry && (*retry)->permanentInputBytes == inputCap && dms.output()->used == outputCap);
        }
    };
    attempt(dmd.input - 1, dmd.output, false, true, Failure::OVERSIZED, Domain::INPUT, true);
    attempt(dmd.input, dmd.output - 1, true, false, Failure::OVERSIZED, Domain::OUTPUT, true);
    attempt(dmd.input, dmd.output, true, false, Failure::OCCUPIED, Domain::INPUT, false);
    attempt(dmd.input, dmd.output, false, true, Failure::OCCUPIED, Domain::OUTPUT, false);
    auto p = makeProfile(registry, dmd.input, dmd.output);
    auto options = optionsFor(dmd.input, dmd.output);
    const auto &domains = *p->networkDomains();
    const auto before = domains.input()->used.load(), root = domains.output()->used.load();

    for (std::size_t f = 1; f <= dmd.allocations; ++f) {
        allocations::arm(f);
        auto refused = d::prepareReceivingByteNetwork(p, r, options, HOST, 3210);
        const auto requests = allocations::disarm();
        check(!refused && refused.error().cause == Failure::ALLOCATION_FAILURE && requests == f);
        check(domains.input()->used == before && domains.output()->used == root);
    }

    options.readTimeout = std::chrono::milliseconds{0};
    auto invalid = d::prepareReceivingByteNetwork(p, r, options, HOST, 3210);
    check(!invalid && invalid.error().cause == Failure::INVALID_LAYOUT && invalid.error().domain == Domain::NONE &&
          invalid.error().endpoint &&
          invalid.error().endpoint->error == q::client::EndpointError::INVALID_CONFIGURATION &&
          invalid.error().endpoint->stage == "endpoint-timeout");
    check(domains.input()->used == before && domains.output()->used == root);
    options.readTimeout = std::chrono::milliseconds{30000};

    auto noDns = r;
    noDns.dnsServers.clear();
    auto named = d::prepareReceivingByteNetwork(p, noDns, options, HOST, 3210);
    check(!named && named.error().domain == Domain::NONE && named.error().cause == Failure::INVALID_LAYOUT);
    {
        auto numeric = d::prepareReceivingByteNetwork(p, noDns, options, "127.0.0.1", 3210);
        check(numeric && (*numeric)->recovery.dns.serverCount == 0 &&
              (*numeric)->endpoint.settings().host == "127.0.0.1");
    }

    for (auto receive : {std::size_t{1}, static_cast<std::size_t>(INT_MAX)}) {
        options.maximumReceiveMessageBytes = receive;
        auto ready = d::prepareReceivingByteNetwork(p, r, options, HOST, 3210);
        check(ready && (*ready)->endpoint.settings().budgets.session.frame.maximumBodyBytes == receive);
        check((*ready)->outputFrameBytes == 2048 && (*ready)->decodedFrameBytes == 4096);
    }

    std::printf("network INPUT %zu OUTPUT %zu allocation ordinals %zu\n", dmd.input, dmd.output, dmd.allocations);
}

void largeInputDns(const api::EventRegistry &registry) {
    constexpr std::size_t INPUT_HEADROOM = 40 * 1024 * 1024;
    constexpr std::size_t OUTPUT_BYTES = 1024 * 1024;
    const auto capacity = std::numeric_limits<std::size_t>::max() - INPUT_HEADROOM;
    auto profile = makeProfile(registry, capacity, OUTPUT_BYTES);
    auto options = optionsFor(capacity, OUTPUT_BYTES);
    options.tls.reset();
    const auto &domains = *profile->networkDomains();
    const auto initialInput = domains.input()->used.load();
    const auto initialOutput = domains.output()->used.load();
    std::size_t requiredOutput = 0;

    for (unsigned scenario = 0; scenario < 3; ++scenario) {
        auto settings = runtime();

        if (scenario == 0)
            settings.dnsServers.clear();

        const auto host = scenario == 2 ? HOST : std::string_view{"127.0.0.1"};
        {
            auto prepared = d::prepareReceivingByteNetwork(profile, settings, options, host, 3210);
            check(prepared.has_value());
            check((*prepared)->endpoint.settings().budgets.tcp.residentBytes == capacity);
            check((*prepared)->endpoint.settings().host == host);
            requiredOutput = domains.output()->used.load();
        }
        check(domains.input()->used == initialInput && domains.output()->used == initialOutput);
    }

    auto shortProfile = makeProfile(registry, capacity, requiredOutput - 1);
    auto shortOptions = optionsFor(capacity, requiredOutput - 1);
    shortOptions.tls.reset();
    const auto &shortDomains = *shortProfile->networkDomains();
    const auto shortInput = shortDomains.input()->used.load();
    const auto shortOutput = shortDomains.output()->used.load();
    auto refused = d::prepareReceivingByteNetwork(shortProfile, runtime(), shortOptions, "127.0.0.1", 3210);
    check(!refused && refused.error().cause == Failure::OVERSIZED && refused.error().domain == Domain::OUTPUT);
    check(shortDomains.input()->used == shortInput && shortDomains.output()->used == shortOutput);
}

void disjointSelection() {
    auto registry = customRegistry(true);
    auto p = makeProfile(registry, ROOM, ROOM);
    auto options = optionsFor(ROOM, ROOM);
    const auto input = p->inputBudget().state();
    const auto baseline = p->permanentInputBytes();
    const auto mask = static_cast<d::EventSelection>(static_cast<unsigned>(d::EventSelection::QUOTE) |
                                                     static_cast<unsigned>(d::EventSelection::CANDLE));
    const auto required = (QUOTES + 1) * sizeof(q::client::PreparedSubscriptionBinding);
    const auto extra = ROOM - baseline - required;
    {
        core::RecordByteReservation external(input, extra);
        auto selected = d::selectReceivingByteLane(*p, options, Contract::TICKER, mask, extra);
        check(selected && selected->selected.bindings().size() == QUOTES + 1 &&
              selected->bindingCopyBytes == required && input->used == ROOM);
        auto blocked = d::selectReceivingByteLane(*p, options, Contract::TICKER, mask, extra);
        check(!blocked && blocked.error().cause == Cause::OCCUPIED);
        auto intrinsic = d::selectReceivingByteLane(*p, options, Contract::TICKER, mask, extra + 1);
        check(!intrinsic && intrinsic.error().cause == Cause::OVERSIZED);
    }
    check(input->used == baseline);
}

void mixedOrigins() {
    // These registries are external fixture inputs, independently assembled on one real schema identity.
    auto regs = d::defaultCombinedReceivingRegistries();
    check(regs.has_value());
    auto p = Profile::create(ROOM, ROOM);
    check(p.has_value());
    auto input = (*p)->inputBudget().state();
    std::array<d::ReceivingCatalogOwner, 3> lanes;
    const std::array regsByFamily{&regs->ticker, &regs->stream, &regs->history};

    for (std::size_t i = 0; i < lanes.size(); ++i) {
        auto lane = d::prepareExternalReceivingByteCatalog(*regsByFamily[i], input, FAMILIES[i], LIMITS, input->used);
        check(lane.has_value());
        lanes[i] = std::move(*lane);
    }

    auto common = d::receivingNetworkCatalog(lanes, Contract::MIXED);
    check(common == lanes.back());
    auto missing = lanes;
    missing[1].reset();
    check(!d::receivingNetworkCatalog(missing, Contract::MIXED));
    std::swap(lanes[0], lanes[1]);
    check(!d::receivingNetworkCatalog(lanes, Contract::MIXED));
}

void endpointViews(const api::EventRegistry &registry) {
    const auto runtimeOptions = runtime();
    auto options = optionsFor(ROOM, ROOM);
    options.tls.reset();
    options.eventRegistry = registry;
    auto owner = d::prepareEndpointReceivingBytes(runtimeOptions, options, 0);
    check(owner.has_value());
    check(!(*owner)->profile->networkDomains());
    check((*owner)->profile->attachNetworkOutput(ROOM).has_value());
    auto network = d::prepareReceivingByteNetwork((*owner)->profile, runtimeOptions, options, "127.0.0.1", 3210);
    check(network.has_value());
    const auto input = (*owner)->profile->inputBudget().state();
    const auto before = input->used.load();
    const auto catalog = (*owner)->profile->catalog(Contract::TICKER);
    allocations::arm(0);
    {
        auto lane = d::prepareByteReceivingLane(*owner, d::ReceivingSettings((*network)->endpoint), Contract::TICKER,
                                                options, *network);
        check(&lane.schema.get() == &catalog->source->registry.schema());
        check(lane.schema.records().data() == catalog->source->registry.schema().records().data());
        check(lane.bindingView().data() == catalog->bindings.data());
        check(lane.byteOwner == *owner && lane.byteNetwork == *network);
        check(!lane.clientLimits.dataItems && !lane.clientLimits.batchOwners && !lane.clientLimits.batchRecords);
        check(!lane.clientLimits.commandSlots && !lane.clientLimits.commandEntries && !lane.clientLimits.resultSlots);
        check(lane.clientLimits.metadataBytes == (*owner)->policy.consumer.metadataBytes);
        check(lane.clientLimits.batchRecordBytes == (*owner)->policy.work.deliveryBytes);
        auto moved = std::move(lane);
        check(&moved.schema.get() == &catalog->source->registry.schema());
    }
    check(allocations::disarm() == 0 && input->used == before);

    auto local = d::prepareReceivingByteLocalSettings(*(*owner)->profile, runtimeOptions, options);
    check(local && local->budgets.session.residentBytes == (*owner)->policy.inputBytes);
    check(input->used == before);

    auto tooSmall = options;
    std::get<api::ReceivingByteResourcePolicy>(*tooSmall.receivingResourcePolicy).ticker->queueResidentBytes = 1;
    auto deniedQueue = d::prepareEndpointReceivingBytes(runtimeOptions, tooSmall, 0);
    check(!deniedQueue && deniedQueue.error().cause == Cause::OVERSIZED &&
          deniedQueue.error().domain == api::ReceivingResourceDomain::CONSUMER_QUEUE);
    tooSmall = options;
    std::get<api::ReceivingByteResourcePolicy>(*tooSmall.receivingResourcePolicy).ticker->collectorResidentBytes = 1;
    auto deniedCollector = d::prepareEndpointReceivingBytes(runtimeOptions, tooSmall, 0);
    check(!deniedCollector && deniedCollector.error().cause == Cause::OVERSIZED &&
          deniedCollector.error().domain == api::ReceivingResourceDomain::COLLECTOR);

    allocations::arm(0);
    auto priced = d::prepareEndpointReceivingBytes(runtimeOptions, options, 0);
    const auto calls = allocations::disarm();
    check(priced && calls);
    priced->reset();

    for (std::size_t ordinal = 1; ordinal <= calls; ++ordinal) {
        allocations::arm(ordinal);
        auto failed = d::prepareEndpointReceivingBytes(runtimeOptions, options, 0);
        const auto observed = allocations::disarm();
        check(observed >= ordinal && !failed && failed.error().cause == Cause::ALLOCATION_FAILURE);
    }
}

} // namespace

int main() {
    auto registry = customRegistry();
    pressure(registry, measured(registry));
    largeInputDns(registry);
    disjointSelection();
    mixedOrigins();
    endpointViews(registry);
}
