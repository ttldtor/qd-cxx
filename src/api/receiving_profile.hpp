// Copyright (c) 2026 ttldtor.
// SPDX-License-Identifier: BSL-1.0
#pragma once

#include "qd/api/event_registry.hpp"
#include "qd/api/feed.hpp"
#include "qd/client/subscription_receiver.hpp"
#include "qd/events/candle_routes.hpp"
#include "qd/transport/tcp_recovery.hpp"

#include "event_selection.hpp"
#include "receiving_plan_view.hpp"
#include "receiving_schema.hpp"

#include <array>
#include <limits>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace org::ttldtor::qdcxx::api::detail {
struct ReceivingRegistries;
struct EndpointReceivingBytes;
struct ReceivingByteNetwork;

inline constexpr std::size_t RECEIVING_OWNER_POLLS_PER_TURN =
    64; ///< One shared finite protocol/queue seed across the existing worker burst.
inline constexpr std::size_t MAXIMUM_RECEIVING_RECORDS = 49; ///< Complete bounded native record catalog.
inline constexpr std::size_t MAXIMUM_RECEIVING_BINDINGS =
    2 * MAXIMUM_RECEIVING_RECORDS;                       ///< Native plus compatible derived family per physical record.
inline constexpr std::size_t RECEIVING_EVENT_KINDS = 25; ///< Explicitly supported native event kinds.

/** Conservative stack initialization plus complete metadata read/write work; no dynamic allocation. */
inline constexpr std::size_t RECEIVING_BINDING_COPY_WORK =
    3 * sizeof(std::array<client::PreparedSubscriptionBinding, MAXIMUM_RECEIVING_BINDINGS>);

/** One temporary logical selector with separate regional and exact Candle routing storage. */
struct ReceivingSymbol {
    std::u16string logical;  ///< Owned immutable frontend snapshot, kept through synchronous desired submission.
    std::u16string physical; ///< Owned suffix-free text, shared by matching regional routes of this selector.
    char16_t exchange = 0;   ///< Syntactic logical exchange, preserving trailing attributes.
    std::array<bool, RECEIVING_EVENT_KINDS> regional{}; ///< Exact regional match per business kind.
    core::SubscriptionSelectorKind selector = core::SubscriptionSelectorKind::EXACT; ///< Explicit ALL has no text.
    std::optional<std::int32_t> sourceId; ///< Typed source identity, preserved independently of range.
    std::optional<std::int64_t> fromTime; ///< Exact Unix milliseconds only for a time-series logical selector.
    std::optional<events::CandlePhysicalRoute> candle; ///< One exact owned Candle route, when selected.
};

/** SDK-owned mapper policy, never inferred from a timestamp field or caller-declared capability. */
enum class HistoryRangeEncoding { INDEX_DOMAIN, UNIX_MILLISECONDS_SEQUENCE };

/** Worker routing reservation plus a separate producer-attempt metric; queue-owned storage remains separate. */
struct ReceivingRoutingLimits {
    std::size_t symbols = 0;               ///< Maximum logical snapshot and physical-copy slots.
    std::size_t temporaryTextUnits = 0;    ///< Combined logical snapshot plus physical UTF-16 units.
    std::size_t temporaryBytes = 0;        ///< Logical wrapper/input/text backing including terminators, not heap/RSS.
    std::size_t frontendSelectorBytes = 0; ///< Four banks for one producer attempt, separate from worker/queue copies.
    std::size_t retainedMetadataBytes = 0; ///< Fixed exchange array backing, separately retained in the profile.
    mux::QueueSubmitWork work{};           ///< Conservative per-attempt scans, copies, backing and disposal charge.
};

/** One physical binding's contribution to checked native open/projection work. */
/** Propagate checked work overflow to the caller without throwing from an ordinary byte-profile refusal. */
struct ReceivingWorkArithmetic {
    bool overflow = false;

    std::size_t add(std::size_t a, std::size_t b) noexcept {
        if (b > std::numeric_limits<std::size_t>::max() - a) {
            overflow = true;

            return 0;
        }

        return a + b;
    }

    std::size_t multiply(std::size_t a, std::size_t b) noexcept {
        if (a && b > std::numeric_limits<std::size_t>::max() / a) {
            overflow = true;

            return 0;
        }

        return a * b;
    }
};

