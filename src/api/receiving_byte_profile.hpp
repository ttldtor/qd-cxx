// Copyright (c) 2026 ttldtor.
// SPDX-License-Identifier: BSL-1.0
#pragma once

#include "../core/source_byte_domains.hpp"
#include "receiving_byte_catalog.hpp"

#include <atomic>

namespace org::ttldtor::qdcxx::api::detail {
/** Persistent byte domains and immutable receiving catalogs shared by one endpoint's source epochs.
 * Only the constructing thread may call prepare. After successful preparation readers borrow the published profile.
 */
class ReceivingByteProfile final {
    class Construction {
        friend class ReceivingByteProfile;
        Construction() = default;
    };

    core::detail::RecordByteBudget input_;
    std::optional<core::detail::SourceByteDomains> network_;
    std::atomic<const core::detail::SourceByteDomains *> networkView_{nullptr};
    std::array<ReceivingCatalogOwner, 3> catalogs_{};
    std::size_t permanentInputBytes_{};

    public:
    ReceivingByteProfile(Construction, core::detail::RecordByteBudget input,
                         std::optional<core::detail::SourceByteDomains> network, std::size_t fixed) noexcept
        : input_(std::move(input)), network_(std::move(network)), permanentInputBytes_(fixed) {
        if (network_)
            networkView_.store(&*network_, std::memory_order_relaxed);
    }

    ReceivingByteProfile(const ReceivingByteProfile &) = delete;
    ReceivingByteProfile &operator=(const ReceivingByteProfile &) = delete;

    /** Admit the domain controls and profile control before any catalog factory is entered.
     * Omit outputBytes for a local source. Each specified capacity includes its own counter.
     */
    static CatalogResult<std::shared_ptr<ReceivingByteProfile>> create(std::size_t inputBytes,
                                                                       std::optional<std::size_t> outputBytes);

    /** Publish every selected family together. Failed admissions leave this profile available for another attempt.
     * additionalPermanentInputBytes prices the enclosing control and operational directory required alongside
     * every catalog. The caller admits their physical backing before entering any source or SDK operation.
     */
    CatalogResult<void> prepare(DeliveryContract contract, const EventRegistry *external, ByteReceivingLimits limits,
                                std::size_t additionalPermanentInputBytes = 0);

    /** Once-only OUTPUT attachment by the serialized producer, before publishing its first network intent.
     * Existing INPUT references, reservations and catalogs remain valid. Concurrent readers see either no network
     * domains or the complete immutable pair. The profile owner must outlive every borrowed domain view.
     * Same-capacity retries succeed without allocation; a different capacity refuses without replacing the pair.
     */
    CatalogResult<void> attachNetworkOutput(std::size_t outputBytes);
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
