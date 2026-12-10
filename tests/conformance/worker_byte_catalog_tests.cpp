// Copyright (c) 2026 ttldtor.
// SPDX-License-Identifier: BSL-1.0
// Internal standalone CTest. No arguments. Failure prints the invariant's line and exits nonzero.
#include "../../src/api/event_registry_defaults.hpp"
#include "../../src/api/receiving_byte_catalog.hpp"
#include "../../src/api/receiving_byte_symbol_validation.hpp"
#include "../../src/api/subscription_desired.hpp"
#include "../../src/api/subscription_observer.hpp"
#include "../../src/core/delivery_statistics.hpp"
#include "../../src/core/funded_schema_copy.hpp"
#include "../../src/events/candle_restore_plan.hpp"
#include "../../src/events/owned_event_fields.hpp"
#include "qd/events/candle.hpp"
#include "qd/events/profile.hpp"
#include "qd/events/quote.hpp"
#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <latch>
#include <limits>
#include <new>
#include <source_location>
#include <thread>
#include <type_traits>

namespace {
namespace q = org::ttldtor::qdcxx;
namespace e = q::events;
namespace b = q::core::detail;
namespace f = e::detail::owned_fields;
namespace api = q::api;
namespace d = api::detail;

static_assert(!std::is_constructible_v<d::ReceivingPlanView, d::ReceivingEventPlan &&>);

void require(bool ok, std::source_location source = std::source_location::current()) {
    if (!ok) {
        std::fprintf(stderr, "Receiving catalog check failed at %u\n", source.line());
        std::exit(EXIT_FAILURE);
    }
}

struct Observation {
    struct Block {
        void *pointer;
        std::size_t bytes;
    };

    std::array<Block, 64> blocks{};
    std::array<std::size_t, 64> requests{}, admissions{};
    std::size_t calls = 0, releases = 0, live = 0, peak = 0, failAt = 0;
    const b::RecordByteState *child;
    std::size_t baseline;

    explicit Observation(const b::RecordByteState *state) : child(state), baseline(state->used.load()) {
    }
};

struct DefaultTrace {
    const b::RecordByteState &domain;
    std::size_t calls{}, live{}, peak{}, failAt{}, released{};
    std::uint64_t serial{};
    bool applicationSource = false;
};

struct alignas(std::max_align_t) Header {
    std::uint64_t serial;
    std::size_t fee;
};

thread_local DefaultTrace *defaultTrace = nullptr;
thread_local std::uint64_t sequence = 0;
thread_local std::size_t exceptionAllocations = 0;
thread_local Observation *tracing = nullptr;

std::size_t elementBytes(std::size_t raw) noexcept {
#ifdef _MSC_VER

    if (raw >= 4096 + 39)
        return raw - 39;

#endif

    return raw;
}

void release(void *pointer) noexcept {
    if (auto *trace = tracing; trace && pointer) {
        for (auto &block : trace->blocks)
            if (block.pointer == pointer) {
                require(trace->child->used.load() >= trace->baseline + trace->live);
                trace->live -= block.bytes;
                block = {};
                ++trace->releases;
                break;
            }
    }

    if (!pointer)
        return;

    auto *header = static_cast<Header *>(pointer) - 1;

    if (defaultTrace && header->serial == defaultTrace->serial) {
        if (!defaultTrace->applicationSource)
            require(defaultTrace->domain.used >= defaultTrace->live);

        defaultTrace->live -= header->fee;
        ++defaultTrace->released;
    }

    std::free(header);
}
} // namespace

#ifdef QDCXX_TEST_CATALOG_EH
extern "C" void *__real___cxa_allocate_exception(std::size_t) noexcept;

extern "C" void *__wrap___cxa_allocate_exception(std::size_t size) noexcept {
    ++exceptionAllocations;

    return __real___cxa_allocate_exception(size);
}
#endif
void *operator new(std::size_t n) {
    if (auto *trace = tracing) {
        require(trace->calls < trace->requests.size());
        trace->admissions[trace->calls] = trace->child->used.load();
        trace->requests[trace->calls++] = n;
        require(trace->child->used.load() >= trace->baseline + trace->live + elementBytes(n));

        if (trace->calls == trace->failAt)
            throw std::bad_alloc{};
    }

    if (defaultTrace) {
        ++defaultTrace->calls;

        if (!defaultTrace->applicationSource)
            require(defaultTrace->domain.used >= defaultTrace->live + elementBytes(n));

        if (defaultTrace->calls == defaultTrace->failAt)
            throw std::bad_alloc{};
    }

    if (n > std::numeric_limits<std::size_t>::max() - sizeof(Header))
        throw std::bad_alloc{};

    auto *header = static_cast<Header *>(std::malloc(sizeof(Header) + (n ? n : 1)));

    if (!header)
        throw std::bad_alloc{};

    *header = Header{defaultTrace ? defaultTrace->serial : 0, elementBytes(n)};
    void *p = header + 1;

    if (defaultTrace) {
        defaultTrace->live += header->fee;
        defaultTrace->peak = std::max(defaultTrace->peak, defaultTrace->live);
    }

    if (auto *trace = tracing) {
        auto slot = std::ranges::find(trace->blocks, nullptr, &Observation::Block::pointer);
        require(slot != trace->blocks.end());
        *slot = {p, elementBytes(n)};
        trace->live += slot->bytes;
        trace->peak = std::max(trace->live, trace->peak);
    }

    return p;
}

void *operator new[](std::size_t n) {
    return ::operator new(n);
}

void operator delete(void *p) noexcept {
    release(p);
}

void operator delete(void *p, std::size_t) noexcept {
    release(p);
}

