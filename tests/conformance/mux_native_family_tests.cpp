// Copyright (c) 2026 ttldtor.
// SPDX-License-Identifier: BSL-1.0
#include "../../src/api/receiving_byte_catalog.hpp"
#include "../../src/core/subscription_state_access.hpp"
#include "../../src/mux/interest_transaction.hpp"
#include "../../src/mux/queue_replace.hpp"
#include "../../src/protocol/shared_record_access.hpp"
#include "mux_native_family_fixture.hpp"
#include "qd/encoding/compact.hpp"
#include "qd/encoding/utf_char.hpp"
#include <algorithm>
#include <array>
#include <barrier>
#include <doctest/doctest.h>
#include <initializer_list>
#include <limits>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {
namespace q = org::ttldtor::qdcxx;
namespace core = q::core;
namespace mux = q::mux;
namespace api = q::api;
namespace collectors = q::collectors;
using Family = core::SubscriptionFamily;
using Domains = mux::detail::NativeLaneByteDomains;
using Cause = core::detail::RecordBlockError;
constexpr std::size_t ROOM = 4 * 1024 * 1024;
constexpr auto NO_FAULT = std::numeric_limits<std::size_t>::max();

struct Observe {
    q::test::NativeFamilySource &source;

    Observe(q::test::NativeFamilySource &value, std::size_t ordinal) : source(value) {
        source.allocations = 0;
        source.allowance = ordinal;
        source.fault = true;
    }

    ~Observe() {
        source.fault = false;
    }
};

collectors::detail::NativeFamilyCatalog catalog(const core::LocalSchema &local) {
    api::EventRegistryWork work{};
    auto registry = api::EventRegistry::create(local, {}, {}, work);
    REQUIRE(registry);
    core::detail::RecordByteBudget input(ROOM);
    auto receipt = api::detail::retainReceivingRegistry(*registry, input.state());
    REQUIRE(receipt);

    return {api::detail::receivingSchemaOrigin(*receipt), input.state()};
}

auto create(const collectors::detail::NativeFamilyCatalog &origin, const Domains &lane, Family family,
            mux::QueueWork &work, Cause *pressure = nullptr) {
    using Access = mux::detail::QueueReplaceAccess;

    return family == Family::STREAM
               ? Access::createStreamBytes(origin, lane, core::SubscriptionSelectorPolicy::EXACT_ONLY, {4096, 4096},
                                           work, pressure)
           : family == Family::TICKER
               ? Access::createTickerBytes(origin, lane, {false, 100}, {4096, 4096}, work, pressure)
               : Access::createHistoryBytes(origin, lane, {false, 100, 10000}, {4096, 4096}, work, pressure);
}

mux::ClientLimits consumerBytes() {
    mux::ClientLimits result{};
    result.metadataBytes = 32 * 1024;
    result.recordBytes = 64 * 1024;
    result.batchBytes = 64 * 1024;
    result.batchRecordBytes = result.recordBytes;

    return result;
}

struct Receiver final : mux::MuxConsumer {
    std::vector<std::int64_t> values;
    std::optional<mux::OwnedMuxBatch> retained;
    bool keepBatch = true;

    mux::BatchAction onBatch(const mux::BorrowedMuxBatch &batch) override {
        for (const auto &row : batch.records()) {
            if (row.typedValues.size() > 2) {
                values.push_back(row.typedValues[2].raw);
            }
        }

        if (keepBatch) {
            retained = batch.retain();
        }

        return mux::BatchAction::CONTINUE;
    }
};

template <class Ready> void pump(mux::MuxQueue &queue, Ready ready) {
    for (std::size_t i = 0; i < 1024 && !ready(); ++i) {
        auto work = q::test::nativeFamilyWork();
        auto progress = queue.progress(work);
        INFO("progress error=", progress ? -1 : int(progress.error().error));
        REQUIRE(progress);
    }

    REQUIRE(ready());
}

/** Encode a complete STREAM wire frame through the same codecs and actual prepared session as native families. */
q::protocol::LiveEvent nativeStreamEvent(q::protocol::LiveSession &session, std::span<const std::int32_t> values,
                                         bool alternateSymbols = false) {
    namespace encoding = q::encoding;
    std::vector<std::byte> payload;
    const auto number = [](std::vector<std::byte> &output, std::int64_t value) {
        std::array<std::byte, 9> bytes{};
        const auto written = encoding::writeCompactLong(value, bytes);
        output.insert(output.end(), bytes.begin(), bytes.begin() + static_cast<std::ptrdiff_t>(written.written));
    };

    for (std::size_t i = 0; i < values.size(); ++i) {
        payload.push_back(std::byte{0xfd});
        number(payload, 3);

        const auto symbol = alternateSymbols && i % 2 ? std::u16string_view(u"TWO") : std::u16string_view(u"ONE");

        for (const auto unit : symbol) {
            std::array<std::byte, 4> bytes{};
            const auto written = encoding::writeUtfChar(unit, bytes);
            payload.insert(payload.end(), bytes.begin(), bytes.begin() + static_cast<std::ptrdiff_t>(written.written));
        }

        number(payload, 41);
        number(payload, 0);
        number(payload, 0);
        number(payload, values[i]);
    }

    std::vector<std::byte> body;
    number(body, 15);
    body.insert(body.end(), payload.begin(), payload.end());
    std::vector<std::byte> frame;
    number(frame, static_cast<std::int64_t>(body.size()));
    frame.insert(frame.end(), body.begin(), body.end());
    q::protocol::LiveWork work{10000, 10000000, 10000000, 10000000};
    auto admitted = session.feed(frame, work);
    REQUIRE(admitted.status == q::protocol::LiveStatus::EVENT);
    REQUIRE(admitted.accepted == frame.size());
    REQUIRE(admitted.event);

    return std::move(*admitted.event);
}

/** A byte-work window is deliberately smaller than the complete frame; allow enough owner turns to drain it. */
template <class Ready> void pumpNativeStream(mux::MuxQueue &queue, Ready ready) {
    for (std::size_t i = 0; i < 20000 && !ready(); ++i) {
        auto work = q::test::nativeFamilyWork();
        const auto progress = queue.progress(work);
        INFO("STREAM progress error=", progress ? -1 : int(progress.error().error));
        REQUIRE(progress);
    }

    REQUIRE(ready());
}

struct StreamPreparation final : mux::detail::QueuePreOffer {
    bool ready = false;
    bool consume = false;
    std::size_t commits = 0;
    std::size_t aborts = 0;

    std::expected<bool, mux::QueueFailure> prepare(const mux::detail::QueuePreOfferSelection &,
                                                   mux::QueueWork &) override {
        return ready;
    }

    void commit(mux::detail::QueuePreOfferCommit &token) noexcept override {
        ++commits;

        if (consume) {
            static_cast<void>(token.consume());
        }
    }

    void abort() noexcept override {
        ++aborts;
    }
};
} // namespace

namespace {
/** One decoded wire row; all rows use the fixture's real sender 41 and local record 0. */
struct NativeTickerMappingRow {
    std::u16string_view symbol; ///< Exact non-null symbol encoded into the complete frame.
    std::int32_t value;         ///< Distinct payload used to detect delivery of a withdrawn key.
};

/** Copy callback payloads while their borrowed batch is alive. */
struct NativeTickerMappingReceiver final : mux::MuxConsumer {
    std::vector<std::pair<std::u16string, std::int64_t>> rows; ///< Owned exact delivered symbols and values.

    /** Consume synchronously without retaining queue storage.
     * @param batch Actual logical native-family delivery.
     * @return Continue delivery after copying its observable rows.
     */
    mux::BatchAction onBatch(const mux::BorrowedMuxBatch &batch) override {
        for (const auto &row : batch.records()) {
            if (row.typedValues.size() > 2) {
                rows.emplace_back(row.symbol, row.typedValues[2].raw);
            }
        }

        return mux::BatchAction::CONTINUE;
    }
};

/** Encode one complete TICKER frame using actual codecs and the fixture's prepared native session.
 * @param session Real decoder with sparse sender 41 bound to local record 0.
 * @param rows Exact complete frame in deliberately selected source encounter order.
 * @return Actual admitted immutable protocol event.
 */
q::protocol::LiveEvent nativeTickerMappingEvent(q::protocol::LiveSession &session,
                                                std::span<const NativeTickerMappingRow> rows) {
    std::vector<std::byte> payload;
    const auto number = [](std::vector<std::byte> &output, std::int64_t value) {
        std::array<std::byte, 9> bytes{};
        const auto written = q::encoding::writeCompactLong(value, bytes);
        output.insert(output.end(), bytes.begin(), bytes.begin() + static_cast<std::ptrdiff_t>(written.written));
    };

    for (const auto &row : rows) {
        payload.push_back(std::byte{0xfd});
        number(payload, static_cast<std::int64_t>(row.symbol.size()));

        for (const auto unit : row.symbol) {
            std::array<std::byte, 4> bytes{};
            const auto written = q::encoding::writeUtfChar(unit, bytes);
            payload.insert(payload.end(), bytes.begin(), bytes.begin() + static_cast<std::ptrdiff_t>(written.written));
        }

        number(payload, 41);
        number(payload, 0);
        number(payload, 0);
        number(payload, row.value);
    }

    std::vector<std::byte> body;
    number(body, 10);
    body.insert(body.end(), payload.begin(), payload.end());
    std::vector<std::byte> frame;
    number(frame, static_cast<std::int64_t>(body.size()));
    frame.insert(frame.end(), body.begin(), body.end());
    q::protocol::LiveWork work{10000, 10000000, 10000000, 10000000};
    auto admitted = session.feed(frame, work);
    REQUIRE(admitted.status == q::protocol::LiveStatus::EVENT);
    REQUIRE(admitted.accepted == frame.size());
    REQUIRE(admitted.event);

    return std::move(*admitted.event);
}

/** Drain this test's single-client queue through one complete idle scheduler round.
 * Four keys need at most four route and four callback actions, plus command/sync/release and an idle round.
 * @param queue Actual funded native TICKER owner with exactly one registration and at most four cached keys.
 */
void settleNativeTickerMapping(mux::MuxQueue &queue) {
    constexpr std::size_t MAX_FRAME_KEYS = 4;
    constexpr std::size_t MAX_OWNER_TURNS = mux::detail::QUEUE_PHASES * (2 * MAX_FRAME_KEYS + 4);
    std::size_t idle = 0;

    for (std::size_t turn = 0; turn < MAX_OWNER_TURNS && idle < mux::detail::QUEUE_PHASES; ++turn) {
        auto work = q::test::nativeFamilyWork();
        const auto progress = queue.progress(work);
        INFO("TICKER mapping turn=", turn, " error=", progress ? -1 : int(progress.error().error));
        REQUIRE(progress);
        idle = progress->kind == mux::QueueProgressKind::IDLE ? idle + 1 : 0;
    }

    REQUIRE(idle == mux::detail::QUEUE_PHASES);
}
} // namespace

