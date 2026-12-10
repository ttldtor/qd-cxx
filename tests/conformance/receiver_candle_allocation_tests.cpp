// Copyright (c) 2026 ttldtor.
// SPDX-License-Identifier: BSL-1.0
// Internal standalone CTest. No arguments. Failure prints the invariant's line and exits nonzero.
#include "../../src/api/callback_execution.hpp"
#include "../../src/events/candle_restore_plan.hpp"
#include "../../src/events/owned_event_fields.hpp"
#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <latch>
#include <new>
#include <source_location>
#include <thread>

namespace {
namespace q = org::ttldtor::qdcxx;
namespace e = q::events;
namespace b = q::core::detail;
namespace f = e::detail::owned_fields;
using Restore = e::detail::CandleRestore;

void require(bool ok, std::source_location source = std::source_location::current()) {
    if (!ok) {
        std::fprintf(stderr, "Candle allocation check failed at %u\n", source.line());
        std::exit(EXIT_FAILURE);
    }
}

struct Observation {
    struct Block {
        void *pointer;
        std::size_t bytes;
    };

    std::array<Block, 12> blocks{};
    std::array<std::size_t, 12> requests{};
    std::size_t calls = 0, releases = 0, live = 0, peak = 0, failAt = 0;
    const b::RecordByteState *child;

    explicit Observation(const b::RecordByteState *state) : child(state) {
    }
};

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
                require(trace->child->used.load() >= trace->live);
                trace->live -= block.bytes;
                block = {};
                ++trace->releases;
                break;
            }
    }

    std::free(pointer);
}
} // namespace

void *operator new(std::size_t n) {
    if (auto *trace = tracing) {
        require(trace->calls < trace->requests.size());
        trace->requests[trace->calls++] = n;
        require(trace->child->used.load() >= trace->live + elementBytes(n));

        if (trace->calls == trace->failAt)
            throw std::bad_alloc{};
    }

    auto *p = std::malloc(n ? n : 1);

    if (!p)
        throw std::bad_alloc{};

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
std::size_t qualify(std::u16string_view input, const e::PreparedCandleRoutes &routes, std::size_t control,
                    std::span<const std::size_t> scratch) {
    const auto reference = routes.restore(0, input);
    require(reference.has_value());
    const auto child = std::make_shared<b::RecordByteState>(1024 * 1024);
    const auto fee = [](std::size_t n) {
        return *f::textRequest(f::buildProfile(), n);
    };
    const auto backing = fee(reference->getSymbol()->size()) + fee(reference->getBaseSymbol()->size()) +
                         fee(reference->getDataType().getValue().size());
    Observation observed(child.get());
    tracing = &observed;
    {
        auto result = Restore::restore(routes, 0, input, {child, 0});
        require(result.has_value());
        require(result->getSymbol() == reference->getSymbol());
        require(observed.calls > scratch.size());

        if (!control)
            control = elementBytes(observed.requests[scratch.size()]);

        require(child->used.load() == control + backing && observed.live == control + backing);
        require(child->peak.load() == observed.peak);
        std::size_t i = 0;
        const auto check = [&](std::size_t bytes) {
            if (!bytes)
                return;

            require(i < observed.calls && elementBytes(observed.requests[i++]) == bytes);
        };

        for (auto cost : scratch)
            check(cost);

        check(control);
        check(fee(result->getSymbol()->size()));
        check(fee(result->getBaseSymbol()->size()));
        check(fee(result->getDataType().getValue().size()));
        require(observed.calls == i);
    }
    tracing = nullptr;
    require(child->used.load() == 0 && observed.releases == observed.calls && !observed.live);
    std::printf("physical=%zu control=%zu backing=%zu peak=%zu requests=", input.size(), control, backing,
                observed.peak);

    for (std::size_t i = 0; i < observed.calls; ++i)
        std::printf(" %zu", observed.requests[i]);

    std::printf("\n");

    for (std::size_t i = 1; i <= observed.calls; ++i) {
        Observation failure(child.get());
        failure.failAt = i;
        tracing = &failure;
        const auto result = Restore::restore(routes, 0, input, {child, 0});
        tracing = nullptr;
        require(!result && result.error().error == e::CandleRouteError::ALLOCATION_FAILURE);
        require(!child->used.load() && !failure.live && failure.calls == i && failure.releases == i - 1);
    }

    // The packet prices with real scratch, hands off the final State, and retains only its unused peak.
    for (std::size_t fail = 0; fail <= observed.calls; ++fail) {
        const auto exact = std::make_shared<b::RecordByteState>(observed.peak);
        auto loan = b::RecordByteReservation::adopt(exact, 0);
        e::detail::CandlePacketCredit credit{loan, 0};
        const e::detail::CandleFunding funding{exact, 0, &credit};
        Observation pricing(exact.get());
        tracing = &pricing;
        const auto price = Restore::price(routes, 0, input, funding);
        tracing = nullptr;
        require(price && price->bytes == control + backing);
        require(!pricing.live && pricing.calls == scratch.size() && loan.size() == observed.peak);
        require(exact->used == observed.peak);
        credit.sealed = true;
        Observation construction(exact.get());
        construction.failAt = fail;
        tracing = &construction;
        {
            auto result = Restore::restore(routes, 0, input, funding);
            tracing = nullptr;

            if (fail) {
                require(!result && result.error().error == e::CandleRouteError::ALLOCATION_FAILURE);
                require(!construction.live && exact->used == loan.size());
            } else {
                require(result && result->getSymbol() == reference->getSymbol());
                require(exact->used == observed.peak && loan.size() + price->bytes == exact->used);
                require(loan.trimTo(0).has_value() && exact->used == price->bytes);
            }
        }
        loan = {};
        require(!exact->used && exact->peak == observed.peak);
    }

    const auto exact = std::make_shared<b::RecordByteState>(observed.peak);
    const auto shortByOne = std::make_shared<b::RecordByteState>(observed.peak - 1);
    const auto refusal = [&](const auto &state, b::RecordBlockError expected) {
        try {
            (void)Restore::restore(routes, 0, input, {state, 0});
            require(false);
        } catch (b::RecordBlockError error) {
            require(error == expected);
        }
    };
    refusal(shortByOne, b::RecordBlockError::CAPACITY_EXCEEDED);
    require(!shortByOne->used);
    {
        b::RecordByteReservation occupied(exact, 1);
        refusal(exact, b::RecordBlockError::WOULD_BLOCK);
        require(exact->used == 1);
    }
    require(Restore::restore(routes, 0, input, {exact, 0}).has_value());
    require(!exact->used);

    return control;
}

void detached(const e::PreparedCandleRoutes &routes, std::size_t control) {
    q::api::ReceivingConsumerBytes limits{};
    limits.callbackBytes = 8192;
    limits.retainedBytes = 0;
    const auto probe = std::make_shared<b::RecordByteState>(16384);
    const auto trial = q::api::detail::grantReceiverGeneration(probe, {}, limits, false);
    const auto grant = probe->used.load();
    const auto parent = std::make_shared<b::RecordByteState>(grant);
    auto generation = q::api::detail::grantReceiverGeneration(parent, {}, limits, false);
    require(!generation.retained);
    std::weak_ptr<b::RecordByteState> child = generation.callback;
    std::weak_ptr<const void> weak;
    std::optional<e::CandleSymbol> application;
    {
        std::u16string physical = u"LONG-CANDLE&Q{dt=custom-owned,pl=3.250,price=B}";
        const auto one = Restore::restore(routes, 0, physical, {generation.callback, 0});
        require(one.has_value());
        const auto oneFee = generation.callback->used.load();
        auto two = Restore::restore(routes, 0, physical, {generation.callback, 0});
        require(two.has_value() && generation.callback->used == 2 * oneFee);
        weak = Restore::weakOwner(*one);
        application.emplace(*one);
        e::CandleSymbol moved(std::move(*application));
        require(moved.getSymbol() == application->getSymbol());
    }
    generation = {};
    require(parent->used == grant && !weak.expired());
    require(application->getSymbol() == u"LONG-CANDLE&Q{dt=custom-owned,pl=3.25,price=bid}");
    require(application->getBaseSymbol() == u"LONG-CANDLE" && application->getDataType().getValue() == u"custom-owned");
    const auto occupied = [&] {
        try {
            (void)q::api::detail::grantReceiverGeneration(parent, {}, limits, false);
            require(false);
        } catch (const q::api::Error &error) {
            require(error.diagnostic().receivingResource &&
                    error.diagnostic().receivingResource->cause == q::api::ReceivingResourceCause::OCCUPIED);
        }
    };
    occupied();
    std::latch releaseWeak(1);
    std::jthread weakRelease([&releaseWeak, value = weak]() mutable {
        releaseWeak.wait();
        value.reset();
    });
    std::jthread strongRelease([&application] {
        application.reset();
    });
    strongRelease.join();
    require(weak.expired() && child.lock()->used == control && parent->used == grant);
    occupied();
    weak.reset();
    child.reset(); // The diagnostic weak child would independently retain the generation coallocation.
    releaseWeak.count_down();
    weakRelease.join();
    require(parent->used == 0);
    auto next = q::api::detail::grantReceiverGeneration(parent, {}, limits, false);
    require(next.callback && !next.retained && parent->used == grant);
}
} // namespace

