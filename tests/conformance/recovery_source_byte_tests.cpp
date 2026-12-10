// Copyright (c) 2026 ttldtor.
// SPDX-License-Identifier: BSL-1.0
#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include "../../src/client/funded_endpoint_options.hpp"
#include "../../src/transport/source_replay.hpp"
#include "../../src/transport/tcp_recovery_factory.hpp"
#include "recovery_test_support.hpp"
#include "source_allocation_fault.hpp"

#include "../../src/core/funded_record_array.hpp"
#include "../../src/protocol/source_session.hpp"
#include "../../src/transport/recovery_core.hpp"
#include "../../src/transport/recovery_core_support.hpp"
#include "qd/protocol/incoming_subscription.hpp"
#include "recovery_history_status_support.hpp"
#include <algorithm>
#include <array>
#include <cstdio>
#include <limits>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace {
namespace q = org::ttldtor::qdcxx;
namespace c = q::core;
namespace cd = c::detail;
namespace t = q::transport;
namespace td = t::detail;
namespace pd = q::protocol::detail;
namespace r = q::test::recovery;
using Error = cd::RecordBlockError;
using namespace std::chrono_literals;
constexpr auto ample = std::size_t{64} * 1024 * 1024;

t::RecoveryWork work() {
    return {1000, 10000000, 10000000, 10000000};
}

struct Scenario {
    cd::SourceByteDomains domains;
    td::SourceRecoveryProfile profile;
};

Scenario scenario(std::size_t input, std::size_t output) {
    auto domains = cd::SourceByteDomains::create(input, output);
    REQUIRE(domains);
    auto schema = std::make_shared<c::LocalSchema>(r::schema());
    auto settings = r::settings(1, 2);
    settings.timeouts.connect = 150ms;
    auto endpoint = q::client::detail::FundedEndpointOptions::create(
        schema, std::move(settings), cd::RecordByteReservation::adopt(domains->input(), 0), domains->input());
    REQUIRE(endpoint);
    const auto root = domains->outputBudget().usedBytes();
    auto budgets = r::preparation();
    auto declarations = pd::SourceWriterLayouts::fromSchema(*schema, domains->output(), root, budgets.writer);
    REQUIRE(declarations);
    auto blueprint = std::allocate_shared<pd::SourceWriterLayouts>(
        cd::RecordBlockAllocator<pd::SourceWriterLayouts>{domains->output()}, std::move(*declarations));

    return {*domains,
            {*domains,
             {schema},
             std::move(*endpoint),
             std::move(blueprint),
             domains->inputBudget().usedBytes(),
             domains->outputBudget().usedBytes() - root,
             65536,
             65536}};
}

struct Peaks {
    std::size_t input{}, output{};
};

Peaks prepareReal(const td::BootstrapLease &lease, Peaks cap, bool holdsInput = false, bool holdsOutput = false,
                  bool intrinsic = false, bool timed = false) {
    auto fixture = scenario(cap.input, cap.output);
    t::RecoveryQueues queues;
    auto settings = r::options();
    settings.limits = {};
    const auto seeds = td::sourceRecoveryWork(fixture.profile, r::preparation().queues);
    auto prep = seeds.preparation;
    auto owner = td::TcpRecoveryFactory::createForSource(lease, fixture.profile, std::move(queues), settings, prep);
    REQUIRE(owner);
    auto weak = td::TcpRecoveryFactory::weakControl(*owner);
    REQUIRE_FALSE(weak.expired());
    const auto liveIn = fixture.domains.inputBudget().usedBytes(), liveOut = fixture.domains.outputBudget().usedBytes();
    auto in = cd::RecordByteReservation(fixture.domains.input(), holdsInput ? 1 : 0);
    auto out = cd::RecordByteReservation(fixture.domains.output(), holdsOutput ? 1 : 0);
    REQUIRE(owner->start());
    auto turn = r::turn();
    auto first = owner->poll(turn);
    REQUIRE(first);

    if (holdsInput || holdsOutput) {
        REQUIRE(first->attempts == 0);
        CHECK(first->first.error == t::RecoveryError::NONE);
        CHECK(fixture.domains.inputBudget().usedBytes() == liveIn + in.size());
        CHECK(fixture.domains.outputBudget().usedBytes() == liveOut + out.size());

        if (timed)
            std::this_thread::sleep_for(fixture.profile.endpoint.settings().timeouts.connect + 10ms);

        in = {};
        out = {};
        turn = r::turn();
        first = owner->poll(turn);
        REQUIRE(first);
    }

    if (intrinsic || timed) {
        REQUIRE(first->attempts == 0);
        CHECK(first->first.error == t::RecoveryError::RESOURCE_LIMIT);
    } else {
        REQUIRE(first->attempts == 1);
        REQUIRE(first->first.error == t::RecoveryError::NONE);
    }

    Peaks peak{fixture.domains.input()->peak.load(), fixture.domains.output()->peak.load()};
    owner = std::unexpected(t::RecoveryDiagnostic{});
    CHECK(weak.expired());
    CHECK(fixture.domains.inputBudget().usedBytes() == liveIn);
    CHECK(fixture.domains.outputBudget().usedBytes() == liveOut);
    weak.reset();
    CHECK(fixture.domains.inputBudget().usedBytes() == fixture.profile.permanentInputBytes);

    return peak;
}
} // namespace

TEST_CASE("source recovery turn funds shared INPUT retirement in every receiving coordinate") {
    constexpr std::size_t SOURCE_INPUT_BYTES = 512U * 1024 * 1024;
    auto fixture = scenario(SOURCE_INPUT_BYTES, ample);
    const auto inputBefore = fixture.domains.inputBudget().usedBytes();
    const auto outputBefore = fixture.domains.outputBudget().usedBytes();
    const auto &ordinary = fixture.profile.endpoint.settings().budgets.protocolTurn;
    REQUIRE(SOURCE_INPUT_BYTES > ordinary.bytes);
    const auto lanes = r::preparation().queues;
    const auto seeded = td::sourceRecoveryWork(fixture.profile, lanes).turn;
    auto session = seeded.session;

    // A held event can conservatively charge the full shared INPUT domain on release.
    // That debit must leave the independently configured ordinary protocol turn usable.
    REQUIRE(session.bytes >= SOURCE_INPUT_BYTES);
    session.bytes -= SOURCE_INPUT_BYTES;
    CHECK(session.bytes >= ordinary.bytes);
    CHECK(session.operations == ordinary.operations);
    CHECK(session.visits == ordinary.visits);
    CHECK(session.textUnits == ordinary.textUnits);
    CHECK(fixture.domains.inputBudget().usedBytes() == inputBefore);
    CHECK(fixture.domains.outputBudget().usedBytes() == outputBefore);

    const auto checkQueueRelease = [&](auto actual, const auto &ordinaryWork, std::size_t wrapperBytes) {
        // An incoming frame and a previous retained frame can retire in the same collector transaction.
        REQUIRE(ordinaryWork.visits >= 2);
        const auto release = 2 * (SOURCE_INPUT_BYTES + wrapperBytes);
        REQUIRE(actual.bytes >= release);
        actual.bytes -= release;
        CHECK(actual.bytes >= ordinaryWork.bytes);
        CHECK(actual.operations == ordinaryWork.operations);
        CHECK(actual.visits == ordinaryWork.visits);
    };

    for (std::size_t family = 0; family != lanes.size(); ++family) {
        checkQueueRelease(seeded.queues[family], lanes[family], sizeof(q::protocol::LiveEvent));
        checkQueueRelease(seeded.queues[family].stream, lanes[family].stream, 0);
        checkQueueRelease(seeded.queues[family].ticker, lanes[family].ticker, 0);
        checkQueueRelease(seeded.queues[family].history, lanes[family].history, 0);
    }

    auto largest = scenario(std::numeric_limits<std::size_t>::max(), ample);
    const auto saturated = td::sourceRecoveryWork(largest.profile, r::preparation().queues).turn.session;
    CHECK(saturated.bytes == std::numeric_limits<std::size_t>::max());

    for (const auto &queue : td::sourceRecoveryWork(largest.profile, lanes).turn.queues) {
        CHECK(queue.bytes == std::numeric_limits<std::size_t>::max());
        CHECK(queue.stream.bytes == std::numeric_limits<std::size_t>::max());
        CHECK(queue.ticker.bytes == std::numeric_limits<std::size_t>::max());
        CHECK(queue.history.bytes == std::numeric_limits<std::size_t>::max());
    }
}

