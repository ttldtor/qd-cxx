// Copyright (c) 2026 ttldtor.
// SPDX-License-Identifier: BSL-1.0
#include "connect_peer.hpp"
#include "history_order_input.hpp"
#include "qd/api/endpoint_configuration.hpp"
#include "qd/events/event_flags.hpp"
#include "receiving_byte_endpoint_fixture.hpp"
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <doctest/doctest.h>
#include <mutex>
#include <optional>
#include <thread>
#include <vector>

namespace {
namespace q = org::ttldtor::qdcxx;
namespace api = q::api;
namespace events = q::events;
namespace core = q::core;
namespace peer = q::connect_tests;
using namespace std::chrono_literals;
using receiving_byte_endpoint_test::byteEndpointOptions;
using receiving_byte_endpoint_test::runtimeOptions;
constexpr core::SchemaLimits SCHEMA_LIMITS{256, 32768, 65536, 512, 1024 * 1024};

/** Observe only detached/locked test state; the SDK worker owns all transport progress. */
template <class Predicate> bool eventually(Predicate predicate) {
    const auto deadline = std::chrono::steady_clock::now() + 45s;

    while (!predicate()) {
        if (std::chrono::steady_clock::now() >= deadline)
            return false;

        std::this_thread::sleep_for(1ms);
    }

    return true;
}

/** One retained public task pauses application delivery without retaining a private INPUT owner. */
struct Executor final : api::CallbackExecutor {
    std::mutex mutex;
    std::optional<api::CallbackTask> task;
    bool accepting = true;

    api::CallbackPostResult post(api::CallbackTask next) override {
        std::lock_guard lock(mutex);

        if (!accepting || task)
            return api::CallbackPostResult::REJECTED;

        task.emplace(std::move(next));

        return api::CallbackPostResult::ACCEPTED;
    }

    std::optional<api::CallbackTask> take() {
        std::lock_guard lock(mutex);
        auto result = std::move(task);
        task.reset();

        return result;
    }

    bool hasHeldTask() {
        std::lock_guard lock(mutex);

        return task.has_value();
    }

    void cancel() {
        std::optional<api::CallbackTask> retired;
        {
            std::lock_guard lock(mutex);
            accepting = false;
            retired = std::move(task);
            task.reset();
        }
    }
};

/** Cut off callbacks and break the test's task/port/executor ownership cycle even after REQUIRE fails. */
struct Close {
    api::ApiRuntime &runtime;
    std::shared_ptr<api::Endpoint> endpoint;
    std::shared_ptr<Executor> executor;

