// Copyright (c) 2026 ttldtor.
// SPDX-License-Identifier: BSL-1.0
#include "../../src/core/delivery_statistics.hpp"
#include "../../src/core/funded_schema_copy.hpp"
#include "../../src/mux/queue_retained_owner.hpp"
#include "../../src/mux/queue_schedule.hpp"
#include "../../src/protocol/local_event_owner.hpp"
#include "../../src/protocol/shared_record_access.hpp"
#include "../../src/protocol/source_session.hpp"
#include "mux_retained_escrow_fixture.hpp"
#include <map>
#ifdef ORG_TTLDTOR_QDCXX_MUX_QUEUE_HAS_FEED
#    include "../../src/api/callback_execution.hpp"
#    include "../../src/api/receiving_byte_catalog.hpp"
#endif
#include <array>
#include <chrono>
#include <doctest/doctest.h>
#include <thread>

namespace test = org::ttldtor::qdcxx::test;
namespace m = org::ttldtor::qdcxx::mux;
namespace c = org::ttldtor::qdcxx::core;
namespace protocol = org::ttldtor::qdcxx::protocol;

namespace org::ttldtor::qdcxx::test {
void EscrowFixture::until(const std::function<bool()> &ready) const {
    for (std::size_t i = 0; i < 20000; ++i) {
        if (ready())
            return;

        auto work = turn();
        REQUIRE(queue.progress(work));
    }

    FAIL("retention fixture did not reach the expected queue state");
}

void withEscrowFixture(bool compact, const std::shared_ptr<mux::detail::PublisherStreamConsumer> &consumer,
                       const std::function<void(const EscrowFixture &)> &run, bool shared) {
    withEscrowSource(
        [&](EscrowSource &source) {
            auto limits = source.limits;
            limits.batchRecordBytes = limits.recordBytes;
            auto work = source.turn();
            auto handle =
                compact ? mux::detail::QueueScheduleAccess::openPublisherStream(source.queue, limits, consumer, work)
                        : source.queue.open(limits, consumer, work);
            REQUIRE(handle);
            EscrowFixture graph{source.queue,
                                *handle,
                                source.turn,
                                [&] {
                                    source.submit(source.context);
                                },
                                source.fault,
                                source.allowance,
                                source.requests,
                                source.deleting,
                                source.schema};
            const std::array desired{core::SubscriptionRequest{
                {source.schema.recordContext(0), u"ALPHA"}, {}, core::ALL_DELIVERY_PROJECTIONS}};
            auto submission = source.submitTurn();
            auto ticket = handle->replace(desired, submission);
            REQUIRE(ticket);
            graph.until([&] {
                return ticket->result().has_value() && handle->state() == mux::QueueClientState::ACTIVE;
            });
            run(graph);
        },
        shared);
}
} // namespace org::ttldtor::qdcxx::test

