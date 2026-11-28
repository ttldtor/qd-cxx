// Copyright (c) 2026 ttldtor.
// SPDX-License-Identifier: BSL-1.0
#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include "../../src/client/subscription_receiver_observation.hpp"
#include "../../src/core/delivery_statistics.hpp"
#include "../../src/events/owned_event_fields.hpp"
#include "../../src/mux/queue_schedule.hpp"
#include "qd/client/subscription_receiver.hpp"
#include "qd/encoding/char_array.hpp"
#include "qd/encoding/compact.hpp"
#include "qd/encoding/utf_char.hpp"
#include "qd/encoding/utf_string.hpp"
#include "qd/protocol/live_session.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <doctest/doctest.h>
#include <functional>
#include <initializer_list>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

namespace {
namespace c = org::ttldtor::qdcxx::core;
namespace e = org::ttldtor::qdcxx::encoding;
namespace q = org::ttldtor::qdcxx::events;
namespace p = org::ttldtor::qdcxx::protocol;
namespace m = org::ttldtor::qdcxx::mux;
namespace a = org::ttldtor::qdcxx::client;
constexpr c::SchemaLimits SCHEMA_LIMITS{8, 64, 128, 128, 8192}; ///< Finite fixture schema capacities.
constexpr q::MappingLimits MAPPING_LIMITS{64, 128, 32, 64, 128, 128, 8192, 100000}; ///< Per-route preparation bounds.
constexpr std::int32_t FIRST_SENDER = 41;  ///< Sparse directional identity, independent of local record IDs.
constexpr std::int32_t SNAPSHOT_BEGIN = 4; ///< Existing binary HISTORY source flag.
constexpr std::int32_t SNAPSHOT_END = 8;   ///< Existing binary HISTORY source flag.

static_assert(!std::is_copy_constructible_v<a::SubscriptionBatch>);
static_assert(!std::is_move_constructible_v<a::SubscriptionBatch>);

/** Supply one finite independent native parsing turn.
 * @return Actual LiveSession admission credits.
 */
p::LiveWork liveTurn() {
    return {10000, 10000000, 10000000, 10000000};
}

/** Supply generous finite queue work without hiding any automatic retry replenishment.
 * @return One independent caller-selected owner turn.
 */
m::QueueWork turn() {
    return {100000,
            1000000000,
            1000000000,
            1000000000,
            1000000000,
            10000,
            10000,
            {100000, 1000000000, 1000000000, 1000000000},
            {100000, 1000000000, 1000000000},
            {100000, 1000000000, 1000000000, 1000000000},
            {100000, 1000000000, 1000000000, 1000000000},
            {100000, 1000000000, 1000000000, 1000000000}};
}

/** Supply explicit producer-local command copy credits.
 * @return One bounded submission turn.
 */
m::QueueSubmitWork submitTurn() {
    return {10000, 1000000, 1000000, 1000000};
}

/** Supply bounded event projection credits chosen by the application callback.
 * @return One callback's caller-owned allowance.
 */
a::ReceiverProjectionWork projectionTurn() {
    return {100000, 100000, 1000000};
}

/** Reserve complete existing per-registration queue resources.
 * @return Logical maxima for small immutable batches and source payloads.
 */
m::ClientLimits clientLimits() {
    return {32, 512 * 1024, 8, 128 * 1024, 4, 128, 128, 1024, 4096, 8192, 4, 8, 64, 4096};
}

/** Describe three different real event/custom shapes, optionally with explicit indexed identities.
 * @param indexed Whether every record has the explicit first-LONG time layout for HISTORY.
 * @return Fresh independent schema origin; Quote/Profile use their real required lookup names.
 */
c::LocalSchema schema(bool indexed = false) {
    std::vector<c::LocalRecord> records{
        {0,
         u"ConfiguredQuote",
         indexed,
         {{104}, {8}, {8}, {8}, {8}, {10}, {233}},
         {{u"Index", 0},
          {u"BidPrice", 1},
          {u"BidSize", 2},
          {u"AskPrice", 3},
          {u"AskSize", 4},
          {u"ExtraText", 5},
          {u"ExtraCustom", 6}}},
        {1,
         u"ConfiguredProfile",
         indexed,
         {{104}, {10}, {10}, {8}, {9}},
         {{u"Index", 0}, {u"Description", 1}, {u"StatusReason", 2}, {u"Flags", 3}, {u"ExtraBytes", 4}}},
        {2,
         u"Custom",
         indexed,
         {{104}, {10}, {9}, {233}},
         {{u"Index", 0}, {u"Units", 1}, {u"Bytes", 2}, {u"Custom", 3}}}};

    if (indexed) {
        for (auto &record : records) {
            record.indexedTimeLayout = c::IndexedTimeSingleInt64{0};
        }
    }

    auto result = c::LocalSchema::create(records, SCHEMA_LIMITS, c::LocalProfile::BINARY_FIELDS_V1);
    REQUIRE(result);

    return std::move(*result);
}

/** Supply complete source values, including payloads absent from typed event projections.
 * @param localId Exact local record selection.
 * @param index Raw signed index, not event milliseconds.
 * @return Independently owned fields matching the fixture record.
 */
std::vector<c::FieldValue> values(std::int32_t localId, std::int64_t index = -777) {
    using T = c::SerialFieldType;

    if (localId == 0) {
        return {{T::LONG, index},
                {T::COMPACT_INT, 12},
                {T::COMPACT_INT, 34},
                {T::COMPACT_INT, 56},
                {T::COMPACT_INT, 78},
                {T::UTF_CHAR_ARRAY, 0, u"extra"},
                {T::CUSTOM_OBJECT, 0, {}, std::vector{std::byte{0}, std::byte{0xff}}}};
    }

    if (localId == 1) {
        return {{T::LONG, index},
                {T::UTF_CHAR_ARRAY, 0, std::u16string{u'D', u'\0', char16_t{0xd800}}},
                {T::UTF_CHAR_ARRAY, 0, u""},
                {T::COMPACT_INT, 0x76},
                {T::BYTE_ARRAY, 0, {}, std::vector<std::byte>{}}};
    }

    return {{T::LONG, index},
            {T::UTF_CHAR_ARRAY, 0},
            {T::BYTE_ARRAY, 0, {}, std::vector<std::byte>{}},
            {T::CUSTOM_OBJECT, 0}};
}

/** Append one canonical compact number through the production codec.
 * @param out Test-owned destination.
 * @param value Signed scalar or bounded length.
 */
void number(std::vector<std::byte> &out, std::int64_t value) {
    std::array<std::byte, 9> encoded{};
    const auto result = e::writeCompactLong(value, encoded);
    REQUIRE(result.status == e::Status::OK);
    out.insert(out.end(), encoded.begin(), encoded.begin() + static_cast<std::ptrdiff_t>(result.written));
}

/** Append exact nullable UTFString data using the production encoder.
 * @param out Test-owned destination.
 * @param value Nullable borrowed UTF-16 units.
 */
void text(std::vector<std::byte> &out, std::optional<std::u16string_view> value) {
    std::array<std::byte, 8192> encoded{};
    const auto result = e::writeUtfString(value, encoded, {8192, 1024});
    REQUIRE(result.status == e::Status::OK);
    out.insert(out.end(), encoded.begin(), encoded.begin() + static_cast<std::ptrdiff_t>(result.written));
}

/** Wrap one native QTP envelope, without any parser reimplementation.
 * @param type Exact message ID.
 * @param payload Complete test-owned message payload.
 * @return Canonical bounded frame bytes.
 */
std::vector<std::byte> frame(std::int32_t type, std::span<const std::byte> payload) {
    std::vector<std::byte> body;
    number(body, type);
    body.insert(body.end(), payload.begin(), payload.end());
    std::vector<std::byte> result;
    number(result, static_cast<std::int64_t>(body.size()));
    result.insert(result.end(), body.begin(), body.end());

    return result;
}

/** Supply the existing bounded plain-session profile, optionally enabling actual FIELD-prefix parsing.
 * @param fieldTime Whether descriptors may carry the real physical FIELD metadata pair.
 * @return Explicit complete admission limits.
 */
p::LiveLimits liveLimits(bool fieldTime) {
    p::LiveLimits result{};
    result.frame = {8192, 8201};
    result.protocol = {128, 64, {8192, 1024}, 16384};
    result.descriptions = {8192, 32, 32, 256, {8192, 1024}, 8192};
    result.context = {{16, 128, 256, 128, 16384}, 32, {512, 1024, 16384}};
    result.data = {8192, 64,   512,   64,    512,   8192, {8192, 128, 128}, {8192, 1024}, 8192, 8192, 8192,
                   8192, 8192, 16384, 16384, 16384, 64};
    result.data.processedRecords = 256;
    result.data.emittedRecords = 256;
    result.data.emittedValues = 2048;
    result.data.ownedFieldTimeRecords = 64;
    result.residentBytes = 4 * 1024 * 1024;
    result.owners = 128;
    result.snapshotBytes = 65536;
    result.scratchBytes = 65536;
    result.eventBytes = 262144;
    result.outputBytes = 8192;
    result.credentials = p::LiveCredentialPolicy::CREDENTIAL_FREE_PLAIN;
    result.fieldTime = fieldTime ? p::FieldTimePolicy::READ : p::FieldTimePolicy::DISABLED;
    result.events = p::DataEventPolicy::BINARY_CATALOG_V1;
    result.historySnapshot = true;

    return result;
}

/** Admit a complete frame through the actual production session parser.
 * @param session Actual live-session owner.
 * @param bytes Borrowed complete native frame.
 * @return Real immutable event owner, never fabricated queue record views.
 */
p::LiveEvent admit(p::LiveSession &session, std::span<const std::byte> bytes) {
    auto work = liveTurn();
    auto result = session.feed(bytes, work);
    INFO("live error=", static_cast<int>(session.diagnostic().error), " stage=", session.diagnostic().stage);
    REQUIRE(result.status == p::LiveStatus::EVENT);
    REQUIRE(result.accepted == bytes.size());
    REQUIRE(result.event);

    return std::move(*result.event);
}

/** Create native binding/session owners from the same immutable schema origin.
 * @param local Validated configured schema.
 * @param fieldTime Whether each incoming description adds the physical FIELD metadata prefix.
 * @return Ready session with actual peer capabilities and all three incoming record descriptions.
 */
p::LiveSession session(const c::LocalSchema &local, bool fieldTime) {
    std::vector<p::OutgoingRecord> declarations;

    for (const auto &record : local.records()) {
        p::OutgoingRecord declaration{FIRST_SENDER + record.id, record.id, record.name, {}};

        for (std::size_t field = 0; field < record.fields.size(); ++field) {
            REQUIRE(field < record.lookups.size());
            declaration.fields.push_back(
                {record.lookups[field].name, record.fields[field].serialTypeId, static_cast<std::int32_t>(field)});
        }

        declarations.push_back(std::move(declaration));
    }

    p::SubscriptionWriterWork writerWork{10000, 1000000, 1000000, 1000000};
    auto writer = p::SubscriptionWriter::create(local, declarations, {{16, 128, 256, 128, 16384}, 16, 128, 128, 16384},
                                                {8192, 8201, 512, 1024, {8192, 1024}, 65536, 65536, 128}, writerWork);
    REQUIRE(writer);
    auto copy = local;
    auto work = liveTurn();
    auto result = p::LiveSession::create(std::move(copy), std::move(*writer), liveLimits(fieldTime), work);
    REQUIRE(result);
    std::vector<std::byte> ready{std::byte{'D'}, std::byte{'X'}, std::byte{'P'}, std::byte{'3'}};
    number(ready, 0);
    number(ready, 3);

    for (const auto &[id, name] :
         std::array{std::pair{15, u"STREAM_DATA"}, std::pair{20, u"HISTORY_DATA"}, std::pair{10, u"TICKER_DATA"}}) {
        number(ready, id);
        text(ready, name);
        number(ready, 0);
    }

    number(ready, 0);
    (void)admit(*result, frame(1, ready));

    for (const auto &record : local.records()) {
        std::vector<std::byte> description;
        number(description, FIRST_SENDER + record.id);
        text(description, record.name);
        number(description, static_cast<std::int64_t>(record.fields.size() + (fieldTime ? 2 : 0)));

        if (fieldTime) {
            text(description, u"EventTime");
            number(description, 56);
            text(description, u"EventSequence");
            number(description, 72);
        }

        for (std::size_t field = 0; field < record.fields.size(); ++field) {
            text(description, record.lookups[field].name);
            number(description, record.fields[field].serialTypeId);
        }

        (void)admit(*result, frame(2, description));
    }

    return std::move(*result);
}

/** Keep the actual protocol/collector/queue graph in its owner destruction order. */
struct Fixture {
    c::LocalSchema local;         ///< Retained declarations for factory calls and exact request contexts.
    p::LiveSession live;          ///< Actual production parser/source owner.
    m::MuxQueue queue;            ///< Actual family collector and callback dispatch owner.
    c::SubscriptionFamily family; ///< Immutable subscription contract.
    bool fieldTime;               ///< Whether native incoming descriptors carry the physical metadata prefix.
};

/** Create one actual STREAM or HISTORY graph from caller-selected schema declarations.
 * @param local Independent validated local schema, transferred to the fixture.
 * @param history Select indexed HISTORY rather than ordinary STREAM.
 * @param fieldTime Enable actual physical FIELD metadata in incoming descriptions.
 * @return Independent composed graph.
 */
Fixture fixture(c::LocalSchema local, bool history, bool fieldTime, bool ticker = false) {
    auto live = session(local, fieldTime);
    auto work = turn();
    const c::SubscriptionLimits desired{16, 32, 128, 4096, 64, 8192, 64};
    const m::MuxLimits interests{16, 4, 32, 32, 128, 4096, 64, 4 * 1024 * 1024};
    const m::QueueLimits limits{4, 128, 16, 4, 16, 256, 4 * 1024 * 1024, 64, 1024 * 1024, 32, 64, 8, 16 * 1024 * 1024};
    auto owner =
        history ? m::MuxQueue::createHistory(
                      local, interests,
                      {32, 256, 128, 64, 4 * 1024 * 1024, 4, 128, 64, 4 * 1024 * 1024, 32 * 1024 * 1024, desired},
                      {false, 100, 10000}, limits, work)
        : ticker ? m::MuxQueue::createTicker(local, interests, {4, 32, 64, 4 * 1024 * 1024, 16 * 1024 * 1024, desired},
                                             {false, 100}, limits, work)
                 : m::MuxQueue::createStream(local, interests, desired, {8, 256, 4 * 1024 * 1024, 8 * 1024 * 1024},
                                             limits, work);
    REQUIRE(owner);

    return {std::move(local), std::move(live), std::move(*owner),
            history  ? c::SubscriptionFamily::HISTORY
            : ticker ? c::SubscriptionFamily::TICKER
                     : c::SubscriptionFamily::STREAM,
            fieldTime};
}

/** Create the combined real-event/custom graph with finite existing queue profiles.
 * @param history Select indexed HISTORY rather than ordinary STREAM.
 * @param fieldTime Enable actual physical FIELD metadata in incoming descriptions.
 * @return Independent composed graph.
 */
Fixture fixture(bool history = false, bool fieldTime = false) {
    return fixture(schema(history), history, fieldTime);
}

/** Pump only the assigned owner for a finite number of explicit fresh turns.
 * @param graph Actual graph to progress.
 * @param ready Observable completion condition, checked before each turn.
 */
void until(Fixture &graph, const std::function<bool()> &ready) {
    for (std::size_t attempt = 0; attempt < 20000; ++attempt) {
        if (ready()) {
            return;
        }

        auto work = turn();
        auto result = graph.queue.progress(work);
        INFO("queue error=", result ? -1 : static_cast<int>(result.error().error));
        REQUIRE(result);
    }

    FAIL("bounded queue progress did not reach the observable condition");
}

/** Run a finite quiet tail to expose accidental later callbacks without timing assumptions.
 * @param graph Actual owner, independent of other tests/processes.
 */
void quiet(Fixture &graph) {
    for (std::size_t attempt = 0; attempt < 128; ++attempt) {
        auto work = turn();
        REQUIRE(graph.queue.progress(work));
    }
}

/** Prepare a known complete delivery batch without permitting an application callback yet.
 * @param graph Actual owner, progressed with explicit zero callback credits.
 * @param handle Existing receiving registration.
 * @param records Required complete queued record count before dispatch is enabled.
 */
void stageBatch(Fixture &graph, const m::MuxHandle &handle, std::size_t records) {
    for (std::size_t attempt = 0; attempt < 20000; ++attempt) {
        auto resources = graph.queue.resources(handle);
        REQUIRE(resources);

        if (resources->queuedRecords == records) {
            return;
        }

        auto work = turn();
        work.callbacks = 0;
        const auto progressed = graph.queue.progress(work);
        REQUIRE((progressed || progressed.error().error == m::QueueError::WORK_LIMIT));
    }

    FAIL("bounded callback-gated progress did not prepare the complete batch");
}

/** Observe one facade callback, retaining only explicitly detached/owned application data. */
struct Observer final : a::SubscriptionConsumer {
    /** Attach optional pure delivery observations. @param statistics Existing accounting owner. */
    explicit Observer(std::shared_ptr<c::detail::DeliveryStatisticsState> statistics = {})
        : SubscriptionConsumer(std::move(statistics)) {
    }

