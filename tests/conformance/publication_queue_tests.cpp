// Copyright (c) 2026 ttldtor.
// SPDX-License-Identifier: BSL-1.0
#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include "../../src/api/publication_queue.hpp"
#include "../../src/api/publisher_delivery.hpp"
#include "qd/api/publisher.hpp"
#include "qd/events/event_flags.hpp"
#include "qd/transport/tcp_runtime.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <doctest/doctest.h>
#include <limits>
#include <new>
#include <thread>

namespace {
namespace q = org::ttldtor::qdcxx;
namespace d = q::core::detail;
namespace p = q::api::detail;
using namespace std::chrono_literals;

/** Thread-local allocation gate never stalls the publisher worker or an unrelated test thread. */
struct AllocationGate {
    std::atomic<bool> entered{false};
    std::atomic<bool> release{false};
};

thread_local AllocationGate *allocationGate = nullptr;
thread_local bool observeAllocations = false;
thread_local std::size_t allocationsBeforeFailure = std::numeric_limits<std::size_t>::max();
thread_local std::size_t allocationCount = 0;

/** Observe one production call without counting test assertions or worker allocations. */
struct AllocationScope {
    explicit AllocationScope(std::size_t successful) {
        allocationsBeforeFailure = successful;
        allocationCount = 0;
        observeAllocations = true;
    }

    ~AllocationScope() {
        observeAllocations = false;
    }
};

q::events::TimeAndSale sale() {
    q::events::TimeAndSale event;
    event.symbol = u"IBM";
    event.index = (std::int64_t{17} << 32) + 31;
    event.price.raw = 123456789;
    event.size.raw = -7654321;

    return event;
}

q::core::LocalSchema schema() {
    q::core::LocalRecord record{
        0, u"Custom", false, {{static_cast<std::int32_t>(q::core::SerialFieldType::COMPACT_INT)}}, {{u"Value", 0}}};
    auto result =
        q::core::LocalSchema::create(std::span(&record, 1), {1, 1, 1, 32, 64}, q::core::LocalProfile::BINARY_FIELDS_V1);
    REQUIRE(result);

    return std::move(*result);
}
} // namespace

/** Allocate normally except inside an explicit per-thread failure or preparation gate. */
void *operator new(std::size_t bytes) {
    if (allocationGate) {
        auto *gate = std::exchange(allocationGate, nullptr);
        gate->entered.store(true, std::memory_order_release);

        while (!gate->release.load(std::memory_order_acquire)) {
            std::this_thread::yield();
        }
    }

    if (observeAllocations) {
        if (allocationsBeforeFailure == 0) {
            throw std::bad_alloc{};
        }

        --allocationsBeforeFailure;
        ++allocationCount;
    }

    if (auto *pointer = std::malloc(bytes ? bytes : 1)) {
        return pointer;
    }

    throw std::bad_alloc{};
}

void operator delete(void *pointer) noexcept {
    std::free(pointer);
}

void operator delete(void *pointer, std::size_t) noexcept {
    std::free(pointer);
}

void *operator new[](std::size_t bytes) {
    return ::operator new(bytes);
}

void operator delete[](void *pointer) noexcept {
    std::free(pointer);
}

void operator delete[](void *pointer, std::size_t) noexcept {
    std::free(pointer);
}

TEST_CASE("publication preparation fails atomically at every data allocation and restores admission") {
    auto runtime = q::transport::RuntimeBootstrap::create();
    REQUIRE(runtime);
    q::api::PublisherOptions options;
    options.mixed = true;
    options.streamBatchRecords = 8;
    options.pendingQuotes = 64;
    SUBCASE("legacy admission") {
    }
    SUBCASE("explicit byte admission") {
        options.streamBatchRecords = q::api::PublisherOptions::DEFAULT_STREAM_BATCH_RECORDS;
        options.streamBytes.emplace(128, 1024);
        options.resourcePolicy = q::api::PublisherByteResourcePolicy{512};
    }
    auto endpoint = q::api::PublisherEndpoint::create(*runtime, options);
    REQUIRE(endpoint);
    const auto publisher = (*endpoint)->getPublisher();
    const std::array events{sale(), sale(), sale()};
    REQUIRE(publisher.publish(events)); // Warm layout probes outside the measured call.
    std::expected<void, q::api::Diagnostic> result;
    std::size_t count = 0;
    {
        AllocationScope scope(std::numeric_limits<std::size_t>::max());
        result = publisher.publish(events);
        count = allocationCount;
    }
    REQUIRE(result);
    CHECK(count == 3); // One block backing, one shared block control, one queue node/control.

    for (std::size_t failure = 0; failure < count; ++failure) {
        {
            AllocationScope scope(failure);
            result = publisher.publish(events);
        }
        REQUIRE_FALSE(result);
        CHECK(result.error().code == q::api::ErrorCode::ALLOCATION_FAILURE);
        REQUIRE(publisher.publish(events));
    }

    (*endpoint)->closeAndAwaitTermination();
    CHECK((*endpoint)->getDiagnostic().code == q::api::ErrorCode::NONE);
    CHECK((*endpoint)->getStatistics().pendingPublications == 0);
}

TEST_CASE("close completes while a producer prepares and rejects its later commit without a native lifetime") {
    auto runtime = q::transport::RuntimeBootstrap::create();
    REQUIRE(runtime);
    q::api::PublisherOptions options;
    options.mixed = true;
    SUBCASE("legacy admission") {
    }
    SUBCASE("explicit byte admission") {
        options.streamBytes.emplace(128, 1024);
        options.resourcePolicy = q::api::PublisherByteResourcePolicy{512};
    }
    auto endpoint = q::api::PublisherEndpoint::create(*runtime, options);
    REQUIRE(endpoint);
    auto publisher = (*endpoint)->getPublisher();
    const auto event = sale();
    REQUIRE(publisher.publish(event));
    AllocationGate gate;
    std::expected<void, q::api::Diagnostic> result;
    std::jthread producer([&] {
        allocationGate = &gate;
        result = publisher.publish(event);
    });
    const auto deadline = std::chrono::steady_clock::now() + 3s;

    while (!gate.entered.load(std::memory_order_acquire) && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::yield();
    }

    const bool entered = gate.entered.load(std::memory_order_acquire);
    std::atomic<bool> closed{false};
    std::jthread closer([&] {
        endpoint->reset();
        closed.store(true, std::memory_order_release);
    });

    while (!closed.load(std::memory_order_acquire) && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::yield();
    }

    const bool closedDuringPreparation = closed.load(std::memory_order_acquire);
    gate.release.store(true, std::memory_order_release);
    producer.join();
    closer.join();
    CHECK(entered);
    CHECK(closedDuringPreparation);
    REQUIRE_FALSE(result);
    CHECK(result.error().code == q::api::ErrorCode::CLOSED);
    std::optional<q::transport::RuntimeBootstrap> retiredRuntime(std::move(*runtime));
    retiredRuntime.reset();
    const auto afterRuntime = publisher.publish(event);
    REQUIRE_FALSE(afterRuntime);
    CHECK(afterRuntime.error().code == q::api::ErrorCode::CLOSED);
}