TEST_CASE("native logical TICKER mapping preserves source positions through replacement withdrawal and refusal" *
          doctest::skip(!core::detail::qualifiedRecordControlBytes<int>().has_value())) {
    using Access = mux::detail::QueueReplaceAccess;
    auto source = q::test::nativeFamilySource();
    const auto origin = catalog(source.schema);
    auto lane = Domains::create(ROOM, ROOM, ROOM, ROOM);
    REQUIRE(lane);
    auto work = q::test::nativeFamilyWork();
    auto queue = create(origin, *lane, Family::TICKER, work);
    REQUIRE(queue);
    const auto limits = consumerBytes();
    auto logical = mux::detail::NativeConsumerBytes::create(lane->queue, limits.metadataBytes, limits.recordBytes,
                                                            limits.batchBytes);
    REQUIRE(logical);
    const std::array<mux::detail::NativeQueueOpen, 1> entries{{{&*queue, lane->queue, limits}}};
    auto prepared = Access::prepareOpen(entries, *logical);
    REQUIRE(prepared);
    auto receiver = std::make_shared<NativeTickerMappingReceiver>();
    auto handle = Access::openPrepared(*queue, (*prepared)[0], receiver, work);
    REQUIRE(handle);
    const auto context = source.schema.recordContext(0);
    std::size_t acceptedRows = 0;
    std::size_t deliveredRows = 0;
    const auto applied = [&](mux::MuxCommandTicket &ticket) {
        settleNativeTickerMapping(*queue);
        const auto result = ticket.result();
        REQUIRE(result);
        REQUIRE(result->status == mux::CommandStatus::APPLIED);
        REQUIRE(handle->state() == mux::QueueClientState::ACTIVE);
    };
    const auto replace = [&](std::span<const core::SubscriptionRequest> wanted) {
        auto submit = q::test::nativeFamilySubmit();
        auto ticket = handle->replace(wanted, submit);
        REQUIRE(ticket);
        applied(*ticket);
    };
    const auto checkRows = [&](std::initializer_list<NativeTickerMappingRow> expected) {
        std::vector<std::pair<std::u16string, std::int64_t>> wanted;

        for (const auto &row : expected) {
            wanted.emplace_back(row.symbol, row.value);
        }

        std::ranges::sort(wanted);
        std::ranges::sort(receiver->rows);
        CHECK(receiver->rows == wanted);
        deliveredRows += wanted.size();
        receiver->rows.clear();
        CHECK(queue->resources().pendingRecords == 0);
        const auto resources = queue->resources(*handle);
        REQUIRE(resources);
        CHECK(resources->queuedRecords == 0);
        CHECK_FALSE(handle->terminal());
    };
    const auto admit = [&](std::initializer_list<NativeTickerMappingRow> rows) {
        auto event = nativeTickerMappingEvent(source.session, {rows.begin(), rows.size()});
        auto admissionWork = q::test::nativeFamilyWork();
        const auto result = queue->admit(std::move(event), admissionWork);
        REQUIRE(result);
        CHECK(result->records == rows.size());
        acceptedRows += rows.size();
    };
    const auto send = [&](std::initializer_list<NativeTickerMappingRow> rows,
                          std::initializer_list<NativeTickerMappingRow> expected) {
        admit(rows);
        settleNativeTickerMapping(*queue);
        checkRows(expected);
    };
    const std::array<core::SubscriptionRequest, 2> initial{{{{context, u"BRAVO"}, {}}, {{context, u"ALPHA"}, {}}}};
    replace(initial);

    SUBCASE("different Mux source and wire orders retain exact withdrawal and same-count replacement") {
        const std::array<core::SubscriptionRequest, 3> wanted{
            {{{context, u"CHARLIE"}, {}}, {{context, u"ALPHA"}, {}}, {{context, u"BRAVO"}, {}}}};
        replace(wanted);
        send({{u"ALPHA", 201}, {u"CHARLIE", 203}, {u"BRAVO", 202}},
             {{u"ALPHA", 201}, {u"BRAVO", 202}, {u"CHARLIE", 203}});
        admit({{u"ALPHA", 301}, {u"CHARLIE", 303}, {u"BRAVO", 302}});
        constexpr std::size_t FRAME_KEYS = 3;
        constexpr std::size_t ROUTE_TURNS = mux::detail::QUEUE_PHASES * (FRAME_KEYS + 1);
        bool routed = false;

        for (std::size_t turn = 0; turn < ROUTE_TURNS && !routed; ++turn) {
            auto routingWork = q::test::nativeFamilyWork();
            REQUIRE(queue->progressWithoutCallbacks(routingWork));
            const auto resources = queue->resources(*handle);
            REQUIRE(resources);
            routed = resources->queuedRecords == FRAME_KEYS;
        }

        REQUIRE(routed);
        CHECK(receiver->rows.empty());
        auto submit = q::test::nativeFamilySubmit();
        const std::array<core::SubscriptionKey, 1> removed{{{context, u"BRAVO"}}};
        auto removal = handle->remove(removed, submit);
        REQUIRE(removal);
        applied(*removal);
        checkRows({{u"ALPHA", 301}, {u"CHARLIE", 303}});
        const std::array<core::SubscriptionRequest, 1> returned{{{{context, u"BRAVO"}, {}}}};
        submit = q::test::nativeFamilySubmit();
        auto addition = handle->add(returned, submit);
        REQUIRE(addition);
        applied(*addition);
        checkRows({});
        send({{u"BRAVO", 402}, {u"ALPHA", 401}, {u"CHARLIE", 403}},
             {{u"ALPHA", 401}, {u"BRAVO", 402}, {u"CHARLIE", 403}});
        const std::array<core::SubscriptionRequest, 3> sameCount{
            {{{context, u"DELTA"}, {}}, {{context, u"ALPHA"}, {}}, {{context, u"BRAVO"}, {}}}};
        replace(sameCount);
        checkRows({});
        send({{u"BRAVO", 502}, {u"CHARLIE", 599}, {u"DELTA", 504}, {u"ALPHA", 501}},
             {{u"ALPHA", 501}, {u"BRAVO", 502}, {u"DELTA", 504}});
        replace({});
        CHECK(queue->aggregateEntries().empty());
        send({{u"ALPHA", 601}, {u"BRAVO", 602}, {u"DELTA", 604}}, {});
    }

    SUBCASE("insufficient desired work preserves the old mapping before a funded publication retry") {
        const std::array<core::SubscriptionRequest, 3> wanted{
            {{{context, u"CHARLIE"}, {}}, {{context, u"ALPHA"}, {}}, {{context, u"BRAVO"}, {}}}};
        const auto oldRevision = queue->revision();
        auto replacementWork = q::test::nativeFamilyWork();
        replacementWork.desired.keyVisits = 0;
        const std::array<mux::detail::QueueReplacement, 1> replacements{
            {{&*queue, &*handle, wanted, &replacementWork}}};
        const auto denied = Access::replace(replacements, wanted.size(), oldRevision + 1);
        REQUIRE_FALSE(denied);
        CHECK(denied.error().error == mux::QueueError::WORK_LIMIT);
        CHECK(queue->revision() == oldRevision);
        CHECK(queue->aggregateEntries().size() == initial.size());
        CHECK(handle->state() == mux::QueueClientState::ACTIVE);
        send({{u"CHARLIE", 99}, {u"BRAVO", 12}, {u"ALPHA", 11}}, {{u"ALPHA", 11}, {u"BRAVO", 12}});
        replacementWork = q::test::nativeFamilyWork();
        REQUIRE(Access::replace(replacements, wanted.size(), oldRevision + 1));
        settleNativeTickerMapping(*queue);
        checkRows({});
        CHECK(queue->revision() > oldRevision);
        send({{u"BRAVO", 22}, {u"CHARLIE", 23}, {u"ALPHA", 21}}, {{u"ALPHA", 21}, {u"BRAVO", 22}, {u"CHARLIE", 23}});
    }

    SUBCASE("foreign same-local-id input is rejected and direct actual mapping lookup stays unmapped") {
        send({{u"BRAVO", 42}, {u"ALPHA", 41}}, {{u"ALPHA", 41}, {u"BRAVO", 42}});
        auto foreign = q::test::nativeFamilySource();
        const std::array<NativeTickerMappingRow, 1> rows{{{u"BRAVO", 777}}};
        auto event = nativeTickerMappingEvent(foreign.session, rows);
        REQUIRE(event.records().size() == 1);
        CHECK(event.records().front().localId == 0);
        CHECK_FALSE(event.records().front().context.matches(context));
        auto admissionWork = q::test::nativeFamilyWork();
        const auto denied = queue->admit(std::move(event), admissionWork);
        REQUIRE_FALSE(denied);
        CHECK(denied.error().error == mux::QueueError::INVALID_CONTEXT);
        CHECK(event.residentBytes() > 0);
        CHECK(queue->state() == mux::QueueState::OPEN);
        CHECK(queue->resources().pendingRecords == 0);
        std::size_t visits = 0;
        const auto visit = +[](void *argument, const collectors::TickerValue &) noexcept {
            ++*static_cast<std::size_t *>(argument);
        };
        auto observationWork = q::test::nativeFamilyWork();
        const auto unmapped = queue->visitTickerLatest(*handle, {foreign.schema.recordContext(0), u"BRAVO"},
                                                       observationWork, &visits, visit);
        REQUIRE(unmapped);
        CHECK(*unmapped == mux::TickerLatestObservation::UNMAPPED);
        CHECK(visits == 0);
        observationWork = q::test::nativeFamilyWork();
        const auto own = queue->visitTickerLatest(*handle, {context, u"BRAVO"}, observationWork, &visits, visit);
        REQUIRE(own);
        CHECK(*own == mux::TickerLatestObservation::VISITED);
        CHECK(visits == 1);
        send({{u"ALPHA", 51}, {u"BRAVO", 52}}, {{u"ALPHA", 51}, {u"BRAVO", 52}});
    }

    queue->requestStop(mux::StopMode::GRACEFUL);
    pump(*queue, [&] {
        return queue->terminal().has_value();
    });
    const auto terminal = queue->terminal();
    const auto clientTerminal = handle->terminal();
    REQUIRE(terminal);
    REQUIRE(clientTerminal);
    CHECK(terminal->outcome == mux::TerminalOutcome::DRAINED);
    CHECK_FALSE(terminal->primary);
    CHECK_FALSE(terminal->hadGap);
    CHECK_FALSE(terminal->unknownEligibility);
    CHECK_FALSE(terminal->unknownUpstreamLoss);
    CHECK(terminal->counts.acceptedRecords == acceptedRows);
    CHECK(terminal->counts.discarded == 0);
    CHECK(terminal->counts.sourceRecordsDiscarded == 0);
    CHECK(clientTerminal->outcome == mux::TerminalOutcome::DRAINED);
    CHECK_FALSE(clientTerminal->primary);
    CHECK_FALSE(clientTerminal->hadGap);
    CHECK_FALSE(clientTerminal->unknownEligibility);
    CHECK(clientTerminal->counts.callbackCompletedRecords == deliveredRows);
}

namespace {
/** Actual component geometry for the single-client native replacement used below. */
struct NativeTickerOverlapQuote {
    std::size_t initialCore; ///< Fixed plus published old desired index.
    std::size_t initialMux;  ///< Fixed, client and published old interest bank.
    std::size_t corePeak;    ///< Old desired state, candidate and simultaneously required input scratch.
    std::size_t stagedMux;   ///< Both interest banks retained while the derived candidate is prepared.
    std::size_t muxPeak;     ///< Preparatory interest scratch peak, before derived preparation.

    /** Sum the simultaneously mandatory component storage, excluding independently held reservations.
     * @return Exact shared INDEX capacity required at the derived candidate frontier.
     */
    std::size_t combined() const noexcept {
        return corePeak + stagedMux;
    }
};

/** Quote real funded components with the same schema, one client and exact request sequence as the queue.
 * @param schema Actual immutable source provenance.
 * @param initial Unique exact keys initially published in both components.
 * @param wanted Unique exact replacement keys in native Mux request order.
 * @return Observed allocator-request geometry; no copied layout formula or test-only production API.
 */
NativeTickerOverlapQuote quoteNativeTickerOverlap(const core::LocalSchema &schema,
                                                  std::span<const core::SubscriptionRequest> initial,
                                                  std::span<const core::SubscriptionRequest> wanted) {
    using CoreAccess = core::detail::SubscriptionStateAccess;
    using MuxAccess = mux::detail::MuxStateAccess;
    core::detail::RecordByteBudget desiredIndex(ROOM);
    auto desired = CoreAccess::createFunded(schema, Family::TICKER, core::SubscriptionSelectorPolicy::EXACT_ONLY,
                                            desiredIndex.state());
    REQUIRE(desired);
    auto work = q::test::nativeFamilyWork();
    REQUIRE(desired->replace(initial, work.desired));
    const auto initialCore = CoreAccess::ownedIndexBytes(*desired);
    work = q::test::nativeFamilyWork();
    auto coreCandidate = CoreAccess::prepareReplace(*desired, wanted, work.desired);
    REQUIRE(coreCandidate);
    const auto corePeak = desiredIndex.state()->peak.load();
    // The multi-key candidate's input scratch is gone on return, but its simultaneous peak remains observed.
    REQUIRE(corePeak > CoreAccess::ownedIndexBytes(*desired));
    core::detail::RecordByteBudget interestIndex(ROOM);
    auto interest = MuxAccess::createFunded(std::make_shared<const core::LocalSchema>(schema), Family::TICKER,
                                            interestIndex.state(), work.interest);
    REQUIRE(interest);
    work = q::test::nativeFamilyWork();
    auto client = MuxAccess::createClient(*interest, work.interest);
    REQUIRE(client);
    work = q::test::nativeFamilyWork();
    REQUIRE(interest->replace(*client, initial, work.interest));
    const auto initialMux = interest->storageBytes();
    work = q::test::nativeFamilyWork();
    auto muxCandidate = MuxAccess::prepareReplace(*interest, *client, wanted, work.interest);
    REQUIRE(muxCandidate);
    const auto stagedMux = interest->storageBytes();
    const auto muxPeak = interestIndex.state()->peak.load();
    MuxAccess::discard(*interest, *muxCandidate);

    return {initialCore, initialMux, corePeak, stagedMux, muxPeak};
}
} // namespace

