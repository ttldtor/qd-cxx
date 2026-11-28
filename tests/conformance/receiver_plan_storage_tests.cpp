// Copyright (c) 2026 ttldtor.
// SPDX-License-Identifier: BSL-1.0
#include "../../src/client/subscription_receiver_observation.hpp"
#include "event_oracle.hpp"
#include "receiver_plan_storage_probe.hpp"
#include <doctest/doctest.h>

namespace {
namespace root = org::ttldtor::qdcxx;
namespace core = root::core;
namespace events = root::events;
namespace client = root::client;
namespace mux = root::mux;
using Family = core::SubscriptionFamily;
using Kind = client::PreparedEventKind;

mux::QueueWork planQueueWork() {
    constexpr std::size_t work = 1000000000;

    return {work,
            work,
            work,
            work,
            work,
            work,
            work,
            {work, work, work, work},
            {work, work, work},
            {work, work, work, work},
            {work, work, work, work},
            {work, work, work, work}};
}

mux::MuxQueue planQueue(const core::LocalSchema &schema, Family family) {
    const core::SubscriptionLimits desired{schema.records().size(), 32, 128, 4096, 64, 8192, 64};
    const mux::MuxLimits interests{schema.records().size(), 4, 32, 32, 128, 4096, 64, 4 * 1024 * 1024};
    constexpr std::size_t mib = 1024 * 1024;
    const mux::QueueLimits limits{4, 128, 16, 4, 16, 256, 4 * mib, 64, mib, 32, 64, 8, 16 * mib};
    auto work = planQueueWork();
    auto queue =
        family == Family::HISTORY
            ? mux::MuxQueue::createHistory(schema, interests,
                                           {32, 256, 128, 64, 4 * mib, 4, 128, 64, 4 * mib, 32 * mib, desired},
                                           {false, 100, 10000}, limits, work)
        : family == Family::TICKER
            ? mux::MuxQueue::createTicker(schema, interests, {4, 32, 64, 4 * mib, 16 * mib, desired}, {false, 100},
                                          limits, work)
            : mux::MuxQueue::createStream(schema, interests, desired, {8, 256, 4 * mib, 8 * mib}, limits, work);
    INFO("queue creation error ", (queue ? 0 : static_cast<unsigned>(queue.error().error)));
    REQUIRE(queue);

    return std::move(*queue);
}

struct PlanConsumer final : client::SubscriptionConsumer {
    mux::BatchAction onBatch(const client::SubscriptionBatch &) override {
        return mux::BatchAction::CONTINUE;
    }
};

// MSVC's default allocator adds its own prefix below the element-count accounting boundary.
std::size_t underlyingVectorRequest(std::size_t bytes) {
#if defined(_MSC_VER) && defined(_M_X64) && _ITERATOR_DEBUG_LEVEL == 0

    if (bytes >= 4096)
        return bytes + sizeof(void *) + 31;

#endif

    return bytes;
}

/** Exercise the real prepare, allocate, publish and release sequence with allocation observation confined to open. */
void checkPlanBacking(const core::LocalSchema &schema, Family family, Kind kind, std::int32_t id,
                      std::size_t selections, events::EventProjection projection = events::EventProjection::NATIVE,
                      bool inject = false, std::size_t routeCount = 1) {
    CAPTURE(static_cast<unsigned>(kind));
    CAPTURE(id);
    CAPTURE(selections);
    auto queue = planQueue(schema, family);
    const auto &record = schema.records()[static_cast<std::size_t>(id)];
    const auto fields = record.fields.size();
    client::PreparedSubscriptionBinding binding{
        id, kind, {4096, 8192, selections, 8192, 8192, 1024, 1048576, 10485760}, {128, 8192, 8192}};
    binding.projection = projection;
    std::vector<client::PreparedSubscriptionBinding> routes(routeCount, binding);
    std::size_t arrays = 0;

    for (std::size_t index = 0; index < routes.size(); ++index) {
        routes[index].localId += static_cast<std::int32_t>(index);
        arrays += client::detail::registrationRouteBytes(schema, routes[index]);
    }

    const auto fixed = client::detail::registrationAdapterBytes(false);
    const auto whole = fixed + arrays;
    const auto consumer = std::make_shared<PlanConsumer>();
    client::detail::ReceiverGrants grants{core::detail::RecordByteBudget(whole).state(), {}};
    client::detail::ReceiverGrantOpen admission{grants};
    const client::detail::ReceiverPlan *observation = nullptr;
    const auto open = [&] {
        client::ReceiverWork work{100000, 1000000000};
        auto queueWork = planQueueWork();
        const mux::ClientLimits clientLimits{32,   512 * 1024, 8,    128 * 1024, 4, 128, 128,
                                             1024, 4096,       8192, 4,          8, 64,  4096};

        return client::detail::openObservedSubscriptionReceiver(
            queue, schema, family, core::SubscriptionSelectorPolicy::EXACT_ONLY, routes, consumer,
            {routeCount, routeCount * fields, routeCount * selections}, clientLimits, work, queueWork, &observation, {},
            &admission);
    };

    --routes.front().mappingLimits.selections;
    auto shortMapper = open();
    REQUIRE_FALSE(shortMapper);
    REQUIRE(std::holds_alternative<events::MappingError>(shortMapper.error().cause));
    CHECK(std::get<events::MappingError>(shortMapper.error().cause) == events::MappingError::RESOURCE_LIMIT);
    CHECK_FALSE(admission.failure);
    CHECK_FALSE(observation);
    CHECK(grants.callback->used.load() == 0);
    ++routes.front().mappingLimits.selections;

    allocation_probe::PlanRequests trace;
    auto handle = [&] {
        allocation_probe::PlanRequestScope observe(trace);

        return open();
    }();
    REQUIRE(handle);
    REQUIRE(observation);
    REQUIRE_FALSE(trace.overflow);
    REQUIRE_FALSE(trace.live.overflow);
    CHECK(grants.callback->used.load() == whole);
    REQUIRE(trace.count >= 4);
    const auto shape = fields * sizeof(core::SerialFieldType);
    const auto slots = selections * sizeof(std::optional<std::size_t>);
    const auto descriptors = arrays - routeCount * (shape + slots);
    const auto live = arrays +
                      routeCount * (underlyingVectorRequest(shape) - shape + underlyingVectorRequest(slots) - slots) +
                      (underlyingVectorRequest(descriptors) - descriptors);

    if (routeCount > 1)
        REQUIRE(descriptors >= 4096);

    std::size_t adapter = 0;

    while (adapter < trace.count && !(trace.calls[adapter].bytes == fixed && trace.calls[adapter].liveBefore == live))
        ++adapter;

    REQUIRE(adapter < trace.count);
    const auto matches = [&](std::size_t bytes) {
        return std::count_if(trace.calls.begin(), trace.calls.begin() + static_cast<std::ptrdiff_t>(adapter),
                             [&](const auto &request) {
                                 return request.bytes == underlyingVectorRequest(bytes);
                             });
    };
    // Candle validates one temporary mapper before constructing the permanent mapper.
    const auto copies = static_cast<std::ptrdiff_t>(routeCount * (kind == Kind::CANDLE ? 2 : 1));
    CHECK(matches(shape) >= (shape == slots ? 2 * copies : copies));
    CHECK(matches(slots) >= (shape == slots ? 2 * copies : copies));

    if (kind != Kind::CANDLE)
        CHECK(trace.calls[0].bytes == underlyingVectorRequest(descriptors));

    allocation_probe::PlanReleaseProbe release{
        grants.callback->used, trace.calls[0].address, trace.calls[adapter].address, {}, {}};
    {
        allocation_probe::PlanReleaseScope watching(release);
        handle->requestStop(mux::StopMode::ABORT);

        for (int i = 0; i < 128 && !handle->terminal(); ++i) {
            auto work = planQueueWork();
            REQUIRE(queue.progress(work));
        }

        REQUIRE(handle->terminal());
    }
    CHECK(release.atRouteDelete == whole);
    CHECK(release.atAdapterDelete == fixed);
    CHECK(grants.callback->used.load() == 0);

    if (inject) {
        REQUIRE(adapter + 1 < trace.count);

        for (std::size_t i = 0; i <= adapter + 1; ++i) {
            CAPTURE(i);
            allocation_probe::PlanRequests fault;
            fault.failAt = i;
            auto failed = [&] {
                allocation_probe::PlanRequestScope observe(fault);

                return open();
            }();
            REQUIRE_FALSE(failed);
            CHECK_FALSE(observation);
            CHECK_FALSE(admission.failure);
            CHECK(grants.callback->used.load() == 0);
            CHECK(fault.live.used == 0);
            const auto &cause = failed.error().cause;
            const auto *receiver = std::get_if<client::ReceiverError>(&cause);
            const auto *mapper = std::get_if<events::MappingError>(&cause);
            const auto *queueFailure = std::get_if<mux::QueueFailure>(&cause);

            if (i > adapter) {
                REQUIRE(queueFailure);
                CHECK(queueFailure->error == mux::QueueError::ALLOCATION_FAILURE);
            } else {
                CHECK(((receiver && *receiver == client::ReceiverError::ALLOCATION_FAILURE) ||
                       (mapper && *mapper == events::MappingError::ALLOCATION_FAILURE)));
            }
        }
    }
}
} // namespace

