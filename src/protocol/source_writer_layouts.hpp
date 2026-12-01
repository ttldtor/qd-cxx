// Copyright (c) 2026 ttldtor.
// SPDX-License-Identifier: BSL-1.0
#pragma once

#include "../core/qualified_record_control.hpp"
#include "qd/protocol/subscription_writer.hpp"

namespace org::ttldtor::qdcxx::protocol::detail {

enum class SourceLayoutError {
    UNSUPPORTED_PROFILE,
    INVALID_LAYOUT,
    OVERSIZED,
    OCCUPIED,
    WORK_LIMIT,
    ALLOCATION_FAILURE
};

/** One complete original or epoch-copy layout, prepaid before the first nested allocation. */
struct SourceWriterLayouts {
    core::detail::RecordByteReservation backing;
    std::vector<OutgoingRecord> records;

    explicit SourceWriterLayouts(core::detail::RecordByteReservation credit) noexcept : backing(std::move(credit)) {
    }

    SourceWriterLayouts(SourceWriterLayouts &&) noexcept = default;
    SourceWriterLayouts &operator=(SourceWriterLayouts &&) = delete;

    private:
    using Result = std::expected<SourceWriterLayouts, SourceLayoutError>;
    using Status = std::expected<void, SourceLayoutError>;
    static constexpr auto PROFILE = qdcxx::detail::storage_geometry::translationUnitProfile();

    /** This walk charges the two actual passes and preserves the first field alias used by the receiving SDK. */
    template <class Record>
    static Status walk(std::span<const Record> source, SubscriptionWriterWork &work, std::size_t &total,
                       std::vector<OutgoingRecord> *destination) {
        const auto array = [&](std::size_t count, std::size_t width) {
            if (count > (std::numeric_limits<std::size_t>::max() - total) / width)
                return false;

            total += count * width;

            return true;
        };
        auto name = [&](std::u16string_view text) -> Status {
            if (work.textUnits < text.size())
                return std::unexpected(SourceLayoutError::WORK_LIMIT);

            work.textUnits -= text.size();

            if (!destination) {
                const auto bytes = qdcxx::detail::storage_geometry::textRequest(PROFILE, text.size());

                if (!bytes || !array(*bytes, 1))
                    return std::unexpected(SourceLayoutError::OVERSIZED);
            }

            return {};
        };

        if (destination)
            destination->reserve(source.size());
        else if (!array(source.size(), sizeof(OutgoingRecord)))
            return std::unexpected(SourceLayoutError::OVERSIZED);

        for (const auto &row : source) {
            if (!work.visits)
                return std::unexpected(SourceLayoutError::WORK_LIMIT);

            --work.visits;
            std::u16string_view recordName;
            std::int32_t sender, local;

            if constexpr (std::is_same_v<Record, core::LocalRecord>) {
                recordName = row.name;
                sender = local = row.id;
            } else {
                recordName = row.wireName;
                sender = row.senderId;
                local = row.localRecordId;
            }

            if (const auto checked = name(recordName); !checked)
                return checked;

            if (destination) {
                destination->push_back({sender, local, std::u16string(recordName), {}});
                destination->back().fields.reserve(row.fields.size());
            } else if (!array(row.fields.size(), sizeof(OutgoingField))) {
                return std::unexpected(SourceLayoutError::OVERSIZED);
            }

            for (std::size_t index = 0; index < row.fields.size(); ++index) {
                if (!work.visits)
                    return std::unexpected(SourceLayoutError::WORK_LIMIT);

                --work.visits;
                std::u16string_view fieldName;
                std::int32_t id;

                if constexpr (std::is_same_v<Record, core::LocalRecord>) {
                    id = static_cast<std::int32_t>(index);

                    for (const auto &alias : row.lookups) {
                        if (!work.visits)
                            return std::unexpected(SourceLayoutError::WORK_LIMIT);

                        --work.visits;

                        if (alias.fieldId == index) {
                            fieldName = alias.name;
                            break;
                        }
                    }

                    if (fieldName.empty())
                        return std::unexpected(SourceLayoutError::INVALID_LAYOUT);
                } else {
                    fieldName = row.fields[index].wireName;
                    id = row.fields[index].localFieldId;
                }

                if (const auto checked = name(fieldName); !checked)
                    return checked;

                if (destination)
                    destination->back().fields.push_back(
                        {std::u16string(fieldName), row.fields[index].serialTypeId, id});
            }
        }

        return {};
    }

