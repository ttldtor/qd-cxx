// Copyright (c) 2026 ttldtor.
// SPDX-License-Identifier: BSL-1.0
#include "../../src/core/qualified_record_control.hpp"
#include "../../src/mux/interest_transaction.hpp"

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <new>
#include <optional>
#include <utility>
#include <vector>

namespace {
struct AllocationProbe {
    struct Allocation {
        void *pointer{};
        std::size_t bytes{};
    };

    std::array<Allocation, 64> live{};
    const org::ttldtor::qdcxx::core::detail::RecordByteState &index;
    std::size_t failAt{}, calls{}, bytes{}, peak{}, frees{};
};

thread_local AllocationProbe *observing{};

void *allocate(std::size_t n) noexcept {
    if (observing && ++observing->calls == observing->failAt)
        return nullptr;

    void *pointer = std::malloc(n ? n : 1);

    if (!observing || !pointer)
        return pointer;

    auto &probe = *observing;

    if (probe.index.used < probe.bytes + n)
        std::abort();

    for (auto &item : probe.live) {
        if (!item.pointer) {
            item = {pointer, n};
            probe.bytes += n;
            probe.peak = std::max(probe.peak, probe.bytes);

            return pointer;
        }
    }

    std::abort();
}

void deallocate(void *pointer) noexcept {
    if (pointer && observing) {
        for (auto &item : observing->live) {
            if (item.pointer == pointer) {
                if (observing->index.used < observing->bytes)
                    std::abort();

                observing->bytes -= item.bytes;
                ++observing->frees;
                item = {};
                break;
            }
        }
    }

    std::free(pointer);
}
} // namespace

void *operator new(std::size_t n) {
    if (auto *p = allocate(n))
        return p;

    throw std::bad_alloc{};
}

void *operator new[](std::size_t n) {
    return ::operator new(n);
}

void *operator new(std::size_t n, const std::nothrow_t &) noexcept {
    return allocate(n);
}

void *operator new[](std::size_t n, const std::nothrow_t &) noexcept {
    return allocate(n);
}

void operator delete(void *p) noexcept {
    deallocate(p);
}

void operator delete[](void *p) noexcept {
    deallocate(p);
}

void operator delete(void *p, std::size_t) noexcept {
    deallocate(p);
}

void operator delete[](void *p, std::size_t) noexcept {
    deallocate(p);
}

void operator delete(void *p, const std::nothrow_t &) noexcept {
    deallocate(p);
}

void operator delete[](void *p, const std::nothrow_t &) noexcept {
    deallocate(p);
}

namespace {
namespace q = org::ttldtor::qdcxx;
namespace c = q::core;
namespace m = q::mux;

m::MuxWork turn() {
    return {1000000, 1000000000, 1000000000, 1000000000};
}

std::shared_ptr<const c::LocalSchema> schema() {
    const std::array records{c::LocalRecord{0, u"Record", false, {{8}}, {{u"Value", 0}}, {}}};
    auto created = c::LocalSchema::create(records, {4, 8, 8, 32, 128});
    REQUIRE(created);

    return std::make_shared<const c::LocalSchema>(std::move(*created));
}

auto create(const std::shared_ptr<const c::LocalSchema> &source, c::detail::RecordByteBudget &bank,
            c::detail::RecordBlockError *pressure = nullptr) {
    auto work = turn();

    return m::detail::MuxStateAccess::createFunded(source, c::SubscriptionFamily::STREAM, bank.state(), work,
                                                   c::SubscriptionSelectorPolicy::EXACT_ONLY, pressure);
}
} // namespace

