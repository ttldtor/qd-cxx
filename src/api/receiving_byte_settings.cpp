// Copyright (c) 2026 ttldtor.
// SPDX-License-Identifier: BSL-1.0
#include "receiving_byte_settings.hpp"
#include "../client/endpoint_host.hpp"
#include "../client/funded_endpoint_options.hpp"
#include "../protocol/source_data_limits.hpp"
#include "../protocol/source_writer.hpp"

#include <climits>

namespace org::ttldtor::qdcxx::api::detail {
namespace {
using namespace core::detail;
using Layouts = protocol::detail::SourceWriterLayouts;
using Error = protocol::detail::SourceLayoutError;
using NetworkResult = std::expected<std::shared_ptr<const ReceivingByteNetwork>, ReceivingByteSettingsFailure>;

const ReceivingByteResourcePolicy *policyOf(const EndpointOptions &options) {
    return options.receivingResourcePolicy ? std::get_if<ReceivingByteResourcePolicy>(&*options.receivingResourcePolicy)
                                           : nullptr;
}

core::SubscriptionSelectorPolicy selectorsOf(const EndpointOptions &options) {
    return options.enableWildcard ? core::SubscriptionSelectorPolicy::CANONICAL_STREAM_ALL_V1
                                  : core::SubscriptionSelectorPolicy::CANONICAL_EXACT_V1;
}

const ReceivingLaneBytes *laneGrants(const ReceivingByteResourcePolicy &policy, DeliveryContract family) {
    const auto *value = &policy.ticker;

    switch (family) {
    case DeliveryContract::TICKER:
        break;
    case DeliveryContract::STREAM:
        value = &policy.stream;
        break;
    case DeliveryContract::HISTORY:
        value = &policy.history;
        break;
    default:
        return nullptr;
    }

    return *value ? &**value : nullptr;
}

Error physicalError(RecordBlockError error) {
    return error == RecordBlockError::WOULD_BLOCK ? Error::OCCUPIED : Error::OVERSIZED;
}

// Fresh ordinary string range construction; both supported ABIs have a 15-character small string.
std::size_t narrowBytes(std::string_view text) {
    constexpr auto geometry = qdcxx::detail::storage_geometry::translationUnitProfile();
    constexpr std::size_t local = 15;

    if constexpr (geometry == qdcxx::detail::storage_geometry::Profile::UNKNOWN)
        throw Error::UNSUPPORTED_PROFILE;

    if (text.size() <= local)
        return 0;

    const auto capacity =
        geometry == qdcxx::detail::storage_geometry::Profile::MSVC_1442 ? text.size() | local : text.size();

    return recordByteSum(capacity, 1);
}

std::size_t ownedTextBytes(std::string_view host, const EndpointOptions &options) {
    auto bytes = narrowBytes(host);

    if (options.tls) {
        bytes = recordByteSum(bytes, narrowBytes(options.tls->referenceIdentity));
        bytes = recordByteSum(bytes, narrowBytes(options.tls->trustPem));
    }

    return bytes;
}

void setRoute(client::EndpointSettings &out, const EndpointOptions &options, std::string_view host,
              std::uint16_t port) {
    out.host = std::string(host);
    out.port = port;
    out.timeouts = {options.dnsTimeout, options.connectTimeout, options.readTimeout, options.writeTimeout,
                    options.pollInterval};
    out.retry = {options.maximumAttempts,
                 options.maximumAttempts == 1 ? std::chrono::milliseconds{} : options.retryDelay};

    if (const auto &tls = options.tls) {
        out.security = client::EndpointSecurity::TLS;
        out.tls.emplace(client::EndpointTls{std::string(tls->referenceIdentity),
                                            std::string(tls->trustPem),
                                            tls->handshakeTimeout,
                                            {},
                                            tls->closeTimeout,
                                            {},
                                            {}});

        if (const auto &credentials = tls->credentials) {
            out.tls->credentials = credentials->provider;
            out.tls->tokenUnits = credentials->tokenUnits;
            out.tls->authenticationTimeout = credentials->timeout;
        }
    }
}

struct SchemaShape {
    core::SchemaLimits bounds{};
    std::size_t widestRow{};
};

SchemaShape inspect(const core::LocalSchema &schema) {
    SchemaShape result;
    auto &b = result.bounds;
    b.records = schema.records().size();
    auto addName = [&](std::u16string_view name) {
        b.nameUnits = std::max(b.nameUnits, name.size());
        b.totalNameUnits = recordByteSum(b.totalNameUnits, name.size());
    };

    for (const auto &row : schema.records()) {
        result.widestRow = std::max(result.widestRow, row.fields.size());
        b.fields = recordByteSum(b.fields, row.fields.size());
        b.lookups = recordByteSum(b.lookups, row.lookups.size());
        addName(row.name);

        for (const auto &alias : row.lookups)
            addName(alias.name);
    }

    return result;
}

// Saturating arithmetic is only used for caller-turn credits. Reaching SIZE_MAX is a finite work ceiling.
std::size_t workSum(std::size_t a, std::size_t b) {
    return a + std::min(b, std::numeric_limits<std::size_t>::max() - a);
}

using protocol::detail::sourceCountProduct;

protocol::SubscriptionWriterWork writerWork(core::SchemaLimits schema, std::size_t output) {
    // Two layout walks, validation, field-alias scans, duplicate field/record checks and composer initialization.
    const auto entries = workSum(1, workSum(schema.records, workSum(schema.fields, schema.lookups)));
    const auto passes = sourceCountProduct(8, entries);