    ~Close() {
        endpoint->close();
        executor->cancel();
        runtime.closeAndAwaitTermination();
    }
};

/** Copy a complete physical declaration, preserving the exact binary field types and aliases. */
core::LocalSchema binarySchema(const core::LocalSchema &source) {
    auto result = core::LocalSchema::create(source.records(), SCHEMA_LIMITS, core::LocalProfile::BINARY_FIELDS_V1);
    REQUIRE(result);

    return std::move(*result);
}

/** Prepare explicit native routes; arbitrary physical record names remain caller supplied. */
api::EventRegistry registry(const core::LocalSchema &schema, api::EventType type) {
    std::vector<api::EventRegistration> routes;

    for (const auto &record : schema.records())
        routes.push_back({type, record.id});

    api::EventRegistryWork work{10000000, 1000000000};
    auto result = api::EventRegistry::create(schema, routes, {SCHEMA_LIMITS, routes.size(), 64 * 1024 * 1024}, work);
    REQUIRE(result);

    return std::move(*result);
}

/** Populate all declared fields, including zero-width physical tails. */
peer::Record row(const core::LocalRecord &record, std::u16string symbol) {
    peer::Record result;
    result.symbol = std::move(symbol);
    result.localRecordId = record.id;

    for (const auto &field : record.fields) {
        const auto type = static_cast<core::SerialFieldType>(field.serialTypeId);
        result.fields.push_back({type, type == core::SerialFieldType::UTF_CHAR ? u'Q' : 0});
    }

    return result;
}

/** Change a field by its explicit source key, never by a coincidental binary offset. */
void set(peer::Record &value, const core::LocalRecord &record, std::u16string_view name, std::int64_t raw) {
    const auto found = std::ranges::find(record.lookups, name, &core::FieldLookup::name);
    REQUIRE(found != record.lookups.end());
    value.fields[found->fieldId].raw = raw;
}

struct Observation {
    std::mutex mutex;
    std::vector<std::pair<std::u16string, std::int64_t>> values;
    std::size_t callbacks = 0;
    std::size_t maximumBatch = 0;
    std::size_t firstBatch = 0;
    bool latestChecked = false;
    bool latestMatches = false;
    api::Diagnostic latestFailure{};
};

struct DeliveryExpectation {
    bool pausedPending = false;
    bool severalCallbacks = false;
    bool onePerBatch = false;
    bool largeBatch = false;
    bool preserveOrder = false;
    bool latest = false;
};

/** Exercise ordinary public construction, selector composition, network reception and typed callback delivery.
 * @param expectedMarkers Optional exact projected markers, one per source row; empty uses ordinal times scale.
 */
template <class Event, class Marker>
void receive(const core::LocalSchema &schema, api::EndpointOptions options, peer::PeerScript script,
             const std::vector<peer::Record> &rows, const std::vector<std::u16string> &wireSymbols,
             const std::vector<api::SubscriptionSelector> &selectors, Marker marker, DeliveryExpectation expectation,
             std::int64_t expectedScale = 1, std::span<const std::int64_t> expectedMarkers = {}) {
    REQUIRE((expectedMarkers.empty() || expectedMarkers.size() == rows.size()));
    const auto *bytePolicy = options.receivingResourcePolicy
                                 ? std::get_if<api::ReceivingByteResourcePolicy>(&*options.receivingResourcePolicy)
                                 : nullptr;
    INFO("receiving bytes=", bytePolicy != nullptr, " input=", bytePolicy ? bytePolicy->inputBytes : 0,
         " decoded=", bytePolicy ? bytePolicy->decodedFrameBytes : 0,
         " metadata=", bytePolicy ? bytePolicy->consumer.metadataBytes : 0,
         " record=", bytePolicy ? bytePolicy->consumer.recordBytes : 0,
         " callback=", bytePolicy ? bytePolicy->consumer.callbackBytes : 0,
         " receive body=", options.maximumReceiveMessageBytes);
    api::ApiRuntime runtime(runtimeOptions());
    script.lifetime = 45s;
    script.waitForDataRelease = true;
    script.canonicalSymbols = true;
    script.afterRemove = std::vector<peer::Record>{};
    const auto allRows = std::span<const peer::Record>(rows);

    if (expectation.pausedPending) {
        REQUIRE(rows.size() > 1);
        script.stagedData = std::vector<peer::Record>(rows.begin() + 1, rows.end());
    }

    peer::Peer source(schema, expectation.pausedPending ? allRows.first(1) : allRows, wireSymbols, 8192,
                      peer::PeerMode::HOLD, script);
    auto endpoint = runtime.createEndpoint(options);
    const auto executor = std::make_shared<Executor>();
    Close close{runtime, endpoint, executor};
    const auto observed = std::make_shared<Observation>();
    const auto feed = endpoint->getFeed();
    const std::weak_ptr<api::Feed> weakFeed = feed;
    auto subscription = feed->createSubscription<Event>();
    subscription->setEventExecutor(executor);
    subscription->addEventListener([observed, marker, weakFeed, expectation](std::span<const Event> batch) {
        std::lock_guard lock(observed->mutex);

        if (observed->callbacks == 0)
            observed->firstBatch = batch.size();

        ++observed->callbacks;
        observed->maximumBatch = std::max(observed->maximumBatch, batch.size());

        for (const auto &event : batch)
            observed->values.emplace_back(event.symbol, marker(event));

        if constexpr (std::is_same_v<Event, events::Quote>) {
            if (expectation.latest && !observed->latestChecked && !batch.empty()) {
                observed->latestChecked = true;
                try {
                    if (const auto feed = weakFeed.lock()) {
                        const auto latest = feed->getLastEventIfSubscribed<events::Quote>(batch.front().symbol);
                        observed->latestMatches = latest && latest->symbol == batch.front().symbol &&
                                                  marker(*latest) == marker(batch.front());
                    }
                } catch (const api::Error &error) {
                    observed->latestFailure = error.diagnostic();
                }
            }
        }
    });
    subscription->setSelectors(selectors);
    endpoint->connect("127.0.0.1:" + std::to_string(source.port()));
    const bool composed = eventually([&] {
        return source.adds() == 1 || source.failed() || endpoint->getState() == api::EndpointState::FAILED ||
               subscription->getDiagnostic().code != api::ErrorCode::NONE;
    });
    const auto composedDiagnostic = endpoint->getDiagnostic();
    const auto composedSubscriptionDiagnostic = subscription->getDiagnostic();
    INFO("composed endpoint code=", static_cast<unsigned>(composedDiagnostic.code),
         " detail=", composedDiagnostic.detailCode, " native=", composedDiagnostic.nativeCode,
         " stage=", composedDiagnostic.stage, " receiving=", composedDiagnostic.receivingResource.has_value(),
         " domain=",
         composedDiagnostic.receivingResource ? static_cast<unsigned>(composedDiagnostic.receivingResource->domain) : 0,
         " cause=",
         composedDiagnostic.receivingResource ? static_cast<unsigned>(composedDiagnostic.receivingResource->cause) : 0);
    INFO("composed subscription code=", static_cast<unsigned>(composedSubscriptionDiagnostic.code),
         " detail=", composedSubscriptionDiagnostic.detailCode, " stage=", composedSubscriptionDiagnostic.stage,
         " receiving=", composedSubscriptionDiagnostic.receivingResource.has_value());
    INFO("source failed=", source.failed(), " adds=", source.adds(), " data sent=", source.initialDataSent());
    REQUIRE(composed);
    REQUIRE_FALSE(source.failed());
    REQUIRE(source.adds() == 1);
    source.releaseData();

    if (expectation.pausedPending) {
        const bool first = eventually([&] {
            return executor->hasHeldTask() || source.failed() || endpoint->getState() == api::EndpointState::FAILED ||
                   subscription->getDiagnostic().code != api::ErrorCode::NONE;
        });
        const auto initial = subscription->getStatistics();
        std::fprintf(
            stderr,
            "STREAM before staged release: read=%llu admitted=%llu pending=%zu inFlight=%zu held=%d peerSent=%d\n",
            static_cast<unsigned long long>(endpoint->getStatistics().connection.readDataRecords.value),
            static_cast<unsigned long long>(initial.admittedEvents.value), initial.pendingEvents,
            initial.inFlightEvents, executor->hasHeldTask(), source.initialDataSent());
        INFO("endpoint ", endpoint->getDiagnostic().stage, " subscription ", subscription->getDiagnostic().stage);
        REQUIRE(first);
        REQUIRE(executor->hasHeldTask());
        source.releaseStagedData();
        source.releaseStagedData();
        const bool pending = eventually([&] {
            return (subscription->getStatistics().pendingEvents > 128 && executor->hasHeldTask() &&
                    source.stagedDataSent()) ||
                   source.failed() || subscription->getDiagnostic().code != api::ErrorCode::NONE ||
                   endpoint->getState() == api::EndpointState::FAILED;
        });
        const auto staged = subscription->getStatistics();
        std::fprintf(stderr,
                     "STREAM after staged wait: read=%llu admitted=%llu pending=%zu inFlight=%zu held=%d stagedSent=%d "
                     "adds=%u\n",
                     static_cast<unsigned long long>(endpoint->getStatistics().connection.readDataRecords.value),
                     static_cast<unsigned long long>(staged.admittedEvents.value), staged.pendingEvents,
                     staged.inFlightEvents, executor->hasHeldTask(), source.stagedDataSent(), source.adds());
        INFO("pending ", subscription->getStatistics().pendingEvents);
        INFO("endpoint ", endpoint->getDiagnostic().stage, " subscription ", subscription->getDiagnostic().stage);
        REQUIRE(pending);
        REQUIRE(subscription->getStatistics().pendingEvents > 128);
        REQUIRE(source.adds() == 1);
        REQUIRE_FALSE(source.failed());
        REQUIRE(source.stagedDataSent());
        REQUIRE(executor->hasHeldTask());
        std::lock_guard lock(observed->mutex);
        CHECK(observed->values.empty());
    }

    const bool delivered = eventually([&] {
        if (auto task = executor->take())
            CHECK(task->run() == api::CallbackTaskRunResult::COMPLETED);

        std::lock_guard lock(observed->mutex);

        return observed->values.size() >= rows.size() || source.failed() ||
               subscription->getDiagnostic().code != api::ErrorCode::NONE ||
               endpoint->getState() == api::EndpointState::FAILED;
    });
    const auto deliveryDiagnostic = endpoint->getDiagnostic();
    const auto subscriptionDiagnostic = subscription->getDiagnostic();
    INFO("delivery endpoint code=", static_cast<unsigned>(deliveryDiagnostic.code),
         " detail=", deliveryDiagnostic.detailCode, " native=", deliveryDiagnostic.nativeCode,
         " stage=", deliveryDiagnostic.stage, " receiving=", deliveryDiagnostic.receivingResource.has_value(),
         " domain=",
         deliveryDiagnostic.receivingResource ? static_cast<unsigned>(deliveryDiagnostic.receivingResource->domain) : 0,
         " cause=",
         deliveryDiagnostic.receivingResource ? static_cast<unsigned>(deliveryDiagnostic.receivingResource->cause) : 0);
    INFO("subscription code=", static_cast<unsigned>(subscriptionDiagnostic.code),
         " detail=", subscriptionDiagnostic.detailCode, " stage=", subscriptionDiagnostic.stage,
         " receiving=", subscriptionDiagnostic.receivingResource.has_value(), " source failed=", source.failed(),
         " data sent=", source.initialDataSent(),
         " read records=", endpoint->getStatistics().connection.readDataRecords.value);
    REQUIRE(delivered);
    CHECK(subscription->getDiagnostic().code == api::ErrorCode::NONE);
    CHECK(endpoint->getState() != api::EndpointState::FAILED);
    CHECK_FALSE(source.failed());
    endpoint->close();
    executor->cancel();
    runtime.closeAndAwaitTermination();
    auto actual = observed->values;
    std::vector<std::pair<std::u16string, std::int64_t>> expected;

    for (std::size_t index = 0; index < rows.size(); ++index) {
        const auto expectedMarker =
            expectedMarkers.empty() ? static_cast<std::int64_t>(index + 1) * expectedScale : expectedMarkers[index];
        expected.emplace_back(rows[index].symbol, expectedMarker);
    }

    if (!expectation.preserveOrder) {
        std::ranges::sort(actual);
        std::ranges::sort(expected);
    }

    CHECK(actual == expected);

    if (expectation.severalCallbacks)
        CHECK(observed->callbacks > 4);

    if (expectation.onePerBatch) {
        CHECK(observed->firstBatch == 1);
        CHECK(observed->maximumBatch == 1);
    }

    if (expectation.largeBatch)
        CHECK(observed->maximumBatch > 4);

    if (expectation.latest) {
        INFO("latest code=", static_cast<unsigned>(observed->latestFailure.code),
             " stage=", observed->latestFailure.stage, " detail=", observed->latestFailure.detailCode);
        CHECK(observed->latestChecked);
        CHECK(observed->latestFailure.code == api::ErrorCode::NONE);
        CHECK(observed->latestMatches);
    }
}
} // namespace