TEST_CASE("whole INPUT credit survives FIFO detachment and physical aliases survive final publication discard") {
    d::RecordByteBudget physical(1024 * 1024);
    d::RecordByteBudget input(1024 * 1024);
    d::RecordByteBudget count(16);
    auto catalog = schema();
    const auto context = catalog.recordContext(0);
    auto binding = d::RecordBlockBinding::create(std::move(catalog), {}, physical);
    REQUIRE(binding);
    const auto bindingBytes = physical.usedBytes();
    const std::array fields{q::core::FieldValueView{q::core::SerialFieldType::COMPACT_INT, -42, {}, {}}};
    const std::array rows{d::RecordBlockInput{context, u"IBM", fields, {}},
                          d::RecordBlockInput{context, u"IBM", fields, {}}};
    auto block = d::SharedRecordBlock::copy(*binding, rows, physical);
    REQUIRE(block);
    const auto bytes = (*block)->accounting.backingAllocationBytes + (*block)->accounting.controlAllocationBytes;
    const auto nodeBytes =
        d::recordControlBytes<p::Publication>(d::RecordByteReservation{}, d::RecordByteReservation{},
                                              std::shared_ptr<const d::BoundRecordBatch>{}, std::size_t{});
    bool byteResources = false;
    SUBCASE("legacy row admission") {
    }
    SUBCASE("byte admission has no row credit") {
        byteResources = true;
    }
    auto node = std::allocate_shared<p::Publication>(
        d::RecordBlockAllocator<p::Publication>{physical.state()},
        d::RecordByteReservation(input.state(), bytes + nodeBytes),
        byteResources ? d::RecordByteReservation{} : d::RecordByteReservation(count.state(), rows.size()),
        std::move(*block), std::size_t{1});
    p::PublicationQueue queue;
    queue.commit(std::move(node));
    auto detached = queue.detach();
    CHECK_FALSE(queue.ready());
    CHECK(input.usedBytes() == bytes + nodeBytes);
    CHECK(count.usedBytes() == (byteResources ? 0 : rows.size()));
    auto retained = d::SharedRecordPayload::row(detached->block, 0);
    CHECK(retained->fields()[0].raw == -42);
    p::PublicationCursor cursor;
    cursor.publication = std::move(detached);
    cursor.staged(1);
    CHECK(input.usedBytes() == bytes + nodeBytes);
    cursor.collected();
    CHECK(input.usedBytes() == bytes + nodeBytes);
    CHECK(count.usedBytes() == (byteResources ? 0 : rows.size()));
    cursor.staged(1);
    CHECK(input.usedBytes() == bytes + nodeBytes);
    cursor.collected();
    CHECK(input.usedBytes() == 0);
    CHECK(count.usedBytes() == 0);
    CHECK(physical.usedBytes() == bindingBytes + bytes);
    binding->reset();
    CHECK(retained->symbol() == u"IBM");
    retained.reset();
    CHECK(physical.usedBytes() == 0);
}

TEST_CASE("long publication FIFO is reclaimed iteratively") {
    p::PublicationQueue queue;
    constexpr std::size_t COUNT = 100000;

    for (std::size_t index = 0; index < COUNT; ++index) {
        queue.commit(std::make_shared<p::Publication>(d::RecordByteReservation{}, d::RecordByteReservation{},
                                                      std::shared_ptr<const d::BoundRecordBatch>{}, index));
    }

    auto chain = queue.detach();

    for (std::size_t index = 0; index < COUNT; ++index) {
        REQUIRE(chain);
        CHECK(chain->family == index);
        auto next = std::move(chain->next);
        chain.reset();
        chain = std::move(next);
    }

    CHECK_FALSE(chain);

    // Exercise the actual queue destructor on another long chain as well.
    for (std::size_t index = 0; index < COUNT; ++index) {
        queue.commit(std::make_shared<p::Publication>(d::RecordByteReservation{}, d::RecordByteReservation{},
                                                      std::shared_ptr<const d::BoundRecordBatch>{}, index));
    }
}

