// Copyright (c) 2026 ttldtor.
// SPDX-License-Identifier: BSL-1.0
#pragma once

#include "../core/source_byte_domains.hpp"
#include "receiving_byte_catalog.hpp"

namespace org::ttldtor::qdcxx::api::detail {
/** Persistent byte domains and immutable receiving catalogs shared by one endpoint's source epochs.
 * Only the constructing thread may call prepare. After successful preparation readers borrow the published profile.
 */
class ReceivingByteProfile final {
    using Domains = std::variant<core::detail::RecordByteBudget, core::detail::SourceByteDomains>;

    class Construction {
        friend class ReceivingByteProfile;
        Construction() = default;
    };

    Domains domains_;
    std::array<ReceivingCatalogOwner, 3> catalogs_{};
    std::size_t permanentInputBytes_{};

    public:
    ReceivingByteProfile(Construction, Domains domains, std::size_t fixed) noexcept
        : domains_(std::move(domains)), permanentInputBytes_(fixed) {
    }

    ReceivingByteProfile(const ReceivingByteProfile &) = delete;
    ReceivingByteProfile &operator=(const ReceivingByteProfile &) = delete;

    /** Admit the domain controls and profile control before any catalog factory is entered.
     * Omit outputBytes for a local source. Each specified capacity includes its own counter.
     */
    static CatalogResult<std::shared_ptr<ReceivingByteProfile>> create(std::size_t inputBytes,
                                                                       std::optional<std::size_t> outputBytes);

    /** Publish every selected family together. Failed admissions leave this profile available for another attempt. */
    CatalogResult<void> prepare(DeliveryContract contract, const EventRegistry *external, ByteReceivingLimits limits);

    const core::detail::RecordByteBudget &inputBudget() const noexcept;
    const core::detail::SourceByteDomains *networkDomains() const noexcept;

    /** Includes the input counter, the profile and the union of immutable catalog and registry owners. */
    std::size_t permanentInputBytes() const noexcept {
        return permanentInputBytes_;
    }

    /** Copy the existing family handle. Unconfigured families have no catalog. */
    ReceivingCatalogOwner catalog(DeliveryContract family) const noexcept;
};
} // namespace org::ttldtor::qdcxx::api::detail
