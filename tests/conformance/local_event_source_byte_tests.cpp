// Copyright (c) 2026 ttldtor.
// SPDX-License-Identifier: BSL-1.0
#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include "../../src/core/source_byte_domains.hpp"
#include "../../src/protocol/local_event_owner.hpp"
#include "source_allocation_fault.hpp"

#include <array>
#include <doctest/doctest.h>
#include <limits>

namespace {
namespace q = org::ttldtor::qdcxx;
namespace c = q::core;
namespace cd = c::detail;
namespace p = q::protocol;
namespace pd = p::detail;
using Pressure = cd::RecordBlockError;
constexpr std::size_t AMPLE = 4U * 1024 * 1024;
constexpr std::u16string_view SYMBOL = u"ABCDEFGHIJKLMNOP";

p::LiveWork work() {
    return {1000, 1000000, 1000000, 10000000};
}

p::LiveLimits limits() {
    p::LiveLimits result{};
    result.owners = 1024;
    result.eventBytes = AMPLE;
    result.residentBytes = AMPLE;

    return result;
}

std::shared_ptr<const c::LocalSchema> schema() {
    const std::array<c::LocalRecord, 2> records{
        {{0, u"Unused", false, {{8}}, {{u"V", 0}}},
         {1, u"Quote", false, {{8}, {8}, {8}}, {{u"A", 0}, {u"B", 1}, {u"C", 2}}}}};
    auto value = c::LocalSchema::create(records, {16, 128, 256, 128, 16384}, c::LocalProfile::BINARY_FIELDS_V1);
    REQUIRE(value);

    return std::make_shared<const c::LocalSchema>(std::move(*value));
}

const std::array<c::FieldValueView, 3> FIELDS{{{{c::SerialFieldType::COMPACT_INT}, 11, {}, {}},
                                               {{c::SerialFieldType::COMPACT_INT}, 22, {}, {}},
                                               {{c::SerialFieldType::COMPACT_INT}, 33, {}, {}}}};

struct Fixture {
    cd::SourceByteDomains domains;
    std::shared_ptr<const c::LocalSchema> origin;
    std::expected<pd::LocalEventOwner, p::LiveError> owner;

    explicit Fixture(std::size_t input, std::size_t frame = AMPLE)
        : domains(std::move(*cd::SourceByteDomains::create(input, AMPLE))), origin(schema()), owner([&] {
              auto w = work();

              return pd::LocalEventOwner::createForSource({origin}, domains.inputBudget(),
                                                          domains.inputBudget().usedBytes(), frame, limits(), w);
          }()) {
        REQUIRE(owner);
    }

    std::expected<p::LiveEvent, p::LiveError> next(Pressure &pressure) {
        auto w = work();

        return owner->quoteForSource(1, origin->recordContext(1), SYMBOL, FIELDS, p::FieldEventTime{17, 3, 9}, w,
                                     &pressure);
    }
};
} // namespace

TEST_CASE("local source event has exact INPUT and frame bounds and preserves its selected context") {
    if (!cd::qualifiedRecordControlBytes<cd::RecordByteState>())
        return;

    std::size_t peak = 0, eventBytes = 0;
    {
        Fixture fixture(AMPLE);
        auto pressure = Pressure::INVALID_RANGE;
        auto event = fixture.next(pressure);
        REQUIRE(event);
        peak = fixture.domains.inputBudget().usedBytes();
        auto measured = pd::LocalEventOwner::compactStorage(1, FIELDS.size(), SYMBOL.size(), 0, false, 0);
        REQUIRE(measured);
        eventBytes = measured->totalBytes;
        CHECK(event->records()[0].localId == 1);
        CHECK(event->records()[0].context.matches(fixture.origin->recordContext(1)));
        CHECK(event->records()[0].symbol == SYMBOL);
        REQUIRE(event->records()[0].fieldTime);
        CHECK(event->records()[0].fieldTime->rawSeconds == 17);
        CHECK(event->records()[0].fieldTime->rawSequence == 3);
        CHECK(event->records()[0].fieldTime->sourceOrdinal == 9);
        CHECK(event->records()[0].typedValues[2].raw == 33);
    }

    Fixture shortInput(peak - 1);
    auto pressure = Pressure::INVALID_RANGE;
    CHECK_FALSE(shortInput.next(pressure));
    CHECK(pressure == Pressure::CAPACITY_EXCEEDED);
    Fixture shortFrame(peak, eventBytes - 1);
    pressure = Pressure::INVALID_RANGE;
    CHECK_FALSE(shortFrame.next(pressure));
    CHECK(pressure == Pressure::CAPACITY_EXCEEDED);

    Fixture exact(peak, eventBytes);
    const auto baseline = exact.domains.inputBudget().usedBytes();
    {
        cd::RecordByteReservation foreign(exact.domains.input(), 1);
        pressure = Pressure::INVALID_RANGE;
        CHECK_FALSE(exact.next(pressure));
        CHECK(pressure == Pressure::WOULD_BLOCK);
        CHECK(exact.domains.inputBudget().usedBytes() == baseline + 1);
    }
    auto held = exact.next(pressure);
    REQUIRE(held);
    exact.owner = std::unexpected(p::LiveError::INVALID_STATE);
    CHECK(exact.domains.inputBudget().usedBytes() > baseline);
    CHECK(held->records()[0].symbol == SYMBOL);
    held = std::unexpected(p::LiveError::INVALID_STATE);
    CHECK(exact.domains.inputBudget().usedBytes() == *cd::qualifiedRecordControlBytes<cd::RecordByteState>());
}

TEST_CASE("every compact local source event allocation rolls back its physical INPUT") {
    if (!cd::qualifiedRecordControlBytes<cd::RecordByteState>())
        return;

    Fixture fixture(AMPLE);
    const auto baseline = fixture.domains.inputBudget().usedBytes();
    std::size_t ordinal = 0;

    for (;; ++ordinal) {
        auto pressure = Pressure::INVALID_RANGE;
        auto event = [&] {
            source_allocation_test::Fault fault(ordinal);

            return fixture.next(pressure);
        }();

        if (event)
            break;

        REQUIRE(event.error() == p::LiveError::ALLOCATION_FAILURE);
        REQUIRE(fixture.domains.inputBudget().usedBytes() == baseline);
        REQUIRE(ordinal < 16);
    }

    CHECK(ordinal >= 2);
    CHECK(fixture.domains.inputBudget().usedBytes() == baseline);
}