int main() {
    const auto schema = e::defaultCandleSchema({16, 256, 256, 128, 8192});
    require(schema.has_value());
    const std::array<std::int32_t, 1> ids{0};
    const auto routes =
        e::PreparedCandleRoutes::prepare(*schema, ids, {16, 128, 32768, {32, 32, 16, 16, 128, 128, 2048, 100000}});
    require(routes.has_value());

    if (f::buildProfile() == f::Profile::UNKNOWN) {
        const auto child = std::make_shared<b::RecordByteState>(8192);
        Observation observed(child.get());
        tracing = &observed;
        const auto unsupported = Restore::restore(*routes, 0, u"I", {child, 0});
        tracing = nullptr;
        require(!unsupported && unsupported.error().error == e::CandleRouteError::RESOURCE_LIMIT);
        require(!child->used && !child->peak && !observed.calls);
        require(routes->restore(0, u"I").has_value());

        return 0;
    }

    auto control = qualify(u"I", *routes, 0, {});
    qualify(u"ABCDEFG", *routes, control, {});
    qualify(u"ABCDEFGH", *routes, control, {});
    qualify(u"I{price=A}", *routes, control, {});
    qualify(std::u16string(2050, u'B'), *routes, control, {});
    const std::u16string numeric = std::u16string(4500, u'0') + u"1.25";
    const auto input =
        std::u16string(2070, u'B') + u"&Q{dt=" + std::u16string(2100, u'D') + u",pl=" + numeric + u",price=A}";
    // One insertion per positive stage: price 12, session 10, period 32, alignment 5 and price level 32.
    const std::array scratch{(input.size() + 91) * sizeof(char16_t), numeric.size()};
    qualify(input, *routes, control, scratch);
    detached(*routes, control);
}