TEST_CASE("atomic INPUT reservation distinguishes occupied capacity from a permanently oversized publication") {
    auto catalog = schema();
    const auto context = catalog.recordContext(0);
    const std::array fields{q::core::FieldValueView{q::core::SerialFieldType::COMPACT_INT, 42, {}, {}}};
    const std::array input{d::RecordBlockInput{context, u"IBM", fields, {}}};
    d::RecordByteBudget physical(1024 * 1024);
    auto copy = catalog;
    auto binding = d::RecordBlockBinding::create(std::move(copy), {}, physical);
    REQUIRE(binding);
    const auto measured = d::SharedRecordBlock::measure(**binding, input);
    REQUIRE(measured);
    const auto nodeBytes =
        d::recordControlBytes<p::Publication>(d::RecordByteReservation{}, d::RecordByteReservation{},
                                              std::shared_ptr<const d::BoundRecordBatch>{}, std::size_t{});
    const std::vector<std::vector<std::u16string>> names{{u"Value"}};
    q::api::PublisherOptions options;
    options.catalog.emplace(catalog, names);
    options.pendingQuotes = 2;
    options.streamBytes.emplace(512, 1024);
    options.recordLimits.pendingBytes = (*binding)->retainedCapacityBytes() + measured->backingAllocationBytes +
                                        measured->controlAllocationBytes + nodeBytes;
    auto runtime = q::transport::RuntimeBootstrap::create();
    REQUIRE(runtime);
    auto endpoint = q::api::PublisherEndpoint::create(*runtime, options);
    REQUIRE(endpoint);
    const auto publisher = (*endpoint)->getPublisher();
    const std::array rows{q::api::PublisherStreamRecordView{context, u"IBM", fields}};
    const std::array tooLarge{rows[0], rows[0]};
    const auto oversized = publisher.publishStreamRecords(tooLarge);
    REQUIRE_FALSE(oversized);
    CHECK(oversized.error().stage == "publisher-publication-capacity");
    AllocationGate gate;
    std::expected<void, q::api::Diagnostic> prepared;
    std::jthread producer([&] {
        allocationGate = &gate;
        prepared = publisher.publishStreamRecords(rows);
    });
    const auto deadline = std::chrono::steady_clock::now() + 3s;

    while (!gate.entered.load(std::memory_order_acquire) && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::yield();
    }

    const bool entered = gate.entered.load(std::memory_order_acquire);
    const auto pending = (*endpoint)->getStatistics().pendingPublications;
    const auto occupied = publisher.publishStreamRecords(rows);
    gate.release.store(true, std::memory_order_release);
    producer.join();
    CHECK(entered);
    CHECK(pending == 0); // Reservations do not publish rows before commit.
    REQUIRE_FALSE(occupied);
    CHECK(occupied.error().stage == "publisher-pending-records");
    REQUIRE(prepared);

    for (;;) {
        const auto retried = publisher.publishStreamRecords(rows);

        if (retried) {
            break;
        }

        REQUIRE(retried.error().stage == "publisher-pending-records");
        REQUIRE(std::chrono::steady_clock::now() < deadline);
        std::this_thread::yield();
    }

    (*endpoint)->closeAndAwaitTermination();
    CHECK((*endpoint)->getStatistics().pendingPublications == 0);
}

TEST_CASE("publisher resource selection preserves legacy defaults and validates explicit byte settings") {
    auto runtime = q::transport::RuntimeBootstrap::create();
    REQUIRE(runtime);
    q::api::PublisherOptions options;
    options.mixed = true;
    options.streamBytes.emplace(128, 1024);

    SUBCASE("omitted and explicit legacy preserve the count profile") {
        for (const bool explicitSelection : {false, true}) {
            if (explicitSelection)
                options.resourcePolicy = q::api::PublisherLegacyCountPolicy{};

            options.pendingQuotes = 2;
            auto endpoint = q::api::PublisherEndpoint::create(*runtime, options);
            REQUIRE(endpoint);
            const auto effective = (*endpoint)->getResourcePolicy();
            CHECK(std::holds_alternative<q::api::PublisherLegacyCountPolicy>(effective.selection));
            CHECK(effective.inputByteCapacity == options.recordLimits.pendingBytes);
            (*endpoint)->closeAndAwaitTermination();
        }
    }

    SUBCASE("byte capacity has no legacy aggregate ceiling and the effective snapshot is detached") {
        options.resourcePolicy = q::api::PublisherByteResourcePolicy{512};
        options.recordLimits.pendingBytes = q::api::PublisherRecordLimits::MAX_PENDING_BYTES + 1;
        auto endpoint = q::api::PublisherEndpoint::create(*runtime, options);
        REQUIRE(endpoint);
        const auto effective = (*endpoint)->getResourcePolicy();
        REQUIRE(std::holds_alternative<q::api::PublisherByteResourcePolicy>(effective.selection));
        CHECK(std::get<q::api::PublisherByteResourcePolicy>(effective.selection).sourceWorkBytes == 512);
        CHECK(effective.inputByteCapacity == options.recordLimits.pendingBytes);
        (*endpoint)->closeAndAwaitTermination();
        endpoint->reset();
        CHECK(std::get<q::api::PublisherByteResourcePolicy>(effective.selection).sourceWorkBytes == 512);
    }

    SUBCASE("invalid byte selections are rejected rather than silently ignored") {
        options.resourcePolicy = q::api::PublisherByteResourcePolicy{512};
        std::string_view expectedStage;

        SUBCASE("zero work") {
            options.resourcePolicy = q::api::PublisherByteResourcePolicy{0};
            expectedStage = "publisher-resource-source-work-bytes";
        }
        SUBCASE("conflicting row quota") {
            options.pendingQuotes = 2;
            expectedStage = "publisher-resource-pending-quotes";
        }
        SUBCASE("conflicting batch setting") {
            options.streamBatchRecords = 2;
            expectedStage = "publisher-resource-stream-batch-records";
        }
        SUBCASE("missing wire profile") {
            options.streamBytes.reset();
            expectedStage = "publisher-resource-profile";
        }
        SUBCASE("remote profile remains unmigrated") {
            options.source = q::api::PublisherSourceOptions{"127.0.0.1", 1, 20ms};
            expectedStage = "publisher-resource-profile";
        }

        const auto endpoint = q::api::PublisherEndpoint::create(*runtime, options);
        REQUIRE_FALSE(endpoint);
        CHECK(endpoint.error().code == q::api::ErrorCode::INVALID_ARGUMENT);
        CHECK(endpoint.error().stage == expectedStage);
    }

    SUBCASE("unrepresentable total byte accounting is rejected") {
        options.resourcePolicy = q::api::PublisherByteResourcePolicy{512};
        options.recordLimits.pendingBytes = std::numeric_limits<std::size_t>::max();
        const auto endpoint = q::api::PublisherEndpoint::create(*runtime, options);
        REQUIRE_FALSE(endpoint);
        CHECK(endpoint.error().code == q::api::ErrorCode::RESOURCE_LIMIT);
    }
}