TEST_CASE("ordinary Endpoint prepares byte receiving without explicit runtime retained grants") {
    api::RuntimeOptions runtimeOptions;
    runtimeOptions.dnsServers.push_back({{127, 0, 0, 1}});
    CHECK_FALSE(runtimeOptions.maximumRetainedBytes);
    api::ApiRuntime runtime(runtimeOptions);
    auto endpoint = runtime.createEndpoint();
    const auto subscription = endpoint->getFeed()->createSubscription<events::Quote>();
    subscription->addSymbols("IBM");
    const auto snapshot = endpoint->getEffectiveConfiguration();
    CHECK_FALSE(snapshot.requestedReceivingResourcePolicy);
    CHECK_FALSE(snapshot.appliedReceivingResourcePolicy);
    const auto closed = endpoint->closeAndAwaitTermination();
    CHECK(closed.drained);
    CHECK(closed.diagnostic.code == api::ErrorCode::NONE);
    runtime.closeAndAwaitTermination();
}

TEST_CASE("byte Endpoint TICKER delivers 160 distinct Quote symbols without legacy selector caps") {
    const auto logical = events::defaultQuoteSchema(SCHEMA_LIMITS);
    REQUIRE(logical);
    const auto schema = binarySchema(*logical);
    auto options = byteEndpointOptions(api::DeliveryContract::TICKER);
    options.eventRegistry = registry(schema, api::EventType::QUOTE);
    std::get<api::ReceivingByteResourcePolicy>(*options.receivingResourcePolicy).work.deliveryBytes = 1;
    std::vector<peer::Record> rows;
    std::vector<std::u16string> symbols;
    std::vector<api::SubscriptionSelector> selectors;

    for (std::size_t index = 0; index < 160; ++index) {
        const auto suffix = std::to_string(index + 1000);
        std::u16string symbol = u"Q";
        symbol.append(suffix.begin(), suffix.end());
        auto value = row(schema.records()[0], symbol);
        set(value, schema.records()[0], u"Bid.Time", static_cast<std::int64_t>(index + 1));
        rows.push_back(std::move(value));
        symbols.push_back(symbol);
        selectors.push_back(api::SubscriptionSelector::plain(symbol));
    }

    peer::PeerScript script;
    script.family = core::SubscriptionFamily::TICKER;
    script.unorderedAdds = true;
    receive<events::Quote>(
        schema, options, script, rows, symbols, selectors,
        [](const events::Quote &event) {
            return event.bidTimeMs;
        },
        {.severalCallbacks = true, .onePerBatch = true}, 1000);
}

