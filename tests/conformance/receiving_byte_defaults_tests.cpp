// Copyright (c) 2026 ttldtor.
// SPDX-License-Identifier: BSL-1.0
// Internal CTest: pure default selection and domain publication; no runtime bootstrap or SDK entries.
#include "../../src/api/receiving_byte_defaults.hpp"
#include "../../src/api/receiving_byte_profile.hpp"
#include "qd/events/quote.hpp"
#include "schedule_allocations.hpp"

#if defined(ORG_TTLDTOR_QDCXX_FEED_HAS_TLS)
#    include "../../src/transport/tls_runtime_factory.hpp"
#endif

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <latch>
#include <limits>
#include <source_location>
#include <thread>

namespace {
namespace q = org::ttldtor::qdcxx;
namespace api = q::api;
namespace d = api::detail;
namespace core = q::core::detail;
namespace allocations = q::schedule::allocation_test;
using Profile = d::ReceivingByteProfile;
using Cause = d::ByteCatalogError;
using Contract = api::DeliveryContract;
constexpr std::size_t MEBIBYTE = 1024 * 1024;
constexpr std::array FAMILIES{Contract::TICKER, Contract::STREAM, Contract::HISTORY, Contract::MIXED};

void check(bool value, std::source_location location = std::source_location::current()) {
    if (!value) {
        std::fprintf(stderr, "Receiving default invariant failed at %u\n", location.line());
        std::exit(EXIT_FAILURE);
    }
}

api::EventRegistry externalRegistry() {
    constexpr q::core::SchemaLimits limits{16, 128, 256, 128, 16384};
    const auto logical = q::events::defaultQuoteSchema(limits);
    check(logical.has_value());
    const auto physical =
        q::core::LocalSchema::create(logical->records(), limits, q::core::LocalProfile::BINARY_FIELDS_V1);
    check(physical.has_value());
    const std::array routes{api::EventRegistration{api::EventType::QUOTE, 0}};
    api::EventRegistryWork work;
    auto registry = api::EventRegistry::create(*physical, routes, {}, work);
    check(registry.has_value());

    return std::move(*registry);
}

void attachControls() {
    const auto root = *core::qualifiedRecordControlBytes<core::RecordByteState>();
    const auto control = *core::qualifiedRecordControlBytes<Profile>();
    auto created = Profile::create(root + control + 17, std::nullopt);
    check(created.has_value());
    auto profile = std::move(*created);
    const auto *inputView = &profile->inputBudget();
    const auto input = inputView->state();
    const auto fixed = profile->permanentInputBytes();
    core::RecordByteReservation foreign(input, input->capacity - input->used.load());
    check(input->used == input->capacity && !profile->networkDomains());

    allocations::arm(1);
    const auto shortOutput = profile->attachNetworkOutput(root - 1);
    const auto shortCalls = allocations::disarm();
    check(!shortOutput && shortOutput.error().cause == Cause::OVERSIZED);
    check(shortOutput.error().domain == api::ReceivingResourceDomain::OUTPUT && shortCalls == 0);
    check(!profile->networkDomains() && input->used == input->capacity && &profile->inputBudget() == inputView);

    allocations::arm(1);
    const auto failed = profile->attachNetworkOutput(root);
    const auto failedCalls = allocations::disarm();
    check(!failed && failed.error().cause == Cause::ALLOCATION_FAILURE && failedCalls == 1);
    check(!profile->networkDomains() && input->used == input->capacity && profile->permanentInputBytes() == fixed);

    allocations::arm(0);
    const auto attached = profile->attachNetworkOutput(root);
    const auto attachedCalls = allocations::disarm();
    check(attached.has_value() && attachedCalls == 1);
    const auto *network = profile->networkDomains();
    check(network && network->input() == input && network->output() != input);
    check(network->output()->capacity == root && network->output()->used == root);
    check(&profile->inputBudget() == inputView && input->used == input->capacity);
    check(profile->permanentInputBytes() == fixed);

    allocations::arm(1);
    const auto repeated = profile->attachNetworkOutput(root);
    const auto repeatCalls = allocations::disarm();
    check(repeated.has_value() && repeatCalls == 0 && profile->networkDomains() == network);
    allocations::arm(1);
    const auto resized = profile->attachNetworkOutput(root + 1);
    const auto resizeCalls = allocations::disarm();
    check(!resized && resized.error().cause == Cause::INVALID_INPUT && resizeCalls == 0);
    check(profile->networkDomains() == network && network->output()->capacity == root);

    check(foreign.trimTo(0).has_value());
    const auto detached = *network;
    std::weak_ptr<Profile> weak = profile;
    profile.reset();
    check(weak.expired() && detached.input() == input && input->used == root + control);
    weak.reset();
    check(input->used == root);

    allocations::arm(0);
    auto eager = Profile::create(root + control, root);
    const auto eagerCalls = allocations::disarm();
    check(eager.has_value() && eagerCalls == 3);
    check((*eager)->networkDomains()->input() == (*eager)->inputBudget().state());
    check((*eager)->inputBudget().usedBytes() == root + control);
}

void attachCatalog(const api::EventRegistry &registry) {
    auto created = Profile::create(8 * MEBIBYTE, std::nullopt);
    check(created.has_value());
    auto profile = std::move(*created);
    core::RecordByteReservation enclosing(profile->inputBudget().state(), 123);
    const auto prepared = profile->prepare(Contract::TICKER, &registry, {{128, 256, 1024}, 4096}, 123);
    check(prepared.has_value());
    const auto catalog = profile->catalog(Contract::TICKER);
    const auto input = profile->inputBudget().state();
    const auto fixed = profile->permanentInputBytes();
    core::RecordByteReservation foreign(input, input->capacity - input->used.load());
    allocations::arm(0);
    const auto attached = profile->attachNetworkOutput(4096);
    const auto calls = allocations::disarm();
    check(attached.has_value() && calls == 1);
    check(profile->catalog(Contract::TICKER) == catalog && profile->permanentInputBytes() == fixed);
    check(catalog->source->input == input && profile->networkDomains()->input() == input);
    check(profile->catalog(Contract::TICKER)->source->registry.schema().sharesIdentityWith(registry.schema()));
}

void publishDomains() {
    auto created = Profile::create(4096, std::nullopt);
    check(created.has_value());
    const auto profile = std::move(*created);
    const auto input = profile->inputBudget().state();
    const auto *inputView = &profile->inputBudget();
    std::latch reading{1};
    std::atomic<bool> done{false};
    std::atomic<bool> correct{false};
    std::jthread reader([profile, input, inputView, &reading, &done, &correct] {
        reading.count_down();

        while (!done.load(std::memory_order_acquire)) {
            if (const auto *domains = profile->networkDomains())
                check(domains->input() == input && domains->output()->capacity == 4096);
        }

        const auto *domains = profile->networkDomains();
        correct.store(domains && domains->input() == input && &profile->inputBudget() == inputView,
                      std::memory_order_relaxed);
    });
    reading.wait();
    const auto attached = profile->attachNetworkOutput(4096);
    done.store(true, std::memory_order_release);
    reader.join();
    check(attached.has_value() && correct.load(std::memory_order_relaxed));
}

void defaultShapes(const api::EventRegistry &registry) {
    const api::RuntimeOptions runtime;

    for (const auto family : FAMILIES) {
        api::EndpointOptions options;
        options.contract = family;

        // A real external registry avoids constructing a default catalog; MIXED keeps its actual certificate gate.
        if (family != Contract::MIXED)
            options.eventRegistry = registry;

        allocations::arm(1);
        const auto result = d::resolveReceivingPolicy(runtime, options);
        const auto calls = allocations::disarm();
        check(calls == 0 && !options.receivingResourcePolicy);

        if (family == Contract::MIXED && !d::qualifiedDefaultReceivingPeak(family)) {
            check(!result && result.error().code == api::ErrorCode::UNSUPPORTED_PROFILE);
            check(result.error().stage == "receiving-byte-default-certificate");
            continue;
        }

        check(result.has_value() && result->defaultSelected);
        const auto &bytes = std::get<api::ReceivingByteResourcePolicy>(result->policy);
        check(bytes.inputBytes == d::DEFAULT_RECEIVING_BASE_INPUT_BYTES + d::DEFAULT_RECEIVING_DNS_INPUT_BYTES &&
              bytes.decodedFrameBytes == 4 * MEBIBYTE);
        check(bytes.ticker.has_value() == (family == Contract::TICKER || family == Contract::MIXED));
        check(bytes.stream.has_value() == (family == Contract::STREAM || family == Contract::MIXED));
        check(bytes.history.has_value() == (family == Contract::HISTORY || family == Contract::MIXED));
        check(bytes.consumer.metadataBytes == MEBIBYTE && bytes.consumer.recordBytes == 8 * MEBIBYTE);
        check(bytes.consumer.batchBytes == 4 * MEBIBYTE && bytes.consumer.callbackBytes == 4 * MEBIBYTE);
        check(bytes.consumer.retainedBytes == 4 * MEBIBYTE && bytes.desiredSubscriptionBytes == 8 * MEBIBYTE);
        check(bytes.work.routeBytes == 65536 && bytes.work.deliveryBytes == 65536 && bytes.work.cleanupBytes == 65536);
        check(!bytes.output);

        for (const auto *lane : {&bytes.ticker, &bytes.stream, &bytes.history}) {
            if (*lane)
                check((*lane)->subscriptionIndexBytes == 32 * MEBIBYTE &&
                      (*lane)->collectorResidentBytes == 32 * MEBIBYTE &&
                      (*lane)->collectorPayloadBytes == 16 * MEBIBYTE && (*lane)->queueResidentBytes == 32 * MEBIBYTE);
        }
    }

    const auto output = d::defaultReceivingNetworkOutput();
    check(output.frameBytes == 65536 && output.residentBytes == 4 * MEBIBYTE);
    check(d::DEFAULT_RECEIVING_RUNTIME_RETAINED_BYTES == 32 * MEBIBYTE);

    for (const auto family : FAMILIES) {
        api::EndpointOptions options;
        options.contract = family;
        allocations::arm(1);
        const auto selected = d::resolveReceivingPolicy(runtime, options);
        const auto calls = allocations::disarm();
        check(calls == 0);

        if (!d::qualifiedDefaultReceivingPeak(family))
            check(!selected && selected.error().stage == "receiving-byte-default-certificate");
        else
            check(selected.has_value() && selected->defaultSelected);
    }
}

void legacyConflicts(const api::EventRegistry &registry) {
    api::RuntimeOptions runtime;
    api::EndpointOptions options;
    options.eventRegistry = registry;
    options.batchRecords = 1;
    auto result = d::resolveReceivingPolicy(runtime, options);
    check(!result && result.error().stage == "receiving-byte-batch-records-conflict");
    options.batchRecords = api::EndpointOptions::MAXIMUM_BATCH_RECORDS;
    options.pendingRecords = 7;
    result = d::resolveReceivingPolicy(runtime, options);
    check(!result && result.error().stage == "receiving-byte-pending-records-conflict");
    options.pendingRecords = api::EndpointOptions::MAXIMUM_PENDING_RECORDS;
    runtime.maximumSymbolsPerSubscription = 3;
    result = d::resolveReceivingPolicy(runtime, options);
    check(!result && result.error().stage == "receiving-byte-selector-count-conflict");
    runtime.maximumSymbolsPerSubscription = api::RuntimeOptions{}.maximumSymbolsPerSubscription;
    options.history.maximumPoints = 3;
    result = d::resolveReceivingPolicy(runtime, options);
    check(!result && result.error().stage == "receiving-byte-history-conflict");

    options.receivingResourcePolicy = api::ReceivingLegacyCountPolicy{};
    options.batchRecords = 1;
    options.pendingRecords = 7;
    runtime.maximumSymbolsPerSubscription = 3;
    allocations::arm(1);
    const auto legacy = d::resolveReceivingPolicy(runtime, options);
    const auto calls = allocations::disarm();
    check(legacy.has_value() && !legacy->defaultSelected && calls == 0);
    check(std::holds_alternative<api::ReceivingLegacyCountPolicy>(legacy->policy));
    check(options.batchRecords == 1 && options.pendingRecords == 7 && options.history.maximumPoints == 3);

    options = api::EndpointOptions{};
    options.eventRegistry = registry;
    runtime = api::RuntimeOptions{};
    const auto ordinary = d::resolveReceivingPolicy(runtime, options);
    check(ordinary.has_value());
    auto explicitBytes = std::get<api::ReceivingByteResourcePolicy>(ordinary->policy);
    explicitBytes.inputBytes = 123456;
    explicitBytes.decodedFrameBytes = 4096;
    explicitBytes.output = api::ReceivingOutputBytes{71, 91};
    options.receivingResourcePolicy = explicitBytes;
    const auto explicitResult = d::resolveReceivingPolicy(runtime, options);
    check(explicitResult.has_value() && !explicitResult->defaultSelected);
    const auto &same = std::get<api::ReceivingByteResourcePolicy>(explicitResult->policy);
    check(same.inputBytes == 123456 && same.output->frameBytes == 71 && same.output->residentBytes == 91);
}

#if defined(ORG_TTLDTOR_QDCXX_FEED_HAS_TLS)
struct NeverCalled final : q::client::CredentialProvider {
    std::size_t calls = 0;

