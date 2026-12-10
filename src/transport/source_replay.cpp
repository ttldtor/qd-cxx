// Copyright (c) 2026 ttldtor.
// SPDX-License-Identifier: BSL-1.0
#include "source_replay.hpp"

#include "../core/funded_record_array.hpp"
#include "recovery_core_support.hpp"

#include <algorithm>
#include <bit>
#include <limits>

namespace org::ttldtor::qdcxx::transport::detail {
namespace {
using Request = core::SubscriptionRequest;
using Loan = core::detail::RecordByteReservation;
using Pressure = core::detail::RecordBlockError;
constexpr auto absent = SourceReplayStep::ABSENT;

struct Position {
    std::size_t sorted{};
    std::size_t alternate{};
    bool matched{};
};

template <class Visitor> void visitEmitted(const SourceReplay &map, Visitor visit) {
    for (std::size_t i = 0; i < map.previous.size; ++i) {
        if (!map.withdrawn || !map.withdrawn[i])
            visit(map.previous.entries[i]);
    }

    for (std::size_t i = 0; i < map.applied; ++i) {
        const auto target = map.steps[i].target;

        if (target != absent)
            visit(map.target.entries[target]);
    }
}

int compare(const Request &a, const Request &b, RecoveryWork &work) {
    recoveryDebit(1, work.visits);
    const auto left = core::detail::FundedSchemaFactory::localRecordId(a.key.context);
    const auto right = core::detail::FundedSchemaFactory::localRecordId(b.key.context);

    if (left != right)
        return left < right ? -1 : 1;

    if (a.key.selector != b.key.selector)
        return a.key.selector < b.key.selector ? -1 : 1;

    recoveryDebit(std::min(a.key.symbol.size(), b.key.symbol.size()), work.textUnits);

    return a.key.symbol.compare(b.key.symbol);
}

/** Merge whole adjacent runs. Per pass each comparison examines at most the
 * consumed key's length. Both index buffers are part of the paid Position array. */
void order(std::span<Position> slots, std::span<const Request> keys, RecoveryWork &work) {
    auto from = &Position::sorted;
    auto to = &Position::alternate;
    const auto count = slots.size();
    recoveryDebit(count, work.visits);

    for (std::size_t i = 0; i < count; ++i)
        slots[i].sorted = i;

    for (std::size_t width = 1; width < count; width += std::min(width, count - width)) {
        recoveryDebit(count, work.visits);

        for (std::size_t first = 0; first < count;) {
            const auto middle = first + std::min(width, count - first);
            const auto end = middle + std::min(width, count - middle);
            auto left = first, right = middle;

            for (auto out = first; out < end; ++out) {
                const bool takeLeft = right == end || (left < middle && compare(keys[slots[left].*from],
                                                                                keys[slots[right].*from], work) <= 0);
                slots[out].*to = slots[takeLeft ? left++ : right++].*from;
            }

            first = end;
        }

        std::swap(from, to);
    }

    if (from != &Position::sorted) {
        recoveryDebit(count, work.visits);

        for (auto &slot : slots)
            slot.sorted = slot.*from;
    }
}

struct Geometry {
    std::size_t entries;
    std::size_t text;

    Geometry(std::size_t count, std::size_t units)
        : entries(core::detail::recordArrayBytes<Request>(count)),
          text(core::detail::recordArrayBytes<char16_t>(units)) {
    }

    std::size_t bytes() const {
        return core::detail::recordByteSum(entries, text);
    }

