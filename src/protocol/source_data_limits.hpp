// Copyright (c) 2026 ttldtor.
// SPDX-License-Identifier: BSL-1.0
#pragma once

#include "qd/protocol/stream_data.hpp"

#include <algorithm>
#include <limits>

namespace org::ttldtor::qdcxx::protocol::detail {

/** Saturation is sufficient for logical ceilings: no actual size_t count can exceed the maximum. */
inline std::size_t sourceCountProduct(std::size_t count, std::size_t width) noexcept {
    constexpr auto maximum = std::numeric_limits<std::size_t>::max();

    return width != 0 && count > maximum / width ? maximum : count * width;
}

/** Count ceilings derived from the admitted wire size and validated bindings. Actual ownership uses INPUT. */
inline StreamDataLimits sourceDataLimits(StreamDataLimits data, std::size_t payload, std::size_t wireFields,
                                         std::size_t localFields) noexcept {
    const auto rows = payload / 2;
    const auto attempts = rows + payload % 2;
    data.payloadBytes = data.symbol.inputBytes = payload;
    data.processedRecords = attempts;
    data.emittedRecords = data.ownedFieldTimeRecords = rows;
    data.wireFields = sourceCountProduct(attempts, wireFields);
    data.emittedValues = sourceCountProduct(rows, localFields);
    data.ownedSymbolUnits = sourceCountProduct(rows, data.symbol.codeUnits);
    data.fieldBytes = data.fieldUnits = data.payloadEncodedBytes = data.payloadWorkBytes = payload;
    data.fieldString.encodedBytes = data.fieldString.codeUnits = payload;
    data.fieldPayloadEncodedBytes = data.fieldPayloadBytes = data.ownedFieldUnits = payload;
    data.ownedPayloadBytes = sourceCountProduct(payload, sizeof(char16_t));

    return data;
}

} // namespace org::ttldtor::qdcxx::protocol::detail