    std::expected<std::size_t, q::client::CredentialError> basicToken(std::span<char16_t>) override {
        ++calls;

        return std::unexpected(q::client::CredentialError::REJECTED);
    }
};

void tlsSizing(const api::EventRegistry &registry) {
    api::EndpointOptions options;
    options.eventRegistry = registry;
    options.tls.emplace();
    auto &tls = *options.tls;
    tls.limits = {524288, 256, 65536, 65536, 255};
    // Synthetic arithmetic-only host maxima, identical to tls_resource_tests; no SDK truth claim.
    tls.host = {5000, 4, 32, 12, 32, 2048, 128, 8, 64, 16, 4, 8, 2, 2, 4096, 1024, 4096, 1, 1, 1800};
    const auto required = q::transport::tlsRequirements(tls.limits, tls.host);
    check(required.has_value());
    tls.sdkInstanceBytes = required->sdk.instanceBytes + 71;
    tls.sdkSharedBytes = required->sdk.sharedBytes;
    tls.residentBytes = std::numeric_limits<std::size_t>::max();
    tls.trustPem = "intentionally unparsed: pure sizing must not enter the SDK";
    tls.referenceIdentity = "example.invalid";
    const auto provider = std::make_shared<NeverCalled>();
    tls.credentials.emplace();
    tls.credentials->provider = provider;
    const api::RuntimeOptions runtime;

    allocations::arm(1);
    const auto cpp = q::transport::detail::TlsRuntimeFactory::sourcePrivateCppBytes();
    const auto result = d::resolveReceivingPolicy(runtime, options);
    const auto calls = allocations::disarm();
    check(cpp.has_value() && result.has_value() && calls == 0 && provider->calls == 0);
    const auto input = std::get<api::ReceivingByteResourcePolicy>(result->policy).inputBytes;
    const auto base = d::DEFAULT_RECEIVING_BASE_INPUT_BYTES + d::DEFAULT_RECEIVING_DNS_INPUT_BYTES;
    check(input == base + tls.sdkInstanceBytes + *cpp);
    tls.sdkSharedBytes += MEBIBYTE;
    const auto sharedChanged = d::resolveReceivingPolicy(runtime, options);
    check(sharedChanged.has_value() &&
          std::get<api::ReceivingByteResourcePolicy>(sharedChanged->policy).inputBytes == input);
    ++tls.sdkInstanceBytes;
    const auto instanceChanged = d::resolveReceivingPolicy(runtime, options);
    check(instanceChanged.has_value() &&
          std::get<api::ReceivingByteResourcePolicy>(instanceChanged->policy).inputBytes == input + 1);
    tls.sdkInstanceBytes = std::numeric_limits<std::size_t>::max() - base - *cpp;
    allocations::arm(1);
    const auto exact = d::resolveReceivingPolicy(runtime, options);
    const auto exactCalls = allocations::disarm();
    check(exact.has_value() && exactCalls == 0);
    check(std::get<api::ReceivingByteResourcePolicy>(exact->policy).inputBytes ==
          std::numeric_limits<std::size_t>::max());
    ++tls.sdkInstanceBytes;
    allocations::arm(1);
    const auto overflow = d::resolveReceivingPolicy(runtime, options);
    const auto overflowCalls = allocations::disarm();
    check(!overflow && overflowCalls == 0 && overflow.error().code == api::ErrorCode::RESOURCE_LIMIT &&
          overflow.error().stage == "receiving-byte-default-input-overflow");
    check(overflow.error().receivingResource.has_value());
    check(overflow.error().receivingResource->domain == api::ReceivingResourceDomain::INPUT);
    check(overflow.error().receivingResource->cause == api::ReceivingResourceCause::OVERSIZED);
    tls.sdkInstanceBytes = required->sdk.instanceBytes - 1;
    const auto shortInstance = d::resolveReceivingPolicy(runtime, options);
    check(!shortInstance && shortInstance.error().stage == "endpoint-tls-allowance");
    check(provider->calls == 0 && !options.receivingResourcePolicy);
}
#else
void tlsUnavailable(const api::EventRegistry &registry) {
    api::EndpointOptions options;
    options.eventRegistry = registry;
    options.tls.emplace();
    allocations::arm(1);
    const auto result = d::resolveReceivingPolicy({}, options);
    const auto calls = allocations::disarm();
    check(!result && result.error().stage == "endpoint-tls-unavailable" && calls == 0);
}
#endif
} // namespace

int main() {
    if (!core::qualifiedRecordControlBytes<Profile>()) {
        const auto refused = Profile::create(4096, std::nullopt);
        check(!refused && refused.error().cause == Cause::UNSUPPORTED_PROFILE);
        api::EndpointOptions options;
        const api::RuntimeOptions runtime;
        allocations::arm(1);
        const auto defaults = d::resolveReceivingPolicy(runtime, options);
        const auto calls = allocations::disarm();
        check(!defaults && defaults.error().code == api::ErrorCode::UNSUPPORTED_PROFILE && calls == 0);
        std::puts("Unknown ABI: explicit default/profile refusals verified; no qualified geometry claim.");

        return 0;
    }

    const auto registry = externalRegistry();
    attachControls();
    attachCatalog(registry);
    publishDomains();
    defaultShapes(registry);
    legacyConflicts(registry);
#if defined(ORG_TTLDTOR_QDCXX_FEED_HAS_TLS)
    tlsSizing(registry);
#else
    tlsUnavailable(registry);
#endif
    std::puts("Receiving default pure contract checks passed; no runtime bootstrap or SDK entry.");
}