    std::size_t callbacks = 0;                          ///< Actual application invocations, not processed-record count.
    std::vector<m::OwnedMuxBatch> batches;              ///< Explicit immutable generic leases.
    std::vector<a::SubscriptionProjection> projections; ///< Independently owned successful events.
    std::vector<a::ReceiverProjectionFailure> errors;   ///< Exact local projection refusals.
    std::function<m::BatchAction(const a::SubscriptionBatch &)> action; ///< Optional application callback behavior.

    /** Record a whole callback and optionally exercise application-selected behavior.
     * @param batch Callback-only plan and immutable records; never stored as a borrowed wrapper.
     * @return Existing whole-batch action.
     */
    m::BatchAction onBatch(const a::SubscriptionBatch &batch) override {
        ++callbacks;
        batches.push_back(batch.retain());

        if (action) {
            return action(batch);
        }

        auto work = projectionTurn();

        for (std::size_t index = 0; index < batch.records().size(); ++index) {
            auto projected = batch.project(index, work);

            if (projected) {
                projections.push_back(std::move(*projected));
            } else {
                errors.push_back(projected.error());
            }
        }

        return m::BatchAction::CONTINUE;
    }
};

/** Configure the two existing prepared adapters, leaving the third record fully generic.
 * @param policy Explicit metadata policy, never inferred from raw indexed identity.
 * @return Finite exact local record routes.
 */
std::array<a::PreparedSubscriptionBinding, 2>
bindings(a::ReceiverEventTimePolicy policy = a::ReceiverEventTimePolicy::UNSPECIFIED) {
    return {{{0, a::PreparedEventKind::QUOTE, MAPPING_LIMITS, {16, 128, 256}, policy},
             {1, a::PreparedEventKind::PROFILE, MAPPING_LIMITS, {16, 128, 256}, policy}}};
}

/** Open the actual facade's initially empty existing handle.
 * @param graph Exact source/queue schema origin.
 * @param consumer Application-owned callable.
 * @param routes Prepared route descriptions; empty is generic-only.
 * @return Actual bounded MuxHandle, before any desired membership submission.
 */
m::MuxHandle open(Fixture &graph, const std::shared_ptr<Observer> &consumer,
                  std::span<const a::PreparedSubscriptionBinding> routes = {}) {
    a::ReceiverWork receiverWork{100000, 1000000};
    auto queueWork = turn();
    auto result =
        a::openSubscriptionReceiver(graph.queue, graph.local, graph.family, c::SubscriptionSelectorPolicy::EXACT_ONLY,
                                    routes, consumer, {4, 64, 128}, clientLimits(), receiverWork, queueWork);
    REQUIRE(result);

    return std::move(*result);
}

/** Replace complete desired interests and observe command completion separately from activation.
 * @param graph Actual graph.
 * @param handle Logical application registration.
 * @param records Exact local IDs to subscribe under the same canonical symbol.
 */
void activate(Fixture &graph, m::MuxHandle &handle, std::initializer_list<std::int32_t> records) {
    std::vector<c::SubscriptionRequest> requests;

    for (const auto localId : records) {
        requests.push_back({{graph.local.recordContext(localId), u"SYM"},
                            graph.family == c::SubscriptionFamily::HISTORY
                                ? std::optional<std::int64_t>{std::numeric_limits<std::int64_t>::min()}
                                : std::nullopt});
    }

    auto work = submitTurn();
    auto ticket = handle.replace(requests, work);
    REQUIRE(ticket);
    CHECK_FALSE(ticket->result());
    until(graph, [&] {
        return ticket->result().has_value();
    });
    REQUIRE(ticket->result());
    CHECK(ticket->result()->status == m::CommandStatus::APPLIED);
    until(graph, [&] {
        return handle.state() == m::QueueClientState::ACTIVE;
    });
}

/** One complete synthetic source record encoded through native field codecs. */
struct Input {
    std::int32_t localId;          ///< Explicit schema record identity.
    std::int64_t index = -777;     ///< Raw signed indexed/business-extra value, never an event timestamp.
    std::int32_t flags = 0;        ///< Original source flags.
    p::FieldEventTime fieldTime{}; ///< Actual metadata words when the fixture explicitly enables them.
    std::optional<std::vector<c::FieldValue>>
        fields; ///< Explicit complete values for a caller-selected minimal schema.
};

/** Encode only the finite fixture field types using existing scalar/text codecs.
 * @param out Test-owned native payload.
 * @param value Canonical exact field from values().
 */
void field(std::vector<std::byte> &out, const c::FieldValue &value) {
    if (value.type == c::SerialFieldType::UTF_CHAR_ARRAY) {
        std::array<std::byte, 8192> encoded{};
        const auto result = e::writeCharArray(
            value.units ? std::optional<std::u16string_view>(*value.units) : std::nullopt, encoded, {8192, 1024});
        REQUIRE(result.status == e::Status::OK);
        out.insert(out.end(), encoded.begin(), encoded.begin() + static_cast<std::ptrdiff_t>(result.written));
    } else if (value.type == c::SerialFieldType::BYTE_ARRAY || value.type == c::SerialFieldType::CUSTOM_OBJECT) {
        number(out, value.bytes ? static_cast<std::int64_t>(value.bytes->size()) : -1);

        if (value.bytes) {
            out.insert(out.end(), value.bytes->begin(), value.bytes->end());
        }
    } else {
        REQUIRE((value.type == c::SerialFieldType::LONG || value.type == c::SerialFieldType::COMPACT_INT));
        number(out, value.raw);
    }
}

/** Transfer actual parsed records into the existing queue, with bounded explicit busy progress.
 * @param graph Real source/queue graph.
 * @param inputs Complete ordered source records.
 * @param symbol Physical UTF-16 symbol encoded for each record in this frame.
 */
void send(Fixture &graph, std::initializer_list<Input> inputs, std::u16string_view symbol = u"SYM") {
    std::vector<std::byte> payload;

    for (const auto &input : inputs) {
        payload.push_back(std::byte{0xf9});
        number(payload, input.flags);
        payload.push_back(std::byte{0xfd});
        number(payload, static_cast<std::int64_t>(symbol.size()));

        for (const auto unit : symbol) {
            std::array<std::byte, 4> encoded{};
            const auto result = e::writeUtfChar(unit, encoded);
            REQUIRE(result.status == e::Status::OK);
            payload.insert(payload.end(), encoded.begin(),
                           encoded.begin() + static_cast<std::ptrdiff_t>(result.written));
        }

        number(payload, FIRST_SENDER + input.localId);

        if (graph.fieldTime) {
            number(payload, input.fieldTime.rawSeconds);
            number(payload, input.fieldTime.rawSequence.value_or(0));
        }

        const auto sourceValues = input.fields ? *input.fields : values(input.localId, input.index);

        for (const auto &value : sourceValues) {
            field(payload, value);
        }
    }

    auto event = admit(graph.live, frame(graph.family == c::SubscriptionFamily::HISTORY  ? 20
                                         : graph.family == c::SubscriptionFamily::TICKER ? 10
                                                                                         : 15,
                                         payload));

    for (std::size_t attempt = 0; attempt < 20000; ++attempt) {
        auto work = turn();
        auto accepted = graph.queue.admit(std::move(event), work);

        if (accepted) {
            return;
        }

        REQUIRE(accepted.error().error == m::QueueError::BUSY);
        REQUIRE(graph.queue.progress(work));
    }

    FAIL("bounded source admission did not progress");
}

/** Compare relevant public resources after a refused creation without claiming RSS equality.
 * @param actual Current immutable resource snapshot.
 * @param before Snapshot before the attempted factory call.
 */
void unchanged(const m::QueueResources &actual, const m::QueueResources &before) {
    CHECK(actual.generations == before.generations);
    CHECK(actual.reservedBytes == before.reservedBytes);
    CHECK(actual.residentBytes == before.residentBytes);
    CHECK(actual.reservedItems == before.reservedItems);
    CHECK(actual.reservedCommandSlots == before.reservedCommandSlots);
    CHECK(actual.reservedResultSlots == before.reservedResultSlots);
}
} // namespace

