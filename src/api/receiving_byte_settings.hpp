// Copyright (c) 2026 ttldtor.
// SPDX-License-Identifier: BSL-1.0
#pragma once

#include "../transport/source_recovery_profile.hpp"
#include "qd/transport/tls_runtime.hpp"
#include "receiving_byte_profile.hpp"

namespace org::ttldtor::qdcxx::api::detail {
/** Immutable-by-publication native configuration for one selected family. Its spans borrow the catalog. */
struct ReceivingByteLane {
    SelectedReceivingPlan plan;
    SelectedReceivingBindings selected;
    core::detail::FundedSchemaOrigin origin;
    ReceivingLaneBytes grants;
    ReceivingWorkBytes work;
    core::SubscriptionSelectorPolicy selectors;
    bool unitaryOrderSources;
    std::size_t bindingCopyBytes; ///< Additional retained INPUT when the selection needs contiguous copies.

    [[nodiscard]] collectors::TickerOptions tickerOptions() const noexcept;
    [[nodiscard]] collectors::HistoryOptions historyOptions() const noexcept;
};

/** Select from the endpoint catalog. extraFixedInputBytes covers other persistent owners outside the profile. */
[[nodiscard]] CatalogResult<ReceivingByteLane>
selectReceivingByteLane(const ReceivingByteProfile &profile, const EndpointOptions &options, DeliveryContract family,
                        EventSelection selection, std::size_t extraFixedInputBytes = 0);

/** Select the common schema-bearing catalog and verify all three MIXED origins share one input and provenance. */
[[nodiscard]] ReceivingCatalogOwner receivingNetworkCatalog(const std::array<ReceivingCatalogOwner, 3> &families,
                                                            DeliveryContract contract) noexcept;

/** One paid immutable network configuration. INPUT and OUTPUT belong to the persistent endpoint. */
struct ReceivingByteNetwork {
    std::shared_ptr<const ReceivingByteProfile> profile;
    core::detail::FundedSchemaOrigin origin;
    client::EndpointOptions endpoint;
    protocol::detail::SourceWriterLayouts blueprint;
    transport::RecoveryOptions recovery;
    std::optional<transport::TlsOptions> tls;
    std::size_t permanentInputBytes;
    std::size_t decodedFrameBytes;
    std::size_t outputFrameBytes;
};

enum class ReceivingSettingsDomain { NONE, INPUT, OUTPUT };

struct ReceivingByteSettingsFailure {
    protocol::detail::SourceLayoutError cause;
    ReceivingSettingsDomain domain;
    std::optional<client::EndpointDiagnostic> endpoint;
};

/** Resolve pure local decode/native budgets without allocating QTP output or a network settings owner. */
[[nodiscard]] CatalogResult<client::EndpointSettings>
prepareReceivingByteLocalSettings(const ReceivingByteProfile &profile, const RuntimeOptions &runtime,
                                  const EndpointOptions &options);

/** Build the network snapshot synchronously from explicit caller values. Additional permanent INPUT is owned by the
 * caller throughout use. */
[[nodiscard]] std::expected<std::shared_ptr<const ReceivingByteNetwork>, ReceivingByteSettingsFailure>
prepareReceivingByteNetwork(std::shared_ptr<const ReceivingByteProfile> profile, const RuntimeOptions &runtime,
                            const EndpointOptions &options, std::string_view host, std::uint16_t port,
                            std::size_t additionalPermanentInputBytes = 0);

/** Construct Recovery's data-only handoff. Its existing blueprint and schema remain alive across epochs. */
[[nodiscard]] inline transport::detail::SourceRecoveryProfile
receivingSourceRecoveryProfile(const std::shared_ptr<const ReceivingByteNetwork> &network) noexcept {
    return {*network->profile->networkDomains(),
            network->origin,
            network->endpoint,
            {network, &network->blueprint},
            network->permanentInputBytes,
            network->blueprint.backing.size(),
            network->decodedFrameBytes,
            network->outputFrameBytes};
}
} // namespace org::ttldtor::qdcxx::api::detail