void operator delete[](void *p) noexcept {
    release(p);
}

void operator delete[](void *p, std::size_t) noexcept {
    release(p);
}

namespace {
constexpr q::core::SchemaLimits SCHEMA{256, 32768, 65536, 512, 1024 * 1024};
constexpr d::ByteReceivingLimits LIMITS{{128, 256, 1024}, 4096};
constexpr std::size_t ROOM = 64 * 1024 * 1024;
constexpr std::size_t QUOTES = 60;

api::EventRegistry source(bool duplicate = false) {
    auto quote = e::defaultQuoteSchema(SCHEMA);
    auto profile = e::defaultProfileSchema(SCHEMA);
    auto candle = e::defaultCandleSchema(SCHEMA);
    require(quote && profile && candle);
    std::vector<q::core::LocalRecord> records;
    std::vector<api::EventRegistration> routes;

    for (std::size_t i = 0; i < QUOTES; ++i) {
        auto r = quote->records()[0];
        r.id = static_cast<std::int32_t>(records.size());
        r.name = u"ConfiguredRegionalQuote";
        r.name.push_back(static_cast<char16_t>(u'A' + i / 10));
        r.name.push_back(static_cast<char16_t>(u'0' + i % 10));
        r.name.append(u"&Q");
        routes.push_back({api::EventType::QUOTE, r.id});
        auto derived = api::EventRegistration{api::EventType::ORDER, r.id};
        derived.projection = e::EventProjection::QUOTE_ORDERS;
        routes.push_back(derived);
        records.push_back(std::move(r));
    }

    auto p = profile->records()[0];
    p.id = static_cast<std::int32_t>(records.size());
    routes.push_back({api::EventType::PROFILE, p.id});
    records.push_back(std::move(p));

    for (std::size_t i = 0; i < 3; ++i) {
        auto c = candle->records()[0];
        c.id = static_cast<std::int32_t>(records.size());

        if (i == 0)
            c.name = u"Candle";

        if (i == 1)
            c.name = u"Candle{=m}";

        if (i == 2) {
            c.name = u"Trade.";
            c.name.append(105, u'0');
            c.name.append(duplicate ? u"1m" : u"2m");
        }

        auto route = api::EventRegistration{api::EventType::CANDLE, c.id};
        route.mappingLimits.nameUnits = 512;
        routes.push_back(route);
        records.push_back(std::move(c));
    }

    auto schema = q::core::LocalSchema::create(records, SCHEMA, q::core::LocalProfile::BINARY_FIELDS_V1);
    require(schema.has_value());
    api::EventRegistryWork work{10000000, 1000000000};
    auto accepted = api::EventRegistry::create(*schema, routes, {SCHEMA, routes.size(), ROOM}, work);

    if (!accepted)
        std::fprintf(stderr, "registry refusal at %zu\n", accepted.error().registrationIndex.value_or(9999));

    require(accepted.has_value());

    return *accepted;
}

auto catalog(const d::ReceivingRegistryOwner &owner) {
    return d::prepareReceivingByteCatalog(owner, api::DeliveryContract::TICKER, LIMITS);
}

void checkProducerCandleAlias(const api::EventRegistry &registry) {
    auto input = std::make_shared<b::RecordByteState>(ROOM);
    auto accepted = d::retainReceivingRegistry(registry, input);
    require(accepted.has_value());
    auto prepared = catalog(*accepted);
    require(prepared && (*prepared)->candle && (*prepared)->bindings.size() > d::MAXIMUM_RECEIVING_BINDINGS);
    const auto retained = input->used.load();
    const auto *routes = &*(*prepared)->candle;
    std::weak_ptr<const d::ByteReceivingCatalog> weak = *prepared;
    {
        d::SubscriptionPort port;
        require(port.candleRouteView() == nullptr);
        Observation observed(input.get());
        tracing = &observed;
        port.byteCandleRoutes = std::shared_ptr<const e::PreparedCandleRoutes>(*prepared, routes);
        require(port.candleRouteView() == routes);
        require(d::receivingByteSymbolRepresentable(**prepared, d::EventSelection::QUOTE, u"LONG-SYMBOL&Q"));
        require(!d::receivingByteSymbolRepresentable(**prepared, d::EventSelection::QUOTE, u"A&X&Q"));
        require(!d::receivingByteSymbolRepresentable(**prepared, d::EventSelection::QUOTE, u"A{=m}&Q"));
        require(d::receivingByteSymbolRepresentable(**prepared, d::EventSelection::QUOTE, u"A&X&Z"));
        require(d::receivingByteSymbolRepresentable(**prepared, d::EventSelection::PROFILE, u"A&X&Q"));
        require(d::receivingByteSymbolRepresentable(**prepared, d::EventSelection::CANDLE, u"A&X&Q"));
        require(d::receivingByteSymbolRepresentable(**prepared, d::EventSelection::ORDER, u"A&X&Q"));
        tracing = nullptr;
        require(observed.calls == 0 && input->used == retained);
        prepared->reset();
        accepted->reset();
        require(!weak.expired() && input->used == retained);
        const auto resolved = port.candleRouteView()->resolve(e::CandleSymbol::valueOf(u"TEST{=2m}"));
        require(resolved && resolved->recordId == static_cast<std::int32_t>(QUOTES + 3));
    }
    require(weak.expired());
    require(input->used == *b::qualifiedRecordControlBytes<d::ByteReceivingCatalog>());
    weak.reset();
    require(input->used == 0);
}

void check(const api::EventRegistry &source) {
    auto input = std::make_shared<b::RecordByteState>(ROOM);
    auto accepted = d::retainReceivingRegistry(source, input);
    require(accepted.has_value());
    const auto retained = (*accepted)->ownerBytes;
    const auto external = d::receivingSchemaOrigin(*accepted);
    require(external.wrapperKey == accepted->get() && external.identityKey && external.identityBytes &&
            external.wrapperBytes + external.registryBytes + external.identityBytes == retained);
    require(retained == input->used && &(*accepted)->registry.schema() == &source.schema());
    Observation observed(input.get());
    tracing = &observed;
    const auto initialEH = exceptionAllocations;
    auto result = catalog(*accepted);
    require(exceptionAllocations == initialEH);
    tracing = nullptr;
    require(result.has_value());
    auto &c = **result;
    require(c.bindings.size() == QUOTES * 2 + 4 && c.metadata.size() == c.bindings.size());
    require(c.ownBytes == observed.live && input->used == retained + observed.live);
    require(input->peak == retained + observed.peak && observed.calls >= 5);
    const auto high = input->peak.load();
    const auto latest = c.candle->resolve(e::CandleSymbol::valueOf(u"TEST{=2m}"));
    require(latest && latest->recordId == static_cast<std::int32_t>(QUOTES + 3));
    require(source.schema().recordId(latest->context) == latest->recordId);

    for (std::size_t i = 0; i < QUOTES; ++i) {
        require(c.bindings[i].localId == static_cast<std::int32_t>(i) && c.metadata[i].exchange == u'Q');
    }

    auto all = d::selectReceivingBytePlan(*result, d::EventSelection::ALL);
    require(all && all->count == c.bindings.size() && all->limits.bindings == all->count);
    require(all->openWork.visits > all->count * all->count / 2 && all->rowWork.visits > all->count);
    auto direct = d::selectReceivingByteBindings(*all);
    require(direct && direct->bindings().data() == c.bindings.data());
    auto invalid = d::selectReceivingBytePlan(*result, d::EventSelection{});
    require(!invalid && invalid.error().cause == d::ByteCatalogError::UNSUPPORTED_PROFILE);
    auto none = d::selectReceivingBytePlan(*result, d::EventSelection::TRADE);
    require(none && none->count == 0 && d::selectReceivingByteBindings(*none)->bindings().empty());
    const auto mask = static_cast<d::EventSelection>(static_cast<unsigned>(d::EventSelection::QUOTE) |
                                                     static_cast<unsigned>(d::EventSelection::ORDER));
    auto selected = d::selectReceivingBytePlan(*result, mask);
    require(selected && selected->count == QUOTES * 2);
    const auto before = input->used.load();
    {
        Observation viewStorage(input.get());
        tracing = &viewStorage;
        d::ReceivingPlanView sourceView(*selected);
        const d::ReceivingPlanView view(std::move(sourceView));
        require(view.bindingCount > d::MAXIMUM_RECEIVING_BINDINGS);
        require(sourceView.bindingCount == view.bindingCount && sourceView.bindingIndex(0) == view.bindingIndex(0));
        std::size_t position = 0;

        for (const auto index : view.indices()) {
            const auto expected = position < QUOTES ? position : position + 1;
            require(index == expected && view.bindingIndex(position) == index);
            ++position;
        }

        require(position == selected->count && !viewStorage.calls && input->used == before);
        tracing = nullptr;
    }
    {
        d::ReceivingProfile profile(c.source->registry.schema(), d::ReceivingSettings(q::client::EndpointSettings{}));
        profile.byteCatalog = *result;
        profile.boundKinds = c.boundKinds;
        const auto view = d::receivingEventPlan(profile, mask);
        require(view.bindingCount == QUOTES * 2 && profile.eventPlans.empty());
        require(profile.bindingView().data() == c.bindings.data());

        for (const auto index : view.indices()) {
            require(profile.bindingExchange(index) == c.metadata[index].exchange);
            require(profile.bindingSource(index) == c.metadata[index].source);
            require(profile.bindingTimeEncoding(index) == c.metadata[index].time);
        }

        require(profile.candleRouteView() == &*c.candle);
    }
    {
        d::ReceivingProfile legacy(c.source->registry.schema(), d::ReceivingSettings(q::client::EndpointSettings{}));
        d::ReceivingEventPlan malformed{};
        malformed.bindingCount = d::MAXIMUM_RECEIVING_BINDINGS + 1;
        std::array<q::client::PreparedSubscriptionBinding, d::MAXIMUM_RECEIVING_BINDINGS> output{};
        auto work = selected->openWork;
        const auto originalWork = work;
        require(!d::copyReceivingBindings(legacy, malformed, output, work));
        require(work.visits == originalWork.visits && work.preparationWork == originalWork.preparationWork);
    }
    {
        auto indices = [&] {
            auto temporary = catalog(*accepted);
            require(temporary.has_value());
            auto temporaryPlan = d::selectReceivingBytePlan(*temporary, mask);
            require(temporaryPlan.has_value());

            return d::ReceivingPlanView(*temporaryPlan).indices();
        }();
        require(input->used > before);
        std::size_t count = 0;

        for (const auto index : indices) {
            require(index == (count < QUOTES ? count : count + 1));
            ++count;
        }

        require(count == selected->count);
    }
    require(input->used == before);
    {
        Observation scratch(input.get());
        tracing = &scratch;
        auto compact = d::selectReceivingByteBindings(*selected);
        require(compact.has_value());
        require(scratch.calls == 1 && scratch.live == selected->count * sizeof(q::client::PreparedSubscriptionBinding));
        auto moved = std::move(*compact);
        require(moved.bindings().size() == selected->count &&
                moved.bindings()[QUOTES].kind == q::client::PreparedEventKind::ORDER);
        require(moved.bindings()[QUOTES].localId == 0);
        tracing = nullptr;
    }
    require(input->used == before);
    Observation failedScratch(input.get());
    failedScratch.failAt = 1;
    tracing = &failedScratch;
    auto refused = d::selectReceivingByteBindings(*selected);
    tracing = nullptr;
    require(!refused && refused.error().cause == d::ByteCatalogError::ALLOCATION_FAILURE && input->used == before);

    for (std::size_t i = 1; i <= observed.calls; ++i) {
        Observation failed(input.get());
        failed.failAt = i;
        tracing = &failed;
        auto attempt = catalog(*accepted);
        tracing = nullptr;
        require(!attempt && attempt.error().cause == d::ByteCatalogError::ALLOCATION_FAILURE);
        require(!failed.live && input->used == before);
    }

    for (std::size_t capacity : {high, high - 1}) {
        auto domain = std::make_shared<b::RecordByteState>(capacity);
        auto shared = d::retainReceivingRegistry(source, domain);
        require(shared.has_value());

        if (capacity == high) {
            auto exact = catalog(*shared);
            require(exact.has_value() && domain->peak == capacity);
            auto duplicate = catalog(*shared);
            require(!duplicate && duplicate.error().cause == d::ByteCatalogError::OCCUPIED);
            exact->reset();
            require(catalog(*shared).has_value());
        } else {
            Observation shortfall(domain.get());
            tracing = &shortfall;
            const auto beforeEH = exceptionAllocations;
            auto denied = catalog(*shared);
            require(exceptionAllocations == beforeEH);
            tracing = nullptr;
            require(!denied && denied.error().cause == d::ByteCatalogError::OVERSIZED && !shortfall.calls);
        }
    }

    std::printf("bindings=%zu registry=%zu catalog=%zu catalog-peak=%zu allocations=%zu scratch=%zu\n", all->count,
                retained, c.ownBytes, observed.peak, observed.calls,
                selected->count * sizeof(q::client::PreparedSubscriptionBinding));
}

d::DesiredSelectors revision(const d::ByteInputState &desired, std::span<const api::SubscriptionSelector> values) {
    d::SubscriptionPort port;
    port.maximumSymbols = values.size();
    port.desiredBytes = desired;
    port.statistics = std::make_shared<q::core::detail::DeliveryStatisticsState>();
    port.eventTypes = {api::EventType::QUOTE, api::EventType::CANDLE};
    port.changes = std::make_shared<d::SubscriptionChangeDomain>();
    port.changes->maximumWork = 128;
    port.observers.listeners = std::make_shared<const d::ListenerSnapshot>(1);
    port.observers.phases.resize(8);
    d::SubscriptionObserverAdmission admission(port.changes);
    std::lock_guard lock(port.mutex);
    require(d::mutateSubscriptionDesiredLocked(
        port, d::desiredInputs<api::SubscriptionSelector, d::DesiredInput::from>(values), d::SymbolMutation::REPLACE,
        {}));

    return port.symbols;
}

void checkRouting(const api::EventRegistry &source) {
    const auto input = std::make_shared<b::RecordByteState>(ROOM);
    const auto retained = d::retainReceivingRegistry(source, input);
    const auto mapped = catalog(*retained);
    require(mapped.has_value());
    const auto plan = d::selectReceivingBytePlan(*mapped, d::EventSelection::ALL);
    const std::array inputs{api::SubscriptionSelector::plain(u"LONG-SYMBOL-FOR-REGIONAL&Q"),
                            api::SubscriptionSelector::plain(u"LONG-CANDLE-SYMBOL{=2m}"),
                            api::SubscriptionSelector::plain(u"IBM")};
    const auto desired = std::make_shared<b::RecordByteState>(ROOM);
    auto pinned = revision(desired, inputs);
    const auto bankBytes = desired->used.load();
    require(pinned.bytes() == bankBytes);
    {
        const auto inputBefore = input->used.load();
        const auto *bankBefore = pinned.bank.get();
        Observation prepayment(input.get());
        tracing = &prepayment;
        q::mux::QueueSubmitWork shortWork{1, 0, 0, 0};
        require(!d::prepayReceivingByteDesired(*plan, pinned, shortWork));
        require(input->used == inputBefore && desired->used == bankBytes && pinned.bank.get() == bankBefore);
        constexpr auto MAXIMUM = std::numeric_limits<std::size_t>::max();
        q::mux::QueueSubmitWork ampleWork{MAXIMUM, MAXIMUM, MAXIMUM, MAXIMUM};
        require(d::prepayReceivingByteDesired(*plan, pinned, ampleWork));
        tracing = nullptr;
        require(prepayment.calls == 0 && input->used == inputBefore && desired->used == bankBytes &&
                pinned.bank.get() == bankBefore && pinned[0].eventSymbol() == inputs[0].eventSymbol());
        require(ampleWork.visits < MAXIMUM && ampleWork.textUnits < MAXIMUM && ampleWork.bytes < MAXIMUM);
    }
    {
        const auto before = input->used.load();
        constexpr auto MAXIMUM = std::numeric_limits<std::size_t>::max();
        q::mux::QueueSubmitWork remaining{1, MAXIMUM, MAXIMUM, MAXIMUM};
        require(d::prepayReceivingByteDesired(*plan, pinned, remaining));
        remaining.visits = 0;
        const auto interrupted = d::prepareReceivingByteDesired(*plan, pinned, 0, false, &remaining);
        require(!interrupted && interrupted.error().cause == d::ByteCatalogError::WORK_LIMIT);
        require(input->used == before && desired->used == bankBytes &&
                pinned[0].eventSymbol() == inputs[0].eventSymbol());
    }
    Observation observed(input.get());
    tracing = &observed;
    const auto beforeEH = exceptionAllocations;
    auto built = d::prepareReceivingByteDesired(*plan, pinned, 0, false);
    require(exceptionAllocations == beforeEH);
    tracing = nullptr;

    if (!built)
        std::fprintf(stderr, "routing refusal %d\n", static_cast<int>(built.error().cause));

    require(built && built->ownedBytes == observed.live);
    auto &req = built->requests;
    require(!req.empty() && source.schema().recordId(req[0].key.context) == 0 &&
            req[0].key.symbol == u"LONG-SYMBOL-FOR-REGIONAL");
    const auto candle = std::ranges::find_if(req, [&](const auto &r) {
        return source.schema().recordId(r.key.context) == QUOTES + 3;
    });
    require(candle != req.end() && candle->key.symbol == u"LONG-CANDLE-SYMBOL");
    auto moved = std::move(*built);
    require(moved.requests.front().key.symbol == u"LONG-SYMBOL-FOR-REGIONAL");
    const auto live = input->used.load();

    for (std::size_t ordinal = 1; ordinal <= observed.calls; ++ordinal) {
        Observation fault(input.get());
        fault.failAt = ordinal;
        tracing = &fault;
        auto trial = d::prepareReceivingByteDesired(*plan, pinned, 0, false);
        tracing = nullptr;
        require(!trial && trial.error().cause == d::ByteCatalogError::ALLOCATION_FAILURE && !fault.live &&
                input->used == live && desired->used == bankBytes);
    }

    require(moved.work.candidateRequests >= moved.requests.size() && moved.work.keyComparisons &&
            moved.work.comparisonUnits);
    const auto fixed = (*retained)->ownerBytes + (*mapped)->ownBytes;
    const auto peak = fixed + observed.peak;

    for (const auto cap : {peak, peak - 1}) {
        auto domain = std::make_shared<b::RecordByteState>(cap);
        auto shared = d::retainReceivingRegistry(source, domain);
        auto lane = catalog(*shared);
        auto selected = d::selectReceivingBytePlan(*lane, d::EventSelection::ALL);
        const auto beforeRetry = exceptionAllocations;
        auto trial = d::prepareReceivingByteDesired(*selected, pinned, 0, false);
        require(exceptionAllocations == beforeRetry);

        if (cap == peak) {
            require(trial && domain->peak == cap);
            auto old = d::prepareReceivingByteDesired(*selected, pinned, 0, false);
            require(exceptionAllocations == beforeRetry);
            require(!old && old.error().cause == d::ByteCatalogError::OCCUPIED);
        } else
            require(!trial && trial.error().cause == d::ByteCatalogError::OVERSIZED && domain->used == fixed);

        require(desired->used == bankBytes);
    }

    pinned = {};
    require(moved.revision.view().size() == inputs.size() &&
            moved.requests.front().key.symbol == u"LONG-SYMBOL-FOR-REGIONAL");
    std::printf("routing requests=%zu arrays/text=%zu peak=%zu ordinals=%zu\n", moved.requests.size(), moved.ownedBytes,
                observed.peak, observed.calls);
}

void checkRetrySourceLifetime() {
    const auto input = std::make_shared<b::RecordByteState>(ROOM);
    const auto desired = std::make_shared<b::RecordByteState>(ROOM);
    std::size_t retained = 0;
    {
        auto batch = [&]() {
            auto original = source();
            auto owner = d::retainReceivingRegistry(original, input);
            require(owner.has_value());
            retained = (*owner)->ownerBytes;
            auto lane = catalog(*owner);
            require(lane.has_value());
            auto plan = d::selectReceivingBytePlan(*lane, d::EventSelection::CANDLE);
            require(plan.has_value());
            const std::array selectors{api::SubscriptionSelector::plain(u"LONG-CANDLE-RETRY{=2m}")};

            return d::prepareReceivingByteDesired(*plan, revision(desired, selectors), 0, false);
        }();
        require(batch && batch->requests.size() == 1 && batch->symbols.front().physical.candle);
        require(input->used == retained + batch->ownedBytes);
        const auto &physical = *batch->symbols.front().physical.candle;
        require(physical.context.valid() && batch->requests.front().key.context.matches(physical.context) &&
                batch->requests.front().key.symbol == u"LONG-CANDLE-RETRY");
    }
    require(input->used == 0 && desired->used == 0);
}

void checkEmptyBankKey(bool wildcard) {
    auto quote = e::defaultQuoteSchema(SCHEMA);
    require(quote.has_value());
    auto schema = q::core::LocalSchema::create(quote->records(), SCHEMA, q::core::LocalProfile::BINARY_FIELDS_V1);
    require(schema.has_value());
    const std::array routes{api::EventRegistration{api::EventType::QUOTE, 0}};
    api::EventRegistryWork preparation{10000000, 1000000000};
    auto original = api::EventRegistry::create(*schema, routes, {SCHEMA, routes.size(), ROOM}, preparation);
    require(original.has_value());
    const auto input = std::make_shared<b::RecordByteState>(ROOM);
    auto owner = d::retainReceivingRegistry(*original, input);
    require(owner.has_value());
    auto lane = d::prepareReceivingByteCatalog(*owner, api::DeliveryContract::STREAM, LIMITS);
    require(lane.has_value());
    auto plan = d::selectReceivingBytePlan(*lane, d::EventSelection::QUOTE);
    require(plan.has_value());
    const std::array selectors{wildcard ? api::SubscriptionSelector::all() : api::SubscriptionSelector::plain(u"")};
    const auto desired = std::make_shared<b::RecordByteState>(ROOM);
    auto bank = revision(desired, selectors);
    require(bank.size() == 1 && bank[0].eventSymbol().empty());
    auto built = d::prepareReceivingByteDesired(*plan, std::move(bank), 0, false);
    require(built && built->requests.size() == 1);
    auto state = q::core::SubscriptionState::create(*schema, q::core::SubscriptionFamily::STREAM,
                                                    {schema->records().size(), 2, 2, 4, 4, 8, 2},
                                                    q::core::SubscriptionSelectorPolicy::CANONICAL_STREAM_ALL_V1);
    require(state.has_value());
    q::core::SubscriptionWork work{1, 1000, 1000};
    require(state->replace(built->requests, work).has_value());
    const auto expected = wildcard ? q::core::SubscriptionSelectorKind::ALL : q::core::SubscriptionSelectorKind::EXACT;
    require(state->entries().size() == 1 && state->entries().front().key.selector == expected &&
            state->entries().front().key.symbol.empty());
}

void checkCandleStatus() {
    std::u16string symbol(200, u'X');
    symbol.append(u"{=");
    symbol.append(130, u'0');
    symbol.append(u"1m,price=LAST}");
    auto state = std::make_shared<b::RecordByteState>(ROOM);
    auto get = [&](const auto &domain, Observation &trace) {
        auto loan = b::RecordByteReservation::adopt(domain, 0);
        e::detail::CandlePacketCredit packet{loan, 0};
        std::optional<b::RecordBlockError> refusal;
        const auto before = exceptionAllocations;
        tracing = &trace;
        {
            auto result = e::detail::CandleRestore::build(symbol, {}, {}, 4096, 0, {domain, 0, &packet, &refusal});
            require(refusal ? !result : result.has_value());

            if (result)
                require(result->getPeriod() == e::CandlePeriod(1, e::CandleType::MINUTE));
        }
        tracing = nullptr;
        require(before == exceptionAllocations && !trace.live);

        return refusal;
    };
    Observation success(state.get());
    require(!get(state, success));
    const auto peak = state->peak.load();
    std::size_t previous = 0;
    std::size_t stages = 0;

    for (std::size_t i = 0; i < success.calls; ++i) {
        const auto admitted = success.admissions[i];

        if (admitted <= previous)
            continue;

        ++stages;
        previous = admitted;
        auto shortfall = std::make_shared<b::RecordByteState>(admitted - 1);
        Observation intrinsic(shortfall.get());
        require(get(shortfall, intrinsic) == b::RecordBlockError::CAPACITY_EXCEEDED && !shortfall->used.load());
        auto occupied = std::make_shared<b::RecordByteState>(peak);
        b::RecordByteReservation debt(occupied, peak - admitted + 1);
        Observation blocked(occupied.get());
        require(get(occupied, blocked) == b::RecordBlockError::WOULD_BLOCK && occupied->used == debt.size());
    }

    require(stages >= 3);
    std::printf("Candle normalizer admission stages=%zu peak=%zu\n", stages, peak);
}

void checkSchemaCopy(const api::EventRegistry &source) {
    const auto domain = std::make_shared<b::RecordByteState>(ROOM);
    auto owner = d::retainReceivingRegistry(source, domain);
    auto origin = std::shared_ptr<const q::core::LocalSchema>(*owner, &(*owner)->registry.schema());
    const auto fee = b::schemaCopyBytes(*origin, SCHEMA);
    require(fee.has_value());
    const auto base = domain->used.load();
    DefaultTrace observed{*domain};
    observed.serial = ++sequence;
    defaultTrace = &observed;
    auto copy = b::copyFundedSchema(origin, SCHEMA, domain, base);
    defaultTrace = nullptr;
    require(copy && copy->schema.sharesIdentityWith(*origin) && copy->backing.size() == *fee);
    require(observed.live == *fee && observed.peak == *fee && domain->used == base + *fee);

    for (std::size_t i = 1; i <= observed.calls; ++i) {
        DefaultTrace fault{*domain};
        fault.serial = ++sequence;
        fault.failAt = i;
        defaultTrace = &fault;
        auto trial = b::copyFundedSchema(origin, SCHEMA, domain, base);
        defaultTrace = nullptr;
        require(!trial && trial.error() == b::SchemaCopyError::ALLOCATION_FAILURE && !fault.live &&
                domain->used == base + *fee);
    }

    std::printf("schema-copy=%zu ordinals=%zu\n", *fee, observed.calls);
}

void checkExternalRetention() {
    auto root = std::make_shared<b::RecordByteState>(ROOM);
    DefaultTrace external{*root};
    external.serial = ++sequence;
    external.applicationSource = true;
    defaultTrace = &external;
    std::optional registry{source()};
    defaultTrace = nullptr;
    const auto retained = external.live;
    const auto control = b::qualifiedRecordControlBytes<d::FundedReceivingRegistry>();
    require(control.has_value());
    const auto total = retained + *control;

    for (const auto capacity : {total, total - 1}) {
        auto domain = std::make_shared<b::RecordByteState>(capacity);
        Observation actual(domain.get());
        tracing = &actual;
        auto held = d::retainReceivingRegistry(*registry, domain);
        tracing = nullptr;

        if (capacity == total) {
            require(held && (*held)->ownerBytes == total && actual.calls == 1 && actual.live == *control);
            auto duplicate = d::retainReceivingRegistry(*registry, domain);
            require(!duplicate && duplicate.error().cause == d::ByteCatalogError::OCCUPIED);
            held->reset();
            require(!domain->used.load());
            Observation fault(domain.get());
            fault.failAt = 1;
            tracing = &fault;
            auto denied = d::retainReceivingRegistry(*registry, domain);
            tracing = nullptr;
            require(!denied && denied.error().cause == d::ByteCatalogError::ALLOCATION_FAILURE && !domain->used.load());
        } else
            require(!held && held.error().cause == d::ByteCatalogError::OVERSIZED && !actual.calls);
    }

    const auto second = std::make_shared<b::RecordByteState>(total);
    auto token = registry->schema().recordContext(0);
    std::array<b::FundedSchemaOrigin, 2> consumer;
    defaultTrace = &external;
    {
        auto left = d::retainReceivingRegistry(*registry, root);
        auto right = d::retainReceivingRegistry(*registry, second);
        require(left && right);
        consumer = {d::receivingSchemaOrigin(*left), d::receivingSchemaOrigin(*right)};
    }
    registry.reset();
    const auto &left = consumer[0];
    const auto &right = consumer[1];
    require(left.wrapperKey != right.wrapperKey && left.wrapperBytes == *control && right.wrapperBytes == *control);
    require(left.schema.get() == right.schema.get() && left.registryBytes == right.registryBytes);
    require(left.identityKey && left.identityKey == right.identityKey && left.identityBytes == right.identityBytes);
    require(left.wrapperKey != left.schema.get() && left.wrapperKey != left.identityKey &&
            right.wrapperKey != right.schema.get() && right.wrapperKey != right.identityKey &&
            right.schema.get() != right.identityKey);
    require(left.schema->recordId(token) == 0 && right.schema->recordId(token) == 0);
    const auto identity = left.identityBytes;
    require(root->used == total && second->used == total && left.registryBytes + identity == retained);
    require(external.live == left.wrapperBytes + right.wrapperBytes + left.registryBytes + identity);
    std::printf("two input roots=%zu each physical union=%zu wrapper=%zu registry=%zu identity=%zu\n", total,
                external.live, left.wrapperBytes, left.registryBytes, identity);
    consumer[0] = {};
    require(root->used == 0 && second->used == total && external.live == total && right.schema->recordId(token) == 0);
    consumer[1] = {};
    require(second->used == 0 && external.live == identity && token.valid());
    token = {};
    defaultTrace = nullptr;
    require(!external.live && !root->used.load());
    std::printf("application registry actual backing=%zu holding control=%zu\n", retained, *control);
}

void checkGenericOnly(const api::EventRegistry &source) {
    api::EventRegistryWork work{};
    const auto empty = api::EventRegistry::create(source.schema(), {}, {SCHEMA, 0, ROOM}, work);
    require(empty.has_value());
    const auto input = std::make_shared<b::RecordByteState>(ROOM);
    const auto owner = d::retainReceivingRegistry(*empty, input);
    Observation actual(input.get());
    tracing = &actual;
    auto lane = catalog(*owner);
    require(lane && (*lane)->bindings.empty() &&
            (*lane)->source->registry.schema().sharesIdentityWith(source.schema()));
    auto plan = d::selectReceivingBytePlan(*lane, d::EventSelection::ALL);
    require(plan && !plan->count && d::selectReceivingByteBindings(*plan)->bindings().empty());
    tracing = nullptr;
    require(actual.calls == 1 && actual.live == (*lane)->ownBytes);
}

struct DefaultReport {
    std::size_t calls, peak, retention;
};

DefaultReport measureDefault(api::DeliveryContract family, std::size_t failAt = 0) {
    const auto ceiling = d::qualifiedDefaultReceivingPeak(family);
    require(ceiling.has_value());
    auto input = std::make_shared<b::RecordByteState>(*ceiling);
    DefaultTrace trace{*input};
    trace.serial = ++sequence;
    trace.failAt = failAt;
    defaultTrace = &trace;
    const auto initialEH = exceptionAllocations;
    auto created = d::prepareDefaultReceivingRegistries(family, input);

    if (!failAt)
        require(exceptionAllocations == initialEH);

    if (failAt) {
        if (created || created.error().cause != d::ByteCatalogError::ALLOCATION_FAILURE)
            std::fprintf(stderr, "default fault family=%d ordinal=%zu cause=%d calls=%zu live=%zu used=%zu\n",
                         static_cast<int>(family), failAt, created ? -1 : static_cast<int>(created.error().cause),
                         trace.calls, trace.live, input->used.load());

        require(!created && created.error().cause == d::ByteCatalogError::ALLOCATION_FAILURE);
        require(!trace.live && !input->used.load());
        defaultTrace = nullptr;

        return {trace.calls, trace.peak, 0};
    }

    if (!created || trace.live != input->used.load())
        std::fprintf(stderr, "family=%d create=%d cause=%d live=%zu used=%zu peak=%zu calls=%zu\n",
                     static_cast<int>(family), !!created, created ? -1 : static_cast<int>(created.error().cause),
                     trace.live, input->used.load(), trace.peak, trace.calls);

    require(created && created->retainedBytes == input->used && trace.live == input->used);
    const auto retention = trace.live;
    const auto owner = std::ranges::find_if(created->families, [](const auto &p) {
        return p != nullptr;
    });
    require(owner != created->families.end());
    auto kind = d::receivingSchemaOrigin(*owner);
    require(kind.wrapperKey == owner->get() && kind.identityKey && kind.identityBytes &&
            kind.wrapperBytes + kind.registryBytes + kind.identityBytes == (*owner)->ownerBytes);

    if (family == api::DeliveryContract::MIXED) {
        const auto second = d::receivingSchemaOrigin(created->families[1]);
        require(second.identityKey == kind.identityKey && second.identityBytes == kind.identityBytes &&
                second.schema->sharesIdentityWith(*kind.schema) && second.schema.get() != kind.schema.get() &&
                second.wrapperKey != kind.wrapperKey);
    }

    auto registry = std::optional{(*owner)->registry};
    auto origin = registry->schema().recordContext(0);
    auto weak = b::FundedSchemaFactory::weakIdentity(registry->schema());
    const auto identity = b::FundedSchemaFactory::identityBytes(registry->schema());
    kind.schema.reset();

    for (auto &member : created->families)
        member.reset();

    require(trace.live == input->used && registry->schema().recordId(origin) == 0);
    registry.reset();
    require(trace.live == identity && input->used == identity && !weak.expired());
    origin = {};
    require(weak.expired() && input->used == identity);
    auto blocked = d::prepareDefaultReceivingRegistries(family, input);
    require(!blocked && blocked.error().cause == d::ByteCatalogError::OCCUPIED);
    weak.reset();
    require(!trace.live && !input->used.load());
    defaultTrace = nullptr;

    return {trace.calls, trace.peak, retention};
}

void refusedDefault(api::DeliveryContract family, std::size_t capacity, std::size_t occupied,
                    d::ByteCatalogError expected) {
    auto root = std::make_shared<b::RecordByteState>(capacity);
    b::RecordByteReservation debt(root, occupied);
    DefaultTrace trace{*root};
    trace.serial = ++sequence;
    defaultTrace = &trace;
    const auto initialEH = exceptionAllocations;
    auto result = d::prepareDefaultReceivingRegistries(family, root);
    require(exceptionAllocations == initialEH);
    defaultTrace = nullptr;
    require(!result && result.error().cause == expected && !trace.calls && root->used == occupied);
}

void certify(api::DeliveryContract family) {
    const auto ceiling = d::qualifiedDefaultReceivingPeak(family);

    if (!ceiling) {
        refusedDefault(family, ROOM, 0, d::ByteCatalogError::UNSUPPORTED_PROFILE);
        std::puts("Unsupported certificate refused before any allocator request.");

        return;
    }

    const auto cold = measureDefault(family);
    const auto warm = measureDefault(family);
    require(cold.peak == *ceiling && warm.peak == *ceiling && cold.retention == warm.retention);
    refusedDefault(family, *ceiling - 1, 0, d::ByteCatalogError::OVERSIZED);
    refusedDefault(family, *ceiling, 1, d::ByteCatalogError::OCCUPIED);

    std::fprintf(stderr, "factory rollback family=%d ordinals=%zu\n", static_cast<int>(family), warm.calls);
    std::fflush(stderr);

    for (std::size_t i = 1; i <= warm.calls; ++i) {
        measureDefault(family, i);

        if (i % 1024 == 0) {
            std::fprintf(stderr, "factory rollback family=%d completed=%zu/%zu\n", static_cast<int>(family), i,
                         warm.calls);
            std::fflush(stderr);
        }
    }

    std::printf("family=%d cold=%zu warm=%zu retained=%zu rollback=%zu\n", static_cast<int>(family), cold.peak,
                warm.peak, cold.retention, warm.calls);
}
} // namespace

