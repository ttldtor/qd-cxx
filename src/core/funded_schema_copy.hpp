// Copyright (c) 2026 ttldtor.
// SPDX-License-Identifier: BSL-1.0
#pragma once
#include "../detail/owned_storage_geometry.hpp"
#include "qualified_record_control.hpp"

namespace org::ttldtor::qdcxx::core::detail {
enum class SchemaCopyError {
    INVALID_INPUT,
    UNSUPPORTED_PROFILE,
    RESOURCE_LIMIT,
    OVERSIZED,
    OCCUPIED,
    ALLOCATION_FAILURE
};

/** Keep the registry wrapper alive and identify its three independently shared backing allocations or groups. */
struct FundedSchemaOrigin {
    std::shared_ptr<const LocalSchema> schema; ///< Its address identifies the registry state containing this schema.
    const void
        *wrapperKey{}; ///< The wrapper has its own coallocation, even when another wrapper holds the same registry.
    std::size_t wrapperBytes{};
    std::size_t registryBytes{}; ///< Registry state and declaration backing, excluding shared schema provenance.
    const void *identityKey{}; ///< Shared provenance retained by record contexts and independently created registries.
    std::size_t identityBytes{};
};

/** The copied declarations are destroyed before their prepaid backing and origin alias. */
struct FundedSchemaCopy {
    RecordByteReservation backing;
    std::shared_ptr<const LocalSchema> origin;
    LocalSchema schema;

    FundedSchemaCopy(RecordByteReservation credit, std::shared_ptr<const LocalSchema> source,
                     LocalSchema value) noexcept
        : backing(std::move(credit)), origin(std::move(source)), schema(std::move(value)) {
    }

    FundedSchemaCopy(FundedSchemaCopy &&) noexcept = default;
    FundedSchemaCopy &operator=(FundedSchemaCopy &&) = delete;
};

/** Apply the regular bounded-copy limits without allocating or changing the source. */
std::expected<void, SchemaError> validateSchemaCopy(const LocalSchema &source, SchemaLimits limits) noexcept;
/** Price exact fresh copy requests. The shared source identity remains with the supplied origin. */
std::expected<std::size_t, SchemaCopyError> schemaCopyBytes(const LocalSchema &source, SchemaLimits limits) noexcept;
/** Acquire complete copy backing from the supplied input generation before copying the first record. */
std::expected<FundedSchemaCopy, SchemaCopyError> copyFundedSchema(std::shared_ptr<const LocalSchema> origin,
                                                                  SchemaLimits limits,
                                                                  const std::shared_ptr<RecordByteState> &input,
                                                                  std::size_t fixedBytes);

struct FundedSchemaFactory {
    /** Return the local ordinal; a receiver must match the resulting record against its own origin. */
    static std::int32_t localRecordId(const RecordContext &context) noexcept {
        return context.localId_;
    }

    /** During a fixed SDK factory, detach only the escaping final identity from the already admitted peak. */
    static std::expected<LocalSchema, SchemaError> create(std::span<const LocalRecord> records, SchemaLimits limits,
                                                          LocalProfile profile, RecordByteReservation *prepaid);
    /** Borrow identity information from an independently retained decoded context. */
    static const void *identityKey(const RecordContext &source) noexcept;
    static std::size_t identityBytes(const RecordContext &source) noexcept;
    static const void *identityKey(const LocalSchema &source) noexcept;
    static std::size_t identityBytes(const LocalSchema &source) noexcept;
    static std::weak_ptr<const void> weakIdentity(const LocalSchema &source) noexcept;
    static qdcxx::detail::storage_geometry::Profile profile() noexcept;
};
} // namespace org::ttldtor::qdcxx::core::detail