TEST_CASE("funded interest owns only its real index backing and opaque client lifetime") {
    const auto source = schema();
    c::detail::RecordByteBudget bank(8 * 1024 * 1024);
    auto created = create(source, bank);

    if constexpr (!c::detail::qualifiedRecordControlBytes<int>()) {
        REQUIRE_FALSE(created);
        CHECK(created.error() == m::MuxError::INVALID_STATE);
        CHECK(bank.usedBytes() == 0);

        return;
    }

    REQUIRE(created);
    const auto fixed = bank.usedBytes();
    REQUIRE(fixed > 0);
    std::optional<m::MuxState> owner(std::move(*created));
    auto weak = m::detail::MuxStateAccess::weakIdentity(*owner);
    CHECK(source.use_count() == 2);
    std::vector<m::MuxClient> clients;
    clients.reserve(257);

    for (std::size_t i = 0; i < 257; ++i) {
        auto work = turn();
        auto client = m::detail::MuxStateAccess::createClient(*owner, work);
        REQUIRE(client);
        clients.push_back(std::move(*client));
        REQUIRE(owner->clientEntries(clients.back()));
        CHECK(owner->clientEntries(clients.back())->empty());
    }

    CHECK(owner->revision() == clients.size());
    CHECK(bank.usedBytes() > fixed);
    owner.reset();
    CHECK(bank.usedBytes() > 0);
    CHECK(bank.usedBytes() < fixed);
    CHECK(source.use_count() == 1);
    clients.clear();
    CHECK(weak.expired());
    CHECK(bank.usedBytes() > 0);
    weak.reset();
    CHECK(bank.usedBytes() == 0);
}

TEST_CASE("funded interest distinguishes intrinsic fixed size from occupied shared capacity") {
    const auto source = schema();
    c::detail::RecordByteBudget probe(1024 * 1024);
    auto measured = create(source, probe);

    if constexpr (!c::detail::qualifiedRecordControlBytes<int>())
        return;

    REQUIRE(measured);
    const auto fixed = probe.usedBytes();
    c::detail::RecordByteBudget exact(fixed);
    REQUIRE(create(source, exact));
    CHECK(exact.usedBytes() == 0);
    c::detail::RecordByteBudget shortBank(fixed - 1);
    auto pressure = c::detail::RecordBlockError::INVALID_RANGE;
    auto rejected = create(source, shortBank, &pressure);
    REQUIRE_FALSE(rejected);
    CHECK(pressure == c::detail::RecordBlockError::CAPACITY_EXCEEDED);
    CHECK(shortBank.usedBytes() == 0);
    c::detail::RecordByteBudget occupied(fixed);
    {
        c::detail::RecordByteReservation foreign(occupied.state(), 1);
        auto blocked = create(source, occupied, &pressure);
        REQUIRE_FALSE(blocked);
        CHECK(pressure == c::detail::RecordBlockError::WOULD_BLOCK);
        CHECK(occupied.usedBytes() == 1);
    }
    REQUIRE(create(source, occupied));
    CHECK(occupied.usedBytes() == 0);
}

