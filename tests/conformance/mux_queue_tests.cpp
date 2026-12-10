// Copyright (c) 2026 ttldtor.
// SPDX-License-Identifier: BSL-1.0
#include "mux_native_family_fixture.hpp"
#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#ifdef ORG_TTLDTOR_QDCXX_MUX_QUEUE_HAS_FEED
#    include "../../src/api/callback_execution.hpp"
#    include "../../src/api/feed_internal.hpp"
#    include "../../src/api/publisher_delivery.hpp"
#    include "../../src/api/subscription_observer.hpp"
#endif
#include "../../src/core/delivery_statistics.hpp"
#include "../../src/core/shared_record_block.hpp"
#include "../../src/events/derived_order_sources.hpp"
#include "../../src/mux/publisher_stream_batch.hpp"
#include "../../src/mux/queue_replace.hpp"
#include "../../src/mux/queue_schedule.hpp"
#include "../../src/protocol/local_event_owner.hpp"
#include "../../src/protocol/shared_record_access.hpp"
#include "../../src/protocol/stripe_event_access.hpp"
#include "mux_retained_escrow_fixture.hpp"
#include "qd/encoding/compact.hpp"
#include "qd/encoding/utf_char.hpp"
#include "qd/encoding/utf_string.hpp"
#include "qd/events/event_flags.hpp"
#include "qd/events/market_maker.hpp"
#include "qd/events/profile.hpp"
#include "qd/events/quote.hpp"
#include "qd/mux/demand.hpp"
#include "qd/mux/queue.hpp"
#include "qd/protocol/incoming_subscription.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstdlib>
#include <doctest/doctest.h>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <new>
#include <stdexcept>
#include <string>
#include <thread>
#include <tuple>
#include <vector>

namespace {
namespace c = org::ttldtor::qdcxx::core;
namespace p = org::ttldtor::qdcxx::protocol;
namespace s = org::ttldtor::qdcxx::collectors;
namespace e = org::ttldtor::qdcxx::encoding;
namespace m = org::ttldtor::qdcxx::mux;
namespace q = org::ttldtor::qdcxx::events;

/** Explicit protocol turn.
 * @return Finite admission credits.
 */
p::LiveWork liveTurn() {
    return {10000, 10000000, 10000000, 10000000};
} /** Configure complete native live admission, independent of tape lifetime quotas.
   * @return Explicit supported binary profile limits.
   */

p::LiveLimits liveLimits() {
    p::LiveLimits result{};
    result.frame = {8192, 8201};
    result.protocol = {128, 64, {8192, 1024}, 16384};
    result.descriptions = {8192, 32, 32, 256, {8192, 1024}, 8192};
    result.context = {{16, 128, 256, 128, 16384}, 32, {512, 1024, 16384}};
    result.data = {8192, 64,   512,   64,    512,   8192, {8192, 128, 128}, {8192, 1024}, 8192, 8192, 8192,
                   8192, 8192, 16384, 16384, 16384, 64};
    result.residentBytes = 4 * 1024 * 1024;
    result.owners = 128;
    result.snapshotBytes = 65536;
    result.scratchBytes = 65536;
    result.eventBytes = 262144;
    result.outputBytes = 8192;
    result.credentials = p::LiveCredentialPolicy::CREDENTIAL_FREE_PLAIN;
    result.fieldTime = p::FieldTimePolicy::DISABLED;
    result.events = p::DataEventPolicy::BINARY_CATALOG_V1;
    result.historySnapshot = true;
    result.data.processedRecords = 256;
    result.data.emittedRecords = 256;
    result.data.emittedValues = 2048;

    return result;
}

/** Build the selected production-observation record shape with fresh native provenance.
 * @return Validated immutable schema with explicit high/low raw time words.
 */
c::LocalSchema schema() {
    const c::LocalRecord records[]{{0,
                                    u"Oracle#ONE",
                                    true,
                                    {{8}, {8}, {8}},
                                    {{u"TimeHigh", 0}, {u"TimeLow", 1}, {u"Value", 2}},
                                    c::IndexedTimePairInt32{0, 1}},
                                   {1,
                                    u"Oracle#TWO",
                                    true,
                                    {{8}, {8}, {8}},
                                    {{u"TimeHigh", 0}, {u"TimeLow", 1}, {u"Value", 2}},
                                    c::IndexedTimePairInt32{0, 1}}};
    auto result = c::LocalSchema::create(records, {2, 6, 6, 32, 256}, c::LocalProfile::BINARY_FIELDS_V1);
    REQUIRE(result);

    return std::move(*result);
}

/** Append canonical compact-long bytes.
 * @param bytes Test-owned payload.
 * @param value Raw signed value.
 */
void number(std::vector<std::byte> &bytes, std::int64_t value) {
    std::array<std::byte, 9> buffer{};
    const auto result = e::writeCompactLong(value, buffer);
    bytes.insert(bytes.end(), buffer.begin(), buffer.begin() + static_cast<std::ptrdiff_t>(result.written));
}

/** Append exact UTFString bytes.
 * @param bytes Test-owned payload.
 * @param value Borrowed non-null UTF-16 text.
 */
void text(std::vector<std::byte> &bytes, std::u16string_view value) {
    std::array<std::byte, 8192> buffer{};
    const auto result = e::writeUtfString(value, buffer, {8192, 1024});
    REQUIRE(result.status == e::Status::OK);
    bytes.insert(bytes.end(), buffer.begin(), buffer.begin() + static_cast<std::ptrdiff_t>(result.written));
}

/** Wrap a complete canonical envelope.
 * @param type Exact message identity.
 * @param payload Complete message payload.
 * @return Owned wire frame.
 */
std::vector<std::byte> frame(std::int32_t type, std::span<const std::byte> payload) {
    std::vector<std::byte> body;
    number(body, type);
    body.insert(body.end(), payload.begin(), payload.end());
    std::vector<std::byte> bytes;
    number(bytes, static_cast<std::int64_t>(body.size()));
    bytes.insert(bytes.end(), body.begin(), body.end());

    return bytes;
}

/** Prepare modern peer capability metadata, without clocks or sockets.
 * @param duplex Also admit DATA output to the peer for deterministic publisher composition.
 * @return Canonical DESCRIBE_PROTOCOL frame advertising all three DATA families.
 */
std::vector<std::byte> ready(bool duplex = false) {
    std::vector<std::byte> payload{std::byte{'D'}, std::byte{'X'}, std::byte{'P'}, std::byte{'3'}};
    number(payload, 0);
    number(payload, 3);
    number(payload, 15);
    text(payload, u"STREAM_DATA");
    number(payload, 0);
    number(payload, 10);
    text(payload, u"TICKER_DATA");
    number(payload, 0);
    number(payload, 20);
    text(payload, u"HISTORY_DATA");
    number(payload, 0);
    number(payload, duplex ? 3 : 0);

    if (duplex) {
        constexpr std::array<std::pair<std::int32_t, std::u16string_view>, 3> messages{
            {{10, u"TICKER_DATA"}, {15, u"STREAM_DATA"}, {20, u"HISTORY_DATA"}}};

        for (const auto &[id, name] : messages) {
            number(payload, id);
            text(payload, name);
            number(payload, 0);
        }
    }

    return frame(1, payload);
}

/** Build one exact peer description with an explicit sparse sender identity.
 * @param id Directional peer sender ID.
 * @param local Local record identity selecting the exact name.
 * @return Complete canonical DESCRIBE_RECORDS frame.
 */
std::vector<std::byte> description(std::int32_t id, std::int32_t local) {
    std::vector<std::byte> payload;
    number(payload, id);
    text(payload, local == 0 ? u"Oracle#ONE" : u"Oracle#TWO");
    number(payload, 3);

    for (const auto name : {u"TimeHigh", u"TimeLow", u"Value"}) {
        text(payload, name);
        number(payload, 8);
    }

    return frame(2, payload);
}

/** One synthetic source tuple shared with production collector observations. */
struct Input {
    std::int32_t record;        ///< Local record identity, mapped explicitly to a peer sender ID.
    std::u16string_view symbol; ///< Exact requested or unsolicited symbol.
    std::int64_t time;          ///< Raw signed64 record time, never milliseconds.
    std::int32_t value;         ///< Compact field payload.
    std::int32_t flags = 0;     ///< Exact raw source flags.
};

/** Compose selected source tuples through actual symbol/compact codecs.
 * @param inputs Complete ordered records.
 * @param type Exact data family, STREAM_DATA by default.
 * @return Whole native admission frame.
 */
std::vector<std::byte> data(std::span<const Input> inputs, std::int32_t type = 20) {
    std::vector<std::byte> payload;

    for (const auto &input : inputs) {
        payload.push_back(std::byte{0xf9});
        number(payload, input.flags);
        payload.push_back(std::byte{0xfd});
        number(payload, static_cast<std::int64_t>(input.symbol.size()));

        for (const auto unit : input.symbol) {
            std::array<std::byte, 4> bytes{};
            const auto written = e::writeUtfChar(unit, bytes).written;
            payload.insert(payload.end(), bytes.begin(), bytes.begin() + static_cast<std::ptrdiff_t>(written));
        }

        number(payload, input.record == 0 ? 41 : 7);

        if ((input.flags & 2) != 0) {
            REQUIRE(input.value == 0); // QTP REMOVE materializes ordinary defaults.
            number(payload, input.time);
            continue;
        }

        const auto bits = std::bit_cast<std::uint64_t>(input.time);
        number(payload, std::bit_cast<std::int32_t>(static_cast<std::uint32_t>(bits >> 32)));
        number(payload, std::bit_cast<std::int32_t>(static_cast<std::uint32_t>(bits)));
        number(payload, input.value);
    }

    return frame(type, payload);
}

/** Admit a whole expected-success frame using the real live protocol driver.
 * @param session Native complete-frame owner.
 * @param bytes Complete input envelope.
 * @return Admitted immutable owner, never a manually fabricated view.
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

/** Prepare a real epoch using the selected local schema identity.
 * @param source Immutable schema, copied with preserved provenance for transfer.
 * @param bounds Explicit actual admission profile, including the large quantum case.
 * @param publisherIds Use outgoing local IDs0/1 and leave incoming descriptions to the real peer.
 * @return Ready native session; ordinary sparse source sessions include their incoming descriptions.
 */
p::LiveSession session(const c::LocalSchema &source, p::LiveLimits bounds = liveLimits(), bool publisherIds = false) {
    auto copied = source;
    const p::OutgoingRecord declarations[]{
        {publisherIds ? 0 : 41, 0, u"Oracle#ONE", {{u"TimeHigh", 8, 0}, {u"TimeLow", 8, 1}, {u"Value", 8, 2}}},
        {publisherIds ? 1 : 7, 1, u"Oracle#TWO", {{u"TimeHigh", 8, 0}, {u"TimeLow", 8, 1}, {u"Value", 8, 2}}}};
    p::SubscriptionWriterWork writerWork{10000, 1000000, 1000000, 1000000};
    auto writer = p::SubscriptionWriter::create(source, declarations, {{16, 128, 256, 128, 16384}, 16, 128, 128, 16384},
                                                {8192, 8201, 512, 1024, {8192, 1024}, 65536, 65536, 128}, writerWork);
    REQUIRE(writer);
    auto work = liveTurn();
    auto result = p::LiveSession::create(std::move(copied), std::move(*writer), bounds, work);
    REQUIRE(result);
    (void)admit(*result, ready());

    if (!publisherIds) {
        (void)admit(*result, description(41, 0));
        (void)admit(*result, description(7, 1));
    }

    return std::move(*result);
}

/** Explicit independent owner turn; no production defaults.
 * @return Work for one deterministic test turn.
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

/** Explicit producer turn.
 * @return Finite copy credits.
 */
m::QueueSubmitWork submitTurn() {
    return {10000, 1000000, 1000000, 1000000};
}

/** Actual desired capacities.
 * @return Bounded old+candidate scope.
 */
c::SubscriptionLimits desiredLimits() {
    return {16, 32, 128, 4096, 64, 8192, 64};
}

/** Actual MUX limits.
 * @return Four fixed clients and finite snapshots.
 */
m::MuxLimits muxLimits() {
    return {16, 4, 32, 32, 128, 4096, 64, 4 * 1024 * 1024};
}

/** Explicit aggregate queue profile.
 * @return Reserved capacity including retired generations.
 */
m::QueueLimits queueLimits() {
    return {4, 128, 16, 4, 16, 256, 4 * 1024 * 1024, 64, 1024 * 1024, 32, 64, 8, 16 * 1024 * 1024};
}

/** Explicit individual queue profile.
 * @return Credits for immutable records/ports/composites.
 */
m::ClientLimits clientLimits() {
    return {32, 512 * 1024, 8, 128 * 1024, 4, 128, 128, 1024, 4096, 8192, 4, 8, 64, 4096};
}

/** Actual callback observes scalar values without retaining borrowed spans. */
struct Recorder : m::MuxConsumer {
    explicit Recorder(std::shared_ptr<c::detail::DeliveryStatisticsState> statistics = {})
        : MuxConsumer(std::move(statistics)) {
    }

    std::vector<std::int64_t> values;               ///< Deep copied observation only.
    std::vector<std::int32_t> flags;                ///< Produced flags.
    std::vector<std::optional<std::int64_t>> times; ///< Actual optional raw index.
    bool pause = false, throws = false;             ///< Controlled finite user behavior.
    std::function<void()> action;                   ///< Optional caller-created callback action.
    std::vector<m::OwnedMuxBatch> retained;         ///< Explicit owning values.
    bool retain = false;                            ///< Hold copies after return.

    m::BatchAction onBatch(const m::BorrowedMuxBatch &batch) override {
        for (const auto &r : batch.records()) {
            REQUIRE(r.typedValues.size() == 3);
            values.push_back(r.typedValues[2].raw);
            flags.push_back(r.eventFlags);
            times.push_back(r.rawTime);
        }

        if (retain)
            retained.push_back(batch.retain());

        if (action)
            action();

        if (throws)
            throw std::runtime_error("controlled");

        return pause ? m::BatchAction::PAUSE : m::BatchAction::CONTINUE;
    }
};

/** Independent source plus one family owner. */
struct Fixture {
    c::LocalSchema schema;
    p::LiveSession live;
    m::MuxQueue queue;
    c::SubscriptionFamily family;
};

/** Create an actual complete graph.
 * @param family Immutable contract.
 * @param bounds Aggregate queue maxima.
 * @param sourceBounds Independent STREAM collector storage and resource policy.
 * @return Real source/actual collector/queue composition.
 */
Fixture fixture(c::SubscriptionFamily family, m::QueueLimits bounds = queueLimits(),
                s::StreamLimits sourceBounds = {8, 256, 4 * 1024 * 1024, 8 * 1024 * 1024}) {
    auto local = schema();
    auto live = session(local);
    auto work = turn();
    std::expected<m::MuxQueue, m::QueueFailure> q = std::unexpected(m::QueueFailure{m::QueueError::INVALID_STATE, {}});

    if (family == c::SubscriptionFamily::STREAM)
        q = m::MuxQueue::createStream(local, muxLimits(), desiredLimits(), sourceBounds, bounds, work);
    else if (family == c::SubscriptionFamily::TICKER)
        q = m::MuxQueue::createTicker(local, muxLimits(),
                                      {4, 32, 64, 4 * 1024 * 1024, 16 * 1024 * 1024, desiredLimits()}, {false, 100},
                                      bounds, work);
    else
        q = m::MuxQueue::createHistory(
            local, muxLimits(),
            {32, 256, 128, 64, 4 * 1024 * 1024, 4, 128, 64, 4 * 1024 * 1024, 32 * 1024 * 1024, desiredLimits()},
            {false, 100, 10000}, bounds, work);

    REQUIRE(q);

    return {std::move(local), std::move(live), std::move(*q), family};
}

/** Activate empty desired callback registration.
 * @param f Actual graph.
 * @param consumer Caller callback.
 * @param limits Per-client maxima.
 * @return Public producer-safe handle.
 */
m::MuxHandle open(Fixture &f, const std::shared_ptr<m::MuxConsumer> &consumer,
                  m::ClientLimits limits = clientLimits()) {
    auto work = turn();
    auto result = f.queue.open(limits, consumer, work);
    REQUIRE(result);

    return std::move(*result);
}

/** Pump finite deterministic turns until an observable condition.
 * @param f Actual graph.
 * @param ready Public condition.
 */
void until(Fixture &f, const std::function<bool()> &ready) {
    for (unsigned i = 0; i < 20000; ++i) {
        if (ready())
            return;

        auto work = turn();
        auto result = f.queue.progress(work);
        INFO("progress error=", result ? -1 : static_cast<int>(result.error().error));
        REQUIRE(result);
    }

    FAIL("bounded deterministic owner progress did not reach condition");
}

/** Stop at authoritative command completion before its later derived source synchronization.
 * @param f Actual deterministic owner graph.
 * @param ticket Accepted bounded command completion.
 */
void applyBeforeSourceSync(Fixture &f, m::MuxCommandTicket &ticket) {
    for (unsigned attempt = 0; attempt < 1000 && !ticket.result(); ++attempt) {
        auto work = turn();
        work.operations = 1;
        auto result = f.queue.progress(work);
        REQUIRE((result || result.error().error == m::QueueError::WORK_LIMIT));
    }

    REQUIRE(ticket.result());
    REQUIRE(ticket.result()->status == m::CommandStatus::APPLIED);
}

/** Apply desired interest and synchronize its actual view.
 * @param f Actual graph.
 * @param h Public registration.
 * @param bound Inclusive raw HISTORY bound.
 */
void add(Fixture &f, m::MuxHandle &h, std::int64_t bound = 0) {
    const c::SubscriptionRequest request{{f.schema.recordContext(0), u"ALPHA"},
                                         f.family == c::SubscriptionFamily::HISTORY ? std::optional<std::int64_t>{bound}
                                                                                    : std::nullopt};
    auto sw = submitTurn();
    auto ticket = h.add(std::span(&request, 1), sw);
    REQUIRE(ticket);
    until(f, [&] {
        return ticket->result().has_value();
    });
    REQUIRE(ticket->result()->status == m::CommandStatus::APPLIED);
    until(f, [&] {
        return h.state() == m::QueueClientState::ACTIVE;
    });
}

/** Admit the whole event after fair owner readiness, optionally leaving callback selection deferred. */
void submitEvent(Fixture &f, p::LiveEvent event, bool deferCallbacks) {
    for (unsigned i = 0; i < 20000; ++i) {
        auto w = turn();
        auto result = f.queue.admit(std::move(event), w);

        if (result)
            return;

        REQUIRE(result.error().error == m::QueueError::BUSY);
        auto next = deferCallbacks ? f.queue.progressWithoutCallbacks(w) : f.queue.progress(w);
        REQUIRE(next);
    }

    FAIL("source admission never became ready");
}

/** Admit one complete actual source frame after fair owner readiness.
 * @param f Actual graph.
 * @param records Ordered source tuples.
 * @param deferCallbacks Keep ready records queued while waiting for source readiness.
 */
void send(Fixture &f, std::initializer_list<Input> records, bool deferCallbacks = false) {
    const auto type =
        f.family == c::SubscriptionFamily::STREAM ? 15 : (f.family == c::SubscriptionFamily::TICKER ? 10 : 20);
    submitEvent(f, admit(f.live, data(std::span<const Input>(records.begin(), records.size()), type)), deferCallbacks);
}

/** Build a real private flat source batch with the fixture's three compact fields. */
p::LiveEvent flatEvent(const c::LocalSchema &schema, p::detail::LocalEventOwner &source, std::int64_t value = 10,
                       bool separateBatches = false, std::int64_t increment = 0) {
    const std::array fields{c::FieldValueView{c::SerialFieldType::COMPACT_INT, 0, {}, {}},
                            c::FieldValueView{c::SerialFieldType::COMPACT_INT, 1, {}, {}},
                            c::FieldValueView{c::SerialFieldType::COMPACT_INT, value, {}, {}}};

    struct Row {
        std::u16string_view symbol;
        std::span<const c::FieldValueView> fields;
    };

    auto secondFields = fields;
    secondFields[2].raw += increment;
    const std::array input{Row{u"ALPHA", fields}, Row{u"ALPHA", secondFields}};
    const auto batch = c::detail::SharedRecordPayload::copyBatch(std::span<const Row>(input));
    auto liveWork = liveTurn();
    std::array<p::detail::LocalStreamRow, 2> rows;

    for (std::size_t i = 0; i < rows.size(); ++i) {
        auto payload = c::detail::SharedRecordPayload::row(batch, i);

        if (separateBatches) {
            const auto single = c::detail::SharedRecordPayload::copyBatch(std::span<const Row>(input).subspan(i, 1));
            payload = c::detail::SharedRecordPayload::row(single, 0);
        }

        rows[i] = {0, schema.recordContext(0), payload->symbol(), payload->fields(), std::move(payload)};
    }

    auto event = source.stream(rows, liveWork, true);
    REQUIRE(event);

    return std::move(*event);
}

p::LiveEvent flatEvent(const c::LocalSchema &schema) {
    auto work = liveTurn();
    auto source = p::detail::LocalEventOwner::create(liveLimits(), work);
    REQUIRE(source);

    return flatEvent(schema, *source);
}

/** Observe a scoped actual HISTORY range.
 * @param f Graph.
 * @param h Current registration.
 * @return Detached actual diagnostics plus downstream guards.
 */
m::QueueRangeStatus range(Fixture &f, const m::MuxHandle &h) {
    auto w = turn();
    auto r = f.queue.rangeStatus(h, {f.schema.recordContext(0), u"ALPHA"}, w);
    REQUIRE(r);

    return std::move(*r);
}
} // namespace

TEST_CASE("grouped replacement leaves all queue revisions and mappings intact on late refusal") {
    auto ticker = fixture(c::SubscriptionFamily::TICKER);
    auto stream = fixture(c::SubscriptionFamily::STREAM);
    auto history = fixture(c::SubscriptionFamily::HISTORY);
    const auto statistics = std::make_shared<c::detail::DeliveryStatisticsState>();
    const auto consumer = std::make_shared<Recorder>(statistics);
    auto th = open(ticker, consumer);
    auto sh = open(stream, consumer);
    auto hh = open(history, consumer);
    const std::array owners{&ticker, &stream, &history};
    const std::array handles{&th, &sh, &hh};

    for (std::size_t i = 0; i < owners.size(); ++i)
        until(*owners[i], [&] {
            return handles[i]->state() == m::QueueClientState::ACTIVE;
        });

    const c::SubscriptionRequest ts{{ticker.schema.recordContext(0), u"ALPHA"}, {}};
    const c::SubscriptionRequest ss{{stream.schema.recordContext(0), u"ALPHA"}, {}};
    const c::SubscriptionRequest hs{{history.schema.recordContext(0), u"ALPHA"}, 0};
    const std::array before{ticker.queue.revision(), stream.queue.revision(), history.queue.revision()};
    std::array work{turn(), turn(), turn()};
    auto invalid = hs;
    invalid.historyBound.reset();
    std::array input{m::detail::QueueReplacement{&ticker.queue, &th, std::span(&ts, 1), &work[0]},
                     m::detail::QueueReplacement{&stream.queue, &sh, std::span(&ss, 1), &work[1]},
                     m::detail::QueueReplacement{&history.queue, &hh, std::span(&invalid, 1), &work[2]}};
    REQUIRE_FALSE(m::detail::QueueReplaceAccess::replace(input, 1, 1));

    for (std::size_t i = 0; i < owners.size(); ++i) {
        CHECK(owners[i]->queue.revision() == before[i]);
        CHECK(owners[i]->queue.aggregateEntries().empty());
    }

    CHECK(statistics->snapshot().activeSelectors == 0);

    input[2].requests = std::span(&hs, 1);
    work = {turn(), turn(), turn()};
    work[2].history.operations = 0;
    const auto limited = m::detail::QueueReplaceAccess::replace(input, 1, 1);
    REQUIRE_FALSE(limited);
    CHECK(limited.error().error == m::QueueError::WORK_LIMIT);

    for (std::size_t i = 0; i < owners.size(); ++i)
        CHECK(owners[i]->queue.revision() == before[i]);

    CHECK_FALSE(statistics->snapshot().activeDesiredRevision);

    struct StagedAggregates {
        unsigned visits = 0;

        static std::expected<void, m::QueueFailure> inspect(void *state, std::size_t family,
                                                            std::span<const c::SubscriptionRequest> entries) {
            auto &seen = *static_cast<StagedAggregates *>(state);
            ++seen.visits;
            REQUIRE(entries.size() == 1);
            CHECK(entries.front().key.symbol == u"ALPHA");

            if (family == 2)
                return std::unexpected(m::QueueFailure{m::QueueError::ALLOCATION_FAILURE, {}});

            return {};
        }
    } staged;

    work = {turn(), turn(), turn()};
    const auto rejected = m::detail::QueueReplaceAccess::replace(input, 1, 1, StagedAggregates::inspect, &staged);
    REQUIRE_FALSE(rejected);
    CHECK(rejected.error().error == m::QueueError::ALLOCATION_FAILURE);
    CHECK(staged.visits == owners.size());

    for (std::size_t i = 0; i < owners.size(); ++i) {
        CHECK(owners[i]->queue.revision() == before[i]);
        CHECK(owners[i]->queue.aggregateEntries().empty());
    }

    work = {turn(), turn(), turn()};
    REQUIRE(m::detail::QueueReplaceAccess::replace(input, 1, 1));

    for (std::size_t i = 0; i < owners.size(); ++i) {
        CHECK(owners[i]->queue.revision() > before[i]);
        CHECK(owners[i]->queue.aggregateEntries().size() == 1);
    }

    CHECK(statistics->snapshot().activeDesiredRevision == 1);
}

#ifdef ORG_TTLDTOR_QDCXX_MUX_QUEUE_HAS_FEED
TEST_CASE("publisher delivery revokes held and unstarted TICKER and STREAM frames deterministically") {
    namespace a = org::ttldtor::qdcxx::api;

    const std::tuple<c::SubscriptionFamily, bool, bool> paths[]{{c::SubscriptionFamily::TICKER, false, false},
                                                                {c::SubscriptionFamily::STREAM, false, false},
                                                                {c::SubscriptionFamily::STREAM, true, false},
                                                                {c::SubscriptionFamily::STREAM, false, true}};

    for (const auto &[family, ranges, paidMask] : paths) {
        SUBCASE(family == c::SubscriptionFamily::TICKER ? "TICKER"
                : paidMask                              ? "STREAM paid mask"
                : ranges                                ? "STREAM ranges"
                                                        : "STREAM rows") {
            auto f = fixture(family);
            constexpr auto PAID_ROWS = a::detail::MAX_STREAM_WINDOW_ROWS + 1;
            c::detail::RecordByteBudget physical(a::detail::Delivery::allocationBytes(PAID_ROWS));
            auto delivery = std::make_shared<a::detail::Delivery>();

            if (paidMask) {
                auto allocated = a::detail::Delivery::create(PAID_ROWS, physical.state());
                REQUIRE(allocated);
                delivery = std::move(*allocated);
            }

            auto work = turn();
            auto limits = clientLimits();
            limits.compactRecordArena = family == c::SubscriptionFamily::STREAM;
            auto opened = limits.compactRecordArena
                              ? m::detail::QueueScheduleAccess::openPublisherStream(f.queue, limits, delivery, work)
                              : f.queue.open(limits, delivery, work);
            REQUIRE(opened);
            auto handle = std::move(*opened);
            const c::SubscriptionRequest requests[]{{{f.schema.recordContext(0), u"ALPHA"}, {}},
                                                    {{f.schema.recordContext(0), u"BETA"}, {}},
                                                    {{f.schema.recordContext(0), u"GAMMA"}, {}}};
            auto submit = submitTurn();
            const auto added = handle.add(requests, submit);
            REQUIRE(added);
            until(f, [&] {
                return added->result().has_value();
            });
            REQUIRE(added->result()->status == m::CommandStatus::APPLIED);
            until(f, [&] {
                return handle.state() == m::QueueClientState::ACTIVE;
            });

            if (ranges) {
                auto liveWork = liveTurn();
                auto source = p::detail::LocalEventOwner::create(liveLimits(), liveWork);
                REQUIRE(source);

                for (std::size_t i = 0; i < std::size(requests); ++i) {
                    const std::array fields{
                        c::FieldValueView{c::SerialFieldType::COMPACT_INT, 0},
                        c::FieldValueView{c::SerialFieldType::COMPACT_INT, 1},
                        c::FieldValueView{c::SerialFieldType::COMPACT_INT, static_cast<std::int64_t>((i + 1) * 10)}};
                    std::array row{
                        p::detail::LocalStreamRow{0, f.schema.recordContext(0), requests[i].key.symbol, fields}};
                    auto block =
                        c::detail::SharedRecordPayload::copyBatch(std::span<const p::detail::LocalStreamRow>(row));
                    row[0].shared = c::detail::SharedRecordPayload::row(block, 0);
                    row[0].fields = row[0].shared->fields();
                    auto event = source->stream(row, liveWork, true);
                    REQUIRE(event);
                    submitEvent(f, std::move(*event), true);
                }
            } else {
                send(f, {{0, u"ALPHA", 1, 10}, {0, u"BETA", 1, 20}, {0, u"GAMMA", 1, 30}}, true);
            }

            constexpr unsigned MAX_ROUTE_TURNS = 100;

            for (unsigned i = 0; i < MAX_ROUTE_TURNS && f.queue.resources(handle)->queuedRecords != 3; ++i) {
                work = turn();
                REQUIRE(f.queue.progressWithoutCallbacks(work));
            }

            REQUIRE(f.queue.resources(handle)->queuedRecords == 3);
            REQUIRE(delivery->size() == 0);
            until(f, [&] {
                return delivery->size() == 3;
            });
            REQUIRE(delivery->cursor == 0);

            if (ranges) {
                REQUIRE(delivery->stream.size() == 3);

                for (std::size_t i = 0; i < 3; ++i) {
                    const auto range = delivery->stream.range(i);
                    REQUIRE(range.rows.size() == 1);
                    REQUIRE(range.selection == requests[i].projectionMask);
                    CHECK(range.rows[0].payload->symbol() == requests[i].key.symbol);
                }
            } else {
                REQUIRE(delivery->batch.records()[1].symbol == u"BETA");
            }

            auto sender = session(f.schema, liveLimits(), true);
            auto receiver = session(f.schema, liveLimits(), true);
            (void)admit(sender, ready(true));
            auto protocolWork = liveTurn();
            constexpr std::int32_t OUTPUT_IDS[]{0, 1};
            auto described = sender.describe(OUTPUT_IDS, protocolWork);
            REQUIRE(described);
            (void)admit(receiver, described->bytes());
            described = std::unexpected(p::LiveError::NONE);
            a::EventRegistryWork registryWork;
            const auto registry = a::EventRegistry::builtIn({}, registryWork);
            REQUIRE(registry);
            const std::optional<a::FeedFilter> replacementPolicy =
                a::FeedFilter::Builder(*registry).withCategory(u"permitted", u":Oracle#ONE&(ALPHA,GAMMA)").build();
            CHECK(a::detail::publisherRecordAllowed(replacementPolicy, f.schema, f.schema.recordContext(0), u"ALPHA"));
            CHECK_FALSE(
                a::detail::publisherRecordAllowed(replacementPolicy, f.schema, f.schema.recordContext(0), u"BETA"));
            CHECK_FALSE(
                a::detail::publisherRecordAllowed(replacementPolicy, f.schema, f.schema.recordContext(1), u"ALPHA"));
            std::optional<p::LivePendingOutput> pending;
            auto kind = a::detail::OutputKind::DATA;
            std::size_t outputFamily = family == c::SubscriptionFamily::TICKER ? 0 : 1;
            std::size_t outputEnd = 0;
            std::size_t outputCount = 0;
            const a::detail::DeliveryOutputView output{pending, kind, outputFamily, outputEnd, outputCount};
            std::array<p::LiveDataRecordView, 4> outgoing;
            std::optional<a::PublisherStreamByteLimits> streamBytes;
            bool prefixWritten = false;
            bool partialWritten = false;
            bool preservePrefix = false;
            bool broaderPolicy = false;
            SUBCASE("held tail after a fully written allowed prefix") {
                prefixWritten = true;
            }
            SUBCASE("unaffected composed prefix survives revocation of the held tail") {
                preservePrefix = true;
            }
            SUBCASE("composed frame has not started writing") {
            }
            SUBCASE("composed byte-bounded STREAM frame has not started writing") {
                if (family == c::SubscriptionFamily::STREAM)
                    streamBytes = a::PublisherStreamByteLimits{};
            }
            SUBCASE("restrictive then broader nonnull policy preserves committed revocations") {
                broaderPolicy = true;
            }
            SUBCASE("partially written revoked frame requires retirement") {
                partialWritten = true;
            }

            if (family == c::SubscriptionFamily::STREAM) {
                SUBCASE("partially written byte-bounded STREAM frame requires retirement") {
                    streamBytes = a::PublisherStreamByteLimits{};
                    partialWritten = true;
                }
            }

            std::vector<std::int64_t> delivered;
            std::vector<std::u16string> symbols;
            const auto writeWholeFrame = [&] {
                REQUIRE(pending);
                REQUIRE(pending->pendingBytes().size() == pending->bytes().size());
                const auto event = admit(receiver, pending->pendingBytes());

                for (const auto &record : event.records()) {
                    REQUIRE(record.typedValues.size() == 3);
                    delivered.push_back(record.typedValues[2].raw);
                    symbols.emplace_back(record.symbol);
                }

                REQUIRE(pending->consume(pending->pendingBytes().size()));
                pending.reset();
                delivery->advanceTo(outputEnd);
                a::detail::releaseSuppressedPrefix(*delivery, handle);
            };
            const auto compose = [&](std::size_t rows) {
                auto liveWork = liveTurn();
                auto frame = a::detail::composeDelivery(*delivery, output, sender, outputFamily, f.schema, streamBytes,
                                                        std::span(outgoing).first(rows), liveWork);
                REQUIRE(frame);
                pending = std::move(*frame);
            };
            compose(prefixWritten || preservePrefix ? 1 : outgoing.size());

            if (prefixWritten) {
                REQUIRE(outputCount == 1);
                writeWholeFrame();
                REQUIRE(delivery->cursor == 1);
            } else {
                REQUIRE(outputCount == (preservePrefix ? 1 : 3));
            }

            auto &revoked = delivery->candidateRevocations;
            revoked.reset();
            a::detail::collectDeliveryRevocations(*delivery, replacementPolicy, f.schema, revoked);
            REQUIRE(revoked.count() == 1);
            REQUIRE(revoked[1]);

            if (partialWritten) {
                REQUIRE(pending->consume(1));
                const auto suffix = pending->pendingBytes().size();
                REQUIRE(suffix > 0);
                CHECK(a::detail::revokesPartialOutput(output, *delivery, outputFamily, revoked));
                CHECK(pending->pendingBytes().size() == suffix);
                CHECK_FALSE(delivery->suppressed.any());
                // The worker retires this peer at this decision; no suffix is written or recomposed.
                continue;
            }

            CHECK_FALSE(a::detail::revokesPartialOutput(output, *delivery, outputFamily, revoked));
            work = turn();
            const c::SubscriptionRequest effective[]{requests[0], requests[2]};
            const m::detail::QueueReplacement replacement{&f.queue, &handle, effective, &work};
            REQUIRE(m::detail::QueueReplaceAccess::replace(std::span(&replacement, 1), 2, 1));
            a::detail::applyDeliveryRevocation(*delivery, handle, output, outputFamily, revoked);
            CHECK(delivery->suppressed[1]);

            if (broaderPolicy) {
                REQUIRE_FALSE(pending);         // The first replacement discarded the affected unstarted frame.
                REQUIRE(delivery->cursor == 0); // Its allowed prefix and revoked tail are still held together.
                const std::optional<a::FeedFilter> broader =
                    a::FeedFilter::Builder(*registry)
                        .withCategory(u"permitted", u":Oracle#ONE&(ALPHA,BETA,GAMMA)")
                        .build();
                revoked.reset(); // Only candidate preparation clears revocations, as in the policy worker.
                a::detail::collectDeliveryRevocations(*delivery, broader, f.schema, revoked);
                CHECK_FALSE(revoked.any());

                constexpr unsigned MAX_REPLACEMENT_TURNS = 100;
                std::expected<void, m::QueueFailure> replaced =
                    std::unexpected(m::QueueFailure{m::QueueError::BUSY, {}});

                for (unsigned attempt = 0; attempt < MAX_REPLACEMENT_TURNS && !replaced; ++attempt) {
                    work = turn();
                    const m::detail::QueueReplacement widened{&f.queue, &handle, requests, &work};
                    replaced = m::detail::QueueReplaceAccess::replace(std::span(&widened, 1), 3, 2);

                    if (!replaced) {
                        REQUIRE(replaced.error().error == m::QueueError::BUSY);
                        work = turn();
                        REQUIRE(f.queue.progressWithoutCallbacks(work));
                    }
                }

                REQUIRE(replaced);
                a::detail::applyDeliveryRevocation(*delivery, handle, output, outputFamily, revoked);
                CHECK(delivery->suppressed[1]);
                // The ordinary output path accumulates current-policy revocations into this committed mask.
                a::detail::collectDeliveryRevocations(*delivery, broader, f.schema, delivery->suppressed);
                CHECK(delivery->suppressed[1]);
                CHECK(delivery->suppressed.count() == 1);
            }

            if (preservePrefix) {
                REQUIRE(pending);
                writeWholeFrame();
                REQUIRE(delivery->cursor == 2);
            }

            REQUIRE_FALSE(pending);
            compose(outgoing.size());
            CHECK(outputCount == (prefixWritten || preservePrefix ? 1 : 2));
            CHECK(outputEnd == 3);
            writeWholeFrame();
            CHECK(delivered == std::vector<std::int64_t>{10, 30});
            CHECK(symbols == std::vector<std::u16string>{u"ALPHA", u"GAMMA"});
            CHECK(delivery->size() == 0);
            CHECK(delivery->cursor == 0);
            CHECK_FALSE(delivery->suppressed.any());
        }
    }
}

#endif

TEST_CASE("grouped filter replacement removes forbidden queued TICKER and STREAM tails") {
    for (const auto family : {c::SubscriptionFamily::TICKER, c::SubscriptionFamily::STREAM}) {
        CAPTURE(family);
        auto f = fixture(family);
        auto changed = std::make_shared<Recorder>();
        auto keeper = std::make_shared<Recorder>();
        auto selected = open(f, changed);
        auto independent = open(f, keeper);
        const c::SubscriptionRequest requested[]{{{f.schema.recordContext(0), u"ALPHA"}, {}},
                                                 {{f.schema.recordContext(1), u"BETA"}, {}}};

        for (auto *handle : {&selected, &independent}) {
            auto submit = submitTurn();
            const auto ticket = handle->add(requested, submit);
            REQUIRE(ticket);
            until(f, [&] {
                return ticket->result().has_value();
            });
            REQUIRE(ticket->result()->status == m::CommandStatus::APPLIED);
            until(f, [&] {
                return handle->state() == m::QueueClientState::ACTIVE;
            });
        }

        send(f, {{0, u"ALPHA", 1, 10}, {1, u"BETA", 1, 20}}, true);
        constexpr unsigned MAX_ROUTE_TURNS = 100;

        for (unsigned i = 0; i < MAX_ROUTE_TURNS && (f.queue.resources(selected)->queuedRecords != 2 ||
                                                     f.queue.resources(independent)->queuedRecords != 2);
             ++i) {
            auto work = turn();
            REQUIRE(f.queue.progressWithoutCallbacks(work));
        }

        REQUIRE(f.queue.resources(selected)->queuedRecords == 2);
        REQUIRE(f.queue.resources(independent)->queuedRecords == 2);
        REQUIRE(changed->values.empty());
        REQUIRE(keeper->values.empty());
        auto work = turn();
        const m::detail::QueueReplacement replacement{&f.queue, &selected, std::span(requested).last(1), &work};
        REQUIRE(m::detail::QueueReplaceAccess::replace(std::span(&replacement, 1), 1, 1));
        CHECK(changed->values.empty());
        CHECK(f.queue.resources(independent)->queuedRecords == 2);
        until(f, [&] {
            return changed->values.size() == 1 && keeper->values.size() == 2;
        });
        CHECK(changed->values == std::vector<std::int64_t>{20});
        CHECK(keeper->values == std::vector<std::int64_t>{10, 20});
        CHECK(f.queue.resources(selected)->queuedRecords == 0);
        CHECK(f.queue.resources(independent)->queuedRecords == 0);
    }
}

TEST_CASE("delivery statistics publish command qualified selectors only after actual mapping commit") {
    for (const auto family : {c::SubscriptionFamily::STREAM, c::SubscriptionFamily::TICKER}) {
        auto f = fixture(family);
        auto statistics = std::make_shared<c::detail::DeliveryStatisticsState>();
        auto recorder = std::make_shared<Recorder>(statistics);
        auto handle = open(f, recorder);
        const c::SubscriptionRequest firstRequest{{f.schema.recordContext(0), u"ALPHA"}, {}};
        statistics->update([&](auto &) {
            statistics->submittedSelectors = 1;
            statistics->submittedDesiredRevision = 10;
        });
        auto submit = submitTurn();
        auto first = handle.replace(std::span(&firstRequest, 1), submit);
        REQUIRE(first);
        applyBeforeSourceSync(f, *first);
        CHECK(statistics->snapshot().activeSelectors == 0);
        CHECK_FALSE(statistics->snapshot().activeDesiredRevision);
        bool sawWorkLimit = false;

        for (unsigned attempt = 0; attempt < 100 && !sawWorkLimit; ++attempt) {
            auto work = turn();
            work.operations = 1;
            work.ticker.operations = 0;
            work.desired.commands = 0;
            const auto result = f.queue.progress(work);
            REQUIRE((result || result.error().error == m::QueueError::WORK_LIMIT));
            sawWorkLimit = !result;
        }

        REQUIRE(sawWorkLimit);
        CHECK(statistics->snapshot().activeSelectors == 0);
        CHECK_FALSE(statistics->snapshot().activeDesiredRevision);
        const c::SubscriptionRequest secondRequests[] = {firstRequest, {{f.schema.recordContext(0), u"BETA"}, {}}};
        statistics->update([&](auto &) {
            statistics->submittedSelectors = 2;
            statistics->submittedDesiredRevision = 20;
        });
        submit = submitTurn();
        auto second = handle.replace(secondRequests, submit);
        REQUIRE(second);
        until(f, [&] {
            return handle.state() == m::QueueClientState::ACTIVE;
        });
        CHECK_FALSE(second->result());
        CHECK(statistics->snapshot().activeSelectors == 1);
        CHECK(statistics->snapshot().activeDesiredRevision == 10);
        applyBeforeSourceSync(f, *second);
        CHECK(statistics->snapshot().activeSelectors == 1);
        CHECK(statistics->snapshot().activeDesiredRevision == 10);
        until(f, [&] {
            return handle.state() == m::QueueClientState::ACTIVE;
        });
        CHECK(statistics->snapshot().activeSelectors == 2);
        CHECK(statistics->snapshot().activeDesiredRevision == 20);
        statistics->update([&](auto &) {
            statistics->submittedDesiredRevision = 30;
        });
        submit = submitTurn();
        auto unchanged = handle.replace(secondRequests, submit);
        REQUIRE(unchanged);
        applyBeforeSourceSync(f, *unchanged);
        CHECK_FALSE(unchanged->result()->changed);
        CHECK(statistics->snapshot().activeSelectors == 2);
        CHECK(statistics->snapshot().activeDesiredRevision == 30);
    }
}

TEST_CASE("delivery statistics reconcile actual bounded materialization overflow before callbacks") {
    for (const auto family : {c::SubscriptionFamily::STREAM, c::SubscriptionFamily::TICKER}) {
        auto f = fixture(family);
        auto statistics = std::make_shared<c::detail::DeliveryStatisticsState>();
        auto recorder = std::make_shared<Recorder>(statistics);
        auto limits = clientLimits();
        limits.dataItems = 1;
        limits.recordArenaBytes = 1;
        auto handle = open(f, recorder, limits);
        add(f, handle);
        auto progressWithoutCallbacks = [&](const auto &ready) {
            for (unsigned attempt = 0; attempt < 1000 && !ready(); ++attempt) {
                auto work = turn();
                work.callbacks = 0;
                const auto result = f.queue.progress(work);
                REQUIRE((result || result.error().error == m::QueueError::WORK_LIMIT));
            }

            REQUIRE(ready());
        };
        send(f, {{0, u"ALPHA", 1, 10, 0}, {0, u"ALPHA", 2, 20, 0}});
        progressWithoutCallbacks([&] {
            return handle.terminal().has_value();
        });
        const auto cut = statistics->snapshot();
        CHECK(recorder->values.empty());
        CHECK(cut.pendingEvents == 0);
        CHECK(cut.inFlightEvents == 0);
        CHECK(cut.discardedEvents.value == 0);

        if (family == c::SubscriptionFamily::STREAM) {
            CHECK(cut.admittedEvents.value == 0);
            CHECK(cut.rejectedOverflowEvents.value == 2);
            CHECK(cut.evictedOverflowEvents.value == 0);
            CHECK(cut.droppedEvents.value == 2);
        } else {
            CHECK(cut.admittedEvents.value == 2);
            CHECK(cut.rejectedOverflowEvents.value == 0);
            CHECK(cut.evictedOverflowEvents.value == 1);
            CHECK(cut.conflatedEvents.value == 1);
            CHECK(cut.droppedEvents.value == 1);
        }
    }
}

TEST_CASE("delivery statistics count committed TICKER conflation and preserve saturation on actual admission") {
    for (const bool saturate : {false, true}) {
        auto f = fixture(c::SubscriptionFamily::TICKER);
        auto statistics = std::make_shared<c::detail::DeliveryStatisticsState>();
        auto recorder = std::make_shared<Recorder>(statistics);
        auto handle = open(f, recorder);
        add(f, handle);

        if (saturate)
            statistics->update([](auto &s) {
                s.admittedEvents.value = UINT64_MAX - 1;
            });

        send(f, {{0, u"ALPHA", 1, 10, 0}, {0, u"ALPHA", 2, 20, 0}});
        const auto expected = saturate ? UINT64_MAX : 2;

        for (unsigned attempt = 0; attempt < 1000 && statistics->snapshot().admittedEvents.value != expected;
             ++attempt) {
            auto work = turn();
            work.callbacks = 0;
            const auto result = f.queue.progress(work);
            REQUIRE((result || result.error().error == m::QueueError::WORK_LIMIT));
        }

        auto cut = statistics->snapshot();
        CHECK(cut.admittedEvents.value == expected);
        CHECK(cut.conflatedEvents.value == 1);
        CHECK(cut.pendingEvents == 1);
        CHECK(cut.droppedEvents.value == 0);
        CHECK(cut.admittedEvents.availability ==
              (saturate ? c::StatisticAvailability::SATURATED : c::StatisticAvailability::AVAILABLE));
        CHECK(cut.conflatedEvents.availability == c::StatisticAvailability::AVAILABLE);
        handle.requestStop(m::StopMode::ABORT);
        until(f, [&] {
            return handle.terminal().has_value();
        });
        CHECK(statistics->snapshot().pendingEvents == 0);
        CHECK(statistics->snapshot().deliveredEvents.value == 0);
    }
}

TEST_CASE("MUX queue STREAM duplicates reach both clients and public generation reservations are explicit") {
    auto f = fixture(c::SubscriptionFamily::STREAM);
    CHECK(f.queue.resources().generations == 0);
    CHECK(f.queue.aggregateEntries().empty());
    CHECK(f.queue.revision() == 4);
    auto a = std::make_shared<Recorder>();
    auto b = std::make_shared<Recorder>();
    auto first = open(f, a);
    auto second = open(f, b);
    add(f, first);
    add(f, second);
    send(f, {{0, u"ALPHA", 1, 10, 0}, {0, u"ALPHA", 1, 10, 0}, {0, u"BETA", 1, 99, 0}, {0, u"ALPHA", 2, 11, 0}});
    until(f, [&] {
        return a->values.size() == 3 && b->values.size() == 3;
    });
    CHECK(a->values == std::vector<std::int64_t>{10, 10, 11});
    CHECK(b->values == a->values);
    CHECK(f.queue.resources().generations == 2);
}

TEST_CASE("deferred STREAM callback selects ordered records from successive source admissions") {
    auto f = fixture(c::SubscriptionFamily::STREAM);
    auto recorder = std::make_shared<Recorder>();
    recorder->retain = true;
    auto limits = clientLimits();
    limits.compactRecordArena = true;
    bool split = false;
    SUBCASE("both records fit the byte window") {
        limits.batchRecordBytes = limits.recordBytes;
    }
    SUBCASE("one record may exceed the window") {
        limits.batchRecordBytes = 1;
        split = true;
    }
    auto handle = open(f, recorder, limits);
    add(f, handle);
    send(f, {{0, u"ALPHA", 1, 10, 0}}, true);
    send(f, {{0, u"ALPHA", 2, 11, 0}}, true);
    constexpr std::size_t STEPS = 100;

    for (std::size_t i = 0; i < STEPS && f.queue.resources(handle)->queuedRecords < 2; ++i) {
        auto work = turn();
        REQUIRE(f.queue.progressWithoutCallbacks(work));
    }

    REQUIRE(f.queue.resources(handle)->queuedRecords == 2);
    CHECK(recorder->values.empty());
    until(f, [&] {
        return recorder->values.size() == 2;
    });
    CHECK(recorder->values == std::vector<std::int64_t>{10, 11});
    REQUIRE(recorder->retained.size() == (split ? 2 : 1));
    CHECK(recorder->retained.front().records().size() == (split ? 1 : 2));
}

TEST_CASE("compact STREAM keeps independent per-record backing") {
    auto f = fixture(c::SubscriptionFamily::STREAM);
    auto recorder = std::make_shared<Recorder>();
    recorder->retain = true;
    auto limits = clientLimits();
    limits.compactRecordArena = true;
    limits.batchRecordBytes = 1;
    auto handle = open(f, recorder, limits);
    add(f, handle);
    send(f, {{0, u"ALPHA", 1, 10, 0}, {0, u"ALPHA", 2, 11, 0}});
    until(f, [&] {
        return recorder->retained.size() == 2;
    });

    const auto complete = f.queue.resources(handle);
    REQUIRE(complete);
    CHECK(complete->recordOwners == 2);
    REQUIRE(complete->recordBytes != 0);
    recorder->retained.front() = {};
    const auto suffix = f.queue.resources(handle);
    REQUIRE(suffix);
    CHECK(suffix->recordOwners == 1);
    CHECK(suffix->recordBytes < complete->recordBytes);

    std::atomic<bool> valid{false};
    std::thread release([batch = std::move(recorder->retained.back()), &valid]() mutable {
        valid = batch.records().size() == 1 && batch.records().front().symbol == u"ALPHA" &&
                batch.records().front().typedValues[2].raw == 11;
        batch = {};
    });
    release.join();
    CHECK(valid.load());
    const auto released = f.queue.resources(handle);
    REQUIRE(released);
    CHECK(released->recordOwners == 0);
    CHECK(released->recordBytes == 0);
}

TEST_CASE("shared local STREAM payload survives independent clients and serialized source destruction") {
    auto f = fixture(c::SubscriptionFamily::STREAM);
    auto first = std::make_shared<Recorder>();
    auto second = std::make_shared<Recorder>();
    first->retain = second->retain = true;
    auto limits = clientLimits();
    limits.compactRecordArena = true;
    auto a = open(f, first, limits);
    auto b = open(f, second, limits);
    add(f, a);
    add(f, b);

    constexpr std::u16string_view SYMBOL = u"ALPHA";
    constexpr std::size_t FIELDS = 3;
    constexpr auto BYTES = FIELDS * sizeof(c::FieldValueView) + SYMBOL.size() * sizeof(char16_t);
    auto backing = std::make_unique_for_overwrite<std::byte[]>(BYTES);
    auto *values = reinterpret_cast<c::FieldValueView *>(backing.get());

    for (std::size_t i = 0; i < FIELDS; ++i)
        std::construct_at(values + i, c::FieldValueView{static_cast<c::SerialFieldType>(8), i == 2 ? 42 : 0, {}, {}});

    auto *symbol = reinterpret_cast<char16_t *>(backing.get() + FIELDS * sizeof(c::FieldValueView));
    std::copy(SYMBOL.begin(), SYMBOL.end(), symbol);
    auto payload = c::detail::SharedRecordPayload::adopt(std::move(backing), SYMBOL.size(), FIELDS, BYTES);
    std::weak_ptr<const c::detail::SharedRecordPayload> lifetime = payload;

    {
        auto work = liveTurn();
        auto source = p::detail::LocalEventOwner::create(liveLimits(), work);
        REQUIRE(source);
        const p::detail::LocalStreamRow row{0, f.schema.recordContext(0), payload->symbol(), payload->fields(),
                                            payload};
        auto event = source->stream(std::span(&row, 1), work, true);
        REQUIRE(event);
        auto queueWork = turn();
        REQUIRE(f.queue.admit(std::move(*event), queueWork));
    }

    payload.reset();
    until(f, [&] {
        return first->retained.size() == 1 && second->retained.size() == 1;
    });
    CHECK(first->retained.front().records().front().typedValues.data() == values);
    CHECK(second->retained.front().records().front().typedValues.data() == values);
    const auto aBytes = f.queue.resources(a)->recordBytes;
    const auto bBytes = f.queue.resources(b)->recordBytes;
    CHECK(f.queue.resources().recordBytes < aBytes + bBytes);
    first->retained.clear();
    CHECK(f.queue.resources(a)->recordOwners == 0);
    CHECK(f.queue.resources(a)->recordBytes == 0);
    CHECK(f.queue.resources().recordBytes == bBytes);
    CHECK_FALSE(lifetime.expired());

    SUBCASE("last client returns all physical backing") {
        second->retained.clear();
        CHECK(f.queue.resources().recordBytes == 0);
        CHECK(lifetime.expired());
    }
    SUBCASE("last client releases on another thread after queue destruction") {
        std::optional<m::MuxQueue> owner(std::move(f.queue));
        owner.reset();
        std::atomic<bool> valid{false};
        std::thread release([batch = std::move(second->retained.front()), &valid]() mutable {
            valid = batch.records().front().symbol == u"ALPHA" && batch.records().front().typedValues[2].raw == 42;
            batch = {};
        });
        release.join();
        CHECK(valid.load());
        CHECK(lifetime.expired());
    }
}

TEST_CASE("typed receive ranges share with eligible clients and copy for smaller consumer quotas") {
    auto bounds = queueLimits();

    SUBCASE("one homogeneous range") {
    }
    SUBCASE("range split across source route groups") {
        bounds.routeRecords = 1;
    }

    auto f = fixture(c::SubscriptionFamily::STREAM, bounds);
    auto first = std::make_shared<Recorder>();
    auto second = std::make_shared<Recorder>();
    first->retain = second->retain = true;
    auto large = clientLimits();
    large.compactRecordArena = true;
    auto small = large;
    small.recordBytes = 16384;
    auto a = open(f, first, large);
    auto b = open(f, second, small);
    add(f, a);
    add(f, b);
    const Input rows[]{{0, u"ALPHA", 1, 10, 0}, {0, u"ALPHA", 2, 11, 0}};
    auto event = admit(f.live, data(rows, 15));
    REQUIRE(p::detail::SharedRecordAccess::hasSharedRecords(event));
    auto original = p::detail::SharedRecordAccess::retain(event, event.records().front());
    std::weak_ptr<const c::detail::SharedRecordPayload> lifetime = original;
    auto work = turn();
    REQUIRE(f.queue.admit(std::move(event), work));
    until(f, [&] {
        return first->values.size() == 2 && second->values.size() == 2;
    });
    CHECK(first->values == std::vector<std::int64_t>{10, 11});
    CHECK(second->values == first->values);
    CHECK(first->retained.front().records().front().typedValues.data() == original->fields().data());
    CHECK(second->retained.front().records().front().typedValues.data() != original->fields().data());
    CHECK(first->retained.front().records().front().symbol.data() == original->symbol().data());
    CHECK(second->retained.front().records().front().symbol.data() != original->symbol().data());
    CHECK(f.queue.resources(b)->recordBytes < small.recordBytes);
    CHECK(f.queue.resources(a)->recordBytes > f.queue.resources(b)->recordBytes);
    REQUIRE(first->retained.front().records().front().source);
    CHECK(first->retained.front().records().front().source->bindingGeneration == original->sourceGeneration());
    original.reset();
    first->retained.clear();
    CHECK(lifetime.expired());
    CHECK(second->retained.front().records().front().typedValues[2].raw == 10);
    second->retained.clear();
    CHECK(f.queue.resources(a)->recordBytes == 0);
    CHECK(f.queue.resources(b)->recordBytes == 0);
}

TEST_CASE("two eligible receive clients retain exact text and opaque aliases after source destruction") {
    bool byteProfile = false;
    SUBCASE("legacy count route") {
    }
    SUBCASE("byte route independent client cursors") {
        byteProfile = true;
    }

    struct PayloadConsumer : m::MuxConsumer {
        std::vector<m::OwnedMuxBatch> retained;

        m::BatchAction onBatch(const m::BorrowedMuxBatch &batch) override {
            retained.push_back(batch.retain());

            return m::BatchAction::CONTINUE;
        }
    };

    auto first = std::make_shared<PayloadConsumer>();
    auto second = std::make_shared<PayloadConsumer>();
    std::u16string exact(40, u'x');
    exact[0] = 0;
    exact[1] = static_cast<char16_t>(0xd800);
    exact.back() = u'Z';
    const std::array opaque{std::byte{0}, std::byte{0xff}, std::byte{0}, std::byte{0x80}};
    std::weak_ptr<const c::detail::SharedRecordPayload> lifetime;
    const char16_t *symbolAddress = nullptr;
    const char16_t *textAddress = nullptr;
    const std::byte *byteAddress = nullptr;

    {
        const c::LocalRecord record{
            0, u"Payload", false, {{8}, {137}, {9}}, {{u"Value", 0}, {u"Text", 1}, {u"Bytes", 2}}};
        auto local =
            c::LocalSchema::create(std::span(&record, 1), {1, 3, 3, 32, 256}, c::LocalProfile::BINARY_FIELDS_V1);
        REQUIRE(local);
        const p::OutgoingRecord declaration{41, 0, u"Payload", {{u"Value", 8, 0}, {u"Text", 137, 1}, {u"Bytes", 9, 2}}};
        const auto makeWriter = [&] {
            p::SubscriptionWriterWork work{10000, 1000000, 1000000, 1000000};
            auto writer = p::SubscriptionWriter::create(*local, std::span(&declaration, 1),
                                                        {{16, 128, 256, 128, 16384}, 16, 128, 128, 16384},
                                                        {8192, 8201, 512, 1024, {8192, 1024}, 65536, 65536, 128}, work);
            REQUIRE(writer);

            return std::move(*writer);
        };
        auto producer = makeWriter();
        auto sourceWriter = makeWriter();
        auto incoming = *local;
        auto liveWork = liveTurn();
        auto source = p::LiveSession::create(std::move(incoming), std::move(sourceWriter), liveLimits(), liveWork);
        REQUIRE(source);
        (void)admit(*source, ready());
        p::SubscriptionWriterWork outputWork{10000, 1000000, 1000000, 1000000};
        const std::int32_t ids[]{41};
        auto described = producer.describe(ids, outputWork);
        REQUIRE(described);
        (void)admit(*source, described->bytes());
        const std::array values{
            c::FieldValueView{c::SerialFieldType::COMPACT_INT, 42, {}, {}},
            c::FieldValueView{c::SerialFieldType::STRING, 0, std::u16string_view(exact), {}},
            c::FieldValueView{c::SerialFieldType::BYTE_ARRAY, 0, {}, std::span<const std::byte>(opaque)}};
        auto next = values;
        next[0].raw = 43;
        const p::LiveDataRecordView rows[]{{41, u"ALPHA", values}, {41, u"ALPHA", next}};
        auto wire = producer.composeData(p::LiveDataMessage::STREAM_DATA, rows, false, outputWork);
        REQUIRE(wire);
        auto event = admit(*source, wire->bytes());
        auto original = p::detail::SharedRecordAccess::retain(event, event.records().front());
        REQUIRE(original);
        lifetime = original;
        symbolAddress = original->symbol().data();
        textAddress = original->fields()[1].units->data();
        byteAddress = original->fields()[2].bytes->data();
        auto work = turn();
        auto queueBounds = queueLimits();
        auto sourceBounds = s::StreamLimits{8, 256, 4 * 1024 * 1024, 8 * 1024 * 1024};

        if (byteProfile) {
            queueBounds.sourceRecords = queueBounds.routeRecords = queueBounds.batchRecords =
                queueBounds.cleanupRecords = queueBounds.dataItems = queueBounds.batchOwners = 0;
            queueBounds.resourcePolicy = m::QueueByteResourcePolicy{65536, 512};
            sourceBounds.frames = sourceBounds.records = 0;
            sourceBounds.resourcePolicy = s::StreamByteResourcePolicy{};
        }

        auto queue = m::MuxQueue::createStream(*local, muxLimits(), desiredLimits(), sourceBounds, queueBounds, work);
        REQUIRE(queue);
        Fixture f{std::move(*local), std::move(*source), std::move(*queue), c::SubscriptionFamily::STREAM};
        auto bounds = clientLimits();
        bounds.compactRecordArena = true;

        if (byteProfile) {
            bounds.dataItems = bounds.batchOwners = bounds.batchRecords = 0;
            bounds.metadataBytes = 256 * 1024;
            bounds.batchRecordBytes = bounds.recordBytes;
        }

        work = turn();
        auto a = f.queue.open(bounds, first, work);
        REQUIRE(a);
        work = turn();
        auto b = f.queue.open(bounds, second, work);
        REQUIRE(b);
        add(f, *a);
        add(f, *b);
        work = turn();
        REQUIRE(f.queue.admit(std::move(event), work));
        until(f, [&] {
            return first->retained.size() == 1 && second->retained.size() == 1;
        });
        const auto &left = first->retained.front().records().front();
        const auto &right = second->retained.front().records().front();
        CHECK(left.symbol.data() == symbolAddress);
        CHECK(right.symbol.data() == symbolAddress);
        CHECK(left.typedValues[1].units->data() == textAddress);
        CHECK(right.typedValues[1].units->data() == textAddress);
        CHECK(left.typedValues[2].bytes->data() == byteAddress);
        CHECK(right.typedValues[2].bytes->data() == byteAddress);
        CHECK(f.queue.resources(*a)->recordBytes == f.queue.resources(*b)->recordBytes);
        CHECK(f.queue.resources().recordBytes <
              f.queue.resources(*a)->recordBytes + f.queue.resources(*b)->recordBytes);
        CHECK(left.source->bindingGeneration == original->sourceGeneration());
        CHECK(original->schema()->records()[0].lookups[1].name == u"Text");
        original.reset();
    }

    CHECK_FALSE(lifetime.expired());
    REQUIRE(first->retained.front().records().size() == 2);
    CHECK(first->retained.front().records()[1].typedValues[0].raw == 43);
    CHECK(*first->retained.front().records().front().typedValues[1].units == exact);
    first->retained.clear();
    CHECK_FALSE(lifetime.expired());
    const auto &remaining = second->retained.front().records().front();
    CHECK(remaining.symbol.data() == symbolAddress);
    CHECK(remaining.typedValues[1].units->data() == textAddress);
    CHECK(*remaining.typedValues[1].units == exact);
    CHECK(remaining.typedValues[2].bytes->data() == byteAddress);
    CHECK(std::ranges::equal(*remaining.typedValues[2].bytes, opaque));
    std::thread release([batches = std::move(second->retained)]() mutable {
        batches.clear();
    });
    release.join();
    CHECK(lifetime.expired());
}

TEST_CASE("receive shared rows preserve copied byte-window padding and oversized-row fallback") {
    const auto copiedBytes = [] {
        auto probe = fixture(c::SubscriptionFamily::STREAM);
        auto receiver = std::make_shared<Recorder>();
        auto bounds = clientLimits();
        bounds.compactRecordArena = true;
        bounds.recordBytes = 16384;
        auto handle = open(probe, receiver, bounds);
        add(probe, handle);
        send(probe, {{0, u"ALPHA", 1, 10, 0}}, true);

        for (std::size_t i = 0; i < 100 && !probe.queue.resources(handle)->queuedRecords; ++i) {
            auto work = turn();
            REQUIRE(probe.queue.progressWithoutCallbacks(work));
        }

        REQUIRE(probe.queue.resources(handle)->queuedRecords == 1);
        REQUIRE(receiver->values.empty());

        return probe.queue.resources(handle)->recordBytes;
    }();
    REQUIRE(copiedBytes > 1);
    auto large = clientLimits();
    large.compactRecordArena = true;
    bool shared = true;
    std::size_t count = 2;

    SUBCASE("callback window includes the original copied layout padding") {
        large.batchRecordBytes = 2 * copiedBytes - 1;
    }
    SUBCASE("one copied row exceeds the enabled window") {
        large.batchRecordBytes = copiedBytes - 1;
        shared = false;
        count = 1;
    }

    auto f = fixture(c::SubscriptionFamily::STREAM);
    auto small = large;
    small.recordBytes = 16384;
    auto first = std::make_shared<Recorder>();
    auto second = std::make_shared<Recorder>();
    first->retain = second->retain = true;
    auto a = open(f, first, large);
    auto b = open(f, second, small);
    add(f, a);
    add(f, b);
    const Input rows[]{{0, u"ALPHA", 1, 10, 0}, {0, u"ALPHA", 2, 11, 0}};
    auto event = admit(f.live, data(std::span(rows).first(count), 15));
    auto original = p::detail::SharedRecordAccess::retain(event, event.records().front());
    auto work = turn();
    REQUIRE(f.queue.admit(std::move(event), work));
    until(f, [&] {
        return first->values.size() == count && second->values.size() == count;
    });
    REQUIRE(second->retained.size() == count);
    CHECK(first->retained.size() == second->retained.size());
    CHECK(first->values == second->values);
    const auto *fields = first->retained.front().records().front().typedValues.data();
    CHECK((fields == original->fields().data()) == shared);
}

TEST_CASE("heterogeneous receive selection copies small rows instead of retaining unselected frame capacity") {
    auto f = fixture(c::SubscriptionFamily::STREAM);
    auto receiver = std::make_shared<Recorder>();
    receiver->retain = true;
    auto small = clientLimits();
    small.compactRecordArena = true;
    small.recordBytes = 16384;
    auto handle = open(f, receiver, small);
    add(f, handle);
    std::vector<Input> rows{{0, u"ALPHA", 1, 42, 0}};

    for (std::size_t i = 0; i < 96; ++i)
        rows.push_back({1, u"UNSELECTED", 2, 99, 0});

    auto event = admit(f.live, data(rows, 15));
    auto original = p::detail::SharedRecordAccess::retain(event, event.records().front());
    REQUIRE(original->residentBytes() > small.recordBytes);
    std::weak_ptr<const c::detail::SharedRecordPayload> lifetime = original;
    auto work = turn();
    REQUIRE(f.queue.admit(std::move(event), work));
    until(f, [&] {
        return receiver->values.size() == 1;
    });
    CHECK(receiver->values == std::vector<std::int64_t>{42});
    CHECK(receiver->retained.front().records().front().typedValues.data() != original->fields().data());
    original.reset();
    CHECK(lifetime.expired());
    CHECK(f.queue.resources(handle)->recordBytes < small.recordBytes);
}

TEST_CASE("compact legacy receive frames preserve values in split and heterogeneous copied delivery") {
    const c::LocalRecord records[]{
        {0, u"Oracle#ONE", false, {{8}, {8}, {8}}, {{u"TimeHigh", 0}, {u"TimeLow", 1}, {u"Value", 2}}},
        {1, u"Oracle#TWO", false, {{8}, {8}, {8}}, {{u"TimeHigh", 0}, {u"TimeLow", 1}, {u"Value", 2}}}};
    auto local = c::LocalSchema::create(records, {2, 6, 6, 32, 256}, c::LocalProfile::COMPACT_INT_V1);
    REQUIRE(local);
    auto liveBounds = liveLimits();
    liveBounds.events = p::DataEventPolicy::ZERO_FLAGS;
    auto live = session(*local, liveBounds);
    auto bounds = queueLimits();
    bool byteProfile = false;

    SUBCASE("whole route") {
    }
    SUBCASE("split route") {
        bounds.routeRecords = 1;
    }
    SUBCASE("byte continuation retains the whole-frame legacy copied fallback") {
        byteProfile = true;
        bounds.sourceRecords = bounds.routeRecords = bounds.batchRecords = bounds.cleanupRecords = 0;
        bounds.dataItems = bounds.batchOwners = 0;
        bounds.resourcePolicy = m::QueueByteResourcePolicy{65536, 512};
    }

    auto work = turn();
    auto sourceLimits = s::StreamLimits{8, 256, 4 * 1024 * 1024, 8 * 1024 * 1024};

    if (byteProfile) {
        sourceLimits.frames = sourceLimits.records = 0;
        sourceLimits.resourcePolicy = s::StreamByteResourcePolicy{};
    }

    auto queue = m::MuxQueue::createStream(*local, muxLimits(), desiredLimits(), sourceLimits, bounds, work);
    REQUIRE(queue);
    Fixture f{std::move(*local), std::move(live), std::move(*queue), c::SubscriptionFamily::STREAM};

    struct LegacyConsumer : m::MuxConsumer {
        std::vector<std::int32_t> values;
        std::vector<m::OwnedMuxBatch> retained;

        m::BatchAction onBatch(const m::BorrowedMuxBatch &batch) override {
            for (const auto &row : batch.records()) {
                REQUIRE(row.typedValues.empty());
                REQUIRE(row.values.size() == 3);
                values.push_back(row.values[2]);
            }

            retained.push_back(batch.retain());

            return m::BatchAction::CONTINUE;
        }
    };

    auto receiver = std::make_shared<LegacyConsumer>();
    work = turn();
    auto registration = clientLimits();

    if (byteProfile) {
        registration.dataItems = registration.batchOwners = registration.batchRecords = 0;
        registration.compactRecordArena = true;
        registration.batchRecordBytes = 1;
        registration.metadataBytes = 256 * 1024;
    }

    auto handle = f.queue.open(registration, receiver, work);
    REQUIRE(handle);
    add(f, *handle);
    const Input rows[]{{0, u"ALPHA", 1, 10, 0}, {1, u"UNSELECTED", 2, 99, 0}, {0, u"ALPHA", 3, 11, 0}};
    auto event = admit(f.live, data(rows, 15));
    CHECK_FALSE(p::detail::SharedRecordAccess::hasSharedRecords(event));
    work = turn();
    REQUIRE(f.queue.admit(std::move(event), work));
    until(f, [&] {
        return receiver->values.size() == 2;
    });
    CHECK(receiver->values == std::vector<std::int32_t>{10, 11});
    CHECK(receiver->retained.front().records().front().values[2] == 10);
}

TEST_CASE("flat local STREAM batch shares backing across split route groups and clients") {
    bool separateBinding = false;
    bool boundRanges = false;
    bool byteProfile = false;
    SUBCASE("whole retained binding") {
    }
    SUBCASE("binding reserved once by detached context") {
        separateBinding = true;
    }
    auto bounds = queueLimits();
    SUBCASE("deferred bound rows retain provenance across separate route acknowledgements") {
        separateBinding = true;
        boundRanges = true;
        bounds.routeRecords = 1;
    }
    SUBCASE("independent route groups") {
        bounds.routeRecords = 1;
    }
    SUBCASE("one private run split into independent callback ranges") {
        bounds.routeRecords = 2;
    }
    SUBCASE("byte resource policy resolves deferred rows across split acknowledgements") {
        separateBinding = true;
        boundRanges = true;
        byteProfile = true;
        bounds.sourceRecords = bounds.routeRecords = bounds.batchRecords = bounds.cleanupRecords = 0;
        bounds.dataItems = bounds.batchOwners = 0;
        bounds.resourcePolicy = m::QueueByteResourcePolicy{1, 512};
    }

    auto sourceBounds = s::StreamLimits{8, 256, 4 * 1024 * 1024, 8 * 1024 * 1024};

    if (byteProfile) {
        sourceBounds.frames = sourceBounds.records = 0;
        sourceBounds.resourcePolicy = s::StreamByteResourcePolicy{};
    }

    auto f = fixture(c::SubscriptionFamily::STREAM, bounds, sourceBounds);
    auto first = std::make_shared<Recorder>();
    auto second = std::make_shared<Recorder>();
    first->retain = second->retain = true;
    auto limits = clientLimits();
    limits.compactRecordArena = true;
    limits.batchRecords = 1;

    if (byteProfile) {
        limits.dataItems = limits.batchOwners = limits.batchRecords = 0;
        limits.metadataBytes = 256 * 1024;
        limits.batchRecordBytes = 1;
    }

    struct Row {
        std::u16string_view symbol;
        std::span<const c::FieldValueView> fields;
    };

    std::array<std::array<c::FieldValueView, 3>, 2> values;
    std::array<Row, 2> input;

    for (std::size_t i = 0; i < input.size(); ++i) {
        values[i] = {c::FieldValueView{c::SerialFieldType::COMPACT_INT, 0, {}, {}},
                     c::FieldValueView{c::SerialFieldType::COMPACT_INT, static_cast<std::int64_t>(i), {}, {}},
                     c::FieldValueView{c::SerialFieldType::COMPACT_INT, 40 + static_cast<std::int64_t>(i), {}, {}}};
        input[i] = {u"ALPHA", values[i]};
    }

    c::detail::RecordByteBudget physical(1024 * 1024);
    auto schemaCopy = c::LocalSchema(f.schema);
    auto binding = c::detail::RecordBlockBinding::create(std::move(schemaCopy), {37, 9}, physical);
    REQUIRE(binding);
    std::array<c::detail::RecordBlockInput, 2> boundInput;

    for (std::size_t i = 0; i < input.size(); ++i) {
        boundInput[i] = {f.schema.recordContext(0), input[i].symbol, input[i].fields, {}};
        boundInput[i].metadata.senderId = static_cast<std::int32_t>(500 + i);
        boundInput[i].metadata.fieldTime = c::detail::RecordFieldTime{-900, 0, i};
    }

    if (separateBinding) {
        const auto before = f.queue.resources().residentBytes;
        REQUIRE(m::detail::QueueScheduleAccess::bindPublicationSchema(f.queue, *binding,
                                                                      (*binding)->retainedCapacityBytes()));
        CHECK(f.queue.resources().residentBytes == before + (*binding)->retainedCapacityBytes());
    }

    auto a = open(f, first, limits);
    auto b = open(f, second, limits);
    add(f, a);
    add(f, b);
    auto prepared =
        c::detail::SharedRecordBlock::copy(*binding, boundInput, physical,
                                           separateBinding ? c::detail::RecordPayloadResidency::SEPARATE_BINDING
                                                           : c::detail::RecordPayloadResidency::WHOLE_RETAINED);
    REQUIRE(prepared);
    auto batch = std::move(*prepared);
    std::weak_ptr<const c::detail::BoundRecordBatch> lifetime = batch;
    std::weak_ptr<const c::detail::RecordBlockBinding> schemaLifetime = *binding;
    binding->reset();
    std::array<const c::FieldValueView *, 2> original;
    {
        auto work = liveTurn();
        auto source =
            p::detail::LocalEventOwner::create(liveLimits(), work, separateBinding ? batch->binding : nullptr);
        REQUIRE(source);
        std::array<p::detail::LocalStreamRow, 2> rows;

        for (std::size_t i = 0; i < rows.size(); ++i) {
            auto payload = c::detail::SharedRecordPayload::row(batch, i);
            original[i] = payload->fields().data();
            rows[i] = {0, f.schema.recordContext(0), payload->symbol(), payload->fields(), std::move(payload)};
            values[i][2].raw = -1;
        }

        const std::array ranges{p::detail::BoundLocalRange{batch, 0, rows.size()}};
        auto event = boundRanges ? source->boundStream(ranges, p::LiveDataMessage::STREAM_DATA, work)
                                 : source->stream(rows, work, true);
        REQUIRE(event);

        if (byteProfile) {
            const auto deferred = p::detail::SharedRecordAccess::rows(*event);

            REQUIRE(deferred.schema);
            CHECK_FALSE(deferred.records.front().context.valid());
        }

        auto queueWork = turn();
        REQUIRE(f.queue.admit(std::move(*event), queueWork));
    }
    batch.reset();

    if (byteProfile) {
        until(f, [&] {
            return m::detail::QueueScheduleAccess::pendingRecords(f.queue) == 1;
        });
        CHECK(m::detail::QueueScheduleAccess::pendingRecords(f.queue) == 1);
    }

    until(f, [&] {
        return first->retained.size() == 2 && second->retained.size() == 2;
    });

    if (byteProfile) {
        until(f, [&] {
            return m::detail::QueueScheduleAccess::pendingRecords(f.queue) == 0;
        });
        CHECK(first->values == std::vector<std::int64_t>{40, 41});
        CHECK(second->values == std::vector<std::int64_t>{40, 41});
    }

    for (std::size_t i = 0; i < original.size(); ++i) {
        CHECK(first->retained[i].records().front().context.matches(f.schema.recordContext(0)));
        CHECK(second->retained[i].records().front().context.matches(f.schema.recordContext(0)));
        CHECK(first->retained[i].records().front().typedValues.data() == original[i]);
        CHECK(second->retained[i].records().front().typedValues.data() == original[i]);
        CHECK(first->retained[i].records().front().typedValues[2].raw == 40 + static_cast<std::int64_t>(i));
    }

    {
        const auto retained = lifetime.lock();
        REQUIRE(retained);
        CHECK(retained->binding->source == c::detail::RecordSourceGeneration{37, 9});
        CHECK(retained->binding->schema.recordId(f.schema.recordContext(0)) == 0);
        CHECK(retained->metadata[1].source.senderId == 501);
    }
    CHECK(f.queue.resources().recordBytes < f.queue.resources(a)->recordBytes + f.queue.resources(b)->recordBytes);
    first->retained.front() = {};
    CHECK(f.queue.resources(a)->recordOwners == 1);
    CHECK_FALSE(lifetime.expired());
    first->retained.clear();
    CHECK(f.queue.resources(a)->recordBytes == 0);
    CHECK(f.queue.resources().recordBytes == f.queue.resources(b)->recordBytes);
    second->retained.front() = {};
    std::atomic<bool> valid{false};
    std::optional<m::MuxQueue> owner(std::move(f.queue));
    owner.reset();
    std::thread release(
        [held = std::move(second->retained.back()), expected = f.schema.recordContext(0), &valid]() mutable {
            const auto &record = held.records().front();
            valid = record.context.matches(expected) && record.typedValues[2].raw == 41;
            held = {};
        });
    release.join();
    CHECK(valid.load());
    CHECK(lifetime.expired());
    a = {};
    b = {};
    CHECK(schemaLifetime.expired());
    lifetime.reset();
    schemaLifetime.reset();
    CHECK(physical.usedBytes() == 0);
}

TEST_CASE("scheduling observations follow pending routing retained delivery and invalid owners") {
    using Access = m::detail::QueueScheduleAccess;
    auto f = fixture(c::SubscriptionFamily::STREAM);
    auto receiver = std::make_shared<Recorder>();
    receiver->retain = receiver->pause = true;
    auto limits = clientLimits();
    limits.compactRecordArena = true;
    limits.batchRecords = 1;
    auto handle = open(f, receiver, limits);
    add(f, handle);
    auto event = flatEvent(f.schema);
    auto work = turn();
    REQUIRE(f.queue.admit(std::move(event), work));
    CHECK(Access::pendingRecords(f.queue) == 2);
    until(f, [&] {
        return receiver->retained.size() == 1;
    });

    const auto current = Access::client(f.queue, handle);
    REQUIRE(current);
    CHECK(current->state == f.queue.resources(handle)->state);
    CHECK(current->recordOwners == 2);
    CHECK(current->recordBytes == f.queue.resources(handle)->recordBytes);
    CHECK(current->queuedRecords == 1);
    CHECK(Access::pendingRecords(f.queue) == f.queue.resources().pendingRecords);
    CHECK(Access::dataItems(f.queue) == f.queue.resources().dataItems);
    receiver->retained.clear();
    CHECK(Access::client(f.queue, handle)->recordOwners == 1);

    auto foreign = fixture(c::SubscriptionFamily::STREAM);
    const auto wrongOwner = Access::client(foreign.queue, handle);
    REQUIRE_FALSE(wrongOwner);
    CHECK(wrongOwner.error().error == m::QueueError::INVALID_CLIENT);

    auto moved = std::move(f.queue);
    CHECK(Access::pendingRecords(f.queue) == 0);
    CHECK(Access::dataItems(f.queue) == 0);
    const auto emptyOwner = Access::client(f.queue, handle);
    REQUIRE_FALSE(emptyOwner);
    CHECK(emptyOwner.error().error == m::QueueError::INVALID_STATE);
    CHECK(Access::client(moved, handle)->queuedRecords == 1);
}

TEST_CASE("private STREAM run retains its delivered prefix across withdrawal reset and abort") {
    auto f = fixture(c::SubscriptionFamily::STREAM);
    auto receiver = std::make_shared<Recorder>();
    receiver->retain = receiver->pause = true;
    auto limits = clientLimits();
    limits.compactRecordArena = true;
    limits.batchRecords = 1;
    auto handle = open(f, receiver, limits);
    add(f, handle);
    auto event = flatEvent(f.schema);
    auto work = turn();
    REQUIRE(f.queue.admit(std::move(event), work));
    until(f, [&] {
        return receiver->retained.size() == 1;
    });
    REQUIRE(f.queue.resources(handle)->queuedRecords == 1);
    REQUIRE(f.queue.resources(handle)->recordOwners == 2);
    REQUIRE(receiver->flags == std::vector<std::int32_t>{0});
    CHECK_FALSE(receiver->retained.front().records().front().versionDefault);
    const auto physical = f.queue.resources(handle)->recordBytes;
    const auto originalEpoch = receiver->retained.front().epoch();

    SUBCASE("withdrawal and re-add cannot revive the old range") {
        const c::SubscriptionKey key{f.schema.recordContext(0), u"ALPHA"};
        auto submit = submitTurn();
        auto removed = handle.remove(std::span(&key, 1), submit);
        REQUIRE(removed);
        until(f, [&] {
            return removed->result().has_value();
        });
        REQUIRE(removed->result()->status == m::CommandStatus::APPLIED);
        const c::SubscriptionRequest request{key, {}};
        submit = submitTurn();
        auto added = handle.add(std::span(&request, 1), submit);
        REQUIRE(added);
        until(f, [&] {
            return added->result().has_value();
        });
        REQUIRE(added->result()->status == m::CommandStatus::APPLIED);
        receiver->pause = false;
        REQUIRE(handle.requestResume() == m::ControlAdmission::RECORDED);
        until(f, [&] {
            return f.queue.resources(handle)->queuedRecords == 0;
        });
        CHECK(receiver->values == std::vector<std::int64_t>{10});
        CHECK(f.queue.resources(handle)->recordOwners == 1);
        CHECK(f.queue.resources(handle)->recordBytes == physical);
    }
    SUBCASE("reset discards only the queued suffix") {
        work = turn();
        REQUIRE(f.queue.resetSource(work));
        until(f, [&] {
            return handle.resetNotice().has_value();
        });
        CHECK(f.queue.resources(handle)->queuedRecords == 0);
        CHECK(f.queue.resources(handle)->recordOwners == 1);
        CHECK(handle.resetNotice()->knownDiscardedQueueRecords == 1);
        CHECK(receiver->retained.front().epoch().matches(originalEpoch));
    }
    SUBCASE("abort releases only the queued suffix") {
        REQUIRE(handle.requestStop(m::StopMode::ABORT) == m::ControlAdmission::RECORDED);
        until(f, [&] {
            return handle.terminal().has_value();
        });
        CHECK(handle.terminal()->outcome == m::TerminalOutcome::ABORTED);
        CHECK(f.queue.resources().dataItems == 1);
    }
    CHECK(receiver->retained.front().records().front().typedValues[2].raw == 10);
    receiver->retained.clear();
    CHECK(f.queue.resources().dataItems == 0);
    CHECK(f.queue.resources().recordBytes == 0);
}

TEST_CASE("private STREAM windows preserve order when admitted behind a paused suffix") {
    auto f = fixture(c::SubscriptionFamily::STREAM);
    auto receiver = std::make_shared<Recorder>();
    receiver->pause = true;
    auto limits = clientLimits();
    limits.compactRecordArena = true;
    limits.batchRecords = 1;
    auto handle = open(f, receiver, limits);
    add(f, handle);
    auto liveWork = liveTurn();
    auto source = p::detail::LocalEventOwner::create(liveLimits(), liveWork);
    REQUIRE(source);
    auto first = flatEvent(f.schema, *source, 10);
    auto work = turn();
    REQUIRE(f.queue.admit(std::move(first), work));
    until(f, [&] {
        return receiver->values.size() == 1;
    });
    auto second = flatEvent(f.schema, *source, 20);
    bool admitted = false;

    for (unsigned attempt = 0; attempt < 100 && !admitted; ++attempt) {
        work = turn();
        const auto result = f.queue.admit(std::move(second), work);
        admitted = result.has_value();

        if (!admitted) {
            REQUIRE(result.error().error == m::QueueError::BUSY);
            work = turn();
            REQUIRE(f.queue.progressWithoutCallbacks(work));
        }
    }

    REQUIRE(admitted);
    until(f, [&] {
        return f.queue.resources(handle)->queuedRecords == 3;
    });
    CHECK(f.queue.resources(handle)->recordOwners == 3);
    receiver->pause = false;
    REQUIRE(handle.requestResume() == m::ControlAdmission::RECORDED);
    until(f, [&] {
        return receiver->values.size() == 4;
    });
    CHECK(receiver->values == std::vector<std::int64_t>{10, 10, 20, 20});
    CHECK(f.queue.resources(handle)->queuedRecords == 0);
    CHECK(f.queue.resources().recordBytes == 0);
}

TEST_CASE("MUX queue HISTORY complete cannot use old source bound before synchronization or unstaged TX") {
    auto f = fixture(c::SubscriptionFamily::HISTORY);
    auto r = std::make_shared<Recorder>();
    auto h = open(f, r);
    add(f, h, 2);
    send(f, {{0, u"ALPHA", 3, 30, 4}, {0, u"ALPHA", 2, 20, 0}});
    until(f, [&] {
        return r->values.size() == 2;
    });
    CHECK(range(f, h).completeDeliveredRange);
    const c::SubscriptionRequest expanded{{f.schema.recordContext(0), u"ALPHA"}, 0};
    auto sw = submitTurn();
    auto ticket = h.replace(std::span(&expanded, 1), sw);
    REQUIRE(ticket);
    until(f, [&] {
        return ticket->result().has_value();
    });
    auto pending = range(f, h);
    REQUIRE(pending.source);
    CHECK(pending.source->requestedFrom == 2);
    CHECK(pending.requestedFrom == 0);
    CHECK_FALSE(pending.mappingCurrent);
    CHECK_FALSE(pending.completeDeliveredRange);
    until(f, [&] {
        return h.state() == m::QueueClientState::ACTIVE;
    });
    send(f, {{0, u"ALPHA", 3, 30, 4}, {0, u"ALPHA", 0, 0, 10}});
    until(f, [&] {
        return range(f, h).completeDeliveredRange;
    });
    send(f, {{0, u"ALPHA", 3, 31, 1}});
    auto unstage = range(f, h);
    CHECK(unstage.acceptedUnstagedData);
    CHECK_FALSE(unstage.completeDeliveredRange);
    REQUIRE(unstage.source);
    CHECK(unstage.source->completeRequestedRange);
}

TEST_CASE("MUX queue reset discards old unstaged data and retries actual TICKER global ACK") {
    auto f = fixture(c::SubscriptionFamily::TICKER);
    auto r = std::make_shared<Recorder>();
    auto h = open(f, r);
    add(f, h);
    send(f, {{0, u"ALPHA", 1, 10, 0}});
    until(f, [&] {
        return r->values.size() == 1;
    });
    send(f, {{0, u"ALPHA", 2, 20, 0}});
    auto work = turn();
    auto request = f.queue.resetSource(work);
    REQUIRE(request);
    until(f, [&] {
        return f.queue.resetStatus().phase == m::ResetPhase::GLOBAL_ACK_PENDING;
    });
    auto before = f.queue.resetStatus();
    REQUIRE(before.sourceCommitted);
    CHECK(before.discardedPendingFrames == 1);
    CHECK(before.discardedPendingRecords == 1);
    REQUIRE(h.resetNotice());
    work = turn();
    work.ticker.operations = 0;
    auto blocked = f.queue.progress(work);
    REQUIRE_FALSE(blocked);
    CHECK(blocked.error().error == m::QueueError::WORK_LIMIT);
    auto after = f.queue.resetStatus();
    CHECK(after.phase == m::ResetPhase::GLOBAL_ACK_PENDING);
    CHECK(after.actualSourceSequence == before.actualSourceSequence);
    CHECK(r->values == std::vector<std::int64_t>{10});
    auto notice = h.resetNotice();
    REQUIRE(notice);
    CHECK(h.acknowledgeReset(notice->sequence) == m::ControlAdmission::RECORDED);
    until(f, [&] {
        return f.queue.resetStatus().phase == m::ResetPhase::NONE && !h.resetNotice() &&
               h.state() == m::QueueClientState::ACTIVE;
    });
    send(f, {{0, u"ALPHA", 3, 30, 0}});
    until(f, [&] {
        return r->values.size() == 2;
    });
    CHECK(r->values == std::vector<std::int64_t>{10, 30});
}

TEST_CASE("MUX queue empty-view retirement charges fixed mapping visits before source closure") {
    auto f = fixture(c::SubscriptionFamily::HISTORY);
    auto consumer = std::make_shared<Recorder>();
    auto h = open(f, consumer);
    CHECK(h.requestStop(m::StopMode::ABORT) == m::ControlAdmission::RECORDED);
    bool sourceClosed = false;

    for (unsigned n = 0; n < 40; ++n) {
        auto work = turn();
        work.visits = 10;
        auto step = f.queue.progress(work);

        if (!step)
            CHECK(step.error().error == m::QueueError::WORK_LIMIT);

        work = turn();
        auto status = f.queue.rangeStatus(h, {f.schema.recordContext(0), u"ALPHA"}, work);
        REQUIRE_FALSE(status);

        if (status.error().error == m::QueueError::INVALID_CLIENT)
            sourceClosed = true;
    }

    // The configured32 mapping slots must be reset even though the desired map is empty.
    CHECK_FALSE(sourceClosed);
    CHECK_FALSE(h.terminal());
}

TEST_CASE("MUX queue paused STREAM overflow retires only the slow client and reserved stop stays visible") {
    auto f = fixture(c::SubscriptionFamily::STREAM);
    auto fast = std::make_shared<Recorder>();
    auto slow = std::make_shared<Recorder>();
    slow->pause = true;
    auto a = open(f, fast);
    auto small = clientLimits();
    small.dataItems = 4;
    auto b = open(f, slow, small);
    add(f, a);
    add(f, b);
    send(f, {{0, u"ALPHA", 1, 1, 0}});
    until(f, [&] {
        return fast->values.size() == 1 && b.state() == m::QueueClientState::PAUSED;
    });
    send(f, {{0, u"ALPHA", 2, 2, 0}, {0, u"ALPHA", 3, 3, 0}, {0, u"ALPHA", 4, 4, 0}, {0, u"ALPHA", 5, 5, 0}});
    until(f, [&] {
        return fast->values.size() == 5;
    });
    auto charged = f.queue.resources(b);
    REQUIRE(charged);
    CHECK(charged->queuedRecords == 4);
    CHECK(charged->recordOwners == 4);
    send(f, {{0, u"ALPHA", 6, 6, 0}});
    until(f, [&] {
        return fast->values.size() == 6 && b.terminal().has_value();
    });
    REQUIRE(b.terminal()->primary);
    CHECK(b.terminal()->primary->error == m::QueueError::RESOURCE_LIMIT);
    CHECK(b.terminal()->outcome == m::TerminalOutcome::FAILED);
    CHECK(fast->values == std::vector<std::int64_t>{1, 2, 3, 4, 5, 6});
    CHECK(slow->values == std::vector<std::int64_t>{1});
    CHECK(a.state() == m::QueueClientState::ACTIVE);
    CHECK(b.requestStop(m::StopMode::ABORT) == m::ControlAdmission::CLOSED);
}

TEST_CASE("shared decoded STREAM isolates paused quota exhaustion without releasing its retained generation") {
    auto bounds = queueLimits();
    bounds.clients = 2;
    auto f = fixture(c::SubscriptionFamily::STREAM, bounds);
    auto fast = std::make_shared<Recorder>();
    auto slow = std::make_shared<Recorder>();
    fast->retain = true;
    slow->retain = slow->pause = true;
    auto limits = clientLimits();
    limits.compactRecordArena = true;
    auto small = limits;
    small.dataItems = 4;
    auto healthy = open(f, fast, limits);
    auto paused = open(f, slow, small);
    add(f, healthy);
    add(f, paused);

    const Input firstRows[]{{0, u"ALPHA", 1, 1, 0}, {0, u"ALPHA", 2, 2, 0}};
    auto event = admit(f.live, data(firstRows, 15));
    REQUIRE(p::detail::SharedRecordAccess::hasSharedRecords(event));
    auto original = p::detail::SharedRecordAccess::retain(event, event.records().front());
    std::weak_ptr<const c::detail::SharedRecordPayload> lifetime = original;
    auto work = turn();
    REQUIRE(f.queue.admit(std::move(event), work));
    until(f, [&] {
        return fast->values.size() == 2 && paused.state() == m::QueueClientState::PAUSED;
    });
    REQUIRE(fast->retained.size() == 1);
    REQUIRE(slow->retained.size() == 1);
    CHECK(fast->retained.front().records().front().typedValues.data() == original->fields().data());
    CHECK(slow->retained.front().records().front().typedValues.data() == original->fields().data());
    CHECK(f.queue.resources().recordBytes <
          f.queue.resources(healthy)->recordBytes + f.queue.resources(paused)->recordBytes);
    original.reset();
    fast->retained.clear();
    fast->retain = false;
    CHECK(f.queue.resources(healthy)->recordBytes == 0);
    CHECK_FALSE(lifetime.expired());

    send(f, {{0, u"ALPHA", 3, 3, 0}, {0, u"ALPHA", 4, 4, 0}});
    until(f, [&] {
        return fast->values.size() == 4 && f.queue.resources(paused)->queuedRecords == 2;
    });
    CHECK(f.queue.resources(paused)->recordOwners == small.dataItems);
    send(f, {{0, u"ALPHA", 5, 5, 0}});
    until(f, [&] {
        return fast->values.size() == 5 && paused.terminal().has_value();
    });
    REQUIRE(paused.terminal()->primary);
    CHECK(paused.terminal()->primary->error == m::QueueError::RESOURCE_LIMIT);
    CHECK(paused.terminal()->outcome == m::TerminalOutcome::FAILED);
    CHECK(paused.terminal()->hadGap);
    CHECK(slow->values == std::vector<std::int64_t>{1, 2});
    CHECK(f.queue.resources(paused)->queuedRecords == 0);
    CHECK(f.queue.resources(paused)->recordOwners == 2);
    CHECK(f.queue.resources(paused)->recordBytes > 0);
    CHECK(f.queue.resources().recordBytes == f.queue.resources(paused)->recordBytes);
    CHECK(healthy.state() == m::QueueClientState::ACTIVE);

    auto submit = submitTurn();
    auto cleared = healthy.clear(submit);
    REQUIRE(cleared);
    until(f, [&] {
        return cleared->result().has_value() && f.queue.aggregateEntries().empty();
    });
    CHECK(cleared->result()->status == m::CommandStatus::APPLIED);
    add(f, healthy);
    send(f, {{0, u"ALPHA", 6, 6, 0}});
    until(f, [&] {
        return fast->values.size() == 6;
    });
    CHECK(fast->values == std::vector<std::int64_t>{1, 2, 3, 4, 5, 6});
    CHECK(slow->retained.front().records()[1].typedValues[2].raw == 2);
    paused = {};

    auto replacement = std::make_shared<Recorder>();
    work = turn();
    auto blocked = f.queue.open(limits, replacement, work);
    REQUIRE_FALSE(blocked);
    CHECK(blocked.error().error == m::QueueError::RESOURCE_LIMIT);
    CHECK(f.queue.resources().generations == 2);
    std::atomic<bool> valid{false};
    auto held = std::move(slow->retained.front());
    slow->retained.clear();
    std::thread release([batch = std::move(held), &valid]() mutable {
        valid = batch.records().size() == 2 && batch.records()[0].typedValues[2].raw == 1 &&
                batch.records()[1].typedValues[2].raw == 2;
        batch = {};
    });
    release.join();
    CHECK(valid.load());
    CHECK(lifetime.expired());
    until(f, [&] {
        return f.queue.resources().generations == 1;
    });
    CHECK(f.queue.resources().recordBytes == 0);
    auto next = open(f, replacement, limits);
    add(f, next);
    send(f, {{0, u"ALPHA", 7, 7, 0}});
    until(f, [&] {
        return fast->values.size() == 7 && replacement->values.size() == 1;
    });
    CHECK(fast->values == std::vector<std::int64_t>{1, 2, 3, 4, 5, 6, 7});
    CHECK(replacement->values == std::vector<std::int64_t>{7});
    CHECK(healthy.requestStop(m::StopMode::GRACEFUL) == m::ControlAdmission::RECORDED);
    CHECK(next.requestStop(m::StopMode::GRACEFUL) == m::ControlAdmission::RECORDED);
    until(f, [&] {
        return healthy.terminal().has_value() && next.terminal().has_value();
    });
    CHECK(healthy.terminal()->outcome == m::TerminalOutcome::DRAINED);
    CHECK(next.terminal()->outcome == m::TerminalOutcome::DRAINED);
}

TEST_CASE("paused TICKER keeps conflation and reserved controls independent of a healthy consumer") {
    auto f = fixture(c::SubscriptionFamily::TICKER);
    auto fast = std::make_shared<Recorder>();
    auto slow = std::make_shared<Recorder>();
    slow->pause = slow->retain = true;
    auto small = clientLimits();
    small.dataItems = 2;
    small.commandSlots = 1;
    small.resultSlots = 2;
    auto healthy = open(f, fast);
    auto paused = open(f, slow, small);
    add(f, healthy);
    add(f, paused);
    send(f, {{0, u"ALPHA", 1, 10, 0}});
    until(f, [&] {
        return fast->values.size() == 1 && paused.state() == m::QueueClientState::PAUSED;
    });
    send(f, {{0, u"ALPHA", 2, 20, 0}, {0, u"ALPHA", 3, 30, 0}, {0, u"ALPHA", 4, 40, 0}});
    until(f, [&] {
        return fast->values.size() == 2 && f.queue.resources(paused)->queuedRecords == 1;
    });
    CHECK(fast->values == std::vector<std::int64_t>{10, 40});
    CHECK(slow->values == std::vector<std::int64_t>{10});
    CHECK(f.queue.resources(paused)->recordOwners == small.dataItems);
    const c::SubscriptionRequest request{{f.schema.recordContext(0), u"ALPHA"}, {}};
    auto submit = submitTurn();
    auto pending = paused.add(std::span(&request, 1), submit);
    REQUIRE(pending);
    submit = submitTurn();
    auto full = paused.add(std::span(&request, 1), submit);
    REQUIRE_FALSE(full);
    CHECK(full.error() == m::QueueError::COMMAND_LIMIT);
    slow->pause = slow->retain = false;
    CHECK(paused.requestResume() == m::ControlAdmission::RECORDED);
    submit = submitTurn();
    auto cleared = healthy.clear(submit);
    REQUIRE(cleared);
    until(f, [&] {
        return slow->values.size() == 2 && pending->result().has_value() && cleared->result().has_value();
    });
    CHECK(pending->result()->status == m::CommandStatus::APPLIED);
    CHECK(cleared->result()->status == m::CommandStatus::APPLIED);
    CHECK(slow->values == std::vector<std::int64_t>{10, 40});
    CHECK_FALSE(healthy.terminal());
    CHECK_FALSE(paused.terminal());
    CHECK(paused.requestStop(m::StopMode::ABORT) == m::ControlAdmission::RECORDED);
    until(f, [&] {
        return paused.terminal().has_value();
    });
    CHECK(paused.terminal()->outcome == m::TerminalOutcome::ABORTED);
    REQUIRE(slow->retained.size() == 1);
    CHECK(slow->retained.front().records().front().typedValues[2].raw == 10);
    CHECK(f.queue.resources(paused)->recordOwners == 1);
    slow->retained.clear();
    CHECK(f.queue.resources(paused)->recordOwners == 0);
    add(f, healthy);
    send(f, {{0, u"ALPHA", 5, 50, 0}});
    until(f, [&] {
        return fast->values.size() == 3;
    });
    CHECK(fast->values == std::vector<std::int64_t>{10, 40, 50});
    CHECK(healthy.requestStop(m::StopMode::GRACEFUL) == m::ControlAdmission::RECORDED);
    until(f, [&] {
        return healthy.terminal().has_value();
    });
    CHECK(healthy.terminal()->outcome == m::TerminalOutcome::DRAINED);
}

TEST_CASE("MUX queue reserved resume restarts a paused TICKER registration") {
    auto f = fixture(c::SubscriptionFamily::TICKER);
    auto consumer = std::make_shared<Recorder>();
    consumer->pause = true;
    auto h = open(f, consumer);
    add(f, h);
    send(f, {{0, u"ALPHA", 1, 10, 0}});
    until(f, [&] {
        return h.state() == m::QueueClientState::PAUSED;
    });
    send(f, {{0, u"ALPHA", 2, 20, 0}});
    until(f, [&] {
        auto r = f.queue.resources(h);

        return r && r->queuedRecords == 1;
    });
    consumer->pause = false;
    CHECK(h.requestResume() == m::ControlAdmission::RECORDED);
    until(f, [&] {
        return consumer->values.size() == 2;
    });
    CHECK(consumer->values == std::vector<std::int64_t>{10, 20});
    CHECK(h.state() == m::QueueClientState::ACTIVE);
}

TEST_CASE("same-symbol HISTORY demand stays independent for distinct physical records through source reset") {
    auto f = fixture(c::SubscriptionFamily::HISTORY);
    auto first = open(f, std::make_shared<Recorder>());
    auto second = open(f, std::make_shared<Recorder>());
    const auto one = f.schema.recordContext(0);
    const auto two = f.schema.recordContext(1);
    constexpr auto symbol = u"IBM";
    constexpr std::int64_t firstBound = 32;
    constexpr std::int64_t secondBound = -4;
    constexpr auto earlierBound = std::numeric_limits<std::int64_t>::min();
    constexpr auto laterBound = std::numeric_limits<std::int64_t>::max();
    const p::IncomingSubscriptionRecord mapping[]{{7, 1}, {41, 0}};
    const p::OutgoingRecord declarations[]{
        {41, 0, u"Oracle#ONE", {{u"TimeHigh", 8, 0}, {u"TimeLow", 8, 1}, {u"Value", 8, 2}}},
        {7, 1, u"Oracle#TWO", {{u"TimeHigh", 8, 0}, {u"TimeLow", 8, 1}, {u"Value", 8, 2}}}};
    p::SubscriptionWriterWork writerWork{10000, 1000000, 1000000, 1000000};
    auto writer =
        p::SubscriptionWriter::create(f.schema, declarations, {{16, 128, 256, 128, 16384}, 16, 128, 128, 16384},
                                      {8192, 8201, 512, 1024, {8192, 1024}, 65536, 65536, 128}, writerWork);
    REQUIRE(writer);

    const auto command = [&](p::SubscriptionMessage message, const c::SubscriptionRequest &request) {
        auto output = writer->compose(message, std::span(&request, 1), writerWork);
        REQUIRE(output);
        p::FrameReader reader({8192, 8201});
        auto framed = reader.feed(output->bytes());
        REQUIRE(framed.frame);
        p::IncomingSubscriptionWork work{1, 8192, 1024, 4096};
        auto result = p::decodeIncomingSubscription(*framed.frame, f.schema, mapping, {8192, 2, 2, 4, 128, 512}, work);
        REQUIRE(result);

        return std::move(*result);
    };
    const auto apply = [&](const m::MuxHandle &who, const c::RecordContext &record, std::optional<std::int64_t> bound) {
        const auto message = bound ? p::SubscriptionMessage::HISTORY_ADD : p::SubscriptionMessage::HISTORY_REMOVE;
        auto batch = command(message, {{record, symbol}, bound});
        auto work = submitTurn();
        auto ticket = f.queue.submitIncomingSubscription(who, batch, work);
        REQUIRE(ticket);
        applyBeforeSourceSync(f, *ticket);
    };

    auto tracker = m::DemandTracker::create(f.family, {8, 32});
    REQUIRE(tracker);
    m::DemandWork demandWork{64, 8192, 8192};
    const auto poll = [&] {
        auto result = tracker->next(f.queue.aggregateEntries(), demandWork);
        REQUIRE(result);

        return *result;
    };
    const auto acknowledge = [&](m::DemandAction action, const c::RecordContext &record,
                                 std::optional<std::int64_t> bound, std::int32_t sender) {
        auto change = poll();
        REQUIRE(change);
        CHECK(change->action == action);
        CHECK(change->request.key.context.matches(record));
        CHECK(change->request.key.symbol == symbol);
        CHECK(change->request.historyBound == bound);
        const auto message = action == m::DemandAction::ADD ? p::SubscriptionMessage::HISTORY_ADD
                                                            : p::SubscriptionMessage::HISTORY_REMOVE;
        const auto batch = command(message, change->request);
        REQUIRE(batch.entries.size() == 1);
        CHECK(batch.entries.front().senderId == sender);
        CHECK(batch.entries.front().historyBound == bound);
        REQUIRE(tracker->acknowledge(change->sequence));
    };

    apply(first, one, firstBound);
    acknowledge(m::DemandAction::ADD, one, firstBound, 41);
    apply(first, two, secondBound);
    acknowledge(m::DemandAction::ADD, two, secondBound, 7);
    CHECK_FALSE(poll());

    apply(second, one, laterBound);
    CHECK_FALSE(poll());
    apply(second, two, earlierBound);
    acknowledge(m::DemandAction::ADD, two, earlierBound, 7);
    CHECK_FALSE(poll());

    apply(first, one, std::nullopt);
    auto stale = poll();
    REQUIRE(stale);
    CHECK(stale->request.historyBound == laterBound);
    const auto oldSequence = stale->sequence;
    REQUIRE(tracker->reset(demandWork));
    CHECK_FALSE(tracker->acknowledge(oldSequence));

    auto resetWork = turn();
    REQUIRE(f.queue.resetSource(resetWork));
    until(f, [&] {
        return first.resetNotice() && second.resetNotice();
    });
    REQUIRE(first.acknowledgeReset(first.resetNotice()->sequence) == m::ControlAdmission::RECORDED);
    REQUIRE(second.acknowledgeReset(second.resetNotice()->sequence) == m::ControlAdmission::RECORDED);
    until(f, [&] {
        return f.queue.resetStatus().phase == m::ResetPhase::NONE && first.state() == m::QueueClientState::ACTIVE &&
               second.state() == m::QueueClientState::ACTIVE;
    });

    const auto replay = poll();
    REQUIRE(replay);
    CHECK(replay->sequence > oldSequence);
    const auto firstReplayIsOne = replay->request.key.context.matches(one);

    if (firstReplayIsOne) {
        acknowledge(m::DemandAction::ADD, one, laterBound, 41);
        acknowledge(m::DemandAction::ADD, two, earlierBound, 7);
    } else {
        acknowledge(m::DemandAction::ADD, two, earlierBound, 7);
        acknowledge(m::DemandAction::ADD, one, laterBound, 41);
    }

    CHECK_FALSE(poll());

    apply(second, one, std::nullopt);
    acknowledge(m::DemandAction::REMOVE, one, std::nullopt, 41);
    CHECK_FALSE(poll());
    apply(second, two, std::nullopt);
    acknowledge(m::DemandAction::ADD, two, secondBound, 7);
    apply(first, two, std::nullopt);
    acknowledge(m::DemandAction::REMOVE, two, std::nullopt, 7);
    CHECK_FALSE(poll());
}

TEST_CASE("decoded peer commands aggregate first and last demand while ticker clients progress independently") {
    auto f = fixture(c::SubscriptionFamily::TICKER);
    auto slow = std::make_shared<Recorder>();
    auto fast = std::make_shared<Recorder>();
    slow->pause = true;
    slow->retain = true;
    auto first = open(f, slow);
    auto second = open(f, fast);
    auto foreign = fixture(c::SubscriptionFamily::TICKER);
    auto third = open(foreign, fast);
    const auto context = f.schema.recordContext(0);
    const p::IncomingSubscriptionRecord mapping[]{{41, 0}};
    const p::OutgoingRecord declarations[]{
        {41, 0, u"Oracle#ONE", {{u"TimeHigh", 8, 0}, {u"TimeLow", 8, 1}, {u"Value", 8, 2}}}};
    p::SubscriptionWriterWork writerWork{10000, 1000000, 1000000, 1000000};
    auto writer =
        p::SubscriptionWriter::create(f.schema, declarations, {{16, 128, 256, 128, 16384}, 16, 128, 128, 16384},
                                      {8192, 8201, 512, 1024, {8192, 1024}, 65536, 65536, 128}, writerWork);
    REQUIRE(writer);

    const auto decode = [&](p::SubscriptionMessage message, std::u16string_view symbol) {
        const c::SubscriptionRequest request{{context, symbol}, {}};
        auto output = writer->compose(message, std::span(&request, 1), writerWork);
        REQUIRE(output);
        p::FrameReader reader({8192, 8201});
        auto framed = reader.feed(output->bytes());
        REQUIRE(framed.frame);
        p::IncomingSubscriptionWork work{1, 8192, 1024, 4096};
        auto result = p::decodeIncomingSubscription(*framed.frame, f.schema, mapping, {8192, 2, 1, 4, 128, 512}, work);
        REQUIRE(result);

        return std::move(*result);
    };

    auto add = decode(p::SubscriptionMessage::TICKER_ADD, u"ALPHA");
    const auto remove = decode(p::SubscriptionMessage::TICKER_REMOVE, u"ALPHA");
    const auto submit = [&](const m::MuxHandle &client, const p::IncomingSubscriptionBatch &batch) {
        auto work = submitTurn();

        return f.queue.submitIncomingSubscription(client, batch, work);
    };

    const auto wrongFamily = decode(p::SubscriptionMessage::STREAM_ADD, u"ALPHA");
    CHECK(submit(first, wrongFamily).error() == m::QueueError::INVALID_SUBSCRIPTION);
    CHECK(submit(third, add).error() == m::QueueError::INVALID_CLIENT);
    auto wrongContext = add;
    wrongContext.entries.push_back({41, foreign.schema.recordContext(0), u"BETA", {}});
    CHECK(submit(first, wrongContext).error() == m::QueueError::INVALID_CONTEXT);
    CHECK(f.queue.aggregateEntries().empty());

    auto tracker = m::DemandTracker::create(f.family, {32, 4096});
    REQUIRE(tracker);
    m::DemandWork demandWork{64, 8192, 8192};
    const auto next = [&] {
        return tracker->next(f.queue.aggregateEntries(), demandWork).value();
    };

    auto firstAdd = submit(first, add);
    REQUIRE(firstAdd);
    CHECK_FALSE(firstAdd->result());
    CHECK_FALSE(next());
    add.entries[0].symbol = u"REUSED FRAME STORAGE";
    applyBeforeSourceSync(f, *firstAdd);

    auto change = next();
    REQUIRE(change);
    CHECK(change->action == m::DemandAction::ADD);
    CHECK(change->request.key.symbol == u"ALPHA");
    REQUIRE(tracker->acknowledge(change->sequence));
    CHECK_FALSE(next());

    send(f, {{0, u"ALPHA", 1, 10, 0}});
    {
        INFO("slow client pauses after its first quote");
        until(f, [&] {
            return first.state() == m::QueueClientState::PAUSED;
        });
    }
    REQUIRE(slow->retained.size() == 1);

    auto secondAdd = submit(second, decode(p::SubscriptionMessage::TICKER_ADD, u"ALPHA"));
    REQUIRE(secondAdd);
    applyBeforeSourceSync(f, *secondAdd);
    CHECK_FALSE(next());
    {
        INFO("late client receives the retained quote");
        until(f, [&] {
            return fast->values.size() == 1;
        });
    }
    CHECK(fast->values == std::vector<std::int64_t>{10});

    send(f, {{0, u"ALPHA", 2, 20, 0}});
    {
        INFO("fast client receives the second quote");
        until(f, [&] {
            return fast->values.size() == 2;
        });
    }
    send(f, {{0, u"ALPHA", 3, 30, 0}});
    {
        INFO("fast client receives the third quote");
        until(f, [&] {
            return fast->values.size() == 3;
        });
    }
    CHECK(fast->values == std::vector<std::int64_t>{10, 20, 30});
    CHECK(slow->values == std::vector<std::int64_t>{10});
    REQUIRE(slow->retained[0].records().size() == 1);
    CHECK(slow->retained[0].records()[0].typedValues[2].raw == 10);

    slow->retained.clear();
    CHECK(first.requestStop(m::StopMode::ABORT) == m::ControlAdmission::RECORDED);
    {
        INFO("only the disconnected registration terminates");
        until(f, [&] {
            return first.terminal().has_value();
        });
    }
    CHECK_FALSE(next());
    CHECK(submit(first, remove).error() == m::QueueError::INVALID_CLIENT);
    auto lastRemove = submit(second, remove);
    REQUIRE(lastRemove);
    applyBeforeSourceSync(f, *lastRemove);

    change = next();
    REQUIRE(change);
    CHECK(change->action == m::DemandAction::REMOVE);
    CHECK(change->request.key.symbol == u"ALPHA");
    REQUIRE(tracker->acknowledge(change->sequence));
    CHECK_FALSE(next());
}

TEST_CASE("MUX queue retained composite quota and retired generation keep their reservations") {
    auto qlimits = queueLimits();
    qlimits.clients = 1;
    auto f = fixture(c::SubscriptionFamily::STREAM, qlimits);
    auto consumer = std::make_shared<Recorder>();
    consumer->retain = true;
    auto small = clientLimits();
    SUBCASE("independent record allocations") {
    }
    SUBCASE("compact independent arenas") {
        small.compactRecordArena = true;
    }
    small.batchOwners = 1;
    auto h = open(f, consumer, small);
    add(f, h);
    send(f, {{0, u"ALPHA", 1, 10, 0}, {0, u"ALPHA", 2, 20, 0}});
    until(f, [&] {
        return consumer->retained.size() == 1;
    });
    auto before = f.queue.resources(h);
    REQUIRE(before);
    CHECK(before->recordOwners == 2);
    CHECK(before->batchOwners == 1);
    send(f, {{0, u"ALPHA", 3, 30, 0}});
    until(f, [&] {
        return h.terminal().has_value();
    });
    CHECK(h.terminal()->outcome == m::TerminalOutcome::FAILED);
    auto saved = consumer->retained.front();
    consumer->retained.clear();
    h = {};
    auto work = turn();
    auto blocked = f.queue.open(small, consumer, work);
    REQUIRE_FALSE(blocked);
    CHECK(blocked.error().error == m::QueueError::RESOURCE_LIMIT);
    std::atomic<bool> valid{false};
    {
        std::optional<m::MuxQueue> owner(std::move(f.queue));
        owner.reset();
    }
    std::thread release([batch = std::move(saved), &valid]() mutable {
        auto copy = batch;
        valid = copy.records().size() == 2 && copy.records()[1].typedValues[2].raw == 20;
        batch = {};
        copy = {};
    });
    release.join();
    CHECK(valid.load());
}

TEST_CASE("MUX queue held old ports and results fence reuse until actual clear and closure") {
    auto qlimits = queueLimits();
    qlimits.clients = 1;
    auto f = fixture(c::SubscriptionFamily::HISTORY, qlimits);
    auto consumer = std::make_shared<Recorder>();
    auto h = open(f, consumer);
    add(f, h);
    const c::SubscriptionRequest request{{f.schema.recordContext(0), u"ALPHA"}, 2};
    auto sw = submitTurn();
    auto ticket = h.replace(std::span(&request, 1), sw);
    REQUIRE(ticket);
    CHECK(h.requestStop(m::StopMode::ABORT) == m::ControlAdmission::RECORDED);
    until(f, [&] {
        return h.terminal().has_value();
    });
    REQUIRE(ticket->result());
    CHECK(ticket->result()->status == m::CommandStatus::CANCELLED_CLOSING);
    sw = submitTurn();
    CHECK_FALSE(h.add(std::span(&request, 1), sw));
    auto work = turn();
    CHECK_FALSE(f.queue.open(clientLimits(), consumer, work));
    h = {};

    for (unsigned i = 0; i < 40; ++i) {
        work = turn();
        REQUIRE(f.queue.progress(work));
    }

    CHECK(f.queue.resources().generations == 1);
    ticket = {};
    until(f, [&] {
        return f.queue.resources().generations == 0;
    });
    auto next = open(f, consumer);
    add(f, next, 2);
    send(f, {{0, u"ALPHA", 3, 33, 4}, {0, u"ALPHA", 2, 22, 0}});
    until(f, [&] {
        return consumer->values.size() == 2;
    });
    CHECK(consumer->values == std::vector<std::int64_t>{33, 22});
}

TEST_CASE("MUX queue throwing callback isolates one client without retry or cause overwrite") {
    auto f = fixture(c::SubscriptionFamily::STREAM);
    auto bad = std::make_shared<Recorder>();
    bad->throws = true;
    auto good = std::make_shared<Recorder>();
    auto a = open(f, bad);
    auto b = open(f, good);
    add(f, a);
    add(f, b);
    send(f, {{0, u"ALPHA", 1, 10, 0}, {0, u"ALPHA", 2, 20, 0}});
    until(f, [&] {
        return a.terminal().has_value() && good->values.size() == 2;
    });
    REQUIRE(a.terminal()->primary);
    CHECK(a.terminal()->primary->error == m::QueueError::CALLBACK_FAILURE);
    CHECK(bad->values.size() == 2);
    send(f, {{0, u"ALPHA", 3, 30, 0}});
    until(f, [&] {
        return good->values.size() == 3;
    });
    CHECK(bad->values.size() == 2);
    CHECK(b.state() == m::QueueClientState::ACTIVE);
}

TEST_CASE("MUX queue callback self-remove preserves the complete borrowed batch") {
    auto f = fixture(c::SubscriptionFamily::STREAM);
    auto consumer = std::make_shared<Recorder>();
    auto h = open(f, consumer);
    add(f, h);
    std::optional<m::MuxCommandTicket> removal;
    consumer->action = [&] {
        if (removal)
            return;

        const c::SubscriptionKey key{f.schema.recordContext(0), u"ALPHA"};
        auto sw = submitTurn();
        auto t = h.remove(std::span(&key, 1), sw);
        REQUIRE(t);
        removal = std::move(*t);
        CHECK_FALSE(removal->result());
    };
    send(f, {{0, u"ALPHA", 1, 10, 0}, {0, u"ALPHA", 2, 20, 0}});
    until(f, [&] {
        return removal && removal->result().has_value();
    });
    CHECK(consumer->values == std::vector<std::int64_t>{10, 20});
    consumer->action = {};
    send(f, {{0, u"ALPHA", 3, 30, 0}});

    for (unsigned i = 0; i < 100; ++i) {
        auto w = turn();
        REQUIRE(f.queue.progress(w));
    }

    CHECK(consumer->values.size() == 2);
}

TEST_CASE("MUX queue callback stop and recursive progress do not self-wait") {
    auto f = fixture(c::SubscriptionFamily::STREAM);
    auto consumer = std::make_shared<Recorder>();
    auto h = open(f, consumer);
    add(f, h);
    consumer->action = [&] {
        auto w = turn();
        auto recursive = f.queue.progress(w);
        REQUIRE_FALSE(recursive);
        CHECK(recursive.error().error == m::QueueError::REENTRANT);
        CHECK(h.requestStop(m::StopMode::GRACEFUL) == m::ControlAdmission::RECORDED);
    };
    send(f, {{0, u"ALPHA", 1, 10, 0}, {0, u"ALPHA", 2, 20, 0}});
    until(f, [&] {
        return h.terminal().has_value();
    });
    CHECK(h.terminal()->outcome == m::TerminalOutcome::DRAINED);
    CHECK(consumer->values.size() == 2);
}

TEST_CASE("MUX queue HISTORY global reset ACK uses its actual no-work signature") {
    auto f = fixture(c::SubscriptionFamily::HISTORY);
    auto consumer = std::make_shared<Recorder>();
    auto h = open(f, consumer);
    add(f, h);
    send(f, {{0, u"ALPHA", 3, 30, 4}, {0, u"ALPHA", 0, 0, 10}});
    until(f, [&] {
        return range(f, h).completeDeliveredRange;
    });
    auto work = turn();
    REQUIRE(f.queue.resetSource(work));
    until(f, [&] {
        return f.queue.resetStatus().phase == m::ResetPhase::GLOBAL_ACK_PENDING;
    });
    work = turn();
    work.history = {0, 0, 0, 0};
    auto ack = f.queue.progress(work);
    REQUIRE(ack);
    CHECK(f.queue.resetStatus().globalAcknowledged);
    CHECK(f.queue.resetStatus().phase == m::ResetPhase::NONE);
    auto notice = h.resetNotice();
    REQUIRE(notice);
    CHECK(h.acknowledgeReset(notice->sequence + 1) == m::ControlAdmission::STALE);
    CHECK(h.acknowledgeReset(notice->sequence) == m::ControlAdmission::RECORDED);
    until(f, [&] {
        return h.state() == m::QueueClientState::ACTIVE;
    });
    CHECK_FALSE(range(f, h).completeDeliveredRange);
}

TEST_CASE("MUX queue global terminal retains callback failure after its public generation retires") {
    auto f = fixture(c::SubscriptionFamily::STREAM);
    auto bad = std::make_shared<Recorder>();
    bad->throws = true;
    auto good = std::make_shared<Recorder>();
    auto a = open(f, bad);
    auto b = open(f, good);
    add(f, a);
    add(f, b);
    send(f, {{0, u"ALPHA", 1, 10, 0}});
    until(f, [&] {
        return a.terminal().has_value() && good->values.size() == 1;
    });
    a = {};
    until(f, [&] {
        return f.queue.resources().generations == 1 && b.state() == m::QueueClientState::ACTIVE;
    });
    f.queue.requestStop(m::StopMode::GRACEFUL);
    until(f, [&] {
        return f.queue.terminal().has_value();
    });
    CHECK(f.queue.terminal()->outcome == m::TerminalOutcome::FAILED);
    REQUIRE(f.queue.terminal()->primary);
    CHECK(f.queue.terminal()->primary->error == m::QueueError::CALLBACK_FAILURE);
    CHECK(f.queue.terminal()->failedRegistrationCount == 1);
}

TEST_CASE("MUX queue repeated stop preserves published terminal state for every family") {
    for (const auto family :
         {c::SubscriptionFamily::STREAM, c::SubscriptionFamily::TICKER, c::SubscriptionFamily::HISTORY}) {
        for (const auto mode : {m::StopMode::GRACEFUL, m::StopMode::ABORT}) {
            INFO("family=", static_cast<int>(family), " initial mode=", static_cast<int>(mode));
            auto f = fixture(family);
            f.queue.requestStop(mode);
            until(f, [&] {
                return f.queue.terminal().has_value();
            });
            const auto before = *f.queue.terminal();

            for (const auto repeated : {m::StopMode::GRACEFUL, m::StopMode::ABORT, m::StopMode::GRACEFUL}) {
                f.queue.requestStop(repeated);
                CHECK(f.queue.state() == m::QueueState::TERMINAL);
                auto work = turn();
                const auto progress = f.queue.progress(work);
                REQUIRE(progress);
                CHECK(progress->state == m::QueueState::TERMINAL);
                CHECK(f.queue.state() == m::QueueState::TERMINAL);
                REQUIRE(f.queue.terminal());
                const auto after = *f.queue.terminal();
                CHECK(after.outcome == before.outcome);
                CHECK(after.hadGap == before.hadGap);
                CHECK(after.failedRegistrationCount == before.failedRegistrationCount);
                CHECK(after.counts.acceptedRecords == before.counts.acceptedRecords);
                CHECK(after.counts.callbackStartedBatches == before.counts.callbackStartedBatches);
                CHECK(after.primary.has_value() == before.primary.has_value());
                CHECK(after.secondary.has_value() == before.secondary.has_value());
            }
        }
    }
}

TEST_CASE("MUX queue repeated stop retains a callback failure after callback-side abort") {
    auto f = fixture(c::SubscriptionFamily::STREAM);
    auto consumer = std::make_shared<Recorder>();
    auto handle = open(f, consumer);
    add(f, handle);
    consumer->throws = true;
    consumer->action = [&] {
        f.queue.requestStop(m::StopMode::GRACEFUL);
        f.queue.requestStop(m::StopMode::ABORT);
        f.queue.requestStop(m::StopMode::GRACEFUL);
    };
    send(f, {{0, u"ALPHA", 1, 10, 0}});
    until(f, [&] {
        return f.queue.terminal().has_value();
    });
    const auto before = *f.queue.terminal();
    REQUIRE(before.primary);
    CHECK(before.primary->error == m::QueueError::CALLBACK_FAILURE);
    CHECK(before.outcome == m::TerminalOutcome::FAILED);
    const auto delivered = consumer->values.size();

    for (const auto mode : {m::StopMode::GRACEFUL, m::StopMode::ABORT}) {
        f.queue.requestStop(mode);
        CHECK(f.queue.state() == m::QueueState::TERMINAL);
        auto work = turn();
        REQUIRE(f.queue.progress(work));
        REQUIRE(f.queue.terminal());
        const auto after = *f.queue.terminal();
        REQUIRE(after.primary);
        CHECK(after.primary->error == before.primary->error);
        CHECK(after.outcome == before.outcome);
        CHECK(after.failedRegistrationCount == before.failedRegistrationCount);
        CHECK(after.counts.callbackFailedRecords == before.counts.callbackFailedRecords);
        CHECK(after.counts.discarded == before.counts.discarded);
        CHECK(after.secondary.has_value() == before.secondary.has_value());
        CHECK(consumer->values.size() == delivered);
    }
}

TEST_CASE("MUX queue global graceful result cannot hide a paused-client forced abort") {
    auto f = fixture(c::SubscriptionFamily::STREAM);
    auto paused = std::make_shared<Recorder>();
    paused->pause = true;
    auto h = open(f, paused);
    add(f, h);
    send(f, {{0, u"ALPHA", 1, 10, 0}});
    until(f, [&] {
        return h.state() == m::QueueClientState::PAUSED;
    });
    send(f, {{0, u"ALPHA", 2, 20, 0}});
    until(f, [&] {
        auto r = f.queue.resources(h);

        return r && r->queuedRecords == 1;
    });
    f.queue.requestStop(m::StopMode::GRACEFUL);
    until(f, [&] {
        return f.queue.terminal().has_value();
    });
    REQUIRE(h.terminal());
    CHECK(h.terminal()->outcome == m::TerminalOutcome::ABORTED);
    CHECK(f.queue.terminal()->outcome == m::TerminalOutcome::ABORTED);
    CHECK(f.queue.terminal()->hadGap);
}

TEST_CASE("MUX queue graceful stop drains the admitted STREAM prefix before and during routing") {
    for (const bool partialRouting : {false, true}) {
        INFO("partial routing=", partialRouting);
        auto bounds = queueLimits();
        bounds.routeRecords = 2;
        bounds.batchRecords = 1;
        auto f = fixture(c::SubscriptionFamily::STREAM, bounds);
        auto first = std::make_shared<Recorder>();
        auto keeper = std::make_shared<Recorder>();
        keeper->retain = true;
        auto perClient = clientLimits();
        perClient.batchRecords = 1;
        auto firstHandle = open(f, first, perClient);
        auto keeperHandle = open(f, keeper, perClient);
        add(f, firstHandle);
        add(f, keeperHandle);
        send(f, {{0, u"ALPHA", 1, 10, 0},
                 {0, u"BETA", 1, 99, 0},
                 {0, u"ALPHA", 2, 20, 0},
                 {0, u"ALPHA", 3, 30, 0},
                 {0, u"BETA", 2, 98, 0},
                 {0, u"ALPHA", 4, 40, 0}});
        REQUIRE(f.queue.resources().pendingRecords == 6);

        if (partialRouting) {
            until(f, [&] {
                return f.queue.resources().pendingRecords == 2;
            });
            REQUIRE(f.queue.resources().pendingRecords == 2);
        } else {
            CHECK(first->values.empty());
            CHECK(keeper->values.empty());
        }

        f.queue.requestStop(m::StopMode::GRACEFUL);
        const auto type = 15;
        const std::array<Input, 1> later{{{0, u"ALPHA", 5, 50, 0}}};
        auto unadmitted = admit(f.live, data(later, type));
        auto work = turn();
        auto refused = f.queue.admit(std::move(unadmitted), work);
        REQUIRE_FALSE(refused);
        CHECK(refused.error().error == m::QueueError::CLOSING);
        CHECK(unadmitted.records().size() == 1);
        until(f, [&] {
            return f.queue.terminal().has_value();
        });
        REQUIRE(firstHandle.terminal());
        REQUIRE(keeperHandle.terminal());
        const auto terminal = *f.queue.terminal();
        CHECK(terminal.outcome == m::TerminalOutcome::DRAINED);
        CHECK_FALSE(terminal.hadGap);
        CHECK(firstHandle.terminal()->outcome == m::TerminalOutcome::DRAINED);
        CHECK(keeperHandle.terminal()->outcome == m::TerminalOutcome::DRAINED);
        CHECK(first->values == std::vector<std::int64_t>{10, 20, 30, 40});
        REQUIRE(first->values.size() == 4);
        CHECK(keeper->values == first->values);
        CHECK(terminal.counts.acceptedRecords == 6);
        CHECK(terminal.counts.collectorAcknowledged == 4);
        CHECK(terminal.counts.queueAdmitted == 8);
        CHECK(terminal.counts.callbackCompletedRecords == 8);
        CHECK(terminal.counts.discarded == 0);
        CHECK(terminal.counts.sourceRecordsDiscarded == 0);
        CHECK(f.queue.resources().pendingRecords == 0);
        REQUIRE(keeper->retained.size() == 4);
        CHECK(f.queue.resources().batchOwners == 4);
        CHECK(f.queue.resources().dataItems == 4);

        for (std::size_t i = 0; i < keeper->retained.size(); ++i) {
            REQUIRE(keeper->retained[i].records().size() == 1);
            CHECK(keeper->retained[i].records()[0].typedValues[2].raw == first->values[i]);
        }

        keeper->retained.clear();
        CHECK(f.queue.resources().batchOwners == 0);
        CHECK(f.queue.resources().dataItems == 0);
        CHECK(f.queue.terminal()->counts.callbackCompletedRecords == terminal.counts.callbackCompletedRecords);
    }
}

TEST_CASE("MUX queue graceful admitted prefix keeps healthy clients independent of a paused or failed peer") {
    for (const bool callbackFailure : {false, true}) {
        INFO("callback failure=", callbackFailure);
        auto bounds = queueLimits();
        bounds.routeRecords = 2;
        bounds.batchRecords = 1;
        auto f = fixture(c::SubscriptionFamily::STREAM, bounds);
        auto first = std::make_shared<Recorder>();
        auto second = std::make_shared<Recorder>();
        auto troubled = std::make_shared<Recorder>();
        troubled->pause = !callbackFailure;
        troubled->throws = callbackFailure;
        auto perClient = clientLimits();
        perClient.batchRecords = 1;
        auto firstHandle = open(f, first, perClient);
        auto secondHandle = open(f, second, perClient);
        auto troubledHandle = open(f, troubled, perClient);
        add(f, firstHandle);
        add(f, secondHandle);
        add(f, troubledHandle);
        send(f, {{0, u"ALPHA", 1, 10, 0},
                 {0, u"ALPHA", 2, 20, 0},
                 {0, u"ALPHA", 3, 30, 0},
                 {0, u"ALPHA", 4, 40, 0},
                 {0, u"ALPHA", 5, 50, 0},
                 {0, u"ALPHA", 6, 60, 0}});
        f.queue.requestStop(m::StopMode::GRACEFUL);
        until(f, [&] {
            return f.queue.terminal().has_value();
        });
        REQUIRE(firstHandle.terminal());
        REQUIRE(secondHandle.terminal());
        REQUIRE(troubledHandle.terminal());
        CHECK(firstHandle.terminal()->outcome == m::TerminalOutcome::DRAINED);
        CHECK(secondHandle.terminal()->outcome == m::TerminalOutcome::DRAINED);
        CHECK(first->values == std::vector<std::int64_t>{10, 20, 30, 40, 50, 60});
        CHECK(second->values == first->values);
        CHECK(troubled->values == std::vector<std::int64_t>{10});
        CHECK(troubledHandle.terminal()->hadGap);
        const auto terminal = *f.queue.terminal();
        CHECK(terminal.counts.acceptedRecords == 6);
        CHECK(terminal.hadGap);
        CHECK(terminal.counts.discarded > 0);
        CHECK(f.queue.resources().pendingRecords == 0);

        if (callbackFailure) {
            CHECK(troubledHandle.terminal()->outcome == m::TerminalOutcome::FAILED);
            REQUIRE(terminal.primary);
            CHECK(terminal.primary->error == m::QueueError::CALLBACK_FAILURE);
            CHECK(terminal.outcome == m::TerminalOutcome::FAILED);
        } else {
            CHECK(troubledHandle.terminal()->outcome == m::TerminalOutcome::ABORTED);
            CHECK(terminal.outcome == m::TerminalOutcome::ABORTED);
        }
    }
}

TEST_CASE("MUX queue graceful prefix preserves TICKER and HISTORY projections across staging") {
    for (const auto family : {c::SubscriptionFamily::TICKER, c::SubscriptionFamily::HISTORY}) {
        for (const bool staged : {false, true}) {
            INFO("family=", static_cast<int>(family), " staged=", staged);
            auto bounds = queueLimits();
            bounds.batchRecords = 1;
            auto f = fixture(family, bounds);
            auto first = std::make_shared<Recorder>();
            auto keeper = std::make_shared<Recorder>();
            keeper->retain = true;
            auto perClient = clientLimits();
            perClient.batchRecords = 1;
            auto firstHandle = open(f, first, perClient);
            auto keeperHandle = open(f, keeper, perClient);
            add(f, firstHandle, 1);
            add(f, keeperHandle, 1);
            const bool history = family == c::SubscriptionFamily::HISTORY;
            constexpr std::int32_t SNAPSHOT_BEGIN = 4;
            constexpr std::int32_t SNAPSHOT_END = 8;
            send(f, {{0, u"ALPHA", 3, 30, history ? SNAPSHOT_BEGIN : 0},
                     {0, u"ALPHA", 2, 20, 0},
                     {0, u"ALPHA", 1, 10, history ? SNAPSHOT_END : 0}});

            if (staged) {
                until(f, [&] {
                    return f.queue.resources().pendingRecords == 0;
                });
            }

            REQUIRE(first->values.empty());
            REQUIRE(keeper->values.empty());
            f.queue.requestStop(m::StopMode::GRACEFUL);
            until(f, [&] {
                return f.queue.terminal().has_value();
            });
            REQUIRE(firstHandle.terminal());
            REQUIRE(keeperHandle.terminal());
            const auto terminal = *f.queue.terminal();
            const auto expected = history ? std::vector<std::int64_t>{30, 20, 10} : std::vector<std::int64_t>{10};
            CHECK(first->values == expected);
            CHECK(keeper->values == expected);
            CHECK(firstHandle.terminal()->outcome == m::TerminalOutcome::DRAINED);
            CHECK(keeperHandle.terminal()->outcome == m::TerminalOutcome::DRAINED);
            CHECK(terminal.outcome == m::TerminalOutcome::DRAINED);
            CHECK_FALSE(terminal.hadGap);
            CHECK(terminal.counts.acceptedRecords == 3);
            CHECK(terminal.counts.queueAdmitted == 2 * expected.size());
            CHECK(terminal.counts.callbackCompletedRecords == 2 * expected.size());
            CHECK(terminal.counts.discarded == 0);
            CHECK(terminal.counts.sourceRecordsDiscarded == 0);
            CHECK(f.queue.resources().pendingRecords == 0);
            REQUIRE(keeper->retained.size() == expected.size());
            CHECK(f.queue.resources().batchOwners == expected.size());

            for (std::size_t i = 0; i < expected.size(); ++i) {
                REQUIRE(keeper->retained[i].records().size() == 1);
                CHECK(keeper->retained[i].records()[0].typedValues[2].raw == expected[i]);
            }

            keeper->retained.clear();
            CHECK(f.queue.resources().batchOwners == 0);
            CHECK(f.queue.resources().dataItems == 0);
        }
    }
}

TEST_CASE("MUX queue graceful TICKER empty applied desired drains pending source synchronization") {
    auto f = fixture(c::SubscriptionFamily::TICKER);
    auto consumer = std::make_shared<Recorder>();
    auto handle = open(f, consumer);
    add(f, handle);
    send(f, {{0, u"ALPHA", 1, 10, 0}});
    until(f, [&] {
        return consumer->values.size() == 1;
    });
    auto submit = submitTurn();
    auto ticket = handle.clear(submit);
    REQUIRE(ticket);
    applyBeforeSourceSync(f, *ticket);
    REQUIRE(ticket->result()->changed);
    REQUIRE(handle.state() == m::QueueClientState::SYNC_PENDING);
    REQUIRE(f.queue.resources(handle));
    REQUIRE(f.queue.resources(handle)->queuedRecords == 0);
    f.queue.requestStop(m::StopMode::GRACEFUL);
    until(f, [&] {
        return f.queue.terminal().has_value();
    });
    const auto terminal = *f.queue.terminal();
    CHECK(terminal.counts.callbackCompletedRecords == 1);
    CHECK(terminal.counts.discarded == 0);
    CHECK(terminal.outcome == m::TerminalOutcome::DRAINED);
    CHECK_FALSE(terminal.hadGap);
}

TEST_CASE("MUX queue graceful TICKER nonempty initial synchronization preserves unread gap") {
    auto f = fixture(c::SubscriptionFamily::TICKER);
    auto keeperConsumer = std::make_shared<Recorder>();
    auto keeper = open(f, keeperConsumer);
    add(f, keeper);
    send(f, {{0, u"ALPHA", 1, 10, 0}});
    until(f, [&] {
        return keeperConsumer->values.size() == 1;
    });
    auto consumer = std::make_shared<Recorder>();
    auto handle = open(f, consumer);
    const c::SubscriptionRequest wanted{{f.schema.recordContext(0), u"ALPHA"}, {}};
    auto submit = submitTurn();
    auto ticket = handle.add(std::span(&wanted, 1), submit);
    REQUIRE(ticket);
    applyBeforeSourceSync(f, *ticket);
    REQUIRE(handle.state() == m::QueueClientState::SYNC_PENDING);
    REQUIRE(consumer->values.empty());
    f.queue.requestStop(m::StopMode::GRACEFUL);
    until(f, [&] {
        return f.queue.terminal().has_value();
    });
    const auto terminal = *f.queue.terminal();
    CHECK(terminal.outcome == m::TerminalOutcome::ABORTED);
    CHECK(terminal.hadGap);
    CHECK(consumer->values.empty());
}

TEST_CASE("MUX queue graceful TICKER empty synchronization retries one below source operation grant") {
    auto f = fixture(c::SubscriptionFamily::TICKER);
    auto consumer = std::make_shared<Recorder>();
    auto handle = open(f, consumer);
    add(f, handle);
    send(f, {{0, u"ALPHA", 1, 10, 0}});
    until(f, [&] {
        return consumer->values.size() == 1;
    });
    auto submit = submitTurn();
    auto ticket = handle.clear(submit);
    REQUIRE(ticket);
    applyBeforeSourceSync(f, *ticket);
    REQUIRE(handle.state() == m::QueueClientState::SYNC_PENDING);
    f.queue.requestStop(m::StopMode::GRACEFUL);
    bool blocked = false;

    for (unsigned attempt = 0; attempt < 100 && !blocked; ++attempt) {
        auto work = turn();
        work.operations = 1;
        work.ticker.operations = 0;
        const auto result = f.queue.progress(work);

        if (!result) {
            REQUIRE(result.error().error == m::QueueError::WORK_LIMIT);
            blocked = true;
        }
    }

    REQUIRE(blocked);
    CHECK(handle.state() == m::QueueClientState::SYNC_PENDING);
    CHECK_FALSE(handle.terminal());
    CHECK_FALSE(f.queue.terminal());
    auto exact = turn();
    exact.operations = 1;
    exact.ticker.operations = 1;
    const auto synchronized = f.queue.progress(exact);
    REQUIRE(synchronized);
    CHECK(exact.ticker.operations == 0);
    CHECK(handle.state() == m::QueueClientState::CLOSING);
    until(f, [&] {
        return f.queue.terminal().has_value();
    });
    CHECK(f.queue.terminal()->outcome == m::TerminalOutcome::DRAINED);
    CHECK_FALSE(f.queue.terminal()->hadGap);
    CHECK(f.queue.terminal()->counts.discarded == 0);
}

TEST_CASE("MUX queue graceful prefix escalation accounts unrouted source separately from client copies") {
    for (const bool partialRouting : {false, true}) {
        INFO("partial routing=", partialRouting);
        auto bounds = queueLimits();
        bounds.routeRecords = 2;
        auto f = fixture(c::SubscriptionFamily::STREAM, bounds);
        auto first = std::make_shared<Recorder>();
        auto second = std::make_shared<Recorder>();
        auto firstHandle = open(f, first);
        auto secondHandle = open(f, second);
        add(f, firstHandle);
        add(f, secondHandle);
        send(f, {{0, u"ALPHA", 1, 10, 0},
                 {0, u"ALPHA", 2, 20, 0},
                 {0, u"ALPHA", 3, 30, 0},
                 {0, u"ALPHA", 4, 40, 0},
                 {0, u"ALPHA", 5, 50, 0}});

        if (partialRouting) {
            until(f, [&] {
                return f.queue.resources().pendingRecords == 3;
            });
        }

        REQUIRE(first->values.empty());
        REQUIRE(second->values.empty());
        f.queue.requestStop(m::StopMode::GRACEFUL);
        f.queue.requestStop(m::StopMode::ABORT);
        until(f, [&] {
            return f.queue.terminal().has_value();
        });
        REQUIRE(firstHandle.terminal());
        REQUIRE(secondHandle.terminal());
        const auto terminal = *f.queue.terminal();
        CHECK(terminal.outcome == m::TerminalOutcome::ABORTED);
        CHECK(firstHandle.terminal()->outcome == m::TerminalOutcome::ABORTED);
        CHECK(secondHandle.terminal()->outcome == m::TerminalOutcome::ABORTED);
        CHECK(terminal.hadGap);
        CHECK(terminal.unknownEligibility);
        CHECK(terminal.counts.acceptedRecords == 5);
        CHECK(terminal.counts.sourceRecordsDiscarded == (partialRouting ? 3 : 5));
        CHECK(terminal.counts.discarded == (partialRouting ? 4 : 0));
        CHECK(terminal.counts.callbackStartedRecords == 0);
        CHECK(first->values.empty());
        CHECK(second->values.empty());
        CHECK(f.queue.resources().pendingRecords == 0);
        CHECK(f.queue.resources().dataItems == 0);
    }
}

TEST_CASE("MUX queue graceful prefix cannot report a missing HISTORY range as drained") {
    auto f = fixture(c::SubscriptionFamily::HISTORY);
    auto receiver = std::make_shared<Recorder>();
    auto handle = open(f, receiver);
    add(f, handle, 0);
    constexpr std::int32_t SNAPSHOT_BEGIN = 4;
    send(f, {{0, u"ALPHA", 3, 30, SNAPSHOT_BEGIN}, {0, u"ALPHA", 2, 20, 0}});
    f.queue.requestStop(m::StopMode::GRACEFUL);
    until(f, [&] {
        return f.queue.terminal().has_value();
    });
    REQUIRE(handle.terminal());
    const auto terminal = *f.queue.terminal();
    CHECK(receiver->values == std::vector<std::int64_t>{30, 20});
    CHECK(handle.terminal()->outcome == m::TerminalOutcome::ABORTED);
    CHECK(terminal.outcome == m::TerminalOutcome::ABORTED);
    CHECK(terminal.hadGap);
    CHECK(terminal.counts.callbackCompletedRecords == 2);
    CHECK(terminal.counts.discarded == 0);
    CHECK(terminal.counts.sourceRecordsDiscarded == 0);
    CHECK(f.queue.resources().pendingRecords == 0);
}

namespace {
p::LiveSession genericSession(const c::LocalSchema &local) {
    std::vector<p::OutgoingRecord> declarations;

    for (const auto &r : local.records()) {
        p::OutgoingRecord declaration{17 + r.id, r.id, r.name, {}};

        for (std::size_t field = 0; field < r.fields.size(); ++field) {
            const auto lookup = std::ranges::find_if(r.lookups, [field](const auto &entry) {
                return entry.fieldId == field;
            });
            REQUIRE(lookup != r.lookups.end());
            declaration.fields.push_back(
                {lookup->name, r.fields[field].serialTypeId, static_cast<std::int32_t>(field)});
        }

        declarations.push_back(std::move(declaration));
    }

    auto copy = local;
    p::SubscriptionWriterWork writerWork{10000, 1000000, 1000000, 1000000};
    auto writer = p::SubscriptionWriter::create(local, declarations, {{16, 128, 256, 128, 16384}, 16, 128, 128, 16384},
                                                {8192, 8201, 512, 1024, {8192, 1024}, 65536, 65536, 128}, writerWork);
    REQUIRE(writer);
    auto work = liveTurn();
    auto live = p::LiveSession::create(std::move(copy), std::move(*writer), liveLimits(), work);
    REQUIRE(live);
    (void)admit(*live, ready());

    return std::move(*live);
}

/** Copy actual generic raw values without business conversion.
 * @param fields Actual admitted tagged fields.
 * @return Deep owned exact payload.
 */
std::vector<c::FieldValue> copyFields(std::span<const p::LiveFieldValueView> fields) {
    std::vector<c::FieldValue> result;

    for (const auto &f : fields) {
        c::FieldValue v{f.type, f.raw};

        if (f.units) {
            v.units = std::u16string(*f.units);
        }

        if (f.bytes) {
            v.bytes = std::vector<std::byte>(f.bytes->begin(), f.bytes->end());
        }

        result.push_back(std::move(v));
    }

    return result;
}

/** Detach a projected value for the existing prepared event mapping APIs.
 * @param fields Exact complete projected fields, including extras.
 * @return Deep owned generic values with no protocol lease.
 */
std::vector<c::FieldValue> copyMuxFields(std::span<const m::MuxFieldValueView> fields) {
    std::vector<c::FieldValue> result;

    for (const auto &f : fields) {
        c::FieldValue v{f.type, f.raw};

        if (f.units) {
            v.units = std::u16string(*f.units);
        }

        if (f.bytes) {
            v.bytes = std::vector<std::byte>(f.bytes->begin(), f.bytes->end());
        }

        result.push_back(std::move(v));
    }

    return result;
}

/** Append one exact symbolic source prefix with independent flags and sender identity.
 * @param out Owned payload.
 * @param flags Exact raw input flags.
 * @param symbol Exact UTF16.
 * @param sender Actual directional sender.
 */
void prefix(std::vector<std::byte> &out, std::int32_t flags, std::u16string_view symbol, std::int32_t sender) {
    out.push_back(std::byte{0xf9});
    number(out, flags);
    out.push_back(std::byte{0xfd});
    number(out, static_cast<std::int64_t>(symbol.size()));

    for (auto unit : symbol) {
        std::array<std::byte, 4> encoded{};
        const auto result = e::writeUtfChar(unit, encoded);
        REQUIRE(result.status == e::Status::OK);
        out.insert(out.end(), encoded.begin(), encoded.begin() + static_cast<std::ptrdiff_t>(result.written));
    }

    number(out, sender);
}

/** Describe one complete caller-configured record using its explicit lookup names.
 * @param local Complete local schema.
 * @param sender Incoming directional ID.
 * @return Actual DESCRIBE_RECORDS envelope.
 */
std::vector<std::byte> genericDescription(const c::LocalSchema &local, std::int32_t sender = 17) {
    const auto &r = local.records()[0];
    std::vector<std::byte> body;
    number(body, sender);
    text(body, r.name);
    number(body, static_cast<std::int64_t>(r.fields.size()));

    for (std::size_t field = 0; field < r.fields.size(); ++field) {
        const auto found = std::ranges::find_if(r.lookups, [field](const auto &k) {
            return k.fieldId == field;
        });
        REQUIRE(found != r.lookups.end());
        text(body, found->name);
        number(body, r.fields[field].serialTypeId);
    }

    return frame(2, body);
}
} // namespace

namespace {
/** Retain actual arbitrary complete callback records, without a three-field assumption. */
struct Snapshot : m::MuxConsumer {
    std::vector<m::OwnedMuxBatch> batches; ///< Immutable caller-held allocations.

    m::BatchAction onBatch(const m::BorrowedMuxBatch &batch) override {
        batches.push_back(batch.retain());

        return m::BatchAction::CONTINUE;
    }
};

/** Build the same explicit queue profile for arbitrary validated complete schemas.
 * @param local Actual caller schema.
 * @param family Immutable family.
 * @return Actual composed owner.
 */
m::MuxQueue queueFor(const c::LocalSchema &local, c::SubscriptionFamily family) {
    auto work = turn();
    std::expected<m::MuxQueue, m::QueueFailure> result =
        std::unexpected(m::QueueFailure{m::QueueError::INVALID_STATE, {}});

    if (family == c::SubscriptionFamily::STREAM)
        result = m::MuxQueue::createStream(local, muxLimits(), desiredLimits(),
                                           {8, 256, 4 * 1024 * 1024, 8 * 1024 * 1024}, queueLimits(), work);
    else if (family == c::SubscriptionFamily::TICKER)
        result = m::MuxQueue::createTicker(local, muxLimits(),
                                           {4, 32, 64, 4 * 1024 * 1024, 16 * 1024 * 1024, desiredLimits()},
                                           {false, 100}, queueLimits(), work);
    else
        result = m::MuxQueue::createHistory(
            local, muxLimits(),
            {32, 256, 128, 64, 4 * 1024 * 1024, 4, 128, 64, 4 * 1024 * 1024, 32 * 1024 * 1024, desiredLimits()},
            {false, 100, 10000}, queueLimits(), work);

    REQUIRE(result);

    return std::move(*result);
}

/** Apply exact IBM interest in a real graph.
 * @param f Source and queue.
 * @param h Port.
 */
void addIbm(Fixture &f, m::MuxHandle &h) {
    const c::SubscriptionRequest request{{f.schema.recordContext(0), u"IBM"},
                                         f.family == c::SubscriptionFamily::HISTORY ? std::optional<std::int64_t>{0}
                                                                                    : std::nullopt};
    auto sw = submitTurn();
    auto t = h.add(std::span(&request, 1), sw);
    REQUIRE(t);
    until(f, [&] {
        return h.state() == m::QueueClientState::ACTIVE && t->result().has_value();
    });
    REQUIRE(t->result()->status == m::CommandStatus::APPLIED);
}

/** Transfer an already admitted actual event with bounded deterministic fair pumping.
 * @param f Graph.
 * @param event Complete live owner.
 */
void transfer(Fixture &f, p::LiveEvent &&event) {
    for (unsigned n = 0; n < 20000; ++n) {
        auto w = turn();
        auto a = f.queue.admit(std::move(event), w);

        if (a)
            return;

        REQUIRE(a.error().error == m::QueueError::BUSY);
        REQUIRE(f.queue.progress(w));
    }

    FAIL("bounded transfer did not progress");
}
} // namespace

TEST_CASE("MUX queue preserves full materialized Quote and Profile bodies through all actual collectors") {
    const c::SchemaLimits bounds{16, 128, 256, 128, 16384};

    for (const bool profile : {false, true})
        for (const auto family :
             {c::SubscriptionFamily::STREAM, c::SubscriptionFamily::TICKER, c::SubscriptionFamily::HISTORY}) {
            auto defaults = profile ? q::defaultProfileSchema(bounds) : q::defaultQuoteSchema(bounds);
            REQUIRE(defaults);
            const std::size_t fields = profile ? 16 : 8;
            REQUIRE(defaults->records()[0].fields.size() == fields);
            auto ordinary = c::LocalSchema::create(defaults->records(), bounds, c::LocalProfile::BINARY_FIELDS_V1);
            REQUIRE(ordinary);
            std::vector<std::byte> descriptor, payload;
            std::vector<c::FieldValue> expected;
            {
                auto source = genericSession(*ordinary);
                const auto relative = profile ? "tests/fixtures/encoding/field-types/expected/profile-stream.qtp"
                                              : "tests/fixtures/protocol/quote/expected/time-1.qtp";
                std::ifstream in(std::filesystem::path(ORG_TTLDTOR_QDCXX_MUX_QUEUE_SOURCE_ROOT) / relative,
                                 std::ios::binary);
                REQUIRE(in);
                const std::vector<char> bytes((std::istreambuf_iterator<char>(in)), {});
                const auto input = std::as_bytes(std::span(bytes));
                p::FrameReader reader(liveLimits().frame);
                std::size_t offset = 0;

                while (offset < input.size()) {
                    auto r = reader.feed(input.subspan(offset));
                    REQUIRE(r.frame);
                    offset += r.accepted;

                    if (r.frame->type == 2) {
                        descriptor = r.frame->payload;
                        (void)admit(source, frame(2, descriptor));
                    } else if (r.frame->type == 15) {
                        payload = r.frame->payload;
                        auto event = admit(source, frame(15, payload));
                        REQUIRE(event.records().size() == 1);
                        expected = copyFields(event.records()[0].typedValues);
                    }
                }
            }
            REQUIRE(expected.size() == fields);
            std::vector<c::LocalRecord> records(defaults->records().begin(), defaults->records().end());

            if (family == c::SubscriptionFamily::HISTORY) {
                records[0].hasTime = true;
                records[0].indexedTimeLayout = c::IndexedTimePairInt32{fields, fields + 1};
                records[0].fields.push_back({8});
                records[0].fields.push_back({8});
                records[0].lookups.push_back({u"History.IndexHigh", fields});
                records[0].lookups.push_back({u"History.IndexLow", fields + 1});
            }

            auto local = c::LocalSchema::create(records, bounds, c::LocalProfile::BINARY_FIELDS_V1);
            REQUIRE(local);
            auto snapshot = std::make_shared<Snapshot>();
            {
                Fixture f{*local, genericSession(*local), queueFor(*local, family), family};
                auto work = turn();
                auto handle = f.queue.open(clientLimits(), snapshot, work);
                REQUIRE(handle);
                addIbm(f, *handle);
                const auto sender = e::readCompactInt(descriptor);
                REQUIRE(sender.status == e::Status::OK);

                if (family == c::SubscriptionFamily::HISTORY) {
                    auto rest = std::span<const std::byte>(descriptor).subspan(sender.consumed);
                    auto name = e::readUtfString(rest, {8192, 1024});
                    REQUIRE(name.status == e::Status::OK);
                    REQUIRE(name.value);
                    rest = rest.subspan(name.consumed);
                    auto n = e::readCompactInt(rest);
                    REQUIRE(n.status == e::Status::OK);
                    rest = rest.subspan(n.consumed);
                    std::vector<std::byte> d;
                    number(d, sender.value);
                    text(d, *name.value);
                    number(d, n.value + 2);
                    d.insert(d.end(), rest.begin(), rest.end());
                    text(d, u"History.IndexHigh");
                    number(d, 8);
                    text(d, u"History.IndexLow");
                    number(d, 8);
                    descriptor = std::move(d);
                }

                (void)admit(f.live, frame(2, descriptor));
                std::vector<std::byte> body;

                if (family == c::SubscriptionFamily::HISTORY) {
                    body.push_back(std::byte{0xf9});
                    number(body, 4);
                }

                body.insert(body.end(), payload.begin(), payload.end());

                if (family == c::SubscriptionFamily::HISTORY) {
                    number(body, 0);
                    number(body, 7);
                }

                const auto type =
                    family == c::SubscriptionFamily::STREAM ? 15 : (family == c::SubscriptionFamily::TICKER ? 10 : 20);
                auto event = admit(f.live, frame(type, body));
                transfer(f, std::move(event));
                until(f, [&] {
                    return !snapshot->batches.empty();
                });
            }
            REQUIRE(snapshot->batches[0].records().size() == 1);
            const auto &record = snapshot->batches[0].records()[0];
            const auto values = copyMuxFields(record.typedValues);
            REQUIRE(values.size() == fields + (family == c::SubscriptionFamily::HISTORY ? 2 : 0));
            CHECK(record.context.matches(local->recordContext(0)));
            CHECK(record.symbol == u"IBM");
            REQUIRE(record.source);

            for (std::size_t n = 0; n < fields; ++n) {
                CHECK(values[n].type == expected[n].type);
                CHECK(values[n].raw == expected[n].raw);
                CHECK(values[n].units == expected[n].units);
                CHECK(values[n].bytes == expected[n].bytes);
            }

            const q::MappingLimits mappingLimits{128, 256, 32, 64, 128, 128, 16384, 1000000};

            if (profile) {
                auto mapping = q::PreparedProfile::prepare(*local, 0, mappingLimits);
                REQUIRE(mapping);
                auto mapped = mapping->map(u"IBM", {record.context, values}, {128, 1024, 8192}, 128);
                REQUIRE(mapped);
                CHECK(mapped->flags == 224);
                CHECK(mapped->statusReason == expected[15].units);
            } else {
                auto mapping = q::PreparedQuote::prepare(*local, 0, mappingLimits);
                REQUIRE(mapping);
                auto mapped = mapping->map(u"IBM", {record.context, values}, 128);
                REQUIRE(mapped);
                CHECK(mapped->timeMs == 1000);
            }
        }
}

TEST_CASE("MUX queue detached generic nullable UTF16 opaque and single64 payload survives owner destruction") {
    const c::LocalRecord definition{0,
                                    u"Generic#History",
                                    true,
                                    {{104}, {10}, {137}, {9}, {233}, {249}, {56}},
                                    {{u"Index", 0},
                                     {u"Units", 1},
                                     {u"String", 2},
                                     {u"Bytes", 3},
                                     {u"Custom", 4},
                                     {u"Marshalled", 5},
                                     {u"Extra", 6}},
                                    c::IndexedTimeSingleInt64{0}};
    auto local = c::LocalSchema::create(std::span(&definition, 1), {16, 128, 256, 128, 16384},
                                        c::LocalProfile::BINARY_FIELDS_V1);
    REQUIRE(local);
    auto snapshot = std::make_shared<Snapshot>();
    const std::u16string symbol{u'S', char16_t{0}, char16_t{0xd800}};
    const std::u16string units{char16_t{0}, u'A', char16_t{0xd800}};
    {
        Fixture f{*local, genericSession(*local), queueFor(*local, c::SubscriptionFamily::HISTORY),
                  c::SubscriptionFamily::HISTORY};
        auto w = turn();
        auto h = f.queue.open(clientLimits(), snapshot, w);
        REQUIRE(h);
        const c::SubscriptionRequest request{{local->recordContext(0), symbol}, 0};
        auto sw = submitTurn();
        auto ticket = h->add(std::span(&request, 1), sw);
        REQUIRE(ticket);
        until(f, [&] {
            return h->state() == m::QueueClientState::ACTIVE && ticket->result().has_value();
        });
        (void)admit(f.live, genericDescription(*local));
        std::vector<std::byte> body;
        prefix(body, 4, symbol, 17);
        number(body, 7);
        std::array<std::byte, 128> encoded{};
        auto chars = e::writeCharArray(units, encoded, {128, 32});
        REQUIRE(chars.status == e::Status::OK);
        body.insert(body.end(), encoded.begin(), encoded.begin() + static_cast<std::ptrdiff_t>(chars.written));
        number(body, -1);
        number(body, 0);
        number(body, 3);
        body.insert(body.end(), {std::byte{0}, std::byte{0xff}, std::byte{1}});
        number(body, -1);
        number(body, -5);
        auto event = admit(f.live, frame(20, body));
        transfer(f, std::move(event));
        until(f, [&] {
            return !snapshot->batches.empty();
        });
    }
    auto saved = snapshot->batches.front();
    snapshot->batches.clear();
    std::atomic<bool> exact{false};
    std::thread reader([batch = std::move(saved), &exact, &symbol, &units]() mutable {
        const auto &r = batch.records()[0];
        const auto &f = r.typedValues;
        exact = r.symbol == symbol && r.rawTime == 7 && f.size() == 7 && f[1].units && *f[1].units == units &&
                !f[2].units && f[3].bytes && f[3].bytes->empty() && f[4].bytes && f[4].bytes->size() == 3 &&
                (*f[4].bytes)[1] == std::byte{0xff} && !f[5].bytes && f[6].raw == -5;
        batch = {};
    });
    reader.join();
    CHECK(exact.load());
}

namespace {
/** Actual pure source reference; no delivery algorithm is reproduced by the queue test. */
struct Reference {
    std::optional<s::StreamCollector> stream;       ///< Actual STREAM staging owner.
    std::optional<s::TickerCollector> ticker;       ///< Actual shared TICKER cache.
    std::optional<s::HistoryCollector> history;     ///< Actual shared HISTORY cache.
    s::TickerViewToken tickerView;                  ///< Actual pure reference interest.
    s::HistoryViewToken historyView;                ///< Actual pure reference interest.
    std::vector<std::int64_t> values;               ///< Copied real pure outputs.
    std::vector<std::int32_t> flags;                ///< Copied real produced flags.
    std::vector<std::optional<std::int64_t>> times; ///< Copied actual history indexes only.

    /** Construct an actual sole reference view.
     * @param local Exact immutable input context.
     * @param family Source family.
     */
    Reference(const c::LocalSchema &local, c::SubscriptionFamily family) {
        auto work = turn();
        const c::SubscriptionRequest request{{local.recordContext(0), u"ALPHA"},
                                             family == c::SubscriptionFamily::HISTORY ? std::optional<std::int64_t>{0}
                                                                                      : std::nullopt};

        if (family == c::SubscriptionFamily::STREAM) {
            auto desired = c::SubscriptionState::create(local, family, desiredLimits());
            REQUIRE(desired);
            REQUIRE(desired->add(std::span(&request, 1), work.desired));
            auto owner = s::StreamCollector::create(std::move(*desired), {8, 256, 4 * 1024 * 1024, 8 * 1024 * 1024},
                                                    work.stream);
            REQUIRE(owner);
            stream.emplace(std::move(*owner));
        } else if (family == c::SubscriptionFamily::TICKER) {
            auto copy = local;
            auto owner = s::TickerCollector::create(std::move(copy),
                                                    {4, 32, 64, 4 * 1024 * 1024, 16 * 1024 * 1024, desiredLimits()},
                                                    {false, 100}, work.ticker);
            REQUIRE(owner);
            ticker.emplace(std::move(*owner));
            auto view = ticker->openView(work.ticker);
            REQUIRE(view);
            tickerView = *view;
            REQUIRE(ticker->add(tickerView, std::span(&request, 1), work.desired, work.ticker));
        } else {
            auto copy = local;
            auto owner = s::HistoryCollector::create(
                std::move(copy),
                {32, 256, 128, 64, 4 * 1024 * 1024, 4, 128, 64, 4 * 1024 * 1024, 32 * 1024 * 1024, desiredLimits()},
                {false, 100, 10000}, work.history);
            REQUIRE(owner);
            history.emplace(std::move(*owner));
            auto view = history->openView({true}, work.history);
            REQUIRE(view);
            historyView = *view;
            REQUIRE(history->add(historyView, std::span(&request, 1), work.desired, work.history));
        }
    }

    /** Stage and fully drain the actual source before the next controlled input.
     * @param event Actual admitted owner, consumed only by the real source.
     */
    void apply(p::LiveEvent &&event) {
        auto w = turn();

        if (stream)
            REQUIRE(stream->stage(std::move(event), w.stream));
        else if (ticker)
            REQUIRE(ticker->stage(std::move(event), w.ticker));
        else
            REQUIRE(history->stage(std::move(event), w.history));

        for (unsigned n = 0; n < 512; ++n) {
            w = turn();

            if (stream) {
                auto o = stream->front(w.stream);
                REQUIRE(o);

                if (!*o)
                    return;

                values.push_back((**o).record->typedValues[2].raw);
                flags.push_back((**o).record->eventFlags);
                times.push_back({});
                REQUIRE(stream->pop(w.stream));
            } else if (ticker) {
                auto o = ticker->front(tickerView, w.ticker);
                REQUIRE(o);

                if (!*o)
                    return;

                values.push_back((**o).value.sourceRecord->typedValues[2].raw);
                flags.push_back((**o).deliveryFlags);
                times.push_back({});
                REQUIRE(ticker->pop(tickerView, w.ticker));
            } else {
                auto o = history->front(historyView, w.history);
                REQUIRE(o);

                if (!*o)
                    return;

                values.push_back((**o).record.fields[2].raw);
                flags.push_back((**o).record.eventFlags);
                times.push_back((**o).record.rawTime);
                REQUIRE(history->pop(historyView, w.history));
            }
        }

        FAIL("bounded real reference drain exceeded its finite input profile");
    }
};
} // namespace

TEST_CASE("MUX queue sustained fast stalled and churning registrations match real source outputs beyond turn quota") {
    for (const auto family :
         {c::SubscriptionFamily::STREAM, c::SubscriptionFamily::TICKER, c::SubscriptionFamily::HISTORY}) {
        auto bounds = queueLimits();
        bounds.sourceRecords = 8;
        bounds.routeRecords = 2;
        auto f = fixture(family, bounds);
        auto referenceSession = session(f.schema);
        Reference reference(f.schema, family);
        auto a = std::make_shared<Recorder>();
        auto b = std::make_shared<Recorder>();
        auto slow = std::make_shared<Recorder>();
        slow->pause = true;
        auto fastA = open(f, a);
        auto fastB = open(f, b);
        auto small = clientLimits();
        small.dataItems = 2;
        auto stalled = open(f, slow, small);
        add(f, fastA);
        add(f, fastB);
        add(f, stalled);
        std::size_t peakRecords = 0, peakBytes = 0, peakResident = 0, churned = 0;
        auto sample = [&] {
            const auto resources = f.queue.resources();
            peakRecords = std::max(peakRecords, resources.dataItems);
            peakBytes = std::max(peakBytes, resources.recordBytes);
            peakResident = std::max(peakResident, resources.residentBytes);
        };
        a->action = sample;
        b->action = sample;
        slow->action = sample;

        for (std::int32_t step = 0; step < 300; ++step) {
            std::vector<Input> inputs;

            if (family == c::SubscriptionFamily::HISTORY && !step)
                inputs = {{0, u"ALPHA", 3, 1, 4}, {0, u"ALPHA", 0, 0, 10}};
            else
                inputs = {{0, u"ALPHA", 3, step * 2 + 1, 0},
                          {0, u"BETA", 3, 999, 0},
                          {0, u"ALPHA", 3, step * 2 + 2, 0},
                          {0, u"ALPHA", 3, step * 2 + 2, 0}};

            const auto type =
                family == c::SubscriptionFamily::STREAM ? 15 : (family == c::SubscriptionFamily::TICKER ? 10 : 20);
            const auto encoded = data(std::span<const Input>(inputs), type);
            auto actual = admit(f.live, encoded);
            auto pure = admit(referenceSession, encoded);
            REQUIRE(actual.records().size() == pure.records().size());

            for (std::size_t n = 0; n < actual.records().size(); ++n) {
                const auto &x = actual.records()[n];
                const auto &y = pure.records()[n];
                CHECK(x.symbol == y.symbol);
                CHECK(x.eventFlags == y.eventFlags);
                REQUIRE(x.typedValues.size() == y.typedValues.size());

                for (std::size_t j = 0; j < x.typedValues.size(); ++j)
                    CHECK(x.typedValues[j].raw == y.typedValues[j].raw);
            }

            reference.apply(std::move(pure));
            transfer(f, std::move(actual));
            until(f, [&] {
                return a->values.size() == reference.values.size() && b->values.size() == reference.values.size();
            });
            CHECK(a->values == reference.values);
            CHECK(a->flags == reference.flags);
            CHECK(a->times == reference.times);
            CHECK(b->values == a->values);
            CHECK(b->flags == a->flags);
            CHECK(b->times == a->times);
            const auto resources = f.queue.resources();
            peakRecords = std::max(peakRecords, resources.dataItems);
            peakBytes = std::max(peakBytes, resources.recordBytes);
            peakResident = std::max(peakResident, resources.residentBytes);
            CHECK(resources.residentBytes <= resources.reservedBytes);
            CHECK(resources.reservedBytes <= bounds.residentBytes);

            if (step && step % 25 == 0) {
                auto observer = std::make_shared<Recorder>();
                auto transient = open(f, observer);
                add(f, transient);
                CHECK(transient.requestStop(m::StopMode::ABORT) != m::ControlAdmission::CLOSED);
                until(f, [&] {
                    return transient.terminal().has_value();
                });
                transient = {};
                until(f, [&] {
                    return f.queue.resources().generations == 3;
                });
                ++churned;
            }
        }

        std::filesystem::create_directories(ORG_TTLDTOR_QDCXX_MUX_QUEUE_OBSERVATIONS);
        const auto familyName = family == c::SubscriptionFamily::STREAM
                                    ? "stream"
                                    : (family == c::SubscriptionFamily::TICKER ? "ticker" : "history");
        std::ofstream trace(std::filesystem::path(ORG_TTLDTOR_QDCXX_MUX_QUEUE_OBSERVATIONS) /
                                (std::string(familyName) + "-source-equivalence.tsv"),
                            std::ios::binary);
        trace << "layer\tordinal\tvalue\tflags\traw-time\n";

        for (std::size_t n = 0; n < reference.values.size(); ++n) {
            for (const bool actual : {false, true}) {
                trace << (actual ? "queue" : "pure-reference") << '\t' << n << '\t'
                      << (actual ? a->values[n] : reference.values[n]) << '\t'
                      << (actual ? a->flags[n] : reference.flags[n]) << '\t';
                const auto time = actual ? a->times[n] : reference.times[n];

                if (time)
                    trace << *time;
                else
                    trace << "none";

                trace << '\n';
            }
        }

        REQUIRE(trace.good());
        std::ofstream metrics(std::filesystem::path(ORG_TTLDTOR_QDCXX_MUX_QUEUE_OBSERVATIONS) /
                                  (std::string(familyName) + "-workload.tsv"),
                              std::ios::binary);
        metrics << "frames\tsource-turn-record-quota\tpure-output-records\thealthy-client-count\tchurned\tobserved-"
                   "record-peak\tobserved-record-byte-peak\tobserved-resident-peak\n300\t"
                << bounds.sourceRecords << '\t' << reference.values.size() << "\t2\t" << churned << '\t' << peakRecords
                << '\t' << peakBytes << '\t' << peakResident << '\n';
        REQUIRE(metrics.good());
        REQUIRE(stalled.terminal());
        CHECK(stalled.terminal()->outcome == m::TerminalOutcome::FAILED);
        CHECK(stalled.terminal()->primary->error == m::QueueError::RESOURCE_LIMIT);
        CHECK(a->values.size() > bounds.sourceRecords);
        CHECK(churned == 11);
        CHECK(peakRecords <= bounds.dataItems);
        CHECK(peakBytes <= bounds.recordBytes);
        CHECK(peakResident <= bounds.residentBytes);
        CHECK(fastA.requestStop(m::StopMode::GRACEFUL) == m::ControlAdmission::RECORDED);
        CHECK(fastB.requestStop(m::StopMode::GRACEFUL) == m::ControlAdmission::RECORDED);
        until(f, [&] {
            return fastA.terminal().has_value() && fastB.terminal().has_value();
        });
        CHECK(fastA.terminal()->outcome == m::TerminalOutcome::DRAINED);
        CHECK(fastB.terminal()->outcome == m::TerminalOutcome::DRAINED);
        fastA = {};
        fastB = {};
        stalled = {};
        until(f, [&] {
            return f.queue.resources().generations == 0;
        });
        CHECK(f.queue.resources().dataItems == 0);
        CHECK(f.queue.resources().recordBytes == 0);
        CHECK(f.queue.resources().batchOwners == 0);
        CHECK(f.queue.resources().batchBytes == 0);
    }
}

TEST_CASE("MUX queue producer submissions controls completions and public retirement use detached thread safe ports") {
    auto f = fixture(c::SubscriptionFamily::STREAM);
    auto consumer = std::make_shared<Recorder>();
    auto h = open(f, consumer);
    add(f, h);
    std::atomic<bool> done{false};
    std::atomic<std::size_t> accepted{0}, rejected{0};
    std::thread producer([handle = h, &done, &accepted, &rejected, context = f.schema.recordContext(0)]() mutable {
        std::array<m::MuxCommandTicket, 8> retained;
        const c::SubscriptionRequest request{{context, u"ALPHA"}, {}};

        for (unsigned n = 0; n < 1000; ++n) {
            auto copy = handle;
            auto work = submitTurn();
            auto ticket = copy.add(std::span(&request, 1), work);

            if (ticket) {
                ++accepted;
                retained[n % retained.size()] = *ticket;
                (void)retained[n % retained.size()].result();
            } else {
                CHECK(
                    (ticket.error() == m::QueueError::COMMAND_LIMIT || ticket.error() == m::QueueError::RESULT_LIMIT));
                ++rejected;
            }

            copy.requestResume();
        }

        handle.requestStop(m::StopMode::GRACEFUL);
        handle = {};
        done = true;
    });

    for (unsigned n = 0; n < 1000000 && !done.load(); ++n) {
        auto work = turn();
        REQUIRE(f.queue.progress(work));
        std::this_thread::yield();
    }

    producer.join();
    REQUIRE(done.load());
    CHECK(accepted + rejected == 1000);
    CHECK(accepted > 0);
    until(f, [&] {
        return h.terminal().has_value();
    });
    CHECK(h.terminal()->outcome == m::TerminalOutcome::DRAINED);
    auto retained = h;
    h = {};
    std::thread last([port = std::move(retained)]() mutable {
        auto copy = port;
        CHECK(copy.terminal().has_value());
        port = {};
        copy = {};
    });
    last.join();
    until(f, [&] {
        return f.queue.resources().generations == 0;
    });
}

TEST_CASE("MUX queue exact complete record byte reservation and field count bound reject only overflowing clients") {
    auto first = fixture(c::SubscriptionFamily::STREAM);
    auto keeper = std::make_shared<Recorder>();
    keeper->retain = true;
    auto handle = open(first, keeper);
    add(first, handle);
    send(first, {{0, u"ALPHA", 1, 10, 0}});
    until(first, [&] {
        return keeper->values.size() == 1;
    });
    const auto measured = first.queue.resources(handle);
    REQUIRE(measured);
    REQUIRE(measured->recordOwners == 1);
    const auto exact = measured->recordBytes;
    const auto exactFields =
        keeper->retained[0].records()[0].values.size() + keeper->retained[0].records()[0].typedValues.size();

    for (const bool oneShort : {false, true}) {
        auto f = fixture(c::SubscriptionFamily::STREAM);
        auto bounded = std::make_shared<Recorder>();
        auto healthy = std::make_shared<Recorder>();
        auto limits = clientLimits();
        limits.recordBytes = exact - (oneShort ? 1 : 0);
        limits.dataItems = 1;
        limits.recordFields = exactFields;
        auto small = open(f, bounded, limits);
        auto good = open(f, healthy);
        add(f, small);
        add(f, good);
        send(f, {{0, u"ALPHA", 1, 10, 0}});
        until(f, [&] {
            return healthy->values.size() == 1 &&
                   (oneShort ? small.terminal().has_value() : bounded->values.size() == 1);
        });
        CHECK(bounded->values.size() == (oneShort ? 0 : 1));

        if (oneShort) {
            CHECK(small.terminal()->primary->error == m::QueueError::RESOURCE_LIMIT);
        } else {
            CHECK(!small.terminal());
        }
    }

    auto f = fixture(c::SubscriptionFamily::STREAM);
    auto bounded = std::make_shared<Recorder>();
    auto healthy = std::make_shared<Recorder>();
    auto limits = clientLimits();
    limits.recordFields = exactFields - 1;
    auto small = open(f, bounded, limits);
    auto good = open(f, healthy);
    add(f, small);
    add(f, good);
    send(f, {{0, u"ALPHA", 1, 10, 0}});
    until(f, [&] {
        return small.terminal().has_value() && healthy->values.size() == 1;
    });
    CHECK(bounded->values.empty());
    CHECK(small.terminal()->primary->error == m::QueueError::RESOURCE_LIMIT);
}

TEST_CASE(
    "MUX queue factory and empty open prepay every independently sized metadata initialization and cleanup axis") {
    auto local = schema();
    auto aggregate = queueLimits();
    aggregate.clients = 128;
    aggregate.sourceRecords = 1;
    aggregate.routeRecords = 1;
    auto mux = muxLimits();
    mux.clients = 128;
    auto work = turn();
    work.visits = 500;
    auto owner = m::MuxQueue::createStream(local, mux, desiredLimits(), {8, 256, 4 * 1024 * 1024, 8 * 1024 * 1024},
                                           aggregate, work);
    CHECK_FALSE(owner);

    if (!owner)
        CHECK(owner.error().error == m::QueueError::WORK_LIMIT);

    CHECK(local.recordContext(0).matches(local.recordContext(0)));
    auto f = fixture(c::SubscriptionFamily::TICKER);
    auto consumer = std::make_shared<Recorder>();
    auto limits = clientLimits();
    limits.commandSymbolUnits = 0;
    work = turn();
    work.visits = 400;
    auto opened = f.queue.open(limits, consumer, work);
    CHECK_FALSE(opened);

    if (!opened)
        CHECK(opened.error().error == m::QueueError::WORK_LIMIT);

    CHECK(f.queue.resources().generations == 0);
    CHECK(f.queue.aggregateEntries().empty());
}

namespace {
thread_local bool allocationFault = false;                 ///< Narrow current-thread C++ allocation interception only.
thread_local std::size_t allocationAllowance = 0;          ///< Successful requests before injected failure.
thread_local std::size_t allocationRequests = 0;           ///< Observed requests inside the explicitly armed operation.
thread_local std::size_t rejectAllocationBytes = 0;        ///< Exact ordinary request rejected inside a callback turn.
thread_local const m::QueueWork *allocationWork = nullptr; ///< Test-only work snapshot at the first failed request.
thread_local std::size_t allocationVisits = 0;
thread_local std::size_t allocationVisitRequest = 1;
thread_local std::size_t releaseOnRequest = 0;
thread_local void *releaseOnDelete = nullptr; ///< One prepared node's failure cleanup reentrancy witness.
thread_local std::size_t handlerRequest = 0, handlerRequests = 0; ///< Inject one recoverable request failure.
thread_local std::vector<m::OwnedMuxBatch> *handlerBatches = nullptr;
thread_local bool handlerReleased = false;
thread_local const m::MuxQueue *recordQuotaProbe = nullptr;
thread_local std::size_t observedRecordPeak = 0;
std::atomic<void *> heldDeletePointer{
    nullptr}; ///< One actual publicly observed arena address under the narrow release probe.
std::atomic<bool> deleteEntered{false}, deleteContinue{true}; ///< Deterministic producer-delete handshake.
} // namespace

/** Inject only explicitly armed current-thread ordinary allocations.
 * @param size Requested bytes.
 * @return Ordinary owned backing, or bad_alloc before publication.
 */
void *operator new(std::size_t size) {
    if (rejectAllocationBytes && size == rejectAllocationBytes)
        throw std::bad_alloc();

    if (handlerRequest && ++handlerRequests == handlerRequest) {
        if (const auto handler = std::get_new_handler())
            handler();
        else
            throw std::bad_alloc();
    }

    if (recordQuotaProbe)
        observedRecordPeak = std::max(observedRecordPeak, recordQuotaProbe->resources().recordBytes);

    if (allocationFault) {
        ++allocationRequests;

        if (allocationWork && allocationRequests == allocationVisitRequest)
            allocationVisits = allocationWork->visits;

        if (!allocationAllowance)
            throw std::bad_alloc();

        --allocationAllowance;
    }

    if (auto *p = std::malloc(size ? size : 1)) {
        if (releaseOnRequest && allocationRequests == releaseOnRequest)
            releaseOnDelete = p;

        return p;
    }

    throw std::bad_alloc();
}

/** Delegate test array allocations.
 * @param size Requested bytes.
 * @return Ordinary owned backing, or bad_alloc.
 */
void *operator new[](std::size_t size) {
    return ::operator new(size);
}

/** Route nothrow requests through the same fault ordinal and malloc/free family. */
void *operator new(std::size_t bytes, const std::nothrow_t &) noexcept {
    try {
        return ::operator new(bytes);
    } catch (const std::bad_alloc &) {
        return nullptr;
    }
}

void *operator new[](std::size_t bytes, const std::nothrow_t &value) noexcept {
    return ::operator new(bytes, value);
}

void operator delete(void *value, const std::nothrow_t &) noexcept {
    ::operator delete(value);
}

void operator delete[](void *value, const std::nothrow_t &) noexcept {
    ::operator delete[](value);
}

/** Release test ordinary backing.
 * @param value Original allocation, or null.
 */
void operator delete(void *value) noexcept {
    if (value && value == releaseOnDelete) {
        releaseOnDelete = nullptr;
        handlerReleased = true;
        handlerBatches->clear();
    }

    if (value && value == heldDeletePointer.load()) {
        deleteEntered = true;

        while (!deleteContinue.load())
            std::this_thread::yield();
    }

    std::free(value);
}

/** Release test array backing.
 * @param value Original allocation, or null.
 */
void operator delete[](void *value) noexcept {
    if (value && value == heldDeletePointer.load()) {
        deleteEntered = true;

        while (!deleteContinue.load())
            std::this_thread::yield();
    }

    std::free(value);
}

/** Release compiler-sized ordinary backing.
 * @param value Original allocation, or null.
 * @param size Deliberately unused compiler hint.
 */
void operator delete(void *value, std::size_t size) noexcept {
    (void)size;
    ::operator delete(value);
}

/** Release compiler-sized array backing.
 * @param value Original allocation, or null.
 * @param size Deliberately unused compiler hint.
 */
void operator delete[](void *value, std::size_t size) noexcept {
    (void)size;
    ::operator delete[](value);
}

TEST_CASE("flat batch transient allocations respect the aggregate record hard ceiling") {
    constexpr std::size_t MINIMUM = 1024;
    constexpr std::size_t MAXIMUM = 8192;
    constexpr std::size_t STEP = 128;
    bool admitted = false, rejected = false;

    for (std::size_t cap = MINIMUM; cap <= MAXIMUM; cap += STEP) {
        auto bounds = queueLimits();
        bounds.clients = 1;
        bounds.recordBytes = cap;
        auto f = fixture(c::SubscriptionFamily::STREAM, bounds);
        auto receiver = std::make_shared<Recorder>();
        receiver->retain = true;
        auto limits = clientLimits();
        limits.compactRecordArena = true;
        limits.recordBytes = cap;
        auto handle = open(f, receiver, limits);
        add(f, handle);
        auto event = flatEvent(f.schema);
        auto work = turn();
        REQUIRE(f.queue.admit(std::move(event), work));
        observedRecordPeak = 0;
        recordQuotaProbe = &f.queue;

        for (unsigned turnIndex = 0; turnIndex < 200 && receiver->values.empty() && !handle.terminal(); ++turnIndex) {
            work = turn();
            const auto progress = f.queue.progress(work);

            if (!progress)
                break;
        }

        recordQuotaProbe = nullptr;
        INFO("record cap=", cap, " peak=", observedRecordPeak);
        CHECK(observedRecordPeak <= cap);
        CHECK(f.queue.resources().recordBytes <= cap);

        if (receiver->values.empty()) {
            rejected = true;
            CHECK(f.queue.resources().recordBytes == 0);
            CHECK(f.queue.resources().dataItems == 0);
        } else {
            admitted = true;
            CHECK(receiver->values == std::vector<std::int64_t>{10, 10});
        }
    }

    CHECK(admitted);
    CHECK(rejected);
}

#ifdef ORG_TTLDTOR_QDCXX_MUX_QUEUE_HAS_FEED
TEST_CASE("publisher STREAM ranges avoid the full row-view allocation and retain both peer leases independently") {
    namespace a = org::ttldtor::qdcxx::api;
    auto first = std::make_shared<a::detail::Delivery>();
    auto second = std::make_shared<a::detail::Delivery>();
    std::weak_ptr<const c::detail::SharedRecordPayload> lifetime;
    const char16_t *symbol = nullptr;
    {
        auto f = fixture(c::SubscriptionFamily::STREAM);
        auto limits = clientLimits();
        limits.compactRecordArena = true;
        auto work = turn();
        auto compact = m::detail::QueueScheduleAccess::openPublisherStream(f.queue, limits, first, work);
        REQUIRE(compact);
        work = turn();
        auto ordinary = f.queue.open(limits, second, work);
        REQUIRE(ordinary);
        add(f, *compact);
        add(f, *ordinary);
        auto event = flatEvent(f.schema);
        auto row = p::detail::SharedRecordAccess::retain(event, event.records()[0]);
        REQUIRE(row);
        lifetime = row;
        symbol = row->symbol().data();
        row.reset();
        work = turn();
        REQUIRE(f.queue.admit(std::move(event), work));

        for (unsigned i = 0; i < 100 && f.queue.resources(*ordinary)->queuedRecords != 2; ++i) {
            work = turn();
            REQUIRE(f.queue.progressWithoutCallbacks(work));
        }

        REQUIRE(f.queue.resources(*compact)->queuedRecords == 2);
        REQUIRE(f.queue.resources(*ordinary)->queuedRecords == 2);
        const auto ordinaryBytes = f.queue.resources(*ordinary)->recordBytes;
        bool rejected = false;

        for (unsigned i = 0; i < 100 && (!first->size() || !rejected); ++i) {
            work = turn();
            rejectAllocationBytes = 2 * sizeof(m::MuxRecordView);
            const auto step = f.queue.progress(work);
            rejectAllocationBytes = 0;

            if (!step) {
                REQUIRE(step.error().error == m::QueueError::ALLOCATION_FAILURE);
                rejected = true;
            }
        }

        REQUIRE(rejected);
        REQUIRE(first->stream.size() == 2);
        REQUIRE(second->size() == 0);
        CHECK(f.queue.resources(*ordinary)->recordBytes == ordinaryBytes);
        CHECK(f.queue.resources(*ordinary)->queuedRecords == 2);
        CHECK(f.queue.resources(*ordinary)->batchBytes == 0);
        until(f, [&] {
            return first->size() == 2 && second->size() == 2;
        });
        REQUIRE(first->stream.size() == 2);
        CHECK(first->stream.range(0).rows.front().payload->symbol().data() == symbol);
        CHECK(second->batch.records().front().symbol.data() == symbol);
        CHECK(f.queue.resources(*ordinary)->recordBytes == f.queue.resources(*compact)->recordBytes);
        CHECK(f.queue.resources(*compact)->batchBytes < f.queue.resources(*ordinary)->batchBytes);
        work = turn();
        REQUIRE(f.queue.resetSource(work));
        until(f, [&] {
            return compact->resetNotice().has_value();
        });
        REQUIRE(ordinary->requestStop(m::StopMode::ABORT) == m::ControlAdmission::RECORDED);
        until(f, [&] {
            return ordinary->terminal().has_value();
        });
    }
    second->clear();
    REQUIRE_FALSE(lifetime.expired());
    REQUIRE(first->stream.range(0).rows.size() == 2);
    CHECK(first->stream.range(0).rows.back().payload->fields()[2].raw == 10);
    std::thread release([owner = std::move(first)] {
        owner->clear();
    });
    release.join();
    CHECK(lifetime.expired());
}
#endif

TEST_CASE("private STREAM range transfer rolls back callback allocation failures") {
    for (std::size_t failure = 0; failure < 3; ++failure) {
        auto f = fixture(c::SubscriptionFamily::STREAM);
        auto receiver = std::make_shared<Recorder>();
        receiver->retain = true;
        auto limits = clientLimits();
        limits.compactRecordArena = true;
        limits.batchRecords = 1;
        auto handle = open(f, receiver, limits);
        add(f, handle);
        auto event = flatEvent(f.schema);
        auto work = turn();
        REQUIRE(f.queue.admit(std::move(event), work));

        for (unsigned attempt = 0; attempt < 100 && f.queue.resources(handle)->queuedRecords != 2; ++attempt) {
            work = turn();
            REQUIRE(f.queue.progressWithoutCallbacks(work));
        }

        REQUIRE(f.queue.resources(handle)->queuedRecords == 2);
        const auto bytes = f.queue.resources(handle)->recordBytes;
        allocationAllowance = failure;
        allocationRequests = 0;
        bool rejected = false;

        for (unsigned attempt = 0; attempt < 100 && !rejected; ++attempt) {
            work = turn();
            allocationFault = true;
            const auto step = f.queue.progress(work);
            allocationFault = false;

            if (!step) {
                REQUIRE(step.error().error == m::QueueError::ALLOCATION_FAILURE);
                rejected = true;
            }
        }

        REQUIRE(rejected);
        CHECK(receiver->values.empty());
        CHECK(f.queue.resources(handle)->queuedRecords == 2);
        CHECK(f.queue.resources(handle)->recordOwners == 2);
        CHECK(f.queue.resources(handle)->recordBytes == bytes);
        CHECK(f.queue.resources(handle)->batchBytes == 0);
        until(f, [&] {
            return receiver->values.size() == 2;
        });
        CHECK(receiver->values == std::vector<std::int64_t>{10, 10});
        receiver->retained.front() = {};
        CHECK(f.queue.resources(handle)->recordOwners == 1);
        receiver->retained.clear();
        CHECK(f.queue.resources().dataItems == 0);
        CHECK(f.queue.resources().recordBytes == 0);
    }
}

TEST_CASE("MUX queue failed STREAM fanout allocations preserve every client queue and the real source prefix") {
    bool reachedCompleteAllocation = false;
    auto limits = clientLimits();
    bool flat = false;
    SUBCASE("independent record allocations") {
    }
    SUBCASE("compact independent arenas") {
        limits.compactRecordArena = true;
    }

    SUBCASE("flat local batch rollback releases both shared accounting domains") {
        limits.compactRecordArena = true;
        flat = true;
    }

    for (std::size_t failure = 0; failure < 32; ++failure) {
        auto f = fixture(c::SubscriptionFamily::STREAM);
        auto a = std::make_shared<Recorder>();
        auto b = std::make_shared<Recorder>();
        auto ha = open(f, a, limits);
        auto hb = open(f, b, limits);
        add(f, ha);
        add(f, hb);

        if (flat) {
            auto event = flatEvent(f.schema);
            auto queueWork = turn();
            REQUIRE(f.queue.admit(std::move(event), queueWork));
        } else {
            send(f, {{0, u"ALPHA", 1, 10, 0}, {0, u"ALPHA", 1, 10, 0}});
        }

        auto work = turn();
        auto staged = f.queue.progress(work);
        REQUIRE(staged);
        REQUIRE(staged->kind == m::QueueProgressKind::STAGED);
        allocationAllowance = failure;
        allocationRequests = 0;
        allocationFault = true;
        work = turn();
        auto rejected = f.queue.progress(work);
        allocationFault = false;

        for (unsigned n = 0; n < 100 && rejected && rejected->kind != m::QueueProgressKind::ROUTED; ++n) {
            work = turn();
            allocationFault = true;
            rejected = f.queue.progress(work);
            allocationFault = false;
        }

        if (rejected) {
            CHECK(rejected->kind == m::QueueProgressKind::ROUTED);
            CHECK(allocationRequests == failure);
            until(f, [&] {
                return a->values.size() == 2 && b->values.size() == 2;
            });
            reachedCompleteAllocation = true;
            break;
        }

        REQUIRE_FALSE(rejected);
        CHECK(rejected.error().error == m::QueueError::ALLOCATION_FAILURE);
        CHECK(allocationRequests == failure + 1);
        CHECK(a->values.empty());
        CHECK(b->values.empty());
        CHECK(f.queue.resources().dataItems == 0);
        CHECK(f.queue.resources().recordBytes == 0);
        REQUIRE(f.queue.resources(ha));
        CHECK(f.queue.resources(ha)->queuedRecords == 0);
        CHECK(f.queue.resources(hb)->queuedRecords == 0);
        until(f, [&] {
            return a->values.size() == 2 && b->values.size() == 2;
        });
        CHECK(a->values == std::vector<std::int64_t>{10, 10});
        CHECK(b->values == a->values);
    }

    CHECK(reachedCompleteAllocation);
}

TEST_CASE("MUX queue failed empty open allocation or actual view WORK leaves no registration reservation") {
    bool reachedSuccessfulOpen = false;

    for (std::size_t failure = 0; failure < 64 && !reachedSuccessfulOpen; ++failure) {
        auto f = fixture(c::SubscriptionFamily::TICKER);
        auto consumer = std::make_shared<Recorder>();
        const auto baseline = f.queue.resources();
        auto work = turn();
        allocationAllowance = failure;
        allocationRequests = 0;
        allocationFault = true;
        auto result = f.queue.open(clientLimits(), consumer, work);
        allocationFault = false;

        if (result) {
            reachedSuccessfulOpen = true;
            CHECK(f.queue.resources().generations == 1);
        } else {
            CHECK((result.error().error == m::QueueError::ALLOCATION_FAILURE ||
                   result.error().error == m::QueueError::SOURCE_FAILURE));
            CHECK(f.queue.resources().generations == 0);
            CHECK(f.queue.resources().reservedBytes == baseline.reservedBytes);
            CHECK(f.queue.resources().collectorBytes == baseline.collectorBytes);
            CHECK(f.queue.revision() == 4);
            work = turn();
            auto retry = f.queue.open(clientLimits(), consumer, work);
            REQUIRE(retry);
            CHECK(f.queue.resources().generations == 1);
        }
    }

    CHECK(reachedSuccessfulOpen);
    auto f = fixture(c::SubscriptionFamily::TICKER);
    const auto baseline = f.queue.resources();
    auto consumer = std::make_shared<Recorder>();
    auto work = turn();
    work.ticker.operations = 0;
    auto rejected = f.queue.open(clientLimits(), consumer, work);
    REQUIRE_FALSE(rejected);
    CHECK(rejected.error().error == m::QueueError::WORK_LIMIT);
    CHECK(f.queue.resources().generations == 0);
    CHECK(f.queue.resources().reservedBytes == baseline.reservedBytes);
    CHECK(f.queue.resources().collectorBytes == baseline.collectorBytes);
    auto local = schema();
    auto bounds = queueLimits();
    bounds.residentBytes = 1;
    work = turn();
    allocationAllowance = 0;
    allocationRequests = 0;
    allocationFault = true;
    auto invalid = m::MuxQueue::createStream(local, muxLimits(), desiredLimits(),
                                             {8, 256, 4 * 1024 * 1024, 8 * 1024 * 1024}, bounds, work);
    allocationFault = false;
    REQUIRE_FALSE(invalid);
    CHECK(invalid.error().error == m::QueueError::RESOURCE_LIMIT);
    CHECK(allocationRequests == 0);
}

TEST_CASE("MUX queue last public release inside callback keeps executing callable backing through return") {
    struct Lifetime final : m::MuxConsumer {
        m::MuxHandle *handle = nullptr;    ///< The actual last public handle, serialized with this callback.
        m::OwnedMuxBatch *saved = nullptr; ///< Caller-owned detached output.
        std::atomic<bool> *returned = nullptr, *destroyed = nullptr,
                          *premature = nullptr; ///< Independent test observations.
        bool inside = false;                    ///< Callable body is active.

        ~Lifetime() override {
            if (inside)
                premature->store(true);

            destroyed->store(true);
        }

        m::BatchAction onBatch(const m::BorrowedMuxBatch &batch) override {
            inside = true;
            *saved = batch.retain();
            *handle = {};
            CHECK(batch.records()[0].typedValues[2].raw == 10);
            CHECK_FALSE(destroyed->load());
            inside = false;
            returned->store(true);

            return m::BatchAction::CONTINUE;
        }
    };

    auto f = fixture(c::SubscriptionFamily::STREAM);
    m::MuxHandle h;
    m::OwnedMuxBatch retained;
    std::atomic<bool> returned = false, destroyed = false, premature = false;
    auto consumer = std::make_shared<Lifetime>();
    consumer->handle = &h;
    consumer->saved = &retained;
    consumer->returned = &returned;
    consumer->destroyed = &destroyed;
    consumer->premature = &premature;
    auto work = turn();
    auto opened = f.queue.open(clientLimits(), consumer, work);
    REQUIRE(opened);
    h = std::move(*opened);
    add(f, h);
    consumer.reset();
    send(f, {{0, u"ALPHA", 1, 10, 0}});
    until(f, [&] {
        return returned.load() && destroyed.load();
    });
    CHECK_FALSE(premature.load());
    CHECK(h.requestStop(m::StopMode::ABORT) == m::ControlAdmission::CLOSED);
    CHECK(retained.records()[0].typedValues[2].raw == 10);
    CHECK(f.queue.resources().generations == 1);
    std::thread release([batch = std::move(retained)]() mutable {
        batch = {};
    });
    release.join();
    until(f, [&] {
        return f.queue.resources().generations == 0;
    });
}

TEST_CASE("MUX queue abort reports materialized actual source projections discarded before detached publication") {
    for (const auto family : {c::SubscriptionFamily::TICKER, c::SubscriptionFamily::HISTORY}) {
        auto f = fixture(family);
        auto consumer = std::make_shared<Recorder>();
        auto h = open(f, consumer);
        add(f, h);

        if (family == c::SubscriptionFamily::HISTORY) {
            send(f, {{0, u"ALPHA", 3, 30, 4}, {0, u"ALPHA", 0, 0, 10}});
            until(f, [&] {
                return consumer->values.size() == 2;
            });
            consumer->values.clear();
            send(f, {{0, u"ALPHA", 3, 31, 1}});
        } else
            send(f, {{0, u"ALPHA", 1, 10, 0}});

        auto work = turn();
        auto staged = f.queue.progress(work);
        REQUIRE(staged);
        REQUIRE(staged->kind == m::QueueProgressKind::STAGED);
        CHECK(h.requestStop(m::StopMode::ABORT) == m::ControlAdmission::RECORDED);
        until(f, [&] {
            return h.terminal().has_value();
        });
        const auto terminal = *h.terminal();
        CHECK(consumer->values.empty());
        CHECK(terminal.counts.queueAdmitted == (family == c::SubscriptionFamily::HISTORY ? 2 : 0));
        CHECK(terminal.counts.collectorAcknowledged == (family == c::SubscriptionFamily::HISTORY ? 2 : 0));
        CHECK(terminal.counts.discarded == 1);
        CHECK(terminal.hadGap);
        CHECK(terminal.outcome == m::TerminalOutcome::ABORTED);
    }
}

TEST_CASE("MUX queue HISTORY unmaterialized initial loss remains unknown rather than invented delivery counts") {
    auto f = fixture(c::SubscriptionFamily::HISTORY);
    auto consumer = std::make_shared<Recorder>();
    auto h = open(f, consumer);
    add(f, h);
    send(f, {{0, u"ALPHA", 3, 30, 4}, {0, u"ALPHA", 0, 0, 10}});
    auto work = turn();
    REQUIRE(f.queue.progress(work));
    CHECK(h.requestStop(m::StopMode::ABORT) == m::ControlAdmission::RECORDED);
    until(f, [&] {
        return h.terminal().has_value();
    });
    CHECK(h.terminal()->counts.discarded == 0);
    CHECK(h.terminal()->unknownEligibility);
    CHECK(h.terminal()->hadGap);
    CHECK(h.terminal()->unknownUpstreamLoss);
    CHECK(consumer->values.empty());
}

TEST_CASE("MUX queue abort separates accepted unstaged source records from delivery projection counts") {
    auto f = fixture(c::SubscriptionFamily::HISTORY);
    auto consumer = std::make_shared<Recorder>();
    auto h = open(f, consumer);
    add(f, h);
    send(f, {{0, u"ALPHA", 3, 30, 4}, {0, u"ALPHA", 0, 0, 10}});
    until(f, [&] {
        return consumer->values.size() == 2;
    });
    CHECK(range(f, h).completeDeliveredRange);
    send(f, {{0, u"ALPHA", 3, 31, 1}});
    f.queue.requestStop(m::StopMode::ABORT);
    CHECK_FALSE(range(f, h).completeDeliveredRange);
    auto work = turn();
    auto dropped = f.queue.progress(work);
    REQUIRE(dropped);
    CHECK(dropped->kind == m::QueueProgressKind::RELEASED);
    CHECK_FALSE(range(f, h).completeDeliveredRange);
    until(f, [&] {
        return f.queue.terminal().has_value();
    });
    const auto terminal = *f.queue.terminal();
    CHECK(terminal.counts.sourceRecordsDiscarded == 1);
    CHECK(terminal.counts.discarded == 0);
    CHECK(terminal.unknownEligibility);
    CHECK(terminal.hadGap);
    CHECK(terminal.outcome == m::TerminalOutcome::ABORTED);
    REQUIRE(h.terminal());
    CHECK(h.terminal()->unknownEligibility);
    CHECK(h.terminal()->hadGap);
}

TEST_CASE("MUX queue reset source interval counts are assigned once through coalescing and global ACK retries") {
    for (const auto family : {c::SubscriptionFamily::TICKER, c::SubscriptionFamily::HISTORY}) {
        auto f = fixture(family);
        auto consumer = std::make_shared<Recorder>();
        auto h = open(f, consumer);
        add(f, h);

        if (family == c::SubscriptionFamily::HISTORY) {
            send(f, {{0, u"ALPHA", 3, 30, 4}, {0, u"ALPHA", 0, 0, 10}});
            until(f, [&] {
                return consumer->values.size() == 2;
            });
            send(f, {{0, u"ALPHA", 3, 31, 1}});
        } else
            send(f, {{0, u"ALPHA", 1, 10, 0}});

        auto work = turn();
        auto staged = f.queue.progress(work);
        REQUIRE(staged);
        REQUIRE(staged->kind == m::QueueProgressKind::STAGED);
        work = turn();
        REQUIRE(f.queue.resetSource(work));
        until(f, [&] {
            return f.queue.resetStatus().phase == m::ResetPhase::GLOBAL_ACK_PENDING;
        });
        const auto initial = f.queue.resetStatus();
        CHECK(initial.discardedSourceProjections == 1);
        CHECK_FALSE(initial.sourceCountsSaturated);
        CHECK(initial.unknownSourceLoss);
        CHECK(initial.unknownEligibility);
        REQUIRE(initial.actualSourceSequence);

        for (unsigned n = 0; n < 3; ++n) {
            work = turn();
            auto coalesced = f.queue.resetSource(work);
            REQUIRE(coalesced);
            CHECK(coalesced->kind == m::ResetAdmissionKind::COALESCED);

            if (family == c::SubscriptionFamily::TICKER) {
                work = turn();
                work.ticker.operations = 0;
                auto yielded = f.queue.progress(work);
                REQUIRE_FALSE(yielded);
                CHECK(yielded.error().error == m::QueueError::WORK_LIMIT);
            }

            CHECK(f.queue.resetStatus().actualSourceSequence == initial.actualSourceSequence);
            CHECK(f.queue.resetStatus().discardedSourceProjections == 1);
        }

        until(f, [&] {
            return f.queue.resetStatus().globalAcknowledged;
        });
        REQUIRE(h.resetNotice());
        CHECK(h.resetNotice()->knownDiscardedQueueRecords == 0);
        CHECK_FALSE(h.resetNotice()->knownDiscardedSourceRecords);
        CHECK(h.resetNotice()->unknownEligibility);
        CHECK(h.resetNotice()->unknownUpstreamLoss);
        f.queue.requestStop(m::StopMode::ABORT);
        until(f, [&] {
            return f.queue.terminal().has_value();
        });
        CHECK(f.queue.terminal()->counts.discarded == 1);
        CHECK(f.queue.terminal()->counts.sourceRecordsDiscarded == 0);
        CHECK(f.queue.terminal()->reset.discardedSourceProjections == 1);
    }
}

TEST_CASE("MUX queue actual HISTORY pending overflow isolates the low view and retains explicit incomplete evidence") {
    auto f = fixture(c::SubscriptionFamily::HISTORY);
    auto work = turn();
    auto queued = m::MuxQueue::createHistory(
        f.schema, muxLimits(),
        {32, 256, 128, 64, 4 * 1024 * 1024, 4, 4, 64, 4 * 1024 * 1024, 32 * 1024 * 1024, desiredLimits()},
        {false, 100, 10000}, queueLimits(), work);
    REQUIRE(queued);
    f.queue = std::move(*queued);
    auto lowConsumer = std::make_shared<Recorder>();
    auto highConsumer = std::make_shared<Recorder>();
    auto low = open(f, lowConsumer);
    auto high = open(f, highConsumer);
    add(f, low, 0);
    add(f, high, 5);
    send(f, {{0, u"ALPHA", 0, 0, 14}});

    for (unsigned n = 0; n < 100; ++n) {
        work = turn();
        REQUIRE(f.queue.progress(work));
    }

    REQUIRE_FALSE(low.terminal());
    REQUIRE_FALSE(high.terminal());
    REQUIRE(lowConsumer->values.size() > 0);
    REQUIRE(highConsumer->values.size() > 0);
    const auto highBaseline = highConsumer->values.size();
    const auto before = range(f, high);
    REQUIRE(before.source);
    send(f, {{0, u"ALPHA", 5, 51, 1},
             {0, u"ALPHA", 4, 41, 1},
             {0, u"ALPHA", 3, 31, 1},
             {0, u"ALPHA", 2, 21, 1},
             {0, u"ALPHA", 1, 11, 0}});
    until(f, [&] {
        return low.terminal().has_value() &&
               (high.terminal().has_value() || highConsumer->values.size() > highBaseline);
    });
    CHECK(low.terminal()->outcome == m::TerminalOutcome::FAILED);
    REQUIRE(low.terminal()->primary);
    CHECK(low.terminal()->primary->error == m::QueueError::RESOURCE_LIMIT);
    CHECK(low.terminal()->primary->source.has_value());
    CHECK(low.terminal()->unknownEligibility);
    CHECK(low.terminal()->hadGap);
    CHECK_FALSE(high.terminal());
    const auto after = range(f, high);
    REQUIRE(after.source);
    CHECK(after.epoch.matches(before.epoch));
    CHECK(after.source->epoch.matches(before.source->epoch));
    CHECK(after.mappingCurrent);
    CHECK(after.completeDeliveredRange);
    CHECK(highBaseline == 1);
    const std::vector<std::int64_t> expectedPrefix{0, 51, 0};
    REQUIRE(highConsumer->values == expectedPrefix);
    REQUIRE(highConsumer->times.size() == expectedPrefix.size());
    REQUIRE(highConsumer->flags.size() == expectedPrefix.size());
    CHECK(highConsumer->times[1] == 5);
    CHECK(highConsumer->flags[1] == q::indexed_event_flags::TX_PENDING);
    // Transaction end below the view bound emits a maximal-time removal boundary with a default value.
    constexpr auto BOUNDARY_TIME = std::numeric_limits<std::int64_t>::max();
    CHECK(highConsumer->times[2] == BOUNDARY_TIME);
    CHECK(highConsumer->flags[2] == q::indexed_event_flags::REMOVE_EVENT);
    const std::vector<std::int64_t> expectedValues{0, 51, 0, 52};
    send(f, {{0, u"ALPHA", 5, 52, 0}});
    until(f, [&] {
        return highConsumer->values.size() >= expectedValues.size();
    });
    CHECK(highConsumer->values == expectedValues);
    REQUIRE(highConsumer->times.size() == expectedValues.size());
    REQUIRE(highConsumer->flags.size() == expectedValues.size());
    CHECK(highConsumer->times.back() == 5);
    CHECK(highConsumer->flags.back() == 0);
    CHECK(range(f, high).completeDeliveredRange);
    CHECK(high.requestStop(m::StopMode::GRACEFUL) == m::ControlAdmission::RECORDED);
    until(f, [&] {
        return high.terminal().has_value();
    });
    CHECK(high.terminal()->outcome == m::TerminalOutcome::DRAINED);
    CHECK(low.terminal()->outcome == m::TerminalOutcome::FAILED);
    CHECK(low.terminal()->hadGap);
}

TEST_CASE("MUX queue source ACK work and late-client detached copy work preserve all-client STREAM transaction") {
    bool observedLateCopyFailure = false;

    for (const auto fields : {6u, 12u, 18u, 24u, 30u, 36u, 1000000u}) {
        auto f = fixture(c::SubscriptionFamily::STREAM);
        auto a = std::make_shared<Recorder>();
        auto b = std::make_shared<Recorder>();
        auto ha = open(f, a);
        auto hb = open(f, b);
        add(f, ha);
        add(f, hb);
        send(f, {{0, u"ALPHA", 1, 10, 0}, {0, u"ALPHA", 1, 10, 0}});
        auto work = turn();
        auto staged = f.queue.progress(work);
        REQUIRE(staged);
        REQUIRE(staged->kind == m::QueueProgressKind::STAGED);
        allocationAllowance = std::numeric_limits<std::size_t>::max();
        allocationRequests = 0;
        std::expected<m::QueueProgress, m::QueueFailure> result =
            std::unexpected(m::QueueFailure{m::QueueError::INVALID_STATE, {}});

        for (unsigned n = 0; n < 100; ++n) {
            work = turn();
            work.fields = fields;

            if (fields == 1000000)
                work.stream.operations = 1;

            allocationFault = true;
            result = f.queue.progress(work);
            allocationFault = false;

            if (!result || result->kind == m::QueueProgressKind::ROUTED)
                break;
        }

        REQUIRE_FALSE(result);
        CHECK(result.error().error == m::QueueError::WORK_LIMIT);

        if (fields != 1000000 && allocationRequests >= 6)
            observedLateCopyFailure = true;

        CHECK(a->values.empty());
        CHECK(b->values.empty());
        CHECK(f.queue.resources().dataItems == 0);
        CHECK(f.queue.resources(ha)->queuedRecords == 0);
        CHECK(f.queue.resources(hb)->queuedRecords == 0);
        until(f, [&] {
            return a->values.size() == 2 && b->values.size() == 2;
        });
        CHECK(a->values == b->values);
    }

    CHECK(observedLateCopyFailure);
}

TEST_CASE("MUX queue final callable retirement rejects recursive owner mutation before terminal publication") {
    struct Reentrant final : m::MuxConsumer {
        m::MuxQueue *owner = nullptr;         ///< Still-live execution owner during final callable retirement.
        std::atomic<bool> *refused = nullptr; ///< Observed reentrancy diagnostic.

        ~Reentrant() override {
            auto work = turn();
            auto result = owner->resetSource(work);
            refused->store(!result && result.error().error == m::QueueError::REENTRANT);
        }

        m::BatchAction onBatch(const m::BorrowedMuxBatch &) override {
            return m::BatchAction::CONTINUE;
        }
    };

    std::atomic<bool> refused = false;
    auto f = fixture(c::SubscriptionFamily::TICKER);
    auto consumer = std::make_shared<Reentrant>();
    consumer->owner = &f.queue;
    consumer->refused = &refused;
    auto work = turn();
    auto result = f.queue.open(clientLimits(), consumer, work);
    REQUIRE(result);
    auto handle = std::move(*result);
    consumer.reset();
    CHECK(handle.requestStop(m::StopMode::ABORT) == m::ControlAdmission::RECORDED);
    until(f, [&] {
        return handle.terminal().has_value();
    });
    CHECK(refused.load());
    CHECK(f.queue.resetStatus().phase == m::ResetPhase::NONE);
}

TEST_CASE("MUX queue fallback final callable retirement rejects owner mutation after source owners dispose") {
    struct Retiring final : m::MuxConsumer {
        m::MuxQueue *owner = nullptr;         ///< Still-live wrapper during serialized state destruction.
        std::atomic<bool> *refused = nullptr; ///< Recursive mutation outcome.

        ~Retiring() override {
            auto work = turn();
            auto result = owner->resetSource(work);
            refused->store(!result && result.error().error == m::QueueError::REENTRANT);
        }

        m::BatchAction onBatch(const m::BorrowedMuxBatch &) override {
            FAIL("fallback must not invoke delivery callbacks");

            return m::BatchAction::CONTINUE;
        }
    };

    std::atomic<bool> refused = false;
    std::optional<Fixture> f = fixture(c::SubscriptionFamily::TICKER);
    auto consumer = std::make_shared<Retiring>();
    consumer->owner = &f->queue;
    consumer->refused = &refused;
    std::weak_ptr<Retiring> weak = consumer;
    auto work = turn();
    auto opened = f->queue.open(clientLimits(), consumer, work);
    REQUIRE(opened);
    auto handle = std::move(*opened);
    consumer.reset();
    f.reset();
    CHECK(refused.load());
    CHECK(weak.expired());
    REQUIRE(handle.terminal());
    CHECK(handle.terminal()->outcome == m::TerminalOutcome::ABORTED);
}

TEST_CASE("MUX queue detached backing remains charged until actual producer-thread allocation release completes") {
    auto f = fixture(c::SubscriptionFamily::STREAM);
    auto consumer = std::make_shared<Recorder>();
    consumer->retain = true;
    auto handle = open(f, consumer);
    add(f, handle);
    send(f, {{0, u"ALPHA", 1, 10, 0}});
    until(f, [&] {
        return consumer->retained.size() == 1;
    });
    auto batch = std::move(consumer->retained[0]);
    consumer->retained.clear();
    const auto before = f.queue.resources(handle);
    REQUIRE(before);
    REQUIRE(before->recordOwners == 1);
    REQUIRE(before->batchOwners == 1);
    heldDeletePointer = const_cast<char16_t *>(batch.records()[0].symbol.data());
    deleteEntered = false;
    deleteContinue = false;
    std::atomic<bool> finished = false;
    std::thread release([value = std::move(batch), &finished]() mutable {
        value = {};
        finished = true;
    });

    for (unsigned n = 0; n < 1000000 && !deleteEntered.load() && !finished.load(); ++n)
        std::this_thread::yield();

    const bool observed = deleteEntered.load();
    const auto during = f.queue.resources(handle);
    deleteContinue = true;
    release.join();
    heldDeletePointer = nullptr;
    REQUIRE(observed);
    REQUIRE(during);
    CHECK(during->recordOwners == 1);
    CHECK(during->recordBytes == before->recordBytes);
    CHECK(during->batchOwners == 1);
    CHECK(during->batchBytes > 0);
    CHECK(during->batchBytes <= before->batchBytes);
    CHECK(f.queue.resources(handle)->recordOwners == 0);
    CHECK(f.queue.resources(handle)->batchOwners == 0);
}

TEST_CASE("MUX queue fixed and generation exact resident boundaries include measured STL control requests") {
    auto first = fixture(c::SubscriptionFamily::STREAM);
    const auto fixed = first.queue.resources().fixedBytes;
    REQUIRE(fixed > 0);
    auto consumer = std::make_shared<Recorder>();
    auto h = open(first, consumer);
    const auto individual = first.queue.resources(h);
    REQUIRE(individual);
    const auto clientFixed = individual->fixedReservationBytes;

    for (const bool oneShort : {false, true}) {
        auto local = schema();
        auto bounds = queueLimits();
        bounds.residentBytes = fixed - (oneShort ? 1 : 0);
        auto work = turn();
        allocationRequests = 0;
        allocationAllowance = 0;
        allocationFault = oneShort;
        auto owner = m::MuxQueue::createStream(local, muxLimits(), desiredLimits(),
                                               {8, 256, 4 * 1024 * 1024, 8 * 1024 * 1024}, bounds, work);
        allocationFault = false;

        if (oneShort) {
            REQUIRE_FALSE(owner);
            CHECK(owner.error().error == m::QueueError::RESOURCE_LIMIT);
            CHECK(allocationRequests == 0);
        } else {
            REQUIRE(owner);
            CHECK(owner->resources().fixedBytes == fixed);
            CHECK(owner->resources().reservedBytes == fixed);
        }
    }

    for (const bool oneShort : {false, true}) {
        auto bounds = queueLimits();
        const auto limit = clientLimits();
        bounds.residentBytes = fixed + clientFixed + limit.recordBytes + limit.batchBytes - (oneShort ? 1 : 0);
        auto f = fixture(c::SubscriptionFamily::STREAM, bounds);
        auto receiver = std::make_shared<Recorder>();
        auto work = turn();
        allocationRequests = 0;
        allocationAllowance = 0;
        allocationFault = oneShort;
        auto result = f.queue.open(limit, receiver, work);
        allocationFault = false;

        if (oneShort) {
            REQUIRE_FALSE(result);
            CHECK(result.error().error == m::QueueError::RESOURCE_LIMIT);
            CHECK(allocationRequests == 0);
            CHECK(f.queue.resources().generations == 0);
            CHECK(f.queue.resources().reservedBytes == fixed);
        } else {
            REQUIRE(result);
            CHECK(f.queue.resources().reservedBytes == bounds.residentBytes);
            CHECK(f.queue.resources(*result)->fixedReservationBytes == clientFixed);
        }
    }
}

TEST_CASE("MUX queue exact and one-short batch metadata bytes include actual control roots and field views") {
    auto first = fixture(c::SubscriptionFamily::STREAM);
    auto receiver = std::make_shared<Recorder>();
    receiver->retain = true;
    auto h = open(first, receiver);
    add(first, h);
    send(first, {{0, u"ALPHA", 1, 10, 0}});
    until(first, [&] {
        return receiver->retained.size() == 1;
    });
    const auto sampled = first.queue.resources(h);
    REQUIRE(sampled);
    const auto exact = sampled->batchBytes;
    REQUIRE(exact > 0);

    for (const bool oneShort : {false, true}) {
        auto f = fixture(c::SubscriptionFamily::STREAM);
        auto limited = std::make_shared<Recorder>();
        auto healthy = std::make_shared<Recorder>();
        auto limits = clientLimits();
        limits.batchBytes = exact - (oneShort ? 1 : 0);
        auto a = open(f, limited, limits);
        auto b = open(f, healthy);
        add(f, a);
        add(f, b);
        send(f, {{0, u"ALPHA", 1, 10, 0}});
        until(f, [&] {
            return healthy->values.size() == 1 && (a.terminal().has_value() || limited->values.size() == 1);
        });
        CHECK(limited->values.size() == (oneShort ? 0 : 1));

        if (oneShort) {
            REQUIRE(a.terminal());
            CHECK(a.terminal()->primary->error == m::QueueError::RESOURCE_LIMIT);
        } else
            CHECK_FALSE(a.terminal());
    }
}

TEST_CASE("MUX queue caller schema can die while actual components and the pure context table retain provenance") {
    std::optional<c::LocalSchema> caller = schema();
    auto source = session(*caller);
    const auto context = caller->recordContext(0);
    auto queue = queueFor(*caller, c::SubscriptionFamily::STREAM);
    caller.reset();
    auto consumer = std::make_shared<Recorder>();
    auto work = turn();
    auto handle = queue.open(clientLimits(), consumer, work);
    REQUIRE(handle);
    const c::SubscriptionRequest request{{context, u"ALPHA"}, {}};
    auto sw = submitTurn();
    auto ticket = handle->add(std::span(&request, 1), sw);
    REQUIRE(ticket);

    for (unsigned n = 0; n < 1000 && (!ticket->result() || handle->state() != m::QueueClientState::ACTIVE); ++n) {
        work = turn();
        REQUIRE(queue.progress(work));
    }

    REQUIRE(ticket->result());
    REQUIRE(handle->state() == m::QueueClientState::ACTIVE);
    const std::array<Input, 1> input{{{0, u"ALPHA", 1, 10, 0}}};
    auto event = admit(source, data(std::span<const Input>(input), 15));
    bool accepted = false;

    for (unsigned n = 0; n < 1000 && !accepted; ++n) {
        work = turn();
        auto result = queue.admit(std::move(event), work);

        if (result)
            accepted = true;
        else {
            REQUIRE(result.error().error == m::QueueError::BUSY);
            REQUIRE(queue.progress(work));
        }
    }

    REQUIRE(accepted);

    for (unsigned n = 0; n < 1000 && consumer->values.empty(); ++n) {
        work = turn();
        REQUIRE(queue.progress(work));
    }

    CHECK(consumer->values == std::vector<std::int64_t>{10});
}

TEST_CASE("MUX queue empty fair slots prepay cursor phase and inline metadata writes") {
    auto f = fixture(c::SubscriptionFamily::STREAM);
    auto work = turn();
    work.visits = 0;
    work.bytes = 0;
    auto result = f.queue.progress(work);
    REQUIRE_FALSE(result);
    CHECK(result.error().error == m::QueueError::WORK_LIMIT);
    work = turn();
    auto retry = f.queue.progress(work);
    REQUIRE(retry);
    CHECK(retry->kind == m::QueueProgressKind::IDLE);
}

TEST_CASE("MUX queue late STREAM membership cannot inherit an already accepted old frame prefix") {
    auto bounds = queueLimits();
    bounds.routeRecords = 1;
    auto f = fixture(c::SubscriptionFamily::STREAM, bounds);
    auto a = std::make_shared<Recorder>();
    auto b = std::make_shared<Recorder>();
    auto first = open(f, a);
    add(f, first);
    send(f, {{0, u"ALPHA", 1, 10, 0}, {0, u"ALPHA", 2, 11, 0}, {0, u"ALPHA", 3, 12, 0}});
    until(f, [&] {
        return a->values.size() == 1;
    });
    auto late = open(f, b);
    add(f, late);
    until(f, [&] {
        return a->values.size() == 3;
    });
    CHECK(b->values.empty());
    send(f, {{0, u"ALPHA", 4, 13, 0}});
    until(f, [&] {
        return a->values.size() == 4 && b->values.size() == 1;
    });
    CHECK(a->values == std::vector<std::int64_t>{10, 11, 12, 13});
    CHECK(b->values == std::vector<std::int64_t>{13});
}

TEST_CASE(
    "MUX queue shared TICKER late view receives the actual retained latest without replaying intermediate values") {
    auto f = fixture(c::SubscriptionFamily::TICKER);
    auto a = std::make_shared<Recorder>();
    auto b = std::make_shared<Recorder>();
    auto first = open(f, a);
    add(f, first);
    send(f, {{0, u"ALPHA", 1, 10, 0}});
    until(f, [&] {
        return a->values.size() == 1;
    });
    send(f, {{0, u"ALPHA", 2, 20, 0}});
    until(f, [&] {
        return a->values.size() == 2;
    });
    auto late = open(f, b);
    add(f, late);
    until(f, [&] {
        return b->values.size() == 1;
    });
    CHECK(b->values == std::vector<std::int64_t>{20});
    CHECK(a->values == std::vector<std::int64_t>{10, 20});
}

TEST_CASE("MUX queue independent contexts foreign input and fresh source epochs preserve precise refusal scope") {
    auto f = fixture(c::SubscriptionFamily::STREAM);
    auto independent = schema();
    auto other = session(independent);
    const std::array<Input, 1> input{{{0, u"ALPHA", 1, 10, 0}}};
    auto foreign = admit(other, data(std::span<const Input>(input), 15));
    auto work = turn();
    auto rejected = f.queue.admit(std::move(foreign), work);
    REQUIRE_FALSE(rejected);
    CHECK(rejected.error().error == m::QueueError::INVALID_CONTEXT);
    CHECK(foreign.residentBytes() > 0);
    CHECK(f.queue.state() == m::QueueState::OPEN);
    CHECK(f.queue.resources().pendingRecords == 0);
    auto consumer = std::make_shared<Recorder>();
    auto h = open(f, consumer);
    add(f, h);
    send(f, {{0, u"ALPHA", 1, 10, 0}});
    until(f, [&] {
        return consumer->values.size() == 1;
    });
    auto fresh = session(f.schema);
    auto event = admit(fresh, data(std::span<const Input>(input), 15));
    bool observed = false;

    for (unsigned n = 0; n < 1000 && !observed; ++n) {
        work = turn();
        auto result = f.queue.admit(std::move(event), work);
        REQUIRE_FALSE(result);

        if (result.error().error == m::QueueError::BUSY) {
            REQUIRE(f.queue.progress(work));
        } else {
            CHECK(result.error().error == m::QueueError::INVALID_EPOCH);
            observed = true;
        }
    }

    CHECK(observed);
    CHECK(event.residentBytes() > 0);
    CHECK(consumer->values == std::vector<std::int64_t>{10});
}

TEST_CASE("MUX queue HISTORY range query prepays every queued exact-symbol comparison and preserves paused delivery on "
          "WORK") {
    auto f = fixture(c::SubscriptionFamily::HISTORY);
    auto consumer = std::make_shared<Recorder>();
    consumer->pause = true;
    auto handle = open(f, consumer);
    add(f, handle);
    send(f, {{0, u"ALPHA", 3, 30, 4}, {0, u"ALPHA", 0, 0, 10}});
    until(f, [&] {
        return handle.state() == m::QueueClientState::PAUSED;
    });

    for (std::int32_t value = 31; value <= 44; ++value) {
        send(f, {{0, u"ALPHA", 3, value, 0}});

        for (unsigned n = 0; n < 100; ++n) {
            auto work = turn();
            REQUIRE(f.queue.progress(work));
        }
    }

    const auto before = f.queue.resources(handle);
    REQUIRE(before);
    REQUIRE(before->queuedRecords == 15);
    CHECK_FALSE(handle.terminal());
    const c::SubscriptionKey key{f.schema.recordContext(0), u"ALPHA"};
    auto shortWork = turn();
    shortWork.textUnits = 3 * key.symbol.size();
    auto rejected = f.queue.rangeStatus(handle, key, shortWork);
    REQUIRE_FALSE(rejected);
    CHECK(rejected.error().error == m::QueueError::WORK_LIMIT);
    CHECK(f.queue.resources(handle)->queuedRecords == before->queuedRecords);
    CHECK(consumer->values.size() == 1);
    auto full = turn();
    const auto available = full.textUnits;
    auto inspected = f.queue.rangeStatus(handle, key, full);
    REQUIRE(inspected);
    const auto measured = available - full.textUnits;
    CHECK(measured >= before->queuedRecords * key.symbol.size());
    CHECK(inspected->queuedForKey == before->queuedRecords);
    CHECK_FALSE(inspected->completeDeliveredRange);
    auto exact = turn();
    exact.textUnits = measured;
    REQUIRE(f.queue.rangeStatus(handle, key, exact));
    CHECK(exact.textUnits == 0);
    auto oneShort = turn();
    oneShort.textUnits = measured - 1;
    auto boundary = f.queue.rangeStatus(handle, key, oneShort);
    REQUIRE_FALSE(boundary);
    CHECK(boundary.error().error == m::QueueError::WORK_LIMIT);
    CHECK(f.queue.resources(handle)->queuedRecords == before->queuedRecords);
    CHECK(handle.requestResume() == m::ControlAdmission::RECORDED);
    consumer->pause = false;
    until(f, [&] {
        return consumer->values.size() == 16;
    });
    CHECK(f.queue.resources(handle)->queuedRecords == 0);
}

TEST_CASE("MUX HISTORY snapshot owns exact applied keys and never returns a partial vector after work exhaustion") {
    auto f = fixture(c::SubscriptionFamily::HISTORY);
    auto consumer = std::make_shared<Recorder>();
    auto handle = open(f, consumer);
    const std::array<c::SubscriptionRequest, 2> requests{
        {{{f.schema.recordContext(0), u"ALPHA"}, 0}, {{f.schema.recordContext(1), u"BETA"}, 2}}};
    auto submit = submitTurn();
    auto ticket = handle.replace(requests, submit);
    REQUIRE(ticket);
    until(f, [&] {
        return ticket->result().has_value();
    });
    REQUIRE(ticket->result()->status == m::CommandStatus::APPLIED);
    send(f, {{0, u"ALPHA", 3, 30, 4}, {0, u"ALPHA", 0, 0, 10}});
    until(f, [&] {
        auto work = turn();
        auto status = f.queue.rangeStatus(handle, requests[0].key, work);

        return status && status->completeDeliveredRange;
    });
    auto work = turn();
    const auto snapshot = f.queue.rangeSnapshot(handle, work);
    REQUIRE(snapshot);
    REQUIRE(snapshot->size() == 2);
    const auto alpha = std::ranges::find_if(*snapshot, [](const auto &row) {
        return row.symbol == u"ALPHA";
    });
    const auto beta = std::ranges::find_if(*snapshot, [](const auto &row) {
        return row.symbol == u"BETA";
    });
    REQUIRE(alpha != snapshot->end());
    REQUIRE(beta != snapshot->end());
    CHECK(alpha->context.matches(f.schema.recordContext(0)));
    CHECK(alpha->status.completeDeliveredRange);
    CHECK(beta->status.requestedFrom == 2);
    CHECK_FALSE(beta->status.completeDeliveredRange);
    const auto before = f.queue.resources(handle);
    REQUIRE(before);
    auto insufficient = turn();
    insufficient.operations = 2; // Snapshot plus one full key; the second key cannot begin.
    const auto failed = f.queue.rangeSnapshot(handle, insufficient);
    REQUIRE_FALSE(failed);
    CHECK(failed.error().error == m::QueueError::WORK_LIMIT);
    CHECK(f.queue.resources(handle)->queuedRecords == before->queuedRecords);
    CHECK(alpha->status.completeDeliveredRange);
    CHECK(beta->symbol == u"BETA");
    REQUIRE(handle.requestStop(m::StopMode::ABORT) == m::ControlAdmission::RECORDED);
    auto afterStopWork = turn();
    auto afterStop = f.queue.rangeSnapshot(handle, afterStopWork);
    REQUIRE(afterStop);

    for (const auto &row : *afterStop)
        CHECK_FALSE(row.status.completeDeliveredRange);
}

TEST_CASE(
    "MUX queue aggregate reserved controls reject zero and one then recover exact two after retired result release") {
    for (const std::size_t capacity : {0u, 1u, 2u}) {
        auto limits = queueLimits();
        limits.controlSlots = capacity;
        auto f = fixture(c::SubscriptionFamily::STREAM, limits);
        auto consumer = std::make_shared<Recorder>();
        const auto baseline = f.queue.resources();
        auto work = turn();
        auto result = f.queue.open(clientLimits(), consumer, work);

        if (capacity < 2) {
            REQUIRE_FALSE(result);
            CHECK(result.error().error == m::QueueError::RESOURCE_LIMIT);
            CHECK(f.queue.resources().generations == 0);
            CHECK(f.queue.resources().reservedControlSlots == 0);
            CHECK(f.queue.resources().reservedBytes == baseline.reservedBytes);
            continue;
        }

        REQUIRE(result);
        auto handle = std::move(*result);
        CHECK(f.queue.resources().reservedControlSlots == 2);
        const auto reserved = f.queue.resources().reservedBytes;
        work = turn();
        allocationAllowance = 0;
        allocationRequests = 0;
        allocationFault = true;
        auto exceeded = f.queue.open(clientLimits(), consumer, work);
        allocationFault = false;
        REQUIRE_FALSE(exceeded);
        CHECK(exceeded.error().error == m::QueueError::RESOURCE_LIMIT);
        CHECK(allocationRequests == 0);
        CHECK(f.queue.resources().reservedBytes == reserved);
        CHECK(handle.state() == m::QueueClientState::ACTIVE);
        auto submit = submitTurn();
        auto accepted = handle.clear(submit);
        REQUIRE(accepted);
        m::MuxCommandTicket ticket = std::move(*accepted);
        until(f, [&] {
            return ticket.result().has_value();
        });
        CHECK(ticket.result()->status == m::CommandStatus::APPLIED);
        CHECK(handle.requestStop(m::StopMode::ABORT) == m::ControlAdmission::RECORDED);
        until(f, [&] {
            return handle.terminal().has_value();
        });
        handle = {};

        for (unsigned n = 0; n < 40; ++n) {
            work = turn();
            REQUIRE(f.queue.progress(work));
        }

        CHECK(f.queue.resources().generations == 1);
        CHECK(f.queue.resources().reservedControlSlots == 2);
        CHECK(f.queue.resources().reservedBytes == reserved);
        const auto completed = *ticket.result();
        ticket = {};
        until(f, [&] {
            return f.queue.resources().generations == 0;
        });
        CHECK(completed.status == m::CommandStatus::APPLIED);
        CHECK(f.queue.resources().reservedControlSlots == 0);
        CHECK(f.queue.resources().reservedBytes == baseline.reservedBytes);
        work = turn();
        auto reopened = f.queue.open(clientLimits(), consumer, work);
        REQUIRE(reopened);
        CHECK(f.queue.resources().reservedControlSlots == 2);
    }
}

TEST_CASE("MUX queue reserved resume and graceful stop work with an actually full one-slot ordinary ring") {
    auto f = fixture(c::SubscriptionFamily::TICKER);
    auto consumer = std::make_shared<Recorder>();
    consumer->pause = true;
    auto limits = clientLimits();
    limits.commandSlots = 1;
    limits.resultSlots = 2;
    auto handle = open(f, consumer, limits);
    add(f, handle);
    send(f, {{0, u"ALPHA", 1, 10, 0}});
    until(f, [&] {
        return handle.state() == m::QueueClientState::PAUSED;
    });
    send(f, {{0, u"ALPHA", 2, 20, 0}});
    until(f, [&] {
        return f.queue.resources(handle)->queuedRecords == 1;
    });
    const c::SubscriptionRequest request{{f.schema.recordContext(0), u"ALPHA"}, {}};
    auto submit = submitTurn();
    auto first = handle.add(std::span(&request, 1), submit);
    REQUIRE(first);
    submit = submitTurn();
    auto full = handle.add(std::span(&request, 1), submit);
    REQUIRE_FALSE(full);
    CHECK(full.error() == m::QueueError::COMMAND_LIMIT);
    CHECK(f.queue.resources(handle)->queuedCommands == 1);
    consumer->pause = false;
    CHECK(handle.requestResume() == m::ControlAdmission::RECORDED);
    until(f, [&] {
        return consumer->values.size() == 2 && first->result().has_value();
    });
    CHECK(first->result()->status == m::CommandStatus::APPLIED);
    CHECK_FALSE(first->result()->changed);
    CHECK(consumer->values == std::vector<std::int64_t>{10, 20});
    submit = submitTurn();
    auto pending = handle.add(std::span(&request, 1), submit);
    REQUIRE(pending);
    CHECK(f.queue.resources(handle)->queuedCommands == 1);
    CHECK(handle.requestStop(m::StopMode::GRACEFUL) == m::ControlAdmission::RECORDED);
    until(f, [&] {
        return handle.terminal().has_value();
    });
    REQUIRE(pending->result());
    CHECK(pending->result()->status == m::CommandStatus::CANCELLED_CLOSING);
    CHECK(handle.terminal()->outcome == m::TerminalOutcome::DRAINED);
    CHECK(handle.terminal()->counts.commandsCancelled == 1);
    CHECK(consumer->values == std::vector<std::int64_t>{10, 20});
}

TEST_CASE("MUX source binding validates exact schema family policy and future count capacities") {
    for (const auto family :
         {c::SubscriptionFamily::STREAM, c::SubscriptionFamily::TICKER, c::SubscriptionFamily::HISTORY}) {
        auto f = fixture(family);
        auto work = turn();
        REQUIRE(f.queue.validateBinding(f.schema, family, c::SubscriptionSelectorPolicy::EXACT_ONLY, work));
        const auto caps = f.queue.capacity();
        CHECK(caps.queueBytes == queueLimits().residentBytes);
        CHECK(caps.muxBytes == muxLimits().residentBytes);
        CHECK(caps.desiredOwners == (family == c::SubscriptionFamily::STREAM ? 1 : 4));
        CHECK(caps.desiredPerOwner.peakEntries == desiredLimits().peakEntries);
        CHECK(caps.desiredPerOwner.peakSymbolUnits == desiredLimits().peakSymbolUnits);
        auto foreign = schema();
        CHECK(f.queue.validateBinding(foreign, family, c::SubscriptionSelectorPolicy::EXACT_ONLY, work).error().error ==
              m::QueueError::INVALID_CONTEXT);
        const auto wrongFamily =
            family == c::SubscriptionFamily::STREAM ? c::SubscriptionFamily::TICKER : c::SubscriptionFamily::STREAM;
        CHECK(f.queue.validateBinding(f.schema, wrongFamily, c::SubscriptionSelectorPolicy::EXACT_ONLY, work)
                  .error()
                  .error == m::QueueError::INVALID_CONFIGURATION);
        auto shortWork = turn();
        shortWork.bytes = sizeof(c::SchemaIdentity) - 1;
        CHECK(f.queue.validateBinding(f.schema, family, c::SubscriptionSelectorPolicy::EXACT_ONLY, shortWork)
                  .error()
                  .error == m::QueueError::WORK_LIMIT);
        auto receiver = std::make_shared<Recorder>();
        auto handle = open(f, receiver);
        add(f, handle);
        const auto revision = f.queue.revision();
        REQUIRE(f.queue.validateBinding(f.schema, family, c::SubscriptionSelectorPolicy::EXACT_ONLY, work));
        CHECK(f.queue.revision() == revision);
        send(f, {{0, u"ALPHA", 1, 10, 0}});
        CHECK(
            f.queue.validateBinding(f.schema, family, c::SubscriptionSelectorPolicy::EXACT_ONLY, work).error().error ==
            m::QueueError::INVALID_STATE);
    }

    auto empty = c::LocalSchema::create({}, {16, 128, 256, 128, 16384});
    auto independent = c::LocalSchema::create({}, {16, 128, 256, 128, 16384});
    REQUIRE(empty);
    REQUIRE(independent);
    auto work = turn();
    auto queue = m::MuxQueue::createStream(*empty, muxLimits(), desiredLimits(),
                                           {8, 256, 4 * 1024 * 1024, 8 * 1024 * 1024}, queueLimits(), work);
    REQUIRE(queue);
    REQUIRE(
        queue->validateBinding(*empty, c::SubscriptionFamily::STREAM, c::SubscriptionSelectorPolicy::EXACT_ONLY, work));
    CHECK(queue
              ->validateBinding(*independent, c::SubscriptionFamily::STREAM, c::SubscriptionSelectorPolicy::EXACT_ONLY,
                                work)
              .error()
              .error == m::QueueError::INVALID_CONTEXT);
    auto moved = std::move(*queue);
    CHECK(queue->capacity().queueBytes == 0);
    CHECK(queue->validateBinding(*empty, c::SubscriptionFamily::STREAM, c::SubscriptionSelectorPolicy::EXACT_ONLY, work)
              .error()
              .error == m::QueueError::INVALID_STATE);
    REQUIRE(
        moved.validateBinding(*empty, c::SubscriptionFamily::STREAM, c::SubscriptionSelectorPolicy::EXACT_ONLY, work));
}

TEST_CASE("MUX STREAM reset preserves handles old detached values and exact client ACK gates") {
    auto f = fixture(c::SubscriptionFamily::STREAM);
    auto receiver = std::make_shared<Recorder>();
    receiver->retain = true;
    auto handle = open(f, receiver);
    add(f, handle);
    send(f, {{0, u"ALPHA", 1, 10, 0}});
    until(f, [&] {
        return receiver->retained.size() == 1;
    });
    const auto oldEpoch = receiver->retained[0].epoch();
    const auto oldBytes = f.queue.resources().batchBytes;
    REQUIRE(oldBytes > 0);
    send(f, {{0, u"ALPHA", 2, 20, 0}});
    auto work = turn();
    REQUIRE(f.queue.resetSource(work));
    until(f, [&] {
        return f.queue.resetStatus().phase == m::ResetPhase::NOTICE_PUBLICATION_PENDING;
    });
    const auto committed = f.queue.resetStatus();
    REQUIRE(committed.sourceCommitted);
    REQUIRE(committed.actualSourceSequence);
    CHECK(committed.globalAcknowledged);
    CHECK(committed.discardedPendingFrames == 1);
    work = turn();
    work.bytes = 0;
    const auto blocked = f.queue.progress(work);
    REQUIRE_FALSE(blocked);
    CHECK(blocked.error().error == m::QueueError::WORK_LIMIT);
    CHECK(f.queue.resetStatus().actualSourceSequence == committed.actualSourceSequence);
    until(f, [&] {
        return f.queue.resetStatus().phase == m::ResetPhase::NONE;
    });
    auto notice = handle.resetNotice();
    REQUIRE(notice);
    REQUIRE(notice->toEpoch);
    CHECK_FALSE(notice->toEpoch->matches(oldEpoch));
    CHECK_FALSE(notice->globalAckPending);
    CHECK(handle.acknowledgeReset(notice->sequence + 1) == m::ControlAdmission::STALE);
    CHECK(receiver->retained[0].records()[0].typedValues[2].raw == 10);
    CHECK(f.queue.resources().batchBytes >= oldBytes);

    f.live = session(f.schema);
    send(f, {{0, u"ALPHA", 3, 30, 0}});
    constexpr unsigned PRE_ACK_TURNS = 100; ///< Finite fair cycles with an intentionally unacknowledged reset.

    for (unsigned i = 0; i < PRE_ACK_TURNS; ++i) {
        work = turn();
        REQUIRE(f.queue.progress(work));
    }

    CHECK(receiver->values == std::vector<std::int64_t>{10});
    CHECK(handle.acknowledgeReset(notice->sequence) == m::ControlAdmission::RECORDED);
    until(f, [&] {
        return receiver->values.size() == 2;
    });
    CHECK(receiver->values == std::vector<std::int64_t>{10, 30});
    CHECK_FALSE(handle.resetNotice());
    CHECK(receiver->retained[1].epoch().matches(*notice->toEpoch));
    const auto retainedCurrentBytes = f.queue.resources().batchBytes;
    receiver->retained.erase(receiver->retained.begin());
    CHECK(f.queue.resources().batchBytes < retainedCurrentBytes);
    CHECK(receiver->retained[0].records()[0].typedValues[2].raw == 30);
}

TEST_CASE("HISTORY observed replay preserves committed source phase through mapping work retry and reset") {
    bool resetBetween = false;
    SUBCASE("mapping metadata work retry") {
        resetBetween = false;
    }
    SUBCASE("source reset during deferred mapping") {
        resetBetween = true;
    }
    auto f = fixture(c::SubscriptionFamily::HISTORY);
    auto statistics = std::make_shared<c::detail::DeliveryStatisticsState>();
    statistics->submittedSelectors = 1;
    statistics->submittedDesiredRevision = 1;
    auto receiver = std::make_shared<Recorder>(statistics);
    std::size_t retired = 0;
    receiver->action = [&] {
        const auto completed = receiver->values.size() - retired;
        retired = receiver->values.size();
        statistics->update([&](auto &s) {
            s.inFlightEvents -= completed;
            s.deliveredEvents.add(completed);
        });
    };
    auto siblingReceiver = std::make_shared<Recorder>();
    auto handle = open(f, receiver), sibling = open(f, siblingReceiver);
    add(f, handle);
    add(f, sibling);
    send(f, {{0, u"ALPHA", 3, 30, 4}, {0, u"ALPHA", 2, 20, 0}, {0, u"ALPHA", 0, 0, 10}});
    until(f, [&] {
        return receiver->values.size() == 3 && siblingReceiver->values.size() == 3;
    });
    const c::SubscriptionKey key{f.schema.recordContext(0), u"ALPHA"};
    auto sourceStatus = [&] {
        auto work = turn();
        auto range = f.queue.rangeStatus(sibling, key, work);
        REQUIRE(range);
        REQUIRE(range->source);

        return *range->source;
    };
    const auto before = sourceStatus();
    {
        std::lock_guard lock(statistics->mutex);
        statistics->submittedDesiredRevision = 2;
        statistics->historyReplayRequired = true; // Controlled actual-delivery intent, independent of public counters.
    }
    const c::SubscriptionRequest request{key, 0};
    auto submit = submitTurn();
    auto ticket = handle.replace({&request, 1}, submit);
    REQUIRE(ticket);
    applyBeforeSourceSync(f, *ticket);
    CHECK(statistics->snapshot().activeDesiredRevision != 2);
    std::uint64_t replaySerial = before.observationSerial;

    for (unsigned attempt = 0; attempt < 32 && replaySerial == before.observationSerial; ++attempt) {
        auto work = turn();
        work.history.operations = 1;
        work.callbacks = 0;
        work.fields = 0;
        const auto result = f.queue.progress(work);
        REQUIRE((result || result.error().error == m::QueueError::WORK_LIMIT));
        replaySerial = sourceStatus().observationSerial;
    }

    CHECK(replaySerial == before.observationSerial + 1);
    CHECK(statistics->snapshot().activeDesiredRevision != 2);
    {
        std::lock_guard lock(statistics->mutex);
        CHECK(statistics->historyReplayRequired);
    }
    CHECK(receiver->values.size() == 3);
    CHECK(siblingReceiver->values.size() == 3);

    if (!resetBetween) {
        for (unsigned attempt = 0; attempt < 32 && statistics->snapshot().activeDesiredRevision != 2; ++attempt) {
            auto work = turn();
            work.history.operations = 2;
            work.callbacks = 0;
            work.fields = 0;
            const auto result = f.queue.progress(work);
            REQUIRE((result || result.error().error == m::QueueError::WORK_LIMIT));
        }

        REQUIRE(statistics->snapshot().activeDesiredRevision == 2);
        CHECK(sourceStatus().observationSerial == replaySerial); // A committed replay was not restarted on retry.
        CHECK(sourceStatus().epoch.matches(before.epoch));
        {
            std::lock_guard lock(statistics->mutex);
            CHECK_FALSE(statistics->historyReplayRequired);
        }
        until(f, [&] {
            return receiver->values.size() == 6;
        });
        CHECK(siblingReceiver->values.size() == 3);
    } else {
        auto work = turn();
        REQUIRE(f.queue.resetSource(work));
        until(f, [&] {
            return f.queue.resetStatus().phase == m::ResetPhase::NONE;
        });
        {
            std::lock_guard lock(statistics->mutex);
            CHECK(statistics->historyReplayRequired);
        }
        const auto notice = handle.resetNotice(), siblingNotice = sibling.resetNotice();
        REQUIRE(notice);
        REQUIRE(siblingNotice);
        REQUIRE(handle.acknowledgeReset(notice->sequence) == m::ControlAdmission::RECORDED);
        REQUIRE(sibling.acknowledgeReset(siblingNotice->sequence) == m::ControlAdmission::RECORDED);
        until(f, [&] {
            return handle.state() == m::QueueClientState::ACTIVE && sibling.state() == m::QueueClientState::ACTIVE;
        });
        CHECK(receiver->values.size() == 3);
        {
            std::lock_guard lock(statistics->mutex);
            CHECK_FALSE(statistics->historyReplayRequired);
        }
        f.live = session(f.schema);
        send(f, {{0, u"ALPHA", 3, 31, 4}, {0, u"ALPHA", 0, 0, 10}});
        until(f, [&] {
            return receiver->values.size() == 5 && siblingReceiver->values.size() == 5;
        });
        CHECK_FALSE(sourceStatus().epoch.matches(before.epoch));
    }

    const auto counts = statistics->snapshot();
    CHECK(counts.pendingEvents == 0);
    CHECK(counts.inFlightEvents == 0);
    CHECK(counts.admittedEvents.value == counts.deliveredEvents.value + counts.discardedEvents.value);
    f.queue.requestStop(m::StopMode::ABORT);
    until(f, [&] {
        return f.queue.terminal().has_value();
    });
}

TEST_CASE("TICKER source expansion preserves transferred FIFO provenance and business conservation") {
    auto f = fixture(c::SubscriptionFamily::TICKER);
    auto statistics = std::make_shared<c::detail::DeliveryStatisticsState>();
    auto consumer = std::make_shared<Recorder>(statistics);
    auto handle = open(f, consumer);
    const c::SubscriptionKey key{f.schema.recordContext(0), u"ALPHA"};
    auto progressWithoutCallbacks = [&](const auto &ready) {
        for (unsigned attempt = 0; attempt < 10000 && !ready(); ++attempt) {
            auto work = turn();
            work.callbacks = 0;
            auto result = f.queue.progress(work);
            REQUIRE((result || result.error().error == m::QueueError::WORK_LIMIT));
        }

        REQUIRE(ready());
    };
    auto replace = [&](c::DeliveryProjectionMask mask) {
        auto submit = submitTurn();
        auto ticket = handle.replace(std::array{c::SubscriptionRequest{key, {}, mask}}, submit);
        REQUIRE(ticket);
        progressWithoutCallbacks([&] {
            return ticket->result().has_value();
        });
        REQUIRE(ticket->result()->status == m::CommandStatus::APPLIED);
        progressWithoutCallbacks([&] {
            return handle.state() == m::QueueClientState::ACTIVE;
        });
    };
    replace(2);
    send(f, {{0, u"ALPHA", 1, 10, 0}});
    progressWithoutCallbacks([&] {
        auto r = f.queue.resources(handle);

        return r && r->queuedRecords == 1;
    });
    CHECK(statistics->snapshot().admittedEvents.value == 1);
    CHECK(statistics->snapshot().pendingEvents == 1);
    replace(26);
    progressWithoutCallbacks([&] {
        auto r = f.queue.resources(handle);

        return r && r->queuedRecords == 2;
    });
    auto cut = statistics->snapshot();
    CHECK(cut.admittedEvents.value == 4);
    CHECK(cut.pendingEvents == 4);
    CHECK(cut.conflatedEvents.value == 0);
    CHECK(consumer->values.empty());
    replace(24);
    progressWithoutCallbacks([&] {
        return statistics->snapshot().discardedEvents.value == 2;
    });
    cut = statistics->snapshot();
    CHECK(cut.pendingEvents == 2);
    CHECK(cut.conflatedEvents.value == 0);
    replace(24);
    CHECK(statistics->snapshot().discardedEvents.value == 2);
    handle.requestStop(m::StopMode::ABORT);
    progressWithoutCallbacks([&] {
        return handle.terminal().has_value();
    });
    cut = statistics->snapshot();
    CHECK(cut.pendingEvents == 0);
    CHECK(cut.inFlightEvents == 0);
    CHECK(cut.admittedEvents.value == cut.discardedEvents.value);
    CHECK(cut.conflatedEvents.value == 0);
}

TEST_CASE("MarketMaker HISTORY replay discards the remaining business projections of detached FIFO rows") {
    bool contractBeforeReplay = false;
    SUBCASE("native and both derived sides remain queued") {
        contractBeforeReplay = false;
    }
    SUBCASE("a previous cut withdrew one derived side") {
        contractBeforeReplay = true;
    }

    auto local = q::defaultMarketMakerSchema({4, 128, 256, 128, 16384});
    REQUIRE(local);
    const auto &record = local->records()[0];
    constexpr std::int32_t SENDER_ID = 17;
    p::OutgoingRecord declaration{SENDER_ID, 0, record.name, {}};
    std::vector<std::byte> describe;
    number(describe, SENDER_ID);
    text(describe, record.name);
    number(describe, static_cast<std::int64_t>(record.fields.size()));

    for (std::size_t field = 0; field < record.fields.size(); ++field) {
        const auto key = std::ranges::find_if(record.lookups, [&](const auto &lookup) {
            return lookup.fieldId == field;
        });
        REQUIRE(key != record.lookups.end());
        declaration.fields.push_back({key->name, record.fields[field].serialTypeId, static_cast<std::int32_t>(field)});
        text(describe, key->name);
        number(describe, record.fields[field].serialTypeId);
    }

    p::SubscriptionWriterWork writerWork{10000, 1000000, 1000000, 1000000};
    auto writer =
        p::SubscriptionWriter::create(*local, {&declaration, 1}, {{16, 128, 256, 128, 16384}, 16, 128, 128, 16384},
                                      {8192, 8201, 512, 1024, {8192, 1024}, 65536, 65536, 128}, writerWork);
    REQUIRE(writer);
    auto liveWork = liveTurn();
    auto live = p::LiveSession::create(c::LocalSchema(*local), std::move(*writer), liveLimits(), liveWork);
    REQUIRE(live);
    (void)admit(*live, ready());
    (void)admit(*live, frame(2, describe));

    auto work = turn();
    auto queue = m::MuxQueue::createHistory(
        *local, muxLimits(),
        {32, 256, 128, 64, 4 * 1024 * 1024, 4, 128, 64, 4 * 1024 * 1024, 32 * 1024 * 1024, desiredLimits()},
        {false, 100, 10000}, queueLimits(), work);
    REQUIRE(queue);
    auto statistics = std::make_shared<c::detail::DeliveryStatisticsState>();

    class MarketMakerRecorder final : public m::MuxConsumer {
        public:
        explicit MarketMakerRecorder(std::shared_ptr<c::detail::DeliveryStatisticsState> state)
            : m::MuxConsumer(std::move(state)) {
        }

        m::BatchAction onBatch(const m::BorrowedMuxBatch &batch) override {
            std::size_t weight = 0;

            for (const auto &value : batch.records()) {
                CHECK(value.typedValues.size() == 10);
                weight += value.projections.count();
            }

            deliveryStatistics()->update([&](auto &s) {
                s.inFlightEvents -= weight;
                s.deliveredEvents.add(weight);
            });

            return m::BatchAction::CONTINUE;
        }
    };

    auto receiver = std::make_shared<MarketMakerRecorder>(statistics);
    auto handle = queue->open(clientLimits(), receiver, work);
    REQUIRE(handle);

    constexpr auto NATIVE_AND_BID = c::NATIVE_DELIVERY_PROJECTION | q::detail::DERIVED_BID;
    constexpr auto NATIVE_AND_BOTH_SIDES = c::NATIVE_DELIVERY_PROJECTION | q::detail::DERIVED_SEPARATE_PAIR;
    const c::SubscriptionKey key{local->recordContext(0), u"AAPL"};

    const auto pump = [&](const auto &ready, bool callbacks) {
        for (unsigned attempt = 0; attempt < 1000 && !ready(); ++attempt) {
            auto credits = turn();

            if (!callbacks)
                credits.callbacks = 0;

            const auto result = queue->progress(credits);
            REQUIRE((result || result.error().error == m::QueueError::WORK_LIMIT));
        }

        REQUIRE(ready());
    };
    const auto submit = [&](std::uint64_t revision, c::DeliveryProjectionMask mask, bool replay) {
        statistics->update([&](auto &) {
            statistics->submittedSelectors = 1;
            statistics->submittedDesiredRevision = revision;
            statistics->historyReplayRequired = replay;
        });
        auto credits = submitTurn();
        auto ticket = handle->replace(std::array{c::SubscriptionRequest{key, 0, mask}}, credits);
        REQUIRE(ticket);
        pump(
            [&] {
                return ticket->result().has_value();
            },
            false);
        REQUIRE(ticket->result()->status == m::CommandStatus::APPLIED);
    };
    const auto mapped = [&](std::uint64_t revision) {
        pump(
            [&] {
                return statistics->snapshot().activeDesiredRevision == revision;
            },
            false);
    };

    submit(1, NATIVE_AND_BOTH_SIDES, false);
    mapped(1);

    // One standard MarketMaker record completes a snapshot at the requested raw bound.
    std::vector<std::byte> body{std::byte{0xf9}};
    number(body, 12);
    body.push_back(std::byte{0xfd});
    text(body, key.symbol); // ASCII fixture: byte and code-unit counts are equal.
    number(body, SENDER_ID);

    for (const auto field : std::array<std::int64_t, 10>{0, 0, 0, 384, 384, 384, 0, 384, 384, 384})
        number(body, field);

    auto event = admit(*live, frame(20, body));
    work = turn();
    REQUIRE(queue->admit(std::move(event), work));
    pump(
        [&] {
            const auto resources = queue->resources(*handle);

            return resources && resources->queuedRecords == 1;
        },
        false);
    REQUIRE(statistics->snapshot().pendingEvents == 3);
    CHECK(statistics->snapshot().admittedEvents.value == 3);

    std::uint64_t revision = 1;
    const auto mask = contractBeforeReplay ? NATIVE_AND_BID : NATIVE_AND_BOTH_SIDES;
    const std::size_t replayWeight = contractBeforeReplay ? 2 : 3;

    if (contractBeforeReplay) {
        submit(++revision, mask, false);
        mapped(revision);
        CHECK(statistics->snapshot().pendingEvents == 2);
        CHECK(statistics->snapshot().discardedEvents.value == 1);
    }

    submit(++revision, mask, true);
    mapped(revision);
    CHECK(statistics->snapshot().discardedEvents.value == 3);
    pump(
        [&] {
            return statistics->snapshot().deliveredEvents.value == replayWeight;
        },
        true);
    const auto cut = statistics->snapshot();
    CHECK(cut.pendingEvents == 0);
    CHECK(cut.inFlightEvents == 0);
    CHECK(cut.admittedEvents.value == cut.deliveredEvents.value + cut.discardedEvents.value);
}

TEST_CASE("owner TICKER observation reads only an applied exact registration without delivery progress") {
    auto f = fixture(c::SubscriptionFamily::TICKER);
    auto selected = std::make_shared<Recorder>();
    auto other = std::make_shared<Recorder>();
    auto handle = open(f, selected);
    auto unrelated = open(f, other);
    add(f, handle);

    struct Observation {
        unsigned visits = 0;
        std::int64_t value = 0;
    } observation;

    const auto visit = +[](void *context, const s::TickerValue &value) noexcept {
        auto &result = *static_cast<Observation *>(context);
        ++result.visits;

        if (value.sourceRecord && value.sourceRecord->typedValues.size() > 2)
            result.value = value.sourceRecord->typedValues[2].raw;
    };
    const c::SubscriptionKey key{f.schema.recordContext(0), u"ALPHA"};
    auto work = turn();
    const auto absent = f.queue.visitTickerLatest(handle, key, work, &observation, visit);
    REQUIRE(absent);
    CHECK(*absent == m::TickerLatestObservation::ABSENT);
    CHECK(observation.visits == 0);
    send(f, {{0, u"ALPHA", 1, 41, 0}});
    until(f, [&] {
        return selected->values.size() == 1;
    });
    work = turn();
    const auto found = f.queue.visitTickerLatest(handle, key, work, &observation, visit);
    REQUIRE(found);
    CHECK(*found == m::TickerLatestObservation::VISITED);
    CHECK(observation.visits == 1);
    CHECK(observation.value == 41);
    work = turn();
    const auto notSubscribed = f.queue.visitTickerLatest(unrelated, key, work, &observation, visit);
    REQUIRE(notSubscribed);
    CHECK(*notSubscribed == m::TickerLatestObservation::UNMAPPED);
    CHECK(observation.visits == 1);
    handle.requestStop(m::StopMode::ABORT);
    work = turn();
    CHECK(f.queue.visitTickerLatest(handle, key, work, &observation, visit).error().error ==
          m::QueueError::INVALID_STATE);
}

TEST_CASE("private STREAM delivery combines several source windows and allocation batches") {
    auto f = fixture(c::SubscriptionFamily::STREAM);
    auto receiver = std::make_shared<Recorder>();
    receiver->retain = receiver->pause = true;
    auto limits = clientLimits();
    limits.compactRecordArena = true;
    limits.batchRecords = 3;
    auto handle = open(f, receiver, limits);
    add(f, handle);
    auto liveWork = liveTurn();
    auto source = p::detail::LocalEventOwner::create(liveLimits(), liveWork);
    REQUIRE(source);

    for (std::size_t window = 0; window < 2; ++window) {
        auto event = flatEvent(f.schema, *source, window ? 20 : 10, true);
        auto work = turn();
        bool admitted = false;

        for (unsigned attempt = 0; attempt < 100 && !admitted; ++attempt) {
            work = turn();
            const auto result = f.queue.admit(std::move(event), work);
            admitted = result.has_value();

            if (!admitted) {
                REQUIRE(result.error().error == m::QueueError::BUSY);
                work = turn();
                REQUIRE(f.queue.progressWithoutCallbacks(work));
            }
        }

        REQUIRE(admitted);

        for (unsigned attempt = 0; attempt < 100 && f.queue.resources(handle)->queuedRecords < (window + 1) * 2;
             ++attempt) {
            work = turn();
            REQUIRE(f.queue.progressWithoutCallbacks(work));
        }

        REQUIRE(f.queue.resources(handle)->queuedRecords == (window + 1) * 2);
    }

    until(f, [&] {
        return receiver->retained.size() == 1;
    });
    REQUIRE(receiver->retained.front().records().size() == 3);
    CHECK(receiver->values == std::vector<std::int64_t>{10, 10, 20});
    CHECK(f.queue.resources(handle)->queuedRecords == 1);
    CHECK(f.queue.resources(handle)->recordOwners == 4);
    const auto bytes = f.queue.resources(handle)->recordBytes;
    receiver->retained.clear();
    CHECK(f.queue.resources(handle)->recordOwners == 1);
    CHECK(f.queue.resources(handle)->recordBytes < bytes);
    receiver->pause = false;
    REQUIRE(handle.requestResume() == m::ControlAdmission::RECORDED);
    until(f, [&] {
        return receiver->values.size() == 4;
    });
    CHECK(receiver->values == std::vector<std::int64_t>{10, 10, 20, 20});
    receiver->retained.clear();
    CHECK(f.queue.resources().recordBytes == 0);
    CHECK(f.queue.resources().dataItems == 0);
}

TEST_CASE("private STREAM range replacement prepays metadata work before retiring queued eligibility") {
    auto f = fixture(c::SubscriptionFamily::STREAM);
    auto statistics = std::make_shared<c::detail::DeliveryStatisticsState>();
    auto receiver = std::make_shared<Recorder>(statistics);
    auto limits = clientLimits();
    limits.compactRecordArena = true;
    auto handle = open(f, receiver, limits);
    add(f, handle);
    auto liveWork = liveTurn();
    auto source = p::detail::LocalEventOwner::create(liveLimits(), liveWork);
    REQUIRE(source);
    const auto initial = turn();
    const auto replace = [&](m::QueueWork &work, bool probe) {
        const m::detail::QueueReplacement replacement{&f.queue, &handle, {}, &work};
        const auto refuse =
            +[](void *, std::size_t, std::span<const c::SubscriptionRequest>) -> std::expected<void, m::QueueFailure> {
            return std::unexpected(m::QueueFailure{m::QueueError::INVALID_CONFIGURATION, {}});
        };

        return m::detail::QueueReplaceAccess::replace(std::span(&replacement, 1), 0, 2, probe ? refuse : nullptr);
    };
    const auto measure = [&] {
        auto work = turn();
        const auto result = replace(work, true);
        REQUIRE_FALSE(result);
        REQUIRE(result.error().error == m::QueueError::INVALID_CONFIGURATION);

        return std::pair{initial.visits - work.visits, initial.bytes - work.bytes};
    };
    const auto empty = measure();
    std::array<std::pair<std::size_t, std::size_t>, 2> charged{};

    for (std::size_t window = 0; window < charged.size(); ++window) {
        auto event = flatEvent(f.schema, *source, 10 + window);
        bool admitted = false;

        for (unsigned attempt = 0; attempt < 100 && !admitted; ++attempt) {
            auto work = turn();
            const auto result = f.queue.admit(std::move(event), work);
            admitted = result.has_value();

            if (!admitted) {
                REQUIRE(result.error().error == m::QueueError::BUSY);
                work = turn();
                REQUIRE(f.queue.progressWithoutCallbacks(work));
            }
        }

        REQUIRE(admitted);

        for (unsigned attempt = 0; attempt < 100; ++attempt) {
            auto work = turn();
            REQUIRE(f.queue.progressWithoutCallbacks(work));
        }

        REQUIRE(f.queue.resources(handle)->queuedRecords == (window + 1) * 2);
        charged[window] = measure();
    }

    CHECK(charged[0].first > empty.first);
    CHECK(charged[0].second > empty.second);
    CHECK(charged[1].first - empty.first == 2 * (charged[0].first - empty.first));
    CHECK(charged[1].second - empty.second == 2 * (charged[0].second - empty.second));
    const auto before = *f.queue.resources(handle);
    const auto revision = f.queue.revision();
    const auto pending = statistics->snapshot().pendingEvents;

    for (const bool visits : {true, false}) {
        auto work = turn();

        if (visits)
            work.visits = charged.back().first - 1;
        else
            work.bytes = charged.back().second - 1;

        const auto result = replace(work, false);
        REQUIRE_FALSE(result);
        CHECK(result.error().error == m::QueueError::WORK_LIMIT);
        CHECK(f.queue.revision() == revision);
        CHECK(f.queue.resources(handle)->queuedRecords == before.queuedRecords);
        CHECK(f.queue.resources(handle)->recordOwners == before.recordOwners);
        CHECK(f.queue.resources(handle)->recordBytes == before.recordBytes);
        CHECK(statistics->snapshot().pendingEvents == pending);
    }

    auto work = turn();
    work.visits = charged.back().first;
    work.bytes = charged.back().second;
    REQUIRE(replace(work, false));
    CHECK(statistics->snapshot().pendingEvents == 0);
    until(f, [&] {
        return f.queue.resources(handle)->queuedRecords == 0;
    });
    CHECK(receiver->values.empty());
    CHECK(f.queue.resources().recordBytes == 0);
}

TEST_CASE("payload-only residency rejects missing and different fixed binding before source or Mux admission") {
    namespace d = c::detail;
    auto f = fixture(c::SubscriptionFamily::STREAM);
    d::RecordByteBudget physical(1024 * 1024);
    auto catalog = f.schema;
    auto bound = d::RecordBlockBinding::create(std::move(catalog), {}, physical);
    REQUIRE(bound);
    auto otherCatalog = f.schema;
    auto other = d::RecordBlockBinding::create(std::move(otherCatalog), {}, physical);
    REQUIRE(other);
    const std::array fields{c::FieldValueView{c::SerialFieldType::COMPACT_INT, 0, {}, {}},
                            c::FieldValueView{c::SerialFieldType::COMPACT_INT, 1, {}, {}},
                            c::FieldValueView{c::SerialFieldType::COMPACT_INT, 42, {}, {}}};
    const std::array input{d::RecordBlockInput{f.schema.recordContext(0), u"ALPHA", fields, {}}};
    auto block = d::SharedRecordBlock::copy(*bound, input, physical, d::RecordPayloadResidency::SEPARATE_BINDING);
    REQUIRE(block);
    auto payload = d::SharedRecordPayload::row(*block, 0);
    const std::array rows{
        p::detail::LocalStreamRow{0, f.schema.recordContext(0), payload->symbol(), payload->fields(), payload}};
    auto work = liveTurn();
    auto absent = p::detail::LocalEventOwner::create(liveLimits(), work);
    REQUIRE(absent);
    auto denied = absent->stream(rows, work, true);
    REQUIRE_FALSE(denied);
    CHECK(denied.error() == p::LiveError::INVALID_CONFIGURATION);
    auto mismatched = p::detail::LocalEventOwner::create(liveLimits(), work, *other);
    REQUIRE(mismatched);
    denied = mismatched->stream(rows, work, true);
    REQUIRE_FALSE(denied);
    CHECK(denied.error() == p::LiveError::INVALID_CONFIGURATION);
    auto source = p::detail::LocalEventOwner::create(liveLimits(), work, *bound);
    REQUIRE(source);
    auto foreignSchema = schema();
    auto foreignRows = rows;
    foreignRows[0].context = foreignSchema.recordContext(0);
    const auto foreign = source->stream(foreignRows, work, true);
    REQUIRE_FALSE(foreign);
    CHECK(foreign.error() == p::LiveError::INVALID_CONFIGURATION);
    auto event = source->stream(rows, work, true);
    REQUIRE(event);
    auto queueWork = turn();
    auto rejected = f.queue.admit(std::move(*event), queueWork);
    REQUIRE_FALSE(rejected);
    CHECK(rejected.error().error == m::QueueError::INVALID_CONFIGURATION);
    REQUIRE(m::detail::QueueScheduleAccess::bindPublicationSchema(f.queue, *other, (*other)->retainedCapacityBytes()));
    queueWork = turn();
    rejected = f.queue.admit(std::move(*event), queueWork);
    REQUIRE_FALSE(rejected);
    CHECK(rejected.error().error == m::QueueError::INVALID_CONFIGURATION);
    CHECK(m::detail::QueueScheduleAccess::pendingRecords(f.queue) == 0);
}

namespace {
/** Explicit byte fixture; all source owners and decoded frames use the normal live receive path. */
Fixture byteStream(std::size_t quantum = 65536, std::size_t stagedBytes = 4 * 1024 * 1024,
                   std::size_t registrations = 4) {
    auto local = schema();
    auto live = session(local);
    auto bounds = queueLimits();
    bounds.clients = registrations;
    bounds.sourceRecords = bounds.routeRecords = bounds.batchRecords = bounds.cleanupRecords = 0;
    bounds.dataItems = bounds.batchOwners = 0;
    bounds.resourcePolicy = m::QueueByteResourcePolicy{quantum, 512};
    auto work = turn();
    auto queue = m::MuxQueue::createStream(
        local, muxLimits(), desiredLimits(),
        {0, 0, stagedBytes, stagedBytes + 4 * 1024 * 1024, s::StreamByteResourcePolicy{}}, bounds, work);
    REQUIRE(queue);

    return {std::move(local), std::move(live), std::move(*queue), c::SubscriptionFamily::STREAM};
}

/** Derive a physical ring size from this build's complete paid metadata geometry.
 * @param slots Exact number of physical positions to reserve.
 * @param compactRecordArena Select compact range or ordinary link metadata geometry.
 * @return Complete client limits with exactly the requested metadata-backed positions.
 */
m::ClientLimits byteClient(std::size_t slots, bool compactRecordArena = true) {
    auto f = byteStream();
    auto limits = clientLimits();
    limits.dataItems = limits.batchOwners = limits.batchRecords = 0;
    limits.compactRecordArena = compactRecordArena;
    limits.batchRecordBytes = 1;
    limits.metadataBytes = 256 * 1024;
    auto recorder = std::make_shared<Recorder>();
    auto handle = open(f, recorder, limits);
    const auto capacity = f.queue.resources(handle);
    REQUIRE(capacity);
    REQUIRE(capacity->queueSlots > slots);
    REQUIRE(capacity->dataMetadataBackingBytes % capacity->queueSlots == 0);
    const auto slotBytes = capacity->dataMetadataBackingBytes / capacity->queueSlots;
    limits.metadataBytes = capacity->fixedControlBytes + slots * slotBytes;

    return limits;
}

void addByteKeys(Fixture &f, m::MuxHandle &handle) {
    const std::array desired{c::SubscriptionRequest{{f.schema.recordContext(0), u"ALPHA"}, {}},
                             c::SubscriptionRequest{{f.schema.recordContext(0), u"BETA"}, {}}};
    auto work = submitTurn();
    auto ticket = handle.add(desired, work);
    REQUIRE(ticket);
    until(f, [&] {
        return ticket->result().has_value();
    });
    REQUIRE(ticket->result()->status == m::CommandStatus::APPLIED);
    until(f, [&] {
        return handle.state() == m::QueueClientState::ACTIVE;
    });
}
} // namespace

// The source quantum changes while hard capacities and callback behavior stay fixed.
TEST_CASE("byte STREAM route quantum preserves fitting copied consumers") {
    const auto make = [](std::size_t quantum) {
        auto local = schema();
        auto live = session(local);
        auto bounds = queueLimits();
        bounds.sourceRecords = bounds.routeRecords = bounds.batchRecords = bounds.cleanupRecords = 0;
        bounds.dataItems = bounds.batchOwners = 0;
        bounds.resourcePolicy = m::QueueByteResourcePolicy{quantum, 512};
        auto work = turn();
        auto queue = m::MuxQueue::createStream(local, muxLimits(), desiredLimits(),
                                               {0, 0, 4 * 1024 * 1024, 8 * 1024 * 1024, s::StreamByteResourcePolicy{}},
                                               bounds, work);
        REQUIRE(queue);

        return Fixture{std::move(local), std::move(live), std::move(*queue), c::SubscriptionFamily::STREAM};
    };
    auto limits = clientLimits();
    limits.dataItems = limits.batchOwners = limits.batchRecords = 0;
    limits.compactRecordArena = true;
    limits.batchRecordBytes = 1; // A whole first row is allowed, and the CONTINUE consumer releases it immediately.
    limits.metadataBytes = 256 * 1024;
    std::size_t fixedControl = 0, slot = 0;
    {
        auto probe = make(1);
        auto recorder = std::make_shared<Recorder>();
        auto handle = open(probe, recorder, limits);
        const auto capacity = probe.queue.resources(handle);
        REQUIRE(capacity);
        REQUIRE(capacity->queueSlots > 2);
        fixedControl = capacity->fixedControlBytes;
        REQUIRE(capacity->dataMetadataBackingBytes % capacity->queueSlots == 0);
        slot = capacity->dataMetadataBackingBytes / capacity->queueSlots;
    }

    for (const auto quantum : {std::size_t{1}, std::size_t{65536}}) {
        INFO("quantum=", quantum, " fixed=", fixedControl, " slot=", slot);
        auto f = make(quantum);
        auto tight = std::make_shared<Recorder>();
        auto healthy = std::make_shared<Recorder>();
        limits.metadataBytes = fixedControl + slot;
        auto first = open(f, tight, limits);
        limits.metadataBytes = fixedControl + 2 * slot;
        auto second = open(f, healthy, limits);

        for (auto *handle : {&first, &second}) {
            const std::array desired{c::SubscriptionRequest{{f.schema.recordContext(0), u"ALPHA"}, {}},
                                     c::SubscriptionRequest{{f.schema.recordContext(0), u"BETA"}, {}}};
            auto work = submitTurn();
            auto ticket = handle->add(desired, work);
            REQUIRE(ticket);
            until(f, [&] {
                return ticket->result().has_value();
            });
            REQUIRE(ticket->result()->status == m::CommandStatus::APPLIED);
            until(f, [&] {
                return handle->state() == m::QueueClientState::ACTIVE;
            });
        }

        send(f, {{0, u"ALPHA", 1, 10, 0}, {0, u"BETA", 2, 20, 0}});
        until(f, [&] {
            return tight->values.size() == 2 || first.terminal().has_value();
        });
        until(f, [&] {
            return healthy->values.size() == 2 || second.terminal().has_value();
        });
        CHECK(healthy->values == std::vector<std::int64_t>{10, 20});
        CHECK(tight->values == std::vector<std::int64_t>{10, 20});
        CHECK_FALSE(first.terminal());

        if (const auto terminal = first.terminal()) {
            REQUIRE(terminal->primary);
            INFO("terminal resource=", terminal->primary->setting ? static_cast<int>(*terminal->primary->setting) : -1);
            CHECK_FALSE(terminal->hadGap);
        }
    }
}

TEST_CASE("byte STREAM continuation preserves independent prefixes across work and allocation failure") {
    auto f = byteStream();
    auto first = std::make_shared<Recorder>();
    auto second = std::make_shared<Recorder>();
    auto a = open(f, first, byteClient(1));
    auto b = open(f, second, byteClient(2));
    addByteKeys(f, a);
    addByteKeys(f, b);
    send(f, {{0, u"ALPHA", 1, 10, 0}, {0, u"BETA", 2, 20, 0}});

    // Stop after one client's independently committed prefix, before either callback.
    for (unsigned i = 0; i < 1000; ++i) {
        auto work = turn();
        REQUIRE(f.queue.progressWithoutCallbacks(work));
        const auto state = m::detail::QueueScheduleAccess::client(f.queue, a);
        REQUIRE(state);

        if (state->queuedRecords)
            break;
    }

    const auto committed = m::detail::QueueScheduleAccess::client(f.queue, a);
    REQUIRE(committed);
    REQUIRE(committed->queuedRecords == 1);
    REQUIRE(first->values.empty());
    REQUIRE(second->values.empty());

    bool rejected = false;
    SUBCASE("work fails before the second client's allocation") {
        for (unsigned i = 0; i < 1000 && !rejected; ++i) {
            auto work = turn();
            work.interest.visits = 0;
            auto result = f.queue.progressWithoutCallbacks(work);
            rejected = !result && result.error().error == m::QueueError::WORK_LIMIT;
            REQUIRE((result || rejected));
        }
    }
    SUBCASE("candidate allocation fails without rolling back the first client's prefix") {
        for (unsigned i = 0; i < 1000 && !rejected; ++i) {
            auto work = turn();
            allocationAllowance = 0;
            allocationRequests = 0;
            allocationFault = true;
            auto result = f.queue.progressWithoutCallbacks(work);
            allocationFault = false;
            rejected = !result && result.error().error == m::QueueError::ALLOCATION_FAILURE;
            REQUIRE((result || rejected));
        }
    }
    REQUIRE(rejected);
    CHECK(m::detail::QueueScheduleAccess::client(f.queue, a)->queuedRecords == 1);
    CHECK(m::detail::QueueScheduleAccess::client(f.queue, b)->queuedRecords == 0);
    until(f, [&] {
        return first->values.size() == 2 && second->values.size() == 2;
    });
    CHECK(first->values == std::vector<std::int64_t>{10, 20});
    CHECK(second->values == first->values);
    until(f, [&] {
        return m::detail::QueueScheduleAccess::pendingRecords(f.queue) == 0;
    });
    CHECK_FALSE(a.terminal());
    CHECK_FALSE(b.terminal());
}

TEST_CASE("byte STREAM real paused or retained pressure excludes only the affected participant") {
    auto f = byteStream();
    auto tight = std::make_shared<Recorder>();
    auto healthy = std::make_shared<Recorder>();
    auto limits = byteClient(1);
    SUBCASE("paused callback cannot pin the shared source offer") {
        tight->pause = true;
    }
    SUBCASE("externally retained backing cannot wait for an SDK callback to free it") {
        auto probe = byteStream();
        auto observer = std::make_shared<Recorder>();
        observer->retain = true;
        auto measured = limits;
        measured.compactRecordArena = false;
        auto handle = open(probe, observer, measured);
        addByteKeys(probe, handle);
        send(probe, {{0, u"ALPHA", 1, 10, 0}});
        until(probe, [&] {
            return observer->retained.size() == 1;
        });
        limits.recordBytes = probe.queue.resources(handle)->recordBytes;
        REQUIRE(limits.recordBytes > 0);
        limits.compactRecordArena = false;
        tight->retain = true;
    }
    auto a = open(f, tight, limits);
    auto b = open(f, healthy, byteClient(3));
    addByteKeys(f, a);
    addByteKeys(f, b);
    send(f, {{0, u"ALPHA", 1, 10, 0}, {0, u"BETA", 2, 20, 0}, {0, u"ALPHA", 3, 30, 0}});
    until(f, [&] {
        return a.terminal().has_value() && healthy->values.size() == 3;
    });
    REQUIRE(a.terminal()->primary);
    CHECK(a.terminal()->primary->error == m::QueueError::RESOURCE_LIMIT);
    CHECK(a.terminal()->hadGap);
    CHECK(healthy->values == std::vector<std::int64_t>{10, 20, 30});
    CHECK_FALSE(b.terminal());
    until(f, [&] {
        return m::detail::QueueScheduleAccess::pendingRecords(f.queue) == 0;
    });

    if (!tight->retained.empty()) {
        REQUIRE(tight->retained.front().records().front().typedValues.size() == 3);
        CHECK(tight->retained.front().records().front().typedValues[2].raw == 10);
        std::thread release([batches = std::move(tight->retained)]() mutable {
            batches.clear();
        });
        release.join();
        CHECK(f.queue.resources(a)->recordBytes == 0);
    }
}

TEST_CASE("byte STREAM ABORT fences its callback while healthy peers continue the same borrowed offer") {
    auto f = byteStream();
    auto stopped = std::make_shared<Recorder>();
    auto healthy = std::make_shared<Recorder>();
    auto a = open(f, stopped, byteClient(1));
    auto b = open(f, healthy, byteClient(3));
    addByteKeys(f, a);
    addByteKeys(f, b);
    stopped->action = [&] {
        REQUIRE(a.requestStop(m::StopMode::ABORT) == m::ControlAdmission::RECORDED);
    };
    send(f, {{0, u"ALPHA", 1, 10, 0}, {0, u"BETA", 2, 20, 0}, {0, u"ALPHA", 3, 30, 0}});
    until(f, [&] {
        return a.terminal().has_value() && healthy->values.size() == 3;
    });
    CHECK(stopped->values == std::vector<std::int64_t>{10});
    CHECK(healthy->values == std::vector<std::int64_t>{10, 20, 30});
    CHECK_FALSE(b.terminal());
    CHECK(a.terminal()->outcome == m::TerminalOutcome::ABORTED);
    until(f, [&] {
        return m::detail::QueueScheduleAccess::pendingRecords(f.queue) == 0;
    });
}

TEST_CASE("byte STREAM final ACK work failure preserves committed clients without replay") {
    auto f = byteStream();
    auto recorder = std::make_shared<Recorder>();
    auto handle = open(f, recorder, byteClient(2));
    addByteKeys(f, handle);
    send(f, {{0, u"ALPHA", 1, 10, 0}, {0, u"BETA", 2, 20, 0}});

    for (unsigned i = 0; i < 1000 && f.queue.resources(handle)->queuedRecords != 2; ++i) {
        auto work = turn();
        REQUIRE(f.queue.progressWithoutCallbacks(work));
    }

    REQUIRE(f.queue.resources(handle)->queuedRecords == 2);
    REQUIRE(m::detail::QueueScheduleAccess::pendingRecords(f.queue) == 2);
    const auto bytes = f.queue.resources(handle)->recordBytes;
    bool rejected = false;

    for (unsigned i = 0; i < 1000 && !rejected; ++i) {
        auto work = turn();
        work.stream.bytes = 0;
        auto result = f.queue.progressWithoutCallbacks(work);
        rejected = !result && result.error().error == m::QueueError::WORK_LIMIT;
        REQUIRE((result || rejected));
    }

    REQUIRE(rejected);
    CHECK(recorder->values.empty());
    CHECK(f.queue.resources(handle)->recordBytes == bytes);
    CHECK(f.queue.resources(handle)->queuedRecords == 2);
    until(f, [&] {
        return recorder->values.size() == 2;
    });
    until(f, [&] {
        return m::detail::QueueScheduleAccess::pendingRecords(f.queue) == 0;
    });
    CHECK(recorder->values == std::vector<std::int64_t>{10, 20});
    CHECK(f.queue.resources(handle)->recordOwners == 0);
    f.queue.requestStop(m::StopMode::GRACEFUL);
    until(f, [&] {
        return f.queue.terminal().has_value();
    });
    CHECK(f.queue.terminal()->counts.collectorAcknowledged == 2);
    CHECK(f.queue.terminal()->counts.queueAdmitted == 2);
}

TEST_CASE("byte STREAM all excluded participants release the remaining source without phantom delivery") {
    auto f = byteStream();
    auto first = std::make_shared<Recorder>();
    auto second = std::make_shared<Recorder>();
    auto a = open(f, first, byteClient(1));
    auto b = open(f, second, byteClient(3));
    addByteKeys(f, a);
    addByteKeys(f, b);
    first->action = [&] {
        REQUIRE(a.requestStop(m::StopMode::ABORT) == m::ControlAdmission::RECORDED);
        REQUIRE(b.requestStop(m::StopMode::ABORT) == m::ControlAdmission::RECORDED);
    };
    send(f, {{0, u"ALPHA", 1, 10, 0}, {0, u"BETA", 2, 20, 0}, {0, u"ALPHA", 3, 30, 0}});
    until(f, [&] {
        return a.terminal().has_value() && b.terminal().has_value();
    });
    CHECK(first->values == std::vector<std::int64_t>{10});
    CHECK(second->values.empty());
    CHECK(m::detail::QueueScheduleAccess::pendingRecords(f.queue) == 0);
    f.queue.requestStop(m::StopMode::GRACEFUL);
    until(f, [&] {
        return f.queue.terminal().has_value();
    });
    CHECK(f.queue.terminal()->counts.collectorAcknowledged == 3);
    CHECK(a.terminal()->counts.queueAdmitted == 1);
    CHECK(a.terminal()->counts.collectorAcknowledged == 1);
    CHECK(b.terminal()->counts.queueAdmitted == 0);
    CHECK(b.terminal()->counts.collectorAcknowledged == 0);
    CHECK(b.terminal()->counts.callbackStartedRecords == 0);
    CHECK(b.terminal()->unknownEligibility);
}

TEST_CASE("byte STREAM graceful cutoff includes every row of the already admitted source") {
    auto f = byteStream();
    auto recorder = std::make_shared<Recorder>();
    auto handle = open(f, recorder, byteClient(1));
    addByteKeys(f, handle);
    recorder->action = [&] {
        handle.requestStop(m::StopMode::GRACEFUL);
    };
    send(f, {{0, u"ALPHA", 1, 10, 0}, {0, u"BETA", 2, 20, 0}, {0, u"ALPHA", 3, 30, 0}});
    until(f, [&] {
        return handle.terminal().has_value();
    });
    CHECK(recorder->values == std::vector<std::int64_t>{10, 20, 30});
    CHECK(handle.terminal()->outcome == m::TerminalOutcome::DRAINED);
    CHECK(handle.terminal()->counts.callbackCompletedRecords == 3);
    CHECK(handle.terminal()->counts.collectorAcknowledged == 3);
}

TEST_CASE("byte STREAM reset between client prefixes funds source discard and preserves detached old data") {
    auto f = byteStream();
    auto first = std::make_shared<Recorder>();
    auto second = std::make_shared<Recorder>();
    first->retain = true;
    auto a = open(f, first, byteClient(1));
    auto b = open(f, second, byteClient(3));
    addByteKeys(f, a);
    addByteKeys(f, b);
    send(f, {{0, u"ALPHA", 1, 10, 0}, {0, u"BETA", 2, 20, 0}, {0, u"ALPHA", 3, 30, 0}});
    until(f, [&] {
        return first->retained.size() == 1;
    });
    REQUIRE(second->values.empty());
    REQUIRE(m::detail::QueueScheduleAccess::pendingRecords(f.queue) == 3);
    const auto oldEpoch = first->retained.front().epoch();
    auto work = turn();
    REQUIRE(f.queue.resetSource(work));
    bool blocked = false;

    for (unsigned i = 0; i < 1000 && !blocked; ++i) {
        work = turn();
        work.stream.bytes = 0;
        auto result = f.queue.progress(work);
        blocked = !result && result.error().error == m::QueueError::WORK_LIMIT;
        REQUIRE((result || blocked));
    }

    REQUIRE(blocked);
    CHECK(m::detail::QueueScheduleAccess::pendingRecords(f.queue) == 3);
    CHECK(second->values.empty());
    until(f, [&] {
        return f.queue.resetStatus().phase == m::ResetPhase::NONE;
    });
    REQUIRE(a.resetNotice());
    REQUIRE(b.resetNotice());
    REQUIRE(a.resetNotice()->toEpoch);
    CHECK_FALSE(a.resetNotice()->toEpoch->matches(oldEpoch));
    CHECK(first->retained.front().records().front().typedValues[2].raw == 10);
    CHECK(second->values.empty());
    CHECK(m::detail::QueueScheduleAccess::pendingRecords(f.queue) == 0);
    REQUIRE(a.acknowledgeReset(a.resetNotice()->sequence) == m::ControlAdmission::RECORDED);
    REQUIRE(b.acknowledgeReset(b.resetNotice()->sequence) == m::ControlAdmission::RECORDED);
    f.live = session(f.schema);
    send(f, {{0, u"BETA", 4, 40, 0}});
    until(f, [&] {
        return first->values.size() == 2 && second->values.size() == 1;
    });
    CHECK(first->values == std::vector<std::int64_t>{10, 40});
    CHECK(second->values == std::vector<std::int64_t>{40});
    std::thread release([batches = std::move(first->retained)]() mutable {
        batches.clear();
    });
    release.join();
    CHECK(f.queue.resources(a)->recordBytes == 0);
}

TEST_CASE("byte STREAM packed logical rows share one physical ring slot and fit measured composite budgets") {
    auto f = byteStream();
    auto receiver = std::make_shared<Recorder>();
    receiver->retain = true;
    auto limits = byteClient(1);
    limits.batchRecordBytes = limits.recordBytes;
    auto handle = open(f, receiver, limits);
    add(f, handle);
    auto event = flatEvent(f.schema);
    auto payload = p::detail::SharedRecordAccess::retain(event, event.records().front());
    REQUIRE(payload);
    auto work = turn();
    REQUIRE(f.queue.admit(std::move(event), work));

    for (unsigned i = 0; i < 1000 && f.queue.resources(handle)->queuedRecords != 2; ++i) {
        work = turn();
        REQUIRE(f.queue.progressWithoutCallbacks(work));
    }

    REQUIRE(f.queue.resources(handle)->queuedRecords == 2);
    REQUIRE(f.queue.resources(handle)->queueSlots == 1);
    until(f, [&] {
        return receiver->values.size() == 2;
    });
    REQUIRE(receiver->retained.size() == 1);
    REQUIRE(receiver->retained.front().records().size() == 2);
    CHECK(receiver->retained.front().records().front().typedValues.data() == payload->fields().data());
    CHECK(receiver->values == std::vector<std::int64_t>{10, 10});
    CHECK_FALSE(handle.terminal());
}

TEST_CASE("byte STREAM decodes and routes more than 1024 rows across independent physical queues") {
    constexpr std::size_t ROWS = 1025;
    auto f = byteStream();
    auto bounds = liveLimits();
    bounds.frame = {32768, 32777};
    bounds.data.payloadBytes = 32768;
    bounds.data.processedRecords = bounds.data.emittedRecords = ROWS;
    bounds.data.wireFields = bounds.data.emittedValues = 3 * ROWS;
    bounds.data.ownedSymbolUnits = 5 * ROWS;
    bounds.data.symbol.inputBytes = bounds.data.payloadBytes;
    bounds.residentBytes = 16 * 1024 * 1024;
    bounds.eventBytes = 2 * 1024 * 1024;
    bounds.scratchBytes = 4 * 1024 * 1024;
    f.live = session(f.schema, bounds);
    auto first = std::make_shared<Recorder>();
    auto second = std::make_shared<Recorder>();
    auto limits = byteClient(17);
    limits.batchRecordBytes = limits.recordBytes;
    auto a = open(f, first, limits);
    limits = byteClient(31);
    limits.batchRecordBytes = limits.recordBytes;
    auto b = open(f, second, limits);
    addByteKeys(f, a);
    addByteKeys(f, b);
    std::vector<Input> input;

    for (std::size_t i = 0; i < ROWS; ++i)
        input.push_back({0, i % 2 ? u"BETA" : u"ALPHA", static_cast<std::int64_t>(i), static_cast<std::int32_t>(i), 0});

    auto event = admit(f.live, data(std::span<const Input>(input), 15));
    REQUIRE(event.records().size() == ROWS);
    auto payload = p::detail::SharedRecordAccess::retain(event, event.records().front());
    REQUIRE(payload);
    std::weak_ptr<const c::detail::SharedRecordPayload> lifetime = payload;
    payload.reset();
    auto work = turn();
    const auto eventBytes = event.residentBytes();
    auto admitted = f.queue.admit(std::move(event), work);

    for (unsigned i = 0; !admitted && admitted.error().error == m::QueueError::BUSY && i < 1000; ++i) {
        work = turn();
        REQUIRE(f.queue.progress(work));
        work = turn();
        admitted = f.queue.admit(std::move(event), work);
    }

    INFO("admission error=", admitted ? -1 : static_cast<int>(admitted.error().error),
         " setting=", admitted || !admitted.error().setting ? -1 : static_cast<int>(*admitted.error().setting),
         " event bytes=", eventBytes, " source staged=", f.queue.capacity().sourceStagedBytes);
    REQUIRE(admitted);
    REQUIRE(admitted->records == ROWS);
    until(f, [&] {
        return first->values.size() == ROWS && second->values.size() == ROWS;
    });
    until(f, [&] {
        return m::detail::QueueScheduleAccess::pendingRecords(f.queue) == 0;
    });

    for (std::size_t i = 0; i < ROWS; ++i) {
        CHECK(first->values[i] == static_cast<std::int64_t>(i));
        CHECK(second->values[i] == static_cast<std::int64_t>(i));
    }

    CHECK(lifetime.expired());
    CHECK_FALSE(a.terminal());
    CHECK_FALSE(b.terminal());
    f.queue.requestStop(m::StopMode::GRACEFUL);
    until(f, [&] {
        return f.queue.terminal().has_value();
    });
    CHECK(f.queue.terminal()->counts.acceptedRecords == ROWS);
    CHECK(f.queue.terminal()->counts.collectorAcknowledged == ROWS);
    CHECK(f.queue.terminal()->counts.callbackCompletedRecords == 2 * ROWS);
}

TEST_CASE("byte STREAM whole source exact and one-short admission preserve the caller owner") {
    const std::array input{Input{0, u"ALPHA", 1, 10, 0}};
    auto probe = byteStream();
    auto sample = admit(probe.live, data(input, 15));
    const auto bytes = sample.residentBytes();
    REQUIRE(bytes > 1);

    for (const auto capacity : {bytes - 1, bytes}) {
        auto f = byteStream(65536, capacity);
        auto recorder = std::make_shared<Recorder>();
        auto handle = open(f, recorder, byteClient(1));
        add(f, handle);
        auto event = admit(f.live, data(input, 15));
        REQUIRE(event.residentBytes() == bytes);
        auto work = turn();
        const auto result = f.queue.admit(std::move(event), work);

        if (capacity < bytes) {
            REQUIRE_FALSE(result);
            CHECK(result.error().error == m::QueueError::RESOURCE_LIMIT);
            CHECK(result.error().setting == m::QueueResourceSetting::SOURCE_STAGED_BYTES);
            REQUIRE(event.records().size() == 1);
            CHECK(event.records().front().typedValues[2].raw == 10);
            CHECK(event.residentBytes() == bytes);
            CHECK(m::detail::QueueScheduleAccess::pendingRecords(f.queue) == 0);
            CHECK(f.queue.resources(handle)->recordOwners == 0);
        } else {
            REQUIRE(result);
            until(f, [&] {
                return recorder->values.size() == 1;
            });
            until(f, [&] {
                return m::detail::QueueScheduleAccess::pendingRecords(f.queue) == 0;
            });
            CHECK(recorder->values == std::vector<std::int64_t>{10});
            CHECK_FALSE(handle.terminal());
        }
    }
}

TEST_CASE("byte STREAM callback selection fits actual composite geometry rather than nominal view count") {
    bool packed = false;
    SUBCASE("copied rows pay every root link") {
    }
    SUBCASE("one packed range pays its complete range metadata") {
        packed = true;
    }
    auto limits = byteClient(packed ? 1 : 2);
    limits.batchRecordBytes = limits.recordBytes;
    auto emit = [&](Fixture &f) {
        if (packed) {
            auto event = flatEvent(f.schema);
            auto work = turn();
            REQUIRE(f.queue.admit(std::move(event), work));
        } else {
            send(f, {{0, u"ALPHA", 1, 10, 0}, {0, u"BETA", 2, 20, 0}});
        }
    };
    std::size_t twoRowComposite = 0;
    {
        auto probe = byteStream();
        auto recorder = std::make_shared<Recorder>();
        recorder->retain = true;
        auto handle = open(probe, recorder, limits);
        addByteKeys(probe, handle);
        emit(probe);
        until(probe, [&] {
            return recorder->values.size() == 2;
        });
        REQUIRE(recorder->retained.size() == 1);
        REQUIRE(recorder->retained.front().records().size() == 2);
        twoRowComposite = probe.queue.resources(handle)->batchBytes;
        REQUIRE(twoRowComposite > 1);
    }
    limits.batchBytes = twoRowComposite - 1;
    auto f = byteStream();
    auto recorder = std::make_shared<Recorder>();
    std::size_t callbacks = 0;
    recorder->action = [&] {
        ++callbacks;
    };
    auto handle = open(f, recorder, limits);
    addByteKeys(f, handle);
    emit(f);
    until(f, [&] {
        return recorder->values.size() == 2 || handle.terminal().has_value();
    });
    CHECK(recorder->values == (packed ? std::vector<std::int64_t>{10, 10} : std::vector<std::int64_t>{10, 20}));
    CHECK(callbacks == 2);
    CHECK_FALSE(handle.terminal());
    CHECK(f.queue.resources(handle)->batchBytes == 0);
}

TEST_CASE("byte STREAM registration reserves complete fixed metadata before physical data slots") {
    auto limits = byteClient(1);
    auto probe = byteStream();
    auto recorder = std::make_shared<Recorder>();
    auto measured = open(probe, recorder, limits);
    const auto shape = probe.queue.resources(measured);
    REQUIRE(shape);
    REQUIRE(shape->queueSlots == 1);
    REQUIRE(shape->fixedControlBytes + shape->dataMetadataBackingBytes == limits.metadataBytes);
    REQUIRE(shape->dataMetadataByteCapacity == shape->dataMetadataBackingBytes);

    for (bool shortMetadata : {false, true}) {
        auto f = byteStream();
        auto selected = limits;

        if (shortMetadata)
            --selected.metadataBytes;

        auto work = turn();
        auto result = f.queue.open(selected, recorder, work);

        if (shortMetadata) {
            REQUIRE_FALSE(result);
            CHECK(result.error().error == m::QueueError::RESOURCE_POLICY_CONFLICT);
            CHECK(result.error().setting == m::QueueResourceSetting::CLIENT_METADATA_BYTES);
            CHECK(f.queue.resources().generations == 0);
        } else {
            REQUIRE(result);
            CHECK(f.queue.resources(*result)->queueSlots == 1);
        }
    }

    for (const auto setting :
         {m::QueueResourceSetting::CLIENT_DATA_ITEMS, m::QueueResourceSetting::CLIENT_BATCH_OWNERS,
          m::QueueResourceSetting::CLIENT_BATCH_RECORDS, m::QueueResourceSetting::CLIENT_BATCH_RECORD_BYTES}) {
        auto f = byteStream();
        auto conflict = limits;

        switch (setting) {
        case m::QueueResourceSetting::CLIENT_DATA_ITEMS:
            conflict.dataItems = 1;
            break;
        case m::QueueResourceSetting::CLIENT_BATCH_OWNERS:
            conflict.batchOwners = 1;
            break;
        case m::QueueResourceSetting::CLIENT_BATCH_RECORDS:
            conflict.batchRecords = 1;
            break;
        default:
            conflict.batchRecordBytes = 0;
            break;
        }

        auto work = turn();
        const auto result = f.queue.open(conflict, recorder, work);
        REQUIRE_FALSE(result);
        CHECK(result.error().error == m::QueueError::RESOURCE_POLICY_CONFLICT);
        CHECK(result.error().setting == setting);
        CHECK(f.queue.resources().generations == 0);
    }
}

TEST_CASE("byte STREAM aggregate policy names conflicting legacy count fields") {
    auto local = schema();

    for (const auto setting : {m::QueueResourceSetting::SOURCE_RECORDS, m::QueueResourceSetting::ROUTE_RECORDS,
                               m::QueueResourceSetting::BATCH_RECORDS, m::QueueResourceSetting::CLEANUP_RECORDS,
                               m::QueueResourceSetting::DATA_ITEMS, m::QueueResourceSetting::BATCH_OWNERS}) {
        auto limits = queueLimits();
        limits.sourceRecords = limits.routeRecords = limits.batchRecords = limits.cleanupRecords = 0;
        limits.dataItems = limits.batchOwners = 0;
        limits.resourcePolicy = m::QueueByteResourcePolicy{65536, 512};

        switch (setting) {
        case m::QueueResourceSetting::SOURCE_RECORDS:
            limits.sourceRecords = 1;
            break;
        case m::QueueResourceSetting::ROUTE_RECORDS:
            limits.routeRecords = 1;
            break;
        case m::QueueResourceSetting::BATCH_RECORDS:
            limits.batchRecords = 1;
            break;
        case m::QueueResourceSetting::CLEANUP_RECORDS:
            limits.cleanupRecords = 1;
            break;
        case m::QueueResourceSetting::DATA_ITEMS:
            limits.dataItems = 1;
            break;
        default:
            limits.batchOwners = 1;
            break;
        }

        auto work = turn();
        auto queue = m::MuxQueue::createStream(local, muxLimits(), desiredLimits(),
                                               {0, 0, 4 * 1024 * 1024, 8 * 1024 * 1024, s::StreamByteResourcePolicy{}},
                                               limits, work);
        REQUIRE_FALSE(queue);
        CHECK(queue.error().error == m::QueueError::RESOURCE_POLICY_CONFLICT);
        CHECK(queue.error().setting == setting);
    }
}

namespace {
/** Pure local payloads exercise the packed path; no live decoder or borrowed fixture backing is retained. */
Fixture warmByteStream(std::size_t recordBytes = 4 * 1024 * 1024, std::size_t quantum = 1,
                       std::size_t registrations = 2) {
    const c::LocalRecord records[]{
        {0, u"Warm#ONE", false, {{8}, {137}, {9}}, {{u"Value", 0}, {u"Text", 1}, {u"Bytes", 2}}},
        {1, u"Warm#TWO", false, {{8}, {137}, {9}}, {{u"Value", 0}, {u"Text", 1}, {u"Bytes", 2}}}};
    auto local = c::LocalSchema::create(records, {2, 6, 6, 32, 256}, c::LocalProfile::BINARY_FIELDS_V1);
    REQUIRE(local);
    const p::OutgoingRecord declarations[]{
        {41, 0, u"Warm#ONE", {{u"Value", 8, 0}, {u"Text", 137, 1}, {u"Bytes", 9, 2}}},
        {7, 1, u"Warm#TWO", {{u"Value", 8, 0}, {u"Text", 137, 1}, {u"Bytes", 9, 2}}}};
    p::SubscriptionWriterWork writerWork{10000, 1000000, 1000000, 1000000};
    auto writer = p::SubscriptionWriter::create(*local, declarations, {{16, 128, 256, 128, 16384}, 16, 128, 128, 16384},
                                                {8192, 8201, 512, 1024, {8192, 1024}, 65536, 65536, 128}, writerWork);
    REQUIRE(writer);
    auto incoming = *local;
    auto liveWork = liveTurn();
    auto live = p::LiveSession::create(std::move(incoming), std::move(*writer), liveLimits(), liveWork);
    REQUIRE(live);
    auto limits = queueLimits();
    limits.clients = registrations;
    limits.sourceRecords = limits.routeRecords = limits.batchRecords = limits.cleanupRecords = 0;
    limits.dataItems = limits.batchOwners = 0;
    limits.recordBytes = recordBytes;
    limits.resourcePolicy = m::QueueByteResourcePolicy{quantum, 512};
    auto work = turn();
    auto queue = m::MuxQueue::createStream(*local, muxLimits(), desiredLimits(),
                                           {0, 0, 4 * 1024 * 1024, 8 * 1024 * 1024, s::StreamByteResourcePolicy{}},
                                           limits, work);
    REQUIRE(queue);

    return {std::move(*local), std::move(*live), std::move(*queue), c::SubscriptionFamily::STREAM};
}

/** Two large immutable rows share one backing while a one-row work quantum splits delivery. */
p::LiveEvent warmEvent(const c::LocalSchema &schema) {
    const std::u16string text(4096, u'w');
    const std::vector<std::byte> bytes(4096, std::byte{0x81});
    const std::array first{c::FieldValueView{c::SerialFieldType::COMPACT_INT, 42, {}, {}},
                           c::FieldValueView{c::SerialFieldType::STRING, 0, std::u16string_view(text), {}},
                           c::FieldValueView{c::SerialFieldType::BYTE_ARRAY, 0, {}, std::span<const std::byte>(bytes)}};
    auto second = first;
    second[0].raw = 43;

    struct Row {
        std::u16string_view symbol;
        std::span<const c::FieldValueView> fields;
    };

    const std::array input{Row{u"ALPHA", first}, Row{u"ALPHA", second}};
    const auto batch = c::detail::SharedRecordPayload::copyBatch(std::span<const Row>(input));
    auto work = liveTurn();
    auto source = p::detail::LocalEventOwner::create(liveLimits(), work);
    REQUIRE(source);
    std::array<p::detail::LocalStreamRow, 2> rows;

    for (std::size_t i = 0; i < rows.size(); ++i) {
        auto payload = c::detail::SharedRecordPayload::row(batch, i);
        rows[i] = {0, schema.recordContext(0), payload->symbol(), payload->fields(), std::move(payload)};
    }

    auto event = source->stream(rows, work, true);
    REQUIRE(event);

    return std::move(*event);
}

struct WarmConsumer : m::MuxConsumer {
    std::vector<std::int64_t> values;
    std::vector<m::OwnedMuxBatch> retained;

    m::BatchAction onBatch(const m::BorrowedMuxBatch &batch) override {
        for (const auto &row : batch.records()) {
            REQUIRE(row.typedValues.size() == 3);
            values.push_back(row.typedValues[0].raw);
        }

        retained.push_back(batch.retain());

        return m::BatchAction::CONTINUE;
    }
};

m::ClientLimits warmClient(bool packed) {
    auto limits = byteClient(1);
    limits.compactRecordArena = packed;
    limits.recordFieldUnits = limits.recordByteUnits = 4096;
    limits.recordArenaBytes = 32768;

    return limits;
}
} // namespace

TEST_CASE("byte STREAM retained same-backing prefixes use incremental warm capacity") {
    struct Geometry {
        std::size_t first, incremental;
    };

    const auto measure = [](bool packed) {
        auto f = warmByteStream();
        auto receiver = std::make_shared<WarmConsumer>();
        auto work = turn();
        auto opened = f.queue.open(warmClient(packed), receiver, work);
        REQUIRE(opened);
        auto handle = std::move(*opened);
        add(f, handle);
        auto event = warmEvent(f.schema);
        work = turn();
        REQUIRE(f.queue.admit(std::move(event), work));
        until(f, [&] {
            return receiver->retained.size() == 1;
        });
        const auto first = f.queue.resources(handle)->recordBytes;
        until(f, [&] {
            return receiver->retained.size() == 2;
        });
        const auto both = f.queue.resources(handle)->recordBytes;
        REQUIRE(both > first);

        return Geometry{first, both - first};
    };
    const auto packedGeometry = measure(true);
    const auto ordinaryGeometry = measure(false);
    bool packed = true, oneShort = false;
    SUBCASE("packed warm suffix fits exact retained capacity") {
    }
    SUBCASE("ordinary warm suffix fits exact retained capacity") {
        packed = false;
    }
    SUBCASE("neither shared representation fits the remaining hard bytes") {
        oneShort = true;
    }
    const auto shape = packed ? packedGeometry : ordinaryGeometry;
    const auto incremental =
        oneShort ? std::min(packedGeometry.incremental, ordinaryGeometry.incremental) - 1 : shape.incremental;
    auto tightLimits = warmClient(packed);
    tightLimits.recordBytes = shape.first + incremental;
    auto healthyLimits = warmClient(packed);
    auto fixtureOwner = std::optional<Fixture>(warmByteStream(tightLimits.recordBytes + healthyLimits.recordBytes));
    auto &f = *fixtureOwner;
    auto tight = std::make_shared<WarmConsumer>();
    auto healthy = std::make_shared<WarmConsumer>();
    auto work = turn();
    auto a = f.queue.open(tightLimits, tight, work);
    REQUIRE(a);
    work = turn();
    auto b = f.queue.open(healthyLimits, healthy, work);
    REQUIRE(b);
    add(f, *a);
    add(f, *b);
    auto event = warmEvent(f.schema);
    auto original = p::detail::SharedRecordAccess::retain(event, event.records().front());
    REQUIRE(original);
    const auto copiedLowerBound =
        original->fields()[1].units->size() * sizeof(char16_t) + original->fields()[2].bytes->size();
    // These independent lower bounds prove that a cold owner or copied row cannot fit the residual.
    REQUIRE(original->residentBytes() > incremental);
    REQUIRE(copiedLowerBound > incremental);
    const auto *firstFields = original->fields().data();
    work = turn();
    REQUIRE(f.queue.admit(std::move(event), work));

    if (oneShort) {
        until(f, [&] {
            return tight->retained.size() == 1 && healthy->retained.size() == 1;
        });

        for (unsigned i = 0; i < 1000 && a->state() != m::QueueClientState::CLOSING; ++i) {
            work = turn();
            allocationAllowance = allocationRequests = 0;
            allocationFault = true;
            auto result = f.queue.progress(work);
            allocationFault = false;
            REQUIRE(result);
            CHECK(allocationRequests == 0);
        }

        REQUIRE(a->state() == m::QueueClientState::CLOSING);
    }

    until(f, [&] {
        return tight->values.size() == 2 || a->terminal().has_value();
    });
    until(f, [&] {
        return healthy->values.size() == 2;
    });
    CHECK(healthy->values == std::vector<std::int64_t>{42, 43});
    CHECK_FALSE(b->terminal());
    REQUIRE(tight->retained.size() >= 1);
    CHECK(tight->retained.front().records().front().typedValues.data() == firstFields);

    if (oneShort) {
        REQUIRE(a->terminal());
        REQUIRE(a->terminal()->primary);
        CHECK(a->terminal()->primary->error == m::QueueError::RESOURCE_LIMIT);
        CHECK(tight->values == std::vector<std::int64_t>{42});
    } else {
        CHECK_FALSE(a->terminal());
        CHECK(tight->values == std::vector<std::int64_t>{42, 43});
        CHECK(f.queue.resources(*a)->recordBytes == tightLimits.recordBytes);
    }

    until(f, [&] {
        return m::detail::QueueScheduleAccess::pendingRecords(f.queue) == 0;
    });
    original.reset();
    fixtureOwner.reset();
    REQUIRE(tight->retained.front().records().front().typedValues[1].units);
    CHECK(tight->retained.front().records().front().typedValues[1].units->size() == 4096);
    CHECK(tight->retained.front().records().front().typedValues[2].bytes->front() == std::byte{0x81});
    std::thread release([batches = std::move(tight->retained)]() mutable {
        batches.clear();
    });
    release.join();
    CHECK(healthy->retained.back().records().front().typedValues[0].raw == 43);
}

TEST_CASE("byte STREAM reuses a finite pool slot only after old generation backing is released") {
    auto f = byteStream(65536, 4 * 1024 * 1024, 2);
    auto stopped = std::make_shared<Recorder>();
    auto healthy = std::make_shared<Recorder>();
    stopped->retain = true;
    auto a = open(f, stopped, byteClient(1));
    auto b = open(f, healthy, byteClient(3));
    addByteKeys(f, a);
    addByteKeys(f, b);
    stopped->action = [&] {
        a.requestStop(m::StopMode::ABORT);
    };
    send(f, {{0, u"ALPHA", 1, 10, 0}, {0, u"BETA", 2, 20, 0}, {0, u"ALPHA", 3, 30, 0}});

    for (unsigned i = 0; i < 20000 && (!a.terminal() || healthy->values.size() != 3); ++i) {
        auto work = turn();
        REQUIRE(f.queue.progress(work));

        if (a.terminal())
            CHECK(m::detail::QueueScheduleAccess::pendingRecords(f.queue) == 0);
    }

    REQUIRE(a.terminal());
    REQUIRE(healthy->values.size() == 3);
    REQUIRE(stopped->retained.size() == 1);
    CHECK(stopped->values == std::vector<std::int64_t>{10});
    CHECK(healthy->values == std::vector<std::int64_t>{10, 20, 30});
    CHECK(m::detail::QueueScheduleAccess::pendingRecords(f.queue) == 0);
    auto old = std::move(stopped->retained.front());
    stopped->retained.clear();
    REQUIRE(old.records().size() == 1);
    CHECK(old.records().front().typedValues[2].raw == 10);
    const auto oldEpoch = old.epoch();
    a = {};
    auto replacement = std::make_shared<Recorder>();
    auto work = turn();
    const auto occupied = f.queue.open(byteClient(1), replacement, work);
    REQUIRE_FALSE(occupied);
    CHECK(occupied.error().error == m::QueueError::RESOURCE_LIMIT);
    CHECK(f.queue.resources().generations == 2);
    // Terminal/source removal does not revoke detached values or their paid generation capacity.
    CHECK(old.records().front().epoch.matches(oldEpoch));
    std::atomic<bool> valid = false;
    std::thread release([batch = std::move(old), &valid]() mutable {
        valid = batch.records().front().typedValues[2].raw == 10;
        batch = {};
    });
    release.join();
    CHECK(valid.load());
    until(f, [&] {
        return f.queue.resources().generations == 1;
    });
    auto fresh = open(f, replacement, byteClient(1));
    addByteKeys(f, fresh);
    CHECK(f.queue.resources().generations == 2);
    CHECK(replacement->values.empty());
    send(f, {{0, u"BETA", 4, 40, 0}});
    until(f, [&] {
        return replacement->values.size() == 1 && healthy->values.size() == 4;
    });
    CHECK(replacement->values == std::vector<std::int64_t>{40});
    CHECK(healthy->values == std::vector<std::int64_t>{10, 20, 30, 40});
    CHECK_FALSE(fresh.terminal());
    CHECK_FALSE(b.terminal());
    f.queue.requestStop(m::StopMode::GRACEFUL);
    until(f, [&] {
        return f.queue.terminal().has_value();
    });
    CHECK(f.queue.terminal()->counts.collectorAcknowledged == 4);
    CHECK(f.queue.terminal()->counts.callbackCompletedRecords == 6);
}

TEST_CASE("byte STREAM ordinary revoke waits for the complete admitted source barrier") {
    auto f = byteStream();
    auto first = std::make_shared<Recorder>();
    auto healthy = std::make_shared<Recorder>();
    auto a = open(f, first, byteClient(1));
    auto b = open(f, healthy, byteClient(3));
    addByteKeys(f, a);
    addByteKeys(f, b);
    send(f, {{0, u"ALPHA", 1, 10, 0}, {0, u"BETA", 2, 20, 0}, {0, u"ALPHA", 3, 30, 0}});
    until(f, [&] {
        return first->values.size() == 1;
    });
    REQUIRE(m::detail::QueueScheduleAccess::pendingRecords(f.queue) == 3);
    REQUIRE(healthy->values.empty());
    auto submit = submitTurn();
    auto revoked = a.clear(submit);
    REQUIRE(revoked);
    REQUIRE_FALSE(revoked->result());

    for (unsigned i = 0; i < 20000 && m::detail::QueueScheduleAccess::pendingRecords(f.queue); ++i) {
        CHECK_FALSE(revoked->result());
        auto work = turn();
        REQUIRE(f.queue.progress(work));

        if (m::detail::QueueScheduleAccess::pendingRecords(f.queue))
            CHECK_FALSE(revoked->result());
    }

    REQUIRE(m::detail::QueueScheduleAccess::pendingRecords(f.queue) == 0);
    CHECK_FALSE(revoked->result());
    until(f, [&] {
        return revoked->result().has_value();
    });
    REQUIRE(revoked->result()->status == m::CommandStatus::APPLIED);
    CHECK(first->values == std::vector<std::int64_t>{10, 20, 30});
    until(f, [&] {
        return healthy->values.size() == 3;
    });
    CHECK(healthy->values == std::vector<std::int64_t>{10, 20, 30});
    send(f, {{0, u"ALPHA", 4, 40, 0}});
    until(f, [&] {
        return healthy->values.size() == 4;
    });
    CHECK(first->values == std::vector<std::int64_t>{10, 20, 30});
    addByteKeys(f, a);
    CHECK(first->values == std::vector<std::int64_t>{10, 20, 30});
    send(f, {{0, u"ALPHA", 5, 50, 0}});
    until(f, [&] {
        return first->values.size() == 4 && healthy->values.size() == 5;
    });
    CHECK(first->values == std::vector<std::int64_t>{10, 20, 30, 50});
    CHECK(healthy->values == std::vector<std::int64_t>{10, 20, 30, 40, 50});
    CHECK_FALSE(a.terminal());
    CHECK_FALSE(b.terminal());
}

namespace {
using WarmPayload = std::shared_ptr<const c::detail::SharedRecordPayload>;

WarmPayload warmBacking(std::int64_t value) {
    const std::u16string text(4096, u'w');
    const std::vector<std::byte> bytes(4096, std::byte{0x81});
    const std::array fields{
        c::FieldValueView{c::SerialFieldType::COMPACT_INT, value, {}, {}},
        c::FieldValueView{c::SerialFieldType::STRING, 0, std::u16string_view(text), {}},
        c::FieldValueView{c::SerialFieldType::BYTE_ARRAY, 0, {}, std::span<const std::byte>(bytes)}};

    struct Row {
        std::u16string_view symbol;
        std::span<const c::FieldValueView> fields;
    };

    const std::array rows{Row{u"ALPHA", fields}};
    auto batch = c::detail::SharedRecordPayload::copyBatch(std::span<const Row>(rows));

    return c::detail::SharedRecordPayload::row(batch, 0);
}

/** Distinct move-only events may alias the same immutable backing in one native origin. */
p::LiveEvent warmAliases(const c::LocalSchema &schema, p::detail::LocalEventOwner &source,
                         std::initializer_list<WarmPayload> payloads) {
    std::vector<p::detail::LocalStreamRow> rows;

    for (const auto &payload : payloads)
        rows.push_back({0, schema.recordContext(0), payload->symbol(), payload->fields(), payload});

    auto work = liveTurn();
    auto event = source.stream(rows, work, true);
    REQUIRE(event);

    return std::move(*event);
}

struct PausedWarmConsumer : WarmConsumer {
    bool pause = true;

    m::BatchAction onBatch(const m::BorrowedMuxBatch &batch) override {
        WarmConsumer::onBatch(batch);

        return pause ? m::BatchAction::PAUSE : m::BatchAction::CONTINUE;
    }
};

void admitWarm(Fixture &f, p::LiveEvent event) {
    for (unsigned i = 0; i < 20000; ++i) {
        auto work = turn();
        auto admitted = f.queue.admit(std::move(event), work);

        if (admitted)
            return;

        REQUIRE(admitted.error().error == m::QueueError::BUSY);
        REQUIRE(f.queue.progressWithoutCallbacks(work));
    }

    FAIL("warm source did not become ready");
}

void queueWarm(Fixture &f, m::MuxHandle &handle, std::size_t rows) {
    for (unsigned i = 0; i < 20000; ++i) {
        if (handle.terminal() || (f.queue.resources(handle)->queuedRecords == rows &&
                                  m::detail::QueueScheduleAccess::pendingRecords(f.queue) == 0))
            return;

        auto work = turn();
        REQUIRE(f.queue.progressWithoutCallbacks(work));
    }

    FAIL("warm source prefix did not finish");
}

/** Stop on selection WORK before any client candidate; the already prepared offer remains stable. */
void prepareWarm(Fixture &f) {
    for (unsigned i = 0; i < 20000; ++i) {
        auto work = turn();
        work.interest.visits = 0;
        auto result = f.queue.progressWithoutCallbacks(work);

        if (!result) {
            REQUIRE(result.error().error == m::QueueError::WORK_LIMIT);

            return;
        }
    }

    FAIL("warm offer did not reach selection");
}

struct WarmRunGeometry {
    std::size_t retained, one, both, ordinary;
};

WarmRunGeometry warmRunGeometry() {
    WarmRunGeometry result{};

    for (bool combined : {false, true}) {
        auto f = warmByteStream(4 * 1024 * 1024, 65536);
        auto consumer = std::make_shared<PausedWarmConsumer>();
        auto limits = warmClient(true);
        limits.batchRecordBytes = 65536;
        auto handle = open(f, consumer, limits);
        add(f, handle);
        auto work = liveTurn();
        auto source = p::detail::LocalEventOwner::create(liveLimits(), work);
        REQUIRE(source);
        const auto first = warmBacking(42), second = warmBacking(43);
        admitWarm(f, warmAliases(f.schema, *source, {second}));
        until(f, [&] {
            return consumer->retained.size() == 1;
        });
        queueWarm(f, handle, 0);
        result.retained = f.queue.resources(handle)->recordBytes;
        admitWarm(f,
                  combined ? warmAliases(f.schema, *source, {first, second}) : warmAliases(f.schema, *source, {first}));
        queueWarm(f, handle, combined ? 2 : 1);
        REQUIRE_FALSE(handle.terminal());
        (combined ? result.both : result.one) = f.queue.resources(handle)->recordBytes;
    }

    auto ordinary = warmByteStream();
    auto consumer = std::make_shared<WarmConsumer>();
    auto handle = open(ordinary, consumer, warmClient(false));
    add(ordinary, handle);
    admitWarm(ordinary, warmEvent(ordinary.schema));
    until(ordinary, [&] {
        return consumer->retained.size() == 1;
    });
    const auto first = ordinary.queue.resources(handle)->recordBytes;
    until(ordinary, [&] {
        return consumer->retained.size() == 2;
    });
    result.ordinary = ordinary.queue.resources(handle)->recordBytes - first;

    return result;
}
} // namespace

TEST_CASE("byte STREAM plans cold and retained warm backings in one paid range") {
    const auto geometry = warmRunGeometry();
    REQUIRE(geometry.both > geometry.one);
    const auto residual = geometry.both - geometry.one;
    // A false first-only Run cannot be repaired by an ordinary shared record or a copied second row.
    REQUIRE(residual < geometry.ordinary);
    REQUIRE(residual < 4096 * sizeof(char16_t) + 4096);
    int displaced = 0;
    bool oneShort = false;
    SUBCASE("the same ledger retains the warm second backing") {
    }
    SUBCASE("another Mux retains the global weak hint") {
        displaced = 1;
    }
    SUBCASE("another Mux releases the global weak hint") {
        displaced = 2;
    }
    SUBCASE("one byte below every available representation is real pressure") {
        oneShort = true;
    }
    auto f = std::optional<Fixture>(warmByteStream(geometry.both - oneShort, 65536));
    auto consumer = std::make_shared<PausedWarmConsumer>();
    auto limits = warmClient(true);
    limits.recordBytes = geometry.both - oneShort;
    limits.batchRecordBytes = 65536;
    auto handle = open(*f, consumer, limits);
    REQUIRE(f->queue.resources(handle)->queueSlots == 1);
    add(*f, handle);
    auto work = liveTurn();
    auto created = p::detail::LocalEventOwner::create(liveLimits(), work);
    REQUIRE(created);
    auto source = std::optional<p::detail::LocalEventOwner>(std::move(*created));
    auto first = warmBacking(42), second = warmBacking(43);
    const auto *firstFields = first->fields().data(), *secondFields = second->fields().data();
    admitWarm(*f, warmAliases(f->schema, *source, {second}));
    until(*f, [&] {
        return consumer->retained.size() == 1;
    });
    queueWarm(*f, handle, 0);
    CHECK(f->queue.resources(handle)->recordBytes == geometry.retained);
    std::optional<Fixture> peer;
    auto other = std::make_shared<WarmConsumer>();

    if (displaced) {
        peer.emplace(warmByteStream());
        auto q = queueLimits();
        q.clients = 2;
        q.sourceRecords = q.routeRecords = q.batchRecords = q.cleanupRecords = q.dataItems = q.batchOwners = 0;
        q.resourcePolicy = m::QueueByteResourcePolicy{65536, 512};
        auto create = turn();
        auto queue = m::MuxQueue::createStream(f->schema, muxLimits(), desiredLimits(),
                                               {0, 0, 4 * 1024 * 1024, 8 * 1024 * 1024, s::StreamByteResourcePolicy{}},
                                               q, create);
        REQUIRE(queue);
        peer->schema = f->schema;
        peer->queue = std::move(*queue);
        auto b = open(*peer, other, warmClient(true));
        add(*peer, b);
        admitWarm(*peer, warmAliases(f->schema, *source, {second}));
        until(*peer, [&] {
            return other->retained.size() == 1;
        });
        queueWarm(*peer, b, 0);

        if (displaced == 2) {
            other->retained.clear();
            CHECK(peer->queue.resources().recordBytes == 0);
        }
    }

    admitWarm(*f, warmAliases(f->schema, *source, {first, second}));
    queueWarm(*f, handle, 2);

    if (oneShort) {
        until(*f, [&] {
            return handle.terminal().has_value();
        });
        REQUIRE(handle.terminal()->primary);
        CHECK(handle.terminal()->primary->error == m::QueueError::RESOURCE_LIMIT);
        CHECK(consumer->values == std::vector<std::int64_t>{43});
    } else {
        REQUIRE_FALSE(handle.terminal());
        CHECK(f->queue.resources(handle)->queuedRecords == 2);
        CHECK(f->queue.resources(handle)->recordBytes == geometry.both);
        consumer->pause = false;
        REQUIRE(handle.requestResume() == m::ControlAdmission::RECORDED);
        until(*f, [&] {
            return consumer->values.size() == 3;
        });
        CHECK(consumer->values == std::vector<std::int64_t>{43, 42, 43});
        REQUIRE(consumer->retained.size() == 2);
        REQUIRE(consumer->retained.back().records().size() == 2);
        CHECK(consumer->retained.back().records()[0].typedValues.data() == firstFields);
        CHECK(consumer->retained.back().records()[1].typedValues.data() == secondFields);
    }

    source.reset();
    first.reset();
    second.reset();
    peer.reset();
    f.reset();
    REQUIRE(consumer->retained.front().records()[0].typedValues.data() == secondFields);
    CHECK(consumer->retained.front().records()[0].typedValues[1].units->size() == 4096);
    CHECK(consumer->retained.front().records()[0].typedValues[2].bytes->front() == std::byte{0x81});
    auto old = std::move(consumer->retained.front());
    std::thread release([batch = std::move(old)]() mutable {
        batch = {};
    });
    release.join();

    if (!oneShort)
        CHECK(consumer->retained.back().records()[1].typedValues[0].raw == 43);
}

TEST_CASE("byte STREAM cold backing prepays all configured client slots before allocation") {
    std::array<std::size_t, 2> charged{};
    std::size_t scenario = 0;

    for (const auto registrations : {2U, 4U}) {
        auto f = warmByteStream(4 * 1024 * 1024, 65536, registrations);
        auto consumer = std::make_shared<WarmConsumer>();
        auto handle = open(f, consumer, warmClient(true));
        add(f, handle);
        auto create = liveTurn();
        auto source = p::detail::LocalEventOwner::create(liveLimits(), create);
        REQUIRE(source);
        admitWarm(f, warmAliases(f.schema, *source, {warmBacking(42)}));
        prepareWarm(f);
        const auto before = f.queue.resources();
        auto work = turn();
        const auto initial = work.visits;
        allocationAllowance = allocationRequests = 0;
        allocationWork = &work;
        allocationFault = true;
        const auto failed = f.queue.progressWithoutCallbacks(work);
        allocationFault = false;
        allocationWork = nullptr;
        REQUIRE_FALSE(failed);
        REQUIRE(failed.error().error == m::QueueError::ALLOCATION_FAILURE);
        REQUIRE(allocationRequests == 1);
        charged[scenario++] = initial - allocationVisits;
        work = turn();
        work.visits = initial - allocationVisits - 1;
        allocationAllowance = allocationRequests = 0;
        allocationFault = true;
        const auto limited = f.queue.progressWithoutCallbacks(work);
        allocationFault = false;
        REQUIRE_FALSE(limited);
        CHECK(limited.error().error == m::QueueError::WORK_LIMIT);
        CHECK(allocationRequests == 0);
        CHECK(f.queue.resources().recordBytes == before.recordBytes);
        CHECK(f.queue.resources(handle)->recordBytes == 0);
        CHECK(f.queue.resources(handle)->queuedRecords == 0);
        CHECK(m::detail::QueueScheduleAccess::pendingRecords(f.queue) == 1);
        until(f, [&] {
            return consumer->values.size() == 1;
        });
        CHECK(consumer->values == std::vector<std::int64_t>{42});
    }

    // Existing watermark arbitration visits each client once; cache initialization and disposal add two visits.
    constexpr std::size_t ADDED_CLIENTS = 4 - 2;
    CHECK(charged[1] - charged[0] == ADDED_CLIENTS + 2 * ADDED_CLIENTS);
}

TEST_CASE("byte STREAM multi-backing plan rolls back every node lease and final range request") {
    // Each cold group requests owner/control, configured cache array, index node and client lease.
    // The final Run requests its control and two exact arrays only after both groups are pinned.
    constexpr std::size_t COLD_GROUP_REQUESTS = 4;
    constexpr std::size_t RUN_REQUESTS = 3;

    for (std::size_t failure = 0; failure < 2 * COLD_GROUP_REQUESTS + RUN_REQUESTS; ++failure) {
        INFO("allocation boundary=", failure);
        auto f = warmByteStream(4 * 1024 * 1024, 65536);
        auto consumer = std::make_shared<WarmConsumer>();
        auto handle = open(f, consumer, warmClient(true));
        add(f, handle);
        auto create = liveTurn();
        auto source = p::detail::LocalEventOwner::create(liveLimits(), create);
        REQUIRE(source);
        admitWarm(f, warmAliases(f.schema, *source, {warmBacking(42), warmBacking(43)}));
        prepareWarm(f);
        const auto before = f.queue.resources();
        const auto client = f.queue.resources(handle);
        auto work = turn();
        allocationAllowance = failure;
        allocationRequests = 0;
        recordQuotaProbe = &f.queue;
        observedRecordPeak = 0;
        allocationFault = true;
        const auto failed = f.queue.progressWithoutCallbacks(work);
        allocationFault = false;
        recordQuotaProbe = nullptr;
        REQUIRE_FALSE(failed);
        CHECK(failed.error().error == m::QueueError::ALLOCATION_FAILURE);
        CHECK(allocationRequests == failure + 1);

        if (failure >= COLD_GROUP_REQUESTS)
            CHECK(observedRecordPeak > before.recordBytes);

        CHECK(f.queue.resources().recordBytes == before.recordBytes);
        CHECK(f.queue.resources().dataItems == before.dataItems);
        CHECK(f.queue.resources(handle)->recordBytes == client->recordBytes);
        CHECK(f.queue.resources(handle)->recordOwners == client->recordOwners);
        CHECK(f.queue.resources(handle)->queuedRecords == 0);
        CHECK(m::detail::QueueScheduleAccess::pendingRecords(f.queue) == 2);
        CHECK(consumer->values.empty());
        until(f, [&] {
            return consumer->values.size() == 2;
        });
        CHECK(consumer->values == std::vector<std::int64_t>{42, 43});
        consumer->retained.clear();
        CHECK(f.queue.resources().recordBytes == 0);
        CHECK_FALSE(handle.terminal());
    }
}

TEST_CASE("byte STREAM index node allocation permits new_handler to release a previous owner") {
    auto f = warmByteStream(4 * 1024 * 1024, 65536);
    auto consumer = std::make_shared<WarmConsumer>();
    auto handle = open(f, consumer, warmClient(true));
    add(f, handle);
    auto create = liveTurn();
    auto source = p::detail::LocalEventOwner::create(liveLimits(), create);
    REQUIRE(source);
    admitWarm(f, warmAliases(f.schema, *source, {warmBacking(41)}));
    until(f, [&] {
        return consumer->retained.size() == 1;
    });
    queueWarm(f, handle, 0);
    REQUIRE(f.queue.resources(handle)->recordBytes > 0);
    admitWarm(f, warmAliases(f.schema, *source, {warmBacking(42)}));
    prepareWarm(f);

    struct HandlerGuard {
        std::new_handler previous;

        HandlerGuard(std::vector<m::OwnedMuxBatch> &batches)
            : previous(std::set_new_handler(+[] {
                  handlerReleased = true;
                  handlerBatches->clear();
              })) {
            handlerBatches = &batches;
            handlerReleased = false;
            handlerRequests = 0;
            // Cold owner/control and cache-array requests precede the exact prepared index node.
            handlerRequest = 3;
        }

        ~HandlerGuard() {
            handlerRequest = 0;
            handlerBatches = nullptr;
            std::set_new_handler(previous);
        }
    };

    auto work = turn();
    const auto step = [&] {
        HandlerGuard guard(consumer->retained);

        return f.queue.progressWithoutCallbacks(work);
    }();
    REQUIRE(step);
    CHECK(handlerReleased);
    CHECK(consumer->retained.empty());
    CHECK(f.queue.resources(handle)->queuedRecords == 1);
    until(f, [&] {
        return consumer->values.size() == 2;
    });
    CHECK(consumer->values == std::vector<std::int64_t>{41, 42});
    consumer->retained.clear();
    CHECK(f.queue.resources().recordBytes == 0);
}

TEST_CASE("byte STREAM comparator WORK rolls back a prepared index node outside its lock") {
    bool releasePrevious = false;
    SUBCASE("all previous reservations remain unchanged") {
    }
    SUBCASE("node failure cleanup releases the previous owner reentrantly") {
        releasePrevious = true;
    }
    auto f = warmByteStream(4 * 1024 * 1024, 65536);
    auto consumer = std::make_shared<WarmConsumer>();
    auto handle = open(f, consumer, warmClient(true));
    add(f, handle);
    auto create = liveTurn();
    auto source = p::detail::LocalEventOwner::create(liveLimits(), create);
    REQUIRE(source);
    admitWarm(f, warmAliases(f.schema, *source, {warmBacking(41)}));
    until(f, [&] {
        return consumer->retained.size() == 1;
    });
    queueWarm(f, handle, 0);
    const auto before = f.queue.resources().recordBytes;
    const auto clientBefore = f.queue.resources(handle)->recordBytes;
    admitWarm(f, warmAliases(f.schema, *source, {warmBacking(42)}));
    prepareWarm(f);
    auto work = turn();
    const auto initial = work.visits;
    // Fail exactly at node preparation to observe paid work immediately before authoritative insertion.
    allocationAllowance = 2;
    allocationRequests = 0;
    allocationVisitRequest = 3;
    allocationWork = &work;
    allocationFault = true;
    const auto measured = f.queue.progressWithoutCallbacks(work);
    allocationFault = false;
    allocationWork = nullptr;
    allocationVisitRequest = 1;
    REQUIRE_FALSE(measured);
    REQUIRE(measured.error().error == m::QueueError::ALLOCATION_FAILURE);
    REQUIRE(allocationRequests == 3);
    REQUIRE(f.queue.resources().recordBytes == before);
    work = turn();
    work.visits = initial - allocationVisits;
    allocationAllowance = std::numeric_limits<std::size_t>::max();
    allocationRequests = 0;
    handlerBatches = &consumer->retained;
    handlerReleased = false;
    releaseOnRequest = releasePrevious ? 3 : 0;
    allocationFault = true;
    const auto failed = f.queue.progressWithoutCallbacks(work);
    allocationFault = false;
    releaseOnRequest = 0;
    releaseOnDelete = nullptr;
    handlerBatches = nullptr;
    REQUIRE_FALSE(failed);
    CHECK(failed.error().error == m::QueueError::WORK_LIMIT);
    CHECK(allocationRequests == 3);
    CHECK(handlerReleased == releasePrevious);
    CHECK(f.queue.resources().recordBytes == (releasePrevious ? 0 : before));
    CHECK(f.queue.resources(handle)->recordBytes == (releasePrevious ? 0 : clientBefore));
    CHECK(f.queue.resources(handle)->queuedRecords == 0);
    CHECK(m::detail::QueueScheduleAccess::pendingRecords(f.queue) == 1);
    CHECK(consumer->values == std::vector<std::int64_t>{41});
    until(f, [&] {
        return consumer->values.size() == 2;
    });
    CHECK(consumer->values == std::vector<std::int64_t>{41, 42});
    consumer->retained.clear();
    CHECK(f.queue.resources().recordBytes == 0);
}

TEST_CASE("byte STREAM index discovery tolerates concurrent final release of the previous alias") {
    auto f = warmByteStream(4 * 1024 * 1024, 65536);
    auto consumer = std::make_shared<WarmConsumer>();
    auto handle = open(f, consumer, warmClient(true));
    add(f, handle);
    auto create = liveTurn();
    auto source = p::detail::LocalEventOwner::create(liveLimits(), create);
    REQUIRE(source);
    const auto backing = warmBacking(43);
    const auto *fields = backing->fields().data();
    admitWarm(f, warmAliases(f.schema, *source, {backing}));
    until(f, [&] {
        return consumer->retained.size() == 1;
    });
    queueWarm(f, handle, 0);
    constexpr std::size_t RELEASE_ROUNDS = 32;

    for (std::size_t round = 0; round < RELEASE_ROUNDS; ++round) {
        // The batch hint is optional; clearing it forces authoritative per-ledger discovery.
        backing->queueAccounting().store({});
        admitWarm(f, warmAliases(f.schema, *source, {backing}));
        prepareWarm(f);
        auto previous = std::move(consumer->retained);
        std::atomic<bool> start = false;
        std::thread release([batches = std::move(previous), &start]() mutable {
            while (!start.load(std::memory_order_acquire))
                std::this_thread::yield();

            batches.clear();
        });
        auto work = turn();
        start.store(true, std::memory_order_release);
        const auto step = f.queue.progressWithoutCallbacks(work);
        release.join();
        REQUIRE(step);
        REQUIRE(f.queue.resources(handle)->queuedRecords == 1);
        until(f, [&] {
            return consumer->values.size() == round + 2;
        });
        queueWarm(f, handle, 0);
        REQUIRE(consumer->retained.size() == 1);
        CHECK(consumer->retained.front().records()[0].typedValues.data() == fields);
        CHECK_FALSE(handle.terminal());
    }

    CHECK(consumer->values == std::vector<std::int64_t>(RELEASE_ROUNDS + 1, 43));
    consumer->retained.clear();
    CHECK(f.queue.resources().recordBytes == 0);
    CHECK(f.queue.resources().dataItems == 0);
}

TEST_CASE("byte STREAM receive admission includes index node in complete range capacity") {
    const auto measure = [](bool sharing) {
        auto f = byteStream();
        auto receiver = std::make_shared<Recorder>();
        receiver->retain = true;
        auto limits = byteClient(2);
        limits.batchRecordBytes = sharing ? 65536 : 1;
        auto handle = open(f, receiver, limits);
        add(f, handle);
        send(f, {{0, u"ALPHA", 1, 10, 0}, {0, u"ALPHA", 2, 11, 0}}, true);
        queueWarm(f, handle, 2);
        REQUIRE_FALSE(handle.terminal());
        const auto bytes = f.queue.resources(handle)->recordBytes;
        until(f, [&] {
            return receiver->values.size() == 2;
        });
        CHECK(receiver->values == std::vector<std::int64_t>{10, 11});

        return bytes;
    };
    const auto shared = measure(true), copied = measure(false);
    REQUIRE(copied < shared);
    bool oneShort = false;
    SUBCASE("exact complete shared owner and both row controls fit") {
    }
    SUBCASE("consumer one byte short copies both selected rows") {
        oneShort = true;
    }
    const auto capacity = shared - oneShort;
    REQUIRE(copied <= capacity);
    auto f = byteStream();
    auto receiver = std::make_shared<Recorder>();
    receiver->retain = receiver->pause = true;
    auto limits = byteClient(2);
    limits.recordBytes = capacity;
    limits.batchRecordBytes = 65536;
    auto handle = open(f, receiver, limits);
    add(f, handle);
    const Input rows[]{{0, u"ALPHA", 1, 10, 0}, {0, u"ALPHA", 2, 11, 0}};
    auto event = admit(f.live, data(rows, 15));
    auto original = p::detail::SharedRecordAccess::retain(event, event.records().front());
    REQUIRE(original);
    REQUIRE(original->selectionSensitive());
    admitWarm(f, std::move(event));
    until(f, [&] {
        return receiver->values.size() == 2 || handle.terminal().has_value();
    });
    REQUIRE_FALSE(handle.terminal());
    CHECK(receiver->values == std::vector<std::int64_t>{10, 11});
    REQUIRE(receiver->retained.size() == 1);
    REQUIRE(receiver->retained.front().records().size() == 2);
    const auto &delivered = receiver->retained.front().records();
    CHECK((delivered[0].typedValues.data() == original->fields().data()) == !oneShort);
    CHECK((delivered[0].symbol.data() == original->symbol().data()) == !oneShort);
    CHECK(f.queue.resources(handle)->recordBytes == (oneShort ? copied : shared));
    receiver->retained.clear();
    CHECK(f.queue.resources(handle)->recordBytes == 0);
    CHECK(f.queue.resources().recordBytes == 0);
}

TEST_CASE("byte STREAM packed field shape and arena geometry both require prepaid visits") {
    auto f = warmByteStream(4 * 1024 * 1024, 65536);
    auto receiver = std::make_shared<WarmConsumer>();
    auto handle = open(f, receiver, warmClient(true));
    add(f, handle);
    auto create = liveTurn();
    auto source = p::detail::LocalEventOwner::create(liveLimits(), create);
    REQUIRE(source);
    const auto payload = warmBacking(42);
    admitWarm(f, warmAliases(f.schema, *source, {payload}));
    prepareWarm(f);

    for (bool exact : {false, true}) {
        auto work = turn();
        work.fields = 2 * payload->fields().size() - !exact;
        allocationAllowance = allocationRequests = 0;
        allocationFault = true;
        const auto result = f.queue.progressWithoutCallbacks(work);
        allocationFault = false;
        REQUIRE_FALSE(result);
        CHECK(result.error().error == (exact ? m::QueueError::ALLOCATION_FAILURE : m::QueueError::WORK_LIMIT));
        CHECK(allocationRequests == (exact ? 1 : 0));
        CHECK(f.queue.resources().recordBytes == 0);
        CHECK(f.queue.resources(handle)->recordBytes == 0);
        CHECK(f.queue.resources(handle)->queuedRecords == 0);
        CHECK(m::detail::QueueScheduleAccess::pendingRecords(f.queue) == 1);
    }

    until(f, [&] {
        return receiver->values.size() == 1;
    });
    CHECK(receiver->values == std::vector<std::int64_t>{42});
    receiver->retained.clear();
    CHECK(f.queue.resources().recordBytes == 0);
}

namespace {
/** Internal preparation witness: preparation owns no delivery completion. */
struct PreOfferWitness : m::detail::QueuePreOffer {
    std::size_t attempts = 0, aborts = 0, armed = 0;
    std::size_t occupied = 2;
    bool workRefusal = false;
    bool current = true;
    std::vector<std::vector<std::int64_t>> candidates;
    std::vector<std::vector<c::DeliveryProjectionMask>> masks;
    std::function<void()> duringPreparation;
    std::mutex fenceMutex;
    std::vector<std::size_t> backingBytes;

    std::expected<bool, m::QueueFailure> prepare(const m::detail::QueuePreOfferSelection &selection,
                                                 m::QueueWork &) override {
        ++attempts;
        backingBytes.push_back(selection.backingBytes());
        std::vector<std::int64_t> values;
        std::vector<c::DeliveryProjectionMask> projections;

        for (const auto &record : selection.records()) {
            values.push_back(record.typedValues[2].raw);
            projections.push_back(record.projections.mask);
        }

        for (std::size_t index = 0; index < selection.rangeCount(); ++index) {
            const auto range = selection.range(index);

            for (const auto &row : range.rows) {
                values.push_back(row.payload->fields()[2].raw);
                projections.push_back(range.selection);
            }
        }

        candidates.push_back(std::move(values));
        masks.push_back(std::move(projections));

        if (duringPreparation) {
            duringPreparation();
        }

        if (workRefusal) {
            workRefusal = false;

            return std::unexpected(m::QueueFailure{m::QueueError::WORK_LIMIT, {}});
        }

        return attempts > occupied;
    }

    void commit(m::detail::QueuePreOfferCommit &token) noexcept override {
        std::lock_guard lock(fenceMutex);

        if (current && token.consume()) {
            ++armed;
            CHECK_FALSE(token.consume());
        }
    }

    void abort() noexcept override {
        ++aborts;
    }
};

/** One predicate representation for exact callback counters across the prefix scenarios. */
std::function<bool()> reaches(const std::size_t &counter, std::size_t value) {
    return [&counter, value] {
        return counter == value;
    };
}

/** Drive the actual reseal and keep the legacy witness's complete candidate observations. */
struct PrefixWitness : PreOfferWitness {
    std::function<std::size_t(std::size_t, m::QueueWork &)> accept;
    bool limitReseal = false;
    std::size_t reservedVisits = 0;
    std::vector<std::size_t> rangeCounts;
    std::vector<std::size_t> viewCounts;

    std::expected<std::size_t, m::QueueFailure> preparePrefix(const m::detail::QueuePreOfferSelection &selection,
                                                              m::QueueWork &work) override {
        const auto ready = prepare(selection, work);

        if (!ready)
            return std::unexpected(ready.error());

        rangeCounts.push_back(selection.rangeCount());
        viewCounts.push_back(selection.records().size());

        const auto rows = *ready ? accept(selection.size(), work) : 0;

        if (limitReseal) {
            const auto allowance = selection.resealWork(rows).value();
            reservedVisits = allowance.visits;
            work.visits = allowance.visits;
            work.bytes = allowance.bytes;
        }

        return rows;
    }
};

/** Same final observation through ordinary and compact publisher callbacks. */
struct PreOfferRecorder : m::detail::PublisherStreamConsumer {
    std::vector<std::int64_t> values;
    std::size_t calls = 0, completions = 0;
    std::function<void()> duringCallback;

    explicit PreOfferRecorder(std::shared_ptr<c::detail::DeliveryStatisticsState> statistics)
        : PublisherStreamConsumer(std::move(statistics)) {
    }

    m::BatchAction onBatch(const m::BorrowedMuxBatch &batch) override {
        ++calls;

        if (duringCallback) {
            duringCallback();
        }

        std::size_t weight = 0;

        for (const auto &record : batch.records()) {
            values.push_back(record.typedValues[2].raw);
            weight += record.projections.count();
        }

        deliveryStatistics()->update([&](auto &value) {
            value.inFlightEvents -= weight;
            value.deliveredEvents.add(weight);
        });
        ++completions;

        return m::BatchAction::CONTINUE;
    }

    m::BatchAction onStreamRanges(m::detail::PublisherStreamBatch batch) override {
        ++calls;

        if (duringCallback) {
            duringCallback();
        }

        std::size_t weight = 0;
        std::size_t rows = 0;

        for (std::size_t index = 0; rows < batch.size(); ++index) {
            const auto range = batch.range(index);
            rows += range.rows.size();

            for (const auto &row : range.rows) {
                values.push_back(row.payload->fields()[2].raw);
                weight += static_cast<std::size_t>(std::popcount(range.selection));
            }
        }

        deliveryStatistics()->update([&](auto &value) {
            value.inFlightEvents -= weight;
            value.deliveredEvents.add(weight);
        });
        ++completions;

        return m::BatchAction::CONTINUE;
    }
};
} // namespace

TEST_CASE("pre-offer retries preserve the exact ordinary and packed FIFO until one commit") {
    bool packed = false;
    SUBCASE("ordinary generic FIFO") {
    }
    SUBCASE("packed STREAM FIFO") {
        packed = true;
    }
    auto f = byteStream();
    auto statistics = std::make_shared<c::detail::DeliveryStatisticsState>();
    auto recorder = std::make_shared<PreOfferRecorder>(statistics);
    auto limits = byteClient(4);
    limits.batchRecordBytes = limits.recordBytes;
    auto work = turn();
    auto opened = packed ? m::detail::QueueScheduleAccess::openPublisherStream(f.queue, limits, recorder, work)
                         : f.queue.open(limits, recorder, work);
    REQUIRE(opened);
    auto handle = std::move(*opened);
    const std::array desired{
        c::SubscriptionRequest{{f.schema.recordContext(0), u"ALPHA"}, {}, c::ALL_DELIVERY_PROJECTIONS},
        c::SubscriptionRequest{{f.schema.recordContext(0), u"BETA"}, {}, c::ALL_DELIVERY_PROJECTIONS}};
    auto submission = submitTurn();
    auto ticket = handle.replace(desired, submission);
    REQUIRE(ticket);
    until(f, [&] {
        return ticket->result().has_value() && handle.state() == m::QueueClientState::ACTIVE;
    });
    auto preparation = std::make_shared<PreOfferWitness>();
    REQUIRE(m::detail::QueueScheduleAccess::setPreOffer(f.queue, handle, preparation));
    recorder->duringCallback = [&] {
        REQUIRE(preparation->fenceMutex.try_lock());
        preparation->fenceMutex.unlock();
        CHECK(preparation->armed == 1);
        CHECK(statistics->snapshot().inFlightEvents == 10);
    };
    preparation->duringPreparation = [&] {
        CHECK(f.queue.resources(handle)->queuedRecords == 2);
        CHECK(statistics->snapshot().pendingEvents == 10);
        CHECK(statistics->snapshot().inFlightEvents == 0);
        auto recursiveWork = turn();
        const auto recursive = f.queue.progress(recursiveWork);
        REQUIRE_FALSE(recursive);
        CHECK(recursive.error().error == m::QueueError::REENTRANT);
        const auto replaceHook = m::detail::QueueScheduleAccess::setPreOffer(f.queue, handle, {});
        REQUIRE_FALSE(replaceHook);
        CHECK(replaceHook.error().error == m::QueueError::REENTRANT);
    };

    if (packed) {
        submitEvent(f, flatEvent(f.schema), true);
    } else {
        send(f, {{0, u"ALPHA", 1, 10, 0}, {0, u"BETA", 2, 20, 0}}, true);
    }

    until(f, [&] {
        return preparation->attempts == 2;
    });
    const auto queued = f.queue.resources(handle);
    REQUIRE(queued);
    CHECK(queued->queuedRecords == 2);
    CHECK(preparation->aborts == 2);
    CHECK(preparation->armed == 0);
    CHECK(statistics->snapshot().inFlightEvents == 0);
    CHECK(recorder->calls == 0);

    REQUIRE(preparation->candidates.size() == 2);
    CHECK(preparation->candidates[0] == preparation->candidates[1]);
    CHECK(preparation->masks[0] == preparation->masks[1]);
    CHECK(preparation->masks[0] ==
          std::vector<c::DeliveryProjectionMask>{c::ALL_DELIVERY_PROJECTIONS, c::ALL_DELIVERY_PROJECTIONS});
    CHECK(preparation->backingBytes[0] == preparation->backingBytes[1]);
    CHECK(preparation->backingBytes[0] > queued->recordBytes);
    CHECK(f.queue.resources(handle)->batchBytes == 0);
    preparation->workRefusal = true;
    bool refused = false;

    for (unsigned attempt = 0; attempt < 100 && !refused; ++attempt) {
        work = turn();
        const auto result = f.queue.progress(work);
        refused = !result && result.error().error == m::QueueError::WORK_LIMIT;
        REQUIRE((result || refused));
    }

    REQUIRE(refused);
    CHECK(f.queue.resources(handle)->queuedRecords == 2);
    CHECK(preparation->armed == 0);
    CHECK(statistics->snapshot().inFlightEvents == 0);
    until(f, [&] {
        return recorder->calls == 1;
    });
    CHECK(preparation->armed == 1);
    CHECK(preparation->aborts == 3);
    CHECK(preparation->candidates.front() == preparation->candidates.back());
    CHECK(recorder->values == (packed ? std::vector<std::int64_t>{10, 10} : std::vector<std::int64_t>{10, 20}));
    CHECK(f.queue.resources(handle)->queuedRecords == 0);
    CHECK(statistics->snapshot().pendingEvents == 0);
    CHECK(statistics->snapshot().inFlightEvents == 0);
    CHECK(recorder->completions == 1);
}

TEST_CASE("pre-offer physical prefix reseals ordinary views and shared STREAM slices before one consume") {
    enum class Storage { ORDINARY, SHARED_VIEWS, COMPACT };
    Storage storage = Storage::ORDINARY;
    SUBCASE("ordinary FIFO") {
    }
    SUBCASE("shared run with ordinary callback views") {
        storage = Storage::SHARED_VIEWS;
    }
    SUBCASE("compact publisher accepts half a single range") {
        storage = Storage::COMPACT;
    }
    auto f = byteStream();
    auto statistics = std::make_shared<c::detail::DeliveryStatisticsState>();
    auto recorder = std::make_shared<PreOfferRecorder>(statistics);
    auto limits = byteClient(4, storage != Storage::ORDINARY);
    limits.batchRecordBytes = limits.recordBytes;
    auto work = turn();
    auto opened = storage == Storage::COMPACT
                      ? m::detail::QueueScheduleAccess::openPublisherStream(f.queue, limits, recorder, work)
                      : f.queue.open(limits, recorder, work);
    REQUIRE(opened);
    auto handle = std::move(*opened);
    const std::array desired{
        c::SubscriptionRequest{{f.schema.recordContext(0), u"ALPHA"}, {}, c::ALL_DELIVERY_PROJECTIONS}};
    auto submission = submitTurn();
    auto ticket = handle.replace(desired, submission);
    REQUIRE(ticket);
    until(f, [&] {
        return ticket->result().has_value() && handle.state() == m::QueueClientState::ACTIVE;
    });
    auto preparation = std::make_shared<PrefixWitness>();
    preparation->occupied = 0;
    std::size_t response = 0;
    bool exhaust = false;
    std::optional<std::size_t> failAllocation;
    preparation->accept = [&](std::size_t, m::QueueWork &w) {
        if (exhaust)
            w.bytes = 0;

        if (failAllocation) {
            allocationAllowance = *failAllocation;
            allocationRequests = 0;
            allocationFault = true;
        }

        return response;
    };
    REQUIRE(m::detail::QueueScheduleAccess::setPreOffer(f.queue, handle, preparation));
    auto sourceWork = liveTurn();
    auto source = p::detail::LocalEventOwner::create(liveLimits(), sourceWork);
    REQUIRE(source);
    submitEvent(f, flatEvent(f.schema, *source, 10, false, 10), true);
    until(f, reaches(preparation->attempts, 1));
    CHECK(preparation->armed == 0);
    CHECK(preparation->aborts == 1);
    REQUIRE(preparation->candidates.front() == std::vector<std::int64_t>{10, 20});
    CHECK(preparation->viewCounts.front() == (storage == Storage::COMPACT ? 0 : 2));
    CHECK(preparation->rangeCounts.front() == (storage == Storage::COMPACT ? 1 : 0));

    const auto expectRefusal = [&](m::QueueError error) {
        const auto attempts = preparation->attempts;

        for (unsigned i = 0; i < 100 && attempts == preparation->attempts; ++i) {
            work = turn();
            const auto result = f.queue.progress(work);
            allocationFault = false;

            if (!result)
                REQUIRE(result.error().error == error);
            else
                REQUIRE(attempts == preparation->attempts);
        }

        REQUIRE(preparation->attempts == attempts + 1);
        CHECK(preparation->aborts == preparation->attempts);
        CHECK(preparation->armed == 0);
        CHECK(recorder->calls == 0);
        CHECK(f.queue.resources(handle)->queuedRecords == 2);
        CHECK(f.queue.resources(handle)->batchBytes == 0);
        CHECK(statistics->snapshot().pendingEvents == 10);
        CHECK(statistics->snapshot().inFlightEvents == 0);
    };
    response = 3;
    expectRefusal(m::QueueError::INVALID_STATE);
    response = 1;
    exhaust = true;
    expectRefusal(m::QueueError::WORK_LIMIT);
    exhaust = false;

    for (const auto ordinal : {0U, 1U}) {
        failAllocation = ordinal;
        expectRefusal(m::QueueError::ALLOCATION_FAILURE);
        CHECK(allocationRequests == ordinal + 1);
    }

    failAllocation.reset();
    preparation->limitReseal = true;
    preparation->current = false;
    until(f, reaches(preparation->attempts, 6));
    CHECK(preparation->aborts == 6);
    CHECK(f.queue.resources(handle)->queuedRecords == 2);
    CHECK(f.queue.resources(handle)->batchBytes == 0);
    preparation->current = true;
    recorder->duringCallback = [&] {
        CHECK(statistics->snapshot().inFlightEvents == 5);
        CHECK(f.queue.resources(handle)->queuedRecords == 2 - recorder->calls);
    };
    until(f, reaches(recorder->calls, 1));
    CHECK(preparation->attempts == 7);
    CHECK(recorder->values == std::vector<std::int64_t>{10});
    CHECK(statistics->snapshot().pendingEvents == 5);
    until(f, reaches(recorder->calls, 2));
    CHECK(preparation->candidates.back() == std::vector<std::int64_t>{20});
    CHECK(preparation->masks.back() == std::vector<c::DeliveryProjectionMask>{c::ALL_DELIVERY_PROJECTIONS});
    CHECK(recorder->values == std::vector<std::int64_t>{10, 20});
    CHECK(preparation->armed == 2);
    CHECK(recorder->completions == 2);
    const auto cut = statistics->snapshot();
    CHECK(cut.admittedEvents.value == 10);
    CHECK(cut.deliveredEvents.value == cut.admittedEvents.value);
    CHECK(cut.inFlightEvents == 0);
    CHECK(cut.pendingEvents == 0);
    CHECK(f.queue.resources(handle)->recordBytes == 0);
    CHECK(f.queue.resources(handle)->batchBytes == 0);
}

TEST_CASE("pre-offer physical prefix crosses a fenced live row and a withdrawn cached TICKER row") {
    auto f = fixture(c::SubscriptionFamily::TICKER);
    const auto key = [&](std::u16string_view symbol) {
        return c::SubscriptionRequest{{f.schema.recordContext(0), symbol}, {}, c::ALL_DELIVERY_PROJECTIONS};
    };
    const std::array keys{key(u"ALPHA"), key(u"BETA"), key(u"GAMMA"), key(u"DELTA")};
    auto keeper = std::make_shared<Recorder>();
    auto cache = open(f, keeper);
    auto submit = submitTurn();
    auto seed = cache.replace(keys, submit);
    REQUIRE(seed);
    until(f, [&] {
        return seed->result().has_value() && cache.state() == m::QueueClientState::ACTIVE;
    });
    send(f, {{0, u"ALPHA", 1, 10}, {0, u"BETA", 1, 20}, {0, u"GAMMA", 1, 30}, {0, u"DELTA", 1, 40}});
    until(f, [&] {
        return keeper->values.size() == 4;
    });

    auto statistics = std::make_shared<c::detail::DeliveryStatisticsState>();
    auto recorder = std::make_shared<PreOfferRecorder>(statistics);
    auto handle = open(f, recorder);
    unsigned phase = 0;
    const auto pump = [&](bool retained, bool callbacks, const std::function<bool()> &done) {
        ++phase;
        INFO("phase=", phase, ", FIFO=", f.queue.resources(handle)->queuedRecords,
             ", pending=", statistics->snapshot().pendingEvents, ", callback count=", recorder->calls);

        for (unsigned i = 0; i < 2000 && !done(); ++i) {
            auto work = turn();

            if (!callbacks)
                work.callbacks = 0;

            const auto result = retained ? f.queue.progressRetainedCache(work) : f.queue.progress(work);

            if (!result) {
                REQUIRE_FALSE(callbacks);
                REQUIRE(result.error().error == m::QueueError::WORK_LIMIT);
                auto skip = turn();
                REQUIRE(f.queue.progressWithoutCallbacks(skip));
            }
        }

        REQUIRE(done());
    };
    const auto addInitial = [&](std::size_t index, std::size_t count) {
        auto credit = submitTurn();
        auto ticket = handle.add(std::span(keys).subspan(index, 1), credit);
        REQUIRE(ticket);
        pump(true, false, [&] {
            return ticket->result().has_value() && f.queue.resources(handle)->queuedRecords == count;
        });
        REQUIRE(ticket->result()->status == m::CommandStatus::APPLIED);
    };

    const auto waitRows = [&](std::size_t count) {
        pump(false, false, [&, count] {
            return f.queue.resources(handle)->queuedRecords == count;
        });
    };
    addInitial(0, 1);
    send(f, {{0, u"ALPHA", 2, 11}}, true);
    waitRows(2);
    addInitial(1, 3);
    addInitial(2, 4);
    addInitial(3, 5);
    // This live-only update is a fenced tail after the last retained candidate.
    send(f, {{0, u"DELTA", 2, 41}}, true);
    waitRows(6);
    const std::array kept{keys[0], keys[2], keys[3]};
    auto removed = handle.replace(kept, submit);
    REQUIRE(removed);
    pump(true, false, [&] {
        return removed->result().has_value() && statistics->snapshot().pendingEvents == 25;
    });
    REQUIRE(removed->result()->status == m::CommandStatus::APPLIED);
    REQUIRE(f.queue.resources(handle)->queuedRecords == 6);

    auto preparation = std::make_shared<PrefixWitness>();
    preparation->occupied = 1;
    preparation->limitReseal = true;
    preparation->accept = [](std::size_t count, m::QueueWork &) {
        return std::min<std::size_t>(2, count);
    };
    REQUIRE(m::detail::QueueScheduleAccess::setPreOffer(f.queue, handle, preparation));
    pump(true, true, reaches(preparation->attempts, 1));
    CHECK(preparation->aborts == 1);
    REQUIRE(preparation->candidates.front() == std::vector<std::int64_t>{10, 30, 40});
    CHECK(f.queue.resources(handle)->queuedRecords == 6);
    CHECK(statistics->snapshot().inFlightEvents == 0);
    pump(true, true, reaches(recorder->calls, 1));
    REQUIRE(recorder->values == std::vector<std::int64_t>{10, 30});
    CHECK(preparation->reservedVisits == 2 * 4 + 3 * 2); // Four FIFO slots to reach two selected rows.
    CHECK(f.queue.resources(handle)->queuedRecords == 2);
    CHECK(statistics->snapshot().pendingEvents == 10);
    CHECK(statistics->snapshot().discardedEvents.value == 10);
    pump(true, true, reaches(recorder->calls, 2));
    CHECK(recorder->values == std::vector<std::int64_t>{10, 30, 40});
    CHECK(preparation->armed == 2);
    CHECK(preparation->attempts == 3);
    const auto cut = statistics->snapshot();
    CHECK(cut.pendingEvents == 0);
    CHECK(cut.inFlightEvents == 0);
    CHECK(cut.deliveredEvents.value == 15);
    CHECK(cut.admittedEvents.value == cut.discardedEvents.value + cut.deliveredEvents.value);
    handle.requestStop(m::StopMode::GRACEFUL);
    until(f, [&] {
        return handle.terminal().has_value();
    });
    const auto counts = handle.terminal()->counts;
    CHECK(counts.withdrawn == 1);
    CHECK(counts.discarded == 2);
    CHECK(counts.callbackCompletedRecords == 3);
}

TEST_CASE("pre-offer stale adapter fences cannot consume or arm a prepared completion") {
    {
        auto f = fixture(c::SubscriptionFamily::STREAM);
        auto statistics = std::make_shared<c::detail::DeliveryStatisticsState>();
        auto recorder = std::make_shared<PreOfferRecorder>(statistics);
        auto handle = open(f, recorder);
        add(f, handle);
        auto preparation = std::make_shared<PreOfferWitness>();
        preparation->occupied = 0;
        preparation->duringPreparation = [&] {
            preparation->current = false;
        };
        REQUIRE(m::detail::QueueScheduleAccess::setPreOffer(f.queue, handle, preparation));
        send(f, {{0, u"ALPHA", 1, 10, 0}, {0, u"ALPHA", 2, 20, 0}}, true);
        until(f, [&] {
            return preparation->attempts == 1;
        });
        CHECK(preparation->armed == 0);
        CHECK(preparation->aborts == 1);
        CHECK(recorder->calls == 0);
        CHECK(recorder->completions == 0);
        CHECK(f.queue.resources(handle)->queuedRecords == 2);
        CHECK(f.queue.resources(handle)->batchBytes == 0);
        CHECK(statistics->snapshot().inFlightEvents == 0);
        CHECK(statistics->snapshot().pendingEvents == 2);
        preparation->duringPreparation = {};
        preparation->current = true;
        until(f, [&] {
            return recorder->calls == 1;
        });
        CHECK(preparation->armed == 1);
        CHECK(recorder->values == std::vector<std::int64_t>{10, 20});
        CHECK(recorder->completions == 1);
        CHECK(statistics->snapshot().inFlightEvents == 0);
    }
}

TEST_CASE("pre-offer queue abort arriving during preparation leaves the FIFO for lifecycle cleanup") {
    bool contextStop = false;
    SUBCASE("registration abort") {
    }
    SUBCASE("whole queue abort") {
        contextStop = true;
    }
    auto f = fixture(c::SubscriptionFamily::STREAM);
    auto statistics = std::make_shared<c::detail::DeliveryStatisticsState>();
    auto recorder = std::make_shared<PreOfferRecorder>(statistics);
    auto handle = open(f, recorder);
    add(f, handle);
    auto preparation = std::make_shared<PreOfferWitness>();
    preparation->occupied = 0;
    preparation->duringPreparation = [&] {
        if (contextStop) {
            f.queue.requestStop(m::StopMode::ABORT);
        } else {
            CHECK(handle.requestStop(m::StopMode::ABORT) == m::ControlAdmission::RECORDED);
        }
    };
    REQUIRE(m::detail::QueueScheduleAccess::setPreOffer(f.queue, handle, preparation));
    send(f, {{0, u"ALPHA", 1, 10, 0}, {0, u"ALPHA", 2, 20, 0}}, true);
    until(f, [&] {
        return preparation->attempts == 1;
    });
    CHECK(f.queue.resources(handle)->queuedRecords == 2);
    CHECK(preparation->armed == 0);
    CHECK(preparation->aborts == 1);
    CHECK(recorder->completions == 0);
    CHECK(statistics->snapshot().inFlightEvents == 0);
    until(f, [&] {
        return handle.terminal().has_value();
    });
    CHECK(recorder->calls == 0);
    CHECK(recorder->completions == 0);
    CHECK(handle.terminal()->counts.callbackStartedBatches == 0);
    CHECK(handle.terminal()->counts.discarded == 2);
}

TEST_CASE("pre-offer prefix liability includes every backing pinned by the complete packed run") {
    auto f = fixture(c::SubscriptionFamily::STREAM);
    auto statistics = std::make_shared<c::detail::DeliveryStatisticsState>();
    auto recorder = std::make_shared<PreOfferRecorder>(statistics);
    auto limits = clientLimits();
    limits.compactRecordArena = true;
    limits.batchRecords = 1;
    auto work = turn();
    auto opened = m::detail::QueueScheduleAccess::openPublisherStream(f.queue, limits, recorder, work);
    REQUIRE(opened);
    auto handle = std::move(*opened);
    add(f, handle);
    auto preparation = std::make_shared<PreOfferWitness>();
    REQUIRE(m::detail::QueueScheduleAccess::setPreOffer(f.queue, handle, preparation));
    auto sourceWork = liveTurn();
    auto source = p::detail::LocalEventOwner::create(liveLimits(), sourceWork);
    REQUIRE(source);
    submitEvent(f, flatEvent(f.schema, *source, 10, true), true);
    until(f, [&] {
        return preparation->attempts == 2;
    });
    const auto physical = f.queue.resources(handle)->recordBytes;
    REQUIRE(preparation->backingBytes.size() == 2);
    CHECK(preparation->backingBytes[0] > physical);
    CHECK(preparation->backingBytes[0] == preparation->backingBytes[1]);
    CHECK(preparation->candidates.front() == std::vector<std::int64_t>{10});
    CHECK(f.queue.resources(handle)->queuedRecords == 2);
    CHECK(statistics->snapshot().inFlightEvents == 0);
    until(f, [&] {
        return recorder->values.size() == 2;
    });
    CHECK(preparation->backingBytes.front() == preparation->backingBytes.back());
    CHECK(preparation->armed == 2);
    CHECK(recorder->calls == 2);
    CHECK(f.queue.resources(handle)->recordBytes == 0);
}

TEST_CASE("pre-offer preparation captures retire before terminal publication and owner destruction") {
    bool destroyOwner = false;
    SUBCASE("explicit registration abort") {
    }
    SUBCASE("queue owner destruction") {
        destroyOwner = true;
    }
    auto owner = std::optional<Fixture>(fixture(c::SubscriptionFamily::STREAM));
    auto &f = *owner;
    auto recorder = std::make_shared<Recorder>();
    auto handle = open(f, recorder);
    add(f, handle);
    auto preparation = std::make_shared<PreOfferWitness>();
    std::weak_ptr<PreOfferWitness> lifetime = preparation;
    REQUIRE(m::detail::QueueScheduleAccess::setPreOffer(f.queue, handle, preparation));
    preparation.reset();
    REQUIRE_FALSE(lifetime.expired());

    if (destroyOwner) {
        owner.reset();
    } else {
        REQUIRE(handle.requestStop(m::StopMode::ABORT) == m::ControlAdmission::RECORDED);
        until(f, [&] {
            return handle.terminal().has_value();
        });
    }

    CHECK(lifetime.expired());
    CHECK(handle.terminal().has_value());
}

TEST_CASE("pre-offer ordinary shared rows price the physical owner graph once at exact and one-short grants") {
    bool oneShort = false;
    SUBCASE("exact physical graph grant admits both views") {
    }
    SUBCASE("one byte short leaves both views queued") {
        oneShort = true;
    }
    bool shared = true;
    SUBCASE("two views retain one source frame") {
    }
    SUBCASE("two independent physical row arenas") {
        shared = false;
    }
    auto f = byteStream();
    auto recorder = std::make_shared<Recorder>();
    recorder->retain = true;
    auto limits = byteClient(4);
    limits.compactRecordArena = shared;
    limits.batchRecordBytes = limits.recordBytes;
    auto handle = open(f, recorder, limits);
    add(f, handle);
    const Input rows[]{{0, u"ALPHA", 1, 10, 0}, {0, u"ALPHA", 2, 11, 0}};
    auto event = admit(f.live, data(rows, 15));
    REQUIRE(event.records().size() == 2);
    const std::array originals{p::detail::SharedRecordAccess::retain(event, event.records()[0]),
                               p::detail::SharedRecordAccess::retain(event, event.records()[1])};
    REQUIRE(originals[0]);
    REQUIRE(originals[1]);
    CHECK(originals[0]->batchIdentity() == originals[1]->batchIdentity());
    admitWarm(f, std::move(event));
    queueWarm(f, handle, 2);

    struct GraphPreparation : m::detail::QueuePreOffer {
        Fixture &fixture;
        const m::MuxHandle &handle;
        const std::array<WarmPayload, 2> &originals;
        bool oneShort, shared;
        std::size_t attempts = 0, aborts = 0, expectedBytes = 0;
        bool armed = false;
        std::shared_ptr<c::detail::RecordByteState> grant;
        c::detail::RecordByteReservation reservation;
        std::optional<c::detail::RecordBlockError> refusal;

        GraphPreparation(Fixture &source, const m::MuxHandle &client, const std::array<WarmPayload, 2> &rows,
                         bool shortGrant, bool sharedRows)
            : fixture(source), handle(client), originals(rows), oneShort(shortGrant), shared(sharedRows) {
        }

        std::expected<bool, m::QueueFailure> prepare(const m::detail::QueuePreOfferSelection &selection,
                                                     m::QueueWork &) override {
            ++attempts;
            REQUIRE(selection.records().size() == 2);
            CHECK(selection.rangeCount() == 0);
            CHECK((selection.records()[0].typedValues.data() == originals[0]->fields().data()) == shared);
            CHECK((selection.records()[1].typedValues.data() == originals[1]->fields().data()) == shared);
            const auto actual = fixture.queue.resources(handle);
            REQUIRE(actual);
            // These are the independently maintained physical allocator-domain counters, not logical arenaSize.
            expectedBytes = actual->recordBytes + actual->batchBytes;
            CHECK(selection.backingBytes() == expectedBytes);

            if (!grant) {
                grant = std::make_shared<c::detail::RecordByteState>(expectedBytes - oneShort);
            }

            const auto admitted = grant->tryReserve(selection.backingBytes());

            if (!admitted) {
                refusal = admitted.error();

                return false;
            }

            reservation = c::detail::RecordByteReservation::adopt(grant, selection.backingBytes());

            return true;
        }

        void commit(m::detail::QueuePreOfferCommit &token) noexcept override {
            armed = token.consume();
        }

        void abort() noexcept override {
            ++aborts;
            reservation = {};
        }
    };

    auto preparation = std::make_shared<GraphPreparation>(f, handle, originals, oneShort, shared);
    REQUIRE(m::detail::QueueScheduleAccess::setPreOffer(f.queue, handle, preparation));
    until(f, [&] {
        return preparation->attempts == 1;
    });

    if (oneShort) {
        CHECK_FALSE(preparation->armed);
        CHECK(recorder->values.empty());
        CHECK(f.queue.resources(handle)->queuedRecords == 2);
        CHECK(preparation->aborts == 1);
        REQUIRE(preparation->refusal);
        CHECK(*preparation->refusal == c::detail::RecordBlockError::CAPACITY_EXCEEDED);
        CHECK(preparation->grant->used.load() == 0);
        preparation->grant = std::make_shared<c::detail::RecordByteState>(preparation->expectedBytes);
        until(f, [&] {
            return preparation->attempts == 2;
        });
    }

    CHECK(preparation->armed);
    CHECK(recorder->values == std::vector<std::int64_t>{10, 11});
    CHECK(recorder->retained.size() == 1);
    CHECK(f.queue.resources(handle)->queuedRecords == 0);
    CHECK(preparation->grant->used.load() == preparation->expectedBytes);
}

TEST_CASE("pre-offer mixed compact count-profile prefix pins and prices the complete physical slab") {
    bool selectBoth = false;
    SUBCASE("only the first root remains after later deliveries") {
    }
    SUBCASE("one batch has two roots in the same slab") {
        selectBoth = true;
    }
    auto f = fixture(c::SubscriptionFamily::STREAM);
    auto recorder = std::make_shared<Recorder>();
    recorder->retain = true;
    auto limits = clientLimits();
    limits.compactRecordArena = true;
    limits.batchRecords = selectBoth ? 2 : 1;
    auto handle = open(f, recorder, limits);
    auto peer = std::make_shared<Recorder>();
    auto peerHandle = open(f, peer);
    add(f, handle);
    add(f, peerHandle);
    auto preparation = std::make_shared<PreOfferWitness>();
    preparation->occupied = 0;
    REQUIRE(m::detail::QueueScheduleAccess::setPreOffer(f.queue, handle, preparation));
    submitEvent(f, flatEvent(f.schema), true);
    queueWarm(f, handle, 2);
    const auto wholeRecordGraph = f.queue.resources(handle)->recordBytes;
    until(f, [&] {
        return recorder->values.size() == 2 && peer->values.size() == 2;
    });
    REQUIRE(recorder->retained.size() == (selectBoth ? 1 : 2));
    REQUIRE(preparation->backingBytes.size() == (selectBoth ? 1 : 2));
    CHECK(recorder->retained[0].records().size() == (selectBoth ? 2 : 1));

    if (!selectBoth) {
        CHECK(recorder->retained[1].records().size() == 1);
        recorder->retained.erase(recorder->retained.begin() + 1, recorder->retained.end());
    }

    const auto final = f.queue.resources(handle);
    REQUIRE(final);
    // Only the first delivered root remains. Its allocator still pins the whole shared slab request.
    CHECK(final->queuedRecords == 0);
    CHECK(final->recordBytes == wholeRecordGraph);
    CHECK(preparation->backingBytes.front() == final->recordBytes + final->batchBytes);
    CHECK(preparation->backingBytes.front() == preparation->backingBytes.back());
    recorder->retained.clear();
    CHECK(f.queue.resources(handle)->recordBytes == 0);
    CHECK(f.queue.resources(handle)->batchBytes == 0);
}

#ifdef ORG_TTLDTOR_QDCXX_MUX_QUEUE_HAS_FEED
namespace {
namespace a = org::ttldtor::qdcxx::api;
namespace d = org::ttldtor::qdcxx::api::detail;

/** Real Mux token paired with the same detached pool/domain/fence as the callback execution harness. */
struct CallbackCommitHarness final : m::detail::QueuePreOffer {
    struct Invocation final : d::CallbackInvocation {
        CallbackCommitHarness &h;
        std::size_t weight = 0;
        bool submitted = false;

        explicit Invocation(CallbackCommitHarness &h) : h(h) {
        }

        ~Invocation() override {
            if (!submitted) {
                return;
            }

            // Reentry into the pool would deadlock if final captures were destroyed under its mutex.
            CHECK_FALSE(h.pool->snapshot(h.slot).quiescent);
            CHECK(h.bank->used.load() == h.packetBytes);
            ++h.destructions;
        }

        void prepare() override {
            ++h.prepares;
        }

        a::CallbackPostResult post(a::CallbackTask task) override {
            ++h.posts;
            h.task.emplace(std::move(task));

            return a::CallbackPostResult::ACCEPTED;
        }

        void execute() noexcept override {
            ++h.executions;
        }

        void finish(a::Diagnostic diagnostic) noexcept override {
            CHECK_FALSE(h.pool->snapshot(h.slot).quiescent);
            CHECK(h.bank->used.load() == h.packetBytes);
            h.statistics->update([&](auto &value) {
                value.inFlightEvents -= weight;

                if (diagnostic.code == a::ErrorCode::NONE) {
                    value.deliveredEvents.add(weight);
                } else {
                    value.discardedEvents.add(weight);
                }
            });
            ++h.finishes;
        }
    };

    static constexpr std::size_t PACKET_BYTES = 173;
    std::shared_ptr<d::CallbackSlotPool> pool = std::make_shared<d::CallbackSlotPool>(1, 1);
    std::shared_ptr<d::SubscriptionChangeDomain> domain = std::make_shared<d::SubscriptionChangeDomain>();
    org::ttldtor::qdcxx::transport::detail::CallbackRetirementFence fence;
    c::detail::RecordByteBudget root{8192};
    std::shared_ptr<c::detail::RecordByteState> bank;
    d::CallbackPacketLease lease;
    std::unique_ptr<Invocation> packet;
    std::optional<a::CallbackTask> task;
    std::shared_ptr<c::detail::DeliveryStatisticsState> statistics =
        std::make_shared<c::detail::DeliveryStatisticsState>();
    std::size_t slot = pool->assign();
    std::size_t packetBytes = PACKET_BYTES;
    std::uint64_t expectedGeneration = 1;
    bool usePrepared = false;
    std::size_t attempts = 0, aborts = 0, commits = 0;
    std::size_t prepares = 0, posts = 0, executions = 0, finishes = 0, destructions = 0;
    d::CallbackSlotCommitResult result = d::CallbackSlotCommitResult::INACTIVE;
    std::function<void()> duringPreparation;

    CallbackCommitHarness() {
        domain->continuations.resize(8);
        domain->maximumWork = domain->remainingWork = 8;
        pool->reserve(slot, true);
        auto grant = d::grantCallbackBytes(root.state(), packetBytes);
        REQUIRE(grant);
        bank = std::move(*grant);
        auto credit = d::reserveCallbackPacket(bank, packetBytes);
        REQUIRE(credit);
        lease = {domain, &fence, {}, std::move(*credit)};
        packet = std::make_unique<Invocation>(*this);
    }

    ~CallbackCommitHarness() {
        pool->cancel(slot, {a::ErrorCode::CALLBACK_CANCELLED, "commit-test-cleanup"});

        if (packet && !pool->snapshot(slot).quiescent) {
            pool->abortPreparation(slot);
        }

        task.reset();
        // An unarmed preparation has no callback retirement or capture-lifetime promise.
        packet.reset();
    }

    std::expected<bool, m::QueueFailure> prepare(const m::detail::QueuePreOfferSelection &selection,
                                                 m::QueueWork &) override {
        ++attempts;
        packet->weight = 0;

        for (const auto &record : selection.records()) {
            packet->weight += record.projections.count();
        }

        if (duringPreparation) {
            duringPreparation();
        }

        return true;
    }

    void commit(m::detail::QueuePreOfferCommit &token) noexcept override {
        ++commits;
        result = pool->beginPreOffer(slot, lease, token);

        if (result == d::CallbackSlotCommitResult::ARMED) {
            CHECK_FALSE(lease.domain);
            CHECK(pool->beginPreOffer(slot, lease, token) == d::CallbackSlotCommitResult::OCCUPIED);
            CHECK_FALSE(token.consume());
            CHECK(pool->outstanding(slot, expectedGeneration));
            CHECK(fence.outstanding.load() == 1);
        } else {
            CHECK(lease.domain == domain);

            if (result != d::CallbackSlotCommitResult::INVALID_LEASE) {
                CHECK(lease.endpoint == &fence);
            }

            CHECK(bank->used.load() == packetBytes);
        }
    }

    void abort() noexcept override {
        ++aborts;
    }
};

struct CallbackCommitConsumer final : m::MuxConsumer {
    CallbackCommitHarness &h;
    std::vector<std::int64_t> values;
    std::size_t calls = 0;

    explicit CallbackCommitConsumer(CallbackCommitHarness &h) : MuxConsumer(h.statistics), h(h) {
    }

    m::BatchAction onBatch(const m::BorrowedMuxBatch &batch) override {
        ++calls;
        CHECK_FALSE(h.pool->snapshot(h.slot).quiescent);
        CHECK(h.fence.outstanding.load() == 1);

        for (const auto &record : batch.records()) {
            values.push_back(record.typedValues[2].raw);
        }

        h.packet->submitted = true;

        if (h.usePrepared)
            h.pool->submitPrepared(h.slot, std::move(h.packet));
        else
            h.pool->submit(h.slot, std::move(h.packet));

        return m::BatchAction::CONTINUE;
    }
};
} // namespace

TEST_CASE("pre-offer pool transaction keeps FIFO and leases intact on occupied inactive and invalid lease") {
    using Result = d::CallbackSlotCommitResult;
    auto expected = Result::OCCUPIED;
    bool release = false;
    SUBCASE("preparing slot") {
    }
    SUBCASE("reservation withdrawn") {
        expected = Result::INACTIVE;
    }
    SUBCASE("assignment released") {
        expected = Result::INACTIVE;
        release = true;
    }
    SUBCASE("missing endpoint fence") {
        expected = Result::INVALID_LEASE;
    }
    auto f = fixture(c::SubscriptionFamily::STREAM);
    auto h = std::make_shared<CallbackCommitHarness>();
    auto consumer = std::make_shared<CallbackCommitConsumer>(*h);
    auto handle = open(f, consumer);
    add(f, handle);

    if (expected == Result::OCCUPIED) {
        h->pool->begin(h->slot, {h->domain, &h->fence, {}});
    } else if (expected == Result::INACTIVE) {
        h->duringPreparation = [&] {
            if (release) {
                h->pool->release(h->slot);
            } else {
                h->pool->reserve(h->slot, false);
            }
        };
    } else {
        h->lease.endpoint = nullptr;
    }

    const auto before = h->pool->snapshot(h->slot);
    REQUIRE(m::detail::QueueScheduleAccess::setPreOffer(f.queue, handle, h));
    send(f, {{0, u"ALPHA", 1, 10, 0}, {0, u"ALPHA", 2, 20, 0}}, true);
    until(f, [&] {
        return h->commits >= 2;
    });
    CHECK(h->result == expected);
    CHECK(h->aborts == 2);
    CHECK(f.queue.resources(handle)->queuedRecords == 2);
    CHECK(f.queue.resources(handle)->batchBytes == 0);
    CHECK(h->statistics->snapshot().pendingEvents == 2);
    CHECK(h->statistics->snapshot().inFlightEvents == 0);
    CHECK(h->statistics->snapshot().deliveredEvents.value == 0);
    CHECK(consumer->calls == 0);
    CHECK(h->prepares == 0);
    CHECK(h->posts == 0);
    CHECK(h->pool->snapshot(h->slot).quiescent == before.quiescent);
    CHECK(h->pool->snapshot(h->slot).retirementRevision == before.retirementRevision);
    CHECK_FALSE(h->pool->outstanding(h->slot, 2));

    if (expected == Result::OCCUPIED) {
        CHECK(h->fence.outstanding.load() == 1);
        h->pool->cancel(h->slot, {a::ErrorCode::CALLBACK_CANCELLED, "commit-test-cancel-preparing"});
        CHECK(h->pool->outstanding(h->slot, 1));
        h->pool->abortPreparation(h->slot);
        CHECK(h->pool->snapshot(h->slot).retirementRevision == before.retirementRevision + 1);
    }

    CHECK(h->fence.outstanding.load() == 0);
    // The unarmed candidate still owns its original byte credit until preparation cleanup.
    CHECK(h->bank->used.load() == h->packetBytes);

    if (release) {
        CHECK(h->pool->assign() == h->slot);
    }

    h->duringPreparation = {};
    h->lease.endpoint = &h->fence;
    h->pool->reserve(h->slot, true);
    h->expectedGeneration = expected == Result::OCCUPIED ? 2 : 1;
    until(f, [&] {
        return h->posts == 1;
    });
    REQUIRE(h->task);
    CHECK(h->result == Result::ARMED);
    CHECK(consumer->values == std::vector<std::int64_t>{10, 20});
    CHECK(h->statistics->snapshot().pendingEvents == 0);
    CHECK(h->statistics->snapshot().inFlightEvents == 2);
    CHECK(h->task->run() == a::CallbackTaskRunResult::COMPLETED);
    CHECK(h->finishes == 1);
    CHECK(h->destructions == 1);
    CHECK(h->fence.outstanding.load() == 0);
    CHECK(h->pool->snapshot(h->slot).quiescent);
    CHECK(h->pool->snapshot(h->slot).retirementRevision == h->expectedGeneration);
    CHECK(h->bank->used.load() == 0);
}

TEST_CASE("pre-offer pool transaction refuses a real abort-fenced queue token without arming") {
    bool wholeQueue = false;
    SUBCASE("registration abort") {
    }
    SUBCASE("queue abort") {
        wholeQueue = true;
    }
    auto f = fixture(c::SubscriptionFamily::STREAM);
    auto h = std::make_shared<CallbackCommitHarness>();
    auto consumer = std::make_shared<CallbackCommitConsumer>(*h);
    auto handle = open(f, consumer);
    add(f, handle);
    const auto before = h->pool->snapshot(h->slot);
    h->duringPreparation = [&] {
        if (wholeQueue) {
            f.queue.requestStop(m::StopMode::ABORT);
        } else {
            CHECK(handle.requestStop(m::StopMode::ABORT) == m::ControlAdmission::RECORDED);
        }
    };
    REQUIRE(m::detail::QueueScheduleAccess::setPreOffer(f.queue, handle, h));
    send(f, {{0, u"ALPHA", 1, 10, 0}, {0, u"ALPHA", 2, 20, 0}}, true);
    until(f, [&] {
        return h->commits == 1;
    });
    CHECK(h->result == d::CallbackSlotCommitResult::TOKEN_REFUSED);
    CHECK(h->aborts == 1);
    CHECK(f.queue.resources(handle)->queuedRecords == 2);
    CHECK(h->statistics->snapshot().pendingEvents == 2);
    CHECK(h->statistics->snapshot().inFlightEvents == 0);
    CHECK(consumer->calls == 0);
    CHECK(h->prepares == 0);
    CHECK(h->posts == 0);
    CHECK(h->fence.outstanding.load() == 0);
    CHECK(h->pool->snapshot(h->slot).quiescent);
    CHECK(h->pool->snapshot(h->slot).retirementRevision == before.retirementRevision);
    CHECK_FALSE(h->pool->outstanding(h->slot, 1));
    h->duringPreparation = {};
    until(f, [&] {
        return handle.terminal().has_value();
    });
    CHECK(handle.terminal()->counts.callbackStartedBatches == 0);
    CHECK(h->statistics->snapshot().pendingEvents == 0);
    CHECK(h->statistics->snapshot().inFlightEvents == 0);
    CHECK(h->statistics->snapshot().discardedEvents.value == 2);
    CHECK(h->pool->snapshot(h->slot).retirementRevision == before.retirementRevision);
    CHECK(h->bank->used.load() == h->packetBytes);
    h->packet.reset();
    h->lease = {};
    CHECK(h->bank->used.load() == 0);
}

TEST_CASE("pre-offer pool transaction arms once and retires the paid packet through run or cancellation") {
    bool alreadyPrepared = false;
    bool cancel = false;
    bool deferred = false;
    SUBCASE("execute") {
    }
    SUBCASE("submit an already prepared invocation through the committed queue token") {
        alreadyPrepared = true;
    }
    SUBCASE("cancel an already prepared invocation") {
        alreadyPrepared = true;
        cancel = true;
    }
    SUBCASE("cancel queued") {
        cancel = true;
    }
    SUBCASE("defer inside existing callback scope") {
        deferred = true;
    }
    auto f = fixture(c::SubscriptionFamily::STREAM);
    auto h = std::make_shared<CallbackCommitHarness>();
    h->usePrepared = alreadyPrepared;
    auto consumer = std::make_shared<CallbackCommitConsumer>(*h);
    auto handle = open(f, consumer);
    add(f, handle);
    REQUIRE(m::detail::QueueScheduleAccess::setPreOffer(f.queue, handle, h));
    send(f, {{0, u"ALPHA", 1, 10, 0}, {0, u"ALPHA", 2, 20, 0}}, true);
    until(f, [&] {
        return h->posts == 1;
    });
    REQUIRE(h->task);
    CHECK(h->result == d::CallbackSlotCommitResult::ARMED);
    CHECK(h->commits == 1);
    CHECK(h->aborts == 0);
    CHECK(h->attempts == 1);
    CHECK(h->prepares == (alreadyPrepared ? 0 : 1));
    CHECK(h->executions == 0);
    CHECK(h->finishes == 0);
    CHECK(consumer->values == std::vector<std::int64_t>{10, 20});
    CHECK(f.queue.resources(handle)->queuedRecords == 0);
    CHECK(h->statistics->snapshot().pendingEvents == 0);
    CHECK(h->statistics->snapshot().inFlightEvents == 2);
    CHECK(consumer->calls == 1);
    CHECK(h->bank->used.load() == h->packetBytes);

    if (cancel) {
        h->pool->cancel(h->slot, {a::ErrorCode::CALLBACK_CANCELLED, "commit-test-cancel"});
        CHECK(h->task->run() == a::CallbackTaskRunResult::CANCELLED);
    } else if (deferred) {
        {
            d::SubscriptionDataCallbackScope outer(h->domain);
            CHECK(h->task->run() == a::CallbackTaskRunResult::DEFERRED);
            CHECK(h->executions == 0);
            CHECK(h->finishes == 0);
            CHECK(h->fence.outstanding.load() == 1);
        }
        CHECK(h->task->run() == a::CallbackTaskRunResult::CANCELLED);
    } else {
        CHECK(h->task->run() == a::CallbackTaskRunResult::COMPLETED);
        CHECK(h->task->run() == a::CallbackTaskRunResult::CANCELLED);
    }

    CHECK(h->executions == (cancel ? 0 : 1));
    CHECK(h->finishes == 1);
    CHECK(h->destructions == 1);
    CHECK(h->statistics->snapshot().inFlightEvents == 0);
    CHECK(h->statistics->snapshot().deliveredEvents.value == (cancel ? 0 : 2));
    CHECK(h->statistics->snapshot().discardedEvents.value == (cancel ? 2 : 0));
    CHECK(h->fence.outstanding.load() == 0);
    CHECK(h->pool->snapshot(h->slot).quiescent);
    CHECK(h->pool->snapshot(h->slot).retirementRevision == 1);
    CHECK_FALSE(h->pool->outstanding(h->slot, 1));
    CHECK(h->bank->used.load() == 0);
}

TEST_CASE("pre-offer pool transaction keeps abort preparation occupied until retirement claims its lease") {
    // Public pool operations cannot pause its internal lock transition. These bounded competing rounds
    // exercise real tokens and invariants probabilistically, without a test hook or private access bypass.
    constexpr std::size_t ROUNDS = 128;
    std::size_t occupied = 0, armed = 0;

    for (std::size_t round = 0; round < ROUNDS; ++round) {
        auto f = fixture(c::SubscriptionFamily::STREAM);
        auto h = std::make_shared<CallbackCommitHarness>();
        auto consumer = std::make_shared<CallbackCommitConsumer>(*h);
        auto handle = open(f, consumer);
        add(f, handle);
        h->pool->begin(h->slot, {h->domain, &h->fence, {}});
        h->pool->cancel(h->slot, {a::ErrorCode::CALLBACK_CANCELLED, "commit-test-cancel-preparing"});
        CHECK(h->pool->outstanding(h->slot, 1));
        CHECK_FALSE(h->pool->snapshot(h->slot).quiescent);
        CHECK(h->fence.outstanding.load() == 1);
        h->expectedGeneration = 2;
        std::atomic<bool> start = false;
        h->duringPreparation = [&] {
            start.store(true, std::memory_order_release);
            std::this_thread::yield();
        };
        REQUIRE(m::detail::QueueScheduleAccess::setPreOffer(f.queue, handle, h));
        send(f, {{0, u"ALPHA", 1, 10, 0}, {0, u"ALPHA", 2, 20, 0}}, true);
        std::jthread abort([&](std::stop_token stop) {
            while (!start.load(std::memory_order_acquire)) {
                if (stop.stop_requested()) {
                    return;
                }

                std::this_thread::yield();
            }

            h->pool->abortPreparation(h->slot);
        });
        until(f, [&] {
            return h->commits > 0;
        });
        abort.join();
        h->duringPreparation = {};
        CHECK(h->pool->snapshot(h->slot).retirementRevision == 1);
        CHECK_FALSE(h->pool->outstanding(h->slot, 1));

        if (h->result == d::CallbackSlotCommitResult::OCCUPIED) {
            ++occupied;
            CHECK(h->pool->snapshot(h->slot).quiescent);
            CHECK(h->fence.outstanding.load() == 0);
            CHECK(h->lease.domain == h->domain);
            CHECK(h->statistics->snapshot().pendingEvents == 2);
            CHECK(h->statistics->snapshot().inFlightEvents == 0);
            CHECK(f.queue.resources(handle)->queuedRecords == 2);
            CHECK(consumer->calls == 0);
            until(f, [&] {
                return h->posts == 1;
            });
        } else {
            ++armed;
            CHECK(h->result == d::CallbackSlotCommitResult::ARMED);
        }

        REQUIRE(h->task);
        CHECK(h->pool->outstanding(h->slot, 2));
        CHECK(h->fence.outstanding.load() == 1);
        CHECK(h->statistics->snapshot().pendingEvents == 0);
        CHECK(h->statistics->snapshot().inFlightEvents == 2);
        CHECK(consumer->values == std::vector<std::int64_t>{10, 20});
        CHECK(h->task->run() == a::CallbackTaskRunResult::COMPLETED);
        CHECK(h->finishes == 1);
        CHECK(h->destructions == 1);
        CHECK(h->statistics->snapshot().inFlightEvents == 0);
        CHECK(h->statistics->snapshot().deliveredEvents.value == 2);
        CHECK(h->fence.outstanding.load() == 0);
        CHECK(h->pool->snapshot(h->slot).quiescent);
        CHECK(h->pool->snapshot(h->slot).retirementRevision == 2);
        CHECK(h->bank->used.load() == 0);
    }

    CHECK(occupied + armed == ROUNDS);
    MESSAGE("abort/commit competing rounds=", ROUNDS, ", occupied=", occupied, ", armed=", armed);
}
#endif

#ifdef ORG_TTLDTOR_QDCXX_MUX_QUEUE_HAS_FEED
TEST_CASE("publisher paid callback crosses the former mask boundary through frames and policy replacement") {
    namespace a = org::ttldtor::qdcxx::api;
    constexpr std::size_t PREFIX_ROWS = 32768;
    constexpr std::size_t ROWS = PREFIX_ROWS + 1;
    constexpr std::size_t RECORD_BYTES = 16 * 1024 * 1024;
    bool replacePolicy = false, partial = false;
    SUBCASE("normal complete multi-frame consumption") {
    }
    SUBCASE("high-index revocation discards an unstarted frame") {
        replacePolicy = true;
    }
    SUBCASE("high-index revocation requires retiring a partially written frame") {
        replacePolicy = partial = true;
    }
    auto local = schema();
    auto limits = queueLimits();
    limits.clients = 1;
    limits.sourceRecords = limits.routeRecords = limits.batchRecords = limits.cleanupRecords = 0;
    limits.dataItems = limits.batchOwners = 0;
    limits.recordBytes = RECORD_BYTES;
    limits.batchBytes = 16 * 1024 * 1024;
    limits.residentBytes = 256 * 1024 * 1024;
    limits.resourcePolicy = m::QueueByteResourcePolicy{16 * 1024 * 1024, 16 * 1024 * 1024};
    auto work = turn();
    auto queue = m::MuxQueue::createStream(local, muxLimits(), desiredLimits(),
                                           {0, 0, 128 * 1024 * 1024, 256 * 1024 * 1024, s::StreamByteResourcePolicy{}},
                                           limits, work);
    REQUIRE(queue);
    auto live = session(local);
    Fixture f{std::move(local), std::move(live), std::move(*queue), c::SubscriptionFamily::STREAM};
    auto client = byteClient(8);
    client.recordBytes = RECORD_BYTES;
    client.batchRecordBytes = RECORD_BYTES;
    client.batchBytes = 16 * 1024 * 1024;
    const auto maskRows = client.recordBytes / sizeof(m::detail::PublisherStreamRow);
    c::detail::RecordByteBudget physical(a::detail::Delivery::allocationBytes(maskRows));
    auto created = a::detail::Delivery::create(maskRows, physical.state());
    REQUIRE(created);
    auto delivery = std::move(*created);
    work = turn();
    auto registered = m::detail::QueueScheduleAccess::openPublisherStream(f.queue, client, delivery, work);
    REQUIRE(registered);
    auto handle = std::move(*registered);
    addByteKeys(f, handle);
    std::vector<std::array<c::FieldValueView, 3>> fields(ROWS);
    std::vector<p::detail::LocalStreamRow> rows(ROWS);

    for (std::size_t row = 0; row < ROWS; ++row) {
        fields[row] = {c::FieldValueView{c::SerialFieldType::COMPACT_INT, 0},
                       c::FieldValueView{c::SerialFieldType::COMPACT_INT, 1},
                       c::FieldValueView{c::SerialFieldType::COMPACT_INT, static_cast<std::int64_t>(row)}};
        rows[row] = {0, f.schema.recordContext(0), u"ALPHA", fields[row]};
    }

    const auto backing = c::detail::SharedRecordPayload::copyBatch(std::span<const p::detail::LocalStreamRow>(rows));

    for (std::size_t row = 0; row < ROWS; ++row) {
        rows[row].shared = c::detail::SharedRecordPayload::row(backing, row);
        rows[row].fields = rows[row].shared->fields();
    }

    auto sourceLimits = liveLimits();
    sourceLimits.residentBytes = 128 * 1024 * 1024;
    sourceLimits.eventBytes = 64 * 1024 * 1024;
    auto liveWork = liveTurn();
    liveWork.visits = 10000000;
    liveWork.bytes = 256 * 1024 * 1024;
    auto source = p::detail::LocalEventOwner::create(sourceLimits, liveWork);
    REQUIRE(source);
    auto event = source->stream(rows, liveWork, true);
    REQUIRE(event);
    work = turn();
    REQUIRE(f.queue.admit(std::move(*event), work));
    until(f, [&] {
        return delivery->size() != 0;
    });
    REQUIRE(delivery->stream.size() == ROWS); // One real retained callback, not a sum over callbacks.
    MESSAGE("retainedCallbackRows=", delivery->stream.size(), ", maskCapacity=", delivery->suppressed.capacity(),
            ", peerRecordBytes=", client.recordBytes, ", deliveryMetadataBytes=", physical.usedBytes());
    REQUIRE(delivery->size() > a::detail::MAX_STREAM_WINDOW_ROWS);
    // The callback pauses its owner; let the collector finish its existing source acknowledgement.
    until(f, [&] {
        return m::detail::QueueScheduleAccess::pendingRecords(f.queue) == 0;
    });
    REQUIRE(delivery->stream.size() == ROWS);
    CHECK(delivery->cursor == 0);
    auto sender = session(f.schema, liveLimits(), true);
    auto receiver = session(f.schema, liveLimits(), true);
    (void)admit(sender, ready(true));
    liveWork = liveTurn();
    constexpr std::int32_t IDS[]{0, 1};
    auto description = sender.describe(IDS, liveWork);
    REQUIRE(description);
    (void)admit(receiver, description->bytes());
    description = std::unexpected(p::LiveError::NONE);
    std::optional<p::LivePendingOutput> pending;
    auto kind = a::detail::OutputKind::DATA;
    std::size_t family = 1, end = 0, count = 0, delivered = 0, frames = 0;
    const a::detail::DeliveryOutputView output{pending, kind, family, end, count};
    std::array<p::LiveDataRecordView, 128> outgoing;
    const std::optional<a::PublisherStreamByteLimits> streamBytes = a::PublisherStreamByteLimits{1024, 8192};
    const auto compose = [&](std::size_t maximum) {
        auto protocolWork = liveTurn();
        auto frame = a::detail::composeDelivery(*delivery, output, sender, family, f.schema, streamBytes,
                                                std::span(outgoing).first(maximum), protocolWork);
        REQUIRE(frame);
        pending = std::move(*frame);
    };
    const auto write = [&] {
        const auto received = admit(receiver, pending->bytes());

        for (const auto &row : received.records()) {
            REQUIRE(row.typedValues.size() == 3);
            CHECK(row.symbol == u"ALPHA");
            CHECK(row.eventFlags == 0);
            CHECK_FALSE(row.removalTime);
            CHECK_FALSE(row.fieldTime);
            CHECK_FALSE(row.tapeMessageTimeMs);
            CHECK(row.localId == 0);
            CHECK(f.schema.recordId(row.context) == std::optional<std::int32_t>{0});

            for (const auto &field : row.typedValues) {
                CHECK(field.type == c::SerialFieldType::COMPACT_INT);
                CHECK_FALSE(field.units);
                CHECK_FALSE(field.bytes);
            }

            CHECK(row.typedValues[0].raw == 0);
            CHECK(row.typedValues[1].raw == 1);
            REQUIRE(row.typedValues[2].raw == static_cast<std::int64_t>(delivered));
            ++delivered;
        }

        REQUIRE(pending->consume(pending->bytes().size()));
        pending.reset();
        delivery->advanceTo(end);
        a::detail::releaseSuppressedPrefix(*delivery, handle);
        ++frames;
    };

    while (delivery->cursor < PREFIX_ROWS) {
        compose(std::min(outgoing.size(), PREFIX_ROWS - delivery->cursor));
        write();
    }

    REQUIRE(delivery->cursor == PREFIX_ROWS);
    REQUIRE(delivery->size() == ROWS);
    REQUIRE(frames > 1);
    compose(1);
    REQUIRE(end == ROWS);

    if (replacePolicy) {
        a::EventRegistryWork registryWork;
        auto registry = a::EventRegistry::builtIn({}, registryWork);
        REQUIRE(registry);
        const std::optional<a::FeedFilter> policy =
            a::FeedFilter::Builder(*registry).withCategory(u"allowed", u":Oracle#ONE&(BETA,GAMMA)").build();
        auto &candidate = delivery->candidateRevocations;
        a::detail::collectDeliveryRevocations(*delivery, policy, f.schema, candidate);
        REQUIRE(candidate.count() == 1);
        REQUIRE(candidate[PREFIX_ROWS]);
        CHECK_FALSE(delivery->suppressed.any());

        if (partial) {
            REQUIRE(pending->consume(1));
            CHECK(a::detail::revokesPartialOutput(output, *delivery, family, candidate));
            CHECK_FALSE(delivery->suppressed.any());
            // The production worker retires the peer here; it must never write this suffix.
            pending.reset();
            delivery->clear();
        } else {
            CHECK_FALSE(a::detail::revokesPartialOutput(output, *delivery, family, candidate));
            const c::SubscriptionRequest allowed{{f.schema.recordContext(0), u"BETA"}, {}};
            work = turn();
            const m::detail::QueueReplacement replacement{&f.queue, &handle, std::span(&allowed, 1), &work};
            REQUIRE(m::detail::QueueReplaceAccess::replace(std::span(&replacement, 1), 1, 1));
            a::detail::applyDeliveryRevocation(*delivery, handle, output, family, candidate);
            CHECK_FALSE(pending);
            CHECK(delivery->size() == 0);
        }

        CHECK(delivered == PREFIX_ROWS);
    } else {
        write();
        CHECK(delivered == ROWS);
        CHECK(delivery->size() == 0);
    }

    CHECK(handle.requestStop(m::StopMode::ABORT) == m::ControlAdmission::RECORDED);
    until(f, [&] {
        return handle.terminal().has_value();
    });
    CHECK(f.queue.resources().recordBytes == 0);
}
#endif

namespace {
/** Ordinary test callback completes its own statistics fence after observing borrowed records. */
struct CompletingRecorder final : Recorder {
    using Recorder::Recorder;

    /** Observe the selection and retire its completed delivery weight.
     * @param batch Borrowed callback selection, retained only when requested by the base recorder.
     * @return Controlled continuation or pause, after completing the statistics fence.
     */
    m::BatchAction onBatch(const m::BorrowedMuxBatch &batch) override {
        const auto action = Recorder::onBatch(batch);
        std::size_t weight = 0;

        for (const auto &record : batch.records())
            weight += record.projections.count();

        deliveryStatistics()->update([&](auto &value) {
            value.inFlightEvents -= weight;
            value.deliveredEvents.add(weight);
        });

        return action;
    }
};
} // namespace

TEST_CASE("byte STREAM partial ACK refreshes pending records before the complete offer releases") {
    auto f = byteStream();
    auto statistics = std::make_shared<c::detail::DeliveryStatisticsState>();
    auto receiver = std::make_shared<CompletingRecorder>(statistics);
    auto handle = open(f, receiver, byteClient(1));
    addByteKeys(f, handle);
    send(f, {{0, u"ALPHA", 1, 10, 0}, {0, u"BETA", 2, 20, 0}});

    for (unsigned i = 0; i < 1000 && f.queue.resources(handle)->queuedRecords != 1; ++i) {
        auto work = turn();
        REQUIRE(f.queue.progressWithoutCallbacks(work));
    }

    REQUIRE(f.queue.resources(handle)->queuedRecords == 1);
    REQUIRE(f.queue.resources(handle)->queueSlots == 1);
    REQUIRE(f.queue.resources().pendingRecords == 2);
    REQUIRE(m::detail::QueueScheduleAccess::streamQueuedRecords(f.queue) == 2);
    const auto stagedBytes = f.queue.resources().eventBytes;
    const auto recordBytes = f.queue.resources(handle)->recordBytes;
    REQUIRE(stagedBytes > 0);
    bool rejected = false;

    for (unsigned i = 0; i < 1000 && !rejected; ++i) {
        auto work = turn();
        work.stream.operations = 0;
        const auto result = f.queue.progressWithoutCallbacks(work);
        rejected = !result && result.error().error == m::QueueError::WORK_LIMIT;
        REQUIRE((result || rejected));
    }

    REQUIRE(rejected);
    CHECK(f.queue.resources().pendingRecords == 2);
    CHECK(m::detail::QueueScheduleAccess::streamQueuedRecords(f.queue) == 2);
    CHECK(m::detail::QueueScheduleAccess::pendingRecords(f.queue) == 2);
    CHECK(f.queue.resources().eventBytes == stagedBytes);
    CHECK(f.queue.resources(handle)->recordBytes == recordBytes);

    for (unsigned i = 0; i < 1000 && m::detail::QueueScheduleAccess::streamQueuedRecords(f.queue) != 1; ++i) {
        auto work = turn();
        REQUIRE(f.queue.progressWithoutCallbacks(work));
    }

    REQUIRE(m::detail::QueueScheduleAccess::streamQueuedRecords(f.queue) == 1);
    CHECK(f.queue.resources().pendingRecords == 1);
    CHECK(m::detail::QueueScheduleAccess::pendingRecords(f.queue) == 1);
    CHECK(f.queue.resources().eventBytes == stagedBytes);
    CHECK(f.queue.resources(handle)->queuedRecords == 1);
    CHECK(f.queue.resources(handle)->recordOwners == 1);
    CHECK(f.queue.resources(handle)->recordBytes == recordBytes);
    CHECK(statistics->snapshot().pendingEvents == 1);
    CHECK(statistics->snapshot().inFlightEvents == 0);
    CHECK(receiver->values.empty());
    until(f, [&] {
        return receiver->values.size() == 2 && f.queue.resources().pendingRecords == 0;
    });
    CHECK(m::detail::QueueScheduleAccess::pendingRecords(f.queue) == 0);
    CHECK(m::detail::QueueScheduleAccess::streamQueuedRecords(f.queue) == 0);
    CHECK(receiver->values == std::vector<std::int64_t>{10, 20});
    CHECK(f.queue.resources().eventBytes == 0);
    CHECK(f.queue.resources(handle)->recordOwners == 0);
    CHECK(f.queue.resources(handle)->recordBytes == 0);
    CHECK(statistics->snapshot().pendingEvents == 0);
    CHECK(statistics->snapshot().inFlightEvents == 0);
    CHECK(statistics->snapshot().deliveredEvents.value == 2);
}

TEST_CASE("byte STREAM compact storage is independent of ordinary registrations") {
    enum class Other { ABSENT, EMPTY, SUBSCRIBED };
    auto other = Other::ABSENT;
    SUBCASE("compact client alone") {
    }
    SUBCASE("ordinary registration has no desired keys") {
        other = Other::EMPTY;
    }
    SUBCASE("ordinary registration receives its own ordinary links") {
        other = Other::SUBSCRIBED;
    }
    auto f = byteStream();
    auto statistics = std::make_shared<c::detail::DeliveryStatisticsState>();
    auto receiver = std::make_shared<CompletingRecorder>(statistics);
    receiver->pause = true;
    auto limits = byteClient(1);
    limits.batchRecordBytes = limits.recordBytes;
    auto handle = open(f, receiver, limits);
    add(f, handle);
    auto liveWork = liveTurn();
    auto source = p::detail::LocalEventOwner::create(liveLimits(), liveWork);
    REQUIRE(source);
    submitEvent(f, flatEvent(f.schema, *source, 10), false);
    until(f, [&] {
        return receiver->values.size() == 2 && f.queue.resources().pendingRecords == 0;
    });
    REQUIRE(f.queue.resources(handle)->paused);
    REQUIRE(f.queue.resources(handle)->queuedRecords == 0);
    REQUIRE(f.queue.resources(handle)->recordOwners == 0);
    auto ordinary = std::make_shared<Recorder>();
    std::optional<m::MuxHandle> second;

    if (other != Other::ABSENT) {
        limits = byteClient(2, false);
        limits.batchRecordBytes = limits.recordBytes;
        second = open(f, ordinary, limits);
        REQUIRE(f.queue.resources(*second)->queueSlots == 2);

        if (other == Other::SUBSCRIBED)
            add(f, *second);
    }

    submitEvent(f, flatEvent(f.schema, *source, 20), true);

    for (unsigned i = 0; i < 1000 && f.queue.resources().pendingRecords != 0; ++i) {
        auto work = turn();
        REQUIRE(f.queue.progressWithoutCallbacks(work));
    }

    REQUIRE(f.queue.resources().pendingRecords == 0);
    CHECK(m::detail::QueueScheduleAccess::pendingRecords(f.queue) == 0);
    CHECK(m::detail::QueueScheduleAccess::streamQueuedRecords(f.queue) == 0);
    REQUIRE_FALSE(handle.terminal());
    CHECK(f.queue.resources(handle)->queuedRecords == 2);
    CHECK(f.queue.resources(handle)->queueSlots == 1);
    CHECK(f.queue.resources(handle)->recordOwners == 2);
    CHECK(statistics->snapshot().pendingEvents == 2);
    CHECK(statistics->snapshot().inFlightEvents == 0);
    CHECK(statistics->snapshot().deliveredEvents.value == 2);
    CHECK(receiver->values == std::vector<std::int64_t>{10, 10});

    if (second) {
        REQUIRE_FALSE(second->terminal());
        CHECK(f.queue.resources(*second)->queuedRecords == (other == Other::SUBSCRIBED ? 2 : 0));
        CHECK(f.queue.resources(*second)->recordOwners == (other == Other::SUBSCRIBED ? 2 : 0));
        CHECK(ordinary->values.empty());
    }

    if (other == Other::SUBSCRIBED) {
        until(f, [&] {
            return ordinary->values.size() == 2;
        });
        CHECK(f.queue.resources(handle)->paused);
        CHECK(f.queue.resources(handle)->queuedRecords == 2);
        CHECK(receiver->values == std::vector<std::int64_t>{10, 10});
        CHECK(f.queue.resources(*second)->recordOwners == 0);
        CHECK(f.queue.resources(*second)->recordBytes == 0);
    }

    receiver->pause = false;
    REQUIRE(handle.requestResume() == m::ControlAdmission::RECORDED);
    until(f, [&] {
        return receiver->values.size() == 4 && (other != Other::SUBSCRIBED || ordinary->values.size() == 2);
    });
    CHECK(receiver->values == std::vector<std::int64_t>{10, 10, 20, 20});
    CHECK(ordinary->values ==
          (other == Other::SUBSCRIBED ? std::vector<std::int64_t>{20, 20} : std::vector<std::int64_t>{}));
    CHECK(f.queue.resources(handle)->recordOwners == 0);
    CHECK(f.queue.resources(handle)->recordBytes == 0);
    CHECK(f.queue.resources(handle)->batchBytes == 0);
    CHECK(f.queue.resources().eventBytes == 0);
    CHECK(statistics->snapshot().pendingEvents == 0);
    CHECK(statistics->snapshot().inFlightEvents == 0);
    CHECK(statistics->snapshot().deliveredEvents.value == 4);
    CHECK(statistics->snapshot().discardedEvents.value == 0);
    CHECK(f.queue.resources().recordBytes == 0);
    CHECK(f.queue.resources().dataItems == 0);
}

TEST_CASE("byte STREAM mixed source forms preserve local FIFO order") {
    bool ordinaryFirst = true;
    SUBCASE("pending ordinary links precede a new compact source range") {
    }
    SUBCASE("pending compact range precedes new ordinary links") {
        ordinaryFirst = false;
    }
    auto f = byteStream();
    auto receiver = std::make_shared<Recorder>();
    auto limits = byteClient(4);
    limits.batchRecordBytes = limits.recordBytes;
    auto handle = open(f, receiver, limits);
    add(f, handle);
    auto liveWork = liveTurn();
    auto source = p::detail::LocalEventOwner::create(liveLimits(), liveWork);
    REQUIRE(source);
    const auto ordinary = [&](std::int64_t value) {
        const std::array fields{c::FieldValueView{c::SerialFieldType::COMPACT_INT, 0, {}, {}},
                                c::FieldValueView{c::SerialFieldType::COMPACT_INT, 1, {}, {}},
                                c::FieldValueView{c::SerialFieldType::COMPACT_INT, value, {}, {}}};
        const std::array rows{p::detail::LocalStreamRow{0, f.schema.recordContext(0), u"ALPHA", fields, {}},
                              p::detail::LocalStreamRow{0, f.schema.recordContext(0), u"ALPHA", fields, {}}};
        auto work = liveTurn();
        auto event = source->stream(rows, work, true);
        REQUIRE(event);

        return std::move(*event);
    };
    submitEvent(f, ordinaryFirst ? ordinary(10) : flatEvent(f.schema, *source, 10), true);

    for (unsigned i = 0; i < 1000 && f.queue.resources().pendingRecords; ++i) {
        auto work = turn();
        REQUIRE(f.queue.progressWithoutCallbacks(work));
    }

    REQUIRE(f.queue.resources().pendingRecords == 0);
    REQUIRE(f.queue.resources(handle)->queuedRecords == 2);
    submitEvent(f, ordinaryFirst ? flatEvent(f.schema, *source, 20) : ordinary(20), true);

    for (unsigned i = 0; i < 1000 && f.queue.resources().pendingRecords; ++i) {
        auto work = turn();
        REQUIRE(f.queue.progressWithoutCallbacks(work));
    }

    REQUIRE(f.queue.resources().pendingRecords == 0);
    REQUIRE(f.queue.resources(handle)->queuedRecords == 4);
    CHECK(receiver->values.empty());
    until(f, [&] {
        return receiver->values.size() == 4;
    });
    CHECK(receiver->values == std::vector<std::int64_t>{10, 10, 20, 20});
    CHECK_FALSE(handle.terminal());
    CHECK(f.queue.resources().eventBytes == 0);
    CHECK(f.queue.resources().recordBytes == 0);
    CHECK(f.queue.resources().dataItems == 0);
}

namespace org::ttldtor::qdcxx::test {
protocol::LiveLimits escrowLiveLimits() {
    return liveLimits();
}

protocol::LiveWork escrowLiveWork() {
    return liveTurn();
}

protocol::LiveEvent receiveEscrowRow(protocol::LiveSession &session, std::int32_t value) {
    (void)admit(session, ready());
    (void)admit(session, description(41, 0));
    const std::array input{Input{0, u"ALPHA", 1, value}};

    return admit(session, data(input, 15));
}

void withEscrowSource(const std::function<void(EscrowSource &)> &run, bool shared) {
    auto f = byteStream();
    auto sw = liveTurn();
    auto owner = protocol::detail::LocalEventOwner::create(liveLimits(), sw).value();

    struct SourceContext {
        Fixture &graph;
        protocol::detail::LocalEventOwner &owner;
    } context{f, owner};

    auto submit = [](void *opaque) {
        auto &source = *static_cast<SourceContext *>(opaque);
        submitEvent(source.graph, flatEvent(source.graph.schema, source.owner, 10, false, 10), true);
    };
    EscrowSource source{f.queue,
                        f.schema,
                        byteClient(4, shared),
                        turn,
                        submitTurn,
                        &context,
                        submit,
                        allocationFault,
                        allocationAllowance,
                        allocationRequests,
                        {heldDeletePointer, deleteEntered, deleteContinue}};
    run(source);
}
} // namespace org::ttldtor::qdcxx::test

#if defined(ORG_TTLDTOR_QDCXX_MUX_QUEUE_HAS_FEED)
namespace org::ttldtor::qdcxx::test {
std::pair<protocol::LiveEvent, protocol::LiveEvent> nativeHistoryPendingFrames(protocol::LiveSession &session) {
    const Input first[]{{0, u"ALPHA", 0, 10, 4}, {0, u"BRAVO", 0, 20, 4}};
    auto initial = ::admit(session, ::data(first, 20));
    std::array<Input, 16> next;
    next.fill({0, u"MISS", 1, 10, 0});
    next.back() = {0, u"ALPHA", 0, 0, 2};
    auto frame = ::admit(session, ::data(next, 20));
    std::array<std::size_t, 16> positions{};

    for (std::size_t i = 0; i < positions.size(); ++i) {
        positions[i] = i;
    }

    auto work = ::liveTurn();
    constexpr auto room = std::size_t{4} * 1024 * 1024;
    auto slice = protocol::detail::StripeEventAccess::select(frame, positions, {room, room, room}, work);

    if (!slice) {
        throw std::runtime_error("HISTORY retained slice fixture");
    }

    return {std::move(initial), std::move(*slice)};
}

NativeFamilySource nativeFamilySource() {
    auto local = ::schema();
    auto live = ::session(local);

    return {std::move(local), std::move(live), allocationFault, allocationAllowance, allocationRequests};
}

std::pair<mux::MuxQueue, mux::ClientLimits> nativeFamilyStream(const core::LocalSchema &schema,
                                                               mux::ClientLimits limits, std::size_t rows) {
    auto source = collectors::StreamLimits{0, 0, 4 * 1024 * 1024, 8 * 1024 * 1024};
    source.resourcePolicy = collectors::StreamByteResourcePolicy{};
    auto aggregate = ::queueLimits();
    aggregate.sourceRecords = aggregate.routeRecords = aggregate.batchRecords = aggregate.cleanupRecords = 0;
    aggregate.dataItems = aggregate.batchOwners = 0;
    aggregate.resourcePolicy = mux::QueueByteResourcePolicy{65536, 512};
    auto work = ::turn();
    const auto interest = ::muxLimits();
    auto queue = mux::MuxQueue::createStream(schema, interest, ::desiredLimits(), source, aggregate, work);

    if (!queue) {
        throw std::runtime_error("STREAM fixture creation failed");
    }

    const auto geometry = mux::detail::QueueScheduleAccess::clientStorageGeometry(schema.records().size(),
                                                                                  interest.entries, limits, true);

    if (!geometry) {
        throw std::runtime_error("STREAM fixture geometry failed");
    }

    limits.metadataBytes = geometry->fixedControlBytes + rows * geometry->dataSlotBytes;

    return {std::move(*queue), limits};
}

mux::QueueWork nativeFamilyWork() {
    return ::turn();
}

mux::QueueSubmitWork nativeFamilySubmit() {
    return ::submitTurn();
}

protocol::LiveEvent nativeBoundEvent(const core::LocalSchema &schema, core::SubscriptionFamily family, bool separate) {
    core::detail::RecordByteBudget physical(1024 * 1024);
    auto binding = core::detail::RecordBlockBinding::create(core::LocalSchema(schema), {37, 9}, physical);

    if (!binding) {
        throw std::runtime_error("bound source");
    }

    const std::array values{core::FieldValueView{core::SerialFieldType::COMPACT_INT, 0, {}, {}},
                            core::FieldValueView{core::SerialFieldType::COMPACT_INT, 1, {}, {}},
                            core::FieldValueView{core::SerialFieldType::COMPACT_INT, 81, {}, {}}};
    std::array<core::detail::RecordBlockInput, 1> input{{{schema.recordContext(0), u"BOUND", values, {}}}};
    input[0].metadata.flags = family == core::SubscriptionFamily::HISTORY ? 4 : 0;
    auto block = core::detail::SharedRecordBlock::copy(*binding, input, physical,
                                                       separate ? core::detail::RecordPayloadResidency::SEPARATE_BINDING
                                                                : core::detail::RecordPayloadResidency::WHOLE_RETAINED);

    if (!block) {
        throw std::runtime_error("bound batch");
    }

    auto work = ::liveTurn();
    auto owner = protocol::detail::LocalEventOwner::create(::liveLimits(), work, separate ? *binding : nullptr);

    if (!owner) {
        throw std::runtime_error("bound epoch");
    }

    const auto payload = core::detail::SharedRecordPayload::row(*block, 0);
    const std::array<protocol::detail::LocalStreamRow, 1> row{
        {{0, schema.recordContext(0), payload->symbol(), payload->fields(), payload, input[0].metadata.flags}}};
    const auto type = family == core::SubscriptionFamily::HISTORY ? protocol::LiveDataMessage::HISTORY_DATA
                                                                  : protocol::LiveDataMessage::TICKER_DATA;
    auto event = owner->stream(row, work, true, type);

    if (!event) {
        throw std::runtime_error("bound frame");
    }

    return std::move(*event);
}

protocol::LiveEvent nativeFamilyEvent(protocol::LiveSession &source, core::SubscriptionFamily family,
                                      std::u16string_view symbol, std::int64_t time, std::int32_t value,
                                      std::int32_t flags) {
    const Input row[]{{0, symbol, time, value, flags}};

    return ::admit(source, ::data(row, family == core::SubscriptionFamily::HISTORY ? 20 : 10));
}
} // namespace org::ttldtor::qdcxx::test
#endif