TEST_CASE("receiver factory refuses foreign provenance and invalid typed routes before opening") {
    auto graph = fixture();
    auto consumer = std::make_shared<Observer>();
    auto existing = open(graph, consumer);
    activate(graph, existing, {0});
    const auto consumerReferences = consumer.use_count();
    auto foreign = schema();
    const auto before = graph.queue.resources();
    const auto revision = graph.queue.revision();
    const auto routes = bindings();
    a::ReceiverWork receiverWork{100000, 1000000};
    auto queueWork = turn();
    auto failed =
        a::openSubscriptionReceiver(graph.queue, foreign, graph.family, c::SubscriptionSelectorPolicy::EXACT_ONLY,
                                    routes, consumer, {4, 64, 128}, clientLimits(), receiverWork, queueWork);
    REQUIRE_FALSE(failed);
    REQUIRE(std::holds_alternative<m::QueueFailure>(failed.error().cause));
    CHECK(std::get<m::QueueFailure>(failed.error().cause).error == m::QueueError::INVALID_CONTEXT);
    unchanged(graph.queue.resources(), before);

    for (const auto invalidKind : {a::PreparedEventKind::QUOTE, a::PreparedEventKind::PROFILE}) {
        auto invalid = routes;
        invalid[0].localId = invalidKind == a::PreparedEventKind::QUOTE ? 2 : 0;
        invalid[0].kind = invalidKind;
        receiverWork = {100000, 1000000};
        queueWork = turn();
        auto missing = a::openSubscriptionReceiver(graph.queue, graph.local, graph.family,
                                                   c::SubscriptionSelectorPolicy::EXACT_ONLY, invalid, consumer,
                                                   {4, 64, 128}, clientLimits(), receiverWork, queueWork);
        REQUIRE_FALSE(missing);
        REQUIRE(std::holds_alternative<q::MappingError>(missing.error().cause));
        CHECK(std::get<q::MappingError>(missing.error().cause) == q::MappingError::MISSING_REQUIRED);
        CHECK(missing.error().bindingIndex == 0);
        unchanged(graph.queue.resources(), before);
    }

    CHECK(graph.queue.revision() == revision);
    CHECK(graph.queue.aggregateEntries().size() == 1);
    CHECK(existing.state() == m::QueueClientState::ACTIVE);
    CHECK(consumer->callbacks == 0);
    CHECK(consumer.use_count() == consumerReferences);
}

TEST_CASE("receiver factory enforces finite preparation and aggregate limits without partial registration") {
    auto graph = fixture();
    auto consumer = std::make_shared<Observer>();
    auto routes = bindings();
    const auto before = graph.queue.resources();

    for (const bool exhausted : {false, true}) {
        a::ReceiverWork receiverWork = exhausted ? a::ReceiverWork{} : a::ReceiverWork{100000, 1000000};
        auto queueWork = turn();
        auto failed = a::openSubscriptionReceiver(
            graph.queue, graph.local, graph.family, c::SubscriptionSelectorPolicy::EXACT_ONLY, routes, consumer,
            exhausted ? a::ReceiverLimits{4, 64, 128} : a::ReceiverLimits{}, clientLimits(), receiverWork, queueWork);
        REQUIRE_FALSE(failed);
        REQUIRE(std::holds_alternative<a::ReceiverError>(failed.error().cause));
        CHECK(std::get<a::ReceiverError>(failed.error().cause) ==
              (exhausted ? a::ReceiverError::WORK_LIMIT : a::ReceiverError::RESOURCE_LIMIT));
        unchanged(graph.queue.resources(), before);
    }

    routes[1] = routes[0];
    a::ReceiverWork receiverWork{100000, 1000000};
    auto queueWork = turn();
    auto duplicate =
        a::openSubscriptionReceiver(graph.queue, graph.local, graph.family, c::SubscriptionSelectorPolicy::EXACT_ONLY,
                                    routes, consumer, {4, 64, 128}, clientLimits(), receiverWork, queueWork);
    REQUIRE_FALSE(duplicate);
    REQUIRE(std::holds_alternative<a::ReceiverError>(duplicate.error().cause));
    CHECK(std::get<a::ReceiverError>(duplicate.error().cause) == a::ReceiverError::INVALID_INPUT);
    unchanged(graph.queue.resources(), before);
}

TEST_CASE("receiver exposes combined prepared events and every generic extra without hidden activation") {
    auto graph = fixture();
    auto observer = std::make_shared<Observer>();
    const auto routes = bindings();
    const auto initialRevision = graph.queue.revision();
    auto handle = open(graph, observer, routes);
    CHECK(graph.queue.aggregateEntries().empty());
    CHECK(graph.queue.revision() == initialRevision);
    activate(graph, handle, {0, 1, 2});
    send(graph, {{0}, {1}, {2}});
    stageBatch(graph, handle, 3);
    until(graph, [&] {
        return observer->projections.size() == 3;
    });
    REQUIRE(observer->errors.empty());
    REQUIRE(observer->projections.size() == 3);
    REQUIRE(std::holds_alternative<q::Quote>(observer->projections[0].value));
    REQUIRE(std::holds_alternative<q::Profile>(observer->projections[1].value));
    CHECK(std::holds_alternative<std::monostate>(observer->projections[2].value));
    CHECK(std::get<q::Quote>(observer->projections[0].value).bidPrice.toDouble() == 12);
    const auto &profile = std::get<q::Profile>(observer->projections[1].value);
    REQUIRE(profile.description);
    CHECK(profile.description->size() == 3);
    REQUIRE(profile.statusReason);
    CHECK(profile.statusReason->empty());
    CHECK(profile.flags == 0x76);
    REQUIRE_FALSE(observer->batches.empty());
    const auto records = observer->batches[0].records();
    REQUIRE(records.size() == 3);
    REQUIRE(records[0].typedValues.size() == 7);
    CHECK(records[0].typedValues[5].units == u"extra");
    REQUIRE(records[0].typedValues[6].bytes);
    REQUIRE(records[0].typedValues[6].bytes->size() == 2);
    CHECK((*records[0].typedValues[6].bytes)[1] == std::byte{0xff});
    REQUIRE(records[2].typedValues.size() == 4);
    CHECK_FALSE(records[2].typedValues[1].units);
    REQUIRE(records[2].typedValues[2].bytes);
    CHECK(records[2].typedValues[2].bytes->empty());
    CHECK_FALSE(records[2].typedValues[3].bytes);
    REQUIRE(records[0].source);
    CHECK(records[0].source->senderId == FIRST_SENDER);
    CHECK(records[0].source->flags == 0);
    CHECK_FALSE(records[0].source->fieldTime);
    CHECK_FALSE(records[0].rawTime);
    CHECK_FALSE(observer->projections[0].eventTimeMs);
    CHECK(std::get<q::Quote>(observer->projections[0].value).eventTime == 0);
}