TEST_CASE("byte INPUT admission distinguishes exact capacity and allocation-free occupied retries") {
    auto catalog = schema();
    const auto context = catalog.recordContext(0);
    std::array fields{q::core::FieldValueView{q::core::SerialFieldType::COMPACT_INT, 42, {}, {}}};
    constexpr std::size_t ROWS = 32;
    std::array<d::RecordBlockInput, ROWS> input;
    std::array<q::api::PublisherStreamRecordView, ROWS> rows;

    for (std::size_t row = 0; row < ROWS; ++row) {
        input[row] = {context, u"IBM", fields, {}};
        rows[row] = {context, u"IBM", fields};
    }

    d::RecordByteBudget physical(1024 * 1024);
    auto copy = catalog;
    auto binding = d::RecordBlockBinding::create(std::move(copy), {}, physical);
    REQUIRE(binding);
    const auto measured = d::SharedRecordBlock::measure(**binding, input);
    REQUIRE(measured);
    const auto nodeBytes =
        d::recordControlBytes<p::Publication>(d::RecordByteReservation{}, d::RecordByteReservation{},
                                              std::shared_ptr<const d::BoundRecordBatch>{}, std::size_t{});
    q::api::PublisherOptions options;
    const std::vector<std::vector<std::u16string>> names{{u"Value"}};
    options.catalog.emplace(catalog, names);
    options.streamBytes.emplace(128, 1024);
    options.recordLimits.rowBytes = 1024;
    options.recordLimits.pendingBytes = (*binding)->retainedCapacityBytes() + measured->backingAllocationBytes +
                                        measured->controlAllocationBytes + nodeBytes;
    options.resourcePolicy = q::api::PublisherByteResourcePolicy{256};
    auto runtime = q::transport::RuntimeBootstrap::create();
    REQUIRE(runtime);

    SUBCASE("one byte below the complete publication is permanently impossible") {
        --options.recordLimits.pendingBytes;
        auto endpoint = q::api::PublisherEndpoint::create(*runtime, options);
        REQUIRE(endpoint);
        const auto result = (*endpoint)->getPublisher().publishStreamRecords(rows);
        REQUIRE_FALSE(result);
        CHECK(result.error().stage == "publisher-input-capacity");
        CHECK((*endpoint)->getStatistics().pendingPublications == 0);
        (*endpoint)->closeAndAwaitTermination();
    }

    SUBCASE("exact full credit blocks retry before field validation and is restored after consumption") {
        auto endpoint = q::api::PublisherEndpoint::create(*runtime, options);
        REQUIRE(endpoint);
        const auto publisher = (*endpoint)->getPublisher();
        AllocationGate gate;
        std::expected<void, q::api::Diagnostic> prepared;
        std::jthread producer([&] {
            allocationGate = &gate;
            prepared = publisher.publishStreamRecords(rows);
        });
        const auto deadline = std::chrono::steady_clock::now() + 3s;

        while (!gate.entered.load(std::memory_order_acquire) && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::yield();
        }

        const bool entered = gate.entered.load(std::memory_order_acquire);
        const auto pending = (*endpoint)->getStatistics().pendingPublications;
        std::array changedFields{q::core::FieldValueView{q::core::SerialFieldType::LONG, 99, {}, {}}};
        const std::array retry{q::api::PublisherStreamRecordView{context, u"IBM", changedFields}};
        std::expected<void, q::api::Diagnostic> occupied;
        std::size_t retryAllocations = 0;

        {
            AllocationScope fault(0);
            occupied = publisher.publishStreamRecords(retry);
            retryAllocations = allocationCount;
        }

        gate.release.store(true, std::memory_order_release);
        producer.join();
        CHECK(entered);
        CHECK(pending == 0);
        REQUIRE_FALSE(occupied);
        CHECK(occupied.error().stage == "publisher-input-bytes");
        CHECK(retryAllocations == 0);
        REQUIRE(prepared);

        for (;;) {
            const auto validated = publisher.publishStreamRecords(retry);
            REQUIRE_FALSE(validated);

            if (validated.error().stage != "publisher-input-bytes") {
                CHECK(validated.error().stage == "publisher-record-shape");
                break;
            }

            REQUIRE(std::chrono::steady_clock::now() < deadline);
            std::this_thread::yield();
        }

        changedFields[0].type = q::core::SerialFieldType::COMPACT_INT;
        REQUIRE(publisher.publishStreamRecords(retry));
        (*endpoint)->closeAndAwaitTermination();
        CHECK((*endpoint)->getStatistics().pendingPublications == 0);
        const auto closed = publisher.publishStreamRecords(retry);
        REQUIRE_FALSE(closed);
        CHECK(closed.error().code == q::api::ErrorCode::CLOSED);
    }
}

