// Copyright (c) 2026 ttldtor.
// SPDX-License-Identifier: BSL-1.0
// Standalone CTest executable; no input or files. A failed observation prints its source line and exits nonzero.
#include "../../src/events/market_event_symbols.hpp"
#include "../../src/events/owned_event_fields.hpp"
#include "../../src/events/receiver_projection_fields.hpp"
#include "qd/events/analytic_order.hpp"
#include "qd/events/configuration.hpp"
#include "qd/events/derived_order.hpp"
#include "qd/events/event_flags.hpp"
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
#include "qd/events/short_string.hpp"
#include "qd/events/spread_order.hpp"
#include "qd/events/summary.hpp"
#include "qd/events/text_events.hpp"
#include "qd/events/theo_price.hpp"
#include "qd/events/trade.hpp"
#include "qd/events/trade_eth.hpp"
#include "qd/events/underlying.hpp"
#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <initializer_list>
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
namespace owned = e::detail::owned_fields;
using Plan = d::BorrowedMarketSymbolConstruction;
using Price = e::detail::ProjectionFieldAccess;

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

    static constexpr std::size_t MAX_BACKINGS = 8; ///< Four derived delegates, each with a symbol and maker.
    std::array<Backing, MAX_BACKINGS> backing{};
    std::array<std::size_t, MAX_BACKINGS> requested{}; ///< Raw ordinary requests in issue order.
    std::size_t liveBytes = 0;                         ///< Sum of all currently live observed requests.
    std::size_t totalBytes = 0;                        ///< Sum of all successful observed requests.
    std::size_t requests = 0;                          ///< Count of ordinary requests, including injected failures.
    std::size_t deletes = 0;                           ///< Matched deallocations.
    std::size_t requestBytes = 0;                      ///< Most recent raw operator-new argument.
    std::size_t peakBytes = 0;                         ///< High-water mark of all simultaneously live backing.
    std::size_t failAt = 0;                            ///< One-based ordinal at which to inject bad_alloc, or zero.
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

/** @param raw STL allocator element bytes.
 * @return Actual ordinary operator-new argument on the qualified native profile.
 */
std::size_t rawRequest(std::size_t raw) {
#if defined(_MSC_VER) && defined(_M_X64)
    // xmemory adds space for the original pointer and alignment only for large allocations.
    constexpr std::size_t LARGE_REQUEST = 4096;
    constexpr std::size_t ALIGNMENT_OVERHEAD = 31 + sizeof(void *);

    if (raw >= LARGE_REQUEST) {
        raw += ALIGNMENT_OVERHEAD;
    }

#endif

    return raw;
}

/** @tparam Compute Synchronous real price operation.
 * @param compute Validates and prices while the first allocation is armed to fail.
 * @return The mapper price or structured refusal, with zero allocation attempts.
 */
template <class Compute> e::detail::ProjectionFieldPrice noAllocationPrice(Compute compute) {
    Observation observation;
    observation.failAt = 1;
    const auto previous = std::exchange(active, &observation);
    const auto price = compute();
    active = previous;
    require(observation.requests == 0);

    return price;
}

/** @param price Actual mapper field price.
 * @param expected Element bytes independently compared with raw live backing, or unknown ABI.
 */
void checkFieldPrice(const e::detail::ProjectionFieldPrice &price, std::optional<std::size_t> expected) {
    if (expected) {
        require(price && *price == *expected);
    } else {
        require(!price && price.error() == e::detail::ProjectionFieldFailure{
                                               e::detail::ProjectionPricingError::UNSUPPORTED_PROFILE});
    }
}

/** @param mapped Ordinary complete mapper result.
 * @param price Corresponding field price using the same borrowed input.
 * @param error Expected first mapping refusal, independent of allocator geometry.
 */