    void build(SourceReplayBank &out, Loan &all, std::size_t count, std::size_t units) const {
        out.backing = std::move(*all.split(bytes()));
        out.entries = core::detail::prepaidRecordArray<Request>(count, entries);
        out.text = core::detail::prepaidRecordArray<char16_t>(units, text);
    }
};

std::expected<Loan, Pressure> reserve(const std::shared_ptr<core::detail::RecordByteState> &domain,
                                      std::size_t required, std::size_t fixed) noexcept {
    if (fixed > domain->capacity || required > domain->capacity - fixed)
        return std::unexpected(Pressure::CAPACITY_EXCEEDED);

    auto loan = Loan::adopt(domain, 0);

    if (auto admitted = loan.tryGrowTo(required); !admitted)
        return std::unexpected(admitted.error());

    return loan;
}
} // namespace

void SourceReplayBank::append(const Request &request) noexcept {
    auto &entry = entries[size++];
    entry = request;

    if (request.key.symbol.empty()) {
        entry.key.symbol = u"";
    } else {
        std::copy(request.key.symbol.begin(), request.key.symbol.end(), text.get() + units);
        entry.key.symbol = {text.get() + units, request.key.symbol.size()};
        units += request.key.symbol.size();
    }
}

std::size_t SourceReplay::bytes() const noexcept {
    return backing.size() + previous.backing.size() + target.backing.size();
}

std::size_t SourceRecoveryState::heldOutputBytes() const noexcept {
    return replay[0].bytes() + replay[1].bytes() + replay[2].bytes();
}

std::expected<void, Pressure> SourceReplay::refresh(std::span<const Request> desired, std::uint64_t nextRevision,
                                                    const std::shared_ptr<core::detail::RecordByteState> &output,
                                                    std::size_t fixed, RecoveryWork &work) {
    if (revision == nextRevision)
        return {};

    try {
        const auto sum = core::detail::recordByteSum;

        if (fixed > output->capacity ||
            core::detail::recordArrayBytes<Request>(desired.size()) > output->capacity - fixed)
            return std::unexpected(Pressure::CAPACITY_EXCEEDED);

        std::size_t oldCount = 0, oldUnits = 0, newUnits = 0;
        recoveryDebit(sum(sum(previous.size, applied), desired.size()), work.visits);
        visitEmitted(*this, [&](const Request &r) {
            ++oldCount;
            oldUnits = sum(oldUnits, r.key.symbol.size());
        });

        for (const auto &r : desired)
            newUnits = sum(newUnits, r.key.symbol.size());

        const Geometry oldGeometry(oldCount, oldUnits), newGeometry(desired.size(), newUnits);

        if (sum(oldGeometry.bytes(), newGeometry.bytes()) > output->capacity - fixed)
            return std::unexpected(Pressure::CAPACITY_EXCEEDED);

        const auto slotsBytes = core::detail::recordArrayBytes<Position>(desired.size());
        const auto matchBytes = core::detail::recordArrayBytes<std::size_t>(oldCount);
        auto scratch = reserve(output, sum(slotsBytes, matchBytes), fixed);

        if (!scratch)
            return std::unexpected(scratch.error());

        recoveryDebit(sum(slotsBytes, matchBytes), work.bytes);
        auto positions = core::detail::prepaidRecordArray<Position>(desired.size(), slotsBytes);
        auto matches = core::detail::prepaidRecordArray<std::size_t>(oldCount, matchBytes);
        order({positions.get(), desired.size()}, desired, work);
        std::size_t stepsCount = desired.size(), ordinal = 0;
        visitEmitted(*this, [&](const Request &r) {
            std::size_t match = absent;

            if (!desired.empty()) {
                auto *end = positions.get() + desired.size();
                auto *it = std::lower_bound(positions.get(), end, r, [&](const Position &at, const Request &key) {
                    return compare(desired[at.sorted], key, work) < 0;
                });

                if (it != end && !compare(desired[it->sorted], r, work))
                    match = it->sorted;
            }

            matches[ordinal++] = match;

            if (match == absent)
                stepsCount = sum(stepsCount, 1);
            else {
                positions[match].matched = true;

                if (desired[match].historyBound == r.historyBound)
                    --stepsCount;
            }
        });

        const auto commandBytes = core::detail::recordArrayBytes<SourceReplayStep>(stepsCount);
        const auto flagsBytes = core::detail::recordArrayBytes<bool>(stepsCount ? oldCount : 0);
        const auto arrays = sum(sum(commandBytes, flagsBytes), sum(oldGeometry.bytes(), newGeometry.bytes()));
        auto paid = reserve(output, arrays, sum(fixed, scratch->size()));

        if (!paid)
            return std::unexpected(paid.error());

        recoveryDebit(recoveryProduct(arrays, 2), work.bytes);
        recoveryDebit(sum(oldUnits, newUnits), work.textUnits);
        recoveryDebit(recoveryProduct(sum(sum(oldCount, desired.size()), stepsCount), 4), work.visits);
        SourceReplay candidate;
        oldGeometry.build(candidate.previous, *paid, oldCount, oldUnits);
        newGeometry.build(candidate.target, *paid, desired.size(), newUnits);
        candidate.backing = std::move(*paid);
        candidate.steps = core::detail::prepaidRecordArray<SourceReplayStep>(stepsCount, commandBytes);
        candidate.withdrawn = core::detail::prepaidRecordArray<bool>(stepsCount ? oldCount : 0, flagsBytes);

        if (candidate.withdrawn)
            std::fill_n(candidate.withdrawn.get(), oldCount, false);

        visitEmitted(*this, [&](const Request &r) {
            candidate.previous.append(r);
        });

        for (std::size_t i = 0; i < oldCount; ++i) {
            auto hit = matches[i];

            if (hit != absent && candidate.previous.entries[i].historyBound == desired[hit].historyBound)
                candidate.target.append(desired[hit]);
        }

        for (std::size_t i = 0; i < oldCount; ++i) {
            auto hit = matches[i];

            if (hit == absent)
                candidate.steps[candidate.count++] = {i, absent};
            else if (candidate.previous.entries[i].historyBound != desired[hit].historyBound) {
                candidate.steps[candidate.count++] = {i, candidate.target.size};
                candidate.target.append(desired[hit]);
            }
        }

        for (std::size_t i = 0; i < desired.size(); ++i) {
            if (!positions[i].matched) {
                candidate.steps[candidate.count++] = {absent, candidate.target.size};
                candidate.target.append(desired[i]);
            }
        }

        candidate.revision = nextRevision;
        SourceReplay retired(std::move(*this));
        *this = std::move(candidate);

        if (!count) {
            SourceReplayBank old(std::move(previous));
            previous = std::move(target);
            target.size = target.units = 0;
        }

        return {};
    } catch (Pressure error) {
        return std::unexpected(error);
    }
}

const Request &SourceReplay::next(bool &remove) const noexcept {
    const auto &s = steps[applied];
    remove = s.target == absent;

    return remove ? previous.entries[s.previous] : target.entries[s.target];
}

std::span<const Request> SourceReplay::nextPrefix(std::size_t maximumBodyBytes, bool &remove,
                                                  RecoveryWork &work) const {
    const auto &first = steps[applied];
    remove = first.target == absent;
    const auto &bank = remove ? previous : target;
    const auto firstIndex = remove ? first.previous : first.target;
    constexpr std::size_t MESSAGE_BYTES = 1;
    constexpr std::size_t RAW_SYMBOL_BYTES = 1;
    constexpr std::size_t MAXIMUM_COMPACT_INT_BYTES = 5;
    constexpr std::size_t MAXIMUM_UTF_CHAR_BYTES = 3;
    constexpr std::size_t MAXIMUM_HISTORY_BOUND_BYTES = 9;
    constexpr std::size_t FIXED_KEY_BYTES = RAW_SYMBOL_BYTES + 2 * MAXIMUM_COMPACT_INT_BYTES;
    const auto maximum = std::numeric_limits<std::size_t>::max();
    std::size_t bodyBytes = std::min(MESSAGE_BYTES, maximumBodyBytes);
    std::size_t selected = 0;

    while (selected < count - applied) {
        // Prepay inspection and the later non-fallible frontier/withdrawn update for each selected item.
        recoveryDebit(2, work.visits);
        const auto &step = steps[applied + selected];
        const bool withdrawal = step.target == absent;
        const auto index = withdrawal ? step.previous : step.target;

        if (withdrawal != remove || index != firstIndex + selected)
            break;

        const auto &request = bank.entries[index];
        const auto fixed = FIXED_KEY_BYTES + (!remove && request.historyBound ? MAXIMUM_HISTORY_BOUND_BYTES : 0);
        const auto units = request.key.symbol.size();
        const auto upper =
            units > (maximum - fixed) / MAXIMUM_UTF_CHAR_BYTES ? maximum : fixed + units * MAXIMUM_UTF_CHAR_BYTES;

        // Raw CharArray encoding bounds canonical Penta (at most five bytes), repeat, and STREAM All too.
        // A conservative miss on the first item must not reject an actually representable whole item.
        if (upper > maximumBodyBytes - bodyBytes) {
            if (selected == 0)
                selected = 1;

            break;
        }

        bodyBytes += upper;
        ++selected;
    }

    return {bank.entries.get() + firstIndex, selected};
}

void SourceReplay::commit(std::size_t operations) noexcept {
    const auto end = applied + operations;

    while (applied != end) {
        const auto &s = steps[applied++];

        if (s.previous != absent)
            withdrawn[s.previous] = true;
    }

    if (applied == count) {
        SourceReplayBank retired(std::move(previous));
        previous = std::move(target);
        target.size = target.units = 0;
        steps.reset();
        withdrawn.reset();
        backing = {};
        count = applied = 0;
    }
}

void SourceReplay::reset() noexcept {
    SourceReplay retired(std::move(*this));
    *this = SourceReplay{};
}

} // namespace org::ttldtor::qdcxx::transport::detail