TEST_CASE("funded plain preparation has independent exact physical thresholds, retry and weak control") {
    if (!cd::qualifiedRecordControlBytes<int>())
        return;

    auto bootstrap = t::RuntimeBootstrap::create();
    REQUIRE(bootstrap);
    auto lease = td::BootstrapLease::acquire(*bootstrap);
    REQUIRE(lease);
    auto peak = prepareReal(*lease, {ample, ample});
    CAPTURE(peak.input);
    CAPTURE(peak.output);
    prepareReal(*lease, peak);
    prepareReal(*lease, {peak.input - 1, peak.output}, false, false, true);
    prepareReal(*lease, {peak.input, peak.output - 1}, false, false, true);
    prepareReal(*lease, peak, true);
    prepareReal(*lease, peak, false, true);
    prepareReal(*lease, peak, true, true);
    prepareReal(*lease, peak, true, false, false, true);
    std::printf("funded real source epoch INPUT peak=%zu OUTPUT peak=%zu\n", peak.input, peak.output);
}

TEST_CASE("funded replay keeps the locally admitted prefix on a new revision and rolls back each allocation") {
    const auto schema = r::schema();
    const auto origin = schema.recordContext(0);
    using R = c::SubscriptionRequest;
    const auto req = [&](std::u16string_view s, std::int64_t bound) {
        return R{{origin, s}, bound};
    };
    const std::array first{req(u"A", -9), req(u"B", -7), req(u"C", 2)};
    const std::array revised{req(u"C", 1), req(u"B", -12), req(u"D", 3)};
    const std::array third{req(u"C", 0), req(u"E", -4)};
    const auto setup = [&](auto &bank, td::SourceReplay &map) {
        auto w = work();
        REQUIRE(map.refresh(first, 1, bank.state(), 0, w));

        while (map.count)
            map.commit();
    };
    std::size_t maxBytes = 0, attempts = 0;
    {
        cd::RecordByteBudget bank(ample);
        td::SourceReplay map;
        setup(bank, map);
        auto w = work();
        REQUIRE(map.refresh(revised, 2, bank.state(), map.bytes(), w));
        maxBytes = bank.state()->peak.load();
        bool removal = false;
        CHECK(map.next(removal).key.symbol == u"A");
        REQUIRE(removal);
        map.commit();
        CHECK(map.next(removal).key.symbol == u"B");
        CHECK_FALSE(removal);
        auto prior = bank.usedBytes();
        REQUIRE(map.refresh(third, 3, bank.state(), map.bytes(), w));
        CHECK(prior > 0);
        CHECK(map.next(removal).key.symbol == u"B");
        REQUIRE(removal);
        map.commit();
        const auto &replace = map.next(removal);
        CHECK(replace.key.symbol == u"C");
        CHECK(replace.historyBound == 0);
        CHECK_FALSE(removal);
        map.commit();
        CHECK(map.next(removal).key.symbol == u"E");
        CHECK_FALSE(removal);
        map.commit();
        CHECK(map.count == 0);
    }

    for (std::size_t cap : {maxBytes - 1, maxBytes}) {
        cd::RecordByteBudget bank(cap);
        td::SourceReplay map;
        setup(bank, map);
        auto w = work();
        const auto live = map.bytes();

        if (cap < maxBytes) {
            auto shortfall = map.refresh(revised, 2, bank.state(), live, w);
            REQUIRE_FALSE(shortfall);
            CHECK(shortfall.error() == Error::CAPACITY_EXCEEDED);
            CHECK(map.revision == 1);
            continue;
        }

        {
            cd::RecordByteReservation held(bank.state(), 1);
            auto blocked = map.refresh(revised, 2, bank.state(), live, w);
            REQUIRE_FALSE(blocked);
            CHECK(blocked.error() == Error::WOULD_BLOCK);
        }

        for (;; ++attempts) {
            REQUIRE(attempts < 24);
            bool failed = false;
            try {
                source_allocation_test::Fault fault(attempts);

                if (!map.refresh(revised, 2, bank.state(), live, w))
                    std::abort();
            } catch (const std::bad_alloc &) {
                failed = true;
            }

            if (!failed)
                break;

            CHECK(bank.usedBytes() == live);
            CHECK(map.revision == 1);
            CHECK(map.count == 0);
        }
    }

    CHECK(attempts >= 6);
    std::printf("funded replay old/new/scratch peak=%zu actual allocation ordinals=%zu\n", maxBytes, attempts);
}

TEST_CASE("one complete funded replay emits a thousand distinct symbols with linear cursor work") {
    cd::RecordByteBudget bank(ample);
    td::SourceReplay map;
    const auto schema = r::schema();
    const auto origin = schema.recordContext(0);
    constexpr std::size_t count = 1024;
    std::vector<std::array<char16_t, 2>> names(count);
    std::vector<c::SubscriptionRequest> keys;

    for (std::size_t i = 0; i < count; ++i) {
        auto key = (i * 413) % count;
        names[i] = {static_cast<char16_t>(key >> 5), static_cast<char16_t>(key & 31)};
        keys.push_back({{origin, {names[i].data(), names[i].size()}}, {}});
    }

    auto w = work();
    REQUIRE(map.refresh(keys, 3, bank.state(), 0, w));
    REQUIRE(map.count == count);
    const auto after = w.visits;

    for (const auto &r : keys) {
        bool remove = false;
        REQUIRE(map.refresh(keys, 3, bank.state(), map.bytes(), w));
        REQUIRE(map.next(remove).key.symbol == r.key.symbol);
        REQUIRE_FALSE(remove);
        map.commit();
    }

    CHECK(map.count == 0);
    CHECK(w.visits == after);
    std::printf("funded replay %zu distinct keys, paid preparation visits=%zu\n", count, work().visits - after);
}