TEST_CASE("retained escrow shares physical STREAM owners and rolls back every prospective allocation") {
    bool compact = false;
    bool concurrentRelease = false;
    SUBCASE("generic views on a shared run") {
    }
    SUBCASE("compact range facades") {
        compact = true;
    }
    SUBCASE("last application release overlaps the next native offer") {
        concurrentRelease = true;
    }

    struct Prepare final : m::detail::QueuePreOffer {
        m::detail::QueueRetention funding;
        bool current = false;
        bool acceptWhole = false;
        std::size_t remainingBytes = 0;
        std::size_t rebuildBytes = 0;
        std::size_t attempts = 0;
        std::size_t commits = 0;
        std::size_t visible = 0;

        const m::detail::QueueRetention *retention() const noexcept override {
            return &funding;
        }

        std::expected<bool, m::QueueFailure> prepare(const m::detail::QueuePreOfferSelection &,
                                                     m::QueueWork &) override {
            return true;
        }

        std::expected<std::size_t, m::QueueFailure> preparePrefix(const m::detail::QueuePreOfferSelection &s,
                                                                  m::QueueWork &work) override {
            remainingBytes = work.bytes;
            rebuildBytes = s.resealWork(1)->bytes;
            ++attempts;
            visible = s.records().size();

            if (s.rangeCount()) {
                for (std::size_t i = 0; i < s.rangeCount(); ++i)
                    visible += s.range(i).rows.size();
            }

            if (visible != s.size())
                return std::unexpected(m::QueueFailure{m::QueueError::INVALID_STATE, {}});

            return acceptWhole ? s.size() : 1;
        }

        void commit(m::detail::QueuePreOfferCommit &token) noexcept override {
            if (current && token.consume())
                ++commits;
        }

        void abort() noexcept override {
        }
    };

    struct Hold final : m::detail::PublisherStreamConsumer {
        using PublisherStreamConsumer::PublisherStreamConsumer;
        std::array<m::OwnedMuxBatch, 2> views;
        std::array<m::detail::PublisherStreamBatch, 2> ranges;
        std::size_t calls = 0, requests = 0;
        const test::EscrowFixture *fixture = nullptr;

        m::BatchAction finish() {
            requests = fixture->requests;
            fixture->fault = false;
            deliveryStatistics()->update([](auto &s) {
                s.inFlightEvents -= 5;
                s.deliveredEvents.add(5);
            });
            ++calls;

            return m::BatchAction::CONTINUE;
        }

        m::BatchAction onBatch(const m::BorrowedMuxBatch &b) override {
            views.at(calls) = b.retain();
            auto again = b.retain();
            auto copy = again;

            return finish();
        }

        m::BatchAction onStreamRanges(m::detail::PublisherStreamBatch b) override {
            ranges.at(calls) = b;

            return finish();
        }
    };

    auto stats = std::make_shared<c::detail::DeliveryStatisticsState>();
    auto consumer = std::make_shared<Hold>(stats);
    test::withEscrowFixture(compact, consumer, [&](const test::EscrowFixture &f) {
        consumer->fixture = &f;
        auto work = f.turn();
        auto prep = std::make_shared<Prepare>();
        constexpr std::size_t budget = 1U << 22;
        prep->funding = {c::detail::RecordByteBudget(budget).state(), std::make_shared<m::detail::RetainedRegistry>(),
                         c::detail::RecordByteBudget(budget).state()};
        prep->funding.registry->child = prep->funding.child;
        REQUIRE(m::detail::QueueScheduleAccess::setPreOffer(f.queue, f.handle, prep));
        f.submitPair();
        f.until([&] {
            return prep->attempts > 0;
        });
        REQUIRE(prep->visible == 2);
        REQUIRE(prep->commits == 0);
        REQUIRE(prep->funding.child->used.load() == 0);
        REQUIRE(prep->funding.scratch->used.load() == 0);
        REQUIRE(prep->funding.registry->active.load().expired());

        // A whole selection needs no second composition. Give the graph enough work to price it, but
        // insufficient work to choose a one-row fallback and rebuild that prefix.
        const auto consumed = f.turn().bytes - prep->remainingBytes;
        const auto allowance = consumed + prep->rebuildBytes / 4;
        const auto before = prep->attempts;
        prep->acceptWhole = true;

        for (std::size_t step = 0; step < 256 && prep->attempts == before; ++step) {
            work = f.turn();
            work.bytes = allowance;
            auto result = f.queue.progress(work);
            REQUIRE((result || result.error().error == m::QueueError::WORK_LIMIT));
        }

        REQUIRE(prep->attempts > before);
        CHECK(prep->visible == 2);
        CHECK(prep->remainingBytes < prep->rebuildBytes);
        CHECK(prep->funding.child->used.load() == 0);
        CHECK(f.queue.resources(f.handle)->queuedRecords == 2);
        prep->acceptWhole = false;
        prep->current = true;
        std::size_t ordinal = 0;

        for (; ordinal < 128 && !consumer->calls; ++ordinal) {
            bool failed = false;
            f.requests = 0;
            f.allowance = ordinal;

            for (std::size_t step = 0; step < 256 && !failed && !consumer->calls; ++step) {
                work = f.turn();
                f.fault = true;
                const auto result = f.queue.progress(work);
                f.fault = false;
                failed = !result && result.error().error == m::QueueError::ALLOCATION_FAILURE;
                REQUIRE((result || failed));
            }

            if (failed) {
                REQUIRE(f.requests == ordinal + 1);
                CHECK(prep->funding.child->used.load() == 0);
                CHECK(prep->funding.scratch->used.load() == 0);
                CHECK(f.queue.resources(f.handle)->queuedRecords == 2);
                CHECK(stats->snapshot().inFlightEvents == 0);
                CHECK(stats->snapshot().pendingEvents == 10);
                CHECK(prep->commits == 0);
                CHECK(consumer->calls == 0);
            }
        }

        REQUIRE(consumer->calls == 1);
        REQUIRE(consumer->requests == ordinal - 1);
        const auto first = prep->funding.child->used.load();
        REQUIRE(first > 0);

        if (concurrentRelease) {
            {
                auto index = prep->funding.registry->active.load().lock();
                REQUIRE(index);
                const auto holder = index->slots->owner.load().lock();
                REQUIRE(holder);
                f.deleting.pointer = holder->entries.storage;
            }
            f.deleting.entered = false;
            f.deleting.resume = false;
            std::jthread releasing([last = std::move(consumer->views[0])]() mutable {
                last = {};
            });
            struct Resume {
                const test::EscrowDeleteGate &gate;
                ~Resume() {
                    gate.resume = true;
                    gate.pointer = nullptr;
                }
            } resume{f.deleting};
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);

            while (!f.deleting.entered.load() && std::chrono::steady_clock::now() < deadline)
                std::this_thread::yield();

            REQUIRE(f.deleting.entered.load());
            f.until([&] {
                return m::detail::QueueScheduleAccess::retentionRefusal(f.handle) ==
                       m::detail::RetentionRefusal::OCCUPIED;
            });
            CHECK(consumer->calls == 1);
            CHECK(f.queue.resources(f.handle)->queuedRecords == 1);
            CHECK(stats->snapshot().inFlightEvents == 0);
            f.deleting.resume = true;
            releasing.join();
            f.deleting.pointer = nullptr;
            CHECK(prep->funding.child->used.load() == 0);
            f.until([&] {
                return consumer->calls == 2;
            });
            consumer->views[1] = {};
            CHECK(prep->funding.child->used.load() == 0);

            return;
        }

        f.until([&] {
            return consumer->calls == 2;
        });
        const auto both = prep->funding.child->used.load();
        CHECK(both > first);
        CHECK(both < 2 * first);
        {
            auto index = prep->funding.registry->active.load().lock();
            REQUIRE(index);
            const auto latest = index->slots->owner.load().lock();
            const auto earlier = index->slots->next->owner.load().lock();
            REQUIRE(latest);
            REQUIRE(earlier);
            const auto a = latest->entries.view();
            const auto b = earlier->entries.view();
            REQUIRE(a.size() == b.size());
            REQUIRE(a.size() >= 4);

            for (std::size_t i = 0; i < a.size(); ++i) {
                CHECK(a[i].key == b[i].key);
                CHECK(a[i].part == b[i].part);
            }

            CHECK(both - first == latest->graph.size() + latest->entries.backing.size() +
                                      m::detail::retainedControl<m::detail::RetainedSlot>() +
                                      m::detail::retainedControl<m::detail::RetainedBatchOwner>());
        }
        std::weak_ptr<m::detail::RetainedBatchOwner> weak;
        {
            auto index = prep->funding.registry->active.load().lock();
            REQUIRE(index);
            weak = index->slots->owner.load();
        }
        const auto valueBefore = compact ? consumer->ranges[0].range(0).rows.front().payload->fields()[2].raw
                                         : consumer->views[0].records().front().typedValues[2].raw;
        CHECK(valueBefore == 10);
        consumer->ranges[0] = {};
        consumer->views[0] = {};
        const auto valueAfter = compact ? consumer->ranges[1].range(0).rows.front().payload->fields()[2].raw
                                        : consumer->views[1].records().front().typedValues[2].raw;
        CHECK(valueAfter == 20);
        consumer->ranges[1] = {};
        consumer->views[1] = {};
        CHECK(weak.expired());
        CHECK(prep->funding.child->used.load() == m::detail::retainedControl<m::detail::RetainedBatchOwner>());
        weak.reset();
        CHECK(prep->funding.child->used.load() == 0);
        CHECK(prep->funding.scratch->used.load() == 0);
        CHECK(stats->snapshot().deliveredEvents.value == 10);
        MESSAGE("retained first=", first, ", combined=", both, ", allocation ordinals=", ordinal - 1);
    });
}