TEST_CASE("native logical TICKER replacement distinguishes mandatory index overlap from external occupancy" *
          doctest::skip(!core::detail::qualifiedRecordControlBytes<int>().has_value())) {
    using Access = mux::detail::QueueReplaceAccess;
    auto source = q::test::nativeFamilySource();
    const auto context = source.schema.recordContext(0);
    const std::array<core::SubscriptionRequest, 1> initial{{{{context, u"OLD"}, {}}}};
    const std::array<core::SubscriptionRequest, 8> wanted{{{{context, u"SEVEN"}, {}},
                                                           {{context, u"ONE"}, {}},
                                                           {{context, u"OLD"}, {}},
                                                           {{context, u"SIX"}, {}},
                                                           {{context, u"TWO"}, {}},
                                                           {{context, u"FIVE"}, {}},
                                                           {{context, u"THREE"}, {}},
                                                           {{context, u"FOUR"}, {}}}};
    const auto quote = quoteNativeTickerOverlap(source.schema, initial, wanted);
    REQUIRE(quote.combined() > 0);
    // Each whole component fits separately; it is their mandatory overlap that determines the derived frontier.
    REQUIRE(quote.corePeak < quote.combined() - 1);
    REQUIRE(quote.stagedMux < quote.combined() - 1);
    REQUIRE(quote.initialCore + quote.muxPeak < quote.combined() - 1);
    std::size_t indexCapacity = quote.combined();
    bool intrinsicShortfall = false;
    bool externalOccupancy = false;

    SUBCASE("one byte below combined mandatory storage is a finite permanent refusal") {
        --indexCapacity;
        intrinsicShortfall = true;
    }
    SUBCASE("the exact combined boundary admits both components and the old state") {
    }
    SUBCASE("one externally held byte at the exact boundary is retryable until release") {
        externalOccupancy = true;
    }

    const auto origin = catalog(source.schema);
    const auto control = core::detail::qualifiedRecordControlBytes<core::detail::RecordByteState>();
    REQUIRE(control);
    auto lane = Domains::create(indexCapacity + *control, ROOM, ROOM, ROOM);
    REQUIRE(lane);
    CHECK(lane->collector.index->capacity == indexCapacity);
    auto work = q::test::nativeFamilyWork();
    auto queue = create(origin, *lane, Family::TICKER, work);
    REQUIRE(queue);
    const auto limits = consumerBytes();
    auto logical = mux::detail::NativeConsumerBytes::create(lane->queue, limits.metadataBytes, limits.recordBytes,
                                                            limits.batchBytes);
    REQUIRE(logical);
    const std::array<mux::detail::NativeQueueOpen, 1> entries{{{&*queue, lane->queue, limits}}};
    auto prepared = Access::prepareOpen(entries, *logical);
    REQUIRE(prepared);
    auto receiver = std::make_shared<Receiver>();
    receiver->keepBatch = false;
    auto handle = Access::openPrepared(*queue, (*prepared)[0], receiver, work);
    REQUIRE(handle);
    auto submit = q::test::nativeFamilySubmit();
    auto initialTicket = handle->replace(initial, submit);
    REQUIRE(initialTicket);
    settleNativeTickerMapping(*queue);
    const auto initialResult = initialTicket->result();
    REQUIRE(initialResult);
    REQUIRE(initialResult->status == mux::CommandStatus::APPLIED);
    REQUIRE(handle->state() == mux::QueueClientState::ACTIVE);
    REQUIRE(queue->resources().muxBytes == quote.initialMux);
    const auto baseline = lane->collector.index->used.load();
    REQUIRE(baseline == quote.initialMux + quote.initialCore);
    std::size_t acceptedRows = 0;
    std::size_t deliveredRows = 0;
    const auto send = [&](std::u16string_view symbol, std::int32_t value, bool selected) {
        auto event = q::test::nativeFamilyEvent(source.session, Family::TICKER, symbol, 0, value);
        auto admissionWork = q::test::nativeFamilyWork();
        REQUIRE(queue->admit(std::move(event), admissionWork));
        ++acceptedRows;
        settleNativeTickerMapping(*queue);

        if (selected) {
            REQUIRE(receiver->values == std::vector<std::int64_t>{value});
            ++deliveredRows;
        } else {
            CHECK(receiver->values.empty());
        }

        receiver->values.clear();
        CHECK(queue->resources().pendingRecords == 0);
        const auto resources = queue->resources(*handle);
        REQUIRE(resources);
        CHECK(resources->queuedRecords == 0);
        CHECK_FALSE(handle->terminal());
    };
    send(u"OLD", 11, true);
    REQUIRE(lane->collector.index->used.load() == baseline);
    const auto oldRevision = queue->revision();
    auto replacementWork = q::test::nativeFamilyWork();
    const std::array<mux::detail::QueueReplacement, 1> replacements{{{&*queue, &*handle, wanted, &replacementWork}}};
    const auto unchanged = [&] {
        CHECK(queue->revision() == oldRevision);
        const auto aggregate = queue->aggregateEntries();
        REQUIRE(aggregate.size() == 1);
        CHECK(aggregate.front().key.symbol == u"OLD");
        CHECK(handle->state() == mux::QueueClientState::ACTIVE);
    };

    if (intrinsicShortfall) {
        const auto denied = Access::replace(replacements, wanted.size(), oldRevision + 1);
        REQUIRE_FALSE(denied);
        CHECK(denied.error().error == mux::QueueError::SOURCE_FAILURE);
        REQUIRE(denied.error().source);
        CHECK(std::get<core::SubscriptionError>(*denied.error().source) == core::SubscriptionError::RESOURCE_LIMIT);
        CHECK(lane->collector.index->used.load() == baseline);
        unchanged();
        send(u"ONE", 99, false);
        send(u"OLD", 12, true);
        // The producer command must complete with rejection instead of leaving a perpetually BUSY head.
        submit = q::test::nativeFamilySubmit();
        auto ticket = handle->replace(wanted, submit);
        REQUIRE(ticket);
        settleNativeTickerMapping(*queue);
        const auto result = ticket->result();
        REQUIRE(result);
        CHECK(result->status == mux::CommandStatus::REJECTED);
        CHECK(result->error == mux::MuxError::RESOURCE_LIMIT);
        const auto resources = queue->resources(*handle);
        REQUIRE(resources);
        CHECK(resources->queuedCommands == 0);
        CHECK(lane->collector.index->used.load() == baseline);
        unchanged();
        send(u"OLD", 13, true);
    } else {
        if (externalOccupancy) {
            {
                core::detail::RecordByteReservation foreign(lane->collector.index, 1);
                const auto denied = Access::replace(replacements, wanted.size(), oldRevision + 1);
                REQUIRE_FALSE(denied);
                CHECK(denied.error().error == mux::QueueError::BUSY);
                CHECK(lane->collector.index->used.load() == baseline + 1);
                unchanged();
                send(u"ONE", 99, false);
                send(u"OLD", 12, true);
            }
            CHECK(lane->collector.index->used.load() == baseline);
        }

        struct Observation {
            mux::MuxQueue *queue;
            std::size_t stagedMux;
            std::size_t visits = 0;
        } observation{&*queue, quote.stagedMux};

        const auto observe = +[](void *argument, std::size_t laneIndex,
                                 std::span<const core::SubscriptionRequest>) -> std::expected<void, mux::QueueFailure> {
            auto &state = *static_cast<Observation *>(argument);
            CHECK(laneIndex == 0);
            CHECK(state.queue->resources().muxBytes == state.stagedMux);
            ++state.visits;

            return {};
        };
        replacementWork = q::test::nativeFamilyWork();
        REQUIRE(Access::replace(replacements, wanted.size(), oldRevision + 1, observe, &observation));
        CHECK(observation.visits == 1);
        CHECK(lane->collector.index->peak.load() == quote.combined());
        CHECK(queue->revision() > oldRevision);
        CHECK(queue->aggregateEntries().size() == wanted.size());
        settleNativeTickerMapping(*queue);
        CHECK(receiver->values.empty());
        send(u"ONE", 21, true);
        send(u"OLD", 22, true);
    }

    queue->requestStop(mux::StopMode::GRACEFUL);
    pump(*queue, [&] {
        return queue->terminal().has_value();
    });
    const auto terminal = queue->terminal();
    const auto clientTerminal = handle->terminal();
    REQUIRE(terminal);
    REQUIRE(clientTerminal);
    CHECK(terminal->outcome == mux::TerminalOutcome::DRAINED);
    CHECK_FALSE(terminal->primary);
    CHECK_FALSE(terminal->hadGap);
    CHECK_FALSE(terminal->unknownEligibility);
    CHECK_FALSE(terminal->unknownUpstreamLoss);
    CHECK(terminal->counts.acceptedRecords == acceptedRows);
    CHECK(terminal->counts.discarded == 0);
    CHECK(terminal->counts.sourceRecordsDiscarded == 0);
    CHECK(clientTerminal->outcome == mux::TerminalOutcome::DRAINED);
    CHECK_FALSE(clientTerminal->primary);
    CHECK_FALSE(clientTerminal->hadGap);
    CHECK(clientTerminal->counts.callbackCompletedRecords == deliveredRows);
}

TEST_CASE("native logical TICKER replacement includes published desired in the early Mux floor" *
          doctest::skip(!core::detail::qualifiedRecordControlBytes<int>().has_value())) {
    using Access = mux::detail::QueueReplaceAccess;
    auto source = q::test::nativeFamilySource();
    const auto context = source.schema.recordContext(0);
    const std::array<core::SubscriptionRequest, 8> initial{{{{context, u"A0"}, {}},
                                                            {{context, u"A1"}, {}},
                                                            {{context, u"A2"}, {}},
                                                            {{context, u"A3"}, {}},
                                                            {{context, u"A4"}, {}},
                                                            {{context, u"A5"}, {}},
                                                            {{context, u"A6"}, {}},
                                                            {{context, u"A7"}, {}}}};
    const std::array<core::SubscriptionRequest, 8> wanted{{{{context, u"B0"}, {}},
                                                           {{context, u"B1"}, {}},
                                                           {{context, u"B2"}, {}},
                                                           {{context, u"B3"}, {}},
                                                           {{context, u"B4"}, {}},
                                                           {{context, u"B5"}, {}},
                                                           {{context, u"B6"}, {}},
                                                           {{context, u"B7"}, {}}}};
    const auto first = quoteNativeTickerOverlap(source.schema, {}, initial);
    const auto next = quoteNativeTickerOverlap(source.schema, initial, wanted);
    const auto initialMuxFrontier = first.initialCore + first.muxPeak;
    const auto indexCapacity = std::max({initialMuxFrontier, first.combined(), next.muxPeak});
    const auto requiredEarlyOverlap = next.initialCore + next.muxPeak;
    INFO("first emptyCore=", first.initialCore, " first muxPeak=", first.muxPeak,
         " first sourceFrontier=", first.combined(), " next oldCore=", next.initialCore,
         " next ownMuxPeak=", next.muxPeak, " grant=", indexCapacity, " mandatory earlyOverlap=", requiredEarlyOverlap);
    // The full initial transaction and the whole Mux operation each fit this grant independently.
    REQUIRE(initialMuxFrontier <= indexCapacity);
    REQUIRE(first.combined() <= indexCapacity);
    REQUIRE(next.muxPeak <= indexCapacity);
    // The next Mux operation cannot fit while the old published desired state remains mandatory.
    REQUIRE(indexCapacity < requiredEarlyOverlap);
    const auto origin = catalog(source.schema);
    const auto control = core::detail::qualifiedRecordControlBytes<core::detail::RecordByteState>();
    REQUIRE(control);
    auto lane = Domains::create(indexCapacity + *control, ROOM, ROOM, ROOM);
    REQUIRE(lane);
    REQUIRE(lane->collector.index->capacity == indexCapacity);
    auto work = q::test::nativeFamilyWork();
    auto queue = create(origin, *lane, Family::TICKER, work);
    REQUIRE(queue);
    const auto limits = consumerBytes();
    auto logical = mux::detail::NativeConsumerBytes::create(lane->queue, limits.metadataBytes, limits.recordBytes,
                                                            limits.batchBytes);
    REQUIRE(logical);
    const std::array<mux::detail::NativeQueueOpen, 1> entries{{{&*queue, lane->queue, limits}}};
    auto prepared = Access::prepareOpen(entries, *logical);
    REQUIRE(prepared);
    auto receiver = std::make_shared<Receiver>();
    receiver->keepBatch = false;
    auto handle = Access::openPrepared(*queue, (*prepared)[0], receiver, work);
    REQUIRE(handle);
    auto submit = q::test::nativeFamilySubmit();
    auto initialTicket = handle->replace(initial, submit);
    REQUIRE(initialTicket);
    settleNativeTickerMapping(*queue);
    const auto initialResult = initialTicket->result();
    REQUIRE(initialResult);
    REQUIRE(initialResult->status == mux::CommandStatus::APPLIED);
    REQUIRE(handle->state() == mux::QueueClientState::ACTIVE);
    REQUIRE(queue->resources().muxBytes == next.initialMux);
    const auto baseline = lane->collector.index->used.load();
    REQUIRE(baseline == next.initialMux + next.initialCore);
    const auto oldRevision = queue->revision();
    auto replacementWork = q::test::nativeFamilyWork();
    const std::array<mux::detail::QueueReplacement, 1> replacements{{{&*queue, &*handle, wanted, &replacementWork}}};
    const auto denied = Access::replace(replacements, wanted.size(), oldRevision + 1);
    REQUIRE_FALSE(denied);
    INFO("actual QueueError=", static_cast<int>(denied.error().error));
    // No foreign reservation exists. BUSY would be a retry with no releasable source of capacity.
    CHECK(denied.error().error == mux::QueueError::SOURCE_FAILURE);
    CHECK(lane->collector.index->used.load() == baseline);
    CHECK(queue->revision() == oldRevision);
    CHECK(queue->aggregateEntries().size() == initial.size());
}

TEST_CASE("native STREAM renews a priced prefix after interest work expires between logical clients" *
          doctest::skip(!core::detail::qualifiedRecordControlBytes<int>().has_value())) {
    using Access = mux::detail::QueueReplaceAccess;
    constexpr std::size_t SOURCE_ROWS = 160;
    constexpr std::size_t INTEREST_OPERATIONS = 3;
    constexpr std::size_t MAX_OWNER_TURNS = 20000;
    bool standalonePrefix = false;

    SUBCASE("two logical clients receive every row of the complete frame") {
    }
    SUBCASE("an ordinary client admits the unselected logical prefix before a partial selected row") {
        standalonePrefix = true;
    }

    auto source = q::test::nativeFamilySource();
    const auto origin = catalog(source.schema);
    auto lane = Domains::create(ROOM, ROOM, ROOM, ROOM);
    REQUIRE(lane);
    auto work = q::test::nativeFamilyWork();
    auto queue = create(origin, *lane, Family::STREAM, work);
    REQUIRE(queue);
    std::array<std::shared_ptr<Receiver>, 2> receivers;
    std::array<std::optional<mux::MuxHandle>, 2> handles;
    const auto logicalSymbol = standalonePrefix ? std::u16string_view(u"TWO") : std::u16string_view(u"ONE");
    const std::array<core::SubscriptionRequest, 1> wanted{{{{source.schema.recordContext(0), logicalSymbol}, {}}}};
    const auto subscribe = [&](mux::MuxHandle &handle, std::span<const core::SubscriptionRequest> requests) {
        auto submit = q::test::nativeFamilySubmit();
        auto ticket = handle.replace(requests, submit);
        REQUIRE(ticket);
        pumpNativeStream(*queue, [&] {
            return ticket->result().has_value() && handle.state() == mux::QueueClientState::ACTIVE;
        });
        REQUIRE(ticket->result()->status == mux::CommandStatus::APPLIED);
    };

    for (std::size_t i = 0; i < handles.size(); ++i) {
        const auto limits = consumerBytes();
        auto logical = mux::detail::NativeConsumerBytes::create(lane->queue, limits.metadataBytes, limits.recordBytes,
                                                                limits.batchBytes);
        REQUIRE(logical);
        const std::array<mux::detail::NativeQueueOpen, 1> entries{{{&*queue, lane->queue, limits}}};
        auto prepared = Access::prepareOpen(entries, *logical);
        REQUIRE(prepared);
        receivers[i] = std::make_shared<Receiver>();
        receivers[i]->keepBatch = false;
        work = q::test::nativeFamilyWork();
        auto handle = Access::openPrepared(*queue, (*prepared)[0], receivers[i], work);
        REQUIRE(handle);
        handles[i] = std::move(*handle);
        subscribe(*handles[i], wanted);
    }

    auto ordinary = std::make_shared<Receiver>();
    ordinary->keepBatch = false;
    std::optional<mux::MuxHandle> ordinaryHandle;

    if (standalonePrefix) {
        work = q::test::nativeFamilyWork();
        auto opened = queue->open(consumerBytes(), ordinary, work);
        REQUIRE(opened);
        ordinaryHandle = std::move(*opened);
        const std::array<core::SubscriptionRequest, 1> ordinaryWanted{{{{source.schema.recordContext(0), u"ONE"}, {}}}};
        subscribe(*ordinaryHandle, ordinaryWanted);
    }

    std::vector<std::int32_t> values(SOURCE_ROWS);
    std::vector<std::int64_t> expectedLogical;
    std::vector<std::int64_t> expectedOrdinary;

    for (std::size_t i = 0; i < values.size(); ++i) {
        values[i] = static_cast<std::int32_t>(i);

        if (!standalonePrefix || i % 2) {
            expectedLogical.push_back(values[i]);
        } else {
            expectedOrdinary.push_back(values[i]);
        }
    }

    auto event = nativeStreamEvent(source.session, values, standalonePrefix);
    bool admitted = false;
    pumpNativeStream(*queue, [&] {
        if (admitted) {
            return true;
        }

        work = q::test::nativeFamilyWork();
        const auto result = queue->admit(std::move(event), work);

        if (!result) {
            REQUIRE(result.error().error == mux::QueueError::BUSY);

            return false;
        }

        CHECK(result->records == SOURCE_ROWS);
        admitted = true;

        return true;
    });
    REQUIRE(admitted);
    REQUIRE(mux::detail::QueueScheduleAccess::streamQueuedRecords(*queue) == SOURCE_ROWS);
    const auto renewedTurn = [] {
        auto result = q::test::nativeFamilyWork();
        result.interest.operations = INTEREST_OPERATIONS;

        return result;
    };
    bool pricedPrefix = false;

    // Two logical probes price row zero; the first probe of row one exhausts the last operation.
    // In the mixed subcase only that partial row selects a logical client. The ordinary client keeps
    // the preceding ONE row eligible in the real collector union without participating in pricing.
    for (std::size_t i = 0; i < MAX_OWNER_TURNS && !pricedPrefix; ++i) {
        auto limited = renewedTurn();
        const auto progress = queue->progressWithoutCallbacks(limited);
        INFO("first prefix turn=", i, " error=", (progress ? -1 : int(progress.error().error)));
        REQUIRE(progress);

        if (!limited.interest.operations) {
            CHECK(progress->kind == mux::QueueProgressKind::ROUTED);
            pricedPrefix = true;
        }
    }

    REQUIRE(pricedPrefix);
    CHECK(mux::detail::QueueScheduleAccess::streamQueuedRecords(*queue) == SOURCE_ROWS);

    for (const auto &handle : handles) {
        REQUIRE(queue->resources(*handle));
        CHECK(queue->resources(*handle)->queuedRecords == 0);
    }

    const auto delivered = [&] {
        return receivers[0]->values.size() == expectedLogical.size() &&
               receivers[1]->values.size() == expectedLogical.size() &&
               ordinary->values.size() == expectedOrdinary.size() && queue->resources().pendingRecords == 0;
    };

    for (std::size_t i = 0; i < MAX_OWNER_TURNS && !delivered(); ++i) {
        auto limited = renewedTurn();
        const auto progress = queue->progress(limited);
        INFO("renewed prefix turn=", i, " error=", (progress ? -1 : int(progress.error().error)));
        REQUIRE((progress || progress.error().error == mux::QueueError::WORK_LIMIT));
    }

    REQUIRE(delivered());
    CHECK(receivers[0]->values == expectedLogical);
    CHECK(receivers[1]->values == expectedLogical);
    CHECK(ordinary->values == expectedOrdinary);
    CHECK(mux::detail::QueueScheduleAccess::streamQueuedRecords(*queue) == 0);
    CHECK_FALSE(handles[0]->terminal());
    CHECK_FALSE(handles[1]->terminal());
    queue->requestStop(mux::StopMode::GRACEFUL);
    pumpNativeStream(*queue, [&] {
        return queue->terminal().has_value();
    });
    const auto terminal = queue->terminal();
    REQUIRE(terminal);
    CHECK(terminal->outcome == mux::TerminalOutcome::DRAINED);
    CHECK_FALSE(terminal->primary);
    CHECK_FALSE(terminal->hadGap);
    CHECK_FALSE(terminal->unknownEligibility);
    CHECK(terminal->counts.acceptedRecords == SOURCE_ROWS);
    CHECK(terminal->counts.discarded == 0);
    CHECK(terminal->counts.sourceRecordsDiscarded == 0);

    for (const auto &handle : handles) {
        const auto clientTerminal = handle->terminal();
        REQUIRE(clientTerminal);
        CHECK(clientTerminal->outcome == mux::TerminalOutcome::DRAINED);
        CHECK_FALSE(clientTerminal->hadGap);
        CHECK(clientTerminal->counts.callbackCompletedRecords == expectedLogical.size());
    }

    if (ordinaryHandle) {
        const auto clientTerminal = ordinaryHandle->terminal();
        REQUIRE(clientTerminal);
        CHECK(clientTerminal->outcome == mux::TerminalOutcome::DRAINED);
        CHECK_FALSE(clientTerminal->hadGap);
        CHECK(clientTerminal->counts.callbackCompletedRecords == expectedOrdinary.size());
    }
}