    template <class Record>
    static Result materialize(std::span<const Record> source,
                              const std::shared_ptr<core::detail::RecordByteState> &output, std::size_t fixedBytes,
                              SubscriptionWriterWork &work) {
        if (!output || PROFILE == qdcxx::detail::storage_geometry::Profile::UNKNOWN)
            return std::unexpected(SourceLayoutError::UNSUPPORTED_PROFILE);

        if (!work.operations)
            return std::unexpected(SourceLayoutError::WORK_LIMIT);

        --work.operations;
        std::size_t total = 0;

        if (auto measured = walk(source, work, total, nullptr); !measured)
            return std::unexpected(measured.error());

        return buildPriced(source, output, fixedBytes, work, total);
    }

    template <class Record>
    static Result buildPriced(std::span<const Record> source,
                              const std::shared_ptr<core::detail::RecordByteState> &output, std::size_t fixedBytes,
                              SubscriptionWriterWork &work, std::size_t total) {
        if (fixedBytes > output->capacity || total > output->capacity - fixedBytes)
            return std::unexpected(SourceLayoutError::OVERSIZED);

        if (!output->tryReserve(total))
            return std::unexpected(SourceLayoutError::OCCUPIED);

        SourceWriterLayouts result{core::detail::RecordByteReservation::adopt(output, total)};
        try {
            if (const auto built = walk(source, work, total, &result.records); !built)
                return std::unexpected(built.error());

            return result;
        } catch (const std::bad_alloc &) {
            return std::unexpected(SourceLayoutError::ALLOCATION_FAILURE);
        } catch (const std::length_error &) {
            return std::unexpected(SourceLayoutError::OVERSIZED);
        }
    }

    public:
    /** Pins the immutable declarations whose sizing walk established the allocation request. */
    class SchemaPlan {
        friend struct SourceWriterLayouts;
        std::shared_ptr<const core::LocalSchema> schema_;
        core::SchemaIdentity identity_;
        std::size_t bytes_;

        SchemaPlan(std::shared_ptr<const core::LocalSchema> schema, std::size_t bytes) noexcept
            : schema_(std::move(schema)), identity_(schema_->identity()), bytes_(bytes) {
        }

        public:
        [[nodiscard]] std::size_t bytes() const noexcept {
            return bytes_;
        }
    };

    /** Measure the actual layout allocations without entering either byte domain. */
    [[nodiscard]] static std::expected<SchemaPlan, SourceLayoutError>
    planFromSchema(std::shared_ptr<const core::LocalSchema> schema, SubscriptionWriterWork &work) {
        if (PROFILE == qdcxx::detail::storage_geometry::Profile::UNKNOWN)
            return std::unexpected(SourceLayoutError::UNSUPPORTED_PROFILE);

        if (!schema || !schema->identity().valid())
            return std::unexpected(SourceLayoutError::INVALID_LAYOUT);

        if (!work.operations)
            return std::unexpected(SourceLayoutError::WORK_LIMIT);

        --work.operations;
        std::size_t total = 0;

        if (auto measured = walk(schema->records(), work, total, nullptr); !measured)
            return std::unexpected(measured.error());

        return SchemaPlan(std::move(schema), total);
    }

    /** Materialize a measured layout after combined endpoint admission, charging only the construction walk. */
    static Result fromSchema(const SchemaPlan &plan, const std::shared_ptr<core::detail::RecordByteState> &output,
                             std::size_t fixedBytes, SubscriptionWriterWork &work) {
        if (!output || PROFILE == qdcxx::detail::storage_geometry::Profile::UNKNOWN)
            return std::unexpected(SourceLayoutError::UNSUPPORTED_PROFILE);

        if (!plan.schema_ || !plan.identity_.matches(plan.schema_->identity()))
            return std::unexpected(SourceLayoutError::INVALID_LAYOUT);

        if (!work.operations)
            return std::unexpected(SourceLayoutError::WORK_LIMIT);

        --work.operations;

        return buildPriced(plan.schema_->records(), output, fixedBytes, work, plan.bytes_);
    }

    /** Construct the persistent endpoint blueprint directly from validated declarations. */
    static Result fromSchema(const core::LocalSchema &schema,
                             const std::shared_ptr<core::detail::RecordByteState> &output, std::size_t fixedBytes,
                             SubscriptionWriterWork &work) {
        return materialize(schema.records(), output, fixedBytes, work);
    }

    /** Construct an overlapping epoch blueprint on the same physical OUTPUT. */
    static Result copy(std::span<const OutgoingRecord> blueprint,
                       const std::shared_ptr<core::detail::RecordByteState> &output, std::size_t fixedBytes,
                       SubscriptionWriterWork &work) {
        return materialize(blueprint, output, fixedBytes, work);
    }
};

} // namespace org::ttldtor::qdcxx::protocol::detail