TEST_CASE("receiver projections use explicit FIELD metadata and preserve independent signed HISTORY identity") {
    constexpr std::int64_t RAW_INDEX = -777;
    const std::array metadataCases{p::FieldEventTime{0, 0, 0}, p::FieldEventTime{7, std::int64_t{5} << 22, 0}};

    for (const auto &metadata : metadataCases) {
        auto graph = fixture(true, true);
        auto observer = std::make_shared<Observer>();
        auto unspecified = std::make_shared<Observer>();
        const auto routes = bindings(a::ReceiverEventTimePolicy::FIELD_METADATA);
        const auto plainRoutes = bindings();
        auto handle = open(graph, observer, routes);
        auto plainHandle = open(graph, unspecified, plainRoutes);
        activate(graph, handle, {0, 2});
        activate(graph, plainHandle, {0, 2});
        send(graph, {{0, RAW_INDEX, SNAPSHOT_BEGIN | SNAPSHOT_END, metadata},
                     {2, RAW_INDEX, SNAPSHOT_BEGIN | SNAPSHOT_END, metadata}});
        until(graph, [&] {
            return observer->projections.size() >= 2 && unspecified->projections.size() >= 2;
        });
        REQUIRE(observer->errors.empty());
        REQUIRE(unspecified->errors.empty());
        bool quoteSeen = false;
        bool genericSeen = false;

        for (const auto &batch : observer->batches) {
            for (const auto &record : batch.records()) {
                REQUIRE(record.rawTime);
                CHECK(*record.rawTime == RAW_INDEX);
                REQUIRE(record.source);
                CHECK(record.source->flags == (SNAPSHOT_BEGIN | SNAPSHOT_END));
                REQUIRE(record.source->fieldTime);
                CHECK(record.source->fieldTime->eventTimeMs() == metadata.eventTimeMs());
                CHECK((record.context.matches(graph.local.recordContext(0)) ||
                       record.context.matches(graph.local.recordContext(2))));
            }
        }

        for (const auto &projection : observer->projections) {
            if (const auto *quote = std::get_if<q::Quote>(&projection.value)) {
                quoteSeen = true;
                CHECK(projection.eventTimeMs == metadata.eventTimeMs());
                CHECK(quote->eventTime == metadata.eventTimeMs());
                CHECK(quote->eventTime != RAW_INDEX);
            } else if (std::holds_alternative<std::monostate>(projection.value)) {
                genericSeen = true;
                CHECK_FALSE(projection.eventTimeMs);
            }
        }

        for (const auto &projection : unspecified->projections) {
            CHECK_FALSE(projection.eventTimeMs);

            if (const auto *quote = std::get_if<q::Quote>(&projection.value)) {
                CHECK(quote->eventTime == 0);
            }
        }

        CHECK(quoteSeen);
        CHECK(genericSeen);
    }
}

TEST_CASE("receiver lazy projection exposes invalid indexes zero work and repeated work exhaustion") {
    auto graph = fixture();
    auto observer = std::make_shared<Observer>();
    bool invalidIndex = false;
    bool zeroWork = false;
    bool repeatExhausted = false;
    bool firstSucceeded = false;
    bool genericStillReadable = false;
    observer->action = [&](const a::SubscriptionBatch &batch) {
        auto work = projectionTurn();
        auto invalid = batch.project(batch.records().size(), work);
        invalidIndex = !invalid && std::get<a::ReceiverError>(invalid.error()) == a::ReceiverError::INVALID_INPUT;
        a::ReceiverProjectionWork empty{};
        auto zero = batch.project(0, empty);
        zeroWork = !zero && std::get<a::ReceiverError>(zero.error()) == a::ReceiverError::WORK_LIMIT;
        work = projectionTurn();
        work.textUnits = 16;
        auto first = batch.project(0, work);
        firstSucceeded = first.has_value();
        auto repeated = batch.project(0, work);
        repeatExhausted = !repeated && std::get<a::ReceiverError>(repeated.error()) == a::ReceiverError::WORK_LIMIT;
        genericStillReadable = !batch.records().empty() && batch.records()[0].typedValues.size() == 7;

        return m::BatchAction::CONTINUE;
    };
    const auto routes = bindings();
    auto handle = open(graph, observer, routes);
    activate(graph, handle, {0});
    send(graph, {{0}});
    until(graph, [&] {
        return observer->callbacks == 1;
    });
    CHECK(invalidIndex);
    CHECK(zeroWork);
    CHECK(firstSucceeded);
    CHECK(repeatExhausted);
    CHECK(genericStillReadable);
}

TEST_CASE("minimal Profile projection requires all twenty visit credits and never replenishes them") {
    const c::LocalRecord record{0, u"MinimalProfile", false, {{10}}, {{u"Description", 0}}};
    auto local = c::LocalSchema::create(std::span(&record, 1), SCHEMA_LIMITS, c::LocalProfile::BINARY_FIELDS_V1);
    REQUIRE(local);
    auto graph = fixture(std::move(*local), false, false);
    auto observer = std::make_shared<Observer>();
    auto mappingLimits = MAPPING_LIMITS;
    mappingLimits.selections = 16;
    const std::array routes{
        a::PreparedSubscriptionBinding{0, a::PreparedEventKind::PROFILE, mappingLimits, {16, 16, 16}}};
    bool oneShortRefused = false;
    bool exactSucceeded = false;
    bool repeatedRefused = false;
    bool oneByteShortRefused = false;
    bool exactBytesSucceeded = false;
    std::size_t remainingVisits = 1;
    std::size_t remainingBytes = 1;
    observer->action = [&](const a::SubscriptionBatch &batch) {
        auto work = projectionTurn();
        // One index, one route, one field, sixteen selections and one metadata inspection.
        constexpr std::size_t EXACT_VISITS = 20;
        work.visits = EXACT_VISITS - 1;
        auto oneShort = batch.project(0, work);
        oneShortRefused = !oneShort && std::holds_alternative<a::ReceiverError>(oneShort.error()) &&
                          std::get<a::ReceiverError>(oneShort.error()) == a::ReceiverError::WORK_LIMIT;
        work = projectionTurn();
        work.visits = EXACT_VISITS;
        auto exact = batch.project(0, work);
        exactSucceeded = exact && std::holds_alternative<q::Profile>(exact->value);
        remainingVisits = work.visits;

        if (exact) {
            observer->projections.push_back(std::move(*exact));
        }

        auto repeated = batch.project(0, work);
        repeatedRefused = !repeated && std::holds_alternative<a::ReceiverError>(repeated.error()) &&
                          std::get<a::ReceiverError>(repeated.error()) == a::ReceiverError::WORK_LIMIT;

        // The whole owning projection includes inline business snapshots and three potential string terminators.
        constexpr auto EXACT_BYTES = sizeof(a::SubscriptionProjection) + (16 + 3) * sizeof(char16_t);
        work = projectionTurn();
        work.bytes = EXACT_BYTES - 1;
        auto oneByteShort = batch.project(0, work);
        oneByteShortRefused = !oneByteShort && std::holds_alternative<a::ReceiverError>(oneByteShort.error()) &&
                              std::get<a::ReceiverError>(oneByteShort.error()) == a::ReceiverError::WORK_LIMIT &&
                              work.bytes == EXACT_BYTES - 1;
        work = projectionTurn();
        work.bytes = EXACT_BYTES;
        auto exactBytes = batch.project(0, work);
        exactBytesSucceeded = exactBytes && std::holds_alternative<q::Profile>(exactBytes->value) &&
                              std::get<q::Profile>(exactBytes->value).businessNumericSnapshot.has_value();
        remainingBytes = work.bytes;

        return m::BatchAction::CONTINUE;
    };
    auto handle = open(graph, observer, routes);
    activate(graph, handle, {0});
    Input input{0};
    input.fields = std::vector<c::FieldValue>{{c::SerialFieldType::UTF_CHAR_ARRAY, 0, u"D"}};
    send(graph, {input});
    until(graph, [&] {
        return observer->callbacks == 1;
    });
    CHECK(oneShortRefused);
    CHECK(exactSucceeded);
    CHECK(remainingVisits == 0);
    CHECK(repeatedRefused);
    CHECK(oneByteShortRefused);
    CHECK(exactBytesSucceeded);
    CHECK(remainingBytes == 0);
}

TEST_CASE("independent receiver handles preserve same-symbol peer demand and allow opening an already live queue") {
    auto graph = fixture();
    auto first = std::make_shared<Observer>();
    auto second = std::make_shared<Observer>();
    auto firstHandle = open(graph, first);
    activate(graph, firstHandle, {0});
    send(graph, {{0}});
    until(graph, [&] {
        return first->callbacks == 1;
    });
    auto secondHandle = open(graph, second);
    activate(graph, secondHandle, {0});
    auto work = submitTurn();
    const c::SubscriptionKey key{graph.local.recordContext(0), u"SYM"};
    auto removed = firstHandle.remove(std::span(&key, 1), work);
    REQUIRE(removed);
    until(graph, [&] {
        return removed->result().has_value();
    });
    REQUIRE(removed->result());
    CHECK(removed->result()->status == m::CommandStatus::APPLIED);
    quiet(graph);
    REQUIRE(graph.queue.aggregateEntries().size() == 1);
    send(graph, {{0}});
    until(graph, [&] {
        return second->callbacks == 1;
    });
    quiet(graph);
    CHECK(first->callbacks == 1);
    CHECK(second->callbacks == 1);
    CHECK(secondHandle.state() == m::QueueClientState::ACTIVE);
}

TEST_CASE("owned receiver projections and retained generic batches survive adapter queue and source destruction") {
    auto observer = std::make_shared<Observer>();
    std::weak_ptr<Observer> weak = observer;
    m::OwnedMuxBatch retained;
    std::optional<a::SubscriptionProjection> projection;

    {
        auto graph = fixture();
        const auto routes = bindings();
        auto handle = open(graph, observer, routes);
        activate(graph, handle, {1});
        send(graph, {{1}});
        until(graph, [&] {
            return observer->projections.size() == 1;
        });
        REQUIRE(observer->batches.size() == 1);
        retained = observer->batches[0];
        projection = std::move(observer->projections[0]);
    }

    observer.reset();
    CHECK(weak.expired());
    REQUIRE(retained.records().size() == 1);
    REQUIRE(retained.records()[0].typedValues.size() == 5);
    REQUIRE(retained.records()[0].typedValues[1].units);
    CHECK(retained.records()[0].typedValues[1].units->size() == 3);
    REQUIRE(projection);
    REQUIRE(std::holds_alternative<q::Profile>(projection->value));
    const auto &profile = std::get<q::Profile>(projection->value);
    REQUIRE(profile.description);
    REQUIRE(profile.description->size() == 3);
    CHECK((*profile.description)[1] == u'\0');
    CHECK(profile.flags == 0x76);
    retained = {};
    CHECK(profile.description->size() == 3);
}