namespace {
using Access = m::detail::MuxStateAccess;
using Pressure = c::detail::RecordBlockError;

struct TransactionTrial {
    std::optional<m::MuxError> failure;
    Pressure pressure{Pressure::INVALID_RANGE};
    std::size_t calls{}, peak{}, physicalPeak{};
};

TransactionTrial traceTransaction(const std::shared_ptr<const c::LocalSchema> &source, std::size_t cap,
                                  std::size_t foreign = 0, std::size_t failAt = 0) {
    c::detail::RecordByteBudget bank(cap);
    c::detail::RecordByteReservation other(bank.state(), foreign);
    AllocationProbe probe{{}, *bank.state(), failAt};
    const auto context = source->recordContext(0);
    const std::array oldRequests{c::SubscriptionRequest{{context, u"stable long symbol surviving a replacement"}, {}}};
    const std::array newRequests{c::SubscriptionRequest{{context, u"updated order with a second long symbol"}, {}, 3},
                                 c::SubscriptionRequest{{context, u"one more exact key"}, {}}};
    TransactionTrial trial;
    auto run = [&]() -> std::expected<void, m::MuxError> {
        auto work = turn();
        auto owner = create(source, bank, &trial.pressure);

        if (!owner)
            return std::unexpected(owner.error());

        auto client = Access::createClient(*owner, work, &trial.pressure);

        if (!client)
            return std::unexpected(client.error());

        auto initial = Access::prepareReplace(*owner, *client, oldRequests, work, &trial.pressure);

        if (!initial)
            return std::unexpected(initial.error());

        if (!Access::commitReplace(*owner, *initial))
            std::abort();

        const auto before = owner->clientEntries(*client)->data();
        const auto rev = owner->revision();
        auto candidate = Access::prepareReplace(*owner, *client, newRequests, work, &trial.pressure);

        if (!candidate) {
            if (owner->revision() != rev || owner->clientEntries(*client)->data() != before ||
                before->key.symbol != oldRequests[0].key.symbol)
                std::abort();

            return std::unexpected(candidate.error());
        }

        if (Access::entries(*owner, *candidate, *client)->size() != newRequests.size())
            std::abort();

        if (!Access::commitReplace(*owner, *candidate) || owner->aggregateEntries().size() != 2)
            std::abort();

        return {};
    };
    observing = &probe;
    auto result = run();
    observing = nullptr;

    if (!result)
        trial.failure = result.error();

    trial.calls = probe.calls;
    trial.peak = bank.state()->peak.load();
    trial.physicalPeak = probe.peak;
    REQUIRE(probe.bytes == 0);
    REQUIRE(bank.usedBytes() == foreign);
    REQUIRE(probe.frees + (failAt && failAt <= probe.calls ? 1U : 0U) == probe.calls);

    return trial;
}
} // namespace

TEST_CASE("funded prepare prepays the true old candidate and scratch peak and rolls back every allocation ordinal") {
    if constexpr (!c::detail::qualifiedRecordControlBytes<int>())
        return;

    const auto source = schema();
    const auto measured = traceTransaction(source, 4 * 1024 * 1024);
    REQUIRE_FALSE(measured.failure);
    REQUIRE(measured.calls > 12);
    REQUIRE(measured.peak == measured.physicalPeak);
    const auto exact = traceTransaction(source, measured.peak);
    REQUIRE_FALSE(exact.failure);
    const auto under = traceTransaction(source, measured.peak - 1);
    REQUIRE(under.failure == m::MuxError::RESOURCE_LIMIT);
    CHECK(under.pressure == Pressure::CAPACITY_EXCEEDED);
    const auto blocked = traceTransaction(source, measured.peak, 1);
    REQUIRE(blocked.failure == m::MuxError::RESOURCE_LIMIT);
    CHECK(blocked.pressure == Pressure::WOULD_BLOCK);

    for (std::size_t i = 1; i <= measured.calls; ++i) {
        CAPTURE(i);
        auto failed = traceTransaction(source, measured.peak, 0, i);
        REQUIRE(failed.failure == m::MuxError::ALLOCATION_FAILURE);
    }

    std::printf("interest transaction physical peak=%zu actual requests=%zu fault ordinals=%zu\n",
                measured.physicalPeak, measured.calls, measured.calls);
}

