// Copyright (c) 2026 ttldtor.
// SPDX-License-Identifier: BSL-1.0
#pragma once

#include "../core/funded_schema_copy.hpp"
#include "receiving_profile.hpp"
#include "selector_storage.hpp"

namespace org::ttldtor::qdcxx::api::detail {
/** Exact aligned metadata of a registry which has already passed validation. */
struct ByteRegistryAccess {
    static std::expected<EventRegistry, EventRegistryFailure>
    create(const core::LocalSchema &schema, std::span<const EventRegistration> registrations,
           EventRegistryLimits limits, EventRegistryWork &work, core::detail::RecordByteReservation *prepaid);
    static std::span<const std::optional<std::size_t>> versions(const EventRegistry &registry) noexcept;
};
enum class ByteCatalogError {
    INVALID_INPUT,
    UNSUPPORTED_PROFILE,
    OVERSIZED,
    OCCUPIED,
    ALLOCATION_FAILURE,
    DUPLICATE_DESCRIPTOR,
    WORK_LIMIT
};

struct ByteCatalogFailure {
    ByteCatalogError cause;
    std::optional<std::int32_t> record{};
    ReceivingResourceDomain domain = ReceivingResourceDomain::INPUT;
};

using ByteInputState = std::shared_ptr<core::detail::RecordByteState>;
template <class T> using CatalogResult = std::expected<T, ByteCatalogFailure>;

/** Retains one accepted immutable registry. The same owner is reused across preparations. */
class FundedReceivingRegistry {
    core::detail::RecordByteReservation retention_;

    public:
    const ByteInputState input;
    const EventRegistry registry;
    const std::size_t ownerBytes;
    const std::size_t wrapperBytes;

    FundedReceivingRegistry(core::detail::RecordByteReservation retention, ByteInputState domain, EventRegistry source,
                            std::size_t total, std::size_t control) noexcept
        : retention_(std::move(retention)), input(std::move(domain)), registry(std::move(source)), ownerBytes(total),
          wrapperBytes(control) {
    }
};

using ReceivingRegistryOwner = std::shared_ptr<const FundedReceivingRegistry>;
/** Borrow the original immutable schema and describe its actual retained owners to a synchronous graph visitor. */
core::detail::FundedSchemaOrigin receivingSchemaOrigin(const ReceivingRegistryOwner &owner) noexcept;
/** Admit the logical retention of a caller-created immutable registry on an existing input generation. */
CatalogResult<ReceivingRegistryOwner> retainReceivingRegistry(const EventRegistry &source, const ByteInputState &input,
                                                              std::size_t fixedInputBytes = 0);

struct FundedReceivingDefaults {
    std::array<ReceivingRegistryOwner, 3> families; ///< TICKER, STREAM, HISTORY. A single-family request populates one.
    std::size_t retainedBytes{};                    ///< Counts the union identity once.
};

/** Peak of the source- and build-qualified fixed factory; absent for every other build. */
std::optional<std::size_t> qualifiedDefaultReceivingPeak(DeliveryContract contract) noexcept;
/** Admit an entire fixed factory before its first allocation; transfer escaping debts to actual owners. */
CatalogResult<FundedReceivingDefaults> prepareDefaultReceivingRegistries(DeliveryContract contract,
                                                                         const ByteInputState &input,
                                                                         std::size_t fixedInputBytes = 0);

struct ByteBindingMetadata {
    char16_t exchange{};
    std::optional<std::int32_t> source;
    HistoryRangeEncoding time = HistoryRangeEncoding::INDEX_DOMAIN;
};

struct ReceivingKindRange {
    std::size_t begin{}, count{};
};

struct ByteReceivingLimits {
    events::EventValueLimits values;
    std::size_t attachmentBytes;
};

/** Immutable storage. Only the factory mutates the candidate, before publication. */
struct ByteReceivingCatalog {
    core::detail::RecordByteReservation arrays;
    ReceivingRegistryOwner source;
    std::array<ReceivingKindRange, RECEIVING_EVENT_KINDS> ranges{};
    std::array<ReceivingBindingWork, RECEIVING_EVENT_KINDS> work{};
    std::vector<client::PreparedSubscriptionBinding> bindings;
    std::vector<ByteBindingMetadata> metadata;
    std::vector<collectors::TickerVersionBinding> versions;
    std::vector<std::int32_t> snapshotRetransmit;
    std::optional<events::PreparedCandleRoutes> candle;
    DeliveryContract family{};
    unsigned boundKinds{};
    std::size_t ownBytes{}; ///< Final retained catalog/control; accepted registry is separately owned.