struct ReceivingBindingWork {
    client::ReceiverLimits limits{};
    client::ReceiverWork work{};
    client::ReceiverProjectionWork projectionWork{};
};

bool accumulateReceivingBindingWork(ReceivingBindingWork &total, const client::PreparedSubscriptionBinding &binding,
                                    std::size_t fields, std::size_t position, std::size_t rows);

/** Complete independently bounded plan for every registered record in one supported type selection. */
struct ReceivingEventPlan {
    std::array<std::size_t, MAXIMUM_RECEIVING_BINDINGS> bindingIndices{};
    ///< Exact selected indices in the unique immutable binding catalog, including nonconsecutive mixed kinds.
    std::size_t bindingCount = 0;                    ///< Number of consecutive routes in this type selection.
    client::ReceiverLimits limits{};                 ///< Aggregate complete immutable receiver plan allowance.
    client::ReceiverWork work{};                     ///< Aggregate per-registration preparation seed.
    client::ReceiverProjectionWork projectionWork{}; ///< Complete callback projection allowance.
};

/** Validated TCP options or pure local receiving budgets, with a common immutable view. */
class ReceivingSettings {
    std::variant<client::EndpointOptions, client::EndpointSettings> value_;

    public:
    /** @param network Validated immutable TCP preparation. */
    explicit ReceivingSettings(client::EndpointOptions network) : value_(std::move(network)) {
    }

    /** @param local Local-only budgets with no TCP route. */
    explicit ReceivingSettings(client::EndpointSettings local) : value_(std::move(local)) {
    }

    /** @return Immutable common receiving settings, including local-only budgets when applicable. */
    [[nodiscard]] const client::EndpointSettings &settings() const noexcept {
        const auto *tcp = network();

        return tcp ? tcp->settings() : std::get<client::EndpointSettings>(value_);
    }

    /** @return Validated network preparation, or null for a local source. */
    [[nodiscard]] const client::EndpointOptions *network() const noexcept {
        return std::get_if<client::EndpointOptions>(&value_);
    }
};

/** Worker-owned immutable receiving configuration; it owns no native object or callback. */
struct ReceivingProfile {
    std::shared_ptr<const ByteReceivingCatalog> byteCatalog; ///< Existing paid dynamic metadata, absent in legacy mode.
    std::shared_ptr<const EndpointReceivingBytes> byteOwner; ///< Persistent independent domains across source epochs.
    std::shared_ptr<const ReceivingByteNetwork> byteNetwork; ///< One paid immutable network configuration.
    ReceivingSchema schema;             ///< Legacy owned declarations or the byte catalog's existing immutable schema.
    ReceivingSettings endpoint;         ///< Common settings and optional validated TCP preparation.
    bool unitaryOrderSources = false;   ///< Immutable SDK source-selection policy; not an ambient process property.
    std::size_t physicalRouteCount = 0; ///< Maximum distinct physical coordinate domains per logical selector,
                                        ///< including regional native/derived splits.
    core::SubscriptionFamily family;    ///< Selected existing source delivery semantics.
    transport::RecoveryOptions recoveryOptions;      ///< Explicit route and finite replay/copy reservations.
    std::vector<protocol::OutgoingRecord> blueprint; ///< Complete outgoing declarations, transferred once.
    mux::MuxLimits interests{};                      ///< Aggregate capacities for independent logical subscriptions.
    mux::QueueLimits queueLimits{};                  ///< Aggregate registration and detached-data reservations.
    mux::ClientLimits clientLimits{};                ///< Independent per-registration reservations.
    collectors::TickerLimits tickerLimits{};         ///< Existing shared cache and independent desired views.
    collectors::HistoryLimits historyLimits{}; ///< Real shared HISTORY source and independent desired-view backing.
    std::vector<client::PreparedSubscriptionBinding> bindings; ///< Explicit routes grouped by business type.
    std::optional<events::PreparedCandleRoutes> candleRoutes;  ///< Complete catalog of eligible Candle bindings.
    std::array<char16_t, MAXIMUM_RECEIVING_BINDINGS> bindingExchanges{};
    ///< Exact aligned regional market record suffixes; fixed backing is included in sizeof(ReceivingProfile).
    std::array<std::optional<std::int32_t>, MAXIMUM_RECEIVING_BINDINGS> bindingSources{};
    ///< Exact aligned Order sources; absent for nonindexed business projections.
    std::array<HistoryRangeEncoding, MAXIMUM_RECEIVING_BINDINGS> bindingTimeEncodings{};
    ///< Explicit verified mapper policies; existing non-time-series bindings retain INDEX_DOMAIN.
    std::array<collectors::TickerVersionBinding, MAXIMUM_RECEIVING_RECORDS> versionBindings{};
    std::size_t versionBindingCount = 0; ///< Explicit schema-bound TICKER version gates.
    std::array<std::int32_t, MAXIMUM_RECEIVING_RECORDS> snapshotRetransmitRecords{};
    std::size_t snapshotRetransmitCount = 0; ///< Unconflated HISTORY records that replay each source snapshot.
    ReceivingRoutingLimits routing{};        ///< Explicit additional routing workspace and pre-allocation work charge.
    unsigned boundKinds = 0;                 ///< Native event-type bits actually used by this endpoint's bindings.
    std::vector<ReceivingEventPlan> eventPlans;
    ///< Prepaid plans indexed by dense subsets of boundKinds, including the empty subset.
    mux::QueueSubmitWork submitWork{};       ///< One whole desired replacement admission.
    mux::QueueWork queueWork{};              ///< Identical initialization, normal and drain coordinates.
    mux::QueueWork historyObservationWork{}; ///< One aggregate observation seed per complete outer worker turn.
    transport::RecoveryPreparationWork preparationWork{}; ///< Original recovery/writer/queue preparation seed.
    transport::RecoveryTurnWork turnWork{};               ///< Identical normal and drain owner-turn coordinates.