TEST_CASE("byte Endpoint TICKER receives the first million-population Quote frame") {
    constexpr std::size_t FIRST_FRAME_ROWS = 1024;
    constexpr std::size_t POPULATION = 1000000;
    constexpr std::size_t WIRE_MULTIPLIER = 65537;
    constexpr std::size_t WIRE_OFFSET = 17;
    constexpr std::size_t SYMBOL_DIGITS = 6;
    constexpr std::size_t MEBIBYTE = 1024 * 1024;
    constexpr std::size_t PEER_CLIENT_BODY_BYTES = 8192;
    const auto logical = events::defaultQuoteSchema(SCHEMA_LIMITS);
    REQUIRE(logical);
    const auto schema = binarySchema(*logical);
    auto options = byteEndpointOptions(api::DeliveryContract::TICKER);
    options.eventRegistry = registry(schema, api::EventType::QUOTE);
    options.maximumReceiveMessageBytes = 64 * 1024;
    auto &policy = std::get<api::ReceivingByteResourcePolicy>(*options.receivingResourcePolicy);
    policy.consumer.metadataBytes = 4 * MEBIBYTE;
    // Fund the actual decoded arena, including abandoned vector growth and final row descriptors.
    policy.decodedFrameBytes = 8 * MEBIBYTE;
    // These seven-unit digit keys use canonical raw symbols, not Penta. Bound outgoing control bytes to the
    // existing peer decoder's span allowance; incoming DATA remains one independently encoded 1024-row frame.
    policy.output->frameBytes = PEER_CLIENT_BODY_BYTES;
    std::vector<peer::Record> rows;
    std::vector<std::u16string> symbols;
    std::vector<api::SubscriptionSelector> selectors;
    std::vector<std::int64_t> expectedMarkers;
    rows.reserve(FIRST_FRAME_ROWS);
    symbols.reserve(FIRST_FRAME_ROWS);
    selectors.reserve(FIRST_FRAME_ROWS);
    expectedMarkers.reserve(FIRST_FRAME_ROWS);

    for (std::size_t ordinal = 0; ordinal < FIRST_FRAME_ROWS; ++ordinal) {
        const auto id = (ordinal * WIRE_MULTIPLIER + WIRE_OFFSET) % POPULATION;
        const auto suffix = std::to_string(id);
        std::u16string symbol = u"Q";
        symbol.append(SYMBOL_DIGITS - suffix.size(), u'0');
        symbol.append(suffix.begin(), suffix.end());
        auto value = row(schema.records()[0], symbol);
        const auto seconds = static_cast<std::int64_t>(id + 1);
        set(value, schema.records()[0], u"Bid.Time", seconds);
        rows.push_back(std::move(value));
        symbols.push_back(symbol);
        selectors.push_back(api::SubscriptionSelector::plain(symbol));
        expectedMarkers.push_back(seconds * 1000);
    }

    const auto wire = peer::fixturePeerData(rows, core::SubscriptionFamily::TICKER, true);
    INFO("canonical population DATA envelope bytes=", wire.size(), " source rows=", rows.size());
    REQUIRE(wire.size() > PEER_CLIENT_BODY_BYTES);
    REQUIRE(wire.size() <= options.maximumReceiveMessageBytes);
    peer::PeerScript script;
    script.family = core::SubscriptionFamily::TICKER;
    script.unorderedAdds = true;
    receive<events::Quote>(
        schema, options, script, rows, symbols, selectors,
        [](const events::Quote &event) {
            return event.bidTimeMs;
        },
        {.latest = true}, 1, expectedMarkers);
}

