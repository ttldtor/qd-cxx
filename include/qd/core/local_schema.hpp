// Copyright (c) 2026 ttldtor.
// SPDX-License-Identifier: BSL-1.0

#pragma once

#include "qd/core/serial_field_type.hpp"

#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <variant>
#include <vector>

namespace org::ttldtor::qdcxx::core {
namespace detail {
struct FundedSchemaFactory;
class RecordByteReservation;
} // namespace detail

/** Validation failures for the bounded resolved local input. */
enum class SchemaError {
    INVALID_SCHEMA,      ///< Invalid identity, name, duplicate key or dangling target.
    UNSUPPORTED_PROFILE, ///< Time or field/profile identity outside the explicitly selected subset.
    RESOURCE_LIMIT,      ///< Caller logical-element budget exceeded.
    ALLOCATION_FAILURE   ///< Owned copy could not be allocated.
};

/** One logical field; its position is its record-local identity, independent of source slots. */
struct LocalField {
    std::int32_t serialTypeId; ///< Full type, validated against the explicitly selected local profile.
};

/** Explicit record-scoped key, already resolved by the caller. */
struct FieldLookup {
    std::u16string name; ///< Owned key; no heuristic aliases are manufactured.
    std::size_t fieldId; ///< Logical field position in the containing record.
};

/** Two logical signed32 fields proven to occupy source integer slots zero and one. */
struct IndexedTimePairInt32 {
    std::size_t firstField;  ///< Logical high-word field ID, independent of wire order.
    std::size_t secondField; ///< Distinct logical low-word field ID.
    bool allowVoid = false;  ///< Explicitly allow one zero-width contributor; full removal time remains metadata.
};

/** One logical signed64 field proven to occupy both source time slots. */
struct IndexedTimeSingleInt64 {
    std::size_t field; ///< Logical field ID; no physical VOID tail is materialized.
};

/** One exact COMPACT_INT low word with a physical VOID high slot omitted from logical fields. */
struct IndexedTimeLowInt32 {
    std::size_t field; ///< Logical low-word contributor; normal source high word is zero.
};

/** Finite explicit source-time mapping; never inferred from a record or field name. */
using IndexedTimeLayout = std::variant<IndexedTimePairInt32, IndexedTimeSingleInt64, IndexedTimeLowInt32>;

/** Loader-independent input subset; not a serialized DataScheme. */
struct LocalRecord {
    std::int32_t id;                  ///< Local identity, required to equal the record position.
    std::u16string name;              ///< Exact nonempty well-formed UTF-16 record name.
    bool hasTime;                     ///< Explicit source indexing; requires a supported layout in BINARY_FIELDS_V1.
    std::vector<LocalField> fields;   ///< Ordered logical fields, with no synthetic slots.
    std::vector<FieldLookup> lookups; ///< Unique record keys with valid targets covering every field.
    std::optional<IndexedTimeLayout> indexedTimeLayout{}; ///< Owned logical IDs; absent for ordinary records.
};

/** Mandatory finite logical budgets for an owned schema. */
struct SchemaLimits {
    std::size_t records;        ///< Maximum record count.
    std::size_t fields;         ///< Maximum total logical field count.
    std::size_t lookups;        ///< Maximum total explicit key count.
    std::size_t nameUnits;      ///< Maximum UTF-16 units in one record/key name.
    std::size_t totalNameUnits; ///< Maximum aggregate record/key units, counting repeats across scopes.
};

/** Owned opaque provenance for one immutable local record; default contexts never match.
 * Copies share the fixed identity; moves transfer it and leave the source invalid. Tokens survive
 * schema destruction but retain neither declarations nor record payloads. Separately created schemas
 * have distinct provenance even when every declaration is equal. Independent token objects may be
 * read/released on different threads; concurrent assignment to the same object requires synchronization.
 * See spec/schema/RECORD-OWNERSHIP.md for the complete ownership and invalidation contract.
 */
class RecordContext {
    struct Identity;
    std::shared_ptr<const Identity> identity_;
    std::int32_t localId_ = -1;

    friend class LocalSchema;
    friend class SchemaIdentity;
    friend struct detail::FundedSchemaFactory;
    /** Retain one validated schema identity and record selection.
     * @param identity Fixed-size owned identity, independent of schema declarations.
     * @param localId Validated local record ID.
     */
    RecordContext(std::shared_ptr<const Identity> identity, std::int32_t localId) noexcept;

    public:
    /** Construct an invalid context for untagged caller values. */
    RecordContext() noexcept = default;
    /** Inspect whether a source schema supplied this context.
     * @return True only for a valid owned schema/record selection.
     */
    [[nodiscard]] bool valid() const noexcept;
    /** Compare provenance without inspecting schema names or values.
     * @param other Context to compare; invalid contexts never match.
     * @return True only for the same live identity and local record ID.
     */
    [[nodiscard]] bool matches(const RecordContext &other) const noexcept;
};

/** Fixed owning schema provenance, including an empty catalog; never retains declarations. */
class SchemaIdentity {
    std::shared_ptr<const RecordContext::Identity> identity_; ///< Shared fixed provenance only.
    friend class LocalSchema;
    /** Retain validated provenance without copying declarations.
     * @param identity Existing immutable schema origin, or empty for a moved-from schema.
     */
    explicit SchemaIdentity(std::shared_ptr<const RecordContext::Identity> identity) noexcept;

