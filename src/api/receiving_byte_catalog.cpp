// Copyright (c) 2026 ttldtor.
// SPDX-License-Identifier: BSL-1.0
#include "receiving_byte_catalog.hpp"
#include "../core/funded_schema_copy.hpp"
#include "event_registry_defaults.hpp"

#include "../detail/java_double.hpp"
#include "../events/candle_receiving_limits.hpp"
#include "../events/candle_restore_plan.hpp"
#include "../events/market_event_symbols.hpp"
#include "../events/order_record_source.hpp"
#include "qd/events/market_event_symbols.hpp"
#include "qd/events/time_helpers.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <limits>
#include <numeric>
#include <tuple>

namespace org::ttldtor::qdcxx::events::detail {
/** The immutable registry has already validated each physical record, including its mapping and layout. */
struct ByteCandleCatalogBuilder {
    using Routes = PreparedCandleRoutes;
    using Entry = Routes::Entry;
    static constexpr std::size_t INLINE_NUMBER = 96;

    static std::optional<std::u16string_view> periodText(std::u16string_view name) {
        if (name.starts_with(u"Trade."))
            return name.substr(6);

        return market_symbols::detail::attributeView(name, u"");
    }

    static std::size_t numberSize(std::u16string_view name) {
        const auto text = periodText(name);

        if (!text)
            return 0;

        const auto size = periodNumberUnits(*text);

        return size > INLINE_NUMBER ? size : 0;
    }

    static Entry read(std::int32_t id, const core::LocalSchema &schema, std::span<char> number) {
        using api::detail::ByteCatalogError;
        using api::detail::ByteCatalogFailure;
        const std::u16string_view name = schema.records()[static_cast<std::size_t>(id)].name;
        Entry entry{id, schema.recordContext(id), CandleRecordKind::CANDLE, {}, {}};

        if (name == u"TradeHistory") {
            entry.kind = CandleRecordKind::TRADE_HISTORY;
            entry.period = CandlePeriod::TICK;

            return entry;
        }

        if (const auto text = periodText(name)) {
            const auto n = periodNumberUnits(*text);
            const auto type = tryCandleType(text->substr(n));
            const auto value =
                n ? qdcxx::detail::parseJavaDouble(text->substr(0, n), number) : std::optional<double>{1};

            if (!type || !value)
                throw ByteCatalogFailure{ByteCatalogError::INVALID_INPUT, id};

            const CandlePeriod period{*value, *type};

            if (name.starts_with(u"Trade.") || period != CandlePeriod::DEFAULT)
                entry.period = period;
        }

        if (const auto price = market_symbols::detail::attributeView(name, u"price")) {
            const auto parsed = tryPrice(*price);

            if (!parsed)
                throw ByteCatalogFailure{ByteCatalogError::INVALID_INPUT, id};

            if (*parsed != DEFAULT_CANDLE_PRICE)
                entry.price = *parsed;
        }

        return entry;
    }

    static auto key(const Entry &entry) noexcept {
        const auto value = entry.period ? entry.period->getValue() : 0.0;
        const auto bits =
            std::isnan(value) ? std::uint64_t{0x7ff8000000000000ULL} : std::bit_cast<std::uint64_t>(value);

        return std::tuple{entry.period.has_value(), entry.period ? entry.period->getType() : CandleType::TICK, bits,
                          entry.price};
    }

    static const Entry *select(const Routes &routes, const CandleSymbol &symbol) noexcept {
        const CandlePeriod minute{1, CandleType::MINUTE};
        const Entry *exact = nullptr;
        const Entry *fallback = nullptr;
        const Entry *generic = nullptr;
        const auto period = symbol.getPeriod();
        const auto price = symbol.getPrice();

        for (const auto &entry : routes.entries_) {
            if (!entry.period)
                generic = &entry;
            else if (period == minute) {
                if (entry.price && *entry.price == price)
                    exact = &entry;
                else if (!entry.price && *entry.period == minute)
                    fallback = &entry;
            } else if (!entry.price && *entry.period == period)
                exact = &entry;
        }

        return exact ? exact : fallback ? fallback : generic;
    }

    static std::size_t symbolLimit(const Routes &routes) noexcept {
        return routes.symbolUnits_;
    }

    static Routes finish(std::vector<Entry> entries, std::span<std::size_t> order, std::size_t symbolUnits) {
        std::iota(order.begin(), order.end(), std::size_t{0});
        std::sort(order.begin(), order.end(), [&](auto a, auto b) {
            return std::tuple{key(entries[a]), a} < std::tuple{key(entries[b]), b};
        });
        auto duplicate = entries.size();

        for (std::size_t i = 1; i < order.size(); ++i) {
            if (key(entries[order[i - 1]]) == key(entries[order[i]]))
                duplicate = std::min(duplicate, order[i]);
        }

        if (duplicate < entries.size())
            throw api::detail::ByteCatalogFailure{api::detail::ByteCatalogError::DUPLICATE_DESCRIPTOR,
                                                  entries[duplicate].recordId};

        return Routes(std::move(entries), symbolUnits);
    }
};
} // namespace org::ttldtor::qdcxx::events::detail