TEST_CASE("byte Endpoint STREAM pauses over 128 pending TimeAndSale events and resumes without loss") {
    bool tinyQuantum = false;
    SUBCASE("64KiB delivery permits more than four records per callback") {
    }
    SUBCASE("one-byte delivery admits the first eligible indivisible event") {
        tinyQuantum = true;
    }
    const auto logical = events::defaultTimeAndSaleSchema(SCHEMA_LIMITS);
    REQUIRE(logical);
    const auto schema = binarySchema(*logical);
    auto options = byteEndpointOptions(api::DeliveryContract::STREAM);
    options.eventRegistry = registry(schema, api::EventType::TIME_AND_SALE);

    if (tinyQuantum)
        std::get<api::ReceivingByteResourcePolicy>(*options.receivingResourcePolicy).work.deliveryBytes = 1;

    std::vector<peer::Record> rows;

    for (std::size_t index = 0; index < 160; ++index) {
        auto value = row(schema.records()[0], u"IBM");
        set(value, schema.records()[0], u"Sequence", static_cast<std::int64_t>(index + 1));
        rows.push_back(std::move(value));
    }

    const std::vector<std::u16string> symbols{u"IBM"};
    const std::vector selectors{api::SubscriptionSelector::plain(u"IBM")};
    receive<events::TimeAndSale>(schema, options, {}, rows, symbols, selectors,
                                 [](const events::TimeAndSale &event) {
                                     return event.getIndex();
                                 },
                                 {.pausedPending = true,
                                  .severalCallbacks = tinyQuantum,
                                  .onePerBatch = tinyQuantum,
                                  .largeBatch = !tinyQuantum,
                                  .preserveOrder = true});
}