TEST_CASE("one multi-record receiver callback may stop or release its handle and still project its current batch") {
    for (const bool release : {false, true}) {
        auto graph = fixture();
        auto observer = std::make_shared<Observer>();
        m::MuxHandle handle;
        std::size_t recordsSeen = 0;
        bool projectedAfterControl = false;
        observer->action = [&](const a::SubscriptionBatch &batch) {
            recordsSeen = batch.records().size();

            if (release) {
                handle = {};
            } else {
                (void)handle.requestStop(m::StopMode::ABORT);
            }

            auto work = projectionTurn();
            auto projected = batch.project(0, work);
            projectedAfterControl = projected && std::holds_alternative<q::Quote>(projected->value);

            if (projected) {
                observer->projections.push_back(std::move(*projected));
            }

            return m::BatchAction::CONTINUE;
        };
        const auto routes = bindings();
        handle = open(graph, observer, routes);
        activate(graph, handle, {0});
        send(graph, {{0, 1}, {0, 2}, {0, 3}});
        stageBatch(graph, handle, 3);
        until(graph, [&] {
            return observer->callbacks == 1;
        });
        quiet(graph);
        CHECK(recordsSeen == 3);
        CHECK(projectedAfterControl);
        CHECK(observer->callbacks == 1);
        REQUIRE(observer->batches.size() == 1);
        CHECK(observer->batches[0].records().size() == 3);

        if (!release) {
            until(graph, [&] {
                return handle.terminal().has_value();
            });
            REQUIRE(handle.terminal());
            CHECK(handle.terminal()->counts.callbackStartedBatches == 1);
            CHECK(handle.terminal()->counts.callbackCompletedBatches == 1);
        }

        send(graph, {{0, 4}});
        quiet(graph);
        CHECK(observer->callbacks == 1);
    }
}

TEST_CASE("receiver callback failure remains isolated from a healthy same-symbol peer") {
    auto graph = fixture();
    auto failing = std::make_shared<Observer>();
    auto healthy = std::make_shared<Observer>();
    failing->action = [](const a::SubscriptionBatch &) -> m::BatchAction {
        throw std::runtime_error("controlled receiver callback failure");
    };
    auto failedHandle = open(graph, failing);
    auto healthyHandle = open(graph, healthy);
    activate(graph, failedHandle, {0});
    activate(graph, healthyHandle, {0});
    send(graph, {{0}});
    until(graph, [&] {
        return failedHandle.terminal().has_value() && healthy->callbacks == 1;
    });
    REQUIRE(failedHandle.terminal());
    REQUIRE(failedHandle.terminal()->primary);
    CHECK(failedHandle.terminal()->primary->error == m::QueueError::CALLBACK_FAILURE);
    CHECK(healthyHandle.state() == m::QueueClientState::ACTIVE);
    send(graph, {{0}});
    until(graph, [&] {
        return healthy->callbacks == 2;
    });
    quiet(graph);
    CHECK(failing->callbacks == 1);
    CHECK(healthy->callbacks == 2);
}

TEST_CASE("one physical Quote projects an atomic prepaid native plus four actual delegates") {
    auto graph = fixture(schema(), false, false, true);
    auto observer = std::make_shared<Observer>();
    auto routes = bindings();
    a::PreparedSubscriptionBinding derived{0, a::PreparedEventKind::ORDER, MAPPING_LIMITS, {16, 128, 256}};
    derived.projection = q::EventProjection::QUOTE_ORDERS;
    const std::array selected{routes[0], derived};
    auto handle = open(graph, observer, selected);
    observer->action = [&](const a::SubscriptionBatch &batch) {
        REQUIRE(batch.records().size() == 1);
        CHECK(batch.eventCount() == 5);
        auto insufficient = projectionTurn();
        insufficient.bytes = 0;
        auto refused = batch.projectAll(0, insufficient);
        REQUIRE_FALSE(refused);
        CHECK(std::get<a::ReceiverError>(refused.error()) == a::ReceiverError::WORK_LIMIT);
        auto work = projectionTurn();
        auto singular = batch.project(0, work);
        REQUIRE_FALSE(singular);
        CHECK(std::get<a::ReceiverError>(singular.error()) == a::ReceiverError::INVALID_INPUT);
        work = projectionTurn();
        auto group = batch.projectAll(0, work);
        REQUIRE(group);
        REQUIRE(group->size == 5);
        CHECK(std::holds_alternative<q::Quote>(group->values[0].value));
        constexpr std::array sourceIds{1, 2, 7, 7};

        for (std::size_t i = 0; i < sourceIds.size(); ++i) {
            const auto &order = std::get<q::Order>(group->values[i + 1].value);
            CHECK(order.symbol == u"SYM");
            CHECK(order.getSourceId() == sourceIds[i]);
            CHECK(order.getPrice() == (i % 2 ? 56 : 12));
            CHECK(order.eventFlags == (i == 2 ? 1 : 0));
            observer->projections.push_back(std::move(group->values[i + 1]));
        }

        return m::BatchAction::CONTINUE;
    };
    const std::array desired{c::SubscriptionRequest{{graph.local.recordContext(0), u"SYM"}, {}, 31}};
    auto submit = submitTurn();
    auto ticket = handle.replace(desired, submit);
    REQUIRE(ticket);
    until(graph, [&] {
        return ticket->result().has_value();
    });
    REQUIRE(ticket->result()->status == m::CommandStatus::APPLIED);
    until(graph, [&] {
        return handle.state() == m::QueueClientState::ACTIVE;
    });
    send(graph, {{0}});
    until(graph, [&] {
        INFO("state=", static_cast<int>(handle.state()), " callbacks=", observer->callbacks,
             " terminal=", handle.terminal().has_value());

        return observer->projections.size() == 4;
    });
    auto retained = observer->projections;
    handle.requestStop(m::StopMode::ABORT);
    until(graph, [&] {
        return handle.terminal().has_value();
    });
    CHECK(std::get<q::Order>(retained[0].value).getPrice() == 12);
}

TEST_CASE("four physical rows preserve twenty atomic owning callback outputs") {
    auto original = schema();
    std::vector<c::LocalRecord> records;

    for (std::int32_t id = 0; id < 4; ++id) {
        auto record = original.records()[0];
        record.id = id;
        record.name = id == 0 ? u"Quote" : u"Quote&" + std::u16string(1, static_cast<char16_t>(u'A' + id - 1));
        records.push_back(std::move(record));
    }

    auto local = c::LocalSchema::create(records, SCHEMA_LIMITS, c::LocalProfile::BINARY_FIELDS_V1);
    REQUIRE(local);
    auto graph = fixture(std::move(*local), false, false, true);
    auto observer = std::make_shared<Observer>();
    std::vector<a::PreparedSubscriptionBinding> routes;
    std::vector<c::SubscriptionRequest> desired;

    for (std::int32_t id = 0; id < 4; ++id) {
        routes.push_back({id, a::PreparedEventKind::QUOTE, MAPPING_LIMITS, {16, 128, 256}});
        auto derived = routes.back();
        derived.kind = a::PreparedEventKind::ORDER;
        derived.projection = q::EventProjection::QUOTE_ORDERS;
        routes.push_back(derived);
        desired.push_back({{graph.local.recordContext(id), u"SYM"}, {}, 31});
    }

    auto receiverWork = a::ReceiverWork{1000000, 2000000};
    auto work = turn();
    auto opened =
        a::openSubscriptionReceiver(graph.queue, graph.local, graph.family, c::SubscriptionSelectorPolicy::EXACT_ONLY,
                                    routes, observer, {8, 128, 256}, clientLimits(), receiverWork, work);
    REQUIRE(opened);
    auto handle = std::move(*opened);
    observer->action = [&](const a::SubscriptionBatch &batch) {
        CHECK(batch.records().size() == 4);
        CHECK(batch.eventCount() == 20);
        auto credits = projectionTurn();

        for (std::size_t i = 0; i < batch.records().size(); ++i) {
            auto group = batch.projectAll(i, credits);
            REQUIRE(group);
            REQUIRE(group->size == 5);

            for (std::size_t j = 0; j < group->size; ++j) {
                observer->projections.push_back(std::move(group->values[j]));
            }
        }

        return m::BatchAction::CONTINUE;
    };
    auto submit = submitTurn();
    auto ticket = handle.replace(desired, submit);
    REQUIRE(ticket);
    until(graph, [&] {
        return ticket->result().has_value();
    });
    until(graph, [&] {
        return handle.state() == m::QueueClientState::ACTIVE;
    });
    const auto projectGroup = observer->action;
    observer->action = [&](const a::SubscriptionBatch &) {
        return m::BatchAction::PAUSE;
    };
    send(graph, {{0}});
    until(graph, [&] {
        return handle.state() == m::QueueClientState::PAUSED;
    });
    observer->action = projectGroup;
    const auto fields = values(0, 1);
    send(graph, {{0, 0, 0, {}, fields}, {1, 0, 0, {}, fields}, {2, 0, 0, {}, fields}, {3, 0, 0, {}, fields}});
    stageBatch(graph, handle, 4);
    handle.requestResume();
    until(graph, [&] {
        return observer->projections.size() == 20;
    });
    CHECK(observer->callbacks == 2);
    handle.requestStop(m::StopMode::ABORT);
    until(graph, [&] {
        return handle.terminal().has_value();
    });
    CHECK(std::get<q::Order>(observer->projections[19].value).getSourceId() == 8);
}

TEST_CASE("variant HISTORY receiver rejects a valid compact field other than Index before admission") {
    constexpr q::MappingLimits limits{64, 128, 32, 64, 160, 128, 8192, 100000};
    const auto native = q::defaultAnalyticOrderSchema(SCHEMA_LIMITS);
    REQUIRE(native);
    auto record = native->records().front();
    const auto flags = std::ranges::find_if(record.lookups, [](const auto &lookup) {
        return lookup.name == u"Flags";
    });
    REQUIRE(flags != record.lookups.end());
    record.indexedTimeLayout = c::IndexedTimeLowInt32{flags->fieldId};
    auto wrong = c::LocalSchema::create(std::array{record}, SCHEMA_LIMITS, c::LocalProfile::BINARY_FIELDS_V1);
    REQUIRE(wrong);

    auto graph = fixture(std::move(*wrong), true, false);
    auto observer = std::make_shared<Observer>();
    const std::array routes{
        a::PreparedSubscriptionBinding{0, a::PreparedEventKind::ANALYTIC_ORDER, limits, {16, 128, 256}}};
    a::ReceiverWork receiverWork{100000, 1000000};
    auto queueWork = turn();
    const auto result =
        a::openSubscriptionReceiver(graph.queue, graph.local, graph.family, c::SubscriptionSelectorPolicy::EXACT_ONLY,
                                    routes, observer, {4, 64, 128}, clientLimits(), receiverWork, queueWork);
    REQUIRE_FALSE(result);
    CHECK(result.error().bindingIndex == 0);
    CHECK(std::get<a::ReceiverError>(result.error().cause) == a::ReceiverError::INVALID_INPUT);
    CHECK(observer->callbacks == 0);
}

