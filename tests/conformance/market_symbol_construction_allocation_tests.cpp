// Copyright (c) 2026 ttldtor.
// SPDX-License-Identifier: BSL-1.0
// Standalone CTest executable; no input or files. A failed observation prints its source line and exits nonzero.
#include "../../src/events/market_event_symbols.hpp"
#include "qd/events/nuam_time_and_sale.hpp"
#include "qd/events/nuam_trade.hpp"
#include "qd/events/quote.hpp"
#include "qd/events/summary.hpp"
#include "qd/events/trade.hpp"
#include "qd/events/trade_eth.hpp"
#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <memory>
#include <new>
#include <source_location>
#include <utility>
#include <vector>

namespace {
namespace c = org::ttldtor::qdcxx::core;
namespace e = org::ttldtor::qdcxx::events;
namespace d = e::market_symbols::detail;
using Plan = d::BorrowedMarketSymbolConstruction;

/** Exit at the failed check without allocating through the observer.
 * @param condition Result of the invariant under test.
 * @param location Call site printed on failure.
 */
void require(bool condition, std::source_location location = std::source_location::current()) {
    if (!condition) {
        std::fprintf(stderr, "market symbol allocation check failed on line %u\n", location.line());
        std::exit(EXIT_FAILURE);
    }
}

/** The measured operations run synchronously; instrumentation itself never allocates. */
struct Observation {
    void *live = nullptr;         ///< Sole live backing; any overlap is an immediate failure.
    std::size_t requests = 0;     ///< Count of ordinary requests, including injected failures.
    std::size_t deletes = 0;      ///< Matched deallocations.
    std::size_t requestBytes = 0; ///< Most recent raw operator-new argument.
    std::size_t peakBytes = 0;    ///< Maximum simultaneous backing, in raw bytes.
    bool fail = false;            ///< Throw bad_alloc at the first request.
};

thread_local Observation *active = nullptr;

/** @param pointer Malloc-compatible ordinary backing, possibly outside the observation. */
void release(void *pointer) noexcept {
    if (active && pointer && pointer == active->live) {
        active->live = nullptr;
        ++active->deletes;
    }

    std::free(pointer);
}

/** Check the peak, request count and raw size before destruction of the DTO.
 * @param sample Live observation.
 * @param price Predicted element bytes before allocator-internal alignment.
 */
void checkLive(const Observation &sample, std::optional<std::size_t> price) {
    if (!price) {
        return;
    }

    std::size_t raw = *price;
#if defined(_MSC_VER) && defined(_M_X64)
    // xmemory adds space for the original pointer and alignment only for large allocations.
    constexpr std::size_t LARGE_REQUEST = 4096;
    constexpr std::size_t ALIGNMENT_OVERHEAD = 31 + sizeof(void *);

    if (raw >= LARGE_REQUEST) {
        raw += ALIGNMENT_OVERHEAD;
    }

#endif
    require(sample.requestBytes == raw);
    require(sample.peakBytes == raw);
    require(sample.requests == (*price != 0 ? 1U : 0U));
    require((sample.live != nullptr) == (*price != 0));
    require(sample.deletes == 0);
}

/** Observe both planning and construction, with all expected strings and input storage already prepared.
 * @tparam Create Nullary construction factory.
 * @param create Builds a plan from still-live input.
 * @param expected Independent oracle for presence and exact output.
 */
template <typename Create> void checkPlan(Create create, std::optional<std::u16string_view> expected) {
    Observation sample;
    active = &sample;
    std::optional<Plan> initial(create());
    const auto final = std::move(*initial);
    initial.reset();
    const auto price = final.allocatorRequest();
    require(sample.requests == 0);
    require(final.units() == (expected ? expected->size() : 0));
    active = price ? &sample : nullptr;

    {
        auto result = final.materializeOptional();
        require(result.has_value() == expected.has_value());
        require(!result || *result == *expected);
        checkLive(sample, price);
    }
    require(!sample.live && sample.deletes == sample.requests);
    active = nullptr;

    if (price && expected && (expected->size() == 8 || expected->size() == 2047 || expected->size() == 2048)) {
        std::printf("units=%zu price=%zu raw=%zu peak=%zu allocations=%zu releases=%zu\n", expected->size(), *price,
                    sample.requestBytes, sample.peakBytes, sample.requests, sample.deletes);
    }
}

/** Cross SSO, capacity rounding, large-allocation and checked arithmetic boundaries. */
void checkBoundaries() {
    constexpr std::array<std::size_t, 24> LENGTHS{0,  1,  2,  6,  7,  8,    9,    10,   13,   14,   15,   16,
                                                  17, 30, 31, 32, 33, 2039, 2040, 2041, 2046, 2047, 2048, 8193};

    for (auto size : LENGTHS) {
        const std::u16string plain(size, u'Z');
        checkPlan(
            [&] {
                return Plan::literal(plain);
            },
            plain);

        if (size >= 2) {
            const std::u16string base(size - 2, u'Z');
            const auto expected = base + u"&A";
            checkPlan(
                [&] {
                    return Plan::regional(base, u'A');
                },
                expected);
        }
    }

    constexpr auto MAX = std::numeric_limits<std::size_t>::max();
    require(d::checkedSymbolUnits(MAX, 0, 0) == MAX);
    require(!d::checkedSymbolUnits(MAX, 0, 1));
    require(!d::checkedSymbolUnits(MAX - 1, u'A', 0));
    require(d::checkedSymbolUnits(MAX - 3, u'Q', 1) == MAX);
    const auto maxUnits = std::u16string{}.max_size();

    for (auto builder : {d::SymbolBuilder::RANGE, d::SymbolBuilder::RESERVED_PARTS}) {
        require(!d::symbolAllocatorRequest(maxUnits + 1, builder));

        if (d::symbolAllocatorRequest(0, builder)) {
            require(d::symbolAllocatorRequest(maxUnits, builder) == (maxUnits + 1) * sizeof(char16_t));
        }
    }

#if defined(_M_X64) && _MSC_VER == 1942 && defined(_DLL) && defined(NDEBUG) && !defined(_DEBUG) &&                     \
    !defined(__clang__) && _ITERATOR_DEBUG_LEVEL == 0 && _MSVC_STL_UPDATE == 202408L
    require(d::symbolAllocatorRequest(8, d::SymbolBuilder::RANGE) == 32);
    require(d::symbolAllocatorRequest(8, d::SymbolBuilder::RESERVED_PARTS) == 32);
#elif defined(__linux__) && defined(__x86_64__) && __SIZEOF_SIZE_T__ == 8 && __GNUC__ == 13 && __GNUC_MINOR__ == 3 &&  \
    __GLIBCXX__ == 20240904 && _GLIBCXX_USE_CXX11_ABI && !defined(_GLIBCXX_DEBUG) && !defined(__clang__)
    require(d::symbolAllocatorRequest(8, d::SymbolBuilder::RANGE) == 18);
    require(d::symbolAllocatorRequest(8, d::SymbolBuilder::RESERVED_PARTS) == 30);
#else
    require(!d::symbolAllocatorRequest(0, d::SymbolBuilder::RANGE));
#endif
}

/** Compare nulls, attributes, exact code units and ownership after destroying source strings. */
void checkSymbols() {
    checkPlan(
        [] {
            return Plan::literal(std::nullopt);
        },
        std::nullopt);
    checkPlan(
        [] {
            return Plan::literal(u"");
        },
        u"");
    checkPlan(
        [] {
            return Plan::regional(std::nullopt, 0);
        },
        std::nullopt);
    checkPlan(
        [] {
            return Plan::regional(std::nullopt, u'Q');
        },
        u"&Q");
    checkPlan(
        [] {
            return Plan::replaceBase(u"ABC", std::nullopt);
        },
        std::nullopt);
    checkPlan(
        [] {
            return Plan::replaceBase(u"ABC", u"");
        },
        u"");
    checkPlan(
        [] {
            return Plan::replaceBase(u"ABC&X{k=v}", std::nullopt);
        },
        u"null&X{k=v}");
    checkPlan(
        [] {
            return Plan::replaceBase(u"ABC&X{k=v}", u"");
        },
        u"&X{k=v}");
    checkPlan(
        [] {
            return Plan::regional(u"B#SOURCE&X{k=v}", u'Y');
        },
        u"B#SOURCE&Y{k=v}");
    checkPlan(
        [] {
            return Plan::regional(u"B#SOURCE&X{k=v}", 0);
        },
        u"B#SOURCE{k=v}");
    checkPlan(
        [] {
            return Plan::base(u"B#SOURCE&X{k=v}");
        },
        u"B#SOURCE");
    checkPlan(
        [] {
            return Plan::literal(u"B#SOURCE&X{k=v}");
        },
        u"B#SOURCE&X{k=v}");

    const std::u16string input{u'P', 0, 0xd800, 0xdc01, 0xdcff, u'{', u'=', u'}'};
    const std::u16string expected{u'P', 0, 0xd800, 0xdc01, 0xdcff, u'&', 0xd801, u'{', u'=', u'}'};
    checkPlan(
        [&] {
            return Plan::regional(input, 0xd801);
        },
        expected);
    auto retained = [] {
        std::u16string prefix(300, u'W');
        std::u16string replacement(240, u'R');

        return Plan::replaceBase(prefix + u"&Q{x}", replacement).materialize();
    }();
    require(retained == std::u16string(240, u'R') + u"&Q{x}");
}

/** Use real mapper/DTO moves for each native kind, with absent optional text and a separately owned input.
 * @tparam Prepared Native event mapper.
 * @tparam SchemaFactory Default schema factory for the event.
 * @param schemaFactory Supplies complete validated fields for this mapper.
 * @param recordSuffix Exact physical record-name suffix appended for this fixture.
 * @param exchange Expected regional code, or zero for literal copying.
 */
template <typename Prepared, typename SchemaFactory>
void checkProjection(SchemaFactory schemaFactory, std::u16string_view recordSuffix, char16_t exchange) {
    constexpr c::SchemaLimits SCHEMA{256, 8192, 32768, 256, 1000000};
    constexpr e::MappingLimits MAPPING{512, 2048, 128, 1024, 2048, 256, 65536, 4000000};
    auto defaults = schemaFactory(SCHEMA);
    require(defaults.has_value());
    auto record = defaults->records().front();
    record.name.append(recordSuffix);
    auto schema = c::LocalSchema::create(std::span(&record, 1), SCHEMA, defaults->profile());
    require(schema.has_value());
    const auto prepared = Prepared::prepare(*schema, 0, MAPPING);
    require(prepared.has_value());
    std::vector<c::FieldValueView> fields;

    for (const auto &field : record.fields) {
        fields.push_back({static_cast<c::SerialFieldType>(field.serialTypeId), 0, {}, {}});
    }

    const e::BorrowedRecordValueView values{schema->recordContext(0), fields};
    const auto project = [&](std::u16string_view input) {
        constexpr std::size_t LIMIT = 10000;
        constexpr std::int64_t EVENT_TIME = 42123;

        if constexpr (requires { prepared->mapView(input, values, LIMIT, EVENT_TIME); }) {
            return prepared->mapView(input, values, LIMIT, EVENT_TIME);
        } else {
            return prepared->mapView(input, values, {LIMIT, LIMIT, LIMIT}, EVENT_TIME);
        }
    };
    auto input = std::make_unique<std::u16string>(2049, u'W');
    input->append(u"#LITERAL&X{k=v}");
    const auto expected = std::u16string(2049, u'W') + (exchange ? u"#LITERAL&Q{k=v}" : u"#LITERAL&X{k=v}");
    const auto plan = Plan::forProjection(*input, exchange, 10000);
    require(plan.has_value());
    const auto price = plan->allocatorRequest();

    if (!price) {
        const auto result = project(*input);
        input.reset();
        require(result && result->symbol == expected);

        return;
    }

    Observation failure;
    failure.fail = true;
    active = &failure;
    const auto refused = project(*input);
    active = nullptr;
    require(!refused && refused.error() == e::MappingError::ALLOCATION_FAILURE);
    require(failure.requests == 1 && !failure.live && failure.deletes == 0);
    Observation sample;
    active = &sample;
    {
        const auto result = project(*input);
        require(result.has_value());
        checkLive(sample, price);
        input.reset();
        require(result->symbol == expected && result->eventTime == 42123);
    }
    active = nullptr;
    require(!sample.live && sample.deletes == sample.requests);
}

/** Test literal and regional record names with the same payload symbol.
 * @tparam Prepared Native event mapper.
 * @tparam SchemaFactory Event-specific default schema factory.
 * @param schemaFactory Supplies complete native schema declarations.
 */
template <typename Prepared, typename SchemaFactory> void checkBoth(SchemaFactory schemaFactory) {
    checkProjection<Prepared>(schemaFactory, u"", 0);
    checkProjection<Prepared>(schemaFactory, u"&Q", u'Q');
}
} // namespace