int main(int argc, char **argv) {
    if (argc == 3 && !std::strcmp(argv[1], "--default")) {
        constexpr std::array families{api::DeliveryContract::TICKER, api::DeliveryContract::STREAM,
                                      api::DeliveryContract::HISTORY, api::DeliveryContract::MIXED};
        constexpr std::array names{"ticker", "stream", "history", "mixed"};

        for (std::size_t i = 0; i < names.size(); ++i)
            if (std::strcmp(argv[2], names[i]) == 0) {
                certify(families[i]);

                return 0;
            }

        return 2;
    }

    if (argc != 1)
        return 2;

    auto registry = source();

    if (b::FundedSchemaFactory::profile() == q::detail::storage_geometry::Profile::UNKNOWN ||
        e::detail::owned_fields::buildProfile() == q::detail::storage_geometry::Profile::UNKNOWN) {
        const auto domain = std::make_shared<b::RecordByteState>(ROOM);
        DefaultTrace trace{*domain};
        trace.serial = ++sequence;
        defaultTrace = &trace;
        const auto before = exceptionAllocations;
        auto held = d::retainReceivingRegistry(registry, domain);
        require(exceptionAllocations == before);
        defaultTrace = nullptr;
        require(!held && held.error().cause == d::ByteCatalogError::UNSUPPORTED_PROFILE && !trace.calls &&
                domain->used == 0);

        return 0;
    }

    checkRetrySourceLifetime();
    checkEmptyBankKey(true);
    checkEmptyBankKey(false);
    checkExternalRetention();
    checkGenericOnly(registry);
    check(registry);
    checkProducerCandleAlias(registry);
    checkRouting(registry);
    checkSchemaCopy(registry);
    checkCandleStatus();
    auto invalid = source(true);
    auto domain = std::make_shared<b::RecordByteState>(ROOM);
    auto owner = d::retainReceivingRegistry(invalid, domain);
    require(owner.has_value());
    auto rejected = catalog(*owner);
    require(!rejected && rejected.error().cause == d::ByteCatalogError::DUPLICATE_DESCRIPTOR &&
            rejected.error().record == static_cast<std::int32_t>(QUOTES + 3) && domain->used == (*owner)->ownerBytes);
    owner->reset();
    require(domain->used == 0);
}