TEST_CASE("staged client callback and discard preserve published storage activation and revision on refusal") {
    if constexpr (!c::detail::qualifiedRecordControlBytes<int>())
        return;

    const auto source = schema();
    c::detail::RecordByteBudget bank(100000);
    auto owner = create(source, bank);
    REQUIRE(owner);
    auto work = turn();
    auto first = Access::createClient(*owner, work);
    REQUIRE(first);
    auto context = source->recordContext(0);
    const std::array request{c::SubscriptionRequest{{context, u"kept"}, {}}};
    REQUIRE(owner->replace(*first, request, work));
    const auto view = owner->clientEntries(*first)->data();
    const auto rev = owner->revision();
    const auto live = bank.usedBytes();

    struct Callback {
        bool invoked{};
        bool reject{true};
        m::MuxClient token;
    } callback;

    const auto before = [](void *data, const m::MuxClient &prospective,
                           bool &) noexcept -> std::expected<void, m::MuxError> {
        auto &cb = *static_cast<Callback *>(data);
        cb.invoked = true;

        if (cb.reject)
            return std::unexpected(m::MuxError::ALLOCATION_FAILURE);

        cb.token = prospective;

        return {};
    };
    auto denied = Access::createClientWith(*owner, work, &callback, before, 0);
    REQUIRE_FALSE(denied);
    CHECK(callback.invoked);
    CHECK(denied.error() == m::MuxError::ALLOCATION_FAILURE);
    CHECK(owner->revision() == rev);
    CHECK(owner->clientEntries(*first)->data() == view);
    CHECK(bank.usedBytes() == live);
    callback.reject = false;
    auto second = Access::createClientWith(*owner, work, &callback, before, 0);
    REQUIRE(second);
    CHECK(owner->clientEntries(callback.token)->empty());
    const auto baseline = bank.usedBytes();
    auto prepared = Access::prepareAdd(*owner, *second, request, work);
    REQUIRE(prepared);
    CHECK(bank.usedBytes() > baseline);
    REQUIRE(Access::entries(*owner, *prepared, *second)->size() == 1);
    auto replacement = Access::prepareAdd(*owner, *second, request, work);
    REQUIRE(replacement);
    Access::discard(*owner, *prepared);
    REQUIRE(Access::entries(*owner, *replacement, *second));
    Access::discard(*owner, *replacement);
    CHECK_FALSE(Access::commitReplace(*owner, *replacement));
    CHECK(bank.usedBytes() == baseline);
    CHECK(owner->clientEntries(*second)->empty());
    const std::array remove{c::SubscriptionKey{context, u"kept"}};
    auto deletion = Access::prepareRemove(*owner, *first, remove, work);
    REQUIRE(deletion);
    REQUIRE(Access::commitReplace(*owner, *deletion));
    CHECK(owner->aggregateEntries().empty());
}