TEST_CASE("concurrent native registrations charge a common source backing once per retained child") {
    bool independent = false;
    SUBCASE("native registrations share one retained generation") {
    }
    SUBCASE("separate retained generations pay their complete backing") {
        independent = true;
    }

    struct Consumer final : m::MuxConsumer {
        m::OwnedMuxBatch batch;

        m::BatchAction onBatch(const m::BorrowedMuxBatch &view) override {
            batch = view.retain();

            return m::BatchAction::CONTINUE;
        }
    };

    struct Prep final : m::detail::QueuePreOffer {
        m::detail::QueueRetention funding;

        Prep(std::size_t budget, const c::detail::RecordByteBudget &callback,
             const c::detail::RecordByteBudget &retained) {
#ifdef ORG_TTLDTOR_QDCXX_MUX_QUEUE_HAS_FEED
            namespace api = org::ttldtor::qdcxx::api;
            api::ReceivingConsumerBytes limits{};
            limits.callbackBytes = budget;
            limits.retainedBytes = budget;
            const auto grant = api::detail::grantReceiverGeneration(callback.state(), retained.state(), limits, true);
            funding = {grant.retained, grant.retentionRegistry, grant.callback};
#else
            funding.child = c::detail::RecordByteBudget(budget).state();
            funding.scratch = c::detail::RecordByteBudget(budget).state();
            funding.registry = std::make_shared<m::detail::RetainedRegistry>();
            funding.registry->child = funding.child;
#endif
        }

        const m::detail::QueueRetention *retention() const noexcept override {
            return &funding;
        }

        std::expected<bool, m::QueueFailure> prepare(const m::detail::QueuePreOfferSelection &,
                                                     m::QueueWork &) override {
            return true;
        }

        void commit(m::detail::QueuePreOfferCommit &token) noexcept override {
            (void)token.consume();
        }

        void abort() noexcept override {
        }
    };

    auto a = std::make_shared<Consumer>();
    auto b = std::make_shared<Consumer>();
    constexpr std::size_t room = 1U << 22;
    c::detail::RecordByteBudget callbacks(4 * room), retained(4 * room);
    auto first = std::make_shared<Prep>(room, callbacks, retained);
    auto second = independent ? std::make_shared<Prep>(room, callbacks, retained) : first;
    test::withEscrowSource([&](test::EscrowSource &s) {
        const auto attach = [&](const auto &consumer, const auto &adapter) {
            auto work = s.turn();
            auto limits = s.limits;
            limits.batchRecordBytes = limits.recordBytes;
            auto result = m::detail::QueueScheduleAccess::openPrepared(s.queue, limits, consumer, adapter, work);
            REQUIRE(result);
            const std::array desired{
                c::SubscriptionRequest{{s.schema.recordContext(0), u"ALPHA"}, {}, c::ALL_DELIVERY_PROJECTIONS}};
            auto submit = s.submitTurn();
            auto ticket = result->replace(desired, submit);
            REQUIRE(ticket);

            for (std::size_t step = 0;
                 step < 2048 && (!ticket->result() || result->state() != m::QueueClientState::ACTIVE); ++step) {
                work = s.turn();
                REQUIRE(s.queue.progress(work));
            }

            REQUIRE(ticket->result());
            REQUIRE(ticket->result()->status == m::CommandStatus::APPLIED);
            REQUIRE(result->state() == m::QueueClientState::ACTIVE);

            return std::move(*result);
        };
        auto ah = attach(a, first);
        auto bh = attach(b, second);
        s.submit(s.context);

        for (std::size_t step = 0; step < 2048 && (a->batch.records().empty() || b->batch.records().empty()); ++step) {
            auto work = s.turn();
            REQUIRE(s.queue.progress(work));
        }

        REQUIRE(a->batch.records().size() == 2);
        REQUIRE(b->batch.records().size() == 2);
    });
    auto ia = first->funding.registry->active.load().lock();
    auto ib = second->funding.registry->active.load().lock();
    REQUIRE(ia);
    REQUIRE(ib);
    CHECK((ia == ib) == !independent);
    auto ha = ia->slots->owner.load().lock();
    auto hb = (independent ? ib->slots : ib->slots->next)->owner.load().lock();
    REQUIRE(ha);
    REQUIRE(hb);
    std::size_t sharedBatches = 0;

    for (const auto &entry : ha->entries.view()) {
        if (entry.key.kind != m::detail::RetainedKind::BATCH)
            continue;

        for (const auto &other : hb->entries.view()) {
            if (other.key != entry.key)
                continue;

            ++sharedBatches;
            CHECK((entry.part == other.part) == !independent);
        }
    }

    REQUIRE(sharedBatches > 0);
    ia.reset();
    ib.reset();
    ha.reset();
    hb.reset();
    std::weak_ptr firstChild(first->funding.child), secondChild(second->funding.child);
    const auto previousParent = retained.usedBytes();
    first.reset();
    second.reset();
    CHECK(callbacks.usedBytes() == 0);
#ifdef ORG_TTLDTOR_QDCXX_MUX_QUEUE_HAS_FEED
    CHECK(retained.usedBytes() > 0);
#endif
    a->batch = {};
    CHECK_FALSE(secondChild.expired());
    CHECK(b->batch.records().front().symbol == u"ALPHA");
    std::thread finalThread([owned = std::move(b->batch)]() mutable {
        owned = {};
    });
    finalThread.join();
    CHECK(firstChild.expired());
    CHECK(secondChild.expired());
#ifdef ORG_TTLDTOR_QDCXX_MUX_QUEUE_HAS_FEED
    CHECK(retained.usedBytes() == previousParent - room * (independent ? 2 : 1));
#endif
    firstChild.reset();
    secondChild.reset();
    CHECK(retained.usedBytes() == 0);
}