TEST_CASE("native STREAM initial exclusion classification retries before publishing any participant cursor" *
          doctest::skip(!core::detail::qualifiedRecordControlBytes<int>().has_value())) {
    auto source = q::test::nativeFamilySource();
    const auto origin = catalog(source.schema);
    auto lane = Domains::create(ROOM, ROOM, ROOM, ROOM);
    REQUIRE(lane);

    auto work = q::test::nativeFamilyWork();
    auto queue = create(origin, *lane, Family::STREAM, work);
    REQUIRE(queue);
    std::array<std::shared_ptr<Receiver>, 3> receivers;
    std::array<std::optional<mux::MuxHandle>, 3> handles;
    const std::array<std::u16string_view, 3> symbols{u"TWO", u"THREE", u"ONE"};

    for (std::size_t i = 0; i < handles.size(); ++i) {
        receivers[i] = std::make_shared<Receiver>();
        receivers[i]->keepBatch = false;
        work = q::test::nativeFamilyWork();
        auto opened = queue->open(consumerBytes(), receivers[i], work);
        REQUIRE(opened);
        handles[i] = std::move(*opened);

        const core::SubscriptionRequest wanted[]{{{source.schema.recordContext(0), symbols[i]}, {}}};
        auto submit = q::test::nativeFamilySubmit();
        auto ticket = handles[i]->replace(wanted, submit);
        REQUIRE(ticket);
        pumpNativeStream(*queue, [&] {
            return ticket->result().has_value() && handles[i]->state() == mux::QueueClientState::ACTIVE;
        });
        REQUIRE(ticket->result()->status == mux::CommandStatus::APPLIED);
    }

    const std::array<std::int32_t, 1> initial{1};
    auto prime = nativeStreamEvent(source.session, initial);
    work = q::test::nativeFamilyWork();
    REQUIRE(queue->admit(std::move(prime), work));
    pumpNativeStream(*queue, [&] {
        return receivers[2]->values.size() == 1;
    });

    // The next admitted frame starts at the completed fair rotation, before any participant's close phase.
    const std::array<std::int32_t, 2> values{20, 30};
    auto event = nativeStreamEvent(source.session, values);
    bool admitted = false;

    for (std::size_t turn = 0; turn < 128 && !admitted; ++turn) {
        work = q::test::nativeFamilyWork();
        const auto accepted = queue->admit(std::move(event), work);
        admitted = accepted.has_value();

        if (!admitted) {
            REQUIRE(accepted.error().error == mux::QueueError::BUSY);
            work = q::test::nativeFamilyWork();
            REQUIRE(queue->progressWithoutCallbacks(work));
        }
    }

    REQUIRE(admitted);
    // Native admission has already staged the frame; no routing action may precede the stop cutoffs.
    REQUIRE(queue->resources().pendingRecords == values.size());
    REQUIRE(handles[0]->requestStop(mux::StopMode::ABORT) == mux::ControlAdmission::RECORDED);
    REQUIRE(handles[1]->requestStop(mux::StopMode::ABORT) == mux::ControlAdmission::RECORDED);

    // Standalone clients need no price queries. Fund exactly the first complete source-eligibility proof.
    constexpr std::size_t INTEREST_OPERATIONS_BEFORE_SECOND_EXCLUSION = values.size();
    work = q::test::nativeFamilyWork();
    work.interest.operations = INTEREST_OPERATIONS_BEFORE_SECOND_EXCLUSION;
    const auto refused = queue->progressWithoutCallbacks(work);
    INFO("initial exclusion progress=", refused ? static_cast<int>(refused->kind) : -1,
         " remaining interest operations=", work.interest.operations);
    REQUIRE_FALSE(refused);
    REQUIRE(refused.error().error == mux::QueueError::WORK_LIMIT);
    CHECK(work.interest.operations == 0);
    CHECK(queue->resources().pendingRecords == values.size());
    CHECK_FALSE(handles[0]->terminal());
    CHECK_FALSE(handles[1]->terminal());
    CHECK(receivers[0]->values.empty());
    CHECK(receivers[1]->values.empty());
    CHECK(receivers[2]->values == std::vector<std::int64_t>{1});

    pumpNativeStream(*queue, [&] {
        return handles[0]->terminal().has_value() && handles[1]->terminal().has_value() &&
               receivers[2]->values.size() == 3 && queue->resources().pendingRecords == 0;
    });
    CHECK(receivers[2]->values == std::vector<std::int64_t>{1, 20, 30});
    CHECK_FALSE(handles[0]->terminal()->hadGap);
    CHECK_FALSE(handles[0]->terminal()->unknownEligibility);
    CHECK_FALSE(handles[1]->terminal()->hadGap);
    CHECK_FALSE(handles[1]->terminal()->unknownEligibility);
    CHECK(handles[0]->terminal()->counts.collectorAcknowledged == 0);
    CHECK(handles[1]->terminal()->counts.collectorAcknowledged == 0);
    queue->requestStop(mux::StopMode::GRACEFUL);
    pumpNativeStream(*queue, [&] {
        return queue->terminal().has_value();
    });
    CHECK(queue->terminal()->outcome == mux::TerminalOutcome::ABORTED);
    CHECK_FALSE(queue->terminal()->hadGap);
    CHECK_FALSE(queue->terminal()->unknownEligibility);
    CHECK(queue->terminal()->counts.acceptedRecords == 3);
    CHECK(queue->terminal()->counts.collectorAcknowledged == 3);
    CHECK(queue->terminal()->counts.queueAdmitted == 3);
    CHECK(queue->terminal()->counts.callbackCompletedRecords == 3);
}

TEST_CASE("native STREAM abort classifies the uncommitted source against that client's current demand" *
          doctest::skip(!core::detail::qualifiedRecordControlBytes<int>().has_value())) {
    bool matchingTail = false;
    bool refuseInspection = false;
    SUBCASE("the remaining source selects only the healthy sibling") {
    }
    SUBCASE("an excluded matching suffix preserves the unknown gap") {
        matchingTail = true;
    }
    SUBCASE("work refusal before exclusion leaves the source available for retry") {
        refuseInspection = true;
    }

    auto source = q::test::nativeFamilySource();
    const auto origin = catalog(source.schema);
    auto lane = Domains::create(ROOM, ROOM, ROOM, ROOM);
    REQUIRE(lane);

    auto work = q::test::nativeFamilyWork();
    auto queue = mux::detail::QueueReplaceAccess::createStreamBytes(
        origin, *lane, core::SubscriptionSelectorPolicy::EXACT_ONLY, {1, 4096}, work);
    REQUIRE(queue);

    struct AbortAfterFirst final : mux::MuxConsumer {
        mux::MuxHandle *handle = nullptr;
        std::vector<std::int64_t> values;

        mux::BatchAction onBatch(const mux::BorrowedMuxBatch &batch) override {
            for (const auto &row : batch.records()) {
                REQUIRE(row.typedValues.size() == 3);
                values.push_back(row.typedValues[2].raw);
            }

            REQUIRE(handle);
            CHECK(handle->requestStop(mux::StopMode::ABORT) == mux::ControlAdmission::RECORDED);

            return mux::BatchAction::CONTINUE;
        }
    };

    auto excluded = std::make_shared<AbortAfterFirst>();
    auto healthy = std::make_shared<Receiver>();
    healthy->keepBatch = false;
    auto limits = consumerBytes();
    limits.batchRecordBytes = 1;

    auto first = queue->open(limits, excluded, work);
    auto second = queue->open(limits, healthy, work);
    REQUIRE(first);
    REQUIRE(second);
    excluded->handle = &*first;

    const auto context = source.schema.recordContext(0);
    const core::SubscriptionRequest wanted[]{{{context, matchingTail ? u"ONE" : u"TWO"}, {}}};
    const core::SubscriptionRequest both[]{{{context, u"ONE"}, {}}, {{context, u"TWO"}, {}}};
    const auto subscribe = [&](mux::MuxHandle &handle, std::span<const core::SubscriptionRequest> requests) {
        auto submit = q::test::nativeFamilySubmit();
        auto ticket = handle.replace(requests, submit);
        REQUIRE(ticket);
        pumpNativeStream(*queue, [&] {
            return ticket->result().has_value() && handle.state() == mux::QueueClientState::ACTIVE;
        });
        REQUIRE(ticket->result()->status == mux::CommandStatus::APPLIED);
    };
    subscribe(*first, wanted);
    subscribe(*second, both);

    const std::array<std::int32_t, 3> values{10, 20, 30};
    auto event = nativeStreamEvent(source.session, values, true);
    work = q::test::nativeFamilyWork();
    REQUIRE(queue->admit(std::move(event), work));
    pumpNativeStream(*queue, [&] {
        return excluded->values.size() == 1;
    });
    REQUIRE(queue->resources().pendingRecords > 0);

    if (refuseInspection) {
        bool refused = false;

        for (std::size_t turn = 0; turn < 128 && !refused; ++turn) {
            work = q::test::nativeFamilyWork();
            work.interest.operations = 0;
            const auto before = queue->resources().pendingRecords;
            const auto progress = queue->progressWithoutCallbacks(work);
            refused = !progress && progress.error().error == mux::QueueError::WORK_LIMIT;
            REQUIRE((progress || refused));

            if (refused) {
                CHECK(queue->resources().pendingRecords == before);
                CHECK_FALSE(first->terminal());
            }
        }

        REQUIRE(refused);
    }

    pumpNativeStream(*queue, [&] {
        return first->terminal().has_value() && healthy->values.size() == values.size() &&
               queue->resources().pendingRecords == 0;
    });
    CHECK(excluded->values == std::vector<std::int64_t>{matchingTail ? 10 : 20});
    CHECK(healthy->values == std::vector<std::int64_t>{10, 20, 30});
    const auto closed = first->terminal();
    REQUIRE(closed);
    CHECK(closed->outcome == mux::TerminalOutcome::ABORTED);
    CHECK(closed->hadGap == matchingTail);
    CHECK(closed->unknownEligibility == matchingTail);
    CHECK(closed->counts.queueAdmitted == 1);
    CHECK(closed->counts.collectorAcknowledged == 1);
    CHECK(closed->counts.callbackCompletedRecords == 1);

    queue->requestStop(mux::StopMode::GRACEFUL);
    pumpNativeStream(*queue, [&] {
        return queue->terminal().has_value();
    });
    const auto terminal = queue->terminal();
    REQUIRE(terminal);
    CHECK(terminal->outcome == mux::TerminalOutcome::ABORTED);
    CHECK(terminal->hadGap == matchingTail);
    CHECK(terminal->unknownEligibility == matchingTail);
    CHECK(terminal->unknownUpstreamLoss == matchingTail);
    CHECK(terminal->counts.acceptedRecords == values.size());
    CHECK(terminal->counts.collectorAcknowledged == values.size());
    CHECK(terminal->counts.queueAdmitted == values.size() + 1);
    CHECK(terminal->counts.callbackCompletedRecords == values.size() + 1);
    CHECK(terminal->counts.sourceRecordsDiscarded == 0);
}

