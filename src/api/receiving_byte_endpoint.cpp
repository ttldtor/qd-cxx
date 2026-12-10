// Copyright (c) 2026 ttldtor.
// SPDX-License-Identifier: BSL-1.0
#include "receiving_byte_endpoint.hpp"

#include <algorithm>
#include <limits>

namespace org::ttldtor::qdcxx::api::detail {
namespace {
using namespace core::detail;
constexpr std::array FAMILIES{DeliveryContract::TICKER, DeliveryContract::STREAM, DeliveryContract::HISTORY};

const ReceivingLaneBytes *grants(const ReceivingByteResourcePolicy &policy, std::size_t family) noexcept {
    const std::array lanes{&policy.ticker, &policy.stream, &policy.history};

    return *lanes[family] ? &**lanes[family] : nullptr;
}

ByteCatalogFailure failure(RecordBlockError error,
                           ReceivingResourceDomain domain = ReceivingResourceDomain::INPUT) noexcept {
    const auto cause = error == RecordBlockError::WOULD_BLOCK          ? ByteCatalogError::OCCUPIED
                       : error == RecordBlockError::ALLOCATION_FAILURE ? ByteCatalogError::ALLOCATION_FAILURE
                       : error == RecordBlockError::WRONG_CONTEXT      ? ByteCatalogError::UNSUPPORTED_PROFILE
                                                                       : ByteCatalogError::OVERSIZED;

    return {cause, {}, domain};
}

// Saturation applies only to technical work. Storage admission always uses checked allocation sizes.
std::size_t plus(std::size_t a, std::size_t b) noexcept {
    return a + std::min(b, std::numeric_limits<std::size_t>::max() - a);
}

std::size_t times(std::size_t a, std::size_t b) noexcept {
    return a && b > std::numeric_limits<std::size_t>::max() / a ? std::numeric_limits<std::size_t>::max() : a * b;
}

mux::QueueWork queueWork(const ReceivingByteResourcePolicy &policy, const ReceivingLaneBytes &lane,
                         const ByteReceivingCatalog &catalog) noexcept {
    // Every actual item/key/control needs at least one byte in its independent domain. These conservative
    // structural bounds fund an indivisible admission and its release, while queue byte quanta schedule delivery.
    const auto backing = plus(policy.inputBytes, plus(lane.subscriptionIndexBytes,
                                                      plus(lane.collectorResidentBytes, lane.queueResidentBytes)));
    const auto rows = plus(policy.decodedFrameBytes, catalog.bindings.size());
    const auto visits = times(plus(backing, rows), plus(backing, rows));
    const auto text = times(visits, plus(policy.inputBytes, 1));
    const auto bytes = times(visits, backing);
    constexpr auto operations = RECEIVING_OWNER_POLLS_PER_TURN;

    return {operations,
            visits,
            visits,
            text,
            bytes,
            operations,
            operations,
            {operations, visits, text, bytes},
            {operations, visits, text},
            {operations, visits, text, bytes},
            {operations, visits, text, bytes},
            {operations, visits, text, bytes}};
}
} // namespace

CatalogResult<std::shared_ptr<const EndpointReceivingBytes>>
prepareEndpointReceivingBytes(const RuntimeOptions &runtime, const EndpointOptions &options,
                              std::size_t nativeInputBytes) {
    const auto *policy = options.receivingResourcePolicy
                             ? std::get_if<ReceivingByteResourcePolicy>(&*options.receivingResourcePolicy)
                             : nullptr;

    if (!policy)
        return std::unexpected(ByteCatalogFailure{ByteCatalogError::INVALID_INPUT});

    constexpr auto control = qualifiedRecordControlBytes<EndpointReceivingBytes>();

    if (!control)
        return std::unexpected(ByteCatalogFailure{ByteCatalogError::UNSUPPORTED_PROFILE});

    try {
        const auto fixed = recordByteSum(*control, nativeInputBytes);

        if (fixed > policy->inputBytes)
            return std::unexpected(ByteCatalogFailure{ByteCatalogError::OVERSIZED});

        auto profile = ReceivingByteProfile::create(policy->inputBytes, std::nullopt);

        if (!profile)
            return std::unexpected(profile.error());

        const auto &input = (*profile)->inputBudget().state();
        auto result = std::allocate_shared<EndpointReceivingBytes>(RecordBlockAllocator<EndpointReceivingBytes>{input},
                                                                   *profile, *policy);
        const auto textUnits = policy->decodedFrameBytes / sizeof(char16_t);
        const ByteReceivingLimits limits{{runtime.maximumSymbolUnits, textUnits, textUnits}, policy->decodedFrameBytes};
        auto prepared = (*profile)->prepare(options.contract, options.eventRegistry ? &*options.eventRegistry : nullptr,
                                            limits, fixed);

        if (!prepared)
            return std::unexpected(prepared.error());

        for (std::size_t index = 0; index < FAMILIES.size(); ++index) {
            if (!(*profile)->catalog(FAMILIES[index]))
                continue;

            const auto *value = grants(*policy, index);

            if (!value)
                return std::unexpected(ByteCatalogFailure{ByteCatalogError::INVALID_INPUT});

            auto domain = mux::detail::NativeLaneDomain::COLLECTOR;
            auto lane = mux::detail::NativeLaneByteDomains::create(
                value->subscriptionIndexBytes, value->collectorResidentBytes, value->collectorPayloadBytes,
                value->queueResidentBytes, &domain);

            if (!lane)
                return std::unexpected(failure(lane.error(), domain == mux::detail::NativeLaneDomain::QUEUE
                                                                 ? ReceivingResourceDomain::CONSUMER_QUEUE
                                                                 : ReceivingResourceDomain::COLLECTOR));

            result->lanes[index].emplace(std::move(*lane));
        }

        return result;
    } catch (RecordBlockError error) {
        return std::unexpected(failure(error));
    } catch (const std::bad_alloc &) {
        return std::unexpected(ByteCatalogFailure{ByteCatalogError::ALLOCATION_FAILURE});
    }
}

ReceivingProfile prepareByteReceivingLane(std::shared_ptr<const EndpointReceivingBytes> owner,
                                          ReceivingSettings settings, DeliveryContract family,
                                          const EndpointOptions &options,
                                          std::shared_ptr<const ReceivingByteNetwork> network) {
    const auto catalog = owner->profile->catalog(family);
    ReceivingProfile result(receivingSchemaOrigin(catalog->source).schema, std::move(settings));
    result.byteCatalog = catalog;
    result.byteOwner = std::move(owner);
    result.byteNetwork = std::move(network);
    result.family = family == DeliveryContract::TICKER   ? core::SubscriptionFamily::TICKER
                    : family == DeliveryContract::STREAM ? core::SubscriptionFamily::STREAM
                                                         : core::SubscriptionFamily::HISTORY;
    result.boundKinds = catalog->boundKinds;

    if (result.byteNetwork)
        result.recoveryOptions = result.byteNetwork->recovery;

    result.recoveryOptions.selectors = options.enableWildcard
                                           ? core::SubscriptionSelectorPolicy::CANONICAL_STREAM_ALL_V1
                                           : core::SubscriptionSelectorPolicy::CANONICAL_EXACT_V1;
    result.unitaryOrderSources = options.unitaryOrderSources;
    const auto &policy = std::get<ReceivingByteResourcePolicy>(*options.receivingResourcePolicy);
    const auto position = static_cast<std::size_t>(std::ranges::find(FAMILIES, family) - FAMILIES.begin());
    result.queueWork = queueWork(policy, *grants(policy, position), *catalog);
    result.historyObservationWork = result.queueWork;
    result.submitWork = {result.queueWork.operations, result.queueWork.visits, result.queueWork.textUnits,
                         result.queueWork.bytes};
    result.clientLimits = {};
    auto &client = result.clientLimits;
    client.recordBytes = policy.consumer.recordBytes;
    client.batchBytes = policy.consumer.batchBytes;
    client.metadataBytes = policy.consumer.metadataBytes;
    client.batchRecordBytes = policy.work.deliveryBytes;
    client.compactRecordArena = true;
    client.recordSymbolUnits = result.endpoint.settings().budgets.session.data.symbol.codeUnits;
    client.recordFieldUnits = policy.decodedFrameBytes / sizeof(char16_t);
    client.recordByteUnits = policy.decodedFrameBytes;
    client.recordArenaBytes = policy.decodedFrameBytes;

    for (const auto &row : result.schema.records())
        client.recordFields = std::max(client.recordFields, row.fields.size());

    const auto &budgets = result.endpoint.settings().budgets;
    const auto &native = budgets.runtimeTurn;
    const transport::RecoveryWork recovery{result.queueWork.operations, result.queueWork.visits,
                                           result.queueWork.textUnits, result.queueWork.bytes};
    result.preparationWork = {
        recovery, budgets.writerPreparation, {result.queueWork, result.queueWork, result.queueWork}};
    result.turnWork = {recovery,
                       budgets.writerPreparation,
                       {native.steps, native.handlers, native.socketBytes, native.dnsCalls, native.dnsPackets,
                        native.dnsBytes, native.dnsUnits},
                       budgets.protocolTurn,
                       {result.queueWork, result.queueWork, result.queueWork}};

    return result;
}
} // namespace org::ttldtor::qdcxx::api::detail