TEST_CASE("retained capacity clips compact ranges before external preparation") {
    struct Consumer final : m::detail::PublisherStreamConsumer {
        m::detail::PublisherStreamBatch held;

        m::BatchAction onStreamRanges(m::detail::PublisherStreamBatch value) override {
            held = std::move(value);

            return m::BatchAction::PAUSE;
        }

        m::BatchAction onBatch(const m::BorrowedMuxBatch &) override {
            FAIL("expected the shared compact representation");

            return m::BatchAction::PAUSE;
        }
    };

    struct Prep final : m::detail::QueuePreOffer {
        m::detail::QueueRetention funding;
        bool ready = false, selectFirst = false;
        std::size_t visible = 0, ranges = 0, last = 0;

        const m::detail::QueueRetention *retention() const noexcept override {
            return &funding;
        }

        std::expected<bool, m::QueueFailure> prepare(const m::detail::QueuePreOfferSelection &,
                                                     m::QueueWork &) override {
            return true;
        }

        std::expected<std::size_t, m::QueueFailure> preparePrefix(const m::detail::QueuePreOfferSelection &s,
                                                                  m::QueueWork &) override {
            if (!ready)
                return 0;

            visible = s.size();
            ranges = s.rangeCount();
            last = s.range(ranges - 1).rows.size();

            return selectFirst ? 2 : visible;
        }

        void commit(m::detail::QueuePreOfferCommit &token) noexcept override {
            (void)token.consume();
        }

        void abort() noexcept override {
        }
    };

    constexpr std::size_t roomy = 1U << 22;
    auto price = [&](std::size_t capacity, bool externalCut) {
        auto consumer = std::make_shared<Consumer>();
        auto prep = std::make_shared<Prep>();
        prep->funding = {c::detail::RecordByteBudget(capacity).state(), std::make_shared<m::detail::RetainedRegistry>(),
                         c::detail::RecordByteBudget(roomy).state()};
        prep->funding.registry->child = prep->funding.child;
        prep->selectFirst = externalCut;
        test::withEscrowFixture(true, consumer, [&](const test::EscrowFixture &f) {
            REQUIRE(m::detail::QueueScheduleAccess::setPreOffer(f.queue, f.handle, prep));
            f.submitPair();
            f.submitPair();
            f.until([&] {
                return f.queue.resources(f.handle)->queuedRecords == 4;
            });
            prep->ready = true;
            f.until([&] {
                return consumer->held.size() != 0;
            });
            CHECK(consumer->held.size() == 2);
            CHECK(consumer->held.range(0).rows.size() == 2);
            CHECK(prep->visible == (externalCut ? 4 : 2));
            CHECK(prep->ranges == (externalCut ? 2 : 1));
            CHECK(prep->last == 2);
            CHECK(f.queue.resources(f.handle)->queuedRecords == 2);
        });
        auto used = prep->funding.child->used.load();
        CHECK(consumer->held.range(0).rows.front().payload->fields()[2].raw == 10);
        consumer->held = {};
        CHECK(prep->funding.child->used.load() == 0);

        return used;
    };
    const auto first = price(roomy, true);
    REQUIRE(first > 0);
    CHECK(price(first, false) == first);
}

