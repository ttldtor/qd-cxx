// Copyright (c) 2026 ttldtor.
// SPDX-License-Identifier: BSL-1.0
// Standalone CTest executable; no input or files. A failed observation prints its source line and exits nonzero.
#include "../../src/events/market_event_symbols.hpp"
#include "qd/events/analytic_order.hpp"
#include "qd/events/configuration.hpp"
#include "qd/events/derived_order.hpp"
#include "qd/events/greeks.hpp"
#include "qd/events/market_maker.hpp"
#include "qd/events/message.hpp"
#include "qd/events/nuam_order.hpp"
#include "qd/events/nuam_time_and_sale.hpp"
#include "qd/events/nuam_trade.hpp"
#include "qd/events/option_sale.hpp"
#include "qd/events/order.hpp"
#include "qd/events/order_imbalance.hpp"
#include "qd/events/order_source.hpp"
#include "qd/events/otc_markets_order.hpp"
#include "qd/events/profile.hpp"
#include "qd/events/quote.hpp"
#include "qd/events/series.hpp"
#include "qd/events/spread_order.hpp"
#include "qd/events/summary.hpp"
#include "qd/events/text_events.hpp"
#include "qd/events/theo_price.hpp"
#include "qd/events/trade.hpp"
#include "qd/events/trade_eth.hpp"
#include "qd/events/underlying.hpp"
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <memory>
#include <new>
#include <optional>
#include <source_location>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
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
    struct Backing {
        void *pointer = nullptr; ///< Address returned by ordinary operator new.
        std::size_t bytes = 0;   ///< Raw request for this live backing.
    };

    std::array<Backing, 4> backing{}; ///< Up to four simultaneous derived delegates.
    std::size_t liveBytes = 0;        ///< Sum of all currently live observed requests.
    std::size_t totalBytes = 0;       ///< Sum of all successful observed requests.
    std::size_t requests = 0;         ///< Count of ordinary requests, including injected failures.
    std::size_t deletes = 0;          ///< Matched deallocations.
    std::size_t requestBytes = 0;     ///< Most recent raw operator-new argument.
    std::size_t peakBytes = 0;        ///< High-water mark of all simultaneously live backing.
    bool fail = false;                ///< Throw bad_alloc at the first request.
};

thread_local Observation *active = nullptr;

/** @param pointer Malloc-compatible ordinary backing, possibly outside the observation. */
void release(void *pointer) noexcept {
    if (active && pointer) {
        for (auto &block : active->backing) {
            if (block.pointer == pointer) {
                active->liveBytes -= block.bytes;
                block = {};
                ++active->deletes;
                break;
            }
        }
    }

    std::free(pointer);
}

/** Check the peak, request count and raw size before destruction of the DTO.
 * @param sample Live observation.
 * @param price Predicted element bytes per string before allocator-internal alignment.
 * @param count Number of simultaneously live, independently owned symbols.
 */