TEST_CASE("synthetic HISTORY removal remains permanently oversized while byte INPUT is occupied") {
    using Type = q::core::SerialFieldType;
    q::core::LocalRecord narrow{0, u"Narrow", false, {{std::to_underlying(Type::COMPACT_INT)}}, {{u"Value", 0}}};
    q::core::LocalRecord wide{1, u"IndexedWide", true, {}, {}};
    constexpr std::size_t FIELDS = 64;
    std::array<q::core::FieldValueView, FIELDS> defaults;

    for (std::size_t field = 0; field < FIELDS; ++field) {
        const auto type = field == 0 ? Type::LONG : Type::COMPACT_INT;
        wide.fields.push_back({std::to_underlying(type)});
        wide.lookups.push_back({std::u16string(u"Field") + static_cast<char16_t>(u'A' + field), field});
        defaults[field] = {type, 0, {}, {}};
    }

    wide.indexedTimeLayout = q::core::IndexedTimeSingleInt64{0};
    const std::array declarations{std::move(narrow), std::move(wide)};
    auto created =
        q::core::LocalSchema::create(declarations, {2, 65, 65, 64, 2048}, q::core::LocalProfile::BINARY_FIELDS_V1);
    REQUIRE(created);
    const auto catalog = std::move(*created);
    const std::array fields{q::core::FieldValueView{Type::COMPACT_INT, 42, {}, {}}};
    const std::array input{d::RecordBlockInput{catalog.recordContext(0), u"IBM", fields, {}},
                           d::RecordBlockInput{catalog.recordContext(0), u"IBM", fields, {}},
                           d::RecordBlockInput{catalog.recordContext(0), u"IBM", fields, {}},
                           d::RecordBlockInput{catalog.recordContext(0), u"IBM", fields, {}}};
    std::array<q::api::PublisherStreamRecordView, input.size()> rows;

    for (std::size_t row = 0; row < rows.size(); ++row)
        rows[row] = {input[row].context, input[row].symbol, fields};

    d::RecordByteBudget physical(1024 * 1024);
    auto copy = catalog;
    auto binding = d::RecordBlockBinding::create(std::move(copy), {}, physical);
    REQUIRE(binding);
    const auto measured = d::SharedRecordBlock::measure(**binding, input);
    REQUIRE(measured);
    const auto nodeBytes =
        d::recordControlBytes<p::Publication>(d::RecordByteReservation{}, d::RecordByteReservation{},
                                              std::shared_ptr<const d::BoundRecordBatch>{}, std::size_t{});
    q::api::PublisherOptions options;
    std::vector<std::vector<std::u16string>> names;

    for (const auto &record : catalog.records()) {
        auto &recordNames = names.emplace_back();

        for (const auto &lookup : record.lookups)
            recordNames.push_back(lookup.name);
    }

    options.catalog.emplace(catalog, names);
    options.streamBytes.emplace(128, 1024);
    options.recordLimits.rowBytes = sizeof(q::core::FieldValueView) + 3 * sizeof(char16_t);
    options.recordLimits.pendingBytes = (*binding)->retainedCapacityBytes() + measured->backingAllocationBytes +
                                        measured->controlAllocationBytes + nodeBytes;
    options.resourcePolicy = q::api::PublisherByteResourcePolicy{512};
    d::RecordBlockMetadata metadata;
    metadata.flags = q::events::indexed_event_flags::REMOVE_EVENT;
    metadata.removalTime = -7;
    const std::array removal{d::RecordBlockInput{catalog.recordContext(1), u"IBM", defaults, metadata}};
    const auto removalBytes = d::SharedRecordBlock::measure(**binding, removal);
    REQUIRE(removalBytes);
    REQUIRE(removalBytes->backingAllocationBytes + removalBytes->controlAllocationBytes >
            measured->backingAllocationBytes + measured->controlAllocationBytes);
    auto runtime = q::transport::RuntimeBootstrap::create();
    REQUIRE(runtime);
    auto endpoint = q::api::PublisherEndpoint::create(*runtime, options);
    REQUIRE(endpoint);
    const auto publisher = (*endpoint)->getPublisher();
    const auto attempt = [&] {
        return publisher.publishRecord(q::core::SubscriptionFamily::HISTORY, catalog.recordContext(1), u"IBM", {},
                                       {q::events::indexed_event_flags::REMOVE_EVENT, -7});
    };
    const auto empty = attempt();
    REQUIRE_FALSE(empty);
    CHECK(empty.error().stage == "publisher-input-capacity");
    AllocationGate gate;
    std::expected<void, q::api::Diagnostic> prepared;
    std::jthread producer([&] {
        allocationGate = &gate;
        prepared = publisher.publishStreamRecords(rows);
    });
    const auto deadline = std::chrono::steady_clock::now() + 3s;

    while (!gate.entered.load(std::memory_order_acquire) && std::chrono::steady_clock::now() < deadline)
        std::this_thread::yield();

    const bool entered = gate.entered.load(std::memory_order_acquire);
    const auto occupied = attempt();
    gate.release.store(true, std::memory_order_release);
    producer.join();
    CHECK(entered);
    REQUIRE(prepared);
    REQUIRE_FALSE(occupied);
    CHECK(occupied.error().stage == "publisher-input-capacity");
    (*endpoint)->closeAndAwaitTermination();
    CHECK((*endpoint)->getStatistics().pendingPublications == 0);
}

TEST_CASE("blocked detached STREAM head prevents later ready contracts from making the worker runnable") {
    auto catalog = schema();
    const auto context = catalog.recordContext(0);
    d::RecordByteBudget physical(1024 * 1024);
    auto bound = d::RecordBlockBinding::create(std::move(catalog), {}, physical);
    REQUIRE(bound);
    const std::array fields{q::core::FieldValueView{q::core::SerialFieldType::COMPACT_INT, 42, {}, {}}};
    const std::array rows{d::RecordBlockInput{context, u"IBM", fields, {}},
                          d::RecordBlockInput{context, u"IBM", fields, {}}};
    auto stream = d::SharedRecordBlock::copy(*bound, rows, physical);
    auto later = d::SharedRecordBlock::copy(*bound, std::span(rows).first(1), physical);
    REQUIRE(stream);
    REQUIRE(later);
    constexpr std::size_t STREAM = 1;
    std::size_t trailing = 0;
    SUBCASE("ready TICKER behind STREAM") {
    }
    SUBCASE("ready HISTORY behind STREAM") {
        trailing = 2;
    }
    p::PublicationQueue mailbox;
    mailbox.commit(
        std::make_shared<p::Publication>(d::RecordByteReservation{}, d::RecordByteReservation{}, *stream, STREAM));
    p::PublicationCursor cursor;
    cursor.publication = mailbox.detach();
    mailbox.commit(
        std::make_shared<p::Publication>(d::RecordByteReservation{}, d::RecordByteReservation{}, *later, trailing));
    std::array credits{true, false, true};
    const auto ready = [&](std::size_t family) {
        return credits[family];
    };
    REQUIRE(mailbox.ready());
    CHECK(mailbox.firstFamily() == trailing);
    CHECK_FALSE(p::runnablePublicationHead(cursor, mailbox, ready));
    cursor.staged(1);
    cursor.collected();
    REQUIRE(cursor.publication);
    CHECK_FALSE(p::runnablePublicationHead(cursor, mailbox, ready));
    credits[STREAM] = true;
    CHECK(p::runnablePublicationHead(cursor, mailbox, ready));
    credits[STREAM] = false;
    cursor.staged(1);
    cursor.collected();
    CHECK_FALSE(cursor.publication);
    CHECK(p::runnablePublicationHead(cursor, mailbox, ready));
    cursor.publication = mailbox.detach();
    CHECK(p::runnablePublicationHead(cursor, mailbox, ready));
}