/** @param bytes Raw ordinary allocation request.
 * @return Malloc-compatible storage recorded while the observer is active.
 * @throws std::bad_alloc Injected or underlying allocation failure.
 */
void *operator new(std::size_t bytes) {
    if (active) {
        ++active->requests;
        active->requestBytes = bytes;

        if (active->fail) {
            throw std::bad_alloc();
        }
    }

    auto *pointer = std::malloc(bytes ? bytes : 1);

    if (!pointer) {
        throw std::bad_alloc();
    }

    if (active) {
        require(!active->live);
        active->live = pointer;
        active->peakBytes = std::max(active->peakBytes, bytes);
    }

    return pointer;
}

/** @param bytes Raw array request.
 * @return Storage from the ordinary allocation observer.
 * @throws std::bad_alloc Injected or underlying allocation failure.
 */
void *operator new[](std::size_t bytes) {
    return ::operator new(bytes);
}

/** @param pointer Matching ordinary backing. */
void operator delete(void *pointer) noexcept {
    release(pointer);
}

/** @param pointer Matching ordinary backing. */
void operator delete(void *pointer, std::size_t) noexcept {
    release(pointer);
}

/** @param pointer Matching array backing. */
void operator delete[](void *pointer) noexcept {
    release(pointer);
}

/** @param pointer Matching array backing. */
void operator delete[](void *pointer, std::size_t) noexcept {
    release(pointer);
}

/** @return Zero when all semantic and selected-profile allocation checks pass. */
int main() {
    checkBoundaries();
    checkSymbols();
    checkBoth<e::PreparedQuote>(e::defaultQuoteSchema);
    checkBoth<e::PreparedSummary>(e::defaultSummarySchema);
    checkBoth<e::PreparedTrade>(e::defaultTradeSchema);
    checkBoth<e::PreparedTradeETH>(e::defaultTradeETHSchema);
    checkBoth<e::PreparedNuamTrade>(e::defaultNuamTradeSchema);
    checkBoth<e::PreparedTimeAndSale>(e::defaultTimeAndSaleSchema);
    checkBoth<e::PreparedNuamTimeAndSale>(e::defaultNuamTimeAndSaleSchema);

    return EXIT_SUCCESS;
}