TEST_CASE("receiver pre-offer prepares the full selected Quote group without invoking the consumer") {
    auto graph = fixture(schema(), false, false, true);
    auto statistics = std::make_shared<c::detail::DeliveryStatisticsState>();
    auto observer = std::make_shared<Observer>(statistics);
    const std::u16string symbol = u"LONG-NATIVE-QUOTE#PHYSICAL";
    auto routes = bindings();
    routes[0].valueLimits.symbolUnits = symbol.size();
    a::PreparedSubscriptionBinding derived{0, a::PreparedEventKind::ORDER, MAPPING_LIMITS, {16, 128, 256}};
    derived.valueLimits.symbolUnits = symbol.size();
    derived.projection = q::EventProjection::QUOTE_ORDERS;
    const std::array selected{routes[0], derived};

    struct Preparation : a::detail::ReceiverPreOffer {
        std::function<void(const a::detail::ReceiverPlan &)> inspectPlan;
        std::size_t attempts = 0, aborts = 0;
        bool ready = false, consume = false, committed = false, consumedTwice = false;
        std::vector<a::SubscriptionProjectionGroup> groups;

        std::expected<bool, m::QueueFailure> prepare(const a::detail::ReceiverPlan &plan,
                                                     const m::detail::QueuePreOfferSelection &selection,
                                                     m::QueueWork &) override {
            ++attempts;
            inspectPlan(plan);
            CHECK(selection.records().size() == 1);
            CHECK(selection.records()[0].projections.mask == c::ALL_DELIVERY_PROJECTIONS);
            auto work = projectionTurn();

            for (const auto &record : selection.records()) {
                auto group = a::detail::projectReceiverRecord(plan, record, work);
                REQUIRE(group);
                REQUIRE(group->size == 5);
                groups.push_back(std::move(*group));
            }

            return ready;
        }

        void commit(m::detail::QueuePreOfferCommit &token) noexcept override {
            if (consume) {
                committed = token.consume();
                consumedTwice = token.consume();
            }
        }

        void abort() noexcept override {
            ++aborts;
            groups.clear();
        }
    };

    auto preparation = std::make_shared<Preparation>();
    a::ReceiverWork receiverWork{100000, 1000000};
    auto queueWork = turn();
    const a::detail::ReceiverPlan *plan = nullptr;
    auto opened = a::detail::openObservedSubscriptionReceiver(
        graph.queue, graph.local, graph.family, c::SubscriptionSelectorPolicy::EXACT_ONLY, selected, observer,
        {4, 64, 128}, clientLimits(), receiverWork, queueWork, &plan, preparation);
    REQUIRE(opened);
    REQUIRE(plan);
    preparation->inspectPlan = [&](const a::detail::ReceiverPlan &livePlan) {
        CHECK(&livePlan == plan);
    };
    auto handle = std::move(*opened);
    const std::array desired{
        c::SubscriptionRequest{{graph.local.recordContext(0), symbol}, {}, c::ALL_DELIVERY_PROJECTIONS}};
    auto submission = submitTurn();
    auto ticket = handle.replace(desired, submission);
    REQUIRE(ticket);
    until(graph, [&] {
        return ticket->result().has_value() && handle.state() == m::QueueClientState::ACTIVE;
    });

    observer->action = [&](const a::SubscriptionBatch &batch) {
        CHECK(preparation->committed);
        CHECK_FALSE(preparation->consumedTwice);
        CHECK(batch.eventCount() == 5);
        REQUIRE(preparation->groups.size() == 1);
        const auto &group = preparation->groups.front();
        REQUIRE(group.size == 5);
        const auto &quote = std::get<q::Quote>(group.values[0].value);
        CHECK(quote.symbol == symbol);
        CHECK(quote.bidPrice.toDouble() == 12);
        constexpr std::array sourceIds{1, 2, 7, 7};

        for (std::size_t index = 0; index < sourceIds.size(); ++index) {
            const auto &order = std::get<q::Order>(group.values[index + 1].value);
            CHECK(order.symbol == symbol);
            CHECK(order.getSourceId() == sourceIds[index]);
            CHECK(order.getPrice() == (index % 2 ? 56 : 12));
            CHECK(order.eventFlags == (index == 2 ? 1 : 0));
        }

        return m::BatchAction::CONTINUE;
    };
    send(graph, {{0}}, symbol);
    stageBatch(graph, handle, 1);
    const auto pendingBefore = statistics->snapshot().pendingEvents;
    CHECK(pendingBefore == 5);
    until(graph, [&] {
        return preparation->attempts == 2;
    });
    CHECK(observer->callbacks == 0);
    CHECK(preparation->aborts == 2);
    CHECK(preparation->groups.empty());
    CHECK_FALSE(preparation->committed);
    CHECK(graph.queue.resources(handle)->queuedRecords == 1);
    CHECK(statistics->snapshot().inFlightEvents == 0);
    CHECK(statistics->snapshot().pendingEvents == pendingBefore);
    preparation->ready = true;
    until(graph, [&] {
        return preparation->attempts == 3;
    });
    CHECK(preparation->aborts == 3);
    CHECK(observer->callbacks == 0);
    CHECK(graph.queue.resources(handle)->queuedRecords == 1);
    CHECK(statistics->snapshot().inFlightEvents == 0);
    CHECK(statistics->snapshot().pendingEvents == pendingBefore);
    preparation->consume = true;
    until(graph, [&] {
        return observer->callbacks == 1;
    });
    CHECK(preparation->attempts == 4);
    CHECK(preparation->aborts == 3);
    CHECK(graph.queue.resources(handle)->queuedRecords == 0);
    quiet(graph);
    CHECK(observer->callbacks == 1);
}

TEST_CASE("generation allowance funds native receiver allocation and releases after the last registration") {
    const auto routes = bindings();

    for (const bool retains : {false, true}) {
        auto graph = fixture();
        auto observer = std::make_shared<Observer>();
        auto bytes = a::detail::registrationAdapterBytes(retains);

        for (const auto &route : routes)
            bytes += a::detail::registrationRouteBytes(graph.local, route);

        REQUIRE(bytes > 0);
        MESSAGE("native registration controls and plan bytes ", bytes, ", generic retention ", retains);
        a::detail::ReceiverGrants grants;
        grants.callback = c::detail::RecordByteBudget(bytes - 1).state();

        if (retains) {
            grants.retained = c::detail::RecordByteBudget(47).state();
            grants.retentionRegistry = std::make_shared<m::detail::RetainedRegistry>();
            grants.retentionRegistry->child = grants.retained;
        }

        const auto retained = std::weak_ptr(grants.retained);
        a::detail::ReceiverGrantOpen open{grants};
        const a::detail::ReceiverPlan *plan = nullptr;
        auto attach = [&] {
            a::ReceiverWork receiverWork{100000, 1000000};
            auto queueWork = turn();

            return a::detail::openObservedSubscriptionReceiver(
                graph.queue, graph.local, graph.family, c::SubscriptionSelectorPolicy::EXACT_ONLY, routes, observer,
                {4, 64, 128}, clientLimits(), receiverWork, queueWork, &plan, {}, &open);
        };
        auto tooSmall = attach();
        REQUIRE_FALSE(tooSmall);
        CHECK(open.failure == c::detail::RecordBlockError::CAPACITY_EXCEEDED);
        CHECK(grants.callback->used.load() == 0);
        CHECK_FALSE(plan);
        grants.callback = c::detail::RecordByteBudget(bytes * 2).state();
        const auto callback = grants.callback;
        auto first = attach();
        REQUIRE(first);
        REQUIRE(plan);
        CHECK_FALSE(open.failure);
        CHECK(callback->used.load() == bytes);
        auto second = attach();
        REQUIRE(second);
        REQUIRE(plan);
        CHECK(callback->used.load() == 2 * bytes);
        REQUIRE_FALSE(attach());
        CHECK(open.failure == c::detail::RecordBlockError::WOULD_BLOCK);
        CHECK_FALSE(plan);
        first->requestStop(m::StopMode::ABORT);
        until(graph, [&] {
            return first->terminal().has_value();
        });
        CHECK(callback->used.load() == bytes);
        auto replacement = attach();
        REQUIRE(replacement);
        CHECK_FALSE(open.failure);
        CHECK(callback->used.load() == 2 * bytes);
        grants = {};
        CHECK(retained.expired() == !retains);
        second->requestStop(m::StopMode::ABORT);
        replacement->requestStop(m::StopMode::ABORT);
        until(graph, [&] {
            return second->terminal().has_value() && replacement->terminal().has_value();
        });
        CHECK(callback->used.load() == 0);
        CHECK(retained.expired());
    }
}

TEST_CASE("receiver atomic pre-offer registration rolls back failure and retries without retaining an adapter") {
    auto graph = fixture();
    auto observer = std::make_shared<Observer>();
    const auto routes = bindings();
    std::vector<m::MuxHandle> occupied;
    const a::detail::ReceiverPlan *plan = nullptr;

    for (std::size_t slot = 0; slot < 4; ++slot) {
        a::ReceiverWork receiverWork{100000, 1000000};
        auto queueWork = turn();
        auto opened = a::detail::openObservedSubscriptionReceiver(
            graph.queue, graph.local, graph.family, c::SubscriptionSelectorPolicy::EXACT_ONLY, routes, observer,
            {4, 64, 128}, clientLimits(), receiverWork, queueWork, &plan);
        REQUIRE(opened);
        REQUIRE(plan);
        occupied.push_back(std::move(*opened));
    }

    struct Preparation final : a::detail::ReceiverPreOffer {
        std::function<void()> onDestroy;
        std::size_t attempts = 0;

        ~Preparation() override {
            if (onDestroy) {
                onDestroy();
            }
        }

        std::expected<bool, m::QueueFailure>
        prepare(const a::detail::ReceiverPlan &, const m::detail::QueuePreOfferSelection &, m::QueueWork &) override {
            ++attempts;

            return true;
        }

        void commit(m::detail::QueuePreOfferCommit &token) noexcept override {
            CHECK(token.consume());
        }

        void abort() noexcept override {
        }
    };

    const auto before = graph.queue.resources();
    std::size_t destroyed = 0;
    a::ReceiverWork receiverWork{100000, 1000000};
    auto queueWork = turn();
    auto preparation = std::make_shared<Preparation>();
    std::weak_ptr<Preparation> weak = preparation;
    preparation->onDestroy = [&] {
        ++destroyed;
        auto cleanupWork = turn();
        const auto cleanup = graph.queue.progress(cleanupWork);
        CHECK(cleanup);
    };
    auto bytes = a::detail::registrationAdapterBytes(false);

    for (const auto &route : routes)
        bytes += a::detail::registrationRouteBytes(graph.local, route);

    a::detail::ReceiverGrants grants{c::detail::RecordByteBudget(bytes).state(), {}};
    a::detail::ReceiverGrantOpen admission{grants};
    auto failed = a::detail::openObservedSubscriptionReceiver(
        graph.queue, graph.local, graph.family, c::SubscriptionSelectorPolicy::EXACT_ONLY, routes, observer,
        {4, 64, 128}, clientLimits(), receiverWork, queueWork, &plan, preparation, &admission);
    CHECK_FALSE(admission.failure);
    CHECK(grants.callback->used.load() == 0);
    CHECK(grants.callback->peak.load() == grants.callback->capacity);
    REQUIRE_FALSE(failed);
    REQUIRE(std::holds_alternative<m::QueueFailure>(failed.error().cause));
    CHECK(std::get<m::QueueFailure>(failed.error().cause).error == m::QueueError::RESOURCE_LIMIT);
    CHECK(plan == nullptr);
    CHECK(preparation->attempts == 0);
    const auto after = graph.queue.resources();
    CHECK(after.residentBytes == before.residentBytes);
    CHECK(after.reservedBytes == before.reservedBytes);
    CHECK(after.generations == before.generations);
    preparation.reset();
    CHECK(weak.expired());
    CHECK(destroyed == 1);

    CHECK(occupied.front().requestStop(m::StopMode::ABORT) != m::ControlAdmission::CLOSED);
    until(graph, [&] {
        return occupied.front().terminal().has_value();
    });
    occupied.erase(occupied.begin());
    quiet(graph);
    receiverWork = {100000, 1000000};
    queueWork = turn();
    preparation = std::make_shared<Preparation>();
    auto retry = a::detail::openObservedSubscriptionReceiver(
        graph.queue, graph.local, graph.family, c::SubscriptionSelectorPolicy::EXACT_ONLY, routes, observer,
        {4, 64, 128}, clientLimits(), receiverWork, queueWork, &plan, preparation);
    REQUIRE(retry);
    CHECK(plan != nullptr);
    CHECK(preparation->attempts == 0);
}