TEST_CASE("whole singleton selection retains its original owner without allocation while a partial block is copied") {
    auto catalog = schema();
    const auto context = catalog.recordContext(0);
    d::RecordByteBudget physical(1024 * 1024);
    auto bound = d::RecordBlockBinding::create(std::move(catalog), {}, physical);
    REQUIRE(bound);
    const std::u16string symbol(256, u'W');
    const std::array fields{q::core::FieldValueView{q::core::SerialFieldType::COMPACT_INT, 42, {}, {}}};
    const std::array rows{d::RecordBlockInput{context, symbol, fields, {}},
                          d::RecordBlockInput{context, symbol, fields, {}},
                          d::RecordBlockInput{context, symbol, fields, {}}};
    auto single = d::SharedRecordBlock::copy(*bound, std::span(rows).first(1), physical,
                                             d::RecordPayloadResidency::SEPARATE_BINDING);
    auto multiple = d::SharedRecordBlock::copy(*bound, rows, physical, d::RecordPayloadResidency::SEPARATE_BINDING);
    REQUIRE(single);
    REQUIRE(multiple);
    REQUIRE((*single)->rows[0].residentBytes() > 1); // A valid row can exceed a configured soft window.
    const auto before = physical.usedBytes();
    std::expected<std::shared_ptr<const d::BoundRecordBatch>, d::RecordBlockError> selected;
    {
        AllocationScope noAllocation(0);
        selected = p::selectPublicationRange(*single, 0, 1, physical);
    }
    REQUIRE(selected);
    CHECK(selected->get() == single->get());
    CHECK((*selected)->rows[0].fields().data() == (*single)->rows[0].fields().data());
    CHECK(physical.usedBytes() == before);
    {
        AllocationScope noAllocation(0);
        selected = p::selectPublicationRange(*multiple, 1, 1, physical);
    }
    REQUIRE_FALSE(selected);
    CHECK(selected.error() == d::RecordBlockError::ALLOCATION_FAILURE);
    CHECK(physical.usedBytes() == before);
    selected = p::selectPublicationRange(*multiple, 1, 1, physical);
    REQUIRE(selected);
    CHECK(selected->get() != multiple->get());
    CHECK((*selected)->count == 1);
    CHECK((*selected)->rows[0].residentBytes() < (*multiple)->rows[0].residentBytes());
    CHECK((*selected)->rows[0].fields()[0].raw == 42);
}

TEST_CASE("row admission distinguishes a request larger than its quota from temporarily reserved rows") {
    bool catalogMode = false;
    SUBCASE("typed source") {
    }
    SUBCASE("catalog source") {
        catalogMode = true;
    }
    auto catalog = schema();
    const auto context = catalog.recordContext(0);
    const std::vector<std::vector<std::u16string>> names{{u"Value"}};
    const std::array fields{q::core::FieldValueView{q::core::SerialFieldType::COMPACT_INT, 42, {}, {}}};
    const q::api::PublisherStreamRecordView row{context, u"IBM", fields};
    const std::array records{row, row, row};
    const std::array events{sale(), sale(), sale()};
    q::api::PublisherOptions options;

    if (catalogMode) {
        options.catalog.emplace(catalog, names);
    } else {
        options.mixed = true;
    }

    options.pendingQuotes = 2;
    options.streamBytes.emplace(512, 1024);
    auto runtime = q::transport::RuntimeBootstrap::create();
    REQUIRE(runtime);
    auto endpoint = q::api::PublisherEndpoint::create(*runtime, options);
    REQUIRE(endpoint);
    const auto publisher = (*endpoint)->getPublisher();
    const auto attempt = [&](std::size_t count) {
        if (catalogMode) {
            return publisher.publishStreamRecords(std::span(records).first(count));
        }

        return publisher.publish(std::span(events).first(count));
    };
    const auto oversized = attempt(3);
    REQUIRE_FALSE(oversized);
    CHECK(oversized.error().code == q::api::ErrorCode::RESOURCE_LIMIT);
    CHECK(oversized.error().stage == "publisher-publication-capacity");
    AllocationGate gate;
    std::expected<void, q::api::Diagnostic> first;
    std::jthread producer([&] {
        allocationGate = &gate;
        first = attempt(1);
    });
    const auto deadline = std::chrono::steady_clock::now() + 3s;

    while (!gate.entered.load(std::memory_order_acquire) && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::yield();
    }

    const bool entered = gate.entered.load(std::memory_order_acquire);
    const auto occupied = attempt(2);
    auto invalidRecords = records;
    invalidRecords[1].fields = {};
    auto invalidEvents = events;
    invalidEvents[1].symbol.clear();
    const auto invalidAttempt = [&] {
        if (catalogMode) {
            return publisher.publishStreamRecords(std::span(invalidRecords).first(2));
        }

        return publisher.publish(std::span(invalidEvents).first(2));
    };
    const auto blockedInvalid = invalidAttempt();
    gate.release.store(true, std::memory_order_release);
    producer.join();
    CHECK(entered);
    REQUIRE(first);
    REQUIRE_FALSE(blockedInvalid);
    CHECK(blockedInvalid.error().stage == (catalogMode ? "publisher-pending-records" : "publisher-pending-quotes"));
    REQUIRE_FALSE(occupied);
    CHECK(occupied.error().code == q::api::ErrorCode::RESOURCE_LIMIT);
    CHECK(occupied.error().stage == (catalogMode ? "publisher-pending-records" : "publisher-pending-quotes"));

    while ((*endpoint)->getStatistics().families[1].ingressRecords.value != 1 &&
           std::chrono::steady_clock::now() < deadline) {
        std::this_thread::yield();
    }

    CHECK((*endpoint)->getStatistics().families[1].ingressRecords.value == 1);
    auto unblockedInvalid = invalidAttempt();

    while (!unblockedInvalid && unblockedInvalid.error().code == q::api::ErrorCode::RESOURCE_LIMIT &&
           std::chrono::steady_clock::now() < deadline) {
        std::this_thread::yield();
        unblockedInvalid = invalidAttempt();
    }

    REQUIRE_FALSE(unblockedInvalid);
    CHECK(unblockedInvalid.error().code == q::api::ErrorCode::INVALID_ARGUMENT);
    CHECK(unblockedInvalid.error().stage == (catalogMode ? "publisher-record-shape" : "publisher-sale-shape"));
    CHECK((*endpoint)->getStatistics().families[1].ingressRecords.value == 1);
    (*endpoint)->closeAndAwaitTermination();
    CHECK((*endpoint)->getStatistics().pendingPublications == 0);
}

TEST_CASE("remote publisher ignores local publication byte limits including SIZE_MAX") {
    auto runtime = q::transport::RuntimeBootstrap::create();
    REQUIRE(runtime);
    q::api::PublisherOptions options;
    options.source.emplace("127.0.0.1", 1, 1s);
    options.recordLimits.rowBytes = std::numeric_limits<std::size_t>::max();
    options.recordLimits.pendingBytes = std::numeric_limits<std::size_t>::max();
    auto endpoint = q::api::PublisherEndpoint::create(*runtime, options);
    INFO((endpoint ? std::string_view{} : endpoint.error().stage));
    REQUIRE(endpoint);
    const auto refused = (*endpoint)->getPublisher().publish(q::events::Quote{});
    REQUIRE_FALSE(refused);
    CHECK(refused.error().stage == "publisher-remote-source");
    (*endpoint)->closeAndAwaitTermination();
    CHECK((*endpoint)->getDiagnostic().code == q::api::ErrorCode::NONE);
}