TEST_CASE("native STREAM soft routing window preserves a complete equal-record frame and unconsumed pre-offers" *
          doctest::skip(!core::detail::qualifiedRecordControlBytes<int>().has_value())) {
    auto source = q::test::nativeFamilySource();
    const auto origin = catalog(source.schema);
    auto lane = Domains::create(ROOM, ROOM, ROOM, ROOM);
    REQUIRE(lane);
    auto work = q::test::nativeFamilyWork();
    auto queue = mux::detail::QueueReplaceAccess::createStreamBytes(
        origin, *lane, core::SubscriptionSelectorPolicy::EXACT_ONLY, {1, 4096}, work);
    REQUIRE(queue);
    auto blocked = std::make_shared<Receiver>();
    auto healthy = std::make_shared<Receiver>();
    auto gate = std::make_shared<StreamPreparation>();
    auto first = mux::detail::QueueScheduleAccess::openPrepared(*queue, consumerBytes(), blocked, gate, work);
    auto second = queue->open(consumerBytes(), healthy, work);
    REQUIRE(first);
    REQUIRE(second);
    const std::array<core::SubscriptionRequest, 1> wanted{{{{source.schema.recordContext(0), u"ONE"}, {}}}};
    auto submit = q::test::nativeFamilySubmit();
    auto a = first->replace(wanted, submit);
    REQUIRE(a);
    pumpNativeStream(*queue, [&] {
        return a->result().has_value();
    });
    auto b = second->replace(wanted, submit);
    REQUIRE(b);
    pumpNativeStream(*queue, [&] {
        return b->result().has_value();
    });
    const std::vector<std::int32_t> values(64, 17);
    auto event = nativeStreamEvent(source.session, values);
    auto admitted = queue->admit(std::move(event), work);
    REQUIRE(admitted);
    CHECK(admitted->records == values.size());
    auto fenced = first->clear(submit);
    REQUIRE_FALSE(fenced);
    CHECK(fenced.error() == mux::QueueError::BUSY);
    const std::array<std::int32_t, 1> later{99};
    auto next = nativeStreamEvent(source.session, later);
    auto retry = queue->admit(std::move(next), work);
    REQUIRE_FALSE(retry);
    CHECK(retry.error().error == mux::QueueError::BUSY);
    CHECK(next.records().size() == 1);
    pumpNativeStream(*queue, [&] {
        return healthy->values.size() == values.size() && queue->resources().pendingRecords == 0;
    });
    CHECK(blocked->values.empty());
    REQUIRE(queue->resources(*first));
    CHECK(queue->resources(*first)->queuedRecords == values.size());
    CHECK(lane->collector.payload->used.load() == 0);
    gate->ready = true;
    pumpNativeStream(*queue, [&] {
        return gate->commits != 0;
    });
    CHECK(blocked->values.empty());
    CHECK(queue->resources(*first)->queuedRecords == values.size());
    CHECK(gate->aborts != 0);
    gate->consume = true;
    pumpNativeStream(*queue, [&] {
        return blocked->values.size() == values.size();
    });
    CHECK(blocked->values == std::vector<std::int64_t>(values.size(), 17));
    CHECK(healthy->values == std::vector<std::int64_t>(values.size(), 17));
    REQUIRE(queue->admit(std::move(next), work));
    pumpNativeStream(*queue, [&] {
        return healthy->values.size() == values.size() + 1;
    });
    CHECK_FALSE(first->terminal());
    CHECK(blocked->values.size() == values.size());
    // The retained complete first batch owns almost all of this client's record quota after FIFO consume.
    blocked->retained.reset();
    pumpNativeStream(*queue, [&] {
        return blocked->values.size() == values.size() + 1;
    });
    CHECK(healthy->values.back() == 99);
    CHECK(blocked->values.back() == 99);
}

TEST_CASE("native STREAM visits a healthy middle participant while both outside metadata domains are occupied" *
          doctest::skip(!core::detail::qualifiedRecordControlBytes<int>().has_value())) {
    using Access = mux::detail::QueueReplaceAccess;
    auto source = q::test::nativeFamilySource();
    const auto origin = catalog(source.schema);
    auto lane = Domains::create(ROOM, ROOM, ROOM, ROOM);
    REQUIRE(lane);
    auto work = q::test::nativeFamilyWork();
    auto queue = create(origin, *lane, Family::STREAM, work);
    REQUIRE(queue);
    std::array<std::shared_ptr<mux::detail::NativeConsumerBytes>, 3> budgets;
    std::array<std::shared_ptr<Receiver>, 3> receivers;
    std::array<std::optional<mux::MuxHandle>, 3> handles;
    const std::array<core::SubscriptionRequest, 1> wanted{{{{source.schema.recordContext(0), u"ONE"}, {}}}};

    for (std::size_t i = 0; i < handles.size(); ++i) {
        const auto limits = consumerBytes();
        auto logical = mux::detail::NativeConsumerBytes::create(lane->queue, limits.metadataBytes, limits.recordBytes,
                                                                limits.batchBytes);
        REQUIRE(logical);
        budgets[i] = *logical;
        const std::array<mux::detail::NativeQueueOpen, 1> entries{{{&*queue, lane->queue, limits}}};
        auto prepared = Access::prepareOpen(entries, budgets[i]);
        REQUIRE(prepared);
        receivers[i] = std::make_shared<Receiver>();
        auto handle = Access::openPrepared(*queue, (*prepared)[0], receivers[i], work);
        REQUIRE(handle);
        handles[i] = std::move(*handle);
        auto submit = q::test::nativeFamilySubmit();
        auto ticket = handles[i]->replace(wanted, submit);
        REQUIRE(ticket);
        pumpNativeStream(*queue, [&] {
            return ticket->result().has_value();
        });
        REQUIRE(ticket->result()->status == mux::CommandStatus::APPLIED);
    }

    core::detail::RecordByteReservation left({budgets[0], &budgets[0]->metadata},
                                             budgets[0]->metadata.capacity - budgets[0]->metadata.used.load());
    core::detail::RecordByteReservation right({budgets[2], &budgets[2]->metadata},
                                              budgets[2]->metadata.capacity - budgets[2]->metadata.used.load());
    const std::array<std::int32_t, 1> values{31};
    auto event = nativeStreamEvent(source.session, values);
    REQUIRE(queue->admit(std::move(event), work));
    pumpNativeStream(*queue, [&] {
        return receivers[1]->values.size() == 1;
    });
    CHECK(receivers[0]->values.empty());
    CHECK(receivers[2]->values.empty());
    CHECK(queue->resources().pendingRecords == 1);
    left = {};
    right = {};
    pumpNativeStream(*queue, [&] {
        return receivers[0]->values.size() == 1 && receivers[2]->values.size() == 1 &&
               queue->resources().pendingRecords == 0;
    });

    for (const auto &receiver : receivers) {
        CHECK(receiver->values == std::vector<std::int64_t>{31});
    }
}

TEST_CASE("native STREAM routing leaves physical room for a mixed client's first row and retires idle scratch" *
          doctest::skip(!core::detail::qualifiedRecordControlBytes<int>().has_value())) {
    using Access = mux::detail::QueueReplaceAccess;
    auto source = q::test::nativeFamilySource();
    const auto origin = catalog(source.schema);
    auto lane = Domains::create(ROOM, ROOM, ROOM, ROOM);
    REQUIRE(lane);
    auto work = q::test::nativeFamilyWork();
    auto queue = create(origin, *lane, Family::STREAM, work);
    REQUIRE(queue);
    const auto limits = consumerBytes();
    auto logical = mux::detail::NativeConsumerBytes::create(lane->queue, limits.metadataBytes, limits.recordBytes,
                                                            limits.batchBytes);
    REQUIRE(logical);
    const std::array<mux::detail::NativeQueueOpen, 1> entries{{{&*queue, lane->queue, limits}}};
    auto prepared = Access::prepareOpen(entries, *logical);
    REQUIRE(prepared);
    auto receiver = std::make_shared<Receiver>();
    receiver->keepBatch = false;
    auto handle = Access::openPrepared(*queue, (*prepared)[0], receiver, work);
    REQUIRE(handle);
    const std::array<core::SubscriptionRequest, 1> wanted{{{{source.schema.recordContext(0), u"ONE"}, {}}}};
    auto submit = q::test::nativeFamilySubmit();
    {
        auto ticket = handle->replace(wanted, submit);
        REQUIRE(ticket);
        pumpNativeStream(*queue, [&] {
            return ticket->result().has_value();
        });
        REQUIRE(ticket->result()->status == mux::CommandStatus::APPLIED);
    }

    // A foreign reservation leaves ample room for one complete row but several bare scratch rows.
    constexpr std::size_t serviceRoom = 4096;
    const auto baseline = lane->queue->used.load();
    REQUIRE(serviceRoom < lane->queue->capacity - baseline);
    core::detail::RecordByteReservation foreign(lane->queue, lane->queue->capacity - baseline - serviceRoom);
    const std::vector<std::int32_t> values(64, 37);
    auto event = nativeStreamEvent(source.session, values);
    REQUIRE(queue->admit(std::move(event), work));
    pumpNativeStream(*queue, [&] {
        return receiver->values.size() == values.size() && queue->resources().pendingRecords == 0;
    });
    CHECK(receiver->values == std::vector<std::int64_t>(values.size(), 37));
    receiver->retained.reset();
    const auto idle = lane->queue->used.load();
    auto ticket = handle->clear(submit);
    REQUIRE(ticket);
    pumpNativeStream(*queue, [&] {
        return ticket->result().has_value();
    });
    CHECK(ticket->result()->status == mux::CommandStatus::APPLIED);
    *ticket = {};
    CHECK(lane->queue->used.load() <= idle);
}

TEST_CASE("native STREAM plans around a filled mixed FIFO so a healthy sibling can receive the next frame" *
          doctest::skip(!core::detail::qualifiedRecordControlBytes<int>().has_value())) {
    using Access = mux::detail::QueueReplaceAccess;
    auto source = q::test::nativeFamilySource();
    const auto origin = catalog(source.schema);
    auto lane = Domains::create(ROOM, ROOM, ROOM, ROOM);
    REQUIRE(lane);
    auto work = q::test::nativeFamilyWork();
    auto queue = create(origin, *lane, Family::STREAM, work);
    REQUIRE(queue);
    auto gate = std::make_shared<StreamPreparation>();
    std::array<std::shared_ptr<Receiver>, 2> receivers;
    std::array<std::optional<mux::MuxHandle>, 2> handles;
    const std::array<core::SubscriptionRequest, 1> wanted{{{{source.schema.recordContext(0), u"ONE"}, {}}}};

    for (std::size_t i = 0; i < handles.size(); ++i) {
        auto limits = consumerBytes();
        limits.recordBytes = 256 * 1024;
        auto logical = mux::detail::NativeConsumerBytes::create(lane->queue, limits.metadataBytes, limits.recordBytes,
                                                                limits.batchBytes);
        REQUIRE(logical);
        const std::array<mux::detail::NativeQueueOpen, 1> entries{{{&*queue, lane->queue, limits}}};
        auto prepared = Access::prepareOpen(entries, *logical);
        REQUIRE(prepared);
        receivers[i] = std::make_shared<Receiver>();
        receivers[i]->keepBatch = false;
        auto handle = Access::openPrepared(*queue, (*prepared)[0], receivers[i], work, i == 0 ? gate : nullptr);
        REQUIRE(handle);
        handles[i] = std::move(*handle);
        auto submit = q::test::nativeFamilySubmit();
        auto ticket = handles[i]->replace(wanted, submit);
        REQUIRE(ticket);
        pumpNativeStream(*queue, [&] {
            return ticket->result().has_value();
        });
        REQUIRE(ticket->result()->status == mux::CommandStatus::APPLIED);
    }

    const std::vector<std::int32_t> first(128, 41);
    auto event = nativeStreamEvent(source.session, first);
    REQUIRE(queue->admit(std::move(event), work));
    pumpNativeStream(*queue, [&] {
        return receivers[1]->values.size() == first.size() && queue->resources().pendingRecords == 0;
    });
    REQUIRE(queue->resources(*handles[0])->queuedRecords == first.size());
    constexpr std::size_t serviceRoom = 4096;
    const auto baseline = lane->queue->used.load();
    REQUIRE(serviceRoom < lane->queue->capacity - baseline);
    core::detail::RecordByteReservation foreign(lane->queue, lane->queue->capacity - baseline - serviceRoom);
    const std::array<std::int32_t, 1> next{43};
    auto nextEvent = nativeStreamEvent(source.session, next);
    bool accepted = false;
    pumpNativeStream(*queue, [&] {
        if (accepted) {
            return true;
        }

        auto admissionWork = q::test::nativeFamilyWork();
        const auto admitted = queue->admit(std::move(nextEvent), admissionWork);

        if (!admitted) {
            REQUIRE(admitted.error().error == mux::QueueError::BUSY);

            return false;
        }

        accepted = true;

        return true;
    });
    pumpNativeStream(*queue, [&] {
        return receivers[1]->values.size() == first.size() + 1;
    });
    CHECK(receivers[0]->values.empty());
    CHECK_FALSE(handles[0]->terminal());
    gate->ready = gate->consume = true;
    pumpNativeStream(*queue, [&] {
        return receivers[0]->values.size() == first.size() + 1 && queue->resources().pendingRecords == 0;
    });
    CHECK(receivers[0]->values.back() == 43);
    CHECK(receivers[1]->values.back() == 43);
}

TEST_CASE("native STREAM routing without callbacks preserves physical space for a first drain batch" *
          doctest::skip(!core::detail::qualifiedRecordControlBytes<int>().has_value())) {
    using Access = mux::detail::QueueReplaceAccess;
    auto source = q::test::nativeFamilySource();
    const auto origin = catalog(source.schema);
    std::size_t empty = 0, scratch = 0, oneRow = 0;
    const auto exercise = [&](std::size_t queueTotal, bool calibrating) {
        auto lane = Domains::create(ROOM, ROOM, ROOM, queueTotal);
        REQUIRE(lane);
        auto work = q::test::nativeFamilyWork();
        auto queue = create(origin, *lane, Family::STREAM, work);
        REQUIRE(queue);
        std::array<std::shared_ptr<Receiver>, 3> receivers;
        std::array<std::optional<mux::MuxHandle>, 3> handles;
        const std::array<core::SubscriptionRequest, 1> wanted{{{{source.schema.recordContext(0), u"ONE"}, {}}}};

        for (std::size_t i = 0; i < handles.size(); ++i) {
            const auto limits = consumerBytes();
            auto logical = mux::detail::NativeConsumerBytes::create(lane->queue, limits.metadataBytes,
                                                                    limits.recordBytes, limits.batchBytes);
            REQUIRE(logical);
            const std::array<mux::detail::NativeQueueOpen, 1> entries{{{&*queue, lane->queue, limits}}};
            auto prepared = Access::prepareOpen(entries, *logical);
            REQUIRE(prepared);
            receivers[i] = std::make_shared<Receiver>();
            receivers[i]->keepBatch = false;
            auto handle = Access::openPrepared(*queue, (*prepared)[0], receivers[i], work);
            REQUIRE(handle);
            handles[i] = std::move(*handle);
            auto submit = q::test::nativeFamilySubmit();
            auto ticket = handles[i]->replace(wanted, submit);
            REQUIRE(ticket);
            pumpNativeStream(*queue, [&] {
                return ticket->result().has_value();
            });
            REQUIRE(ticket->result()->status == mux::CommandStatus::APPLIED);
        }

        const std::array<std::int32_t, 1> values{47};
        auto event = nativeStreamEvent(source.session, values);
        REQUIRE(queue->admit(std::move(event), work));

        if (calibrating) {
            empty = lane->queue->used.load();

            for (std::size_t i = 0; i < 1024 && !queue->resources(*handles[0])->queuedRecords; ++i) {
                auto routeWork = q::test::nativeFamilyWork();
                REQUIRE(queue->progressWithoutCallbacks(routeWork));
            }

            const auto first = queue->resources(*handles[0]);
            REQUIRE(first);
            REQUIRE(first->queuedRecords == 1);
            oneRow = first->recordBytes + first->dataMetadataBackingBytes;
            scratch = lane->queue->used.load() - empty - oneRow;
            REQUIRE(oneRow > 0);
            REQUIRE(scratch > 0);

            return;
        }

        for (std::size_t i = 0; i < 512; ++i) {
            auto routeWork = q::test::nativeFamilyWork();
            REQUIRE(queue->progressWithoutCallbacks(routeWork));
        }

        CHECK(queue->resources().dataItems == 1);
        CHECK(queue->resources().pendingRecords == 1);
        pumpNativeStream(*queue, [&] {
            return receivers[0]->values.size() == 1 && receivers[1]->values.size() == 1 &&
                   receivers[2]->values.size() == 1 && queue->resources().pendingRecords == 0;
        });

        for (const auto &receiver : receivers) {
            CHECK(receiver->values == std::vector<std::int64_t>{47});
        }
    };

    exercise(ROOM, true);
    const auto queueFee = *core::detail::qualifiedRecordControlBytes<mux::detail::NativeQueueLane>();
    exercise(queueFee + empty + scratch + 2 * oneRow, false);
}