void checkLive(const Observation &sample, std::optional<std::size_t> price, std::size_t count = 1) {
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
    require(sample.totalBytes == count * raw);
    require(sample.liveBytes == count * raw);
    require(sample.peakBytes == count * raw);
    require(sample.requests == (*price != 0 ? count : 0U));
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
    require(!sample.liveBytes && sample.deletes == sample.requests);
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

constexpr c::SchemaLimits SCHEMA_LIMITS{256, 8192, 32768, 256, 1000000}; ///< Bounds for the default fixture schemas.
constexpr e::MappingLimits MAPPING_LIMITS{512, 2048, 128, 1024, 2048, 256, 65536, 4000000}; ///< Preparation bounds.
constexpr std::size_t VALUE_LIMIT = 10000;                ///< Maximum units/bytes in these small fixtures.
constexpr std::int64_t EVENT_TIME = 42123;                ///< Independent metadata checked after destroying the source.
constexpr std::u16string_view SHORT_SYMBOL = u"A#B&X{k}"; ///< Eight units distinguish GCC range growth from assignment.

/** @return Long exact payload with an uninterpreted source marker, exchange and attributes. */
std::u16string longSymbol() {
    return std::u16string(2049, u'W') + u"#LITERAL&X{k=v}";
}

/** Clone only record zero under the requested name suffix, retaining the field layout and profile.
 * @tparam Factory Default native schema factory.
 * @param factory Supplies event-specific complete declarations.
 * @param suffix Source or regional suffix for the physical record name.
 * @return Validated owning schema for preparation.
 */
template <typename Factory> c::LocalSchema fixtureSchema(Factory factory, std::u16string_view suffix) {
    auto defaults = factory(SCHEMA_LIMITS);
    require(defaults.has_value());
    auto record = defaults->records().front();
    record.name.append(suffix);
    auto schema = c::LocalSchema::create(std::span(&record, 1), SCHEMA_LIMITS, defaults->profile());
    require(schema.has_value());

    return std::move(*schema);
}

/** @param schema One-record fixture schema.
 * @return Canonical zero scalar/absent variable-length payloads in actual schema order.
 */
std::vector<c::FieldValueView> fixtureFields(const c::LocalSchema &schema) {
    std::vector<c::FieldValueView> fields;

    for (const auto &field : schema.records().front().fields) {
        fields.push_back({static_cast<c::SerialFieldType>(field.serialTypeId), 0, {}, {}});
    }

    return fields;
}

/** Select the actual DTO that owns the primary string after projection.
 * @tparam Event Native or derived result type.
 * @param event Complete independently owned result.
 * @return Common Order subobject for OTC, or the event itself.
 */
template <typename Event> const auto &symbolOwner(const Event &event) noexcept {
    if constexpr (std::is_same_v<Event, e::OtcMarketsOrder>) {
        return event.order;
    } else {
        return event;
    }
}

/** Measure one actual mapper and destroy its independent input before inspecting its output.
 * @tparam Project Prepared projection operation.
 * @tparam Inspect Event-specific assertions without allocation.
 * @param project Maps the borrowed physical symbol to an expected owning event.
 * @param inspect Checks any independently expected event-specific properties.
 * @param symbol Input contents, copied to a separately destroyed owner.
 * @param expected Independent oracle for the exact final symbol.
 * @param price Predicted backing for this operation, absent on unqualified profiles.
 * @return Observed peak raw bytes on the qualified profiles, otherwise nullopt.
 */
template <typename Project, typename Inspect>
std::optional<std::size_t> checkProjectedSymbol(Project project, Inspect inspect, std::u16string_view symbol,
                                                std::u16string_view expected, std::optional<std::size_t> price) {
    auto input = std::make_unique<std::u16string>(symbol);

    if (price && *price) {
        Observation failure;
        failure.fail = true;
        active = &failure;
        const auto refused = project(*input);
        active = nullptr;
        require(!refused && refused.error() == e::MappingError::ALLOCATION_FAILURE);
        require(failure.requests == 1 && !failure.liveBytes && failure.deletes == 0);
    }

    Observation sample;
    active = price ? &sample : nullptr;
    {
        const auto result = project(*input);
        require(result.has_value());
        checkLive(sample, price);
        input.reset();
        const auto &owner = symbolOwner(*result);
        require(owner.symbol == expected && owner.eventTime == EVENT_TIME);
        inspect(*result);
    }
    active = nullptr;
    require(!sample.liveBytes && sample.deletes == sample.requests);

    return price ? std::optional(sample.peakBytes) : std::nullopt;
}

/** Check both lengths through a native mapper, including its final DTO moves.
 * @tparam Prepared Native event mapper.
 * @tparam Factory Default schema factory for the event.
 * @param factory Supplies the complete event-specific declarations.
 * @param suffix Physical record-name suffix.
 * @param exchange Expected exchange transformation of the payload, zero for literal copying.
 */
template <typename Prepared, typename Factory>
void checkProjection(Factory factory, std::u16string_view suffix = {}, char16_t exchange = 0) {
    const auto schema = fixtureSchema(factory, suffix);
    const auto prepared = Prepared::prepare(schema, 0, MAPPING_LIMITS);
    require(prepared.has_value());
    const auto fields = fixtureFields(schema);
    const e::BorrowedRecordValueView values{schema.recordContext(0), fields};
    const auto project = [&](std::u16string_view input) {
        if constexpr (requires { prepared->mapView(input, values, VALUE_LIMIT, EVENT_TIME); }) {
            return prepared->mapView(input, values, VALUE_LIMIT, EVENT_TIME);
        } else {
            return prepared->mapView(input, values, {VALUE_LIMIT, VALUE_LIMIT, VALUE_LIMIT}, EVENT_TIME);
        }
    };
    const auto inspect = [](const auto &event) {
        if constexpr (std::is_same_v<Prepared, e::PreparedOrder>) {
            require(event.getSourceId() == e::OrderSource::NTV.id());
            require((static_cast<std::uint64_t>(event.index) >> 32) ==
                    static_cast<std::uint32_t>(e::OrderSource::NTV.id()));
        }
    };
    const auto longInput = longSymbol();
    const auto longExpected = exchange ? std::u16string(2049, u'W') + u"#LITERAL&Q{k=v}" : longInput;
    const auto shortExpected = exchange ? u"A#B&Q{k}" : SHORT_SYMBOL;
    const auto assess = [&](std::u16string_view input, std::u16string_view expected) {
        const auto plan = exchange ? Plan::regional(input, exchange) : Plan::literal(input);

        return checkProjectedSymbol(project, inspect, input, expected, plan.allocatorRequest());
    };
    const auto shortPeak = assess(SHORT_SYMBOL, shortExpected);
    const auto longPeak = assess(longInput, longExpected);

    if (shortPeak && longPeak) {
        const auto &name = schema.records().front().name;
        const std::string printableName(name.begin(), name.end());
        std::printf("native=%s units=%zu,%zu raw-peak=%zu,%zu\n", printableName.c_str(), SHORT_SYMBOL.size(),
                    longInput.size(), *shortPeak, *longPeak);
    }
}

/** Test literal and regional records on the seven native mappers that transform regional payloads.
 * @tparam Prepared Native event mapper.
 * @tparam Factory Default schema factory.
 * @param factory Supplies the native record layout.
 */
template <typename Prepared, typename Factory> void checkBoth(Factory factory) {
    checkProjection<Prepared>(factory);
    checkProjection<Prepared>(factory, u"&Q", u'Q');
}

/** Verify each delegate's independent projection and hold the complete four-Order group simultaneously.
 * @tparam Factory Schema factory for the Quote or MarketMaker physical layout.
 * @param factory Supplies the event-specific declarations.
 * @param kind Explicit physical family for derived projection.
 */
template <typename Factory> void checkDerived(Factory factory, e::DerivedOrderKind kind) {
    const bool quote = kind == e::DerivedOrderKind::QUOTE;
    const auto schema = fixtureSchema(factory, quote ? u"&Q" : u"");
    const auto prepared = e::PreparedDerivedOrder::prepare(schema, 0, kind, MAPPING_LIMITS);
    require(prepared.has_value());
    const auto fields = fixtureFields(schema);
    const e::BorrowedRecordValueView values{schema.recordContext(0), fields};
    using Role = e::DerivedOrderRole;
    constexpr std::array ROLES{Role::BID, Role::ASK, Role::UNITARY_BID, Role::UNITARY_ASK};
    const std::array sources = quote
                                   ? std::array{e::OrderSource::REGIONAL_BID.id(), e::OrderSource::REGIONAL_ASK.id(),
                                                e::OrderSource::REGIONAL.id(), e::OrderSource::REGIONAL.id()}
                                   : std::array{e::OrderSource::AGGREGATE_BID.id(), e::OrderSource::AGGREGATE_ASK.id(),
                                                e::OrderSource::AGGREGATE.id(), e::OrderSource::AGGREGATE.id()};
    const auto project = [&](std::u16string_view symbol, Role role) {
        return prepared->mapView(symbol, values, role, {VALUE_LIMIT, VALUE_LIMIT, VALUE_LIMIT}, EVENT_TIME);
    };
    const auto inspect = [&](const e::Order &order, std::size_t i) {
        const auto index = (static_cast<std::uint64_t>(sources[i]) << 48) |
                           (static_cast<std::uint64_t>(quote ? u'Q' : 0) << 32) |
                           (ROLES[i] == Role::UNITARY_BID ? std::uint64_t{1} << 47 : 0);
        require(order.getSourceId() == sources[i] && static_cast<std::uint64_t>(order.index) == index);
        require(order.eventFlags == (ROLES[i] == Role::UNITARY_BID ? 1 : 0));
    };
    const auto longInput = longSymbol();

    for (auto symbol : {SHORT_SYMBOL, std::u16string_view(longInput)}) {
        const auto price = Plan::literal(symbol).allocatorRequest();

        for (std::size_t i = 0; i < ROLES.size(); ++i) {
            checkProjectedSymbol(
                [&](std::u16string_view input) {
                    return project(input, ROLES[i]);
                },
                [&](const auto &order) {
                    inspect(order, i);
                },
                symbol, symbol, price);
        }

        auto input = std::make_unique<std::u16string>(symbol);
        Observation sample;
        active = price ? &sample : nullptr;
        {
            std::array<std::optional<e::Order>, ROLES.size()> outputs;

            for (std::size_t i = 0; i < ROLES.size(); ++i) {
                auto result = project(*input, ROLES[i]);
                require(result.has_value());
                outputs[i].emplace(std::move(*result));
                checkLive(sample, price, i + 1);
            }

            input.reset();

            for (std::size_t i = 0; i < ROLES.size(); ++i) {
                require(outputs[i]->symbol == symbol && outputs[i]->eventTime == EVENT_TIME);
                inspect(*outputs[i], i);
            }
        }
        active = nullptr;
        require(sample.liveBytes == 0 && sample.requests == sample.deletes);

        if (price) {
            std::printf("derived=%s units=%zu count=%zu allocator-bytes=%zu raw-total=%zu peak=%zu releases=%zu\n",
                        quote ? "Quote" : "MarketMaker", symbol.size(), ROLES.size(), *price * ROLES.size(),
                        sample.totalBytes, sample.peakBytes, sample.deletes);
        }
    }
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
        const auto empty = std::find_if(active->backing.begin(), active->backing.end(), [](const auto &block) {
            return block.pointer == nullptr;
        });
        require(empty != active->backing.end());
        *empty = {pointer, bytes};
        active->liveBytes += bytes;
        active->totalBytes += bytes;
        active->peakBytes = std::max(active->peakBytes, active->liveBytes);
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

    checkProjection<e::PreparedProfile>(e::defaultProfileSchema);
    checkProjection<e::PreparedTextMessage>(e::defaultTextMessageSchema);
    checkProjection<e::PreparedTextConfiguration>(e::defaultTextConfigurationSchema);
    checkProjection<e::PreparedMessage>(e::defaultMessageSchema);
    checkProjection<e::PreparedConfiguration>(e::defaultConfigurationSchema);
    checkProjection<e::PreparedOrder>(e::defaultOrderSchema, u"#NTV");
    checkProjection<e::PreparedNuamOrder>(e::defaultNuamOrderSchema);
    checkProjection<e::PreparedOtcMarketsOrder>(e::defaultOtcMarketsOrderSchema);
    checkProjection<e::PreparedSpreadOrder>(e::defaultSpreadOrderSchema);
    checkProjection<e::PreparedAnalyticOrder>(e::defaultAnalyticOrderSchema);
    checkProjection<e::PreparedOrderImbalance>(e::defaultOrderImbalanceSchema);
    checkProjection<e::PreparedMarketMaker>(e::defaultMarketMakerSchema);
    checkProjection<e::PreparedSeries>(e::defaultSeriesSchema);
    checkProjection<e::PreparedGreeks>(e::defaultGreeksSchema);
    checkProjection<e::PreparedUnderlying>(e::defaultUnderlyingSchema);
    checkProjection<e::PreparedTheoPrice>(e::defaultTheoPriceSchema);
    checkProjection<e::PreparedOptionSale>(e::defaultOptionSaleSchema);
    checkDerived(e::defaultQuoteSchema, e::DerivedOrderKind::QUOTE);
    checkDerived(e::defaultMarketMakerSchema, e::DerivedOrderKind::MARKET_MAKER);

    return EXIT_SUCCESS;
}