TEST_CASE("retained full-only turn retries both rows after foreign occupancy") {
    bool scratch = false;
    SUBCASE("retained child") {
    }
    SUBCASE("callback scratch") {
        scratch = true;
    }

    struct Consumer final : m::detail::PublisherStreamConsumer {
        using PublisherStreamConsumer::PublisherStreamConsumer;
        std::size_t calls = 0, rows = 0;

        m::BatchAction onBatch(const m::BorrowedMuxBatch &batch) override {
            ++calls;
            rows += batch.records().size();
            deliveryStatistics()->update([](auto &s) {
                s.inFlightEvents -= 10;
                s.deliveredEvents.add(10);
            });

            return m::BatchAction::CONTINUE;
        }

        m::BatchAction onStreamRanges(m::detail::PublisherStreamBatch) override {
            FAIL("expected ordinary native records");

            return m::BatchAction::PAUSE;
        }
    };

    struct Prep final : m::detail::QueuePreOffer {
        m::detail::QueueRetention funding;
        std::size_t attempts = 0, commits = 0, capacity = 0, scratchBytes = 0, allowance = 0;
        bool ready = false;

        const m::detail::QueueRetention *retention() const noexcept override {
            return &funding;
        }

        std::expected<bool, m::QueueFailure> prepare(const m::detail::QueuePreOfferSelection &selection,
                                                     m::QueueWork &work) override {
            REQUIRE(selection.size() == 2);
            REQUIRE(selection.resealWork(1));
            ++attempts;

            if (!ready) {
                capacity = funding.child->used.load();
                scratchBytes = funding.scratch->used.load();
                allowance -= work.bytes;
                allowance += selection.resealWork(1)->bytes / 4;
            } else {
                CHECK(work.bytes < selection.resealWork(1)->bytes);
            }

            return ready;
        }

        void commit(m::detail::QueuePreOfferCommit &token) noexcept override {
            if (token.consume())
                ++commits;
        }

        void abort() noexcept override {
        }
    };

    constexpr std::size_t budget = 1U << 22;
    auto stats = std::make_shared<c::detail::DeliveryStatisticsState>();
    auto consumer = std::make_shared<Consumer>(stats);
    auto prep = std::make_shared<Prep>();
    prep->funding = {c::detail::RecordByteBudget(budget).state(), std::make_shared<m::detail::RetainedRegistry>(),
                     c::detail::RecordByteBudget(budget).state()};
    prep->funding.registry->child = prep->funding.child;
    test::withEscrowFixture(
        false, consumer,
        [&](const test::EscrowFixture &f) {
            REQUIRE(m::detail::QueueScheduleAccess::setPreOffer(f.queue, f.handle, prep));
            prep->allowance = f.turn().bytes;
            f.submitPair();
            f.until([&] {
                return prep->attempts == 1;
            });
            REQUIRE(f.queue.resources(f.handle)->queuedRecords == 2);
            REQUIRE(prep->capacity > 1);
            REQUIRE(prep->scratchBytes > 1);
            prep->ready = true;
            const auto step = [&] {
                auto work = f.turn();
                work.bytes = prep->allowance;

                return f.queue.progress(work);
            };
            auto &child = scratch ? prep->funding.scratch : prep->funding.child;
            const auto exact = scratch ? prep->scratchBytes : prep->capacity;
            const auto expected =
                scratch ? m::detail::RetentionRefusal::SCRATCH_OCCUPIED : m::detail::RetentionRefusal::OCCUPIED;
            {
                REQUIRE(child->used.load() == 0);
                c::detail::RecordByteReservation foreign(child, budget - exact + 1);

                for (std::size_t i = 0;
                     i < 256 && m::detail::QueueScheduleAccess::retentionRefusal(f.handle) != expected; ++i) {
                    const auto result = step();
                    INFO("WORK_LIMIT=", !result && result.error().error == m::QueueError::WORK_LIMIT);
                    REQUIRE(result);
                }

                CHECK(m::detail::QueueScheduleAccess::retentionRefusal(f.handle) == expected);
                CHECK_FALSE(f.handle.terminal());
                CHECK(f.queue.resources(f.handle)->queuedRecords == 2);
                CHECK(stats->snapshot().pendingEvents == 10);
                CHECK(stats->snapshot().inFlightEvents == 0);
                CHECK(prep->attempts == 1);
                CHECK(prep->commits == 0);
                CHECK(consumer->calls == 0);
                CHECK(child->used.load() == foreign.size());
            }

            for (std::size_t i = 0; i < 256 && !consumer->calls; ++i)
                REQUIRE(step());

            CHECK(consumer->calls == 1);
            CHECK(consumer->rows == 2);
            CHECK(prep->commits == 1);
            CHECK(f.queue.resources(f.handle)->queuedRecords == 0);
            CHECK(stats->snapshot().inFlightEvents == 0);
            CHECK(stats->snapshot().deliveredEvents.value == 10);
            CHECK(m::detail::QueueScheduleAccess::retentionRefusal(f.handle) == m::detail::RetentionRefusal::NONE);
        },
        false);
}

