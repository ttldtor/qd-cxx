// Copyright (c) 2026 ttldtor.
// SPDX-License-Identifier: BSL-1.0
#pragma once

#include "qualified_record_control.hpp"

namespace org::ttldtor::qdcxx::core::detail {

/** The two pure capacity domains shared by physical sources belonging to one endpoint. */
class SourceByteDomains {
    RecordByteBudget input_;
    RecordByteBudget output_;

    SourceByteDomains(std::size_t inputBytes, std::size_t outputBytes, std::size_t metadata)
        : input_(inputBytes), output_(outputBytes) {
        // Each control occupies its domain until final weak deallocation. No operational owner refunds it.
        input_.state()->reserve(metadata);
        output_.state()->reserve(metadata);
    }

    SourceByteDomains(const RecordByteBudget &input, std::size_t outputBytes, std::size_t metadata)
        : input_(input), output_(outputBytes) {
        output_.state()->reserve(metadata);
    }

    public:
    /** Validate both fixed control requests before allocating either counter.
     * @param inputBytes Total simultaneous input capacity, including the input counter.
     * @param outputBytes Total simultaneous output capacity, including the output counter.
     * @return Independent detached counters, or an allocation/admission failure.
     */
    [[nodiscard]] static std::expected<SourceByteDomains, RecordBlockError> create(std::size_t inputBytes,
                                                                                   std::size_t outputBytes) {
        const auto metadata = qualifiedRecordControlBytes<RecordByteState>();

        if (!metadata)
            return std::unexpected(RecordBlockError::WRONG_CONTEXT);

        if (inputBytes < *metadata || outputBytes < *metadata)
            return std::unexpected(RecordBlockError::CAPACITY_EXCEEDED);

        try {
            return SourceByteDomains(inputBytes, outputBytes, *metadata);
        } catch (const std::bad_alloc &) {
            return std::unexpected(RecordBlockError::ALLOCATION_FAILURE);
        }
    }

    /** Attach a fresh OUTPUT to the same already-paid INPUT without changing its capacity or debt.
     * @param input Existing counter whose own control has already been charged; copies preserve its identity.
     * @param outputBytes Independent OUTPUT capacity including its counter control.
     * @return Both domains, or refusal without changing the supplied INPUT or exposing a partial OUTPUT.
     */
    [[nodiscard]] static std::expected<SourceByteDomains, RecordBlockError> adoptInput(const RecordByteBudget &input,
                                                                                       std::size_t outputBytes) {
        const auto metadata = qualifiedRecordControlBytes<RecordByteState>();

        if (!metadata)
            return std::unexpected(RecordBlockError::WRONG_CONTEXT);

        if (!input.state())
            return std::unexpected(RecordBlockError::INVALID_RANGE);

        if (input.state()->capacity < *metadata || outputBytes < *metadata)
            return std::unexpected(RecordBlockError::CAPACITY_EXCEEDED);

        if (input.usedBytes() < *metadata)
            return std::unexpected(RecordBlockError::INVALID_RANGE);

        try {
            return SourceByteDomains(input, outputBytes, *metadata);
        } catch (const std::bad_alloc &) {
            return std::unexpected(RecordBlockError::ALLOCATION_FAILURE);
        }
    }

    [[nodiscard]] const std::shared_ptr<RecordByteState> &input() const noexcept {
        return input_.state();
    }

    [[nodiscard]] const std::shared_ptr<RecordByteState> &output() const noexcept {
        return output_.state();
    }

    [[nodiscard]] const RecordByteBudget &inputBudget() const noexcept {
        return input_;
    }

    [[nodiscard]] const RecordByteBudget &outputBudget() const noexcept {
        return output_;
    }
};

} // namespace org::ttldtor::qdcxx::core::detail