TEST_CASE(
    "paid interest keeps lexical indexes independent of publication order and serves sparse queries logarithmically") {
    if constexpr (!c::detail::qualifiedRecordControlBytes<int>())
        return;

    const auto source = schema();
    c::detail::RecordByteBudget bank(16 * 1024 * 1024);
    auto owner = create(source, bank);
    REQUIRE(owner);
    auto work = turn();
    auto first = owner->createClient(work);
    auto second = owner->createClient(work);
    REQUIRE(first);
    REQUIRE(second);
    const auto context = source->recordContext(0);
    constexpr std::size_t count = 1024;
    std::vector<std::u16string> text(count);
    std::vector<c::SubscriptionRequest> requests;

    for (std::size_t i = 0; i < count; ++i) {
        text[i] = u"non-SSO-UTF16";
        text[i].push_back(char16_t{});
        text[i].push_back(static_cast<char16_t>(0xd800U + ((i * 641U) % count)));
        requests.push_back({{context, text[i]}, {}, c::NATIVE_DELIVERY_PROJECTION});
    }

    m::MuxWork prepare{1, count * 256, count * 4096, 16 * 1024 * 1024};
    auto prepared = Access::prepareReplace(*owner, *first, requests, prepare);
    REQUIRE(prepared);
    REQUIRE(Access::commitReplace(*owner, *prepared));
    auto entries = owner->clientEntries(*first);
    REQUIRE(entries);
    REQUIRE(entries->size() == count);

    for (std::size_t i = 0; i < count; ++i) {
        REQUIRE((*entries)[i].key.symbol == text[i]);
        REQUIRE(owner->aggregateEntries()[i].key.symbol == text[i]);
    }

    const auto *storage = entries->data();
    std::reverse(requests.begin(), requests.end());
    auto unchanged = owner->replace(*first, requests, work);
    REQUIRE(unchanged);
    CHECK_FALSE(unchanged->changed);
    CHECK(owner->clientEntries(*first)->data() == storage);
    m::MuxWork query{1, 32, 512, 1024};
    auto captured = owner->selectProjections(*first, requests.front().key, {}, query);
    REQUIRE(captured);
    REQUIRE(captured->mask == 1);
    m::MuxWork prune{1, 20, 0, 0};
    REQUIRE(owner->currentProjectionMask(*first, *captured, prune) == 1);
    m::MuxWork empty{1, 0, 0, 0};
    auto insufficient = owner->currentProjectionMask(*first, *captured, empty);
    REQUIRE_FALSE(insufficient);
    CHECK(insufficient.error() == m::MuxError::WORK_LIMIT);
    std::array changes{requests[1], requests[0], requests[1]};
    REQUIRE(owner->add(*second, changes, work));
    REQUIRE(owner->clientEntries(*second)->size() == 2);
    CHECK(owner->aggregateEntries().size() == count);
    REQUIRE(owner->clear(*first, work));
    REQUIRE(owner->aggregateEntries().size() == 2);
    CHECK(owner->aggregateEntries()[0].key.symbol == changes[0].key.symbol);
    CHECK(owner->aggregateEntries()[1].key.symbol == changes[1].key.symbol);
    changes[2].projectionMask = 3;
    const auto rev = owner->revision();
    auto invalid = owner->replace(*second, changes, work);
    REQUIRE_FALSE(invalid);
    CHECK(invalid.error() == m::MuxError::CONTRADICTORY_INPUT);
    CHECK(owner->revision() == rev);
    auto foreign = schema();
    auto bad = changes;
    bad[2] = changes[0];
    bad[0].key.context = foreign->recordContext(0);
    auto wrong = owner->add(*second, bad, work);
    REQUIRE_FALSE(wrong);
    CHECK(wrong.error() == m::MuxError::INVALID_CONTEXT);
    std::printf("interest sparse keys=%zu prepare visits=%zu lookup visits=%zu activation visits=%zu\n", count,
                count * 256 - prepare.visits, 32 - query.visits, 20 - prune.visits);
}

TEST_CASE("funded Stream ALL and exact preserve two independent memberships in either stable encounter order") {
    if constexpr (!c::detail::qualifiedRecordControlBytes<int>())
        return;

    const auto source = schema();
    const auto context = source->recordContext(0);

    for (const bool firstAll : {true, false}) {
        c::detail::RecordByteBudget bank(128 * 1024);
        auto work = turn();
        auto owner = Access::createFunded(source, c::SubscriptionFamily::STREAM, bank.state(), work,
                                          c::SubscriptionSelectorPolicy::CANONICAL_STREAM_ALL_V1);
        REQUIRE(owner);
        auto client = owner->createClient(work);
        REQUIRE(client);
        const c::SubscriptionRequest exact{{context, u"key"}, {}, 3};
        const c::SubscriptionRequest all{{context, u"", c::SubscriptionSelectorKind::ALL}, {}, 5};
        const std::array both{firstAll ? all : exact, firstAll ? exact : all};
        REQUIRE(owner->replace(*client, both, work));
        const auto captured = owner->selectProjections(*client, exact.key, {}, work);
        REQUIRE(captured);
        REQUIRE(captured->mask == 7);
        const std::array kept{both[1]};
        auto stage = Access::prepareReplace(*owner, *client, kept, work);
        REQUIRE(stage);
        CHECK(Access::projectionMask(*owner, *stage, *client, *captured, work) == kept[0].projectionMask);
        CHECK(owner->currentProjectionMask(*client, *captured, work) == 7);
        REQUIRE(Access::commitReplace(*owner, *stage));
        CHECK(owner->currentProjectionMask(*client, *captured, work) == kept[0].projectionMask);
        REQUIRE(owner->replace(*client, both, work));
        CHECK(owner->currentProjectionMask(*client, *captured, work) == kept[0].projectionMask);
        CHECK(owner->isCurrent(*client, captured->physical, work) == true);
        REQUIRE(owner->clear(*client, work));
        CHECK(owner->isCurrent(*client, captured->physical, work) == false);
    }
}