TEST_CASE("native STREAM fallback borrows source payloads until ACK while its client records own independent copies" *
          doctest::skip(!core::detail::qualifiedRecordControlBytes<int>().has_value())) {
    auto source = q::test::nativeFamilySource();
    const auto origin = catalog(source.schema);
    auto lane = Domains::create(ROOM, ROOM, ROOM, ROOM);
    REQUIRE(lane);
    auto work = q::test::nativeFamilyWork();
    auto queue = create(origin, *lane, Family::STREAM, work);
    REQUIRE(queue);
    auto receiver = std::make_shared<Receiver>();
    auto handle = queue->open(consumerBytes(), receiver, work);
    REQUIRE(handle);
    const std::array<core::SubscriptionRequest, 2> wanted{
        {{{source.schema.recordContext(0), u"ONE"}, {}}, {{source.schema.recordContext(0), u"TWO"}, {}}}};
    auto submit = q::test::nativeFamilySubmit();
    auto ticket = handle->replace(wanted, submit);
    REQUIRE(ticket);
    pumpNativeStream(*queue, [&] {
        return ticket->result().has_value();
    });
    const std::array<std::int32_t, 2> values{53, 59};
    auto event = nativeStreamEvent(source.session, values, true);
    const auto payloads = q::protocol::detail::SharedRecordAccess::payloads(event, event.records());
    REQUIRE(payloads.size() == values.size());
    std::weak_ptr<const core::detail::SharedRecordPayload> payload = payloads.front();
    const auto originalOwners = payload.use_count();
    REQUIRE(originalOwners > 0);
    REQUIRE(queue->admit(std::move(event), work));

    for (std::size_t i = 0; i < 1024 && !queue->resources(*handle)->queuedRecords; ++i) {
        auto routeWork = q::test::nativeFamilyWork();
        REQUIRE(queue->progressWithoutCallbacks(routeWork));
    }

    REQUIRE(queue->resources(*handle)->queuedRecords == 1);
    CHECK(payload.use_count() == originalOwners);
    pumpNativeStream(*queue, [&] {
        return receiver->values.size() == values.size() && queue->resources().pendingRecords == 0;
    });
    CHECK(payload.expired());
    CHECK(lane->collector.payload->used.load() == 0);
    REQUIRE(receiver->retained);
    CHECK(receiver->retained->records().back().typedValues[2].raw == 59);
    CHECK(receiver->values == std::vector<std::int64_t>{53, 59});
}

TEST_CASE("native STREAM retained delivery keeps its queue loan across independent operational generations" *
          doctest::skip(!core::detail::qualifiedRecordControlBytes<int>().has_value())) {
    auto source = q::test::nativeFamilySource();
    const auto origin = catalog(source.schema);
    auto lane = Domains::create(ROOM, ROOM, ROOM, ROOM);
    REQUIRE(lane);
    auto first = std::make_shared<Receiver>();
    auto work = q::test::nativeFamilyWork();
    const std::array<core::SubscriptionRequest, 1> wanted{{{{source.schema.recordContext(0), u"ONE"}, {}}}};
    {
        auto queue = create(origin, *lane, Family::STREAM, work);
        REQUIRE(queue);
        auto handle = queue->open(consumerBytes(), first, work);
        REQUIRE(handle);
        auto submit = q::test::nativeFamilySubmit();
        auto ticket = handle->replace(wanted, submit);
        REQUIRE(ticket);
        pumpNativeStream(*queue, [&] {
            return ticket->result().has_value();
        });
        const std::array<std::int32_t, 1> values{21};
        auto event = nativeStreamEvent(source.session, values);
        REQUIRE(queue->admit(std::move(event), work));
        pumpNativeStream(*queue, [&] {
            return first->retained.has_value();
        });
    }

    REQUIRE(first->retained);
    CHECK(first->retained->records().front().typedValues[2].raw == 21);
    CHECK(lane->queue->used.load() != 0);
    auto queue = create(origin, *lane, Family::STREAM, work);
    REQUIRE(queue);
    auto next = std::make_shared<Receiver>();
    auto handle = queue->open(consumerBytes(), next, work);
    REQUIRE(handle);
    CHECK_FALSE(handle->terminal());
    auto submit = q::test::nativeFamilySubmit();
    auto ticket = handle->replace(wanted, submit);
    REQUIRE(ticket);
    pumpNativeStream(*queue, [&] {
        return ticket->result().has_value();
    });
    const auto debt = lane->queue->used.load();
    first->retained.reset();
    CHECK(lane->queue->used.load() < debt);
    const std::array<std::int32_t, 1> values{22};
    auto event = nativeStreamEvent(source.session, values);
    REQUIRE(queue->admit(std::move(event), work));
    pumpNativeStream(*queue, [&] {
        return next->retained.has_value();
    });
    CHECK(next->values == std::vector<std::int64_t>{22});
}

TEST_CASE("native registration geometry performs no allocation on the actual qualified or unqualified CRT") {
    auto source = q::test::nativeFamilySource();
    const auto limits = consumerBytes();
    const auto shape = [&] {
        Observe observing(source, 0);

        return mux::detail::QueueReplaceAccess::nativeStorageGeometry(source.schema.records().size(), 0, limits, false);
    }();
    CHECK(source.allocations == 0);

    if constexpr (core::detail::qualifiedRecordControlBytes<int>().has_value()) {
        REQUIRE(shape);
        auto origin = catalog(source.schema);
        auto lane = Domains::create(ROOM, ROOM, ROOM, ROOM);
        REQUIRE(lane);
        auto work = q::test::nativeFamilyWork();
        auto queue = create(origin, *lane, Family::TICKER, work);
        REQUIRE(queue);
        auto receiver = std::make_shared<Receiver>();
        auto handle = queue->open(limits, receiver, work);
        REQUIRE(handle);
        const auto actual = queue->resources(*handle);
        REQUIRE(actual);
        CHECK(actual->fixedControlBytes == shape->fixedControlBytes);
    } else {
        REQUIRE_FALSE(shape);
        CHECK(shape.error().error == mux::QueueError::INVALID_CONFIGURATION);
    }
}

TEST_CASE("native queue lane validates its four control requests before touching the heap" *
          doctest::skip(!core::detail::qualifiedRecordControlBytes<int>().has_value())) {
    auto source = q::test::nativeFamilySource();
    const auto control = *core::detail::qualifiedRecordControlBytes<core::detail::RecordByteState>();
    const auto queueControl = *core::detail::qualifiedRecordControlBytes<mux::detail::NativeQueueLane>();
    const auto resident = control + *collectors::detail::nativeFrameBookBytes();

    for (std::size_t axis = 0; axis < 4; ++axis) {
        std::array<std::size_t, 4> totals{control, resident, control, queueControl};
        --totals[axis];
        auto result = [&] {
            Observe arm(source, 0);

            return Domains::create(totals[0], totals[1], totals[2], totals[3]);
        }();
        REQUIRE_FALSE(result);
        CHECK(result.error() == Cause::CAPACITY_EXCEEDED);
        CHECK(source.allocations == 0);
    }

    auto exact = Domains::create(control, resident, control, queueControl);
    REQUIRE(exact);
    CHECK(exact->queue->capacity == 0);
    CHECK(exact->collector.resident->used.load() + exact->controlBytes == resident);
}

TEST_CASE("native queue empty family factory pays exact control geometry and rolls back each allocation" *
          doctest::skip(!core::detail::qualifiedRecordControlBytes<int>().has_value())) {
    auto source = q::test::nativeFamilySource();
    const auto origin = catalog(source.schema);

    for (const auto family : {Family::TICKER, Family::HISTORY}) {
        const auto run = [&](std::size_t cap, std::size_t fault, bool small) {
            auto lane = Domains::create(ROOM, ROOM, ROOM, cap);
            REQUIRE(lane);
            const auto book = lane->collector.resident->used.load();
            std::size_t peak = 0, count = 0;
            {
                Cause pressure{};
                auto work = q::test::nativeFamilyWork();
                auto queue = [&] {
                    Observe arm(source, fault);

                    return create(origin, *lane, family, work, &pressure);
                }();
                count = source.allocations;
                CAPTURE(family);
                CAPTURE(fault);

                if (small) {
                    REQUIRE_FALSE(queue);
                    CHECK(pressure == Cause::CAPACITY_EXCEEDED);
                    CHECK(count == 0);
                } else if (fault != NO_FAULT) {
                    REQUIRE_FALSE(queue);
                } else {
                    REQUIRE(queue);
                }

                peak = lane->usage(*lane->queue).peak;
            }
            CHECK(lane->queue->used.load() == 0);
            CHECK(lane->collector.index->used.load() == 0);
            CHECK(lane->collector.resident->used.load() == book);

            return std::pair{peak, count};
        };
        const auto [need, n] = run(ROOM, NO_FAULT, false);
        REQUIRE(n > 0);
        run(need, NO_FAULT, false);
        run(need - 1, NO_FAULT, true);

        for (std::size_t i = 0; i < n; ++i) {
            run(need, i, false);
        }
    }
}

TEST_CASE("native family registration refunds every failed allocation before publishing a client" *
          doctest::skip(!core::detail::qualifiedRecordControlBytes<int>().has_value())) {
    auto source = q::test::nativeFamilySource();
    const auto origin = catalog(source.schema);

    for (const auto family : {Family::TICKER, Family::HISTORY}) {
        const auto run = [&](std::size_t ordinal) {
            auto lane = Domains::create(ROOM, ROOM, ROOM, ROOM);
            REQUIRE(lane);
            auto work = q::test::nativeFamilyWork();
            auto queue = create(origin, *lane, family, work);
            REQUIRE(queue);
            auto receiver = std::make_shared<Receiver>();
            const auto queueBase = lane->queue->used.load();
            const auto indexBase = lane->collector.index->used.load();
            const auto residentBase = lane->collector.resident->used.load();
            const auto revision = queue->aggregateEntries().size();
            auto handle = [&] {
                Observe observe(source, ordinal);

                return queue->open(consumerBytes(), receiver, work);
            }();
            const auto attempts = source.allocations;
            CAPTURE(family);
            CAPTURE(ordinal);

            if (ordinal == NO_FAULT) {
                REQUIRE(handle);
            } else {
                REQUIRE_FALSE(handle);
                CHECK(lane->queue->used.load() == queueBase);
                CHECK(lane->collector.index->used.load() == indexBase);
                CHECK(lane->collector.resident->used.load() == residentBase);
                CHECK(queue->resources().generations == 0);
                CHECK(queue->aggregateEntries().size() == revision);
                REQUIRE(queue->open(consumerBytes(), receiver, work));
            }

            return attempts;
        };
        const auto allocations = run(NO_FAULT);
        REQUIRE(allocations > 0);

        for (std::size_t ordinal = 0; ordinal < allocations; ++ordinal) {
            run(ordinal);
        }
    }
}

TEST_CASE("native retired ticket holds lane capacity across queue recreation without carrying the stop state" *
          doctest::skip(!core::detail::qualifiedRecordControlBytes<int>().has_value())) {
    auto source = q::test::nativeFamilySource();
    const auto origin = catalog(source.schema);

    for (const auto family : {Family::TICKER, Family::HISTORY}) {
        auto lane = Domains::create(ROOM, ROOM, ROOM, ROOM);
        REQUIRE(lane);
        auto receiver = std::make_shared<Receiver>();
        auto work = q::test::nativeFamilyWork();
        auto submit = q::test::nativeFamilySubmit();
        const auto old = [&] {
            auto queue = create(origin, *lane, family, work);
            REQUIRE(queue);
            auto handle = queue->open(consumerBytes(), receiver, work);
            REQUIRE(handle);
            auto ticket = handle->replace({}, submit);
            REQUIRE(ticket);
            pump(*queue, [&] {
                return ticket->result().has_value();
            });
            handle->requestStop(mux::StopMode::GRACEFUL);
            pump(*queue, [&] {
                return handle->terminal().has_value();
            });

            return std::pair{std::move(*handle), std::move(*ticket)};
        };
        auto retired = std::optional{old()};
        const auto debt = lane->queue->used.load();
        REQUIRE(debt > 0);
        auto next = create(origin, *lane, family, work);
        REQUIRE(next);
        auto limits = consumerBytes();
        const auto grant = limits.metadataBytes + limits.recordBytes + limits.batchBytes;
        {
            const auto available = lane->queue->capacity - lane->queue->used.load();
            REQUIRE(available > grant);
            core::detail::RecordByteReservation other(lane->queue, available - grant + 1);
            retired->first.requestStop(mux::StopMode::ABORT);
            auto denial = next->open(limits, receiver, work);
            REQUIRE_FALSE(denial);
            CHECK(denial.error().error == mux::QueueError::BUSY);
            retired.reset();
            auto opened = next->open(limits, receiver, work);
            REQUIRE(opened);
            CHECK_FALSE(opened->terminal());
        }
    }
}