TEST_CASE("native receiver plan covers all mapper request arrays at their actual cardinalities") {
    struct Case {
        Kind kind;
        Family family;
        std::expected<core::LocalSchema, core::SchemaError> (*schema)(core::SchemaLimits);
        std::size_t selections;
    };

    const std::array cases{
        Case{Kind::QUOTE, Family::STREAM, events::defaultQuoteSchema, 10},
        Case{Kind::PROFILE, Family::STREAM, events::defaultProfileSchema, 16},
        Case{Kind::TRADE, Family::STREAM, events::defaultTradeSchema, 13},
        Case{Kind::TRADE_ETH, Family::STREAM, events::defaultTradeETHSchema, 12},
        Case{Kind::SUMMARY, Family::STREAM, events::defaultSummarySchema, 10},
        Case{Kind::TEXT_MESSAGE, Family::STREAM, events::defaultTextMessageSchema, 3},
        Case{Kind::TEXT_CONFIGURATION, Family::STREAM, events::defaultTextConfigurationSchema, 4},
        Case{Kind::MESSAGE, Family::STREAM, events::defaultMessageSchema, 1},
        Case{Kind::CONFIGURATION, Family::STREAM, events::defaultConfigurationSchema, 2},
        Case{Kind::ORDER, Family::HISTORY, events::defaultOrderSchema, 16},
        Case{Kind::MARKET_MAKER, Family::HISTORY, events::defaultMarketMakerSchema, 10},
        Case{Kind::SPREAD_ORDER, Family::HISTORY, events::defaultSpreadOrderSchema, 16},
        Case{Kind::ANALYTIC_ORDER, Family::HISTORY, events::defaultAnalyticOrderSchema, 20},
        Case{Kind::OTC_MARKETS_ORDER, Family::HISTORY, events::defaultOtcMarketsOrderSchema, 18},
        Case{Kind::ORDER_IMBALANCE, Family::TICKER, events::defaultOrderImbalanceSchema, 8},
        Case{Kind::SERIES, Family::HISTORY, events::defaultSeriesSchema, 11},
        Case{Kind::GREEKS, Family::TICKER, events::defaultGreeksSchema, 9},
        Case{Kind::UNDERLYING, Family::TICKER, events::defaultUnderlyingSchema, 8},
        Case{Kind::THEO_PRICE, Family::TICKER, events::defaultTheoPriceSchema, 8},
        Case{Kind::CANDLE, Family::TICKER, events::defaultCandleSchema, 13},
        Case{Kind::TIME_AND_SALE, Family::STREAM, events::defaultTimeAndSaleSchema, 13},
        Case{Kind::OPTION_SALE, Family::HISTORY, events::defaultOptionSaleSchema, 15},
        Case{Kind::NUAM_TRADE, Family::STREAM, events::defaultNuamTradeSchema, 18},
        Case{Kind::NUAM_TIME_AND_SALE, Family::STREAM, events::defaultNuamTimeAndSaleSchema, 14},
        Case{Kind::NUAM_ORDER, Family::HISTORY, events::defaultNuamOrderSchema, 34},
    };
    constexpr core::SchemaLimits limits{64, 4096, 8192, 1024, 1048576};

    for (const auto &test : cases) {
        const auto schema = test.schema(limits);
        REQUIRE(schema);
        checkPlanBacking(*schema, test.family, test.kind, 0, test.selections, events::EventProjection::NATIVE,
                         test.kind == Kind::QUOTE || test.kind == Kind::CANDLE);
    }

    const auto quote = events::defaultQuoteSchema(limits);
    const auto maker = events::defaultMarketMakerSchema(limits);
    REQUIRE(quote);
    REQUIRE(maker);
    checkPlanBacking(*quote, Family::TICKER, Kind::ORDER, 0, 8, events::EventProjection::QUOTE_ORDERS);
    checkPlanBacking(*maker, Family::HISTORY, Kind::ORDER, 0, 10, events::EventProjection::MARKET_MAKER_ORDERS);

    std::vector<core::LocalRecord> regional(26, quote->records().front());

    for (std::size_t i = 0; i < regional.size(); ++i) {
        regional[i].id = static_cast<std::int32_t>(i);
        regional[i].name += u'&';
        regional[i].name += static_cast<char16_t>(u'A' + i);
    }

    const auto many = core::LocalSchema::create(regional, limits, core::LocalProfile::BINARY_FIELDS_V1);
    REQUIRE(many);
    checkPlanBacking(*many, Family::STREAM, Kind::QUOTE, 0, 10, events::EventProjection::NATIVE, false,
                     regional.size());

    auto wide = quote->records().front();

    while (wide.fields.size() < 1100) {
        const auto index = wide.fields.size();
        const auto suffix = std::to_string(index);
        wide.lookups.push_back({u"Extra" + std::u16string(suffix.begin(), suffix.end()), index});
        wide.fields.push_back({std::to_underlying(core::SerialFieldType::INT)});
    }

    const auto extra = core::LocalSchema::create(std::span(&wide, 1), limits, core::LocalProfile::BINARY_FIELDS_V1);
    REQUIRE(extra);
    checkPlanBacking(*extra, Family::STREAM, Kind::QUOTE, 0, 10);

    using Type = core::SerialFieldType;
    const core::LocalRecord trade{0,
                                  u"TradeHistory",
                                  true,
                                  {{std::to_underlying(Type::TIME_SECONDS)},
                                   {std::to_underlying(Type::SEQUENCE)},
                                   {std::to_underlying(Type::WIDE_DECIMAL)},
                                   {std::to_underlying(Type::WIDE_DECIMAL)}},
                                  {{u"Time", 0}, {u"Sequence", 1}, {u"Price", 2}, {u"Size", 3}},
                                  core::IndexedTimePairInt32{0, 1}};
    const auto fixtures =
        std::filesystem::path(__FILE__).parent_path().parent_path() / "fixtures/events/mapping/expected";

    for (const auto *variant : {"default", "xml", "xml-extension", "reorder", "minimal"}) {
        CAPTURE(variant);
        const auto declarations = event_oracle::schema(event_oracle::read(fixtures / variant / "observations.tsv"));
        REQUIRE(declarations);

        for (const auto &record : declarations->records()) {
            const bool quoteRecord = record.name == u"Quote";
            REQUIRE((quoteRecord || record.name == u"Profile"));
            checkPlanBacking(*declarations, Family::STREAM, quoteRecord ? Kind::QUOTE : Kind::PROFILE, record.id,
                             quoteRecord ? 10 : 16);
        }
    }

    const auto history = core::LocalSchema::create(std::span(&trade, 1), limits, core::LocalProfile::BINARY_FIELDS_V1);
    REQUIRE(history);
    checkPlanBacking(*history, Family::HISTORY, Kind::CANDLE, 0, 4);
}