void checkMappingFailure(const auto &mapped, const e::detail::ProjectionFieldPrice &price, e::MappingError error) {
    require(!mapped && mapped.error() == error);
    require(!price && price.error() == e::detail::ProjectionFieldFailure{error});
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

    const auto raw = rawRequest(*price);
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

/** Convert fixture record names, which are constrained to ASCII, for diagnostic output.
 * @param name Exact schema record name.
 * @return Printable identifier.
 */
std::string fixtureName(std::u16string_view name) {
    std::string result;
    result.reserve(name.size());

    for (const auto unit : name) {
        require(unit <= 0x7f);
        result.push_back(static_cast<char>(unit));
    }

    return result;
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
        failure.failAt = 1;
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
    const auto limits = [&](std::size_t maximum) {
        if constexpr (std::is_same_v<Prepared, e::PreparedMessage> ||
                      std::is_same_v<Prepared, e::PreparedConfiguration>) {
            return e::AttachmentEventLimits{maximum, maximum, maximum};
        } else if constexpr (requires { prepared->mapView(SHORT_SYMBOL, values, VALUE_LIMIT, EVENT_TIME); }) {
            return maximum;
        } else {
            return e::EventValueLimits{maximum, maximum, maximum};
        }
    };
    const auto failure = [&](e::BorrowedRecordValueView invalid, e::MappingError error) {
        const auto price = noAllocationPrice([&] {
            return Price::price(*prepared, SHORT_SYMBOL, invalid, limits(0), EVENT_TIME);
        });
        checkMappingFailure(prepared->mapView(SHORT_SYMBOL, invalid, limits(0), EVENT_TIME), price, error);
    };
    failure({{}, {}}, e::MappingError::WRONG_CONTEXT);
    failure({schema.recordContext(0), {}}, e::MappingError::INVALID_VALUES);
    failure(values, e::MappingError::RESOURCE_LIMIT);

    if constexpr (requires { prepared->mapView(SHORT_SYMBOL, values, limits(VALUE_LIMIT), EVENT_TIME, 0, 0); }) {
        const auto flags = e::indexed_event_flags::REMOVE_EVENT;
        const auto remove = [&](e::BorrowedRecordValueView data, std::int32_t actualFlags, std::int64_t time,
                                std::optional<e::MappingError> error) {
            const auto price = noAllocationPrice([&] {
                return Price::price(*prepared, SHORT_SYMBOL, data, limits(VALUE_LIMIT), EVENT_TIME, actualFlags, time);
            });
            const auto mapped =
                prepared->mapView(SHORT_SYMBOL, data, limits(VALUE_LIMIT), EVENT_TIME, actualFlags, time);

            if (error) {
                checkMappingFailure(mapped, price, *error);
            } else {
                const auto primary = exchange ? Plan::regional(SHORT_SYMBOL, exchange) : Plan::literal(SHORT_SYMBOL);
                require(mapped.has_value());
                checkFieldPrice(price, primary.allocatorRequest());
            }
        };
        remove({{}, {}}, 0, 0, e::MappingError::INVALID_INPUT);
        remove({{}, {}}, flags, 0, e::MappingError::WRONG_CONTEXT);
        remove(values, flags, 1, e::MappingError::INVALID_VALUES);
        remove(values, flags, 0, {});
    }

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

        const auto price = noAllocationPrice([&] {
            return Price::price(*prepared, input, values, limits(VALUE_LIMIT), EVENT_TIME);
        });
        checkFieldPrice(price, plan.allocatorRequest());

        return checkProjectedSymbol(project, inspect, input, expected, plan.allocatorRequest());
    };
    const auto shortPeak = assess(SHORT_SYMBOL, shortExpected);
    const auto longPeak = assess(longInput, longExpected);

    if (shortPeak && longPeak) {
        const auto &name = schema.records().front().name;
        const auto printableName = fixtureName(name);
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
    const e::EventValueLimits limits{VALUE_LIMIT, VALUE_LIMIT, VALUE_LIMIT};
    const auto checkDerivedRow = [&](e::BorrowedRecordValueView data, Role role, e::EventValueLimits bounds,
                                     std::int32_t flags, std::optional<std::int64_t> rawTime,
                                     std::optional<e::MappingError> error) {
        const auto price = noAllocationPrice([&] {
            return Price::price(*prepared, SHORT_SYMBOL, data, role, bounds, EVENT_TIME, flags, rawTime);
        });
        const auto mapped = prepared->mapView(SHORT_SYMBOL, data, role, bounds, EVENT_TIME, flags, rawTime);

        if (error) {
            checkMappingFailure(mapped, price, *error);
        } else {
            require(mapped.has_value());
            checkFieldPrice(price, Plan::literal(SHORT_SYMBOL).allocatorRequest());
        }
    };
    checkDerivedRow({{}, {}}, static_cast<Role>(-1), {}, 0, 0, e::MappingError::INVALID_INPUT);
    checkDerivedRow({{}, {}}, Role::BID, {}, 0, {}, e::MappingError::WRONG_CONTEXT);
    checkDerivedRow({schema.recordContext(0), {}}, Role::ASK, {}, 0, {}, e::MappingError::INVALID_VALUES);
    checkDerivedRow(values, Role::BID, {}, 0, {}, e::MappingError::RESOURCE_LIMIT);
    checkDerivedRow(values, Role::BID, limits, 0, 0, e::MappingError::INVALID_INPUT);
    const auto remove = e::indexed_event_flags::REMOVE_EVENT;

    if (quote) {
        checkDerivedRow(values, Role::BID, limits, remove, 0, e::MappingError::INVALID_INPUT);
    } else {
        checkDerivedRow(values, Role::BID, limits, remove, 0, {});
        checkDerivedRow(values, Role::BID, limits, remove, 1, e::MappingError::INVALID_VALUES);
        auto invalidExchange = fields;
        const auto layout = std::get<c::IndexedTimePairInt32>(*schema.records().front().indexedTimeLayout);
        invalidExchange[layout.firstField].raw = 128;
        checkDerivedRow({schema.recordContext(0), invalidExchange}, Role::BID, {}, 0, {},
                        e::MappingError::INVALID_VALUES);
    }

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

using NullableText = std::optional<std::u16string>;
enum class InputState { ABSENT, EMPTY, MIXED, LONG };
enum class FieldRole { TEXT, PACKED, IGNORED_MAKER, BYTES };

struct FieldCase {
    std::u16string_view key;
    FieldRole role;
};

/** Independent expected data and allocation order for one complete DTO fixture. */
struct ExpectedFields {
    std::vector<NullableText> texts;
    std::optional<std::vector<std::byte>> bytes;
    std::vector<std::size_t> requests;
    std::size_t allocatorBytes = 0;
    std::u16string symbol = longSymbol();

    /** @param elementBytes Allocator request; unqualified profiles only check the semantic result. */
    void add(std::optional<std::size_t> elementBytes) {
        if (elementBytes && *elementBytes) {
            allocatorBytes += *elementBytes;
            requests.push_back(rawRequest(*elementBytes));
        }
    }
};

/** Own all source payloads and expose either production view form, without rebuilding the DTO. */
struct FieldInput {
    std::u16string symbol;
    std::vector<c::FieldValue> fields;
    std::vector<c::FieldValueView> views;

    void borrow() {
        for (const auto &field : fields) {
            views.push_back({field.type, field.raw, field.units, field.bytes});
        }
    }
};

/** @param record Complete physical record with validated property keys.
 * @param key Exact mapped key.
 * @return Position in the physical values, or exit on a broken fixture.
 */
std::size_t fieldIndex(const c::LocalRecord &record, std::u16string_view key) {
    const auto found = std::ranges::find(record.lookups, key, &c::FieldLookup::name);
    require(found != record.lookups.end());

    return found->fieldId;
}

/** Populate independent expected values and source owners. Allocation predictions follow actual construction order.
 * @param record Physical layout.
 * @param cases Event-specific selected fields in output order.
 * @param state Null, empty, SSO/non-SSO mix or all long payloads.
 * @param expected Independently retained reference values.
 * @return Owned source released while the projected DTO is still live.
 */
FieldInput fieldInput(const c::LocalRecord &record, std::span<const FieldCase> cases, InputState state,
                      ExpectedFields &expected) {
    const auto profile = owned::buildProfile();
    const bool attachment = cases.front().role == FieldRole::BYTES;
    const auto primary = owned::textRequest(profile, expected.symbol.size());

    if (!attachment) {
        expected.add(primary);
    }

    FieldInput input{expected.symbol};

    for (const auto &field : record.fields) {
        input.fields.push_back({static_cast<c::SerialFieldType>(field.serialTypeId), 0, {}, {}});
    }

    for (const auto &[key, role] : cases) {
        auto &value = input.fields[fieldIndex(record, key)];

        if (role == FieldRole::BYTES) {
            if (state != InputState::ABSENT) {
                const std::size_t count = state == InputState::EMPTY ? 0 : state == InputState::MIXED ? 4095 : 4097;
                expected.bytes.emplace(count, std::byte{0x5a});
                value.bytes = expected.bytes;
            }

            expected.add(owned::byteRequest(profile, expected.bytes ? expected.bytes->size() : 0));
            continue;
        }

        NullableText text;

        if (role == FieldRole::IGNORED_MAKER) {
            value.raw = -1;
        } else if (role == FieldRole::PACKED) {
            if (state == InputState::LONG) {
                value.raw = -1;
                text.emplace(8, u'\xff');
            } else if (state == InputState::MIXED) {
                value.raw = 0x410042;
                text = u"AB";
            }
        } else if (state != InputState::ABSENT) {
            if (state == InputState::EMPTY) {
                text.emplace();
            } else {
                const auto ordinal = expected.texts.size();
                const auto count = state == InputState::MIXED && ordinal % 2 == 0 ? 4U : 2051U + ordinal * 19U;
                text.emplace(count, static_cast<char16_t>(u'A' + ordinal));
                (*text)[0] = 0;
                (*text)[1] = 0xd801;
                (*text)[2] = 0xdcff;
                text->back() = 0xd802;
            }

            value.units = text;
        }

        expected.add(owned::textRequest(profile, text ? text->size() : 0));
        expected.texts.push_back(std::move(text));
    }

    if (attachment) {
        expected.add(primary);
    }

    return input;
}

/** Verify every retained backing, its exact raw request and first/last simultaneous occupancy.
 * @param observed Active observer after the last field has been materialized.
 * @param expected Nonzero raw requests in construction order.
 */
void checkTrace(const Observation &observed, std::span<const std::size_t> expected) {
    require(observed.requests == expected.size() && observed.deletes == 0);
    std::size_t total = 0;

    for (std::size_t i = 0; i < expected.size(); ++i) {
        require(observed.requested[i] == expected[i]);
        require(observed.backing[i].pointer && observed.backing[i].bytes == expected[i]);
        total += expected[i];
    }

    require(observed.totalBytes == total && observed.peakBytes == total && observed.liveBytes == total);
}

/** Check each failing allocation and the independently owned successful result.
 * @tparam Project Native mapper operation.
 * @tparam GetTexts Returns pointers to final nullable fields in construction order.
 * @param project Maps either owning or borrowed input.
 * @param getTexts Selects the actual destination fields.
 * @param input Sole source owner, destroyed before result inspection.
 * @param expected Independently retained output and allocation sequence.
 * @return Observed peak bytes on qualified profiles, zero for an unmetered call.
 */
template <typename Project, typename GetTexts>
std::size_t checkFields(Project project, GetTexts getTexts, FieldInput input, const ExpectedFields &expected) {
    input.borrow();
    const bool qualified = owned::buildProfile() != owned::Profile::UNKNOWN;

    if (qualified) {
        for (std::size_t ordinal = 1; ordinal <= expected.requests.size(); ++ordinal) {
            Observation failed;
            failed.failAt = ordinal;
            active = &failed;
            const auto refused = project(input);
            active = nullptr;
            require(!refused && refused.error() == e::MappingError::ALLOCATION_FAILURE);
            require(failed.requests == ordinal && failed.deletes == ordinal - 1 && failed.liveBytes == 0);
            require(
                std::equal(expected.requests.begin(), expected.requests.begin() + ordinal, failed.requested.begin()));
        }
    }

    Observation observation;
    active = qualified ? &observation : nullptr;
    {
        const auto result = project(input);
        require(result.has_value());

        if (qualified) {
            checkTrace(observation, expected.requests);
        }

        input = {};
        const auto &owner = symbolOwner(*result);
        require(owner.symbol == expected.symbol && owner.eventTime == EVENT_TIME);
        const auto actual = getTexts(*result);
        require(actual.size() == expected.texts.size());

        for (std::size_t i = 0; i < actual.size(); ++i) {
            require(*actual[i] == expected.texts[i]);
        }

        if constexpr (requires { result->attachment; }) {
            const auto body = result->attachment.bytes();
            require(result->attachment.wireKind() == c::SerialFieldType::SERIAL_OBJECT);
            require(body.has_value() == expected.bytes.has_value());
            require(!body || std::ranges::equal(*body, *expected.bytes));
        }
    }
    active = nullptr;
    require(observation.requests == observation.deletes && observation.liveBytes == 0);

    return observation.peakBytes;
}

/** Exercise both owning and borrowed native projections across all presence and backing combinations.
 * @tparam Prepared Concrete native mapper.
 * @tparam Factory Default event-specific schema factory.
 * @tparam GetTexts Selects nullable output fields in their construction order.
 * @param factory Builds the real schema.
 * @param cases Exact selected keys, including intentionally ignored projected fields.
 * @param getTexts Selects the actual output members.
 */
template <typename Prepared, typename Factory, typename GetTexts>
void secondaryCases(Factory factory, std::initializer_list<FieldCase> cases, GetTexts getTexts) {
    constexpr std::size_t TOTAL_LIMIT = 20000;
    auto schema = fixtureSchema(factory, {});

    auto record = schema.records().front();

    for (const auto &[key, role] : cases) {
        if (std::ranges::find(record.lookups, key, &c::FieldLookup::name) == record.lookups.end()) {
            // Some default records omit supported optional fields; include them in this real physical layout.
            require(role == FieldRole::TEXT || role == FieldRole::IGNORED_MAKER);
            const auto type =
                role == FieldRole::TEXT ? c::SerialFieldType::UTF_CHAR_ARRAY : c::SerialFieldType::SHORT_STRING;
            record.lookups.push_back({std::u16string(key), record.fields.size()});
            record.fields.push_back({std::to_underlying(type)});
        }
    }

    // Move real property positions while leaving the two retained physical time slots intact.
    if (record.fields.size() > 3) {
        std::reverse(record.fields.begin() + 2, record.fields.end());

        for (auto &lookup : record.lookups) {
            if (lookup.fieldId >= 2) {
                lookup.fieldId = record.fields.size() + 1 - lookup.fieldId;
            }
        }
    }

    auto complete = c::LocalSchema::create(std::span(&record, 1), SCHEMA_LIMITS, schema.profile());
    require(complete.has_value());
    schema = std::move(*complete);
    const auto prepared = Prepared::prepare(schema, 0, MAPPING_LIMITS);
    require(prepared.has_value());

    for (const auto state : {InputState::ABSENT, InputState::EMPTY, InputState::MIXED, InputState::LONG}) {
        for (bool useViews : {false, true}) {
            ExpectedFields expected;
            auto input = fieldInput(schema.records().front(), cases, state, expected);
            auto pricedInput = input;
            pricedInput.borrow();
            const auto price = noAllocationPrice([&] {
                return Price::price(*prepared, pricedInput.symbol, {schema.recordContext(0), pricedInput.views},
                                    {VALUE_LIMIT, VALUE_LIMIT, TOTAL_LIMIT}, EVENT_TIME);
            });
            checkFieldPrice(price, owned::buildProfile() == owned::Profile::UNKNOWN
                                       ? std::nullopt
                                       : std::optional(expected.allocatorBytes));
            const auto map = [&](const FieldInput &source, std::size_t secondaryLimit) {
                if (useViews) {
                    return prepared->mapView(source.symbol, {schema.recordContext(0), source.views},
                                             {VALUE_LIMIT, secondaryLimit, TOTAL_LIMIT}, EVENT_TIME);
                }

                return prepared->map(source.symbol, {schema.recordContext(0), source.fields},
                                     {VALUE_LIMIT, secondaryLimit, TOTAL_LIMIT}, EVENT_TIME);
            };

            if (state == InputState::LONG) {
                // A zero secondary limit rejects a complete real record before its primary or body can allocate.
                auto denied = input;
                denied.borrow();
                Observation meter;
                meter.failAt = 1;
                active = owned::buildProfile() == owned::Profile::UNKNOWN ? nullptr : &meter;
                const auto refused = map(denied, 0);
                active = nullptr;
                const auto deniedPrice = noAllocationPrice([&] {
                    return Price::price(*prepared, denied.symbol, {schema.recordContext(0), denied.views},
                                        {VALUE_LIMIT, 0, TOTAL_LIMIT}, EVENT_TIME);
                });
                checkMappingFailure(refused, deniedPrice, e::MappingError::RESOURCE_LIMIT);
                require(meter.requests == 0);
            }

            const auto project = [&](const FieldInput &source) {
                return map(source, VALUE_LIMIT);
            };
            const auto peak = checkFields(project, getTexts, std::move(input), expected);

            if (state == InputState::LONG && !expected.requests.empty()) {
                const auto name = fixtureName(record.name);
                std::printf("secondary=%s path=%s backings=%zu allocator=%zu raw-peak=%zu\n", name.c_str(),
                            useViews ? "mapView" : "map", expected.requests.size(), expected.allocatorBytes, peak);
            }
        }
    }
}

/** Independently check the selected secondary members for each of the thirteen native DTOs. */
void checkSecondaryMappers() {
    using enum FieldRole;
    const auto timeSale = [](const auto &event) {
        return std::array{&event.exchangeSaleConditions, &event.buyer, &event.seller};
    };
    const auto text = [](const auto &event) {
        return std::array{&event.text};
    };
    const auto maker = [](const auto &event) {
        return std::array{&symbolOwner(event).marketMaker};
    };
    const auto body = [](const auto &) {
        return std::array<const NullableText *, 0>{};
    };
    secondaryCases<e::PreparedProfile>(e::defaultProfileSchema, {{u"Description", TEXT}, {u"StatusReason", TEXT}},
                                       [](const auto &event) {
                                           return std::array{&event.description, &event.statusReason};
                                       });
    secondaryCases<e::PreparedTextMessage>(e::defaultTextMessageSchema, {{u"Text", TEXT}}, text);
    secondaryCases<e::PreparedTextConfiguration>(e::defaultTextConfigurationSchema, {{u"Text", TEXT}}, text);
    secondaryCases<e::PreparedMessage>(e::defaultMessageSchema, {{u"Message", BYTES}}, body);
    secondaryCases<e::PreparedConfiguration>(e::defaultConfigurationSchema, {{u"Configuration", BYTES}}, body);
    const std::initializer_list<FieldCase> saleFields{
        {u"ExchangeSaleConditions", PACKED}, {u"Buyer", TEXT}, {u"Seller", TEXT}};
    secondaryCases<e::PreparedTimeAndSale>(e::defaultTimeAndSaleSchema, saleFields, timeSale);
    secondaryCases<e::PreparedNuamTimeAndSale>(e::defaultNuamTimeAndSaleSchema, saleFields, timeSale);
    secondaryCases<e::PreparedOptionSale>(e::defaultOptionSaleSchema,
                                          {{u"ExchangeSaleConditions", PACKED}, {u"OptionSymbol", TEXT}},
                                          [](const auto &event) {
                                              return std::array{&event.exchangeSaleConditions, &event.optionSymbol};
                                          });
    secondaryCases<e::PreparedOrder>(e::defaultOrderSchema, {{u"MarketMaker", PACKED}}, maker);
    secondaryCases<e::PreparedOtcMarketsOrder>(e::defaultOtcMarketsOrderSchema, {{u"MarketMaker", PACKED}}, maker);
    secondaryCases<e::PreparedAnalyticOrder>(e::defaultAnalyticOrderSchema, {{u"MarketMaker", PACKED}}, maker);
    secondaryCases<e::PreparedSpreadOrder>(e::defaultSpreadOrderSchema, {{u"SpreadSymbol", TEXT}},
                                           [](const auto &event) {
                                               return std::array{&event.spreadSymbol};
                                           });
    secondaryCases<e::PreparedNuamOrder>(e::defaultNuamOrderSchema,
                                         {{u"MarketMaker", IGNORED_MAKER},
                                          {u"ClientOrderId", TEXT},
                                          {u"CustomerAccount", TEXT},
                                          {u"CustomerInfo", TEXT},
                                          {u"ExchangeInfo", TEXT}},
                                         [](const auto &event) {
                                             return std::array{&event.marketMaker, &event.clientOrderId,
                                                               &event.customerAccount, &event.customerInfo,
                                                               &event.exchangeInfo};
                                         });
}

/** Verify a multi-owner group when the final request or any earlier request fails.
 * @tparam Factory Quote or MarketMaker schema factory.
 * @param factory Creates the real source schema.
 * @param kind Derived physical record kind.
 */
template <typename Factory> void checkSecondaryDerived(Factory factory, e::DerivedOrderKind kind) {
    const bool maker = kind == e::DerivedOrderKind::MARKET_MAKER;
    const auto schema = fixtureSchema(factory, maker ? u"" : u"&Q");
    const auto prepared = e::PreparedDerivedOrder::prepare(schema, 0, kind, MAPPING_LIMITS);
    require(prepared.has_value());
    using Role = e::DerivedOrderRole;
    constexpr std::array ROLES{Role::BID, Role::ASK, Role::UNITARY_BID, Role::UNITARY_ASK};
    const auto profile = owned::buildProfile();
    const bool qualified = profile != owned::Profile::UNKNOWN;
    const NullableText makerText = maker ? NullableText(std::in_place, 8, u'\xff') : std::nullopt;
    const auto symbol = longSymbol();
    ExpectedFields expected;

    for (auto role : ROLES) {
        static_cast<void>(role);
        expected.add(owned::textRequest(profile, symbol.size()));
        expected.add(owned::textRequest(profile, makerText ? makerText->size() : 0));
    }

    for (bool useViews : {false, true}) {
        for (std::size_t ordinal = 0; ordinal <= expected.requests.size(); ++ordinal) {
            FieldInput source{symbol};

            for (const auto &field : schema.records().front().fields) {
                source.fields.push_back({static_cast<c::SerialFieldType>(field.serialTypeId), 0, {}, {}});
            }

            if (maker) {
                source.fields[fieldIndex(schema.records().front(), u"MMID")].raw = -1;
            }

            source.borrow();

            for (const auto role : ROLES) {
                const auto price = noAllocationPrice([&] {
                    return Price::price(*prepared, source.symbol, {schema.recordContext(0), source.views}, role,
                                        {VALUE_LIMIT, VALUE_LIMIT, VALUE_LIMIT}, EVENT_TIME);
                });
                checkFieldPrice(price,
                                qualified ? std::optional(expected.allocatorBytes / ROLES.size()) : std::nullopt);
            }

            Observation sample;
            sample.failAt = ordinal;
            active = qualified ? &sample : nullptr;
            {
                std::array<std::optional<e::Order>, ROLES.size()> outputs;
                std::size_t complete = 0;
                const auto requestsPerOutput = maker ? 2U : 1U;

                for (const auto role : ROLES) {
                    const auto priorLive = sample.liveBytes;
                    auto result = useViews
                                      ? prepared->mapView(source.symbol, {schema.recordContext(0), source.views}, role,
                                                          {VALUE_LIMIT, VALUE_LIMIT, VALUE_LIMIT}, EVENT_TIME)
                                      : prepared->map(source.symbol, {schema.recordContext(0), source.fields}, role,
                                                      {VALUE_LIMIT, VALUE_LIMIT, VALUE_LIMIT}, EVENT_TIME);

                    if (!result) {
                        require(ordinal && result.error() == e::MappingError::ALLOCATION_FAILURE);
                        require(sample.requests == ordinal && sample.liveBytes == priorLive);
                        require(sample.deletes == ordinal - 1 - complete * requestsPerOutput);
                        require(std::equal(expected.requests.begin(), expected.requests.begin() + ordinal,
                                           sample.requested.begin()));
                        break;
                    }

                    outputs[complete++].emplace(std::move(*result));
                }

                require(complete == (ordinal ? (ordinal - 1) / requestsPerOutput : ROLES.size()));

                if (qualified && !ordinal) {
                    checkTrace(sample, expected.requests);
                }

                source = {};

                for (std::size_t i = 0; i < complete; ++i) {
                    require(outputs[i]->symbol == symbol && outputs[i]->marketMaker == makerText);
                    require(outputs[i]->getSourceId() == *prepared->sourceId(ROLES[i]));
                }
            }
            active = nullptr;
            require(sample.liveBytes == 0 && sample.deletes == sample.requests - (ordinal ? 1 : 0));

            if (qualified && !ordinal) {
                std::printf("secondary-derived=%s path=%s backings=%zu peak=%zu releases=%zu\n",
                            maker ? "MarketMaker" : "Quote", useViews ? "mapView" : "map", sample.requests,
                            sample.peakBytes, sample.deletes);
            }
        }
    }
}

/** Test the two public value constructors and pure estimates independently of field selection. */
void checkFieldBoundaries() {
    constexpr auto max = std::numeric_limits<std::size_t>::max();
    require(e::detail::addFieldRequest(max - 1, 1) == max);

    for (const auto request : {std::optional<std::size_t>(1), std::optional<std::size_t>()}) {
        const auto overflow = e::detail::addFieldRequest(max, request);
        require(!overflow && overflow.error() ==
                                 e::detail::ProjectionFieldFailure{e::detail::ProjectionPricingError::SIZE_OVERFLOW});
    }

    const auto profile = owned::buildProfile();
    const auto maxBytes = std::vector<std::byte>{}.max_size();
    Observation pure;
    pure.failAt = 1;
    active = &pure;
    require(!owned::textRequest(owned::Profile::UNKNOWN, 0));
    require(!owned::byteRequest(owned::Profile::UNKNOWN, 0));
    require(!owned::byteRequest(profile, maxBytes + 1));

    if (profile != owned::Profile::UNKNOWN) {
        require(owned::byteRequest(profile, maxBytes) == maxBytes);
    }

    active = nullptr;
    require(pure.requests == 0);

    for (auto count : {std::size_t{0}, std::size_t{1}, std::size_t{7}, std::size_t{8}}) {
        std::uint64_t bits = 0;

        for (std::size_t i = 0; i < count; ++i) {
            bits = (bits << 8) | 0xff;
        }

        const auto price = owned::textRequest(profile, count);
        const NullableText expected = count ? NullableText(std::in_place, count, u'\xff') : std::nullopt;
        Observation sample;
        active = price ? &sample : nullptr;
        {
            const auto value = e::decodeShortString(std::bit_cast<std::int64_t>(bits));
            checkLive(sample, price);
            require(value == expected);
        }
        active = nullptr;
        require(!sample.liveBytes && sample.requests == sample.deletes);
    }

    for (auto count : {0U, 1U, 4095U, 4096U, 4097U}) {
        const std::vector<std::byte> expected(count, std::byte{0xc5});
        auto source = expected;
        const auto price = owned::byteRequest(profile, count);
        Observation sample;
        active = price ? &sample : nullptr;
        {
            auto value = e::SerializedAttachment::create(c::SerialFieldType::BYTE_ARRAY, source, count);
            require(value && value->wireKind() == c::SerialFieldType::BYTE_ARRAY);
            checkLive(sample, price);
            std::vector<std::byte>{}.swap(source);
            require(value->bytes() && std::ranges::equal(*value->bytes(), expected));
        }
        active = nullptr;
        require(!sample.liveBytes && sample.requests == sample.deletes);

        if (price && count >= 4095) {
            std::printf("attachment bytes=%u allocator=%zu raw=%zu releases=%zu\n", count, *price, sample.peakBytes,
                        sample.deletes);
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

        require(active->requests <= active->requested.size());
        active->requested[active->requests - 1] = bytes;

        if (active->failAt == active->requests) {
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

    checkFieldBoundaries();
    checkSecondaryMappers();
    checkSecondaryDerived(e::defaultQuoteSchema, e::DerivedOrderKind::QUOTE);
    checkSecondaryDerived(e::defaultMarketMakerSchema, e::DerivedOrderKind::MARKET_MAKER);

    return EXIT_SUCCESS;
}