TEST_CASE("one collector selection spans whole publications while a partial final block retains full INPUT credit") {
    auto catalog = schema();
    const auto context = catalog.recordContext(0);
    d::RecordByteBudget physical(1024 * 1024);
    auto bound = d::RecordBlockBinding::create(std::move(catalog), {}, physical);
    REQUIRE(bound);
    const std::array fields{q::core::FieldValueView{q::core::SerialFieldType::COMPACT_INT, 42, {}, {}}};
    const std::array rows{
        d::RecordBlockInput{context, u"IBM", fields, {}}, d::RecordBlockInput{context, u"IBM", fields, {}},
        d::RecordBlockInput{context, u"IBM", fields, {}}, d::RecordBlockInput{context, u"IBM", fields, {}}};
    std::array<std::shared_ptr<const d::BoundRecordBatch>, 4> blocks;
    const std::array<std::size_t, 4> rowCounts{3, 2, 4, 1};
    std::array<std::size_t, 4> charges{};
    const auto nodeBytes =
        d::recordControlBytes<p::Publication>(d::RecordByteReservation{}, d::RecordByteReservation{},
                                              std::shared_ptr<const d::BoundRecordBatch>{}, std::size_t{});
    std::size_t total = 0;

    for (std::size_t i = 0; i < blocks.size(); ++i) {
        auto copied = d::SharedRecordBlock::copy(*bound, std::span(rows).first(rowCounts[i]), physical);
        REQUIRE(copied);
        blocks[i] = std::move(*copied);
        charges[i] =
            nodeBytes + blocks[i]->accounting.backingAllocationBytes + blocks[i]->accounting.controlAllocationBytes;
        total += charges[i];
    }

    d::RecordByteBudget input(total);
    d::RecordByteBudget count(10);
    p::PublicationQueue mailbox;
    auto cursorOwner = std::make_unique<p::PublicationCursor>();
    auto &cursor = *cursorOwner;

    for (std::size_t i = 0; i < blocks.size(); ++i) {
        mailbox.commit(std::allocate_shared<p::Publication>(
            d::RecordBlockAllocator<p::Publication>{physical.state()},
            d::RecordByteReservation(input.state(), charges[i]), d::RecordByteReservation(count.state(), rowCounts[i]),
            blocks[i], i + 1 == blocks.size() ? std::size_t{0} : std::size_t{1}));

        if (i == 0) {
            cursor.publication = mailbox.detach();
        }
    }

    {
        const auto select = [](const p::Publication &publication, std::size_t first, std::size_t maximum, std::size_t) {
            return std::min(maximum, publication.block->count - first);
        };
        const auto append = [&](p::Publication &tail) {
            tail.next = mailbox.detach();
        };
        // Exercise the same ready-FIFO traversal called by prepareLocal, including a fresh mailbox detachment.
        const auto familyRows = p::selectReadyPublicationRows(cursor, 10, select, append);
        CHECK(familyRows == 9); // A ready TICKER cannot join the STREAM source event.
        CHECK_FALSE(mailbox.ready());
        const auto selected = p::selectReadyPublicationRows(cursor, 6, select, append);
        REQUIRE(selected == 6);
        cursor.staged(selected); // Two whole calls, then one row from the next four-row call.
        CHECK(input.usedBytes() == total);
        CHECK(count.usedBytes() == 10);
        SUBCASE("collector consumes the composed selection") {
            cursor.collected();
            REQUIRE(cursor.publication);
            CHECK(cursor.publication->block.get() == blocks[2].get());
            CHECK(cursor.row == 1);
            CHECK(input.usedBytes() == charges[2] + charges[3]);
            CHECK(count.usedBytes() == 5); // The four-row publication remains charged in full.
            cursor.staged(3);
            CHECK(input.usedBytes() == charges[2] + charges[3]);
            cursor.collected();
            REQUIRE(cursor.publication);
            CHECK(cursor.publication->family == 0); // The later TICKER keeps FIFO position.
            CHECK(input.usedBytes() == charges[3]);
            CHECK(count.usedBytes() == 1);
            cursor.staged(1);
            cursor.collected();
            CHECK_FALSE(cursor.publication);
        }
        SUBCASE("definite discard returns the complete staged cohort") {
            CHECK(input.usedBytes() == total);
        }
    }
    cursorOwner.reset();
    CHECK(input.usedBytes() == 0);
    CHECK(count.usedBytes() == 0);
    CHECK(physical.usedBytes() > 0); // Separate immutable owners still retain their physical storage.
}