namespace org::ttldtor::qdcxx::api::detail {
namespace {
using core::detail::qualifiedRecordControlBytes;
using core::detail::RecordBlockAllocator;
using core::detail::RecordBlockError;
using core::detail::RecordByteReservation;
using core::detail::recordByteSum;
using CandleBuilder = events::detail::ByteCandleCatalogBuilder;
using Binding = client::PreparedSubscriptionBinding;

std::size_t product(std::size_t n, std::size_t size) {
    if (n && size > std::numeric_limits<std::size_t>::max() / n)
        throw RecordBlockError::SIZE_OVERFLOW;

    return n * size;
}

std::size_t sum(std::initializer_list<std::size_t> terms) {
    return std::accumulate(terms.begin(), terms.end(), std::size_t{}, recordByteSum);
}

CatalogResult<std::size_t> intrinsic(const ByteInputState &state,
                                     std::initializer_list<std::size_t> components) noexcept {
    if (!state)
        return std::unexpected(ByteCatalogFailure{ByteCatalogError::INVALID_INPUT});

    std::size_t fixed = 0;

    for (auto component : components) {
        if (component > state->capacity - fixed)
            return std::unexpected(ByteCatalogFailure{ByteCatalogError::OVERSIZED});

        fixed += component;
    }

    return fixed;
}

CatalogResult<RecordByteReservation> admit(const ByteInputState &state, std::size_t fixed, std::size_t bytes) noexcept {
    if (!state)
        return std::unexpected(ByteCatalogFailure{ByteCatalogError::INVALID_INPUT});

    if (fixed > state->capacity || bytes > state->capacity - fixed)
        return std::unexpected(ByteCatalogFailure{ByteCatalogError::OVERSIZED});

    if (auto admitted = state->tryReserve(bytes); !admitted)
        return std::unexpected(ByteCatalogFailure{ByteCatalogError::OCCUPIED});

    return RecordByteReservation::adopt(state, bytes);
}

template <class T, class Factory> CatalogResult<T> attempt(Factory build) {
    try {
        return build();
    } catch (const ByteCatalogFailure &failure) {
        return std::unexpected(failure);
    } catch (RecordBlockError error) {
        return std::unexpected(ByteCatalogFailure{error == RecordBlockError::WOULD_BLOCK ? ByteCatalogError::OCCUPIED
                                                  : error == RecordBlockError::ALLOCATION_FAILURE
                                                      ? ByteCatalogError::ALLOCATION_FAILURE
                                                      : ByteCatalogError::OVERSIZED});
    } catch (const std::bad_alloc &) {
        return std::unexpected(ByteCatalogFailure{ByteCatalogError::ALLOCATION_FAILURE});
    } catch (const std::length_error &) {
        return std::unexpected(ByteCatalogFailure{ByteCatalogError::OVERSIZED});
    } catch (const Error &) {
        return std::unexpected(ByteCatalogFailure{ByteCatalogError::OVERSIZED});
    }
}

bool qualified() noexcept {
    namespace fields = events::detail::owned_fields;

    return fields::buildProfile() != fields::Profile::UNKNOWN &&
           fields::buildProfile() == core::detail::FundedSchemaFactory::profile();
}

std::size_t registryBacking(const EventRegistry &source) {
    // The legacy storage metric includes local string buffers already inside charged array elements.
    auto bytes = source.storageBytes();
    const auto excludeInline = [&](const std::u16string &text) {
        namespace fields = events::detail::owned_fields;
        const auto allocation = fields::textRequest(fields::buildProfile(), text.capacity());

        if (allocation == 0)
            bytes -= (text.capacity() + 1) * sizeof(char16_t);
    };

    for (const auto &record : source.schema().records()) {
        excludeInline(record.name);

        for (const auto &lookup : record.lookups)
            excludeInline(lookup.name);
    }

    return bytes;
}

struct Shape {
    std::array<ReceivingKindRange, RECEIVING_EVENT_KINDS> ranges{};
    std::array<std::size_t, RECEIVING_EVENT_KINDS> versionCounts{};
    std::size_t bindings{}, versions{}, retransmit{}, candles{}, numeric{}, order{}, backing{}, retained{}, peak{};
};

Shape inspect(const EventRegistry &source, DeliveryContract family) {
    if (family != DeliveryContract::STREAM && family != DeliveryContract::HISTORY && family != DeliveryContract::TICKER)
        throw ByteCatalogFailure{ByteCatalogError::INVALID_INPUT};

    Shape shape;
    const auto versions = ByteRegistryAccess::versions(source);
    const auto registrations = source.registrations();

    for (std::size_t i = 0; i < registrations.size(); ++i) {
        const auto &route = registrations[i];

        if (!receivingRouteSupportsContract(route, family))
            continue;

        ++shape.ranges[static_cast<std::size_t>(route.type)].count;
        shape.versionCounts[static_cast<std::size_t>(route.type)] += versions[i].has_value();
        shape.versions += versions[i].has_value();
        shape.retransmit += route.type == EventType::OPTION_SALE;

        if (route.type == EventType::CANDLE) {
            const auto &record = source.schema().records()[static_cast<std::size_t>(route.localRecordId)];

            if (family == DeliveryContract::HISTORY && !record.hasTime)
                throw ByteCatalogFailure{ByteCatalogError::UNSUPPORTED_PROFILE, route.localRecordId};

            ++shape.candles;
            shape.numeric = std::max(shape.numeric, CandleBuilder::numberSize(record.name));
        }
    }

    for (auto &range : shape.ranges) {
        range.begin = shape.bindings;
        shape.bindings = recordByteSum(shape.bindings, range.count);
    }

    shape.order = shape.candles > 1 ? shape.candles : 0;
    shape.backing =
        sum({product(shape.bindings, sizeof(Binding)), product(shape.bindings, sizeof(ByteBindingMetadata)),
             product(shape.versions, sizeof(collectors::TickerVersionBinding)),
             product(shape.retransmit, sizeof(std::int32_t)), product(shape.candles, sizeof(CandleBuilder::Entry))});
    const auto scratch = sum({shape.numeric, product(shape.order, sizeof(std::size_t))});
    shape.retained = recordByteSum(*qualifiedRecordControlBytes<ByteReceivingCatalog>(), shape.backing);
    shape.peak = recordByteSum(shape.retained, scratch);

    return shape;
}
} // namespace

core::detail::FundedSchemaOrigin receivingSchemaOrigin(const ReceivingRegistryOwner &owner) noexcept {
    if (!owner)
        return {};

    const auto &schema = owner->registry.schema();
    const auto identity = core::detail::FundedSchemaFactory::identityBytes(schema);

    return {std::shared_ptr<const core::LocalSchema>(owner, &schema),
            owner.get(),
            owner->wrapperBytes,
            owner->ownerBytes - owner->wrapperBytes - identity,
            core::detail::FundedSchemaFactory::identityKey(schema),
            identity};
}

CatalogResult<ReceivingRegistryOwner> retainReceivingRegistry(const EventRegistry &source, const ByteInputState &input,
                                                              std::size_t fixedInputBytes) {
    return attempt<ReceivingRegistryOwner>([&]() -> CatalogResult<ReceivingRegistryOwner> {
        if (!qualified())
            return std::unexpected(ByteCatalogFailure{ByteCatalogError::UNSUPPORTED_PROFILE});

        if (!input || !source.storageBytes())
            throw ByteCatalogFailure{ByteCatalogError::INVALID_INPUT};

        const auto backing = registryBacking(source);
        const auto control = *qualifiedRecordControlBytes<FundedReceivingRegistry>();
        const auto total = recordByteSum(control, backing);
        auto credit = admit(input, fixedInputBytes, total);

        if (!credit)
            return std::unexpected(credit.error());

        auto allocator =
            RecordBlockAllocator<FundedReceivingRegistry>{*credit->transferToAllocator(control), false, true};

        return std::allocate_shared<FundedReceivingRegistry>(allocator, std::move(*credit), input, source, total,
                                                             control);
    });
}

namespace {
std::size_t familySlot(DeliveryContract contract) {
    switch (contract) {
    case DeliveryContract::TICKER:
        return 0;
    case DeliveryContract::STREAM:
        return 1;
    case DeliveryContract::HISTORY:
        return 2;
    case DeliveryContract::MIXED:
        return 3;
    default:
        throw ByteCatalogFailure{ByteCatalogError::INVALID_INPUT};
    }
}

ByteCatalogFailure registryFailure(const EventRegistryFailure &failure) {
    const auto error = std::visit(
        [](auto reason) {
            using Reason = decltype(reason);

            if (reason == Reason::ALLOCATION_FAILURE)
                return ByteCatalogError::ALLOCATION_FAILURE;

            if (reason == Reason::RESOURCE_LIMIT)
                return ByteCatalogError::OVERSIZED;

            return ByteCatalogError::INVALID_INPUT;
        },
        failure.cause);

    return {error};
}

ReceivingRegistryOwner wrapDefault(const EventRegistry &source, const ByteInputState &input,
                                   RecordByteReservation &credit) {
    const auto control = *qualifiedRecordControlBytes<FundedReceivingRegistry>();
    const auto total = recordByteSum(control, registryBacking(source));
    auto domain = credit.transferToAllocator(control);

    if (!domain)
        throw domain.error();

    return std::allocate_shared<FundedReceivingRegistry>(
        RecordBlockAllocator<FundedReceivingRegistry>{std::move(*domain), false, true}, RecordByteReservation{}, input,
        source, total, control);
}
} // namespace

std::optional<std::size_t> qualifiedDefaultReceivingPeak(DeliveryContract contract) noexcept {
    if (!qualified())
        return {};

    // Actual simultaneous allocator requests of the four pinned zero-input factories, including escaping controls.
#if defined(QDCXX_RECEIVING_DEFAULT_CERTIFICATE) && QDCXX_RECEIVING_DEFAULT_CERTIFICATE == 1
    constexpr std::array<std::size_t, 4> fees{206400, 150716, 167444, 699412};

    if (events::detail::owned_fields::buildProfile() != events::detail::owned_fields::Profile::MSVC_1442)
        return {};

#elif defined(QDCXX_RECEIVING_DEFAULT_CERTIFICATE) && QDCXX_RECEIVING_DEFAULT_CERTIFICATE == 2
    constexpr std::array<std::size_t, 4> fees{199826, 143466, 160178, 640306};

    if (events::detail::owned_fields::buildProfile() != events::detail::owned_fields::Profile::LIBSTDCXX_13)
        return {};

#else
    (void)contract;

    return {};
#endif
#if defined(QDCXX_RECEIVING_DEFAULT_CERTIFICATE) &&                                                                    \
    (QDCXX_RECEIVING_DEFAULT_CERTIFICATE == 1 || QDCXX_RECEIVING_DEFAULT_CERTIFICATE == 2)

    switch (contract) {
    case DeliveryContract::TICKER:
        return fees[0];
    case DeliveryContract::STREAM:
        return fees[1];
    case DeliveryContract::HISTORY:
        return fees[2];
    case DeliveryContract::MIXED:
        return fees[3];
    default:
        return {};
    }

#endif
}

CatalogResult<FundedReceivingDefaults>
prepareDefaultReceivingRegistries(DeliveryContract contract, const ByteInputState &input, std::size_t fixedInputBytes) {
    return attempt<FundedReceivingDefaults>([&]() -> CatalogResult<FundedReceivingDefaults> {
        if (!qualified())
            return std::unexpected(ByteCatalogFailure{ByteCatalogError::UNSUPPORTED_PROFILE});

        const auto index = familySlot(contract);
        const auto certified = qualifiedDefaultReceivingPeak(contract);

        if (!certified)
            return std::unexpected(ByteCatalogFailure{ByteCatalogError::UNSUPPORTED_PROFILE});

        const auto ceiling = *certified;
        auto credit = admit(input, fixedInputBytes, ceiling);

        if (!credit)
            return std::unexpected(credit.error());

        FundedReceivingDefaults result;

        if (contract == DeliveryContract::MIXED) {
            auto built = defaultCombinedReceivingRegistries(&*credit);

            if (!built)
                throw registryFailure(built.error());

            result.families[0] = wrapDefault(built->ticker, input, *credit);
            result.families[1] = wrapDefault(built->stream, input, *credit);
            result.families[2] = wrapDefault(built->history, input, *credit);
        } else {
            auto built = defaultReceivingRegistry(contract, &*credit);

            if (!built)
                throw registryFailure(built.error());

            result.families[index] = wrapDefault(*built, input, *credit);
        }

        result.retainedBytes = ceiling - credit->size();

        return result;
    });
}

namespace {
ByteBindingMetadata bindingMetadata(const Binding &binding, const core::LocalRecord &record, DeliveryContract family) {
    const auto type = static_cast<EventType>(binding.kind);
    ByteBindingMetadata metadata;

    if (family == DeliveryContract::HISTORY &&
        (isOptionTimeSeriesEvent(type) || type == EventType::CANDLE || type == EventType::TIME_AND_SALE ||
         type == EventType::NUAM_TIME_AND_SALE)) {
        if (!record.hasTime)
            throw ByteCatalogFailure{ByteCatalogError::UNSUPPORTED_PROFILE, binding.localId};

        metadata.time = HistoryRangeEncoding::UNIX_MILLISECONDS_SEQUENCE;
    }

    if (usesOrderSource(type) && binding.projection == events::EventProjection::NATIVE) {
        auto limits = binding.mappingLimits;
        const auto source = events::detail::prepareRecordOrderSource(record.name, limits);

        if (!source)
            throw ByteCatalogFailure{ByteCatalogError::UNSUPPORTED_PROFILE, binding.localId};

        metadata.source = source->id();
    } else if (type != EventType::PROFILE && type != EventType::MARKET_MAKER && type != EventType::SERIES &&
               !isOptionTimeSeriesEvent(type) && type != EventType::CANDLE && type != EventType::OPTION_SALE &&
               type != EventType::TEXT_MESSAGE && type != EventType::TEXT_CONFIGURATION && type != EventType::MESSAGE &&
               type != EventType::CONFIGURATION) {
        metadata.exchange = events::market_symbols::getExchangeCode(record.name);
    }

    return metadata;
}

CatalogResult<void> materialize(ByteReceivingCatalog &catalog, const Shape &shape, DeliveryContract family,
                                ByteReceivingLimits limits) {
    const auto &source = catalog.source->registry;
    const auto &schema = source.schema();
    const auto routes = source.registrations();
    const auto versions = ByteRegistryAccess::versions(source);
    catalog.ranges = shape.ranges;
    catalog.bindings.resize(shape.bindings);
    catalog.metadata.resize(shape.bindings);
    catalog.versions.resize(shape.versions);
    catalog.snapshotRetransmit.reserve(shape.retransmit);
    std::vector<CandleBuilder::Entry> candles;
    candles.reserve(shape.candles);
    std::vector<std::size_t> order(shape.order);
    std::vector<char> numeric(shape.numeric);
    std::array<char, CandleBuilder::INLINE_NUMBER> localNumber;
    auto numbers = numeric.empty() ? std::span<char>(localNumber) : std::span<char>(numeric);

    if (shape.candles) {
        for (const auto &route : routes) {
            if (route.type == EventType::CANDLE && receivingRouteSupportsContract(route, family))
                candles.push_back(CandleBuilder::read(route.localRecordId, schema, numbers));
        }

        catalog.candle.emplace(CandleBuilder::finish(std::move(candles), order, limits.values.symbolUnits));
    }

    // Index the original order once. Each route is then visited in the legacy kind/registration order.
    auto next = shape.ranges;
    std::array<std::size_t, RECEIVING_EVENT_KINDS> nextVersion{};
    std::exclusive_scan(shape.versionCounts.begin(), shape.versionCounts.end(), nextVersion.begin(), std::size_t{0});

    for (std::size_t i = 0; i < routes.size(); ++i) {
        const auto &route = routes[i];

        if (!receivingRouteSupportsContract(route, family))
            continue;

        const auto kind = static_cast<std::size_t>(route.type);
        const auto index = next[kind].begin++;
        const auto policy = route.eventTimePolicy == EventTimePolicy::FIELD_METADATA
                                ? client::ReceiverEventTimePolicy::FIELD_METADATA
                                : client::ReceiverEventTimePolicy::UNSPECIFIED;
        catalog.bindings[index] = {route.localRecordId,
                                   static_cast<client::PreparedEventKind>(route.type),
                                   route.mappingLimits,
                                   limits.values,
                                   policy,
                                   limits.attachmentBytes,
                                   route.projection};

        if (versions[i])
            catalog.versions[nextVersion[kind]++] = {schema.recordContext(route.localRecordId), route.localRecordId,
                                                     *versions[i]};

        if (route.type == EventType::OPTION_SALE)
            catalog.snapshotRetransmit.push_back(route.localRecordId);
    }

    for (std::size_t kind = 0; kind < shape.ranges.size(); ++kind) {
        const auto range = shape.ranges[kind];

        if (!range.count)
            continue;

        catalog.boundKinds |= 1U << kind;

        for (std::size_t index = range.begin; index < range.begin + range.count; ++index) {
            const auto &binding = catalog.bindings[index];
            const auto &record = schema.records()[static_cast<std::size_t>(binding.localId)];
            catalog.metadata[index] = bindingMetadata(binding, record, family);

            if (!accumulateReceivingBindingWork(catalog.work[kind], binding, record.fields.size(), 0, 1))
                return std::unexpected(ByteCatalogFailure{ByteCatalogError::OVERSIZED});
        }
    }

    return {};
}

CatalogResult<ReceivingCatalogOwner> buildCatalog(ReceivingRegistryOwner registry, const Shape &shape,
                                                  DeliveryContract family, ByteReceivingLimits limits,
                                                  std::size_t fixedInputBytes) {
    auto fixed = intrinsic(registry->input, {fixedInputBytes, registry->ownerBytes});

    if (!fixed)
        return std::unexpected(fixed.error());

    auto credit = admit(registry->input, *fixed, shape.peak);

    if (!credit)
        return std::unexpected(credit.error());

    auto backing = std::move(*credit->split(shape.backing));
    const auto control = *qualifiedRecordControlBytes<ByteReceivingCatalog>();
    auto allocator = RecordBlockAllocator<ByteReceivingCatalog>{*credit->transferToAllocator(control), false, true};
    auto result = std::allocate_shared<ByteReceivingCatalog>(allocator, std::move(backing), std::move(registry));
    result->ownBytes = shape.retained;
    result->family = family;

    if (auto created = materialize(*result, shape, family, limits); !created)
        return std::unexpected(created.error());

    return result;
}
} // namespace

CatalogResult<ReceivingCatalogOwner> prepareReceivingByteCatalog(ReceivingRegistryOwner registry,
                                                                 DeliveryContract family, ByteReceivingLimits limits,
                                                                 std::size_t fixedInputBytes) {
    return attempt<ReceivingCatalogOwner>([&]() -> CatalogResult<ReceivingCatalogOwner> {
        if (!qualified())
            return std::unexpected(ByteCatalogFailure{ByteCatalogError::UNSUPPORTED_PROFILE});

        if (!registry)
            return std::unexpected(ByteCatalogFailure{ByteCatalogError::INVALID_INPUT});

        const auto shape = inspect(registry->registry, family);

        return buildCatalog(std::move(registry), shape, family, limits, fixedInputBytes);
    });
}

CatalogResult<ReceivingCatalogOwner>
prepareExternalReceivingByteCatalog(const EventRegistry &source, const ByteInputState &input, DeliveryContract family,
                                    ByteReceivingLimits limits, std::size_t fixedInputBytes) {
    return attempt<ReceivingCatalogOwner>([&]() -> CatalogResult<ReceivingCatalogOwner> {
        if (!qualified())
            return std::unexpected(ByteCatalogFailure{ByteCatalogError::UNSUPPORTED_PROFILE});

        if (!input || !source.valid())
            return std::unexpected(ByteCatalogFailure{ByteCatalogError::INVALID_INPUT});

        const auto shape = inspect(source, family);
        const auto required = intrinsic(input, {fixedInputBytes, shape.peak});

        if (!required)
            return std::unexpected(required.error());

        // The wrapper factory includes its own full retention in this intrinsic check before testing occupancy.
        auto owner = retainReceivingRegistry(source, input, *required);

        if (!owner)
            return std::unexpected(owner.error());

        return buildCatalog(std::move(*owner), shape, family, limits, fixedInputBytes);
    });
}

CatalogResult<SelectedReceivingPlan> selectReceivingBytePlan(ReceivingCatalogOwner catalog, EventSelection selection) {
    return attempt<SelectedReceivingPlan>([&]() -> CatalogResult<SelectedReceivingPlan> {
        if (!catalog)
            return std::unexpected(ByteCatalogFailure{ByteCatalogError::INVALID_INPUT});

        if (!static_cast<unsigned>(selection) ||
            (static_cast<unsigned>(selection) & ~static_cast<unsigned>(EventSelection::ALL)) != 0)
            return std::unexpected(ByteCatalogFailure{ByteCatalogError::UNSUPPORTED_PROFILE});

        ReceivingBindingWork bounds{};
        ReceivingWorkArithmetic math;
        bounds.work.visits = 16;
        bounds.projectionWork.bytes = sizeof(client::SubscriptionProjectionGroup);
        bounds.projectionWork.visits = 1;

        for (std::size_t kind = 0; kind < catalog->ranges.size(); ++kind) {
            if ((static_cast<unsigned>(selection) & (1U << kind)) == 0)
                continue;

            const auto &cost = catalog->work[kind];

            if (!cost.limits.bindings)
                continue;

            bounds.limits.bindings = math.add(bounds.limits.bindings, cost.limits.bindings);
            bounds.limits.shapeFields = math.add(bounds.limits.shapeFields, cost.limits.shapeFields);
            bounds.limits.selections = math.add(bounds.limits.selections, cost.limits.selections);
            bounds.work.visits = math.add(bounds.work.visits, cost.work.visits);
            bounds.work.preparationWork = math.add(bounds.work.preparationWork, cost.work.preparationWork);
            bounds.projectionWork.visits =
                math.add(math.add(bounds.projectionWork.visits, cost.projectionWork.visits), cost.limits.bindings);
            bounds.projectionWork.textUnits = math.add(bounds.projectionWork.textUnits, cost.projectionWork.textUnits);
            bounds.projectionWork.bytes = math.add(bounds.projectionWork.bytes, cost.projectionWork.bytes);
        }

        const auto count = bounds.limits.bindings;
        const auto next = math.add(count, 1);
        const auto triangle = count % 2 == 0 ? math.multiply(count / 2, next) : math.multiply(count, next / 2);
        bounds.work.visits = math.add(bounds.work.visits, triangle);
        bounds.work.preparationWork = math.add(bounds.work.preparationWork, math.multiply(count, sizeof(Binding)));

        if (math.overflow)
            return std::unexpected(ByteCatalogFailure{ByteCatalogError::OVERSIZED});

        return SelectedReceivingPlan{std::move(catalog), selection, bounds};
    });
}

CatalogResult<SelectedReceivingBindings> selectReceivingByteBindings(const SelectedReceivingPlan &plan,
                                                                     std::size_t fixedInputBytes) {
    return attempt<SelectedReceivingBindings>([&]() -> CatalogResult<SelectedReceivingBindings> {
        if (!plan.catalog)
            throw ByteCatalogFailure{ByteCatalogError::INVALID_INPUT};

        ReceivingKindRange combined{};
        bool contiguous = true;
        plan.ranges([&](ReceivingKindRange r) {
            if (!combined.count)
                combined.begin = r.begin;
            else if (combined.begin + combined.count != r.begin)
                contiguous = false;

            combined.count = recordByteSum(combined.count, r.count);
        });

        if (combined.count != plan.count)
            throw ByteCatalogFailure{ByteCatalogError::INVALID_INPUT};

        if (contiguous)
            return SelectedReceivingBindings{plan.catalog, combined};

        auto fixed = intrinsic(plan.catalog->source->input,
                               {fixedInputBytes, plan.catalog->source->ownerBytes, plan.catalog->ownBytes});

        if (!fixed)
            return std::unexpected(fixed.error());

        auto credit = admit(plan.catalog->source->input, *fixed, product(combined.count, sizeof(Binding)));

        if (!credit)
            return std::unexpected(credit.error());

        std::vector<Binding> copies;
        copies.reserve(combined.count);
        plan.ranges([&](ReceivingKindRange r) {
            const auto source = std::span(plan.catalog->bindings).subspan(r.begin, r.count);
            copies.insert(copies.end(), source.begin(), source.end());
        });

        return SelectedReceivingBindings{plan.catalog, std::move(*credit), std::move(copies)};
    });
}

namespace {
CatalogResult<void> prepareCandleText(FundedRoutingSymbol &target, const events::PreparedCandleRoutes &routes,
                                      std::u16string_view logical, const ByteInputState &desired, std::size_t fixed) {
    namespace candle = events::detail;
    namespace fields = candle::owned_fields;
    // One unsealed local loan exposes the exact live State fee after scratch is returned.
    auto loan = RecordByteReservation::adopt(desired, 0);
    candle::CandlePacketCredit packet{loan, 0};
    std::optional<RecordBlockError> refusal;
    const auto normalized = candle::CandleRestore::build(logical, {}, {}, CandleBuilder::symbolLimit(routes), 0,
                                                         {desired, fixed, &packet, &refusal});

    if (refusal)
        return std::unexpected(ByteCatalogFailure{
            *refusal == RecordBlockError::WOULD_BLOCK ? ByteCatalogError::OCCUPIED : ByteCatalogError::OVERSIZED});

    if (!normalized) {
        const auto error = normalized.error().error;
        throw ByteCatalogFailure{error == events::CandleRouteError::ALLOCATION_FAILURE
                                     ? ByteCatalogError::ALLOCATION_FAILURE
                                 : error == events::CandleRouteError::RESOURCE_LIMIT ? ByteCatalogError::OVERSIZED
                                                                                     : ByteCatalogError::INVALID_INPUT};
    }

    const auto stateBytes = packet.peak - loan.size();
    (void)loan.trimTo(0);
    const auto *entry = CandleBuilder::select(routes, *normalized);

    if (!entry)
        throw ByteCatalogFailure{ByteCatalogError::UNSUPPORTED_PROFILE};

    const auto canonical = *normalized->getSymbol();
    const auto fee = fields::textRequest(fields::buildProfile(), canonical.size());

    if (!fee)
        throw RecordBlockError::SIZE_OVERFLOW;

    auto credit = admit(desired, recordByteSum(fixed, stateBytes), *fee);

    if (!credit)
        return std::unexpected(credit.error());

    target.candleText = std::move(*credit);
    auto physical = fields::ownText(canonical);
    const auto remove = [&](std::u16string_view key) {
        events::market_symbols::detail::editAttribute(
            [&] {
                return std::u16string_view(physical);
            },
            [&](std::size_t at, std::size_t count, std::initializer_list<std::u16string_view>) {
                physical.erase(at, count);
            },
            key, {});
    };

    if (entry->period) {
        remove(u"");

        if (entry->price)
            remove(events::CANDLE_PRICE_ATTRIBUTE_KEY);
    }

    if (!candle::validPhysicalCandle(physical))
        throw ByteCatalogFailure{ByteCatalogError::INVALID_INPUT, entry->recordId};

    target.physical.candle.emplace(
        events::CandlePhysicalRoute{entry->recordId, entry->context, entry->kind, std::move(physical)});

    return {};
}

CatalogResult<void> prepareSymbol(FundedRoutingSymbol &target, const SubscriptionSelector &selector,
                                  const SelectedReceivingPlan &plan, const ByteInputState &desired, std::size_t fixed) {
    auto &symbol = target.physical;
    symbol.sourceId = selector.sourceId();
    symbol.fromTime = selector.fromTime();

    if (selector.kind() == SubscriptionSymbolKind::ALL) {
        symbol.selector = core::SubscriptionSelectorKind::ALL;

        return {};
    }

    const auto logical = selector.eventSymbol();
    const auto &catalog = *plan.catalog;

    if (catalog.candle && selectsEvent(plan.selection, EventType::CANDLE) && symbol.sourceId.value_or(0) <= 0) {
        if (auto prepared = prepareCandleText(target, *catalog.candle, logical, desired, fixed); !prepared)
            return prepared;

        fixed = recordByteSum(fixed, target.candleText.size());
    }

    symbol.exchange = events::market_symbols::getExchangeCode(logical);

    if (!symbol.exchange)
        return {};

    plan.ranges([&](ReceivingKindRange r) {
        for (std::size_t i = r.begin; i - r.begin < r.count; ++i) {
            if (catalog.metadata[i].exchange == symbol.exchange &&
                catalog.bindings[i].projection == events::EventProjection::NATIVE)
                symbol.regional[static_cast<std::size_t>(catalog.bindings[i].kind)] = true;
        }
    });

    if (std::ranges::none_of(symbol.regional, [](bool match) {
            return match;
        }))
        return {};

    if (!regionalSymbolRepresentable(logical))
        throw ByteCatalogFailure{ByteCatalogError::INVALID_INPUT};

    auto spelling = events::market_symbols::detail::BorrowedMarketSymbolConstruction::regional(logical, 0);
    const auto fee = spelling.allocatorRequest();

    if (!fee)
        throw RecordBlockError::SIZE_OVERFLOW;

    auto credit = admit(desired, fixed, *fee);

    if (!credit)
        return std::unexpected(credit.error());

    target.regionalText = std::move(*credit);
    symbol.physical = spelling.materialize();

    return {};
}

std::optional<std::int64_t> historyBound(DeliveryContract family, const ReceivingSymbol &symbol,
                                         HistoryRangeEncoding encoding) {
    if (family != DeliveryContract::HISTORY) {
        if (symbol.fromTime)
            throw ByteCatalogFailure{ByteCatalogError::UNSUPPORTED_PROFILE};

        return {};
    }

    if (!symbol.fromTime)
        return 0;

    if (encoding != HistoryRangeEncoding::UNIX_MILLISECONDS_SEQUENCE)
        throw ByteCatalogFailure{ByteCatalogError::UNSUPPORTED_PROFILE};

    const auto millis = *symbol.fromTime;

    return millis == std::numeric_limits<std::int64_t>::max() ? millis : events::withTimeSequenceTime(0, millis);
}

template <class Visit>
void visitMatches(const SelectedReceivingPlan &plan, const OwnedReceivingRequests &batch, bool unitary, Visit visit) {
    const auto &catalog = *plan.catalog;
    plan.ranges([&](ReceivingKindRange r) {
        for (std::size_t i = r.begin; i - r.begin < r.count; ++i) {
            const auto &binding = catalog.bindings[i];
            const auto &metadata = catalog.metadata[i];

            for (std::size_t s = 0; s < batch.symbols.size(); ++s) {
                const auto &symbol = batch.symbols[s].physical;
                const auto mask =
                    receivingBindingProjectionMask(binding, metadata.exchange, metadata.source, unitary, symbol);

                if (mask)
                    visit(binding, metadata, symbol, mask, s);
            }
        }
    });
}

void coalesce(std::vector<core::SubscriptionRequest> &requests, const core::LocalSchema &schema,
              std::span<std::size_t> order, ReceivingRoutingWork &work, mux::QueueSubmitWork *remaining) {
    std::iota(order.begin(), order.end(), std::size_t{0});
    const auto compare = [&](std::size_t a, std::size_t b) {
        if (remaining) {
            constexpr auto pairBytes = 2 * sizeof(std::size_t);

            if (!remaining->visits || remaining->bytes < pairBytes)
                throw ByteCatalogFailure{ByteCatalogError::WORK_LIMIT};

            --remaining->visits;
            remaining->bytes -= pairBytes;
        }

        work.keyComparisons = recordByteSum(work.keyComparisons, 1);
        const auto &left = requests[a].key;
        const auto &right = requests[b].key;
        const auto l = std::pair{*schema.recordId(left.context), left.selector};
        const auto r = std::pair{*schema.recordId(right.context), right.selector};

        if (l != r)
            return l < r ? -1 : 1;

        const auto units = std::min(left.symbol.size(), right.symbol.size());

        if (remaining) {
            if (units > remaining->textUnits)
                throw ByteCatalogFailure{ByteCatalogError::WORK_LIMIT};

            remaining->textUnits -= units;
        }

        work.comparisonUnits = recordByteSum(work.comparisonUnits, units);

        return left.symbol.compare(right.symbol);
    };
    std::sort(order.begin(), order.end(), [&](auto a, auto b) {
        const auto comparison = compare(a, b);

        return comparison < 0 || (!comparison && a < b);
    });

    for (std::size_t i = 0; i < order.size();) {
        const auto first = order[i++];
        auto &retained = requests[first];

        while (i < order.size() && compare(first, order[i]) == 0) {
            auto &other = requests[order[i++]];
            retained.projectionMask |= other.projectionMask;

            if (other.historyBound)
                retained.historyBound = std::min(*retained.historyBound, *other.historyBound);

            other.projectionMask = 0;
        }
    }

    std::erase_if(requests, [](const auto &r) {
        return r.projectionMask == 0;
    });
}
} // namespace

bool prepayReceivingByteDesired(const SelectedReceivingPlan &plan, const DesiredSelectors &revision,
                                mux::QueueSubmitWork &work) noexcept {
    if (!plan.catalog)
        return false;

    if (!plan.count || revision.empty())
        return true;

    const auto plus = [](std::size_t a, std::size_t b) {
        return a + std::min(b, std::numeric_limits<std::size_t>::max() - a);
    };
    const auto times = [](std::size_t a, std::size_t b) {
        return a && b > std::numeric_limits<std::size_t>::max() / a ? std::numeric_limits<std::size_t>::max() : a * b;
    };
    const auto symbols = revision.size();

    if (symbols > work.visits)
        return false;

    // Length inspection is metadata work, not a scan of the logical UTF-16 characters.
    work.visits -= symbols;
    std::size_t units = 0;
    std::size_t maximumUnits = 0;

    for (const auto &symbol : revision) {
        const auto length = symbol.eventSymbol().size();
        units = plus(units, length);
        maximumUnits = std::max(maximumUnits, length);
    }

    const auto requests = times(plan.count, symbols);
    // Prepay the linear phases. Coalescing pays its actual comparisons instead of a quadratic text envelope.
    constexpr std::size_t ROUTING_PASSES = 3;  // Symbol preparation, candidate counting and request emission.
    constexpr std::size_t LIFETIME_PASSES = 2; // Construction and retirement of each temporary item.
    const auto visits =
        plus(times(requests, ROUTING_PASSES + LIFETIME_PASSES), plus(plan.count, times(symbols, LIFETIME_PASSES)));
    const bool candle = plan.catalog->candle && selectsEvent(plan.selection, EventType::CANDLE);
    const auto physicalUnits =
        candle ? std::max(maximumUnits, CandleBuilder::symbolLimit(*plan.catalog->candle)) : maximumUnits;
    const auto text = times(plus(units, times(symbols, physicalUnits)), events::detail::CANDLE_SYMBOL_TEXT_PASSES);
    const auto arrays = plus(times(symbols, sizeof(FundedRoutingSymbol)),
                             times(requests, sizeof(core::SubscriptionRequest) + sizeof(std::size_t)));
    const auto normalization = candle ? times(symbols, events::detail::CANDLE_SYMBOL_FIXED_BYTES) : 0;
    const auto bytes = times(plus(arrays, plus(normalization, times(text, sizeof(char16_t)))), LIFETIME_PASSES);

    if (visits > work.visits || text > work.textUnits || bytes > work.bytes)
        return false;

    work.visits -= visits;
    work.textUnits -= text;
    work.bytes -= bytes;

    return true;
}

CatalogResult<OwnedReceivingRequests> prepareReceivingByteDesired(const SelectedReceivingPlan &plan,
                                                                  DesiredSelectors revision,
                                                                  std::size_t additionalFixedInputBytes,
                                                                  bool unitaryOrderSources,
                                                                  mux::QueueSubmitWork *remainingWork) {
    return attempt<OwnedReceivingRequests>([&]() -> CatalogResult<OwnedReceivingRequests> {
        if (!qualified())
            return std::unexpected(ByteCatalogFailure{ByteCatalogError::UNSUPPORTED_PROFILE});

        if (!plan.catalog)
            throw ByteCatalogFailure{ByteCatalogError::INVALID_INPUT};

        const auto &desired = plan.catalog->source->input;
        const auto permanent =
            intrinsic(desired, {additionalFixedInputBytes, plan.catalog->source->ownerBytes, plan.catalog->ownBytes});

        if (!permanent)
            return std::unexpected(permanent.error());

        const auto fixedBytes = *permanent;
        OwnedReceivingRequests batch;
        batch.source = plan.catalog->source;
        batch.revision = std::move(revision);

        if (!plan.count)
            return batch;

        auto symbols = admit(desired, fixedBytes, product(batch.revision.size(), sizeof(FundedRoutingSymbol)));

        if (!symbols)
            return std::unexpected(symbols.error());

        batch.symbolArray = std::move(*symbols);
        batch.ownedBytes = batch.symbolArray.size();
        batch.symbols.resize(batch.revision.size());

        for (std::size_t i = 0; i < batch.symbols.size(); ++i) {
            auto &target = batch.symbols[i];
            batch.work.logicalUnits = recordByteSum(batch.work.logicalUnits, batch.revision[i].eventSymbol().size());

            if (auto ready = prepareSymbol(target, batch.revision[i], plan, desired,
                                           recordByteSum(fixedBytes, batch.ownedBytes));
                !ready)
                return std::unexpected(ready.error());

            batch.ownedBytes = sum({batch.ownedBytes, target.regionalText.size(), target.candleText.size()});
        }

        std::size_t count = 0;
        visitMatches(plan, batch, unitaryOrderSources, [&](const auto &, const auto &, const auto &, auto, auto) {
            count = recordByteSum(count, 1);
        });
        batch.work.candidateRequests = count;
        batch.work.projectionChecks = product(product(plan.count, batch.symbols.size()), 2);
        const auto requestBytes = product(count, sizeof(core::SubscriptionRequest));
        const auto orderCount = count > 1 ? count : 0;
        auto credit = admit(desired, recordByteSum(fixedBytes, batch.ownedBytes),
                            sum({requestBytes, product(orderCount, sizeof(std::size_t))}));

        if (!credit)
            return std::unexpected(credit.error());

        batch.requestArray = std::move(*credit->split(requestBytes));
        batch.ownedBytes = recordByteSum(batch.ownedBytes, requestBytes);
        batch.requests.reserve(count);
        visitMatches(plan, batch, unitaryOrderSources,
                     [&](const auto &binding, const auto &metadata, const auto &symbol, auto mask, auto s) {
                         const auto physical =
                             binding.kind == client::PreparedEventKind::CANDLE && symbol.candle
                                 ? std::u16string_view(symbol.candle->symbol)
                             : metadata.exchange && binding.projection == events::EventProjection::NATIVE
                                 ? std::u16string_view(symbol.physical)
                                 : batch.revision[s].eventSymbol();
                         const auto context = plan.catalog->source->registry.schema().recordContext(binding.localId);
                         // A packed bank uses no text storage for empty keys. Core requires a non-null empty view.
                         const auto keyText = physical.empty() ? std::u16string_view(u"") : physical;
                         batch.requests.push_back({{context, keyText, symbol.selector},
                                                   historyBound(plan.catalog->family, symbol, metadata.time),
                                                   mask});
                     });
        std::vector<std::size_t> order(orderCount);
        coalesce(batch.requests, plan.catalog->source->registry.schema(), order, batch.work, remainingWork);

        return batch;
    });
}

} // namespace org::ttldtor::qdcxx::api::detail
