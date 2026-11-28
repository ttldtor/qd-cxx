// Copyright (c) 2026 ttldtor.
// SPDX-License-Identifier: BSL-1.0
#include "receiving_byte_profile.hpp"

namespace org::ttldtor::qdcxx::api::detail {
namespace {
using namespace core::detail;
constexpr std::array FAMILIES{DeliveryContract::TICKER, DeliveryContract::STREAM, DeliveryContract::HISTORY};

ByteCatalogFailure domainFailure(RecordBlockError error) noexcept {
    switch (error) {
    case RecordBlockError::ALLOCATION_FAILURE:
        return {ByteCatalogError::ALLOCATION_FAILURE};
    case RecordBlockError::WOULD_BLOCK:
        return {ByteCatalogError::OCCUPIED};
    case RecordBlockError::WRONG_CONTEXT:
        return {ByteCatalogError::UNSUPPORTED_PROFILE};
    default:
        return {ByteCatalogError::OVERSIZED};
    }
}
} // namespace

CatalogResult<std::shared_ptr<ReceivingByteProfile>>
ReceivingByteProfile::create(std::size_t inputBytes, std::optional<std::size_t> outputBytes) {
    constexpr auto counter = qualifiedRecordControlBytes<RecordByteState>();
    constexpr auto control = qualifiedRecordControlBytes<ReceivingByteProfile>();

    if (!counter || !control)
        return std::unexpected(ByteCatalogFailure{ByteCatalogError::UNSUPPORTED_PROFILE});

    const auto fixed = *counter + *control;

    if (inputBytes < fixed || (outputBytes && *outputBytes < *counter))
        return std::unexpected(ByteCatalogFailure{ByteCatalogError::OVERSIZED});

    try {
        if (outputBytes) {
            auto domains = SourceByteDomains::create(inputBytes, *outputBytes);

            if (!domains)
                return std::unexpected(domainFailure(domains.error()));

            RecordBlockAllocator<ReceivingByteProfile> allocator{domains->input()};

            return std::allocate_shared<ReceivingByteProfile>(allocator, Construction{}, std::move(*domains), fixed);
        }

        RecordByteBudget input(inputBytes);
        input.state()->reserve(*counter);
        RecordBlockAllocator<ReceivingByteProfile> allocator{input.state()};

        return std::allocate_shared<ReceivingByteProfile>(allocator, Construction{}, std::move(input), fixed);
    } catch (RecordBlockError error) {
        return std::unexpected(domainFailure(error));
    } catch (const std::bad_alloc &) {
        return std::unexpected(ByteCatalogFailure{ByteCatalogError::ALLOCATION_FAILURE});
    }
}

const RecordByteBudget &ReceivingByteProfile::inputBudget() const noexcept {
    if (const auto *domains = networkDomains())
        return domains->inputBudget();

    return std::get<RecordByteBudget>(domains_);
}

const SourceByteDomains *ReceivingByteProfile::networkDomains() const noexcept {
    return std::get_if<SourceByteDomains>(&domains_);
}

ReceivingCatalogOwner ReceivingByteProfile::catalog(DeliveryContract family) const noexcept {
    const auto pos = std::ranges::find(FAMILIES, family);

    if (pos == FAMILIES.end())
        return {};

    return catalogs_[static_cast<std::size_t>(pos - FAMILIES.begin())];
}

CatalogResult<void> ReceivingByteProfile::prepare(DeliveryContract contract, const EventRegistry *external,
                                                  ByteReceivingLimits limits) {
    const auto family = std::ranges::find(FAMILIES, contract);
    const bool mixed = contract == DeliveryContract::MIXED;

    if (std::ranges::any_of(catalogs_, &ReceivingCatalogOwner::get))
        return std::unexpected(ByteCatalogFailure{ByteCatalogError::INVALID_INPUT});

    if ((!mixed && family == FAMILIES.end()) || (external && (mixed || !external->valid())))
        return std::unexpected(ByteCatalogFailure{ByteCatalogError::INVALID_INPUT});

    const auto &input = inputBudget().state();

    if (external) {
        auto lane = prepareExternalReceivingByteCatalog(*external, input, contract, limits, permanentInputBytes_);

        if (!lane)
            return std::unexpected(lane.error());

        permanentInputBytes_ += (*lane)->source->ownerBytes + (*lane)->ownBytes;
        catalogs_[static_cast<std::size_t>(family - FAMILIES.begin())] = std::move(*lane);

        return {};
    }

    auto registries = prepareDefaultReceivingRegistries(contract, input, permanentInputBytes_);

    if (!registries)
        return std::unexpected(registries.error());

    // Both sides of each sum have already been admitted on the same bounded input domain.
    auto fixed = permanentInputBytes_ + registries->retainedBytes;
    decltype(catalogs_) candidate{};

    for (std::size_t i = 0; i < candidate.size(); ++i) {
        const auto &owner = registries->families[i];

        if (!owner)
            continue;

        // The catalog factory itself includes this complete registry, including shared schema provenance.
        auto lane = prepareReceivingByteCatalog(owner, FAMILIES[i], limits, fixed - owner->ownerBytes);

        if (!lane)
            return std::unexpected(lane.error());

        fixed += (*lane)->ownBytes;
        candidate[i] = std::move(*lane);
    }

    catalogs_ = std::move(candidate);
    permanentInputBytes_ = fixed;

    return {};
}
} // namespace org::ttldtor::qdcxx::api::detail
