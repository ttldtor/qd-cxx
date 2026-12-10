// Copyright (c) 2026 ttldtor.
// SPDX-License-Identifier: BSL-1.0
#include "../core/funded_record_array.hpp"
#include "recovery_core_support.hpp"
#include "source_replay.hpp"

#include <algorithm>
#include <optional>
#include <type_traits>
#include <utility>

namespace org::ttldtor::qdcxx::transport::detail {
namespace {

/** Compare one exact local key under funded metadata/text work.
 * @param left Stable owned-bank entry.
 * @param right Stable owned-bank entry.
 * @param work Actual remaining new-owner work.
 * @return Exact context/selector/symbol equality; HISTORY bound is a separate attribute.
 */
bool sameKey(const core::SubscriptionRequest &left, const core::SubscriptionRequest &right, RecoveryWork &work) {
    recoveryDebit(1, work.visits);

    if (!left.key.context.matches(right.key.context) || left.key.selector != right.key.selector)
        return false;

    recoveryDebit(recoverySum(left.key.symbol.size(), right.key.symbol.size()), work.textUnits);

    return left.key.symbol == right.key.symbol;
}

/** Search only the fixed initialized prefix of one bank.
 * @param bank Stable owned map.
 * @param request Exact key to find.
 * @param work Actual comparison work.
 * @return Matching bounded index, or no key.
 */
std::optional<std::size_t> find(const RecoveryReplayBank &bank, const core::SubscriptionRequest &request,
                                RecoveryWork &work) {
    for (std::size_t index = 0; index != bank.size; ++index) {
        if (sameKey(bank.entries[index], request, work))
            return index;
    }

    return std::nullopt;
}

/** Copy one entry into the already admitted fixed bank; no fallible phase remains here.
 * @param bank Stable destination arrays.
 * @param request Borrowed source, unchanged during this synchronous copy.
 */
void append(RecoveryReplayBank &bank, const core::SubscriptionRequest &request) noexcept {
    auto &entry = bank.entries[bank.size++];
    entry = request;
    const auto length = request.key.symbol.size();

    if (length == 0) {
        // Exact non-null empty and All remain valid without manufacturing a null empty view.
        entry.key.symbol = u"";
    } else {
        auto *destination = bank.symbols.get() + bank.units;
        std::copy(request.key.symbol.begin(), request.key.symbol.end(), destination);
        entry.key.symbol = {destination, length};
        bank.units += length;
    }
}

/** Fund a complete bank rewrite and old-reference disposal before changing any slot.
 * @param destination Previously initialized bounded owner.
 * @param entries Complete candidate count.
 * @param units Complete candidate exact text units.
 * @param limits Immutable per-bank capacities.
 * @param work Actual remaining copy/disposal credits.
 */
void prepareBank(RecoveryReplayBank &destination, std::size_t entries, std::size_t units, RecoveryReplayLimits limits,
                 RecoveryWork &work) {
    if (entries > limits.entries || units > limits.symbolUnits) {
        recoveryRefuse(RecoveryError::RESOURCE_LIMIT, "recovery-replay-shape");
    }

    const auto metadata = recoverySum(destination.size, entries);
    const auto bytes = recoverySum(recoveryProduct(metadata, sizeof(core::SubscriptionRequest)),
                                   recoveryProduct(units, sizeof(char16_t)));
    recoveryDebit(metadata, work.visits);
    recoveryDebit(units, work.textUnits);
    recoveryDebit(bytes, work.bytes);
    static_assert(std::is_nothrow_copy_assignable_v<core::SubscriptionRequest>);

    for (std::size_t index = 0; index != destination.size; ++index)
        destination.entries[index] = {};

    destination.size = 0;
    destination.units = 0;
}

/** Capture owner-applied demand without retaining its borrowed aggregate span across another action.
 * @param queue Stable serialized actual source.
 * @param replay Fixed banks and immutable limits.
 * @param work Actual caller copy/inspection credits.
 */
void snapshot(const mux::MuxQueue &queue, RecoveryReplay &replay, RecoveryWork &work) {
    auto &latest = replay.banks[0];
    const auto revision = queue.revision();

    if (latest.revision == revision && latest.size == queue.aggregateEntries().size())
        return;

    const auto source = queue.aggregateEntries();
    recoveryDebit(source.size(), work.visits);
    std::size_t units = 0;

    for (const auto &request : source)
        units = recoverySum(units, request.key.symbol.size());

    prepareBank(latest, source.size(), units, replay.limits, work);

    for (const auto &request : source)
        append(latest, request);

    latest.revision = revision;
}

/** Prepare the whole emitted-map candidate before composing its one changed whole frame.
 * @param replay Three actual fixed banks.
 * @param removed Optional old emitted index to remove.
 * @param added Optional latest desired entry to add.
 * @param work Actual candidate copy/cleanup credits.
 */
void candidate(RecoveryReplay &replay, std::optional<std::size_t> removed, const core::SubscriptionRequest *added,
               RecoveryWork &work) {
    const auto &emitted = replay.banks[1];
    auto count = emitted.size;
    auto units = emitted.units;

    if (removed) {
        --count;
        units -= emitted.entries[*removed].key.symbol.size();
    }

    if (added) {
        count = recoverySum(count, 1);
        units = recoverySum(units, added->key.symbol.size());
    }

    auto &next = replay.banks[2];
    prepareBank(next, count, units, replay.limits, work);

    for (std::size_t index = 0; index != emitted.size; ++index) {
        if (!removed || *removed != index)
            append(next, emitted.entries[index]);
    }

    if (added)
        append(next, *added);

    next.revision = replay.banks[0].revision;
}

/** Temporary normalized HISTORY REMOVE requests. The loan outlives the copied provenance/text views. */
struct HistoryRemovePrefix {
    core::detail::RecordByteReservation backing;           ///< Physical array debt, released after request destruction.
    std::unique_ptr<core::SubscriptionRequest[]> requests; ///< Metadata copies borrowing only stable bank text.
};

/** Copy a bounded withdrawal prefix without changing the old emitted bank.
 * @param requests Stable contiguous old-bank requests, borrowed through the synchronous compose only.
 * @param source Actual source OUTPUT owner and mandatory same-epoch footprint.
 * @param work Actual copy/default-initialization/disposal work, retained on failure.
 * @return Prepaid temporary requests, or empty when its physical debt cannot coexist; single-item fallback is legal.
 */
std::optional<HistoryRemovePrefix> historyRemovePrefix(std::span<const core::SubscriptionRequest> requests,
                                                       const SourceRecoveryState &source, RecoveryWork &work) {
    try {
        const auto bytes = core::detail::recordArrayBytes<core::SubscriptionRequest>(requests.size());
        const auto &output = source.profile.domains.output();
        const auto fixed = core::detail::recordByteSum(source.epochOutputFixed, source.heldOutputBytes());

        if (fixed > output->capacity || bytes > output->capacity - fixed)
            return std::nullopt;

        HistoryRemovePrefix result;
        result.backing = core::detail::RecordByteReservation::adopt(output, 0);

        if (!result.backing.tryGrowTo(bytes))
            return std::nullopt;

        recoveryDebit(recoveryProduct(requests.size(), 4), work.visits);
        recoveryDebit(recoveryProduct(bytes, 2), work.bytes);
        result.requests = core::detail::prepaidRecordArray<core::SubscriptionRequest>(requests.size(), bytes);
        static_assert(std::is_nothrow_copy_assignable_v<core::SubscriptionRequest>);

        for (std::size_t i = 0; i < requests.size(); ++i) {
            result.requests[i] = requests[i];
            result.requests[i].historyBound.reset();
        }

        return std::optional<HistoryRemovePrefix>{std::move(result)};
    } catch (core::detail::RecordBlockError) {
        return std::nullopt;
    }
}

} // namespace

RecoveryObservation RecoveryCore::replay(RecoveryTicket ticket, RecoveryTurnWork &work) {
    if (configuration_.options.requireAllContracts && !allContractsReady_) {
        return recoveryResult(ticket, RecoveryCompletion::READINESS_BLOCKED);
    }

    auto result = recoveryResult(ticket);

    for (std::size_t visited = 0; visited != 3; ++visited) {
        const auto family = family_;
        family_ = (family_ + 1) % 3;
        auto &queue = configuration_.queue(family);

        if (!queue)
            continue;

        auto &maps = configuration_.replay[family];
        core::SubscriptionRequest request{};
        bool remove = false;

        if (auto *source = configuration_.source) {
            auto &bank = source->replay[family];
            const auto fixed = core::detail::recordByteSum(source->epochOutputFixed, source->heldOutputBytes());

            if (auto refreshed = bank.refresh(queue->aggregateEntries(), queue->revision(),
                                              source->profile.domains.output(), fixed, work.recovery);
                !refreshed) {
                if (refreshed.error() == core::detail::RecordBlockError::WOULD_BLOCK)
                    return recoveryResult(ticket, RecoveryCompletion::OUTPUT_BLOCKED);

                recoveryRefuse(RecoveryError::RESOURCE_LIMIT, "source-replay-backing");
            }

            backend_.sourceReplayBytes(source->heldOutputBytes());

            if (!bank.count) {
                converged_[family] = true;
                continue;
            }

            converged_[family] = false;
        } else {
            snapshot(*queue, maps, work.recovery);
            const auto &latest = maps.banks[0];
            const auto &emitted = maps.banks[1];
            std::optional<std::size_t> removed;
            std::optional<std::size_t> replaced;
            const core::SubscriptionRequest *added = nullptr;

            for (std::size_t index = 0; index != emitted.size; ++index) {
                const auto target = find(latest, emitted.entries[index], work.recovery);

                if (!target) {
                    removed = index;
                    break;
                }

                if (latest.entries[*target].historyBound != emitted.entries[index].historyBound) {
                    // HISTORY ADD replaces this key's lower bound; do not withdraw healthy overlapping views.
                    replaced = index;
                    added = &latest.entries[*target];
                    break;
                }
            }

            if (!removed && !replaced) {
                for (std::size_t index = 0; index != latest.size; ++index) {
                    if (!find(emitted, latest.entries[index], work.recovery)) {
                        added = &latest.entries[index];
                        break;
                    }
                }
            }

            if (!removed && !added) {
                converged_[family] = true;
                continue;
            }

            converged_[family] = false;
            candidate(maps, removed ? removed : replaced, added, work.recovery);
            request = removed ? emitted.entries[*removed] : *added;
            remove = removed.has_value();
        }

        if (remove)
            request.historyBound.reset();

        constexpr std::array adds{protocol::SubscriptionMessage::TICKER_ADD, protocol::SubscriptionMessage::STREAM_ADD,
                                  protocol::SubscriptionMessage::HISTORY_ADD};
        constexpr std::array removes{protocol::SubscriptionMessage::TICKER_REMOVE,
                                     protocol::SubscriptionMessage::STREAM_REMOVE,
                                     protocol::SubscriptionMessage::HISTORY_REMOVE};
        std::size_t selected = 1;
        const auto subscribe = [&](bool single) -> std::expected<void, RecoveryDiagnostic> {
            auto *source = configuration_.source;

            if (!source)
                return backend_.subscribe(remove ? removes[family] : adds[family], {&request, 1}, work.session);

            auto &bank = source->replay[family];
            std::span<const core::SubscriptionRequest> prefix;

            if (single) {
                recoveryDebit(1, work.recovery.visits);
                prefix = {&bank.next(remove), 1};
            } else {
                const auto body = std::min(source->profile.outputFrameBytes,
                                           static_cast<std::size_t>(std::numeric_limits<std::int32_t>::max()));
                prefix = bank.nextPrefix(body, remove, work.recovery);
            }

            selected = prefix.size();
            const auto message = remove ? removes[family] : adds[family];

            if (message != protocol::SubscriptionMessage::HISTORY_REMOVE)
                return backend_.subscribe(message, prefix, work.session);

            if (selected > 1) {
                if (auto normalized = historyRemovePrefix(prefix, *source, work.recovery)) {
                    const auto held = source->heldOutputBytes();
                    struct RestoreFloor {
                        RecoveryBackend &backend;
                        std::size_t held;

                        ~RestoreFloor() {
                            backend.sourceReplayBytes(held);
                        }
                    } restore{backend_, held};
                    backend_.sourceReplayBytes(core::detail::recordByteSum(held, normalized->backing.size()));

                    return backend_.subscribe(message, {normalized->requests.get(), selected}, work.session);
                }
            }

            // The existing one-request stack copy needs no temporary array. Low OUTPUT must not turn its own
            // optional normalization scratch into an intrinsic failure or a self-owned WOULD_BLOCK retry loop.
            selected = 1;
            auto withdrawal = prefix.front();
            withdrawal.historyBound.reset();

            return backend_.subscribe(message, {&withdrawal, 1}, work.session);
        };
        auto admitted = subscribe(false);

        // A legal singleton can fit while a larger frame or its HISTORY normalization scratch cannot coexist.
        // All borrowed spans and temporary loans from the failed attempt have retired before this exact fallback.
        if (!cutoff_ && configuration_.source && selected > 1 && !admitted &&
            admitted.error().error == RecoveryError::RESOURCE_LIMIT)
            admitted = subscribe(true);

        if (cutoff_)
            return recoveryResult(ticket, RecoveryCompletion::DEFERRED);

        if (!admitted) {
            if (recoveryOutputBlocked(admitted.error()))
                return recoveryResult(ticket, RecoveryCompletion::OUTPUT_BLOCKED);

            if (admitted.error().transport.protocolError == protocol::LiveError::NOT_READY ||
                admitted.error().transport.protocolError == protocol::LiveError::AUTHENTICATION_REQUIRED) {
                return recoveryResult(ticket, RecoveryCompletion::READINESS_BLOCKED);
            }

            if (admitted.error().error == RecoveryError::WORK_LIMIT)
                return recoveryResult(ticket, RecoveryCompletion::DEFERRED);

            record(admitted.error());
            result.completion = RecoveryCompletion::TERMINAL_FAILURE;
            result.cause = RecoveryCause::RESOURCE;

            return result;
        }

        if (auto *source = configuration_.source) {
            source->replay[family].commit(selected);
            backend_.sourceReplayBytes(source->heldOutputBytes());
        } else
            std::swap(maps.banks[1], maps.banks[2]);

        result.outputAdmitted = true;

        return result;
    }

    return result;
}

} // namespace org::ttldtor::qdcxx::transport::detail
