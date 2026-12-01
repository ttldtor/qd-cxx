// Copyright (c) 2026 ttldtor.
// SPDX-License-Identifier: BSL-1.0
#pragma once

#include "../core/funded_schema_copy.hpp"
#include "../core/source_byte_domains.hpp"
#include "../protocol/source_writer_layouts.hpp"
#include "qd/client/endpoint_options.hpp"

namespace org::ttldtor::qdcxx::transport::detail {

/** Immutable source configuration kept independently of the caller and shared by all attempts. */
struct SourceRecoveryProfile {
    core::detail::SourceByteDomains domains;
    core::detail::FundedSchemaOrigin origin;
    client::EndpointOptions endpoint;
    std::shared_ptr<const protocol::detail::SourceWriterLayouts> blueprint;
    std::size_t permanentInputBytes;  ///< Includes the INPUT control and persistent endpoint configuration.
    std::size_t permanentOutputBytes; ///< Includes the blueprint; excludes the OUTPUT control and epoch writer.
    std::size_t decodedFrameBytes;
    std::size_t outputFrameBytes;
};

} // namespace org::ttldtor::qdcxx::transport::detail