TEST_CASE("native mixed registration reserves three actual fixed slices before opening its first lane" *
          doctest::skip(!core::detail::qualifiedRecordControlBytes<int>().has_value())) {
    using Registration = mux::detail::QueueReplaceAccess;
    using Consumer = mux::detail::NativeConsumerBytes;
    auto source = q::test::nativeFamilySource();
    auto origin = catalog(source.schema);
    auto streamLane = Domains::create(ROOM, ROOM, ROOM, ROOM);
    auto tickerLane = Domains::create(ROOM, ROOM, ROOM, ROOM);
    auto historyLane = Domains::create(ROOM, ROOM, ROOM, ROOM);
    REQUIRE(streamLane);
    REQUIRE(tickerLane);
    REQUIRE(historyLane);
    auto limits = consumerBytes();
    auto stream = q::test::nativeFamilyStream(source.schema, limits, 3);
    auto work = q::test::nativeFamilyWork();
    auto ticker = create(origin, *tickerLane, Family::TICKER, work);
    auto history = create(origin, *historyLane, Family::HISTORY, work);
    REQUIRE(ticker);
    REQUIRE(history);
    auto logical = Consumer::create(streamLane->queue, limits.metadataBytes, limits.recordBytes, limits.batchBytes);
    REQUIRE(logical);
    auto &child = **logical;
    const auto fee = *core::detail::qualifiedRecordControlBytes<Consumer>();
    CHECK(child.metadata.capacity + fee == limits.metadataBytes);
    CHECK(streamLane->queue->used.load() == fee);
    const std::array<mux::detail::NativeQueueOpen, 3> lanes{{{&stream.first, streamLane->queue, stream.second},
                                                             {&*ticker, tickerLane->queue, limits},
                                                             {&*history, historyLane->queue, limits}}};
    const auto oldTicker = tickerLane->queue->used.load();
    const auto oldHistory = historyLane->queue->used.load();
    {
        core::detail::RecordByteReservation other(historyLane->queue, historyLane->queue->capacity - oldHistory);
        auto denied = Registration::prepareOpen(lanes, *logical);
        REQUIRE_FALSE(denied);
        CHECK(denied.error().error == mux::QueueError::BUSY);
        CHECK(child.metadata.used.load() == 0);
        CHECK(tickerLane->queue->used.load() == oldTicker);
        CHECK(streamLane->queue->used.load() == fee);
        CHECK(stream.first.resources().generations == 0);
        CHECK(ticker->resources().generations == 0);
        CHECK(history->resources().generations == 0);
    }
    auto prepared = Registration::prepareOpen(lanes, *logical);
    REQUIRE(prepared);
    const auto fixed = child.metadata.used.load();
    REQUIRE(fixed < child.metadata.capacity);
    CHECK(child.records.used.load() == 0);
    CHECK(child.batches.used.load() == 0);
    std::array<std::shared_ptr<Receiver>, 3> receivers;
    std::array<std::optional<mux::MuxHandle>, 3> handles;

    for (std::size_t i = 0; i < lanes.size(); ++i) {
        receivers[i] = std::make_shared<Receiver>();
        auto handle = Registration::openPrepared(*lanes[i].queue, (*prepared)[i], receivers[i], work);
        REQUIRE(handle);
        CHECK((*prepared)[i].backing.consumer.size() == 0);
        CHECK((*prepared)[i].ownerArrays.size() == 0);
        CHECK(child.metadata.used.load() == fixed);
        handles[i] = std::move(*handle);
    }

    auto submit = q::test::nativeFamilySubmit();
    const std::array<core::SubscriptionRequest, 1> tickerKeys{{{{source.schema.recordContext(0), u"ONE"}, {}}}};
    const std::array<core::SubscriptionRequest, 1> historyKeys{{{{source.schema.recordContext(0), u"ONE"}, -1}}};
    auto first = handles[1]->replace(tickerKeys, submit);
    REQUIRE(first);
    pump(*ticker, [&] {
        return first->result().has_value();
    });
    auto second = handles[2]->replace(historyKeys, submit);
    REQUIRE(second);
    pump(*history, [&] {
        return second->result().has_value();
    });
    CHECK(child.metadata.used.load() > fixed);
    auto row = q::test::nativeFamilyEvent(source.session, Family::TICKER, u"ONE", 2, 11);
    REQUIRE(ticker->admit(std::move(row), work));
    {
        core::detail::RecordByteReservation other({*logical, &child.records}, child.records.capacity);

        for (std::size_t action = 0; action < 16; ++action) {
            auto work = q::test::nativeFamilyWork();
            REQUIRE(ticker->progress(work));
        }

        CHECK(receivers[1]->values.empty());
        CHECK_FALSE(handles[1]->terminal());
    }
    {
        core::detail::RecordByteReservation sibling({*logical, &child.batches}, child.batches.capacity);

        for (std::size_t action = 0; action < 16; ++action) {
            auto otherWork = q::test::nativeFamilyWork();
            REQUIRE(ticker->progress(otherWork));
        }

        CHECK(receivers[1]->values.empty());
        CHECK(ticker->resources(*handles[1])->queuedRecords == 1);
        CHECK_FALSE(handles[1]->terminal());
    }
    pump(*ticker, [&] {
        return receivers[1]->retained.has_value();
    });
    const auto firstRecord = child.records.used.load();
    const auto firstBatch = child.batches.used.load();
    REQUIRE(firstRecord > 0);
    REQUIRE(firstBatch > 0);
    auto historyRow = q::test::nativeFamilyEvent(source.session, Family::HISTORY, u"ONE", 2, 22, 4);
    REQUIRE(history->admit(std::move(historyRow), work));
    pump(*history, [&] {
        return receivers[2]->retained.has_value();
    });
    CHECK(child.records.used.load() > firstRecord);
    CHECK(child.batches.used.load() > firstBatch);
    receivers[2]->retained.reset();
    CHECK(child.records.used.load() == firstRecord);
    CHECK(child.batches.used.load() == firstBatch);
    receivers[1]->retained.reset();
    CHECK(child.records.used.load() == 0);
    CHECK(child.batches.used.load() == 0);
    CHECK(receivers[1]->values == std::vector<std::int64_t>{11});
    CHECK(receivers[2]->values == std::vector<std::int64_t>{22});
}

TEST_CASE("native mixed logical control retains one physical request through the last weak owner" *
          doctest::skip(!core::detail::qualifiedRecordControlBytes<int>().has_value())) {
    using Logical = mux::detail::NativeConsumerBytes;
    auto lane = Domains::create(ROOM, ROOM, ROOM, ROOM);
    REQUIRE(lane);
    auto source = q::test::nativeFamilySource();
    const auto fee = *core::detail::qualifiedRecordControlBytes<Logical>();
    auto refused = [&] {
        Observe observing(source, 0);

        return Logical::create(lane->queue, fee - 1, 0, 0);
    }();
    REQUIRE_FALSE(refused);
    CHECK(refused.error() == Cause::CAPACITY_EXCEEDED);
    CHECK(source.allocations == 0);
    CHECK(lane->queue->used.load() == 0);
    std::weak_ptr<Logical> weak;
    {
        auto owner = Logical::create(lane->queue, fee, 0, 0);
        REQUIRE(owner);
        CHECK((*owner)->metadata.capacity == 0);
        CHECK(lane->queue->used.load() == fee);
        weak = *owner;
    }
    CHECK(weak.expired());
    CHECK(lane->queue->used.load() == fee);
    weak.reset();
    CHECK(lane->queue->used.load() == 0);
}

TEST_CASE("native mixed command preflight distinguishes complete intrinsic cost from foreign occupancy" *
          doctest::skip(!core::detail::qualifiedRecordControlBytes<int>().has_value())) {
    using Registration = mux::detail::QueueReplaceAccess;
    using Consumer = mux::detail::NativeConsumerBytes;
    auto source = q::test::nativeFamilySource();
    auto origin = catalog(source.schema);
    auto limits = consumerBytes();
    const auto fee = *core::detail::qualifiedRecordControlBytes<Consumer>();
    const auto queueFee = *core::detail::qualifiedRecordControlBytes<mux::detail::NativeQueueLane>();
    std::size_t fixed = 0;
    std::size_t commandBytes = 0;
    std::size_t physicalFixed = 0;

    const auto exercise = [&](std::size_t metadata, bool calibrating, bool occupied, std::size_t queueTotal = ROOM) {
        auto tickerLane = Domains::create(ROOM, ROOM, ROOM, queueTotal);
        auto historyLane = Domains::create(ROOM, ROOM, ROOM, ROOM);
        REQUIRE(tickerLane);
        REQUIRE(historyLane);
        auto work = q::test::nativeFamilyWork();
        auto ticker = create(origin, *tickerLane, Family::TICKER, work);
        auto history = create(origin, *historyLane, Family::HISTORY, work);
        REQUIRE(ticker);
        REQUIRE(history);
        auto logical = Consumer::create(tickerLane->queue, metadata, limits.recordBytes, limits.batchBytes);
        REQUIRE(logical);
        auto &child = **logical;
        auto laneLimits = limits;
        laneLimits.metadataBytes = metadata;
        const std::array<mux::detail::NativeQueueOpen, 2> lanes{
            {{&*ticker, tickerLane->queue, laneLimits}, {&*history, historyLane->queue, laneLimits}}};
        auto prepared = Registration::prepareOpen(lanes, *logical);
        REQUIRE(prepared);
        fixed = child.metadata.used.load();
        auto receiver = std::make_shared<Receiver>();
        auto handle = Registration::openPrepared(*ticker, (*prepared)[0], receiver, work);
        REQUIRE(handle);
        auto sibling = Registration::openPrepared(*history, (*prepared)[1], receiver, work);
        REQUIRE(sibling);
        auto submit = q::test::nativeFamilySubmit();

        if (calibrating) {
            physicalFixed = tickerLane->queue->used.load();
            auto ticket = handle->clear(submit);
            REQUIRE(ticket);
            commandBytes = child.metadata.used.load() - fixed;
            REQUIRE(commandBytes > 1);

            return;
        }

        if (occupied) {
            {
                core::detail::RecordByteReservation other({*logical, &child.metadata}, 1);
                auto ticket = handle->clear(submit);
                REQUIRE_FALSE(ticket);
                CHECK(ticket.error() == mux::QueueError::BUSY);
                CHECK(child.metadata.used.load() == fixed + 1);
                CHECK(ticker->resources(*handle)->queuedCommands == 0);
            }

            auto ticket = handle->clear(submit);
            REQUIRE(ticket);
            pump(*ticker, [&] {
                return ticket->result().has_value();
            });
            CHECK(ticket->result()->status == mux::CommandStatus::APPLIED);
        } else {
            const auto ticket = [&] {
                Observe observing(source, NO_FAULT);

                return handle->clear(submit);
            }();
            REQUIRE_FALSE(ticket);
            CHECK(ticket.error() == mux::QueueError::RESOURCE_LIMIT);
            CHECK(source.allocations == 0);
            CHECK(child.metadata.used.load() == fixed);
            CHECK(ticker->resources(*handle)->queuedCommands == 0);
        }
    };

    exercise(limits.metadataBytes, true, false);
    const auto total = fee + fixed + commandBytes;
    exercise(total - 1, false, false);
    exercise(total, false, true);
    exercise(limits.metadataBytes, false, false, queueFee + physicalFixed + commandBytes - 1);
}

TEST_CASE("native command head cannot wait for its own metadata to fund a replacement mapping" *
          doctest::skip(!core::detail::qualifiedRecordControlBytes<int>().has_value())) {
    auto source = q::test::nativeFamilySource();
    auto origin = catalog(source.schema);
    auto limits = consumerBytes();
    const std::array<core::SubscriptionRequest, 1> desired{{{{source.schema.recordContext(0), u"ONE"}, {}}}};
    std::size_t commandBytes = 0;
    std::size_t fixed = 0;
    std::size_t physicalFixed = 0;

    const auto exercise = [&](bool calibrating, std::size_t queueTotal = ROOM) {
        auto lane = Domains::create(ROOM, ROOM, ROOM, queueTotal);
        REQUIRE(lane);
        auto work = q::test::nativeFamilyWork();
        auto queue = create(origin, *lane, Family::TICKER, work);
        REQUIRE(queue);
        auto receiver = std::make_shared<Receiver>();
        auto handle = queue->open(limits, receiver, work);
        REQUIRE(handle);
        const auto before = queue->resources().residentBytes;
        auto submit = q::test::nativeFamilySubmit();
        auto ticket = handle->replace(desired, submit);
        REQUIRE(ticket);

        if (calibrating) {
            commandBytes = queue->resources().residentBytes - before;
            fixed = queue->resources(*handle)->fixedControlBytes;
            physicalFixed = lane->queue->used.load();
            REQUIRE(commandBytes > 0);

            return;
        }

        pump(*queue, [&] {
            return ticket->result().has_value();
        });
        CHECK(ticket->result()->status == mux::CommandStatus::REJECTED);
        CHECK(ticket->result()->error == mux::MuxError::RESOURCE_LIMIT);
        CHECK(queue->resources(*handle)->queuedCommands == 0);
        CHECK_FALSE(handle->terminal());
        *ticket = {};
        auto clear = handle->clear(submit);
        REQUIRE(clear);
        pump(*queue, [&] {
            return clear->result().has_value();
        });
        CHECK(clear->result()->status == mux::CommandStatus::APPLIED);
    };

    exercise(true);
    const auto roomyMetadata = limits.metadataBytes;
    limits.metadataBytes = fixed + commandBytes;
    exercise(false);
    limits.metadataBytes = roomyMetadata;
    const auto queueFee = *core::detail::qualifiedRecordControlBytes<mux::detail::NativeQueueLane>();
    exercise(false, queueFee + physicalFixed);
}

TEST_CASE("native family accepts both charged binding residencies with the original schema and source metadata" *
          doctest::skip(!core::detail::qualifiedRecordControlBytes<int>().has_value())) {
    for (const auto family : {Family::TICKER, Family::HISTORY}) {
        for (const auto separate : {false, true}) {
            CAPTURE(family);
            CAPTURE(separate);
            auto source = q::test::nativeFamilySource();
            auto origin = catalog(source.schema);
            auto lane = Domains::create(ROOM, ROOM, ROOM, ROOM);
            REQUIRE(lane);
            auto work = q::test::nativeFamilyWork();
            auto queue = create(origin, *lane, family, work);
            REQUIRE(queue);
            auto receiver = std::make_shared<Receiver>();
            auto handle = queue->open(consumerBytes(), receiver, work);
            REQUIRE(handle);
            const core::SubscriptionRequest wanted[]{
                {{source.schema.recordContext(0), u"BOUND"},
                 family == Family::HISTORY ? std::optional<std::int64_t>{-1} : std::nullopt}};
            auto submit = q::test::nativeFamilySubmit();
            auto ticket = handle->replace(wanted, submit);
            REQUIRE(ticket);
            pump(*queue, [&] {
                return ticket->result().has_value();
            });
            auto event = q::test::nativeBoundEvent(source.schema, family, separate);
            REQUIRE(queue->admit(std::move(event), work));
            pump(*queue, [&] {
                return receiver->retained.has_value();
            });
            CHECK(receiver->values == std::vector<std::int64_t>{81});
            CHECK(receiver->retained->records().front().context.matches(source.schema.recordContext(0)));
        }
    }
}