TEST_CASE("funded History preserves signed inclusive per-client bounds and the aggregate minimum") {
    if constexpr (!c::detail::qualifiedRecordControlBytes<int>())
        return;

    const std::array records{c::LocalRecord{0, u"Raw", true, {{104}}, {{u"Raw", 0}}, c::IndexedTimeSingleInt64{0}}};
    auto schemaValue = c::LocalSchema::create(records, {4, 8, 8, 32, 4096}, c::LocalProfile::BINARY_FIELDS_V1);
    REQUIRE(schemaValue);
    const auto source = std::make_shared<const c::LocalSchema>(std::move(*schemaValue));
    const auto context = source->recordContext(0);
    c::detail::RecordByteBudget bank(128 * 1024);
    auto work = turn();
    auto owner = Access::createFunded(source, c::SubscriptionFamily::HISTORY, bank.state(), work);
    REQUIRE(owner);
    auto first = owner->createClient(work);
    auto second = owner->createClient(work);
    REQUIRE(first);
    REQUIRE(second);
    const c::SubscriptionKey key{context, u""};
    const std::array positive{c::SubscriptionRequest{key, 5, 1}};
    const std::array negative{c::SubscriptionRequest{key, std::numeric_limits<std::int64_t>::min(), 3}};
    REQUIRE(owner->replace(*first, positive, work));
    REQUIRE(owner->replace(*second, negative, work));
    REQUIRE(owner->aggregateEntries().size() == 1);
    CHECK(owner->aggregateEntries()[0].historyBound == negative[0].historyBound);
    auto ineligible = owner->select(*first, key, 4, work);
    REQUIRE(ineligible);
    CHECK_FALSE(ineligible->has_value());
    auto captured = owner->selectProjections(*first, key, 5, work);
    REQUIRE(captured);
    CHECK(captured->mask == 1);
    REQUIRE(owner->selectProjections(*second, key, negative[0].historyBound, work)->mask == 3);
    REQUIRE(owner->replace(*first, negative, work));
    CHECK(owner->currentProjectionMask(*first, *captured, work) == 0);
    REQUIRE(owner->removeClient(*second, work));
    auto stale = owner->selectProjections(*second, key, 5, work);
    REQUIRE_FALSE(stale);
    CHECK(stale.error() == m::MuxError::INVALID_CLIENT);
}

TEST_CASE("a staged command can retry the same index after foreign occupancy without changing its old views") {
    if constexpr (!c::detail::qualifiedRecordControlBytes<int>())
        return;

    const auto source = schema();
    c::detail::RecordByteBudget bank(100000);
    auto work = turn();
    auto owner = create(source, bank);
    REQUIRE(owner);
    const auto client = owner->createClient(work);
    REQUIRE(client);
    const auto context = source->recordContext(0);
    const std::array first{c::SubscriptionRequest{{context, u"published"}, {}, 1}};
    const std::array second{
        c::SubscriptionRequest{{context, u"candidate-long-enough-to-require-symbol-backing"}, {}, 3}};
    REQUIRE(owner->replace(*client, first, work));
    const auto revision = owner->revision();
    const auto original = owner->clientEntries(*client)->data();
    const auto live = bank.usedBytes();
    auto pressure = Pressure::INVALID_RANGE;
    {
        c::detail::RecordByteReservation foreign(bank.state(), bank.state()->capacity - live - 1);
        auto stalled = Access::prepareReplace(*owner, *client, second, work, &pressure);
        REQUIRE_FALSE(stalled);
        CHECK(pressure == Pressure::WOULD_BLOCK);
        CHECK(owner->revision() == revision);
        CHECK(owner->clientEntries(*client)->data() == original);
    }
    auto retry = Access::prepareReplace(*owner, *client, second, work, &pressure);
    REQUIRE(retry);
    // An invalid command does not invalidate a previously accepted preparation.
    const std::array nullKey{c::SubscriptionRequest{{context, std::u16string_view{}}, {}, 1}};
    const auto invalid = Access::prepareReplace(*owner, *client, nullKey, work);
    REQUIRE_FALSE(invalid);
    CHECK(invalid.error() == m::MuxError::INVALID_SELECTOR);
    REQUIRE(Access::commitReplace(*owner, *retry));
    CHECK(owner->clientEntries(*client)->front().key.symbol == second[0].key.symbol);
    CHECK(owner->storageBytes() == bank.usedBytes());
}