TEST_CASE("every funded recovery control and real epoch allocation unwinds before retry") {
    if (!cd::qualifiedRecordControlBytes<int>())
        return;

    auto bootstrap = t::RuntimeBootstrap::create();
    REQUIRE(bootstrap);
    auto lease = td::BootstrapLease::acquire(*bootstrap);
    REQUIRE(lease);
    auto fixture = scenario(ample, ample);
    const auto inputFloor = fixture.domains.inputBudget().usedBytes(),
               outputFloor = fixture.domains.outputBudget().usedBytes();
    auto open = [&] {
        t::RecoveryQueues queues;
        auto prep = r::preparation();
        auto options = r::options();

        return td::TcpRecoveryFactory::createForSource(*lease, fixture.profile, std::move(queues), options, prep);
    };
    std::size_t controls = 0;

    for (;; ++controls) {
        t::RecoveryQueues queues;
        auto prep = r::preparation();
        auto options = r::options();
        auto owner = [&] {
            source_allocation_test::Fault bad(controls);

            return td::TcpRecoveryFactory::createForSource(*lease, fixture.profile, std::move(queues), options, prep);
        }();

        if (owner)
            break;

        REQUIRE(owner.error().error == t::RecoveryError::ALLOCATION_FAILURE);
        REQUIRE(fixture.domains.inputBudget().usedBytes() == inputFloor);
    }

    REQUIRE(controls == 1);
    std::size_t ordinals = 0;

    for (;; ++ordinals) {
        auto owner = open();
        REQUIRE(owner);
        REQUIRE(owner->start());
        auto turn = r::turn();
        const auto status = [&] {
            source_allocation_test::Fault bad(ordinals);

            return owner->poll(turn);
        }();
        REQUIRE(status);
        const bool prepared = status->first.error == t::RecoveryError::NONE && status->attempts == 1;

        if (!prepared) {
            CAPTURE(ordinals);
            CHECK(status->first.error == t::RecoveryError::ALLOCATION_FAILURE);
            CHECK(status->first.stage != "recovery-action-proof");
        }

        owner = std::unexpected(t::RecoveryDiagnostic{});
        REQUIRE(fixture.domains.inputBudget().usedBytes() == inputFloor);
        REQUIRE(fixture.domains.outputBudget().usedBytes() == outputFloor);

        if (prepared)
            break;

        REQUIRE(ordinals < 256);
    }

    CHECK(ordinals > 10);
    std::printf("funded recovery control fault ordinals=%zu epoch+real SDK constructor ordinals=%zu\n", controls,
                ordinals);
}

namespace {
namespace p = q::protocol;
namespace h = q::test::history_status;

/** Owned observation of one attempted or decoded frame, never a borrowed replay-bank view. */
struct SourcePrefixFrame {
    p::SubscriptionMessage message;                                              ///< Actual family/action.
    std::vector<std::pair<std::u16string, std::optional<std::int64_t>>> entries; ///< Exact tuple order and bounds.
};

/** Controlled native adapter around an actual funded session; production Core owns replay and queue progress. */
class SourcePrefixBackend final : public td::RecoveryBackend {
    std::optional<p::LiveSession> session_;
    std::optional<p::LiveEvent> next_;
    td::SourceRecoveryState *source_ = nullptr;
    std::size_t fixedOutput_ = 0;
    td::RecoveryAttemptFacts actual_{};

    public:
    bool blockSubscriptions = true;          ///< Hold all free OUTPUT inside every actual compose, including fallback.
    std::size_t physicalRefusals = 0;        ///< Actual funded writer/pending allocation refusals.
    std::vector<SourcePrefixFrame> attempts; ///< Inputs copied while the synchronous callback owns their views.
    std::vector<SourcePrefixFrame> frames;   ///< Independently decoded successful whole wire envelopes.

    /** @copydoc td::RecoveryBackend::prepare */
    std::expected<void, t::RecoveryDiagnostic> prepare(td::RecoveryConfiguration &, p::SubscriptionWriter &&,
                                                       t::RecoveryTurnWork &) override {
        return std::unexpected(t::RecoveryDiagnostic{t::RecoveryError::UNSUPPORTED_PROFILE, "prefix-legacy-backend"});
    }

    /** @copydoc td::RecoveryBackend::prepareSource */
    std::expected<void, t::RecoveryDiagnostic> prepareSource(td::RecoveryConfiguration &configuration,
                                                             t::RecoveryTurnWork &work, void *argument,
                                                             bool (*tryEnter)(void *) noexcept, Error &) override {
        source_ = configuration.source;
        REQUIRE(source_);
        const auto &profile = source_->profile;
        const auto &settings = configuration.endpoint.settings();
        const auto output = profile.domains.output();
        const auto held = source_->heldOutputBytes();
        const auto other = profile.permanentOutputBytes + held;
        const auto root = *cd::qualifiedRecordControlBytes<cd::RecordByteState>();
        auto schema = cd::copyFundedSchema(profile.origin.schema, settings.budgets.schema, output, root + other);
        REQUIRE(schema);
        auto layouts = pd::SourceWriterLayouts::copy(configuration.descriptions(), output,
                                                     root + other + schema->backing.size(), work.writer);
        REQUIRE(layouts);
        pd::SourceWriterInputs inputs{profile.origin,
                                      std::move(schema->backing),
                                      std::move(layouts->backing),
                                      std::move(schema->schema),
                                      std::move(layouts->records),
                                      output};
        auto writer = pd::SourceWriter::create(inputs, settings.budgets.layout, settings.budgets.writer, work.writer,
                                               configuration.options.selectors, other);
        REQUIRE(writer);
        pd::SourceSession sourceSession{profile.domains,
                                        *writer,
                                        profile.decodedFrameBytes,
                                        profile.outputFrameBytes,
                                        profile.permanentInputBytes,
                                        other};
        auto session = sourceSession.create(settings.budgets.session, work.session);
        REQUIRE(session);
        REQUIRE(tryEnter(argument));
        session_.emplace(std::move(*session));
        fixedOutput_ = pd::SourceSession::outputQuota(*session_)->fixed - held;
        source_->epochOutputFixed = fixedOutput_;
        const auto ready = r::ready();
        auto admitted = session_->feed(ready, work.session);
        REQUIRE(admitted.status == p::LiveStatus::EVENT);
        REQUIRE(admitted.accepted == ready.size());
        REQUIRE(admitted.event);
        next_ = std::move(admitted.event);
        actual_ = {
            true, false, true, false, session_->peer().identity().generation(), p::LiveAuthentication::UNCHALLENGED, 0};

        return {};
    }