namespace {
using GraphKey = m::detail::RetainedKey;
using GraphKind = m::detail::RetainedKind;
constexpr std::size_t GRAPH_ROOM = 1U << 22;

struct SourceProof {
    std::map<GraphKey, std::size_t> explicitParts;
    std::array<std::weak_ptr<const void>, 2> owners;
    std::array<std::shared_ptr<c::detail::RecordByteState>, 2> inputs;
    std::weak_ptr<const void> identity;
    std::size_t sharedBytes = 0;
    bool receive = false;

    void key(GraphKind kind, const void *address, std::size_t bytes) {
        REQUIRE(address);
        REQUIRE(bytes > 0);
        const auto [i, inserted] = explicitParts.emplace(GraphKey{kind, address}, bytes);

        if (!inserted)
            REQUIRE(i->second == bytes);
    }
};

void submitGraphEvent(const test::EscrowFixture &f, protocol::LiveEvent event) {
    for (std::size_t i = 0; i < 2048; ++i) {
        auto work = f.turn();
        auto result = f.queue.admit(std::move(event), work);

        if (result)
            return;

        REQUIRE(result.error().error == m::QueueError::BUSY);
        REQUIRE(f.queue.progressWithoutCallbacks(work));
    }

    FAIL("source graph admission did not finish");
}

void submitSharedRows(const test::EscrowFixture &f, std::span<const protocol::detail::LocalStreamRow> rows) {
    auto work = test::escrowLiveWork();
    auto source = protocol::detail::LocalEventOwner::create(test::escrowLiveLimits(), work);
    REQUIRE(source);
    auto event = source->stream(rows, work, true);
    REQUIRE(event);
    REQUIRE(event->records().size() == rows.size());

    for (std::size_t i = 0; i < rows.size(); ++i)
        CHECK(protocol::detail::SharedRecordAccess::retain(*event, event->records()[i]) == rows[i].shared);

    submitGraphEvent(f, std::move(*event));
}

void submitBoundRows(const test::EscrowFixture &f, SourceProof &proof) {
    namespace d = c::detail;
    d::RecordByteBudget physical(GRAPH_ROOM);
    proof.inputs[0] = physical.state();
    proof.sharedBytes = d::FundedSchemaFactory::identityBytes(f.schema);
    proof.identity = d::FundedSchemaFactory::weakIdentity(f.schema);
    proof.key(GraphKind::FIXED_SOURCE, d::FundedSchemaFactory::identityKey(f.schema), proof.sharedBytes);
    proof.key(GraphKind::FIXED_SOURCE, physical.state().get(), *d::qualifiedRecordControlBytes<d::RecordByteState>());
    std::array<protocol::detail::LocalStreamRow, 2> rows;

    for (std::size_t i = 0; i < rows.size(); ++i) {
        const std::array fields{
            c::FieldValueView{c::SerialFieldType::COMPACT_INT, 0, {}, {}},
            c::FieldValueView{c::SerialFieldType::COMPACT_INT, 1, {}, {}},
            c::FieldValueView{c::SerialFieldType::COMPACT_INT, static_cast<std::int64_t>(10 + i), {}, {}}};
        const std::array input{d::RecordBlockInput{f.schema.recordContext(0), u"ALPHA", fields, {}}};
        auto binding = d::RecordBlockBinding::create(c::LocalSchema(f.schema), {32, i + 1}, physical);
        REQUIRE(binding);
        proof.owners[i] = *binding;
        proof.key(GraphKind::CATALOG, binding->get(), (*binding)->retainedCapacityBytes() - proof.sharedBytes);
        auto batch = d::SharedRecordBlock::copy(*binding, input, physical, d::RecordPayloadResidency::WHOLE_RETAINED);
        REQUIRE(batch);
        auto row = d::SharedRecordPayload::row(*batch, 0);
        proof.key(GraphKind::BATCH, row->batchIdentity(),
                  (*batch)->accounting.backingAllocationBytes + (*batch)->accounting.controlAllocationBytes);
        rows[i] = {0, f.schema.recordContext(0), row->symbol(), row->fields(), std::move(row)};
    }

    submitSharedRows(f, rows);
}

#ifdef ORG_TTLDTOR_QDCXX_MUX_QUEUE_HAS_FEED
void submitReceivedRows(const test::EscrowFixture &f, SourceProof &proof) {
    namespace api = org::ttldtor::qdcxx::api;
    namespace d = c::detail;
    namespace p = protocol::detail;
    api::EventRegistryWork registryWork;
    auto registry = api::EventRegistry::create(f.schema, {}, {}, registryWork);
    REQUIRE(registry);
    proof.receive = true;
    proof.identity = d::FundedSchemaFactory::weakIdentity(registry->schema());
    const auto control = *d::qualifiedRecordControlBytes<d::RecordByteState>();
    std::array<p::LocalStreamRow, 2> rows;

    for (std::size_t i = 0; i < proof.inputs.size(); ++i) {
        auto domains = d::SourceByteDomains::create(GRAPH_ROOM, GRAPH_ROOM);
        REQUIRE(domains);
        proof.inputs[i] = domains->input();
        auto owner = api::detail::retainReceivingRegistry(*registry, domains->input(), control);
        REQUIRE(owner);
        proof.owners[i] = *owner;
        auto origin = api::detail::receivingSchemaOrigin(*owner);
        proof.key(GraphKind::FIXED_SOURCE, owner->get(), origin.wrapperBytes);
        proof.key(GraphKind::FIXED_SOURCE, &registry->schema(), origin.registryBytes);
        proof.key(GraphKind::FIXED_SOURCE, d::FundedSchemaFactory::identityKey(f.schema), origin.identityBytes);
        proof.key(GraphKind::FIXED_SOURCE, domains->input().get(), control);
        proof.sharedBytes = origin.registryBytes + origin.identityBytes;
        auto limits = test::escrowLiveLimits();
        auto copy = d::copyFundedSchema(origin.schema, limits.context.schema, domains->output(), control);
        REQUIRE(copy);
        protocol::SubscriptionWriterWork writerWork{10000, 1000000, 1000000, 1000000};
        auto layouts = p::SourceWriterLayouts::fromSchema(*origin.schema, domains->output(), control, writerWork);
        REQUIRE(layouts);
        p::SourceWriterInputs inputs{std::move(origin),       std::move(copy->backing),    std::move(layouts->backing),
                                     std::move(copy->schema), std::move(layouts->records), domains->output()};
        auto writer = p::SourceWriter::create(inputs, {limits.context.schema, 16, 128, 128, 16384},
                                              {8192, 8201, 512, 1024, {8192, 1024}, 65536, 65536, 128}, writerWork,
                                              c::SubscriptionSelectorPolicy::EXACT_ONLY);
        REQUIRE(writer);
        p::SourceSession funded{*domains, *writer, 1024 * 1024, 8192, domains->input()->used.load()};
        auto work = test::escrowLiveWork();
        auto session = funded.create(limits, work);
        REQUIRE(session);
        auto event = test::receiveEscrowRow(*session, static_cast<std::int32_t>(10 + i));
        REQUIRE(event.records().size() == 1);
        REQUIRE(p::SharedRecordAccess::hasSharedRecords(event));
        CHECK(p::SharedRecordAccess::physicalState(event) == domains->input());
        const auto &record = event.records().front();
        auto row = p::SharedRecordAccess::retain(event, record);
        REQUIRE(row);
        rows[i] = {record.localId, record.context, row->symbol(), row->fields(), std::move(row)};
    }

    // One legal delivery epoch may aggregate immutable row aliases from independently decoded frames.
    submitSharedRows(f, rows);
}
#endif

struct GraphPrep final : m::detail::QueuePreOffer {
    m::detail::QueueRetention funding;
    bool ready = false, single = false;