TEST_CASE("a moved funded Mux releases schema and payload while copied memberships retain only the pure identity") {
    if constexpr (!c::detail::qualifiedRecordControlBytes<int>())
        return;

    c::detail::RecordByteBudget bank(100000);
    auto source = schema();
    std::weak_ptr<const c::LocalSchema> origin = source;
    std::weak_ptr<const void> weak;
    m::MuxMembership membership;
    {
        auto first = create(source, bank);
        auto second = create(source, bank);
        REQUIRE(first);
        REQUIRE(second);
        auto work = turn();
        const auto client = first->createClient(work);
        REQUIRE(client);
        const c::SubscriptionKey key{source->recordContext(0), u"move-test"};
        const std::array request{c::SubscriptionRequest{key, {}, 1}};
        REQUIRE(first->add(*client, request, work));
        auto found = first->select(*client, key, {}, work);
        REQUIRE(found);
        REQUIRE(found->has_value());
        membership = **found;
        weak = Access::weakIdentity(*first);
        *second = std::move(*first);
        source.reset();
        CHECK_FALSE(origin.expired());
        CHECK(second->isCurrent(*client, membership, work) == true);
        CHECK_FALSE(first->clientEntries(*client));
    }
    REQUIRE(origin.expired());
    REQUIRE_FALSE(weak.expired());
    const auto tail = bank.usedBytes();
    REQUIRE(tail > 0);
    membership = {};
    REQUIRE(weak.expired());
    CHECK(bank.usedBytes() == tail);
    weak.reset();
    CHECK(bank.usedBytes() == 0);
}

