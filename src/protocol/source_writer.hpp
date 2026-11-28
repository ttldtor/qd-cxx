// Copyright (c) 2026 ttldtor.
// SPDX-License-Identifier: BSL-1.0
#pragma once

#include <algorithm>

#include "../core/funded_schema_copy.hpp"
#include "../core/source_byte_domains.hpp"
#include "../encoding/compact_limits.hpp"
#include "source_writer_layouts.hpp"

namespace org::ttldtor::qdcxx::protocol::detail {

/** Caller-owned inputs whose exact allocations were admitted before materializing the schema and layouts. */
struct SourceWriterInputs {
    core::detail::FundedSchemaOrigin origin;
    core::detail::RecordByteReservation schemaBacking;
    core::detail::RecordByteReservation layoutBacking;
    core::LocalSchema schema;
    std::vector<OutgoingRecord> records;
    const std::shared_ptr<core::detail::RecordByteState> output; ///< Fixed throughout this configuration transfer.
};

/** One synchronous factory call. Its pressure destination never escapes the call. */
struct SourceWriterCreation {
    SourceWriterInputs &inputs;
    std::size_t otherOutputBytes;
    core::detail::RecordBlockError *pressure;
};

/** Classify byte admission against the fixed source and the published output's actual new requests. */
struct SourceOutputQuota {
    using Error = core::detail::RecordBlockError;
    std::shared_ptr<core::detail::RecordByteState> physical;
    std::size_t fixed = 0;

    /** Local pending-wrapper admission. The caller holds an owner slot until publication or rollback. */
    struct PendingObject {
        std::size_t bytes;
        std::size_t admitted = 0;
    };

    private:
    Error *observed_ = nullptr;
    PendingObject *pending_ = nullptr;

    template <class Value, class Operation>
    static decltype(auto) withSlot(Value *&slot, Value &value, Operation &&operation) {
        struct Restore {
            Value *&slot;
            Value *previous;

            ~Restore() {
                slot = previous;
            }
        } restore{slot, std::exchange(slot, &value)};

        return std::forward<Operation>(operation)();
    }

    public:
    /** Borrow the cause destination for one serialized operation. The caller keeps the composer alive until return.
     * A logical or work refusal leaves the destination unchanged.
     */
    template <class Operation> decltype(auto) observe(Error &failure, Operation &&operation) {
        return withSlot(observed_, failure, std::forward<Operation>(operation));
    }

    /** Lend the real pending wrapper to the writer until its synchronous sizing and encoding complete. */
    template <class Operation> decltype(auto) withPending(PendingObject &object, Operation &&operation) {
        return withSlot(pending_, object, std::forward<Operation>(operation));
    }

    /** Atomically admit the measured payload and its wrapper, then hand each charge to its own lifetime. */
    [[nodiscard]] std::expected<void, Error> reserveEnvelope(std::size_t payload, PendingObject *object) noexcept {
        const auto wrapper = object ? object->bytes : 0;
        const auto room = physical->capacity - fixed;
        auto result = wrapper > room || payload > room - wrapper
                          ? std::expected<void, Error>(std::unexpected(Error::CAPACITY_EXCEEDED))
                          : physical->tryReserve(wrapper + payload);

        if (result && object)
            object->admitted = wrapper;

        if (!result && observed_)
            *observed_ = result.error();

        return result;
    }

    [[nodiscard]] std::expected<void, Error> reserveEnvelope(std::size_t payload) noexcept {
        return reserveEnvelope(payload, pending_);
    }
};

/** A prepared composer and the physical credits for its actual owned declarations. */
struct SourceWriter {
    core::detail::FundedSchemaOrigin origin;
    core::detail::RecordByteReservation schemaBacking;
    core::detail::RecordByteReservation layoutBacking;
    SubscriptionWriter composer;

    SourceWriter(core::detail::FundedSchemaOrigin source, core::detail::RecordByteReservation schemaCredit,
                 core::detail::RecordByteReservation layoutCredit, SubscriptionWriter writer) noexcept
        : origin(std::move(source)), schemaBacking(std::move(schemaCredit)), layoutBacking(std::move(layoutCredit)),
          composer(std::move(writer)) {
    }

    SourceWriter(SourceWriter &&) noexcept = default;
    SourceWriter &operator=(SourceWriter &&) = delete;

    /** Complete epoch declarations and embedded composer request, excluding the endpoint's other output owners. */
    [[nodiscard]] std::size_t epochBytes() const;

    /** Borrow the live composer's private admission state; empty for legacy composers. */
    static SourceOutputQuota *outputQuota(SubscriptionWriter &composer) noexcept;

    /** Bound the whole envelope without charging its canonical compact prefix against the body allowance. */
    static std::size_t envelopeLimit(std::size_t maximumBody) noexcept {
        const auto body = std::min(maximumBody, static_cast<std::size_t>(std::numeric_limits<std::int64_t>::max()));
        const auto prefix = encoding::detail::compactLongSize(static_cast<std::int64_t>(body));

        return body + std::min(prefix, std::numeric_limits<std::size_t>::max() - body);
    }

    /** Apply the endpoint's outgoing body limit and the prefix space required by the actual protocol. */
    [[nodiscard]] SubscriptionWriter takeComposer(std::size_t frameBytes, std::size_t fixedOutput) noexcept {
        auto *quota = outputQuota(composer);
        quota->fixed = fixedOutput;
        composer.limits_.frameBytes =
            std::min(frameBytes, static_cast<std::size_t>(std::numeric_limits<std::int32_t>::max()));
        composer.limits_.operationBytes = envelopeLimit(composer.limits_.frameBytes);

        return std::move(composer);
    }

    /** Reuse ordinary layout validation and transfer prepaid values on success without copying them. */
    [[nodiscard]] static std::expected<SourceWriter, SubscriptionWriterError>
    create(SourceWriterInputs &inputs, LayoutLimits layout, SubscriptionWriterLimits limits,
           SubscriptionWriterWork &work, core::SubscriptionSelectorPolicy policy, std::size_t otherOutputBytes = 0,
           core::detail::RecordBlockError *pressure = nullptr) {
        if (!inputs.origin.schema || !inputs.schema.sharesIdentityWith(*inputs.origin.schema) ||
            !inputs.schemaBacking.belongsTo(inputs.output) || !inputs.layoutBacking.belongsTo(inputs.output))
            return std::unexpected(SubscriptionWriterError::INVALID_LAYOUT);

        SourceWriterCreation creation{inputs, otherOutputBytes, pressure};
        auto writer =
            SubscriptionWriter::createImpl(inputs.schema, inputs.records, layout, limits, work, policy, &creation);

        if (!writer)
            return std::unexpected(writer.error());

        return SourceWriter{std::move(inputs.origin), std::move(inputs.schemaBacking), std::move(inputs.layoutBacking),
                            std::move(*writer)};
    }
};

} // namespace org::ttldtor::qdcxx::protocol::detail