    public:
    /** Construct an invalid token, which never matches another token. */
    SchemaIdentity() noexcept = default;
    /** Inspect whether a validated schema supplied this token.
     * @return True for a retained origin, including an empty schema catalog.
     */
    [[nodiscard]] bool valid() const noexcept;
    /** Compare exact retained origins without examining record counts or declarations.
     * @param other Possibly invalid independent token.
     * @return True only for the same valid origin; invalid tokens never match.
     */
    [[nodiscard]] bool matches(const SchemaIdentity &other) const noexcept;
};

/** Validated owned immutable subset; no protocol or loading dependency.
 * Creation copies declarations; copies own independent declarations with the same provenance.
 * Const access may be concurrent while no thread moves, assigns or destroys the same object.
 * Borrowed declarations do not keep this owner alive; retaining a RecordContext is insufficient.
 * See spec/schema/RECORD-OWNERSHIP.md for copy, move, thread and foreign-schema rules.
 */
class LocalSchema {
    friend struct detail::FundedSchemaFactory;
    std::vector<LocalRecord> records_;
    LocalProfile profile_;
    std::shared_ptr<const RecordContext::Identity> identity_;
    std::size_t storageBytes_ = 0; ///< Immutable conservative capacity total, refreshed for each owned copy.

    /** Measure actual owned capacities after construction/copy without allocating.
     * @return Conservative backing/metadata bytes, saturated on arithmetic overflow.
     */
    [[nodiscard]] std::size_t measureStorageBytes() const noexcept;

    /** Copy a fully validated input.
     * @param records Borrowed validated records, copied into this object.
     * @param profile Validated exact-type policy retained with the schema.
     * @param prepaid Optional identity-allocation credit transferred to its allocator; null uses ordinary allocation.
     */
    explicit LocalSchema(std::span<const LocalRecord> records, LocalProfile profile,
                         detail::RecordByteReservation *prepaid = nullptr);

    public:
    /** Copy declarations and recompute their actual new capacities, preserving provenance.
     * @param other Immutable source schema, borrowed during the copy.
     */
    LocalSchema(const LocalSchema &other);
    /** Transfer declarations and cached accounting without allocating.
     * @param other Source schema, left with invalid provenance and fixed-object accounting.
     */
    LocalSchema(LocalSchema &&other) noexcept;
    /** Publish a fully constructed independent declaration copy.
     * @param other Immutable source; allocation failure leaves this schema unchanged.
     * @return This schema, retaining the source provenance on success.
     */
    LocalSchema &operator=(const LocalSchema &other);
    /** Release old declarations and transfer complete ownership/accounting.
     * @param other Source schema; self-move preserves state.
     * @return This schema; the source retains only fixed-object accounting.
     */
    LocalSchema &operator=(LocalSchema &&other) noexcept;
    /** Validate all input before publishing an owned schema.
     * @param records Borrowed input, unchanged during the call; may be empty.
     * @param limits Required logical-element bounds, including zero.
     * @param profile Explicit exact-type subset; omission preserves the type-8 contract.
     * @return Owned immutable schema or first error; allocation exceptions are translated.
     */
    [[nodiscard]] static std::expected<LocalSchema, SchemaError>
    create(std::span<const LocalRecord> records, SchemaLimits limits,
           LocalProfile profile = LocalProfile::COMPACT_INT_V1);

    /** Copy within explicit storage limits while preserving immutable provenance.
     * @param limits Required logical counts and name limits for the complete copy.
     * @return Independent owned declarations with the same identity, or resource/allocation error.
     */
    [[nodiscard]] std::expected<LocalSchema, SchemaError> boundedCopy(SchemaLimits limits) const;

    /** Inspect cached conservative backing and fixed metadata in constant time without allocating.
     * Inline string capacity is included conservatively; shared provenance is counted in each owner.
     * Allocator bookkeeping outside allocation requests and caller-created independent copies are excluded.
     * @return Bytes held by this schema, including capacity beyond current logical sizes; fixed-object size when moved
     * from.
     */
    [[nodiscard]] std::size_t storageBytes() const noexcept;

    /** Compare immutable schema provenance, including for empty schemas.
     * @param other Schema whose identity is compared without examining declarations.
     * @return True only for the same valid provenance; moved-from schemas never match.
     */
    [[nodiscard]] bool sharesIdentityWith(const LocalSchema &other) const noexcept;

    /** Retain fixed schema provenance without copying declarations or allocating.
     * @return Owning token, valid for an empty catalog and invalid after this schema was moved from.
     */
    [[nodiscard]] SchemaIdentity identity() const noexcept;

    /** Obtain owned provenance for manually supplied or decoded local values.
     * @param localId Explicit record position in this schema.
     * @return Owned context, or invalid context for an out-of-range ID or moved-from schema.
     */
    [[nodiscard]] RecordContext recordContext(std::int32_t localId) const noexcept;

    /** Resolve an owning record context within this schema's immutable provenance in constant time.
     * @param context Context from this schema, a provenance-preserving copy, or an unrelated owner.
     * @return Local record position, or empty for an invalid or foreign context or a moved-from schema.
     */
    [[nodiscard]] std::optional<std::int32_t> recordId(const RecordContext &context) const noexcept;

    /** Inspect the immutable exact-type policy.
     * @return The profile selected during validation.
     */
    [[nodiscard]] LocalProfile profile() const noexcept {
        return profile_;
    }

    /** Inspect validated records without permitting mutation.
     * @return View valid until this schema is destroyed, moved from or assigned.
     */
    [[nodiscard]] std::span<const LocalRecord> records() const noexcept;
};

} // namespace org::ttldtor::qdcxx::core