TEST_CASE("third funded client admits its combined exact INDEX floor and retries only shared INDEX occupancy") {
    if constexpr (!c::detail::qualifiedRecordControlBytes<int>())
        return;

    const auto source = schema();
    std::size_t live = 0, slot = 0;
    {
        c::detail::RecordByteBudget bank(100000);
        auto owner = create(source, bank);
        REQUIRE(owner);
        auto work = turn();
        auto one = Access::createClient(*owner, work);
        REQUIRE(one);
        const auto previous = bank.usedBytes();
        REQUIRE(Access::createClient(*owner, work));
        live = bank.usedBytes();
        slot = live - previous;
        REQUIRE(slot > 0);
    }
    const auto viewBytes = 3 * slot + 1;
    const auto exact = live + 3 * slot + viewBytes;

    struct View {
        c::detail::RecordByteReservation backing;
        std::unique_ptr<char[]> bytes;
        std::size_t required{}, calls{}, success{};
        bool logical{};
        m::MuxClient token;
        c::detail::RecordByteReservation *lateForeign{};
        std::size_t lateBytes{};
    };

    const auto open = [](void *context, const m::MuxClient &token,
                         bool &occupied) noexcept -> std::expected<void, m::MuxError> {
        auto &v = *static_cast<View *>(context);
        ++v.calls;

        if (v.logical)
            return std::unexpected(m::MuxError::INVALID_STATE);

        // Model an independent reservation arriving between the optional sizing hint and native open.
        if (v.lateForeign && !v.lateForeign->tryGrowTo(v.lateBytes))
            std::abort();

        if (auto admitted = v.backing.tryGrowTo(v.required); !admitted) {
            occupied = admitted.error() == Pressure::WOULD_BLOCK;

            return std::unexpected(m::MuxError::RESOURCE_LIMIT);
        }

        try {
            v.bytes = std::make_unique<char[]>(v.required);
        } catch (const std::bad_alloc &) {
            (void)v.backing.split(v.required);

            return std::unexpected(m::MuxError::ALLOCATION_FAILURE);
        }
        ++v.success;
        v.token = token;

        return {};
    };

    const std::array cases{std::pair{exact - 1, false}, std::pair{exact, false}, std::pair{exact + slot, false},
                           std::pair{exact + slot, true}};

    for (const auto &[cap, lateOccupancy] : cases) {
        c::detail::RecordByteBudget bank(cap);
        auto owner = create(source, bank);
        REQUIRE(owner);
        auto work = turn();
        const auto first = Access::createClient(*owner, work);
        REQUIRE(first);
        REQUIRE(Access::createClient(*owner, work));
        const auto revision = owner->revision();
        REQUIRE(bank.usedBytes() == live);
        View view{c::detail::RecordByteReservation::adopt(bank.state(), 0), {}, viewBytes};
        Pressure pressure = Pressure::INVALID_RANGE;

        if (cap == exact - 1) {
            auto result = Access::createClientWith(*owner, work, &view, open, viewBytes, &pressure);
            REQUIRE_FALSE(result);
            CHECK(pressure == Pressure::CAPACITY_EXCEEDED);
            CHECK(view.calls == 0);
        } else {
            if (cap == exact) {
                c::detail::RecordByteReservation foreign(bank.state(), 1);
                auto blocked = Access::createClientWith(*owner, work, &view, open, viewBytes, &pressure);
                REQUIRE_FALSE(blocked);
                CHECK(pressure == Pressure::WOULD_BLOCK);
                CHECK(view.calls == 1);
                CHECK(view.success == 0);
                CHECK(owner->revision() == revision);
                CHECK(bank.usedBytes() == live + 1);
            }

            c::detail::RecordByteReservation foreign(bank.state(), cap == exact + slot && !lateOccupancy ? slot : 0);
            view.logical = true;
            const auto attempts = view.calls;
            auto rejected = Access::createClientWith(*owner, work, &view, open, viewBytes, &pressure);
            REQUIRE_FALSE(rejected);
            CHECK(rejected.error() == m::MuxError::INVALID_STATE);
            CHECK(view.calls == attempts + 1);
            CHECK(owner->revision() == revision);
            view.logical = false;
            const auto start = view.calls;
            constexpr std::size_t preferredVisits = 1 + 3 * 2 + 3 * 4;
            constexpr std::size_t exactVisits = 1 + 3 * 2 + 3 * 3;

            if (lateOccupancy) {
                view.lateForeign = &foreign;
                view.lateBytes = slot;
            }

            work = turn();
            work.visits = lateOccupancy ? preferredVisits + exactVisits : preferredVisits;

            auto result = Access::createClientWith(*owner, work, &view, open, viewBytes, &pressure);
            REQUIRE(result);
            CHECK(view.calls - start == (lateOccupancy ? 2U : 1U));
            CHECK(work.visits == (lateOccupancy ? 0 : preferredVisits - exactVisits));
            CHECK(view.success == 1);
            CHECK(owner->clientEntries(view.token)->empty());
            CHECK(owner->revision() == revision + 1);
            CHECK(bank.usedBytes() == live + slot + viewBytes + foreign.size());
            continue;
        }

        CHECK(owner->revision() == revision);
        CHECK(bank.usedBytes() == live);
    }
}