    /** Adopt complete schema and its validated immutable endpoint.
     * @param schema Complete binary declarations, transferred without changing provenance.
     * @param endpoint Independent immutable snapshot of those declarations and finite settings.
     */
    ReceivingProfile(core::LocalSchema schema, ReceivingSettings endpoint);

    /** Retain already paid declarations without copying a record, field or lookup descriptor. */
    ReceivingProfile(std::shared_ptr<const core::LocalSchema> schema, ReceivingSettings endpoint);

    /** @return Immutable bindings from the selected catalog, without copying its declarations. */
    [[nodiscard]] std::span<const client::PreparedSubscriptionBinding> bindingView() const noexcept;

    /** @param index Global binding index. @return Exact regional exchange for that binding. */
    [[nodiscard]] char16_t bindingExchange(std::size_t index) const noexcept;

    /** @param index Global binding index. @return Explicit indexed source when applicable. */
    [[nodiscard]] std::optional<std::int32_t> bindingSource(std::size_t index) const noexcept;

    /** @param index Global binding index. @return Verified time-range encoding for that binding. */
    [[nodiscard]] HistoryRangeEncoding bindingTimeEncoding(std::size_t index) const noexcept;

    /** @return Existing prepared Candle routes, or null when the catalog has no Candle mapping. */
    [[nodiscard]] const events::PreparedCandleRoutes *candleRouteView() const noexcept;
};

/** Prepare a catalog only when the endpoint has eligible registered Candle routes. */
[[nodiscard]] std::optional<events::PreparedCandleRoutes> prepareReceivingCandleRoutes(const EventRegistry &registry,
                                                                                       const core::LocalSchema &schema,
                                                                                       DeliveryContract contract,
                                                                                       std::size_t symbolUnits);

/** Independently prepare the producer's validation catalog before publishing a Candle subscription. */
[[nodiscard]] std::optional<events::PreparedCandleRoutes> prepareReceivingCandleRoutes(const EndpointOptions &options,
                                                                                       std::size_t symbolUnits);

/** Resolve bounded exact Candle text. Malformed/unsupported forms fail synchronously. */
[[nodiscard]] events::CandlePhysicalRoute resolveReceivingCandle(const events::PreparedCandleRoutes &routes,
                                                                 std::u16string_view symbol);

/** Check verified route permission independently of record names/layout inference.
 * @param route Explicit prepared native or derived business route.
 * @param contract Selected ordinary receiving contract.
 * @return Whether the actual delegate supports this receiving contract.
 */