TEST_CASE("byte Endpoint HISTORY delivers the complete typed Order snapshot") {
    const auto [schema, unused] = history_test::orderInput();
    const auto logical = events::defaultOrderSchema(SCHEMA_LIMITS);
    REQUIRE(logical);
    auto options = byteEndpointOptions(api::DeliveryContract::HISTORY);
    options.eventRegistry = registry(*logical, api::EventType::ORDER);
    std::vector<peer::Record> rows;

    for (std::size_t index = 0; index < 16; ++index) {
        auto value = row(schema.records()[0], u"IBM");
        set(value, schema.records()[0], u"Index", static_cast<std::int64_t>(15 - index));
        set(value, schema.records()[0], u"Time", 5);

        if (index == 0)
            value.flags |= events::indexed_event_flags::SNAPSHOT_BEGIN;

        if (index == 15)
            value.flags |= events::indexed_event_flags::SNAPSHOT_END;

        rows.push_back(std::move(value));
    }

    peer::PeerScript script;
    script.family = core::SubscriptionFamily::HISTORY;
    script.historyBound = 0;
    const std::vector<std::u16string> symbols{u"IBM"};
    const std::vector selectors{
        api::SubscriptionSelector::indexed(u"IBM", events::OrderSource::DEFAULT.indexedSource())};
    receive<events::Order>(schema, options, script, rows, symbols, selectors,
                           [](const events::Order &event) {
                               if (event.getIndex() == 15)
                                   CHECK((event.eventFlags & events::indexed_event_flags::SNAPSHOT_BEGIN) != 0);

                               if (event.getIndex() == 0)
                                   CHECK((event.eventFlags & events::indexed_event_flags::SNAPSHOT_END) != 0);

                               return event.getTime() == 5000 ? event.getIndex() + 1 : -1;
                           },
                           {});
}