    return {passes, sourceCountProduct(passes, entries), sourceCountProduct(passes, workSum(1, schema.totalNameUnits)),
            workSum(sourceCountProduct(2, output), passes)};
}

void configure(client::EndpointBudgets &b, const SchemaShape &shape, const ReceivingByteResourcePolicy &policy,
               const EndpointOptions &options, const RuntimeOptions &runtime) {
    const auto body = options.maximumReceiveMessageBytes;
    const auto output = policy.output.value_or(ReceivingOutputBytes{});
    const auto envelope = output.frameBytes ? protocol::detail::SourceWriter::envelopeLimit(output.frameBytes) : 0;
    const auto schema = shape.bounds;
    // These count-mode owners are not constructed by SourceRecoveryProfile.
    b.desired = {};
    b.collector = {};
    b.client = {};
    b.submitTurn = {};
    b.dispatchTurn = {};
    b.schema = schema;
    b.layout = {schema, schema.records, schema.fields, schema.nameUnits, schema.totalNameUnits};
    auto &live = b.session;
    live.frame = {body, recordByteSum(body, 9)};
    // TLS Basic composition uses the same per-string field as incoming descriptor parsing.
    // Its explicit token allowance is independent of the peer's maximum incoming message body.
    const auto tokenUnits = options.tls && options.tls->credentials ? options.tls->credentials->tokenUnits : 0;
    live.protocol = {body, body, {body, std::max(body, tokenUnits)}, body};
    live.descriptions = {body, body, body, body, {body, body}, body};
    // Binding generations can accumulate unique sender IDs across many frames; INPUT bounds retained metadata.
    live.context = {schema, policy.inputBytes, {policy.inputBytes, body, policy.inputBytes}};
    live.data.symbol = {body, body, body};
    live.data = protocol::detail::sourceDataLimits(live.data, body, body, shape.widestRow);
    live.fieldTime = protocol::FieldTimePolicy::READ;
    live.events = protocol::DataEventPolicy::BINARY_CATALOG_V1;
    live.historySnapshot = options.contract == DeliveryContract::HISTORY || options.contract == DeliveryContract::MIXED;
    live.residentBytes = policy.inputBytes;
    // The funded path grows metadata/control arenas against INPUT and DATA against decodedFrameBytes.
    live.snapshotBytes = live.scratchBytes = live.eventBytes = 0;
    live.dataEventBytes = policy.decodedFrameBytes;
    // Each actual owner costs at least one INPUT byte. This structural bound also permits overlapping generations.
    live.owners = policy.inputBytes;
    live.outputBytes = envelope;
    b.writer = {output.frameBytes,
                envelope,
                output.residentBytes,
                output.frameBytes,
                {output.frameBytes, output.frameBytes},
                output.residentBytes,
                output.residentBytes,
                output.residentBytes};
    b.writerPreparation = writerWork(schema, output.residentBytes);

    // Retain the controlled SDK's native buffer/arena sizes, deadlines and cadence. Neither read nor write requires a
    // whole frame.
    auto &turn = b.protocolTurn;
    const auto attempts = body / 2 + body % 2;
    const auto bindingScans = workSum(policy.inputBytes, workSum(schema.records, schema.lookups));
    const auto wireRows = sourceCountProduct(attempts, workSum(workSum(bindingScans, body), shape.widestRow));
    const auto contextRows = sourceCountProduct(policy.inputBytes, workSum(body, schema.records));
    // Descriptions persist across frames. Bound their accumulated field/alias matching by INPUT, not this frame.
    const auto contextFields = sourceCountProduct(policy.inputBytes, workSum(schema.lookups, 3));
    const auto comparisons = workSum(workSum(wireRows, contextRows), contextFields);
    turn.visits = workSum(turn.visits, sourceCountProduct(RECEIVING_OWNER_POLLS_PER_TURN,
                                                          workSum(comparisons, b.writerPreparation.visits)));
    // Three symbol passes per prospective DATA row, plus whole-context record/name comparisons on rebinding.
    const auto symbols = sourceCountProduct(sourceCountProduct(attempts, body), 3);
    const auto names = sourceCountProduct(contextRows, workSum(body, schema.totalNameUnits));
    turn.textUnits =
        workSum(turn.textUnits, sourceCountProduct(RECEIVING_OWNER_POLLS_PER_TURN, workSum(symbols, names)));
    turn.bytes = workSum(turn.bytes, sourceCountProduct(RECEIVING_OWNER_POLLS_PER_TURN,
                                                        workSum(workSum(policy.inputBytes, policy.decodedFrameBytes),
                                                                output.residentBytes)));

    if (!runtime.dnsServers.empty()) {
        const auto dns = transport::TcpRuntime::dnsPreparationWorkRequirement(runtime.dnsServers.size());

        if (!dns)
            throw Error::INVALID_LAYOUT;

        // Existing controlled TCP resolver's separate native envelope and complete progress quantum.
        constexpr std::size_t resolverBytes = 80 * 1024 * 1024;
        b.tcp.residentBytes = recordByteSum(b.tcp.residentBytes, resolverBytes);
        turn.operations = workSum(turn.operations, dns->operations);
        turn.visits = workSum(turn.visits, dns->visits);
        turn.textUnits = workSum(turn.textUnits, dns->textUnits);
        turn.bytes = workSum(turn.bytes, dns->bytes);
        b.runtimeTurn.dnsCalls = b.runtimeTurn.dnsPackets = 10000;
        b.runtimeTurn.dnsBytes = 10000000;
        b.runtimeTurn.dnsUnits = 351280142190671838ULL;
    }

    // Add resolver storage to the controlled SDK envelope before comparing it with the independent INPUT capacity.
    b.tcp.residentBytes = std::max(b.tcp.residentBytes, policy.inputBytes);
}

} // namespace

CatalogResult<client::EndpointSettings> prepareReceivingByteLocalSettings(const ReceivingByteProfile &profile,
                                                                          const RuntimeOptions &runtime,
                                                                          const EndpointOptions &options) {
    const auto *policy = policyOf(options);
    const auto catalog =
        receivingNetworkCatalog({profile.catalog(DeliveryContract::TICKER), profile.catalog(DeliveryContract::STREAM),
                                 profile.catalog(DeliveryContract::HISTORY)},
                                options.contract);

    if (!policy || !catalog)
        return std::unexpected(ByteCatalogFailure{ByteCatalogError::INVALID_INPUT});

    try {
        auto settings = client::controlledStreamSettings();

        if (!settings)
            return std::unexpected(ByteCatalogFailure{ByteCatalogError::UNSUPPORTED_PROFILE});

        configure(settings->budgets, inspect(catalog->source->registry.schema()), *policy, options, runtime);
        settings->timeouts = {options.dnsTimeout, options.connectTimeout, options.readTimeout, options.writeTimeout,
                              options.pollInterval};
        settings->retry = {options.maximumAttempts,
                           options.maximumAttempts == 1 ? std::chrono::milliseconds{} : options.retryDelay};

        return std::move(*settings);
    } catch (core::detail::RecordBlockError) {
        return std::unexpected(ByteCatalogFailure{ByteCatalogError::OVERSIZED});
    }
}

ReceivingCatalogOwner receivingNetworkCatalog(const std::array<ReceivingCatalogOwner, 3> &families,
                                              DeliveryContract contract) noexcept {
    constexpr std::array kinds{DeliveryContract::TICKER, DeliveryContract::STREAM, DeliveryContract::HISTORY};

    if (contract != DeliveryContract::MIXED) {
        for (std::size_t i = 0; i < kinds.size(); ++i) {
            if (kinds[i] == contract && families[i] && families[i]->family == contract)
                return families[i];
        }

        return {};
    }

    const auto &common = families.back();

    if (!common)
        return {};

    for (std::size_t i = 0; i < kinds.size(); ++i) {
        const auto &lane = families[i];

        if (!lane || lane->family != kinds[i] || common->source->input != lane->source->input ||
            !common->source->registry.schema().sharesIdentityWith(lane->source->registry.schema()))
            return {};
    }

    return common;
}

collectors::TickerOptions ReceivingByteLane::tickerOptions() const noexcept {
    constexpr std::size_t retrievalQuantum = 100;

    return {false, retrievalQuantum, selectors, plan.catalog->versions};
}

collectors::HistoryOptions ReceivingByteLane::historyOptions() const noexcept {
    constexpr std::size_t retrievalQuantum = 100;
    constexpr std::size_t partitionSnapshotQuantum = 10000;

    return {false, retrievalQuantum, partitionSnapshotQuantum, selectors, plan.catalog->snapshotRetransmit};
}

CatalogResult<ReceivingByteLane> selectReceivingByteLane(const ReceivingByteProfile &profile,
                                                         const EndpointOptions &options, DeliveryContract family,
                                                         EventSelection selection, std::size_t extraFixedInputBytes) {
    const auto *policy = policyOf(options);
    const auto *grants = policy ? laneGrants(*policy, family) : nullptr;
    auto catalog = profile.catalog(family);

    if (!grants || !catalog || (options.contract != family && options.contract != DeliveryContract::MIXED))
        return std::unexpected(ByteCatalogFailure{ByteCatalogError::INVALID_INPUT});

    auto plan = selectReceivingBytePlan(catalog, selection);

    if (!plan)
        return std::unexpected(plan.error());

    try {
        const auto outside = profile.permanentInputBytes() - catalog->ownBytes - catalog->source->ownerBytes;
        auto selected = selectReceivingByteBindings(*plan, recordByteSum(outside, extraFixedInputBytes));

        if (!selected)
            return std::unexpected(selected.error());

        const client::PreparedSubscriptionBinding *first = nullptr;
        plan->ranges([&](ReceivingKindRange range) {
            if (!first)
                first = catalog->bindings.data() + range.begin;
        });
        const auto span = selected->bindings();
        const auto copied = !span.empty() && span.data() != first ? span.size_bytes() : 0;

        return ReceivingByteLane{std::move(*plan),
                                 std::move(*selected),
                                 receivingSchemaOrigin(catalog->source),
                                 *grants,
                                 policy->work,
                                 selectorsOf(options),
                                 options.unitaryOrderSources,
                                 copied};
    } catch (RecordBlockError) {
        return std::unexpected(ByteCatalogFailure{ByteCatalogError::OVERSIZED});
    }
}

NetworkResult prepareReceivingByteNetwork(std::shared_ptr<const ReceivingByteProfile> profile,
                                          const RuntimeOptions &runtime, const EndpointOptions &options,
                                          std::string_view host, std::uint16_t port,
                                          std::size_t additionalPermanentInputBytes) {
    using Domain = ReceivingSettingsDomain;
    auto domain = Domain::NONE;
    const auto fail = [&](Error cause, std::optional<client::EndpointDiagnostic> diagnostic = {}) {
        const bool physical =
            cause == Error::OCCUPIED || cause == Error::OVERSIZED || cause == Error::ALLOCATION_FAILURE;

        return std::unexpected(ReceivingByteSettingsFailure{cause, physical ? domain : Domain::NONE, diagnostic});
    };
    const auto *policy = policyOf(options);
    transport::RecoveryOptions recovery;

    if (!profile || !profile->networkDomains() || !policy || !policy->output ||
        policy->inputBytes != profile->inputBudget().state()->capacity ||
        policy->output->residentBytes != profile->networkDomains()->output()->capacity ||
        !options.maximumReceiveMessageBytes || options.maximumReceiveMessageBytes > INT_MAX ||
        !policy->output->frameBytes || policy->output->frameBytes > INT_MAX ||
        policy->output->frameBytes > policy->output->residentBytes || !policy->decodedFrameBytes ||
        policy->decodedFrameBytes > policy->inputBytes || !port || !client::detail::validEndpointHost(host) ||
        runtime.dnsServers.size() > recovery.dns.servers.size() || !runtime.dnsPort)
        return fail(Error::INVALID_LAYOUT);

    const bool numeric = client::detail::ipv4(host) || client::detail::ipv6(host);
    const auto zeroAddress = [](const transport::DnsServer &server) {
        return server.address == std::array<std::uint8_t, 4>{};
    };

    if ((!numeric && runtime.dnsServers.empty()) || std::ranges::any_of(runtime.dnsServers, zeroAddress))
        return fail(Error::INVALID_LAYOUT);

    auto catalog =
        receivingNetworkCatalog({profile->catalog(DeliveryContract::TICKER), profile->catalog(DeliveryContract::STREAM),
                                 profile->catalog(DeliveryContract::HISTORY)},
                                options.contract);

    if (!catalog)
        return fail(Error::INVALID_LAYOUT);

    try {
        const auto &domains = *profile->networkDomains();
        auto origin = receivingSchemaOrigin(catalog->source);
        RecordByteReservation backing;
        auto settings = client::controlledStreamSettings();

        if (!settings)
            return fail(Error::UNSUPPORTED_PROFILE, settings.error());

        configure(settings->budgets, inspect(*origin.schema), *policy, options, runtime);
        auto work = settings->budgets.writerPreparation;
        domain = Domain::OUTPUT;
        auto planned = Layouts::planFromSchema(origin.schema, work);

        if (!planned)
            return fail(planned.error());

        const auto state = client::detail::FundedEndpointOptions::controlBytes();
        const auto owner = qualifiedRecordControlBytes<ReceivingByteNetwork>();
        const auto root = qualifiedRecordControlBytes<RecordByteState>();

        if (!state || !owner || !root)
            return fail(Error::UNSUPPORTED_PROFILE);

        domain = Domain::INPUT;
        const auto text = ownedTextBytes(host, options);
        const auto fixed =
            recordByteSum(recordByteSum(profile->permanentInputBytes(), additionalPermanentInputBytes), *owner);
        const auto inputTotal = recordByteSum(fixed, recordByteSum(*state, text));

        if (inputTotal > domains.input()->capacity)
            return fail(Error::OVERSIZED);

        domain = Domain::OUTPUT;

        if (recordByteSum(*root, planned->bytes()) > domains.output()->capacity)
            return fail(Error::OVERSIZED);

        auto blueprint = Layouts::fromSchema(*planned, domains.output(), *root, work);

        if (!blueprint)
            return fail(blueprint.error());

        domain = Domain::INPUT;
        backing = RecordByteReservation(domains.input(), text);
        setRoute(*settings, options, host, port);
        RecordBlockError pressure = RecordBlockError::WRONG_CONTEXT;
        auto network = client::detail::FundedEndpointOptions::create(
            origin.schema, std::move(*settings), std::move(backing), domains.input(), &pressure, fixed);

        if (!network) {
            if (network.error().error == client::EndpointError::ALLOCATION_FAILURE)
                return fail(Error::ALLOCATION_FAILURE, network.error());

            return fail(pressure == RecordBlockError::WRONG_CONTEXT ? Error::INVALID_LAYOUT : physicalError(pressure),
                        network.error());
        }

        recovery.requireAllContracts = options.contract == DeliveryContract::MIXED;
        recovery.selectors = selectorsOf(options);
        recovery.dns.port = runtime.dnsPort;
        recovery.dns.serverCount = runtime.dnsServers.size();
        std::ranges::copy(runtime.dnsServers, recovery.dns.servers.begin());
        std::optional<transport::TlsOptions> tls;

        if (const auto &value = options.tls)
            tls.emplace(transport::TlsOptions{
                value->limits, value->host, {}, value->sdkInstanceBytes, value->sdkSharedBytes, value->residentBytes});

        return std::allocate_shared<ReceivingByteNetwork>(RecordBlockAllocator<ReceivingByteNetwork>{domains.input()},
                                                          std::move(profile), std::move(origin), std::move(*network),
                                                          std::move(*blueprint), recovery, std::move(tls), inputTotal,
                                                          policy->decodedFrameBytes, policy->output->frameBytes);
    } catch (Error failure) {
        return fail(failure);
    } catch (RecordBlockError error) {
        return fail(physicalError(error));
    } catch (const std::bad_alloc &) {
        return fail(Error::ALLOCATION_FAILURE);
    } catch (const std::length_error &) {
        return fail(Error::OVERSIZED);
    }
}
} // namespace org::ttldtor::qdcxx::api::detail