    /** @copydoc td::RecoveryBackend::sourceReplayBytes */
    void sourceReplayBytes(std::size_t bytes) noexcept override {
        if (session_) {
            pd::SourceSession::outputQuota(*session_)->fixed = fixedOutput_ + bytes;
        }
    }

    /** @copydoc td::RecoveryBackend::start */
    std::expected<void, t::RecoveryDiagnostic> start() override {
        actual_.connected = true;

        return {};
    }

    /** @copydoc td::RecoveryBackend::poll */
    std::expected<t::TcpPollResult, t::RecoveryDiagnostic> poll(t::RecoveryTurnWork &, bool decodeInput) override {
        if (next_ && decodeInput) {
            t::TcpPollResult result{t::TcpPollStatus::EVENT, std::move(next_)};
            next_.reset();

            return result;
        }

        return t::TcpPollResult{};
    }

    /** @copydoc td::RecoveryBackend::protocol */
    std::expected<void, t::RecoveryDiagnostic> protocol(p::LiveProtocolView, p::LiveWork &) override {
        return {};
    }

    /** @copydoc td::RecoveryBackend::describe */
    std::expected<void, t::RecoveryDiagnostic> describe(std::span<const std::int32_t>, p::LiveWork &) override {
        return {};
    }

    /** @copydoc td::RecoveryBackend::subscribe */
    std::expected<void, t::RecoveryDiagnostic> subscribe(p::SubscriptionMessage message,
                                                         std::span<const c::SubscriptionRequest> requests,
                                                         p::LiveWork &work) override {
        SourcePrefixFrame attempt{message, {}};
        std::size_t largest = 0, units = 0;

        for (const auto &request : requests) {
            attempt.entries.emplace_back(request.key.symbol, request.historyBound);
            largest = std::max(largest, request.key.symbol.size());
            units += request.key.symbol.size();
        }

        attempts.push_back(std::move(attempt));
        const auto output = source_->profile.domains.output();
        cd::RecordByteReservation foreign(output, blockSubscriptions ? output->capacity - output->used.load() : 0);
        auto cause = Error::INVALID_RANGE;
        auto *quota = pd::SourceSession::outputQuota(*session_);
        auto composed = quota->observe(cause, [&] {
            return session_->subscribe(message, requests, work);
        });

        if (!composed) {
            REQUIRE(blockSubscriptions);
            REQUIRE(composed.error() == p::LiveError::RESOURCE_LIMIT);
            REQUIRE(cause == Error::WOULD_BLOCK);
            ++physicalRefusals;

            return std::unexpected(
                td::recoveryTransportDiagnostic({t::TcpError::RESOURCE_LIMIT, "source-output-occupied"}));
        }

        const auto bound = source_->profile.outputFrameBytes;
        p::FrameReader reader({bound, bound + 9});
        auto extracted = reader.feed(composed->bytes());
        REQUIRE(extracted.status == p::FrameStatus::FRAME_READY);
        REQUIRE(extracted.accepted == composed->bytes().size());
        REQUIRE(extracted.frame);
        REQUIRE(extracted.frame->payload.size() + 1 <= bound);
        REQUIRE(reader.finish() == p::FrameStatus::FINISHED);
        const std::array<p::IncomingSubscriptionRecord, 1> mapping{{{0, 0}}};
        const auto &local = source_->profile.endpoint.schema();
        p::IncomingSubscriptionWork decodeWork{1, composed->bytes().size(), 100000, 100000};
        const p::IncomingSubscriptionLimits limits{
            composed->bytes().size(), local.records().size(), mapping.size(), requests.size(), largest, units};
        auto decoded = p::decodeIncomingSubscription(*extracted.frame, local, mapping, limits, decodeWork);
        REQUIRE(decoded);
        CHECK(decoded->message == message);
        CHECK(composed->subscriptionRecords() == requests.size());
        SourcePrefixFrame frame{decoded->message, {}};

        for (const auto &entry : decoded->entries) {
            frame.entries.emplace_back(entry.symbol, entry.historyBound);
        }

        frames.push_back(std::move(frame));

        return {};
    }

    /** @copydoc td::RecoveryBackend::heartbeat */
    std::expected<void, t::RecoveryDiagnostic> heartbeat(p::LiveWork &) override {
        return {};
    }

    /** @copydoc td::RecoveryBackend::abort */
    void abort() noexcept override {
        actual_.terminal = actual_.present;
        actual_.connected = false;
    }

    /** @copydoc td::RecoveryBackend::dispose */
    void dispose() noexcept override {
        next_.reset();
        session_.reset();
        actual_ = {};
    }

    /** @copydoc td::RecoveryBackend::facts */
    td::RecoveryAttemptFacts facts() const noexcept override {
        return actual_;
    }

    /** @copydoc td::RecoveryBackend::failure */
    td::RecoveryAttemptFailure failure() const noexcept override {
        return {};
    }

    /** @copydoc td::RecoveryBackend::wireTerminal */
    std::optional<t::TcpTerminal> wireTerminal() const noexcept override {
        return actual_.terminal ? std::optional<t::TcpTerminal>{t::TcpTerminal{}} : std::nullopt;
    }

    /** @copydoc td::RecoveryBackend::nextWake */
    std::optional<td::RecoveryClock::time_point> nextWake() const noexcept override {
        return {};
    }
};
} // namespace

