// Copyright (c) 2026 ttldtor.
// SPDX-License-Identifier: BSL-1.0
#pragma once

#include <initializer_list>

#include "../core/qualified_record_control.hpp"
#include "qd/transport/tcp_runtime.hpp"

namespace org::ttldtor::qdcxx::transport::detail {

/** Detached prepaid parts transferred to the physical raw, native and resolver owners. */
struct SourceRawLoans {
    core::detail::RecordByteReservation ownerInput;
    core::detail::RecordByteReservation ownerOutput;
    core::detail::RecordByteReservation native;
    core::detail::RecordByteReservation resolver;
};

/** Call-only configuration. Permanent floors already include the corresponding counter and endpoint owners. */
struct SourceRawAdmission {
    const core::detail::RecordByteBudget &input;
    const core::detail::RecordByteBudget &output;
    std::size_t permanentInputBytes;
    std::size_t permanentOutputBytes;

    [[nodiscard]] bool valid() const noexcept {
        constexpr auto counter = core::detail::qualifiedRecordControlBytes<core::detail::RecordByteState>();

        return counter && input.state() && output.state() && input.state() != output.state() &&
               permanentInputBytes >= *counter && permanentOutputBytes >= *counter;
    }

    private:
    friend class RawByteOwner;
    using Error = core::detail::RecordBlockError;

    static std::unexpected<TcpDiagnostic> refuse(Error error, const char *stage, Error *pressure) noexcept {
        if (pressure)
            *pressure = error;

        return std::unexpected(TcpDiagnostic{TcpError::RESOURCE_LIMIT, stage});
    }

    /** Subtract each component before addition, so an unrepresentable request is also an intrinsic refusal. */
    std::expected<void, TcpDiagnostic> check(std::initializer_list<std::size_t> inputParts, std::size_t outputBytes,
                                             Error *pressure) const noexcept {
        auto room = input.state()->capacity;

        if (permanentInputBytes > room)
            return refuse(Error::CAPACITY_EXCEEDED, "raw-input", pressure);

        room -= permanentInputBytes;

        for (auto part : inputParts) {
            if (part > room)
                return refuse(Error::CAPACITY_EXCEEDED, "raw-input", pressure);

            room -= part;
        }

        const auto out = output.state()->capacity;

        if (permanentOutputBytes > out || outputBytes > out - permanentOutputBytes)
            return refuse(Error::CAPACITY_EXCEEDED, "raw-output", pressure);

        return {};
    }

    /** Check both whole intrinsic demands before observing occupancy. A failed second debit rolls the first back. */
    [[nodiscard]] std::expected<SourceRawLoans, TcpDiagnostic> acquire(std::size_t ownerBytes, std::size_t outputBytes,
                                                                       std::size_t nativeBytes,
                                                                       std::size_t resolverBytes,
                                                                       Error *pressure) const noexcept {
        using Loan = core::detail::RecordByteReservation;

        if (auto shape = check({ownerBytes, nativeBytes, resolverBytes}, outputBytes, pressure); !shape)
            return std::unexpected(shape.error());

        const auto allInput = ownerBytes + nativeBytes + resolverBytes;

        if (auto result = input.state()->tryReserve(allInput); !result)
            return refuse(result.error(), "raw-input", pressure);

        auto inputCredit = Loan::adopt(input.state(), allInput);

        if (auto result = output.state()->tryReserve(outputBytes); !result)
            return refuse(result.error(), "raw-output", pressure);

        auto native = std::move(*inputCredit.split(nativeBytes));
        auto dns = std::move(*inputCredit.split(resolverBytes));

        return SourceRawLoans{std::move(inputCredit), Loan::adopt(output.state(), outputBytes), std::move(native),
                              std::move(dns)};
    }
};
} // namespace org::ttldtor::qdcxx::transport::detail