TEST_CASE(
    "native registration fits its third view at the exact shared INDEX boundary and retries after one foreign byte" *
    doctest::skip(!core::detail::qualifiedRecordControlBytes<int>().has_value())) {
    auto source = q::test::nativeFamilySource();
    auto origin = catalog(source.schema);

    for (const auto family : {Family::TICKER, Family::HISTORY}) {
        const auto trial = [&](std::size_t cap, bool foreign) {
            auto lane = Domains::create(cap, ROOM, ROOM, ROOM);

            if (!lane) {
                return std::pair{false, std::size_t{0}};
            }

            auto work = q::test::nativeFamilyWork();
            auto queue = create(origin, *lane, family, work);

            if (!queue) {
                return std::pair{false, std::size_t{0}};
            }

            auto receiver = std::make_shared<Receiver>();
            auto a = queue->open(consumerBytes(), receiver, work);
            auto b = queue->open(consumerBytes(), receiver, work);

            if (!a || !b) {
                return std::pair{false, std::size_t{0}};
            }

            if (foreign) {
                const auto baseline = lane->collector.index->used.load();
                core::detail::RecordByteReservation other(lane->collector.index, 1);
                auto refused = queue->open(consumerBytes(), receiver, work);
                REQUIRE_FALSE(refused);
                CHECK(refused.error().error == mux::QueueError::BUSY);
                CHECK(lane->collector.index->used.load() == baseline + 1);
                CHECK(queue->resources().generations == 2);
            }

            auto third = queue->open(consumerBytes(), receiver, work);

            return std::pair{bool(third), lane->collector.index->used.load()};
        };
        auto low = std::size_t{0};
        auto high = static_cast<std::size_t>(ROOM);
        const auto roomy = trial(high, false);
        REQUIRE(roomy.first);

        while (high - low > 1) {
            const auto probe = low + (high - low) / 2;

            if (trial(probe, false).first) {
                high = probe;
            } else {
                low = probe;
            }
        }

        const auto exact = trial(high, true);
        REQUIRE(exact.first);
        CHECK(exact.second < roomy.second);
        CHECK_FALSE(trial(high - 1, false).first);
    }
}

TEST_CASE("native queue retires only scalar provenance after its last detached handle" *
          doctest::skip(!core::detail::qualifiedRecordControlBytes<int>().has_value())) {
    auto lane = Domains::create(ROOM, ROOM, ROOM, ROOM);
    REQUIRE(lane);
    std::optional<mux::MuxHandle> retained;
    std::weak_ptr<const void> identity;
    std::weak_ptr<const core::LocalSchema> catalogLifetime;
    {
        auto source = q::test::nativeFamilySource();
        auto origin = catalog(source.schema);
        identity = core::detail::FundedSchemaFactory::weakIdentity(source.schema);
        catalogLifetime = origin.origin.schema;
        auto work = q::test::nativeFamilyWork();
        auto ticker = create(origin, *lane, Family::TICKER, work);
        REQUIRE(ticker);
        const auto first = lane->queue->used.load();
        {
            auto history = create(origin, *lane, Family::HISTORY, work);
            REQUIRE(history);
            CHECK(lane->queue->used.load() > first);
        }
        CHECK(lane->queue->used.load() == first);
        auto receiver = std::make_shared<Receiver>();
        auto handle = ticker->open(consumerBytes(), receiver, work);
        REQUIRE(handle);
        handle->requestStop(mux::StopMode::GRACEFUL);
        pump(*ticker, [&] {
            return handle->terminal().has_value();
        });
        retained = std::move(*handle);
    }
    CHECK(catalogLifetime.expired());
    REQUIRE_FALSE(identity.expired());
    auto nextSource = q::test::nativeFamilySource();
    auto nextOrigin = catalog(nextSource.schema);
    auto work = q::test::nativeFamilyWork();
    const auto debt = lane->queue->used.load();
    Cause reason{};
    auto wrong = create(nextOrigin, *lane, Family::HISTORY, work, &reason);
    REQUIRE_FALSE(wrong);
    CHECK(reason == Cause::WRONG_CONTEXT);
    CHECK(lane->queue->used.load() == debt);
    std::barrier race(2);
    std::thread release([handle = std::move(retained), &race]() mutable {
        race.arrive_and_wait();
        handle.reset();
    });
    race.arrive_and_wait();
    {
        auto concurrent = create(nextOrigin, *lane, Family::HISTORY, work, &reason);
        CHECK((concurrent || reason == Cause::WRONG_CONTEXT));
    }
    release.join();
    CHECK(identity.expired());
    CHECK(lane->queue->used.load() == 0);
    REQUIRE(create(nextOrigin, *lane, Family::HISTORY, work));
}

TEST_CASE("native family routing and callback allocation faults preserve the source acknowledgement exactly once" *
          doctest::skip(!core::detail::qualifiedRecordControlBytes<int>().has_value())) {
    struct FixedReceiver final : mux::MuxConsumer {
        std::size_t calls = 0;
        std::int64_t value = 0;

        mux::BatchAction onBatch(const mux::BorrowedMuxBatch &batch) override {
            ++calls;
            value = batch.records().front().typedValues[2].raw;

            return mux::BatchAction::CONTINUE;
        }
    };

    for (const auto family : {Family::TICKER, Family::HISTORY}) {
        const auto run = [&](std::size_t ordinal) {
            auto source = q::test::nativeFamilySource();
            auto origin = catalog(source.schema);
            auto lane = Domains::create(ROOM, ROOM, ROOM, ROOM);
            REQUIRE(lane);
            auto work = q::test::nativeFamilyWork();
            auto queue = create(origin, *lane, family, work);
            REQUIRE(queue);
            auto receiver = std::make_shared<FixedReceiver>();
            auto handle = queue->open(consumerBytes(), receiver, work);
            REQUIRE(handle);
            const core::SubscriptionRequest desired[]{
                {{source.schema.recordContext(0), u"FAULT"},
                 family == Family::HISTORY ? std::optional<std::int64_t>{-1} : std::nullopt}};
            auto submit = q::test::nativeFamilySubmit();
            auto ticket = handle->replace(desired, submit);
            REQUIRE(ticket);
            pump(*queue, [&] {
                return ticket->result().has_value();
            });
            auto event =
                q::test::nativeFamilyEvent(source.session, family, u"FAULT", 2, 91, family == Family::HISTORY ? 4 : 0);
            REQUIRE(queue->admit(std::move(event), work));
            std::optional<mux::QueueError> error;
            {
                Observe observe(source, ordinal);

                for (std::size_t turn = 0; turn < 128 && !receiver->calls; ++turn) {
                    auto resources = q::test::nativeFamilyWork();
                    const auto progress = queue->progress(resources);

                    if (!progress) {
                        error = progress.error().error;
                        break;
                    }
                }
            }
            const auto attempts = source.allocations;
            CAPTURE(family);
            CAPTURE(ordinal);

            if (ordinal != NO_FAULT) {
                REQUIRE(error);
                CHECK(*error == mux::QueueError::ALLOCATION_FAILURE);
                CHECK(receiver->calls == 0);
                pump(*queue, [&] {
                    return receiver->calls != 0;
                });
            } else {
                REQUIRE_FALSE(error);
            }

            CHECK(receiver->calls == 1);
            CHECK(receiver->value == 91);
            handle->requestStop(mux::StopMode::GRACEFUL);
            pump(*queue, [&] {
                return handle->terminal().has_value();
            });
            const auto terminal = handle->terminal();
            CHECK(terminal->counts.queueAdmitted == 1);
            CHECK(terminal->counts.collectorAcknowledged == 1);

            return attempts;
        };
        const auto count = run(NO_FAULT);
        REQUIRE(count > 0);

        for (std::size_t ordinal = 0; ordinal < count; ++ordinal) {
            run(ordinal);
        }
    }
}

TEST_CASE("native HISTORY admission terminates only the view needing an intrinsically oversized pending snapshot" *
          doctest::skip(!core::detail::qualifiedRecordControlBytes<int>().has_value())) {
    auto source = q::test::nativeFamilySource();
    auto frames = q::test::nativeHistoryPendingFrames(source.session);
    auto work = q::test::nativeFamilyWork();
    const auto initial = collectors::detail::nativeFramePayloadBytes(frames.first, work.visits);
    REQUIRE(collectors::detail::nativeFramePayloadBytes(frames.second, work.visits) > initial);
    const auto control = *core::detail::qualifiedRecordControlBytes<core::detail::RecordByteState>();
    auto lane = Domains::create(ROOM, ROOM, control + initial, ROOM);
    REQUIRE(lane);
    auto origin = catalog(source.schema);
    auto queue = create(origin, *lane, Family::HISTORY, work);
    REQUIRE(queue);
    auto selected = std::make_shared<Receiver>();
    auto peer = std::make_shared<Receiver>();
    auto first = queue->open(consumerBytes(), selected, work);
    auto second = queue->open(consumerBytes(), peer, work);
    REQUIRE(first);
    REQUIRE(second);
    const core::SubscriptionRequest alpha[]{{{source.schema.recordContext(0), u"ALPHA"}, 0}};
    const core::SubscriptionRequest bravo[]{{{source.schema.recordContext(0), u"BRAVO"}, 0}};
    auto submit = q::test::nativeFamilySubmit();
    auto a = first->replace(alpha, submit);
    auto b = second->replace(bravo, submit);
    REQUIRE(a);
    REQUIRE(b);
    pump(*queue, [&] {
        return a->result().has_value() && b->result().has_value();
    });
    REQUIRE(queue->admit(std::move(frames.first), work));
    pump(*queue, [&] {
        return selected->retained && peer->retained;
    });
    bool admitted = false;
    pump(*queue, [&] {
        if (!admitted) {
            auto result = queue->admit(std::move(frames.second), work);

            if (result) {
                admitted = true;
            } else {
                REQUIRE(result.error().error == mux::QueueError::BUSY);
            }
        }

        return admitted;
    });
    pump(*queue, [&] {
        return first->terminal().has_value();
    });
    CHECK_FALSE(second->terminal());
    CHECK(peer->values == std::vector<std::int64_t>{20});
    CHECK(first->terminal()->counts.collectorAcknowledged == 1);
    CHECK(first->terminal()->counts.queueAdmitted == 1);
    REQUIRE(first->terminal()->primary);
}

TEST_CASE("native TICKER permanent shared refusal reaches both terminal views with no accepted source record" *
          doctest::skip(!core::detail::qualifiedRecordControlBytes<int>().has_value())) {
    auto source = q::test::nativeFamilySource();
    auto event = q::test::nativeFamilyEvent(source.session, Family::TICKER, u"ALPHA", 2, 9);
    auto work = q::test::nativeFamilyWork();
    const auto control = *core::detail::qualifiedRecordControlBytes<core::detail::RecordByteState>();
    const auto need = collectors::detail::nativeFramePayloadBytes(event, work.visits);
    REQUIRE(need > 0);
    auto lane = Domains::create(ROOM, ROOM, control + need - 1, ROOM);
    REQUIRE(lane);
    auto origin = catalog(source.schema);
    auto queue = create(origin, *lane, Family::TICKER, work);
    REQUIRE(queue);
    auto receiver = std::make_shared<Receiver>();
    auto first = queue->open(consumerBytes(), receiver, work);
    auto second = queue->open(consumerBytes(), receiver, work);
    REQUIRE(first);
    REQUIRE(second);
    const core::SubscriptionRequest desired[]{{{source.schema.recordContext(0), u"ALPHA"}, {}}};
    auto submit = q::test::nativeFamilySubmit();
    auto a = first->replace(desired, submit);
    auto b = second->replace(desired, submit);
    REQUIRE(a);
    REQUIRE(b);
    pump(*queue, [&] {
        return a->result().has_value() && b->result().has_value();
    });
    auto denied = queue->admit(std::move(event), work);
    REQUIRE_FALSE(denied);
    REQUIRE(denied.error().source);
    CHECK(std::get<collectors::TickerError>(*denied.error().source) == collectors::TickerError::RESOURCE_LIMIT);
    pump(*queue, [&] {
        return first->terminal().has_value() && second->terminal().has_value();
    });
    CHECK(receiver->values.empty());
    CHECK(first->terminal()->counts.collectorAcknowledged == 0);
    CHECK(second->terminal()->counts.queueAdmitted == 0);
}

TEST_CASE("native family admission retains the external frame on pressure and drains each source projection once" *
          doctest::skip(!core::detail::qualifiedRecordControlBytes<int>().has_value())) {
    for (const auto family : {Family::TICKER, Family::HISTORY}) {
        CAPTURE(family);
        auto source = q::test::nativeFamilySource();
        auto origin = catalog(source.schema);
        auto lane = Domains::create(ROOM, ROOM, ROOM, ROOM);
        REQUIRE(lane);
        auto work = q::test::nativeFamilyWork();
        auto queue = create(origin, *lane, family, work);
        REQUIRE(queue);
        auto receiver = std::make_shared<Receiver>();
        auto opened = queue->open(consumerBytes(), receiver, work);
        REQUIRE(opened);
        const core::SubscriptionRequest requests[]{
            {{source.schema.recordContext(0), u"ALPHA"},
             family == Family::HISTORY ? std::optional<std::int64_t>{-4} : std::nullopt}};
        auto submit = q::test::nativeFamilySubmit();
        auto ticket = opened->replace(requests, submit);
        REQUIRE(ticket);
        pump(*queue, [&] {
            return ticket->result().has_value();
        });
        REQUIRE(ticket->result()->status == mux::CommandStatus::APPLIED);
        REQUIRE(queue->aggregateEntries().size() == 1);
        auto event =
            q::test::nativeFamilyEvent(source.session, family, u"ALPHA", 3, 71, family == Family::HISTORY ? 4 : 0);
        {
            core::detail::RecordByteReservation held(lane->collector.payload, lane->collector.payload->capacity);
            auto denied = queue->admit(std::move(event), work);
            REQUIRE_FALSE(denied);
            CHECK(denied.error().error == mux::QueueError::BUSY);
            CHECK(event.residentBytes() > 0);
            CHECK(queue->resources().pendingRecords == 0);
        }
        REQUIRE(queue->admit(std::move(event), work));
        pump(*queue, [&] {
            return !receiver->values.empty();
        });
        REQUIRE(receiver->values.size() == 1);
        CHECK(receiver->values.front() == 71);
        opened->requestStop(mux::StopMode::GRACEFUL);
        pump(*queue, [&] {
            return opened->terminal().has_value();
        });
        const auto terminal = opened->terminal();
        REQUIRE(terminal);
        CHECK(terminal->counts.collectorAcknowledged == 1);
        CHECK(terminal->counts.queueAdmitted == 1);
        REQUIRE(receiver->retained);
        CHECK(receiver->retained->records().front().typedValues[2].raw == 71);
    }
}