TEST_CASE("byte oversize stays permanent when a valid bulk call also meets temporarily occupied row quota") {
    auto runtime = q::transport::RuntimeBootstrap::create();
    REQUIRE(runtime);
    auto catalog = schema();
    const auto context = catalog.recordContext(0);
    const std::vector<std::vector<std::u16string>> names{{u"Value"}};
    const std::array fields{q::core::FieldValueView{q::core::SerialFieldType::COMPACT_INT, 42, {}, {}}};
    const q::api::PublisherStreamRecordView row{context, u"IBM", fields};
    const std::array records{row, row};
    const std::array events{sale(), sale()};

    for (const bool catalogMode : {false, true}) {
        INFO("catalog mode ", catalogMode);
        q::api::PublisherOptions options;

        if (catalogMode) {
            options.catalog.emplace(catalog, names);
        } else {
            options.mixed = true;
        }

        options.pendingQuotes = 2;
        options.streamBytes.emplace(512, 1024);
        const auto attempt = [&](const q::api::Publisher &publisher, std::size_t count) {
            if (catalogMode) {
                return publisher.publishStreamRecords(std::span(records).first(count));
            }

            return publisher.publish(std::span(events).first(count));
        };
        // Find the public two-row admission boundary without rebuilding the private typed schema in the test.
        const auto fitsEmpty = [&](std::size_t bytes) {
            options.recordLimits.pendingBytes = bytes;
            auto endpoint = q::api::PublisherEndpoint::create(*runtime, options);

            if (!endpoint) {
                CHECK((endpoint.error().stage == "publisher-publication-capacity" ||
                       endpoint.error().stage == "publisher-record-limits"));

                return false;
            }

            const auto result = attempt((*endpoint)->getPublisher(), 2);
            (*endpoint)->closeAndAwaitTermination();

            if (!result) {
                CHECK(result.error().stage == "publisher-publication-capacity");
            }

            return result.has_value();
        };
        std::size_t low = 1;
        auto high = options.recordLimits.pendingBytes;
        REQUIRE(fitsEmpty(high));

        while (low < high) {
            const auto middle = low + (high - low) / 2;

            if (fitsEmpty(middle)) {
                high = middle;
            } else {
                low = middle + 1;
            }
        }

        const auto exactTwoRowBytes = low;

        for (const std::size_t deficit : {std::size_t{0}, std::size_t{1}}) {
            INFO("bytes below exact boundary ", deficit);
            options.recordLimits.pendingBytes = exactTwoRowBytes - deficit;
            auto endpoint = q::api::PublisherEndpoint::create(*runtime, options);
            REQUIRE(endpoint);
            const auto publisher = (*endpoint)->getPublisher();
            AllocationGate gate;
            std::expected<void, q::api::Diagnostic> first;
            std::jthread producer([&] {
                allocationGate = &gate;
                first = attempt(publisher, 1);
            });
            const auto deadline = std::chrono::steady_clock::now() + 3s;

            while (!gate.entered.load(std::memory_order_acquire) && std::chrono::steady_clock::now() < deadline) {
                std::this_thread::yield();
            }

            const bool entered = gate.entered.load(std::memory_order_acquire);
            const auto simultaneous = attempt(publisher, 2);
            gate.release.store(true, std::memory_order_release);
            producer.join();
            CHECK(entered);
            REQUIRE(first);
            REQUIRE_FALSE(simultaneous);
            CHECK(simultaneous.error().code == q::api::ErrorCode::RESOURCE_LIMIT);
            CHECK(simultaneous.error().stage == (deficit       ? "publisher-publication-capacity"
                                                 : catalogMode ? "publisher-pending-records"
                                                               : "publisher-pending-quotes"));

            while ((*endpoint)->getStatistics().families[1].ingressRecords.value != 1 &&
                   std::chrono::steady_clock::now() < deadline) {
                std::this_thread::yield();
            }

            CHECK((*endpoint)->getStatistics().families[1].ingressRecords.value == 1);
            (*endpoint)->closeAndAwaitTermination();
            CHECK((*endpoint)->getStatistics().pendingPublications == 0);
        }
    }
}

TEST_CASE("publisher complete delivery masks charge exact bytes and refund failed registration") {
    constexpr std::size_t ROWS = 32769;
    const auto requested = p::Delivery::allocationBytes(ROWS);
    const auto backing = 2 * p::DeliveryMask::backingBytes(ROWS);
    REQUIRE(backing > 0);
    MESSAGE("deliveryAllocationBytes=", requested, ", bothMaskBackingBytes=", backing);
    d::RecordByteBudget budget(requested);
    auto created = p::Delivery::create(ROWS, budget.state());
    REQUIRE(created);
    CHECK(budget.usedBytes() == requested);
    CHECK((*created)->suppressed.capacity() >= ROWS);
    CHECK((*created)->candidateRevocations.capacity() >= ROWS);
    std::weak_ptr<p::Delivery> weak = *created;
    std::size_t allocations = 0;
    {
        AllocationScope scope(0);
        (*created)->candidateRevocations.set(ROWS - 1);
        (*created)->suppressed |= (*created)->candidateRevocations;
        (*created)->candidateRevocations.reset();
        allocations = allocationCount;
    }
    CHECK(allocations == 0);
    CHECK((*created)->suppressed[ROWS - 1]);
    CHECK_FALSE((*created)->candidateRevocations.any());
    (*created)->clear();
    CHECK_FALSE((*created)->suppressed.any());
    CHECK(budget.usedBytes() == requested);
    created->reset();
    CHECK(weak.expired());
    CHECK(budget.usedBytes() == requested - backing); // Weak control lifetime remains paid.
    weak.reset();
    CHECK(budget.usedBytes() == 0);

    d::RecordByteBudget undersized(requested - 1);
    const auto permanent = p::Delivery::create(ROWS, undersized.state());
    REQUIRE_FALSE(permanent);
    CHECK(permanent.error() == d::RecordBlockError::CAPACITY_EXCEEDED);
    CHECK(undersized.usedBytes() == 0);
    {
        d::RecordByteReservation occupied(budget.state(), 1);
        const auto temporary = p::Delivery::create(ROWS, budget.state());
        REQUIRE_FALSE(temporary);
        CHECK(temporary.error() == d::RecordBlockError::WOULD_BLOCK);
        CHECK(budget.usedBytes() == 1);
    }
    CHECK(budget.usedBytes() == 0);

    for (std::size_t failAfter = 0; failAfter < 3; ++failAfter) {
        std::expected<std::shared_ptr<p::Delivery>, d::RecordBlockError> failed;
        {
            AllocationScope scope(failAfter);
            failed = p::Delivery::create(ROWS, budget.state());
        }
        REQUIRE_FALSE(failed);
        CHECK(failed.error() == d::RecordBlockError::ALLOCATION_FAILURE);
        CHECK(budget.usedBytes() == 0);
        auto retry = p::Delivery::create(ROWS, budget.state());
        REQUIRE(retry);
        CHECK(budget.usedBytes() == requested);
    }

    CHECK(budget.usedBytes() == 0);
}

TEST_CASE("publisher reports its separately paid derived delivery mask capacity") {
    auto bootstrap = q::transport::RuntimeBootstrap::create();
    REQUIRE(bootstrap);
    q::api::PublisherOptions options;
    options.mixed = true;
    options.streamBytes.emplace();
    options.resourcePolicy = q::api::PublisherByteResourcePolicy{512};
    auto endpoint = q::api::PublisherEndpoint::create(*bootstrap, options);
    REQUIRE(endpoint);
    const auto policy = (*endpoint)->getResourcePolicy();
    REQUIRE(policy.stream);
    const auto rows = policy.stream->peerRecordBytes / sizeof(q::mux::detail::PublisherStreamRow);
    CHECK(policy.stream->peerDeliveryMetadataBytes == p::Delivery::allocationBytes(rows));
    CHECK(policy.stream->peerDeliveryMetadataBytes > 0);
    (*endpoint)->closeAndAwaitTermination();
    CHECK((*endpoint)->getDiagnostic().code == q::api::ErrorCode::NONE);
}