[[nodiscard]] bool receivingRouteSupportsContract(const EventRegistration &route, DeliveryContract contract) noexcept;
/** Validate and prepare the finite plain receiving profile without activating SDK/native state.
 * @param runtime Explicit registry and symbol capacities, with resolved DNS snapshot.
 * @param options Explicit endpoint policy.
 * @param host Validated bounded endpoint host.
 * @param port Validated nonzero endpoint port.
 * @param tape Whether to prepare local receiving budgets without a TCP route or DNS.
 * @return Complete worker-owned preparation; throws detached Error on incompatible capacity or profile.
 */
[[nodiscard]] ReceivingProfile prepareReceivingProfile(const RuntimeOptions &runtime, const EndpointOptions &options,
                                                       const std::string &host, std::uint16_t port, bool tape = false);

/** Independent family routing/queue limits under one immutable receiving identity. */
struct CombinedReceivingProfiles {
    ReceivingProfile ticker;  ///< TICKER routes and collector preparation, with no native transport settings.
    ReceivingProfile stream;  ///< STREAM routes and collector preparation, with no native transport settings.
    ReceivingProfile history; ///< HISTORY routes plus the single shared native endpoint, writer and recovery seeds.
};

/** Prepare the three family profiles and their one qualified live QTP configuration.
 * @param runtime Explicit finite client/symbol capacities and resolved DNS snapshot.
 * @param options Explicit endpoint policy; the family choices come from the supplied catalog.
 * @param host Validated bounded endpoint host.
 * @param port Validated nonzero endpoint port.
 * @param registries Three SDK catalog route sets sharing one exact validated schema origin.
 * @return Complete preparation without native activation; throws detached Error on any refusal.
 */
[[nodiscard]] CombinedReceivingProfiles prepareCombinedReceivingProfiles(const RuntimeOptions &runtime,
                                                                         const EndpointOptions &options,
                                                                         const std::string &host, std::uint16_t port,
                                                                         const ReceivingRegistries &registries);

/** Select complete immutable preparation for a supported business projection, independently of local record IDs.
 * @param profile Worker-owned immutable receiving preparation.
 * @param selection Immutable supported type set.
 * @return Borrowed complete per-type plan; throws a detached unsupported-profile error for an unknown type.
 */
[[nodiscard]] ReceivingPlanView receivingEventPlan(const ReceivingProfile &profile, EventSelection selection);

/** Prepay and copy selected immutable binding metadata into finite caller stack backing.
 * @param profile Valid complete immutable binding catalog.
 * @param plan Valid mask plan belonging to that catalog.
 * @param output Exactly MAXIMUM_RECEIVING_BINDINGS slots; only the selected prefix is written.
 * @param work Receiver construction credits, debited once for attempted successful copying.
 * @return False before changing output or credits if shape or finite funding is insufficient.
 */
[[nodiscard]] bool copyReceivingBindings(const ReceivingProfile &profile, const ReceivingPlanView &plan,
                                         std::span<client::PreparedSubscriptionBinding> output,
                                         client::ReceiverWork &work) noexcept;

/** Debit the complete conservative routing workspace before snapshot allocation or publication.
 * @param profile Immutable checked capacities and additional routing allowance.
 * @param work Remaining whole-owner-turn submission coordinates; failed preflight leaves them unchanged.
 * @return True after debiting routing only; false postpones this revision until a fresh owner turn.
 */
[[nodiscard]] bool prepayReceivingRouting(const ReceivingProfile &profile, mux::QueueSubmitWork &work) noexcept;

/** Check whether removing and restoring an existing regional suffix preserves the exact logical spelling.
 * @param symbol Borrowed logical selector, possibly with attributes or a repeated suffix.
 * @return True when regional conversion is invertible; symbols without a regional suffix need no conversion.
 */
[[nodiscard]] bool regionalSymbolRepresentable(std::u16string_view symbol) noexcept;

/** Reject a nonrepresentable selector only when this selection actually chooses a regional Quote route.
 * @param registry Immutable optional explicit registry; defaults contain only composite routes.
 * @param selection Immutable normalized selected event kinds.
 * @param symbol Complete printable logical selector, already bounded by runtime symbol limits.
 * @throws Error INVALID_ARGUMENT at subscription-symbol-representation for a lossy selected regional route;
 * unsupported oversized registry names/counts retain profile-schema refusal before native activation.
 */
void validateReceivingSymbol(const EventRegistry *registry, EventSelection selection, std::u16string_view symbol);