TEST_CASE("funded source replay prefixes compose real bounded HISTORY frames without committing refused output") {
    if (!cd::qualifiedRecordControlBytes<int>())
        return;

    auto fixture = scenario(ample, ample);
    fixture.profile.outputFrameBytes = 48;
    td::SourceRecoveryState source{fixture.profile};
    const auto &schema = source.profile.endpoint.schema();
    const auto origin = schema.recordContext(0);
    using Request = c::SubscriptionRequest;
    const std::array initial{Request{{origin, u"A"}, -9}, Request{{origin, u"B"}, -7}, Request{{origin, u"C"}, 2}};
    auto recorder = std::make_shared<h::Recorder>();
    auto queue = h::queue(schema);
    auto handle = h::open(queue, recorder);
    q::mux::QueueSubmitWork submit{10000, 1000000, 1000000, 1000000};
    auto initialTicket = handle.replace(initial, submit);
    REQUIRE(initialTicket);

    for (std::size_t turn = 0; turn < 128 && !initialTicket->result(); ++turn) {
        auto credits = r::queueWork();
        REQUIRE(queue.progress(credits));
    }

    REQUIRE(initialTicket->result());
    REQUIRE(initialTicket->result()->status == q::mux::CommandStatus::APPLIED);
    t::RecoveryQueues queues;
    queues.history = std::move(queue);
    auto options = r::options();
    options.limits = {};
    auto preparation = r::preparation();
    auto configuration = td::RecoveryConfiguration::prepareSource(
        source.profile, queues, options, q::client::EndpointSecurity::CREDENTIAL_FREE_PLAIN, preparation);
    REQUIRE(configuration);
    configuration->source = &source;
    const auto retirement = td::admitRecoveryOwner(*configuration, sizeof(td::RecoveryCore), preparation.recovery,
                                                   source.profile.domains.input()->capacity);
    REQUIRE(retirement);
    SourcePrefixBackend backend;
    td::RecoveryCore owner(std::move(*configuration), backend, *retirement);
    std::vector<p::OutgoingRecord> adoptedBlueprint;
    REQUIRE(owner.adopt(std::move(adoptedBlueprint), std::move(queues)));
    const auto until = [&](auto ready) {
        constexpr std::size_t MAXIMUM_CORE_TURNS = 128;

        for (std::size_t turn = 0; turn < MAXIMUM_CORE_TURNS && !ready(); ++turn) {
            auto credits = r::turn();
            auto status = owner.poll(credits);
            INFO("prefix phase=", status ? int(status->phase) : -1,
                 " stage=", status ? status->first.stage : status.error().stage);
            REQUIRE(status);
        }

        REQUIRE(ready());
    };
    REQUIRE(owner.start());
    until([&] {
        return backend.physicalRefusals != 0;
    });
    auto &replay = source.replay[2];
    REQUIRE_FALSE(backend.attempts.empty());
    CHECK(backend.attempts.front().message == p::SubscriptionMessage::HISTORY_ADD);
    CHECK(backend.attempts.front().entries.size() == 2);
    CHECK(replay.applied == 0);
    CHECK(replay.count == initial.size());
    CHECK(backend.frames.empty());
    REQUIRE(replay.target.size == initial.size());

    for (std::size_t i = 0; i < initial.size(); ++i) {
        CHECK(replay.target.entries[i].key.symbol == initial[i].key.symbol);
        CHECK(replay.target.entries[i].historyBound == initial[i].historyBound);
    }

    backend.blockSubscriptions = false;
    until([&] {
        return replay.count == 0 && backend.frames.size() == 2;
    });
    std::vector<std::pair<std::u16string, std::optional<std::int64_t>>> added;

    for (const auto &frame : backend.frames) {
        CHECK(frame.message == p::SubscriptionMessage::HISTORY_ADD);
        added.insert(added.end(), frame.entries.begin(), frame.entries.end());
    }

    const std::vector<std::pair<std::u16string, std::optional<std::int64_t>>> expectedAdds{
        {u"A", -9}, {u"B", -7}, {u"C", 2}};
    CHECK(added == expectedAdds);
    CHECK(backend.frames.front().entries.size() == 2);
    const auto priorFrames = backend.frames.size();
    const auto priorAttempts = backend.attempts.size();
    const auto priorRefusals = backend.physicalRefusals;
    backend.blockSubscriptions = true;
    submit = {10000, 1000000, 1000000, 1000000};
    auto removal = handle.replace({}, submit);
    REQUIRE(removal);
    until([&] {
        return backend.physicalRefusals > priorRefusals;
    });
    REQUIRE(removal->result());
    REQUIRE(removal->result()->status == q::mux::CommandStatus::APPLIED);
    REQUIRE(backend.attempts.size() > priorAttempts);
    const auto &removeAttempt = backend.attempts[priorAttempts];
    CHECK(removeAttempt.message == p::SubscriptionMessage::HISTORY_REMOVE);
    REQUIRE(removeAttempt.entries.size() == initial.size());

    for (std::size_t i = 0; i < initial.size(); ++i) {
        CHECK(removeAttempt.entries[i].first == initial[i].key.symbol);
        CHECK_FALSE(removeAttempt.entries[i].second);
    }

    CHECK(replay.applied == 0);
    CHECK(replay.count == initial.size());
    CHECK(backend.frames.size() == priorFrames);
    REQUIRE(replay.previous.size == initial.size());

    for (std::size_t i = 0; i < initial.size(); ++i) {
        CHECK(replay.previous.entries[i].key.symbol == initial[i].key.symbol);
        CHECK(replay.previous.entries[i].historyBound == initial[i].historyBound);
    }

    backend.blockSubscriptions = false;
    until([&] {
        return replay.count == 0 && backend.frames.size() == priorFrames + 1;
    });
    const auto &removed = backend.frames.back();
    CHECK(removed.message == p::SubscriptionMessage::HISTORY_REMOVE);
    const std::vector<std::pair<std::u16string, std::optional<std::int64_t>>> expectedRemoves{
        {u"A", {}}, {u"B", {}}, {u"C", {}}};
    CHECK(removed.entries == expectedRemoves);
    // Its conservative estimate exceeds the body limit, but the actual legal singleton fits on the wire.
    const Request longRequest{{origin, u"123456789ABCDEF"}, -3};
    submit = {10000, 1000000, 1000000, 1000000};
    auto single = handle.replace(std::span(&longRequest, 1), submit);
    REQUIRE(single);
    until([&] {
        return replay.count == 0 && backend.frames.size() == priorFrames + 2;
    });
    REQUIRE(single->result());
    REQUIRE(single->result()->status == q::mux::CommandStatus::APPLIED);
    const auto &fallback = backend.frames.back();
    CHECK(fallback.message == p::SubscriptionMessage::HISTORY_ADD);
    REQUIRE(fallback.entries.size() == 1);
    CHECK(fallback.entries.front().first == longRequest.key.symbol);
    CHECK(fallback.entries.front().second == longRequest.historyBound);
    REQUIRE(owner.requestStop());
    until([&] {
        return owner.status().phase == t::RecoveryPhase::CLOSED;
    });
}

TEST_CASE("funded source replay partial prefix commit and refresh preserve admitted bounds and kind boundaries") {
    const auto schema = r::schema();
    const auto origin = schema.recordContext(0);
    using Request = c::SubscriptionRequest;
    const auto request = [&](std::u16string_view symbol, std::int64_t bound) {
        return Request{{origin, symbol}, bound};
    };
    const std::array first{request(u"A", -9), request(u"B", -7), request(u"C", 2), request(u"D", 3)};
    const std::array revised{request(u"C", 1), request(u"A", -12), request(u"E", 4)};
    const std::array final{request(u"C", 0), request(u"F", 5)};
    cd::RecordByteBudget bank(ample);
    td::SourceReplay replay;
    auto credits = work();
    REQUIRE(replay.refresh(first, 1, bank.state(), 0, credits));
    bool remove = true;
    auto prefix = replay.nextPrefix(48, remove, credits);
    REQUIRE(prefix.size() == 2);
    CHECK_FALSE(remove);
    CHECK(prefix[0].key.symbol == u"A");
    CHECK(prefix[1].key.symbol == u"B");
    replay.commit(1);
    CHECK(replay.applied == 1);
    CHECK(replay.count == first.size());
    CHECK(replay.count - replay.applied == 3);
    REQUIRE(replay.refresh(revised, 2, bank.state(), replay.bytes(), credits));
    prefix = replay.nextPrefix(48, remove, credits);
    REQUIRE(prefix.size() == 2);
    CHECK_FALSE(remove);
    CHECK(prefix[0].key.symbol == u"A");
    CHECK(prefix[0].historyBound == -12);
    CHECK(prefix[1].key.symbol == u"C");
    CHECK(prefix[1].historyBound == 1);
    replay.commit(prefix.size());
    prefix = replay.nextPrefix(48, remove, credits);
    REQUIRE(prefix.size() == 1);
    CHECK(prefix[0].key.symbol == u"E");
    replay.commit(prefix.size());
    REQUIRE(replay.count == 0);
    REQUIRE(replay.refresh(final, 3, bank.state(), replay.bytes(), credits));
    const std::array<std::u16string_view, 4> symbols{u"A", u"C", u"E", u"F"};
    const std::array<bool, 4> removals{true, false, true, false};

    for (std::size_t i = 0; i < symbols.size(); ++i) {
        prefix = replay.nextPrefix(48, remove, credits);
        REQUIRE(prefix.size() == 1);
        CHECK(prefix.front().key.symbol == symbols[i]);
        CHECK(remove == removals[i]);

        if (symbols[i] == u"C") {
            CHECK(prefix.front().historyBound == 0);
        }

        replay.commit(prefix.size());
    }

    CHECK(replay.count == 0);
}

