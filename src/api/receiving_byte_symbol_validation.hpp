// Copyright (c) 2026 ttldtor.
// SPDX-License-Identifier: BSL-1.0
#pragma once

#include "qd/events/market_event_symbols.hpp"
#include "receiving_byte_catalog.hpp"

namespace org::ttldtor::qdcxx::api::detail {
/** Event kinds whose physical regional names require market-symbol rewriting. */
[[nodiscard]] constexpr bool receivingByteSymbolUsesExchange(EventType type) noexcept {
    switch (type) {
    case EventType::QUOTE:
    case EventType::TRADE:
    case EventType::TRADE_ETH:
    case EventType::SUMMARY:
    case EventType::MARKET_MAKER:
    case EventType::TIME_AND_SALE:
    case EventType::NUAM_TRADE:
    case EventType::NUAM_TIME_AND_SALE:
        return true;
    default:
        return false;
    }
}

/** Check regional rewriting against existing immutable routes without rebuilding schemas or mappings. */
[[nodiscard]] inline bool receivingByteSymbolRepresentable(const ByteReceivingCatalog &catalog,
                                                           EventSelection selection,
                                                           std::u16string_view symbol) noexcept {
    if (selection == EventSelection::PROFILE || regionalSymbolRepresentable(symbol))
        return true;

    const auto exchange = events::market_symbols::getExchangeCode(symbol);

    if (!exchange)
        return true;

    for (std::size_t index = 0; index < catalog.bindings.size(); ++index) {
        const auto &binding = catalog.bindings[index];
        const auto type = static_cast<EventType>(binding.kind);

        if (!selectsEvent(selection, type) || !receivingByteSymbolUsesExchange(type))
            continue;

        // MarketMaker has no regional mapper metadata; preserve its record-name validation directly.
        const auto routeExchange =
            type == EventType::MARKET_MAKER
                ? events::market_symbols::getExchangeCode(
                      catalog.source->registry.schema().records()[static_cast<std::size_t>(binding.localId)].name)
                : catalog.metadata[index].exchange;

        if (routeExchange == exchange)
            return false;
    }

    return true;
}
} // namespace org::ttldtor::qdcxx::api::detail