    explicit GraphPrep(std::size_t capacity)
        : funding{c::detail::RecordByteBudget(capacity).state(), std::make_shared<m::detail::RetainedRegistry>(),
                  c::detail::RecordByteBudget(GRAPH_ROOM).state()} {
        funding.registry->child = funding.child;
    }

    const m::detail::QueueRetention *retention() const noexcept override {
        return &funding;
    }

    std::expected<bool, m::QueueFailure> prepare(const m::detail::QueuePreOfferSelection &, m::QueueWork &) override {
        return ready;
    }

    std::expected<std::size_t, m::QueueFailure> preparePrefix(const m::detail::QueuePreOfferSelection &s,
                                                              m::QueueWork &) override {
        return ready ? (single ? 1 : s.size()) : 0;
    }

    void commit(m::detail::QueuePreOfferCommit &token) noexcept override {
        (void)token.consume();
    }

    void abort() noexcept override {
    }
};

struct GraphConsumer final : m::detail::PublisherStreamConsumer {
    std::array<m::OwnedMuxBatch, 2> held;
    std::size_t calls = 0;

    m::BatchAction onBatch(const m::BorrowedMuxBatch &value) override {
        held.at(calls++) = value.retain();

        return m::BatchAction::CONTINUE;
    }

    m::BatchAction onStreamRanges(m::detail::PublisherStreamBatch) override {
        FAIL("expected ordinary record views");

        return m::BatchAction::PAUSE;
    }
};

void checkSourceCharges(const SourceProof &proof, const GraphPrep &prep) {
    std::map<GraphKey, std::shared_ptr<m::detail::RetainedPart>> unique;
    const auto index = prep.funding.registry->active.load().lock();
    REQUIRE(index);

    for (auto slot = index->slots; slot; slot = slot->next) {
        const auto holder = slot->owner.load().lock();

        if (!holder)
            continue;

        for (const auto &entry : holder->entries.view()) {
            const auto kind = entry.key.kind;

            if (kind != GraphKind::BATCH && kind != GraphKind::CATALOG && kind != GraphKind::FIXED_SOURCE)
                continue;

            const auto [i, inserted] = unique.emplace(entry.key, entry.part);

            if (!inserted)
                CHECK(i->second == entry.part);
        }
    }

    for (const auto &[key, bytes] : proof.explicitParts) {
        const auto i = unique.find(key);
        REQUIRE(i != unique.end());
        CHECK(i->second->charge.size() == bytes);
    }

    std::size_t total = 0;

    for (const auto &[key, part] : unique)
        total += part->charge.size();

    const auto physical = proof.inputs[0]->used.load() +
                          (proof.receive ? proof.inputs[1]->used.load()
                                         : *c::detail::qualifiedRecordControlBytes<c::detail::RecordByteState>());
    CHECK(total == physical - proof.sharedBytes);
}
} // namespace