namespace {
/** Delegate the actual funded protocol path while constraining only the normalization frontier. */
class SourcePrefixFailureBackend final : public td::RecoveryBackend {
    td::SourceRecoveryState *source_ = nullptr;
    cd::RecordByteReservation foreign_;
    std::optional<source_allocation_test::Fault> normalizationFault_;

    public:
    SourcePrefixBackend actual;               ///< Existing actual SourceSession composer/independent wire decoder.
    td::RecoveryCore *owner = nullptr;        ///< Borrowed until the fixture destroys Core before this adapter.
    bool constrainScratch = false;            ///< Leave just below the next multi-request normalization array.
    bool failNormalizationAllocation = false; ///< Arm the first actual request-array allocation after refresh.
    std::size_t outputBeforeAllocation = 0;   ///< Existing source debt before normalization acquires its loan.
    bool cutoffOnSuccess = false;    ///< Fence Core after actual output admission and before its replay commit.
    std::size_t scratchBytes = 0;    ///< Actual production array quote at the constrained frontier.
    std::size_t availableBytes = 0;  ///< Free OUTPUT left by the foreign reservation at that frontier.
    std::size_t firstRemoveSize = 0; ///< Actual stack-fallback input count observed by the backend.
    std::size_t appliedBefore = 0;   ///< Source frontier while the first fallback is still unpublished.
    SourcePrefixFrame emittedBefore{p::SubscriptionMessage::HISTORY_ADD, {}}; ///< Owned original emitted bounds.

    /** @copydoc td::RecoveryBackend::prepare */
    std::expected<void, t::RecoveryDiagnostic> prepare(td::RecoveryConfiguration &configuration,
                                                       p::SubscriptionWriter &&writer,
                                                       t::RecoveryTurnWork &work) override {
        return actual.prepare(configuration, std::move(writer), work);
    }

    /** @copydoc td::RecoveryBackend::prepareSource */
    std::expected<void, t::RecoveryDiagnostic> prepareSource(td::RecoveryConfiguration &configuration,
                                                             t::RecoveryTurnWork &work, void *argument,
                                                             bool (*tryEnter)(void *) noexcept,
                                                             Error &pressure) override {
        source_ = configuration.source;

        return actual.prepareSource(configuration, work, argument, tryEnter, pressure);
    }

    /** @copydoc td::RecoveryBackend::sourceReplayBytes */
    void sourceReplayBytes(std::size_t bytes) noexcept override {
        actual.sourceReplayBytes(bytes);

        if ((!constrainScratch && !failNormalizationAllocation) || foreign_.size() || !source_)
            return;

        const auto &replay = source_->replay[2];

        if (replay.count == 0 || replay.applied != 0 || replay.target.size != 0)
            return;

        if (failNormalizationAllocation) {
            outputBeforeAllocation = source_->profile.domains.output()->used.load();
            failNormalizationAllocation = false;
            normalizationFault_.emplace(0);

            return;
        }

        scratchBytes = cd::recordArrayBytes<c::SubscriptionRequest>(replay.count);
        availableBytes = scratchBytes - 1;
        const auto output = source_->profile.domains.output();
        const auto free = output->capacity - output->used.load();

        if (free > availableBytes) {
            foreign_ = cd::RecordByteReservation(output, free - availableBytes);
        }
    }

    /** @copydoc td::RecoveryBackend::start */
    std::expected<void, t::RecoveryDiagnostic> start() override {
        return actual.start();
    }

    /** @copydoc td::RecoveryBackend::poll */
    std::expected<t::TcpPollResult, t::RecoveryDiagnostic> poll(t::RecoveryTurnWork &work, bool decode) override {
        return actual.poll(work, decode);
    }

    /** @copydoc td::RecoveryBackend::protocol */
    std::expected<void, t::RecoveryDiagnostic> protocol(p::LiveProtocolView descriptor, p::LiveWork &work) override {
        return actual.protocol(descriptor, work);
    }

    /** @copydoc td::RecoveryBackend::describe */
    std::expected<void, t::RecoveryDiagnostic> describe(std::span<const std::int32_t> ids, p::LiveWork &work) override {
        return actual.describe(ids, work);
    }

    /** @copydoc td::RecoveryBackend::subscribe */
    std::expected<void, t::RecoveryDiagnostic> subscribe(p::SubscriptionMessage message,
                                                         std::span<const c::SubscriptionRequest> requests,
                                                         p::LiveWork &work) override {
        if (constrainScratch && foreign_.size() && message == p::SubscriptionMessage::HISTORY_REMOVE) {
            REQUIRE(firstRemoveSize == 0);
            firstRemoveSize = requests.size();
            appliedBefore = source_->replay[2].applied;
            const auto output = source_->profile.domains.output();
            CHECK(output->capacity - output->used.load() == availableBytes);

            for (std::size_t i = 0; i < source_->replay[2].previous.size; ++i) {
                const auto &entry = source_->replay[2].previous.entries[i];
                emittedBefore.entries.emplace_back(entry.key.symbol, entry.historyBound);
            }
        }

        auto admitted = actual.subscribe(message, requests, work);

        if (admitted && constrainScratch && foreign_.size()) {
            foreign_ = {};
            constrainScratch = false;
        }

        if (admitted && cutoffOnSuccess) {
            REQUIRE(owner);
            cutoffOnSuccess = false;
            owner->cutoff();
        }

        return admitted;
    }

    /** @copydoc td::RecoveryBackend::heartbeat */
    std::expected<void, t::RecoveryDiagnostic> heartbeat(p::LiveWork &work) override {
        return actual.heartbeat(work);
    }

    /** @copydoc td::RecoveryBackend::abort */
    void abort() noexcept override {
        actual.abort();
    }