/** Select actual regional/composite routes and create at most one physical copy per logical selector.
 * @param profile Immutable complete schema/binding/exchange metadata.
 * @param plan Valid selected span within that profile, grouped by supported business kind.
 * @param symbols Complete owned logical snapshot, unchanged in count and logical contents.
 * @throws std::bad_alloc Physical string allocation fails; no desired command has been published.
 * @throws std::length_error A physical string exceeds its implementation limit.
 * @throws Error INVALID_ARGUMENT if selected regional conversion cannot preserve logical membership.
 */
void prepareReceivingSymbols(const ReceivingProfile &profile, const ReceivingPlanView &plan,
                             std::span<ReceivingSymbol> symbols);

/** Test one selected binding against precomputed same-kind regional/fallback metadata.
 * @param profile Immutable metadata aligned with bindings.
 * @param bindingIndex Valid selected binding position.
 * @param symbol Complete prepared selector, kept alive through desired submission.
 * @return True for an exact regional match, or a composite route without a matching regional route of that kind.
 */
[[nodiscard]] bool receivingSymbolMatches(const ReceivingProfile &profile, std::size_t bindingIndex,
                                          const ReceivingSymbol &symbol) noexcept;

/** Shared native/derived matching for a prepared selector in either receiving profile. */
[[nodiscard]] core::DeliveryProjectionMask
receivingBindingProjectionMask(const client::PreparedSubscriptionBinding &binding, char16_t exchange,
                               std::optional<std::int32_t> source, bool unitaryOrderSources,
                               const ReceivingSymbol &symbol) noexcept;
/** Select captured delegate bits from explicit source identity and immutable verified route facts.
 * @param profile Complete immutable route metadata.
 * @param bindingIndex Exact prepared binding position.
 * @param symbol Owning logical selector retained through desired submission.
 * @return Zero for no matching delegate; otherwise a finite native/separate/paired-unitary mask.
 */
[[nodiscard]] core::DeliveryProjectionMask receivingProjectionMask(const ReceivingProfile &profile,
                                                                   std::size_t bindingIndex,
                                                                   const ReceivingSymbol &symbol) noexcept;
/** Inspect the exact physical selector spelling for one verified route.
 * @param profile Immutable route metadata.
 * @param bindingIndex Exact selected route.
 * @param symbol Prepared owning logical/physical spelling.
 * @return Borrowed text valid through symbol mutation/destruction; derived delegates retain literal QD spelling.
 */
[[nodiscard]] const std::u16string &receivingPhysicalSymbol(const ReceivingProfile &profile, std::size_t bindingIndex,
                                                            const ReceivingSymbol &symbol) noexcept;

/** Append one physical route and coalesce equal keys to their minimum HISTORY bound.
 * The whole bounded routing attempt, including quadratic key comparisons, is prepaid by the caller.
 * @param requests Owned candidate vector with sufficient admitted capacity; symbols are borrowed until submission.
 * @param context Actual schema-bound physical route, never guessed from a field name.
 * @param symbol Exact prepared physical spelling, retained by the routing snapshot.
 * @param selector Exact or explicitly permitted ALL key.
 * @param family Actual selected collector family.
 * @param fromTime Optional Unix-millisecond attribute from the same accepted logical cut.
 * @param encoding Verified native mapper policy; caller descriptors cannot configure it.
 * @param projections Eligible local delivery identities, unioned across equal physical keys.
 */
void appendReceivingDesiredRequest(std::vector<core::SubscriptionRequest> &requests, core::RecordContext context,
                                   std::u16string_view symbol, core::SubscriptionSelectorKind selector,
                                   core::SubscriptionFamily family, std::optional<std::int64_t> fromTime,
                                   HistoryRangeEncoding encoding,
                                   core::DeliveryProjectionMask projections = core::NATIVE_DELIVERY_PROJECTION);

/** Construct the selected existing queue without opening registrations or activating native work.
 * @param profile Complete immutable prepared configuration.
 * @param work Actual independently supplied initialization credits.
 * @return Existing queue or its original typed refusal.
 */
[[nodiscard]] std::expected<mux::MuxQueue, mux::QueueFailure> createReceivingQueue(const ReceivingProfile &profile,
                                                                                   mux::QueueWork &work);
} // namespace org::ttldtor::qdcxx::api::detail