TEST_CASE("receiver pre-offer plan follows registration lifetime while generic retained batches outlive reuse") {
    auto graph = fixture();
    const auto routes = bindings();
    auto observer = std::make_shared<Observer>();

    struct Preparation final : a::detail::ReceiverPreOffer {
        std::function<void(const a::detail::ReceiverPlan &, const m::detail::QueuePreOfferSelection &)> inspect;
        bool committed = false;

        std::expected<bool, m::QueueFailure> prepare(const a::detail::ReceiverPlan &plan,
                                                     const m::detail::QueuePreOfferSelection &selection,
                                                     m::QueueWork &) override {
            inspect(plan, selection);

            return true;
        }

        void commit(m::detail::QueuePreOfferCommit &token) noexcept override {
            committed = token.consume();
        }

        void abort() noexcept override {
        }
    };

    const a::detail::ReceiverPlan *plan = nullptr;
    auto preparation = std::make_shared<Preparation>();
    std::weak_ptr<Preparation> firstPreparation = preparation;
    a::ReceiverWork receiverWork{100000, 1000000};
    auto queueWork = turn();
    auto first = a::detail::openObservedSubscriptionReceiver(
        graph.queue, graph.local, graph.family, c::SubscriptionSelectorPolicy::EXACT_ONLY, std::span(routes).first(1),
        observer, {4, 64, 128}, clientLimits(), receiverWork, queueWork, &plan, preparation);
    REQUIRE(first);
    preparation->inspect = [&](const a::detail::ReceiverPlan &livePlan,
                               const m::detail::QueuePreOfferSelection &selection) {
        CHECK(&livePlan == plan);
        REQUIRE(selection.records().size() == 1);
        auto work = projectionTurn();
        const auto projected = a::detail::projectReceiverRecord(livePlan, selection.records().front(), work);
        REQUIRE(projected);
        REQUIRE(projected->size == 1);
        CHECK(std::holds_alternative<q::Quote>(projected->values[0].value));
    };
    auto submission = submitTurn();
    const std::array quoteDesired{c::SubscriptionRequest{{graph.local.recordContext(0), u"SYM"}, {}}};
    auto ticket = first->replace(quoteDesired, submission);
    REQUIRE(ticket);
    until(graph, [&] {
        return ticket->result().has_value() && first->state() == m::QueueClientState::ACTIVE;
    });
    send(graph, {{0}});
    until(graph, [&] {
        return observer->callbacks == 1;
    });
    CHECK(preparation->committed);
    REQUIRE(observer->batches.size() == 1);
    preparation.reset();
    CHECK_FALSE(firstPreparation.expired());
    first->requestStop(m::StopMode::ABORT);
    until(graph, [&] {
        return first->terminal().has_value();
    });
    CHECK(firstPreparation.expired());
    const auto original = observer->batches.front().records().front().typedValues.data();
    REQUIRE(original);

    auto secondObserver = std::make_shared<Observer>();
    preparation = std::make_shared<Preparation>();
    receiverWork = {100000, 1000000};
    queueWork = turn();
    auto second = a::detail::openObservedSubscriptionReceiver(
        graph.queue, graph.local, graph.family, c::SubscriptionSelectorPolicy::EXACT_ONLY, std::span(routes).last(1),
        secondObserver, {4, 64, 128}, clientLimits(), receiverWork, queueWork, &plan, preparation);
    REQUIRE(second);
    preparation->inspect = [&](const a::detail::ReceiverPlan &livePlan,
                               const m::detail::QueuePreOfferSelection &selection) {
        CHECK(&livePlan == plan);
        REQUIRE(selection.records().size() == 1);
        auto work = projectionTurn();
        const auto projected = a::detail::projectReceiverRecord(livePlan, selection.records().front(), work);
        REQUIRE(projected);
        REQUIRE(projected->size == 1);
        CHECK(std::holds_alternative<q::Profile>(projected->values[0].value));
    };
    submission = submitTurn();
    const std::array profileDesired{c::SubscriptionRequest{{graph.local.recordContext(1), u"SYM"}, {}}};
    ticket = second->replace(profileDesired, submission);
    REQUIRE(ticket);
    until(graph, [&] {
        return ticket->result().has_value() && second->state() == m::QueueClientState::ACTIVE;
    });
    send(graph, {{1}});
    until(graph, [&] {
        return secondObserver->callbacks == 1;
    });
    CHECK(preparation->committed);
    CHECK(observer->callbacks == 1);
    CHECK(observer->batches.front().records().front().typedValues.data() == original);
    quiet(graph);
    CHECK(secondObserver->callbacks == 1);
}

TEST_CASE("Candle pre-offer funds normal and indexed removal through the selected HISTORY mapper") {
    namespace b = c::detail;

    if (q::detail::owned_fields::buildProfile() == q::detail::owned_fields::Profile::UNKNOWN)
        return;

    bool packetFunded = false;
    SUBCASE("independent Candle reservation") {
    }
    SUBCASE("packet loan transfers final State without readmission") {
        packetFunded = true;
    }
    const std::u16string physical = u"LONG-CANDLE&Q{dt=custom-market,pl=2.50,price=A}";
    const auto expected =
        q::CandleSymbol::valueOf(physical, q::CandlePeriod(1, q::CandleType::MINUTE), q::CandlePrice::BID);
    constexpr std::int64_t index = (std::int64_t{7} << 32) | 3;

    struct Preparation final : a::detail::ReceiverPreOffer {
        bool packetFunded = false;
        const a::detail::ReceiverPlan *expectedPlan = nullptr;
        std::shared_ptr<b::RecordByteState> child, foreign;
        std::size_t fixed = 0, attempts = 0, commits = 0, aborts = 0;
        std::optional<b::RecordBlockError> refusal;
        std::optional<q::Candle> prepared;

        std::expected<bool, m::QueueFailure> prepare(const a::detail::ReceiverPlan &plan,
                                                     const m::detail::QueuePreOfferSelection &selection,
                                                     m::QueueWork &) override {
            ++attempts;
            REQUIRE(&plan == expectedPlan);
            REQUIRE(selection.records().size() == 1);
            const auto &record = selection.records().front();
            REQUIRE(record.projections.mask == c::NATIVE_DELIVERY_PROJECTION);
            auto work = projectionTurn();
            const auto before = child->used.load();
            auto wrong = work;
            const auto previousPeak = child->peak.load();
            auto rejected = a::detail::projectFundedReceiverRecord(plan, record, wrong, {foreign, fixed});
            REQUIRE_FALSE(rejected);
            REQUIRE(std::get<b::RecordBlockError>(rejected.error()) == b::RecordBlockError::WRONG_CONTEXT);
            CHECK(wrong.visits == work.visits);
            CHECK(wrong.textUnits == work.textUnits);
            CHECK(wrong.bytes == work.bytes);
            CHECK(foreign->used.load() == 0);
            CHECK(foreign->peak.load() == 0);
            CHECK(child->used.load() == before);
            CHECK(child->peak.load() == previousPeak);
            auto exhausted = work;
            exhausted.bytes = 0;
            auto limited = a::detail::projectFundedReceiverRecord(plan, record, exhausted, {child, fixed});
            REQUIRE_FALSE(limited);
            REQUIRE(std::get<a::ReceiverError>(std::get<a::ReceiverProjectionFailure>(limited.error())) ==
                    a::ReceiverError::WORK_LIMIT);
            CHECK(child->used.load() == before);
            auto loan = b::RecordByteReservation::adopt(child, 0);
            q::detail::CandlePacketCredit credit{loan, 0};
            const q::detail::CandleFunding funding{child, fixed, packetFunded ? &credit : nullptr};

            if (packetFunded) {
                auto priceWork = projectionTurn();
                const auto price = a::detail::priceReceiverRecord(plan, record, priceWork, funding);

                if (!price) {
                    REQUIRE(std::holds_alternative<b::RecordBlockError>(price.error()));
                    refusal = std::get<b::RecordBlockError>(price.error());

                    return false;
                }

                REQUIRE(price->size == 1);
                REQUIRE(price->bytes > 0);
                REQUIRE(loan.size() == price->peak);
                REQUIRE(child->used.load() == before + loan.size());
            }

            auto result = a::detail::projectFundedReceiverRecord(plan, record, work, funding);

            if (!result) {
                REQUIRE(std::holds_alternative<b::RecordBlockError>(result.error()));
                refusal = std::get<b::RecordBlockError>(result.error());

                return false;
            }

            refusal.reset();
            REQUIRE(result->size == 1);
            prepared = std::get<q::Candle>(std::move(result->values[0].value));

            return true;
        }

        void commit(m::detail::QueuePreOfferCommit &token) noexcept override {
            if (token.consume())
                ++commits;
        }

        void abort() noexcept override {
            ++aborts;
            prepared.reset();
        }
    };
    enum class Mode { MEASURE, SHORT, EXACT };
    std::size_t fee = 0;

    for (auto mode : {Mode::MEASURE, Mode::SHORT, Mode::EXACT}) {
        auto standard = q::defaultCandleSchema(SCHEMA_LIMITS);
        REQUIRE(standard);
        auto record = standard->records()[0];
        record.name = u"Candle{=m,price=bid}";
        auto local = c::LocalSchema::create(std::span(&record, 1), SCHEMA_LIMITS, c::LocalProfile::BINARY_FIELDS_V1);
        REQUIRE(local);
        auto graph = fixture(std::move(*local), true, false);
        auto observer = std::make_shared<Observer>();
        const a::PreparedSubscriptionBinding route{0, a::PreparedEventKind::CANDLE, MAPPING_LIMITS, {128, 128, 256}};
        const auto fixed =
            a::detail::registrationAdapterBytes(false) + a::detail::registrationRouteBytes(graph.local, route);
        const auto capacity = mode == Mode::MEASURE ? 1024 * 1024 : fixed + fee - (mode == Mode::SHORT ? 1 : 0);
        a::detail::ReceiverGrants grants{std::make_shared<b::RecordByteState>(capacity), {}};
        a::detail::ReceiverGrantOpen admission{grants};
        auto preparation = std::make_shared<Preparation>();
        preparation->packetFunded = packetFunded;
        preparation->child = grants.callback;
        preparation->foreign = std::make_shared<b::RecordByteState>(capacity);
        preparation->fixed = fixed;
        auto queueWork = turn();
        a::ReceiverWork receiverWork{100000, 1000000};
        const a::detail::ReceiverPlan *plan = nullptr;
        auto opened = a::detail::openObservedSubscriptionReceiver(
            graph.queue, graph.local, graph.family, c::SubscriptionSelectorPolicy::EXACT_ONLY, std::span(&route, 1),
            observer, {1, 128, 128}, clientLimits(), receiverWork, queueWork, &plan, preparation, &admission);
        REQUIRE(opened);
        auto handle = std::move(*opened);
        preparation->expectedPlan = plan;
        REQUIRE(grants.callback->used.load() == fixed);
        const c::SubscriptionRequest desired{{graph.local.recordContext(0), physical},
                                             std::numeric_limits<std::int64_t>::min()};
        auto submit = submitTurn();
        auto ticket = handle.replace(std::span(&desired, 1), submit);
        REQUIRE(ticket);
        until(graph, [&] {
            return ticket->result().has_value() && handle.state() == m::QueueClientState::ACTIVE;
        });
        std::optional<q::CandleSymbol> application;
        observer->action = [&](const a::SubscriptionBatch &batch) {
            REQUIRE(preparation->commits == observer->callbacks);
            REQUIRE(preparation->prepared);
            auto &candle = *preparation->prepared;
            REQUIRE(candle.eventSymbol);
            CHECK(candle.eventSymbol->getSymbol() == expected.getSymbol());
            CHECK(candle.eventSymbol->getDataType() == expected.getDataType());
            CHECK(candle.eventSymbol->getPrice() == expected.getPrice());
            CHECK(candle.eventSymbol->getPeriod() == expected.getPeriod());
            CHECK(candle.index == index);
            CHECK((candle.eventFlags & 2) == (observer->callbacks == 1 ? 0 : 2));
            const auto charged = grants.callback->used.load();
            auto logical = projectionTurn();
            auto legacy = batch.projectAll(0, logical);
            REQUIRE(legacy);
            CHECK(std::get<q::Candle>(legacy->values[0].value).eventSymbol == candle.eventSymbol);
            CHECK(grants.callback->used.load() == charged);
            application = candle.eventSymbol;
            preparation->prepared.reset();

            return m::BatchAction::CONTINUE;
        };
        std::optional<b::RecordByteReservation> occupied;

        if (mode == Mode::EXACT)
            occupied.emplace(grants.callback, 1);

        std::vector<c::FieldValue> fields(record.fields.size(), c::FieldValue{c::SerialFieldType::COMPACT_INT, 0});
        fields[0].raw = 7;
        fields[1].raw = 3;
        send(graph, {{0, index, SNAPSHOT_BEGIN | SNAPSHOT_END, {}, std::move(fields)}}, physical);
        stageBatch(graph, handle, 1);
        until(graph, [&] {
            return preparation->attempts > 0;
        });

        if (mode != Mode::MEASURE) {
            REQUIRE(preparation->refusal);
            CHECK(*preparation->refusal ==
                  (mode == Mode::SHORT ? b::RecordBlockError::CAPACITY_EXCEEDED : b::RecordBlockError::WOULD_BLOCK));
            CHECK(preparation->commits == 0);
            CHECK(observer->callbacks == 0);
            CHECK(preparation->aborts > 0);
            CHECK(graph.queue.resources(handle)->queuedRecords == 1);
            occupied.reset();
        }

        if (mode != Mode::SHORT) {
            until(graph, [&] {
                return observer->callbacks == 1;
            });

            if (mode == Mode::MEASURE) {
                fee = grants.callback->peak.load() - fixed;
                REQUIRE(fee > 0);
            }

            application.reset();
            REQUIRE(grants.callback->used.load() == fixed);
            std::vector<c::FieldValue> removal{{c::SerialFieldType::LONG, index}};
            send(graph, {{0, index, 2, {}, std::move(removal)}}, physical);
            until(graph, [&] {
                return observer->callbacks == 2;
            });
            CHECK(graph.queue.resources(handle)->queuedRecords == 0);
        }

        handle.requestStop(m::StopMode::ABORT);
        until(graph, [&] {
            return handle.state() == m::QueueClientState::TERMINAL;
        });

        if (application) {
            CHECK(application->getBaseSymbol() == u"LONG-CANDLE");
            CHECK(application->getDataType().getValue() == u"custom-market");
        }
    }
}