TEST_CASE("native retained graph prices two real source owners and shares their common backing") {
    auto submit = submitBoundRows;
    bool shareReceivedFrames = false;
    SUBCASE("independent whole record bindings share one schema identity") {
    }
#ifdef ORG_TTLDTOR_QDCXX_MUX_QUEUE_HAS_FEED
    SUBCASE("two funded receiving wrappers retain one external registry and different INPUT roots") {
        submit = submitReceivedRows;
        shareReceivedFrames = true;
    }
#endif
    auto run = [&](std::size_t capacity, bool split, bool clipped, bool reverse) {
        auto consumer = std::make_shared<GraphConsumer>();
        auto prep = std::make_shared<GraphPrep>(capacity);
        SourceProof proof;
        test::withEscrowFixture(
            false, consumer,
            [&](const test::EscrowFixture &f) {
                REQUIRE(m::detail::QueueScheduleAccess::setPreOffer(f.queue, f.handle, prep));
                submit(f, proof);
                f.until([&] {
                    return f.queue.resources(f.handle)->queuedRecords == 2;
                });
                prep->single = split;
                prep->ready = true;
                f.until([&] {
                    return consumer->calls == (split ? 2 : 1);
                });
                CHECK(consumer->held[0].records().size() == ((split || clipped) ? 1 : 2));
                CHECK(f.queue.resources(f.handle)->queuedRecords == (clipped ? 1 : 0));
            },
            shareReceivedFrames);
        const auto used = prep->funding.child->used.load();

        if (!clipped) {
            CHECK_FALSE(proof.owners[0].expired());
            CHECK_FALSE(proof.owners[1].expired());
            checkSourceCharges(proof, *prep);
        }

        if (split) {
            const std::size_t released = reverse ? 1 : 0;
            consumer->held[released] = {};
            CHECK(proof.owners[released].expired());
            CHECK_FALSE(proof.owners[1 - released].expired());
            CHECK_FALSE(proof.identity.expired());
            CHECK(consumer->held[1 - released].records().front().typedValues[2].raw ==
                  static_cast<std::int64_t>(11 - released));
        }

        consumer->held = {};
        CHECK(proof.owners[0].expired());
        CHECK(proof.owners[1].expired());
        CHECK(proof.identity.expired());
        CHECK(prep->funding.child->used.load() == 0);

        return used;
    };
    const auto exact = run(GRAPH_ROOM, false, false, false);
    REQUIRE(exact > 1);
    CHECK(run(exact, false, false, false) == exact);
    CHECK(run(exact - 1, false, true, false) < exact);
    const auto split = run(GRAPH_ROOM, true, false, false);
    CHECK(run(GRAPH_ROOM, true, false, true) == split);
}