    /** @copydoc td::RecoveryBackend::dispose */
    void dispose() noexcept override {
        foreign_ = {};
        actual.dispose();
    }

    /** @copydoc td::RecoveryBackend::facts */
    td::RecoveryAttemptFacts facts() const noexcept override {
        return actual.facts();
    }

    /** @copydoc td::RecoveryBackend::failure */
    td::RecoveryAttemptFailure failure() const noexcept override {
        return actual.failure();
    }

    /** @copydoc td::RecoveryBackend::wireTerminal */
    std::optional<t::TcpTerminal> wireTerminal() const noexcept override {
        return actual.wireTerminal();
    }

    /** @copydoc td::RecoveryBackend::nextWake */
    std::optional<td::RecoveryClock::time_point> nextWake() const noexcept override {
        return actual.nextWake();
    }
};

/** Size the real HISTORY metadata for every initial key before Core adopts its queue.
 * @param schema Exact source provenance shared with replay and the composer.
 * @param partitions One required metadata partition per initial exact key, including keys without DATA.
 * @return Empty real queue with the existing history fixture's remaining finite geometry.
 */
q::mux::MuxQueue sourcePrefixFailureHistoryQueue(const c::LocalSchema &schema, std::size_t partitions) {
    const q::mux::MuxLimits interests{16, 4, 32, 32, 128, 4096, 64, 4 * 1024 * 1024};
    const c::SubscriptionLimits desired{16, 32, 128, 4096, 64, 8192, 64};
    const q::mux::QueueLimits delivery{
        4, 128, 16, 4, 16, 256, 4 * 1024 * 1024, 64, 1024 * 1024, 32, 64, 8, 16 * 1024 * 1024};
    auto credits = r::queueWork();
    auto queue = q::mux::MuxQueue::createHistory(
        schema, interests,
        {partitions, h::HISTORY_POINTS, 128, h::HISTORY_CACHE_FRAMES, 4 * 1024 * 1024, h::HISTORY_VIEWS,
         h::HISTORY_PENDING_ITEMS, h::HISTORY_PENDING_FRAMES, 4 * 1024 * 1024, 32 * 1024 * 1024, desired},
        {false, 100, 10000}, delivery, credits);
    REQUIRE(queue);

    return std::move(*queue);
}

/** Stable source/adapter/Core lifetimes shared by the actual failure-path tests. */
struct SourcePrefixFailureFixture {
    Scenario input = scenario(ample, ample);
    td::SourceRecoveryState source{input.profile};
    std::vector<c::SubscriptionRequest> initial;
    std::shared_ptr<h::Recorder> recorder = std::make_shared<h::Recorder>();
    q::mux::MuxHandle handle;
    SourcePrefixFailureBackend backend;
    std::unique_ptr<td::RecoveryCore> owner;

    /** Prepare a real source with enough body bytes for every initial key in one prefix.
     * @param keys Number of static test symbols from A through H.
     */
    explicit SourcePrefixFailureFixture(std::size_t keys) {
        source.profile.outputFrameBytes = 512;
        constexpr std::array<std::u16string_view, 8> symbols{u"A", u"B", u"C", u"D", u"E", u"F", u"G", u"H"};
        REQUIRE(keys <= symbols.size());
        const auto &schema = source.profile.endpoint.schema();

        for (std::size_t i = 0; i < keys; ++i) {
            initial.push_back({{schema.recordContext(0), symbols[i]}, -9 + static_cast<std::int64_t>(i)});
        }

        auto queue = sourcePrefixFailureHistoryQueue(schema, keys);
        handle = h::open(queue, recorder);
        q::mux::QueueSubmitWork submit{10000, 1000000, 1000000, 1000000};
        auto ticket = handle.replace(initial, submit);
        REQUIRE(ticket);

        for (std::size_t turn = 0;
             turn < 128 && (!ticket->result() || handle.state() != q::mux::QueueClientState::ACTIVE); ++turn) {
            auto credits = r::queueWork();
            REQUIRE(queue.progress(credits));
            REQUIRE(handle.state() != q::mux::QueueClientState::CLOSING);
            REQUIRE_FALSE(handle.terminal());
        }

        REQUIRE(ticket->result());
        REQUIRE(ticket->result()->status == q::mux::CommandStatus::APPLIED);
        REQUIRE(handle.state() == q::mux::QueueClientState::ACTIVE);
        REQUIRE_FALSE(handle.terminal());
        t::RecoveryQueues queues;
        queues.history = std::move(queue);
        auto options = r::options();
        options.limits = {};
        auto credits = r::preparation();
        auto configuration = td::RecoveryConfiguration::prepareSource(
            source.profile, queues, options, q::client::EndpointSecurity::CREDENTIAL_FREE_PLAIN, credits);
        REQUIRE(configuration);
        configuration->source = &source;
        const auto retirement = td::admitRecoveryOwner(*configuration, sizeof(td::RecoveryCore), credits.recovery,
                                                       source.profile.domains.input()->capacity);
        REQUIRE(retirement);
        backend.actual.blockSubscriptions = false;
        owner = std::make_unique<td::RecoveryCore>(std::move(*configuration), backend, *retirement);
        backend.owner = owner.get();
        std::vector<p::OutgoingRecord> blueprint;
        REQUIRE(owner->adopt(std::move(blueprint), std::move(queues)));
        REQUIRE(owner->start());
        until([&] {
            return source.replay[2].count == 0 && backend.actual.frames.size() == 1;
        });
    }

    /** Pump real bounded production-Core turns under fresh explicit caller credits.
     * @tparam Ready Bounded synchronous observation type.
     * @param ready Required observed outcome.
     */
    template <class Ready> void until(Ready ready) {
        for (std::size_t turn = 0; turn < 128 && !ready(); ++turn) {
            auto credits = r::turn();
            const auto result = owner->poll(credits);
            REQUIRE(result);
        }

        REQUIRE(ready());
    }
};
} // namespace