    ByteReceivingCatalog(core::detail::RecordByteReservation backing, ReceivingRegistryOwner registry) noexcept
        : arrays(std::move(backing)), source(std::move(registry)) {
    }
};

using ReceivingCatalogOwner = std::shared_ptr<const ByteReceivingCatalog>;
CatalogResult<ReceivingCatalogOwner> prepareReceivingByteCatalog(ReceivingRegistryOwner registry,
                                                                 DeliveryContract family, ByteReceivingLimits limits,
                                                                 std::size_t fixedInputBytes = 0);

/** Admit an external registry and its complete lane, including transient catalog construction backing.
 * The intrinsic price is checked before the first allocation, independently of concurrent INPUT occupancy.
 */
CatalogResult<ReceivingCatalogOwner>
prepareExternalReceivingByteCatalog(const EventRegistry &source, const ByteInputState &input, DeliveryContract family,
                                    ByteReceivingLimits limits, std::size_t fixedInputBytes);

class SelectedReceivingPlan {
    SelectedReceivingPlan(ReceivingCatalogOwner source, EventSelection mask, ReceivingBindingWork bounds) noexcept
        : catalog(std::move(source)), selection(mask), count(bounds.limits.bindings), limits(bounds.limits),
          openWork(bounds.work), rowWork(bounds.projectionWork) {
    }

    friend CatalogResult<SelectedReceivingPlan> selectReceivingBytePlan(ReceivingCatalogOwner, EventSelection);

    public:
    const ReceivingCatalogOwner catalog;
    const EventSelection selection;
    const std::size_t count;
    const client::ReceiverLimits limits;
    const client::ReceiverWork openWork;
    const client::ReceiverProjectionWork rowWork; ///< Technical floor for one indivisible projection group.

    template <class Visitor> void ranges(Visitor visit) const {
        for (std::size_t kind = 0; kind < catalog->ranges.size(); ++kind)
            if ((static_cast<unsigned>(selection) & (1U << kind)) && catalog->ranges[kind].count)
                visit(catalog->ranges[kind]);
    }
};

CatalogResult<SelectedReceivingPlan> selectReceivingBytePlan(ReceivingCatalogOwner catalog, EventSelection selection);

/** A contiguous span for one synchronous native open. Nonconsecutive selections use prepaid exact backing. */
class SelectedReceivingBindings {
    core::detail::RecordByteReservation scratch_;
    ReceivingCatalogOwner catalog_;
    ReceivingKindRange contiguous_;
    std::vector<client::PreparedSubscriptionBinding> copies_;

    public:
    SelectedReceivingBindings(ReceivingCatalogOwner catalog, ReceivingKindRange contiguous) noexcept
        : catalog_(std::move(catalog)), contiguous_(contiguous) {
    }

    SelectedReceivingBindings(ReceivingCatalogOwner catalog, core::detail::RecordByteReservation scratch,
                              std::vector<client::PreparedSubscriptionBinding> copies) noexcept
        : scratch_(std::move(scratch)), catalog_(std::move(catalog)), copies_(std::move(copies)) {
    }

    SelectedReceivingBindings(SelectedReceivingBindings &&) noexcept = default;
    SelectedReceivingBindings &operator=(SelectedReceivingBindings &&) = delete;

    std::span<const client::PreparedSubscriptionBinding> bindings() const noexcept {
        if (!catalog_)
            return {};

        return copies_.empty() ? std::span(catalog_->bindings).subspan(contiguous_.begin, contiguous_.count)
                               : std::span(copies_);
    }
};

CatalogResult<SelectedReceivingBindings> selectReceivingByteBindings(const SelectedReceivingPlan &plan,
                                                                     std::size_t fixedInputBytes = 0);

/** Each logical view comes from the pinned selector revision. Only transformed physical spellings allocate. */
struct FundedRoutingSymbol {
    core::detail::RecordByteReservation regionalText;
    core::detail::RecordByteReservation candleText;
    ReceivingSymbol physical;
};

/** Work observed by the routing pass. comparisonUnits bounds characters exposed to lexical comparisons. */
struct ReceivingRoutingWork {
    std::size_t logicalUnits{}, projectionChecks{}, candidateRequests{}, keyComparisons{}, comparisonUnits{};
};

struct OwnedReceivingRequests {
    ReceivingRegistryOwner
        source; ///< Keeps provenance backing live until the last request and physical route are gone.
    core::detail::RecordByteReservation symbolArray;
    core::detail::RecordByteReservation requestArray;
    DesiredSelectors revision;
    std::vector<FundedRoutingSymbol> symbols;
    std::vector<core::SubscriptionRequest> requests;
    ReceivingRoutingWork work;
    std::size_t ownedBytes{};
    OwnedReceivingRequests() = default;
    OwnedReceivingRequests(OwnedReceivingRequests &&) noexcept = default;
    OwnedReceivingRequests &operator=(OwnedReceivingRequests &&) = delete;
};

/** Build one synchronous lane from a pinned revision. additionalFixedInputBytes includes other permanently-live INPUT
 * backing and previously prepared lanes; the caller keeps all three lane results through consolidated submission. */
CatalogResult<OwnedReceivingRequests> prepareReceivingByteDesired(const SelectedReceivingPlan &plan,
                                                                  DesiredSelectors revision,
                                                                  std::size_t additionalFixedInputBytes,
                                                                  bool unitaryOrderSources,
                                                                  mux::QueueSubmitWork *remainingWork = nullptr);

/** Prepay one whole indivisible routing attempt before any temporary array or transformed text is allocated.
 * Storage remains independently admitted by INPUT; this function changes only caller-owned technical work.
 */
[[nodiscard]] bool prepayReceivingByteDesired(const SelectedReceivingPlan &plan, const DesiredSelectors &revision,
                                              mux::QueueSubmitWork &work) noexcept;
} // namespace org::ttldtor::qdcxx::api::detail
