// Copyright (c) 2026 ttldtor.
// SPDX-License-Identifier: BSL-1.0
#pragma once

#include "../core/funded_schema_copy.hpp"
#include "qd/client/endpoint_options.hpp"

namespace org::ttldtor::qdcxx::client::detail {

/** Build the network configuration from an existing immutable origin and prepaid SDK settings. */
struct FundedEndpointOptions {
    /** Exact allocate_shared request for endpoint state on a qualified standard library. */
    [[nodiscard]] static std::optional<std::size_t> controlBytes() noexcept;

    /** The fixed INPUT floor includes its counter and immutable endpoint owners, excluding settingsBacking.
     * A zero floor counts the counter alone. Physical refusals alone write to pressure.
     */
    [[nodiscard]] static std::expected<EndpointOptions, EndpointDiagnostic>
    create(std::shared_ptr<const core::LocalSchema> origin, EndpointSettings &&settings,
           core::detail::RecordByteReservation &&settingsBacking,
           const std::shared_ptr<core::detail::RecordByteState> &input,
           core::detail::RecordBlockError *pressure = nullptr, std::size_t permanentInputBytes = 0);
};

} // namespace org::ttldtor::qdcxx::client::detail
