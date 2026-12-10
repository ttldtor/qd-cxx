// Copyright (c) 2026 ttldtor.
// SPDX-License-Identifier: BSL-1.0
#include "receiving_byte_defaults.hpp"
#include "../core/qualified_record_control.hpp"
#include "../transport/dns_resolver.hpp"
#include "receiving_byte_catalog.hpp"

#if defined(ORG_TTLDTOR_QDCXX_FEED_HAS_TLS)
#    include "../transport/tls_runtime_factory.hpp"
#endif

#include <limits>

namespace org::ttldtor::qdcxx::api::detail {
const std::size_t DEFAULT_RECEIVING_DNS_INPUT_BYTES = transport::detail::DnsResolver::ENVELOPE_BYTES;

namespace {
constexpr std::size_t MEBIBYTE = 1024 * 1024;
constexpr std::size_t KIBIBYTE = 1024;
// Constant evaluation never constructs an empty vector proxy during a runtime refusal.
constexpr std::size_t LEGACY_SYMBOL_COUNT = RuntimeOptions{}.maximumSymbolsPerSubscription;

std::optional<Diagnostic> countConflict(const RuntimeOptions &runtime, const EndpointOptions &options) noexcept {
    if (options.batchRecords != EndpointOptions::MAXIMUM_BATCH_RECORDS)
        return Diagnostic{ErrorCode::INVALID_ARGUMENT, "receiving-byte-batch-records-conflict"};

    if (options.pendingRecords != EndpointOptions::MAXIMUM_PENDING_RECORDS)
        return Diagnostic{ErrorCode::INVALID_ARGUMENT, "receiving-byte-pending-records-conflict"};

    if (runtime.maximumSymbolsPerSubscription != LEGACY_SYMBOL_COUNT)
        return Diagnostic{ErrorCode::INVALID_ARGUMENT, "receiving-byte-selector-count-conflict"};

    const HistoryReceivingOptions legacy;
    const auto &history = options.history;

    if (history.maximumPoints != legacy.maximumPoints || history.maximumFrames != legacy.maximumFrames ||
        history.maximumBytes != legacy.maximumBytes || history.maximumResidentBytes != legacy.maximumResidentBytes ||
        history.pendingUpdatesPerSubscription != legacy.pendingUpdatesPerSubscription ||
        history.maximumObservationBytes != legacy.maximumObservationBytes ||
        history.pendingBytesPerSubscription != legacy.pendingBytesPerSubscription)
        return Diagnostic{ErrorCode::INVALID_ARGUMENT, "receiving-byte-history-conflict"};

    return {};
}

std::expected<std::size_t, Diagnostic> defaultInput(const EndpointOptions &options) noexcept {
    constexpr auto MAXIMUM = std::numeric_limits<std::size_t>::max();
    const Diagnostic overflow{
        ErrorCode::RESOURCE_LIMIT, "receiving-byte-default-input-overflow", 0, 0,
        ReceivingResourceRefusal{ReceivingResourceDomain::INPUT, ReceivingResourceCause::OVERSIZED}};

    if (DEFAULT_RECEIVING_DNS_INPUT_BYTES > MAXIMUM - DEFAULT_RECEIVING_BASE_INPUT_BYTES) {
        return std::unexpected(overflow);
    }

    // The route is selected later. Numeric endpoints leave this resolver capacity unallocated.
    const auto base = DEFAULT_RECEIVING_BASE_INPUT_BYTES + DEFAULT_RECEIVING_DNS_INPUT_BYTES;

    if (!options.tls) {
        return base;
    }

#if defined(ORG_TTLDTOR_QDCXX_FEED_HAS_TLS)
    const auto &tls = *options.tls;
    const auto required = transport::tlsRequirements(tls.limits, tls.host);

    if (!required)
        return std::unexpected(Diagnostic{ErrorCode::UNSUPPORTED_PROFILE, required.error().stage});

    if (tls.sdkInstanceBytes < required->sdk.instanceBytes || tls.sdkSharedBytes < required->sdk.sharedBytes ||
        !tls.residentBytes)
        return std::unexpected(Diagnostic{ErrorCode::RESOURCE_LIMIT, "endpoint-tls-allowance"});

    const auto cpp = transport::detail::TlsRuntimeFactory::sourcePrivateCppBytes();

    if (!cpp)
        return std::unexpected(Diagnostic{ErrorCode::UNSUPPORTED_PROFILE, "receiving-byte-default-tls-control"});

    if (*cpp > MAXIMUM - base || tls.sdkInstanceBytes > MAXIMUM - base - *cpp) {
        return std::unexpected(overflow);
    }

    return base + *cpp + tls.sdkInstanceBytes;
#else

    return std::unexpected(Diagnostic{ErrorCode::UNSUPPORTED_PROFILE, "endpoint-tls-unavailable"});
#endif
}
} // namespace

ReceivingOutputBytes defaultReceivingNetworkOutput() noexcept {
    return {64 * KIBIBYTE, 4 * MEBIBYTE};
}

std::expected<ResolvedReceivingPolicy, Diagnostic> resolveReceivingPolicy(const RuntimeOptions &runtime,
                                                                          const EndpointOptions &options) noexcept {
    if (options.receivingResourcePolicy &&
        std::holds_alternative<ReceivingLegacyCountPolicy>(*options.receivingResourcePolicy))
        return ResolvedReceivingPolicy{*options.receivingResourcePolicy, false};

    if (options.contract != DeliveryContract::TICKER && options.contract != DeliveryContract::STREAM &&
        options.contract != DeliveryContract::HISTORY && options.contract != DeliveryContract::MIXED)
        return std::unexpected(Diagnostic{ErrorCode::INVALID_ARGUMENT, "receiving-byte-default-contract"});

    if (auto conflict = countConflict(runtime, options))
        return std::unexpected(*conflict);

    if (!options.receivingResourcePolicy && !core::detail::qualifiedRecordControlBytes<core::detail::RecordByteState>())
        return std::unexpected(Diagnostic{ErrorCode::UNSUPPORTED_PROFILE, "receiving-byte-default-abi"});

    if (!options.eventRegistry && !qualifiedDefaultReceivingPeak(options.contract))
        return std::unexpected(Diagnostic{ErrorCode::UNSUPPORTED_PROFILE, "receiving-byte-default-certificate"});

    if (options.receivingResourcePolicy)
        return ResolvedReceivingPolicy{*options.receivingResourcePolicy, false};

    const auto input = defaultInput(options);

    if (!input)
        return std::unexpected(input.error());

    ReceivingByteResourcePolicy result;
    result.inputBytes = *input;
    result.decodedFrameBytes = 4 * MEBIBYTE;
    const ReceivingLaneBytes lane{32 * MEBIBYTE, 32 * MEBIBYTE, 16 * MEBIBYTE, 32 * MEBIBYTE};

    if (options.contract == DeliveryContract::TICKER || options.contract == DeliveryContract::MIXED)
        result.ticker = lane;

    if (options.contract == DeliveryContract::STREAM || options.contract == DeliveryContract::MIXED)
        result.stream = lane;

    if (options.contract == DeliveryContract::HISTORY || options.contract == DeliveryContract::MIXED)
        result.history = lane;

    result.consumer = {MEBIBYTE, 8 * MEBIBYTE, 4 * MEBIBYTE, 4 * MEBIBYTE, 4 * MEBIBYTE};
    result.work = {64 * KIBIBYTE, 64 * KIBIBYTE, 64 * KIBIBYTE};
    result.desiredSubscriptionBytes = 8 * MEBIBYTE;

    return ResolvedReceivingPolicy{result, true};
}
} // namespace org::ttldtor::qdcxx::api::detail
