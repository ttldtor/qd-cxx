// Copyright (c) 2026 ttldtor.
// SPDX-License-Identifier: BSL-1.0
#pragma once

#include "../mux/queue_replace.hpp"
#include "receiving_byte_settings.hpp"

namespace org::ttldtor::qdcxx::api::detail {
/** Persistent storage domains. Operational queues and source attempts borrow these accounts across reconnects. */
struct EndpointReceivingBytes {
    std::shared_ptr<ReceivingByteProfile> profile;
    ReceivingByteResourcePolicy policy;
    std::array<std::optional<mux::detail::NativeLaneByteDomains>, 3> lanes;

    EndpointReceivingBytes(std::shared_ptr<ReceivingByteProfile> value, ReceivingByteResourcePolicy bytes) noexcept
        : profile(std::move(value)), policy(std::move(bytes)) {
    }
};

/** Prepare the complete selected catalog and lane domains before any operational source is constructed.
 * @param runtime Explicit frontend and value settings.
 * @param options Validated receiving policy and optional caller registry.
 * @param nativeInputBytes Actual operational endpoint control and subscription directory backing.
 * @return Persistent domains, or a detached failure with no published source or queue.
 */
[[nodiscard]] CatalogResult<std::shared_ptr<const EndpointReceivingBytes>>
prepareEndpointReceivingBytes(const RuntimeOptions &runtime, const EndpointOptions &options,
                              std::size_t nativeInputBytes);

/** Construct a family view over existing paid metadata and a shared immutable network snapshot.
 * @param owner Persistent endpoint domains, retained by the returned view.
 * @param settings Existing paid network settings or pure local settings without a network owner.
 * @param family One selected delivery family.
 * @param options Immutable endpoint policy used to derive queue and delivery work.
 * @param network Paid network snapshot, absent for a tape or local historical source.
 * @return Lightweight receiving profile; bindings and schema are shared with the catalog.
 */
[[nodiscard]] ReceivingProfile prepareByteReceivingLane(std::shared_ptr<const EndpointReceivingBytes> owner,
                                                        ReceivingSettings settings, DeliveryContract family,
                                                        const EndpointOptions &options,
                                                        std::shared_ptr<const ReceivingByteNetwork> network = {});
} // namespace org::ttldtor::qdcxx::api::detail
