// Copyright (c) 2026 ttldtor.
// SPDX-License-Identifier: BSL-1.0
#include "subscription_desired.hpp"

#include "../core/delivery_statistics.hpp"
#include "subscription_observer.hpp"

#include <algorithm>
#include <limits>
#include <map>
#include <numeric>

namespace org::ttldtor::qdcxx::api::detail {
namespace {
struct OrderedInput {
    DesiredInput value;
    std::size_t ordinal;
};

struct CandidateSize {
    std::size_t units = 0;
    std::size_t added = 0;
    std::size_t removed = 0;
};

void checkCount(const SubscriptionPort &port, std::size_t count) {
    if (!port.desiredBytes && count > port.maximumSymbols)
        throw Error({ErrorCode::RESOURCE_LIMIT, "subscription-symbol-count"});
}

DesiredInput sameInput(const DesiredInput &value) noexcept {
    return value;
}

/** Raw string and Candle batches can repeat the same legacy identity without a raw-argument ceiling. */
std::vector<DesiredInput> boundedInputs(const SubscriptionPort &port, DesiredInputs inputs) {
    auto less = [](const DesiredInput &a, const DesiredInput &b) {
        return a.compare(b) < 0;
    };
    std::map<DesiredInput, std::size_t, decltype(less)> positions(less);
    std::vector<DesiredInput> unique;
    unique.reserve(port.maximumSymbols);

    for (std::size_t i = 0; i < inputs.size; ++i) {
        auto value = inputs.at(inputs.data, i);
        const auto found = positions.lower_bound(value);

        if (found != positions.end() && found->first.compare(value) == 0) {
            unique[found->second] = value;
            continue;
        }

        checkCount(port, desiredSum(unique.size(), 1));
        positions.emplace_hint(found, value, unique.size());
        unique.push_back(value);
    }

    return unique;
}

/** Sort by identity and input position, then compact in place. The first position and last attributes survive. */
CandidateSize normalize(const SubscriptionPort &port, std::vector<OrderedInput> &entries, std::size_t oldPrefix,
                        SymbolMutation mutation) {
    std::sort(entries.begin(), entries.end(), [](const auto &a, const auto &b) {
        const auto comparison = a.value.compare(b.value);

        return comparison < 0 || (!comparison && a.ordinal < b.ordinal);
    });

    CandidateSize result;
    result.removed = port.symbols.size();
    std::size_t uniqueInputs = 0;
    std::size_t count = 0;

    for (std::size_t first = 0; first < entries.size();) {
        auto end = first + 1;

        while (end < entries.size() && entries[first].value.compare(entries[end].value) == 0)
            ++end;

        const auto &last = entries[end - 1];
        const bool hasInput = last.ordinal >= oldPrefix;

        if (hasInput)
            ++uniqueInputs;

        if (mutation != SymbolMutation::REMOVE || !hasInput) {
            const auto *old = findDesired(port.symbols, last.value);

            if (old)
                --result.removed;

            if (!old || old->fromTime().value_or(0) != last.value.time)
                ++result.added;

            result.units = desiredSum(result.units, last.value.size());
            entries[count++] = {last.value, entries[first].ordinal};
        }

        first = end;
    }

    checkCount(port, uniqueInputs);
    checkCount(port, count);
    entries.resize(count);
    std::ranges::sort(entries, {}, &OrderedInput::ordinal);

    return result;
}

std::size_t bankBytes(std::size_t count, std::size_t units) {
    if (!count)
        return 0;

    const auto arrays =
        desiredSum(desiredArrayBytes<SubscriptionSelector>(count), desiredArrayBytes<std::size_t>(count));
    const auto text =
        units ? desiredSum(core::detail::recordControlBytes<SelectorTextBank>(), desiredArrayBytes<char16_t>(units))
              : 0;

    return desiredSum(desiredSum(core::detail::recordControlBytes<SelectorBank>(), arrays), text);
}

DesiredSelectors buildBank(std::span<const OrderedInput> entries, std::size_t units, DesiredCredit &credit) {
    if (entries.empty())
        return {};

    auto bank = credit.control<SelectorBank>();
    bank->backing = credit.backing(desiredSum(desiredArrayBytes<SubscriptionSelector>(entries.size()),
                                              desiredArrayBytes<std::size_t>(entries.size())));
    bank->values.reserve(entries.size());
    bank->positions.resize(entries.size());

    std::shared_ptr<SelectorTextBank> text;

    if (units) {
        text = credit.control<SelectorTextBank>();
        text->backing = credit.backing(desiredArrayBytes<char16_t>(units));
        text->units.resize(units);
        bank->text = text;
    }

    std::size_t offset = 0;

    for (const auto &entry : entries) {
        const auto &value = entry.value;
        std::shared_ptr<const char16_t> slice;

        if (value.size()) {
            auto *start = text->units.data() + offset;

            for (std::size_t i = 0; i < value.size(); ++i)
                start[i] = value.unit(i);

            offset += value.size();
            slice = {text, start};
        }

        bank->values.push_back(
            SelectorStorageAccess::alias(value.kind, value.source, value.time, std::move(slice), value.size()));
    }

    std::iota(bank->positions.begin(), bank->positions.end(), std::size_t{});
    std::ranges::sort(bank->positions, [&](auto a, auto b) {
        return DesiredInput::from(bank->values[a]).compare(DesiredInput::from(bank->values[b])) < 0;
    });

    return {std::move(bank)};
}

struct OrderedInputs {
    DesiredReservation backing;
    std::vector<OrderedInput> entries;
};

/** Collect caller-owned views. Legacy duplicate-compression storage retires before the candidate bank is allocated. */
OrderedInputs collectInputs(const SubscriptionPort &port, DesiredInputs inputs, std::size_t oldPrefix,
                            std::optional<std::int64_t> fromTime, std::size_t oldBytes) {
    std::vector<DesiredInput> unique;

    if (!port.desiredBytes && inputs.size > port.maximumSymbols) {
        unique = boundedInputs(port, inputs);
        inputs = desiredInputs<DesiredInput, sameInput>(unique);
    }

    const auto slots = desiredSum(oldPrefix, inputs.size);
    const auto scratch = desiredArrayBytes<OrderedInput>(slots);
    DesiredCredit credit(port.desiredBytes, oldBytes, scratch);
    OrderedInputs result{credit.backing(scratch), {}};
    result.entries.reserve(slots);

    for (std::size_t i = 0; i < oldPrefix; ++i)
        result.entries.push_back({DesiredInput::from(port.symbols[i]), i});

    for (std::size_t i = 0; i < inputs.size; ++i) {
        auto value = inputs.at(inputs.data, i);

        if (port.timeSeries) {
            value.kind = SubscriptionSymbolKind::TIME_SERIES;
            value.time = *fromTime;
        }

        result.entries.push_back({value, oldPrefix + i});
    }

    return result;
}
} // namespace

bool mutateSubscriptionDesiredLocked(SubscriptionPort &port, DesiredInputs inputs, SymbolMutation mutation,
                                     std::optional<std::int64_t> fromTime) {
    const auto oldPrefix = mutation == SymbolMutation::REPLACE ? 0 : port.symbols.size();
    const auto oldBytes = unavoidableDesiredBytes(port);
    auto ordered = collectInputs(port, inputs, oldPrefix, fromTime, oldBytes);
    auto &entries = ordered.entries;
    const auto scratch = desiredArrayBytes<OrderedInput>(entries.capacity());

    const auto size = normalize(port, entries, oldPrefix, mutation);

    if (!size.added && !size.removed && fromTime == port.fromTime)
        return false;

    if (port.revision == std::numeric_limits<std::uint64_t>::max())
        throw Error({ErrorCode::RESOURCE_LIMIT, "subscription-revision"});

    const bool observed = port.observers.listeners && !port.observers.listeners->empty();
    auto bytes = bankBytes(entries.size(), size.units);

    if (observed)
        bytes =
            desiredSum(bytes, desiredObserverBytes(entries.size(), size.added, size.removed, port.eventTypes.size()));

    DesiredCredit credit(port.desiredBytes, desiredSum(oldBytes, scratch), bytes);
    auto candidate = buildBank(entries, size.units, credit);

    if (observed)
        prepareSubscriptionRangeChangeLocked(port, candidate, port.revision + 1, fromTime, size.added, size.removed,
                                             credit);

    port.symbols = std::move(candidate);
    port.fromTime = fromTime;
    ++port.revision;
    port.statistics->update([&](auto &s) {
        s.desiredSelectors = port.symbols.size();
        s.desiredRevision = port.revision;
    });

    return true;
}

bool commitSubscriptionDesiredLocked(SubscriptionPort &port, std::vector<SubscriptionSelector> symbols,
                                     std::optional<std::int64_t> fromTime) {
    return mutateSubscriptionDesiredLocked(port, desiredInputs<SubscriptionSelector, DesiredInput::from>(symbols),
                                           SymbolMutation::REPLACE, fromTime);
}

bool replaceSubscriptionFromTimeLocked(SubscriptionPort &port, std::int64_t fromTime) {
    if (!port.timeSeries)
        throw Error({ErrorCode::UNSUPPORTED_PROFILE, "subscription-time-series-mode"});

    if (port.fromTime == fromTime)
        return false;

    return mutateSubscriptionDesiredLocked(port,
                                           desiredInputs<SubscriptionSelector, DesiredInput::from>(port.symbols.view()),
                                           SymbolMutation::REPLACE, fromTime);
}
} // namespace org::ttldtor::qdcxx::api::detail