TEST_CASE("byte Endpoint routes all 110 external Quote bindings through the public API") {
    const auto logical = events::defaultQuoteSchema(SCHEMA_LIMITS);
    REQUIRE(logical);
    std::vector<core::LocalRecord> records;

    for (std::int32_t index = 0; index < 110; ++index) {
        auto record = logical->records()[0];
        record.id = index;
        const auto suffix = std::to_string(index + 1000);
        record.name = u"ExternalQuote";
        record.name.append(suffix.begin(), suffix.end());
        records.push_back(std::move(record));
    }

    const auto schema = core::LocalSchema::create(records, SCHEMA_LIMITS, core::LocalProfile::BINARY_FIELDS_V1);
    REQUIRE(schema);
    auto options = byteEndpointOptions(api::DeliveryContract::TICKER);
    options.eventRegistry = registry(*schema, api::EventType::QUOTE);
    options.maximumReceiveMessageBytes = 65536;
    CHECK(options.eventRegistry->registrations().size() > 98);
    std::vector<peer::Record> rows;
    std::vector<std::u16string> symbols;
    peer::PeerScript script;
    script.family = core::SubscriptionFamily::TICKER;
    script.describeAllRecords = true;
    script.maximumClientMessageBytes = 65536;
    script.unorderedAdds = true;

    for (const auto &record : schema->records()) {
        auto value = row(record, u"IBM");
        set(value, record, u"Bid.Time", record.id + 1);
        rows.push_back(std::move(value));
        symbols.push_back(u"IBM");
        script.subscriptionRecordIds.push_back(record.id);
    }

    const std::vector selectors{api::SubscriptionSelector::plain(u"IBM")};
    receive<events::Quote>(
        *schema, options, script, rows, symbols, selectors,
        [](const events::Quote &event) {
            return event.bidTimeMs;
        },
        {}, 1000);
}