TEST_CASE("funded HISTORY replay retires unavailable normalization scratch before a successful singleton") {
    if (!cd::qualifiedRecordControlBytes<int>())
        return;

    SourcePrefixFailureFixture fixture(8);
    fixture.backend.constrainScratch = true;
    q::mux::QueueSubmitWork submit{10000, 1000000, 1000000, 1000000};
    auto removal = fixture.handle.replace({}, submit);
    REQUIRE(removal);
    fixture.until([&] {
        return fixture.source.replay[2].count == 0 && fixture.backend.actual.frames.size() == 3;
    });
    REQUIRE(removal->result());
    CHECK(removal->result()->status == q::mux::CommandStatus::APPLIED);
    CHECK(fixture.backend.scratchBytes == cd::recordArrayBytes<c::SubscriptionRequest>(fixture.initial.size()));
    CHECK(fixture.backend.availableBytes + 1 == fixture.backend.scratchBytes);
    CHECK(fixture.backend.firstRemoveSize == 1);
    CHECK(fixture.backend.appliedBefore == 0);
    REQUIRE(fixture.backend.emittedBefore.entries.size() == fixture.initial.size());

    for (std::size_t i = 0; i < fixture.initial.size(); ++i) {
        CHECK(fixture.backend.emittedBefore.entries[i].first == fixture.initial[i].key.symbol);
        CHECK(fixture.backend.emittedBefore.entries[i].second == fixture.initial[i].historyBound);
    }

    const auto &single = fixture.backend.actual.frames[1];
    const auto &remaining = fixture.backend.actual.frames[2];
    CHECK(single.message == p::SubscriptionMessage::HISTORY_REMOVE);
    REQUIRE(single.entries.size() == 1);
    CHECK(single.entries.front().first == u"A");
    CHECK_FALSE(single.entries.front().second);
    CHECK(remaining.message == p::SubscriptionMessage::HISTORY_REMOVE);
    REQUIRE(remaining.entries.size() == fixture.initial.size() - 1);

    for (std::size_t i = 0; i < remaining.entries.size(); ++i) {
        CHECK(remaining.entries[i].first == fixture.initial[i + 1].key.symbol);
        CHECK_FALSE(remaining.entries[i].second);
    }

    REQUIRE(fixture.owner->requestStop());
    fixture.until([&] {
        return fixture.owner->status().phase == t::RecoveryPhase::CLOSED;
    });
}

TEST_CASE("funded replay cutoff after actual output admission leaves the emitted frontier unpublished") {
    if (!cd::qualifiedRecordControlBytes<int>())
        return;

    SourcePrefixFailureFixture fixture(3);
    fixture.backend.cutoffOnSuccess = true;
    q::mux::QueueSubmitWork submit{10000, 1000000, 1000000, 1000000};
    auto removal = fixture.handle.replace({}, submit);
    REQUIRE(removal);
    fixture.until([&] {
        return fixture.owner->status().phase == t::RecoveryPhase::CLOSED;
    });
    REQUIRE(fixture.backend.actual.frames.size() == 2);
    CHECK(fixture.backend.actual.frames.back().message == p::SubscriptionMessage::HISTORY_REMOVE);
    const auto &replay = fixture.source.replay[2];
    CHECK(replay.applied == 0);
    CHECK(replay.count == fixture.initial.size());
    REQUIRE(replay.previous.size == fixture.initial.size());

    for (std::size_t i = 0; i < fixture.initial.size(); ++i) {
        CHECK(replay.previous.entries[i].historyBound == fixture.initial[i].historyBound);
    }
}

TEST_CASE("funded replay prefix work and refresh allocation failures preserve a partially admitted frontier") {
    const auto schema = r::schema();
    const auto context = schema.recordContext(0);
    using Request = c::SubscriptionRequest;
    const std::array first{Request{{context, u"A"}, -9}, Request{{context, u"B"}, -7}, Request{{context, u"C"}, 2}};
    const std::array revised{Request{{context, u"A"}, -12}, Request{{context, u"D"}, 3}};
    cd::RecordByteBudget output(ample);
    td::SourceReplay replay;
    auto credits = work();
    REQUIRE(replay.refresh(first, 1, output.state(), 0, credits));
    bool remove = true;
    auto prefix = replay.nextPrefix(48, remove, credits);
    REQUIRE(prefix.size() == 2);
    replay.commit(1);
    const auto beforeBytes = output.usedBytes();
    const auto beforeBacking = replay.bytes();
    const auto *beforeTarget = replay.target.entries.get();
    const auto unchanged = [&] {
        CHECK(replay.revision == 1);
        CHECK(replay.applied == 1);
        CHECK(replay.count == first.size());
        CHECK(replay.bytes() == beforeBacking);
        CHECK(output.usedBytes() == beforeBytes);
        CHECK(replay.target.entries.get() == beforeTarget);
        CHECK(replay.target.entries[1].key.symbol == u"B");
        CHECK(replay.target.entries[1].historyBound == -7);
    };
    auto exhausted = work();
    exhausted.visits = 0;
    bool workRefused = false;

    try {
        static_cast<void>(replay.nextPrefix(48, remove, exhausted));
    } catch (const td::RecoveryActionRefusal &failure) {
        workRefused = true;
        CHECK(failure.diagnostic.error == t::RecoveryError::WORK_LIMIT);
    }

    REQUIRE(workRefused);
    unchanged();
    credits = work();
    prefix = replay.nextPrefix(48, remove, credits);
    REQUIRE(prefix.size() == 2);
    CHECK(prefix.front().key.symbol == u"B");
    bool allocationRefused = false;
    credits = work();

    try {
        source_allocation_test::Fault fail(0);
        static_cast<void>(replay.refresh(revised, 2, output.state(), replay.bytes(), credits));
    } catch (const std::bad_alloc &) {
        allocationRefused = true;
    }

    REQUIRE(allocationRefused);
    unchanged();
    credits = work();
    REQUIRE(replay.refresh(revised, 2, output.state(), replay.bytes(), credits));
    prefix = replay.nextPrefix(48, remove, credits);
    REQUIRE(prefix.size() == 2);
    CHECK_FALSE(remove);
    CHECK(prefix[0].key.symbol == u"A");
    CHECK(prefix[0].historyBound == -12);
    CHECK(prefix[1].key.symbol == u"D");
    replay.commit(prefix.size());
    CHECK(replay.count == 0);
}

TEST_CASE("funded HISTORY normalization allocation failure refunds its loan without committing source banks") {
    if (!cd::qualifiedRecordControlBytes<int>())
        return;

    SourcePrefixFailureFixture fixture(8);
    fixture.backend.failNormalizationAllocation = true;
    q::mux::QueueSubmitWork submit{10000, 1000000, 1000000, 1000000};
    auto removal = fixture.handle.replace({}, submit);
    REQUIRE(removal);
    fixture.until([&] {
        return fixture.owner->status().first.error == t::RecoveryError::ALLOCATION_FAILURE;
    });
    REQUIRE(removal->result());
    CHECK(removal->result()->status == q::mux::CommandStatus::APPLIED);
    CHECK(fixture.owner->status().first.stage == "recovery-action-allocation");
    CHECK(fixture.backend.actual.frames.size() == 1);
    CHECK(fixture.backend.actual.attempts.size() == 1);
    CHECK(fixture.source.profile.domains.output()->used.load() == fixture.backend.outputBeforeAllocation);
    const auto &replay = fixture.source.replay[2];
    CHECK(replay.applied == 0);
    CHECK(replay.count == fixture.initial.size());
    REQUIRE(replay.previous.size == fixture.initial.size());

    for (std::size_t i = 0; i < fixture.initial.size(); ++i) {
        CHECK(replay.previous.entries[i].key.symbol == fixture.initial[i].key.symbol);
        CHECK(replay.previous.entries[i].historyBound == fixture.initial[i].historyBound);
    }

    REQUIRE(fixture.owner->requestStop());
    fixture.until([&] {
        return fixture.owner->status().phase == t::RecoveryPhase::CLOSED;
    });
}
