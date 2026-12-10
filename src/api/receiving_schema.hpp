// Copyright (c) 2026 ttldtor.
// SPDX-License-Identifier: BSL-1.0
#pragma once

#include "qd/core/local_schema.hpp"

#include <memory>
#include <variant>

namespace org::ttldtor::qdcxx::api::detail {
/** Legacy preparation owns declarations by value. Byte preparation retains the existing paid immutable schema.
 * A moved-from shared view may only be destroyed or assigned; it no longer provides declarations.
 */
class ReceivingSchema {
    std::variant<core::LocalSchema, std::shared_ptr<const core::LocalSchema>> value_;

    public:
    /** @param schema Owned legacy declarations transferred into this value. */
    explicit ReceivingSchema(core::LocalSchema schema) : value_(std::move(schema)) {
    }

    /** @param schema Non-null immutable paid declarations, retained without copying. */
    explicit ReceivingSchema(std::shared_ptr<const core::LocalSchema> schema) noexcept : value_(std::move(schema)) {
    }

    /** @return Declarations borrowed while this non-moved-from view remains alive. */
    [[nodiscard]] const core::LocalSchema &get() const noexcept {
        if (const auto *owned = std::get_if<core::LocalSchema>(&value_)) {
            return *owned;
        }

        return *std::get<std::shared_ptr<const core::LocalSchema>>(value_);
    }

    /** @return Same immutable declarations, permitting existing schema-consuming APIs. */
    operator const core::LocalSchema &() const noexcept {
        return get();
    }

    /** @return Borrowed declarations in local ID order. */
    [[nodiscard]] auto records() const noexcept {
        return get().records();
    }

    /** @param id Local record ID. @return Owning provenance, invalid when the ID is outside this schema. */
    [[nodiscard]] auto recordContext(std::int32_t id) const noexcept {
        return get().recordContext(id);
    }

    /** @param context Owning record provenance. @return Local ID, or no value for foreign/invalid provenance. */
    [[nodiscard]] auto recordId(const core::RecordContext &context) const noexcept {
        return get().recordId(context);
    }

    /** @return Existing binary-field interpretation policy. */
    [[nodiscard]] auto profile() const noexcept {
        return get().profile();
    }

    /** @param other Independently retained schema. @return Whether both declarations use the same provenance. */
    [[nodiscard]] bool sharesIdentityWith(const core::LocalSchema &other) const noexcept {
        return get().sharesIdentityWith(other);
    }

    /** @return Underlying declaration storage estimate; sharing this view creates no second declaration allocation. */
    [[nodiscard]] auto storageBytes() const noexcept {
        return get().storageBytes();
    }
};
} // namespace org::ttldtor::qdcxx::api::detail