TEST_CASE("record byte loan grows trims and transfers a live slice across threads") {
    using namespace c::detail;
    const auto child = std::make_shared<RecordByteState>(100);
    auto ticket = RecordByteReservation::adopt(child, 0);
    REQUIRE(ticket.tryGrowTo(90));
    CHECK(ticket.tryGrowTo(89).error() == RecordBlockError::INVALID_RANGE);
    CHECK(ticket.trimTo(91).error() == RecordBlockError::INVALID_RANGE);
    CHECK(ticket.split(91).error() == RecordBlockError::INVALID_RANGE);
    CHECK(ticket.tryGrowTo(101).error() == RecordBlockError::CAPACITY_EXCEEDED);
    auto detached = ticket.split(40);
    REQUIRE(detached);
    CHECK(ticket.size() == 50);
    CHECK(child->used.load() == 90);
    CHECK(child->peak.load() == 90);
    CHECK(child->tryReserve(11).error() == RecordBlockError::WOULD_BLOCK);
    REQUIRE(ticket.trimTo(30));
    CHECK(child->used.load() == 70);
    std::thread release([part = std::move(*detached)]() mutable {
        part = {};
    });
    release.join();
    CHECK(child->used.load() == 30);
    CHECK(detached->size() == 0);
    CHECK(detached->tryGrowTo(1).error() == RecordBlockError::INVALID_RANGE);
    ticket = {};
    CHECK(child->used.load() == 0);
}

TEST_CASE("funded generic retain prepays the final FIFO prefix and releases the physical batch on its last thread") {
    using Refusal = m::detail::RetentionRefusal;
    constexpr std::size_t roomy = 1U << 20;

    struct Probe final : a::detail::ReceiverPreOffer {
        std::size_t rows = 0, backing = 0;

        std::expected<bool, m::QueueFailure> prepare(const a::detail::ReceiverPlan &,
                                                     const m::detail::QueuePreOfferSelection &selection,
                                                     m::QueueWork &) override {
            rows = selection.records().size();
            backing = selection.backingBytes();

            return true;
        }

        void commit(m::detail::QueuePreOfferCommit &token) noexcept override {
            (void)token.consume();
        }

        void abort() noexcept override {
        }
    };

    auto deliver = [&](std::size_t capacity, std::size_t inputRows, std::size_t expectedRows, bool occupy = false,
                       bool observe = false) {
        m::OwnedMuxBatch detached;
        m::MuxHandle outcome;
        c::detail::RecordByteBudget child(capacity);
        auto registry = std::make_shared<m::detail::RetainedRegistry>();
        registry->child = child.state();
        std::size_t firstBytes = 0;
        {
            auto graph = fixture();
            auto observer = std::make_shared<Observer>();
            auto probe = observe ? std::make_shared<Probe>() : nullptr;
            a::detail::ReceiverGrants grants{c::detail::RecordByteBudget(roomy).state(), child.state(), registry};
            a::detail::ReceiverGrantOpen open{grants};
            a::ReceiverWork receiverWork{100000, 1000000};
            auto work = turn();
            auto handle = a::detail::openObservedSubscriptionReceiver(
                graph.queue, graph.local, graph.family, c::SubscriptionSelectorPolicy::EXACT_ONLY, {}, observer,
                {4, 64, 128}, clientLimits(), receiverWork, work, nullptr, probe, &open);
            REQUIRE(handle);
            outcome = *handle;
            activate(graph, *handle, {2});

            if (inputRows == 1)
                send(graph, {{2}});
            else
                send(graph, {{2}, {2}});

            stageBatch(graph, *handle, inputRows);
            observer->action = [&](const a::SubscriptionBatch &view) {
                firstBytes = child.usedBytes();
                REQUIRE(firstBytes > 0);
                detached = view.retain();
                auto copy = detached;
                auto again = view.retain();
                CHECK(copy.records().data() == again.records().data());
                CHECK(child.usedBytes() == firstBytes);

                return m::BatchAction::PAUSE;
            };

            if (occupy) {
                c::detail::RecordByteReservation occupied(child.state(), 1);
                until(graph, [&] {
                    return m::detail::QueueScheduleAccess::retentionRefusal(*handle) == Refusal::OCCUPIED;
                });
                CHECK(observer->callbacks == 0);
                CHECK(graph.queue.resources(*handle)->queuedRecords == inputRows);
                CHECK(child.usedBytes() == 1);
            }

            if (!expectedRows) {
                until(graph, [&] {
                    return handle->terminal().has_value();
                });
                CHECK(m::detail::QueueScheduleAccess::retentionRefusal(*handle) == Refusal::OVERSIZED);
                CHECK(observer->callbacks == 0);
                CHECK(child.usedBytes() == 0);
            } else {
                until(graph, [&] {
                    return observer->callbacks == 1;
                });
                REQUIRE(detached.records().size() == expectedRows);

                if (probe) {
                    CHECK(probe->rows == expectedRows);
                    CHECK(probe->backing > 0);
                }

                CHECK(graph.queue.resources(*handle)->queuedRecords == inputRows - expectedRows);
                CHECK(child.usedBytes() == firstBytes);
                observer->batches.clear();
                handle->requestStop(m::StopMode::ABORT);
                until(graph, [&] {
                    return handle->terminal().has_value();
                });
                CHECK(grants.callback->used.load() == 0);
            }
        }
        CHECK(m::detail::QueueScheduleAccess::retentionRefusal(outcome) ==
              (expectedRows ? Refusal::NONE : Refusal::OVERSIZED));

        if (expectedRows) {
            CHECK(detached.records().front().symbol == u"SYM");
            CHECK(child.usedBytes() == firstBytes);
            std::thread finalOwner([value = std::move(detached)]() mutable {
                value = {};
            });
            finalOwner.join();
            CHECK(child.usedBytes() == 0);
            CHECK(registry->active.load().expired());
        }

        return firstBytes;
    };
    const auto single = deliver(roomy, 1, 1);
    REQUIRE(single > 0);
    CHECK(deliver(single, 1, 1) == single);
    CHECK(deliver(single, 1, 1, true) == single);
    CHECK(deliver(single - 1, 1, 0) == 0);
    const auto full = deliver(roomy, 2, 2);
    REQUIRE(full > single);
    CHECK(deliver(full - 1, 2, 1, false, true) < full);
}
