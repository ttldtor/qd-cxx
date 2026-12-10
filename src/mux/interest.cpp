// Copyright (c) 2026 ttldtor.
// SPDX-License-Identifier: BSL-1.0
#include "../core/funded_record_array.hpp"
#include "../core/qualified_record_control.hpp"
#include "interest_transaction.hpp"

#include <algorithm>
#include <atomic>
#include <bit>
#include <limits>
#include <new>
#include <numeric>
#include <utility>

namespace org::ttldtor::qdcxx::mux {
namespace detail {
/** Fixed opaque identity, retained independently of client keys and schema declarations. */
struct Identity {};
} // namespace detail

namespace {
/** Debit a finite credit without refund or underflow.
 * @param credit Remaining units, decreased only when sufficient.
 * @param count Required units.
 * @return Whether the complete charge succeeded.
 */
bool charge(std::size_t &credit, std::size_t count) noexcept {
    if (count > credit) {
        return false;
    }

    credit -= count;

    return true;
}

/** Accumulate representable requested backing/work units.
 * @param total Running total.
 * @param count Number of equal units.
 * @param width Size of each unit.
 * @return Whether multiplication and addition were representable.
 */
bool accumulate(std::size_t &total, std::size_t count, std::size_t width = 1) noexcept {
    const auto maximum = std::numeric_limits<std::size_t>::max();

    if (width != 0 && count > (maximum - total) / width) {
        return false;
    }

    total += count * width;

    return true;
}

/** Compare validated exact keys without normalization or schema-name fallback.
 * @param left First key.
 * @param right Second key.
 * @return Exact provenance and UTF-16-unit equality.
 */
bool sameKey(const core::SubscriptionKey &left, const core::SubscriptionKey &right) noexcept {
    return left.selector == right.selector && left.context.matches(right.context) && left.symbol == right.symbol;
}
} // namespace

namespace {
/** Zero is reserved; max is the final usable activation. */
constexpr std::optional<std::uint64_t> nextInterestIdentity(std::uint64_t previous) noexcept {
    if (previous == std::numeric_limits<std::uint64_t>::max())
        return {};

    return previous + 1;
}

static_assert(nextInterestIdentity(0) == 1);
static_assert(nextInterestIdentity(UINT64_MAX - 1) == UINT64_MAX);
static_assert(!nextInterestIdentity(UINT64_MAX));

/** Stop a byte-mode operation before the next unbudgeted visit, comparison or write. */
struct InterestWork {
    MuxWork &work;
    bool ok = true;

    bool take(std::size_t visits, std::size_t units = 0, std::size_t bytes = 0) noexcept {
        ok = ok && charge(work.visits, visits) && charge(work.symbolUnits, units) && charge(work.bytes, bytes);

        return ok;
    }
};

/** In-place heap sort permits early work exhaustion without changing a comparator in flight. */
template <class T, class Less> bool sortInterest(T *data, std::size_t count, InterestWork &meter, Less less) {
    const auto sift = [&](std::size_t parent, std::size_t end) {
        while (parent < end / 2 && meter.ok) {
            auto child = parent * 2 + 1;

            if (child + 1 < end && less(data[child], data[child + 1]))
                ++child;

            if (!meter.ok || !less(data[parent], data[child]) || !meter.take(1, 0, 3 * sizeof(T)))
                break;

            std::swap(data[parent], data[child]);
            parent = child;
        }
    };

    for (std::size_t n = count / 2; n && meter.ok; --n)
        sift(n - 1, count);

    for (std::size_t n = count; n > 1 && meter.take(1, 0, 3 * sizeof(T)); --n) {
        std::swap(data[0], data[n - 1]);
        sift(0, n - 1);
    }

    return meter.ok;
}

template <class T> using ByteResult = std::expected<T, MuxError>;
using ByteLoan = core::detail::RecordByteReservation;

struct InterestInput {
    const MuxEntry *previous{};
    bool first{};
};

struct InterestPlanRow {
    const MuxEntry *previous{};
    const core::SubscriptionRequest *replacement{};
    std::size_t slot{}, leader{}, group{};

    const core::SubscriptionKey &key() const noexcept {
        return replacement ? replacement->key : previous->key;
    }

    core::SubscriptionRequest desired() const noexcept {
        return replacement ? *replacement
                           : core::SubscriptionRequest{previous->key, previous->historyBound, previous->projectionMask};
    }
};

/** Paid lookup metadata belonging to one actual published or staged bank. */
struct InterestByteBank {
    core::detail::RecordByteReservation ranges;
    core::detail::RecordByteReservation values;
    std::unique_ptr<std::size_t[]> byKey;
    std::unique_ptr<const MuxMembership *[]> byActivation;
    std::size_t activationCount = 0;
};

/** The schema alias is already paid by the source; INDEX pays only this owner's actual objects and arrays. */
struct InterestByteStorage {
    core::detail::RecordByteReservation owner;
    core::detail::RecordByteReservation clients;
    std::array<InterestByteBank, 2> banks;
    std::shared_ptr<const core::LocalSchema> schema;
    std::shared_ptr<core::detail::RecordByteState> index;
    std::optional<core::detail::RecordBlockError> pressure;
    std::size_t fixedBytes = 0;
    bool discarded = false;
    std::size_t firstFree = 0;
};
} // namespace

/** Complete fixed reservation; one bank is published and one is private scratch. */
struct MuxState::State {
    /** Captured fixed provenance and explicit indexed-layout fact. */
    struct Record {
        core::RecordContext context; ///< Owned opaque schema record provenance.
        bool indexed = false;        ///< Explicit supported indexed layout was present.
    };

    /** Current non-reused activation in one fixed client slot. */
    struct Client {
        std::uint64_t activation = 0; ///< Zero means inactive.
    };

    /** Constant-time contiguous desired-map location in one bank. */
    struct Range {
        std::size_t offset = 0; ///< First entry slot for this client.
        std::size_t count = 0;  ///< Number of desired entries for this client.
    };

    /** Complete candidate/published backing, including a non-null empty-symbol sentinel. */
    struct Bank {
        std::unique_ptr<Range[]> ranges;                        ///< One stored range per fixed client slot.
        std::unique_ptr<MuxEntry[]> entries;                    ///< Client entries, contiguous by client slot.
        std::unique_ptr<core::SubscriptionRequest[]> aggregate; ///< Exact union, borrowing this bank's text.
        std::unique_ptr<char16_t[]> symbols;                    ///< Packed copied client symbols.
        std::size_t entryCount = 0;                             ///< Used client-entry slots.
        std::size_t aggregateCount = 0;                         ///< Used distinct aggregate slots.
        std::size_t symbolCount = 0;                            ///< Used packed UTF-16 units.
        char16_t emptySymbol = 0;                               ///< Stable inline address for a zero-unit exact symbol.
    };

    std::unique_ptr<InterestByteStorage> funding; ///< Empty for the original fixed-bank implementation.

    core::SubscriptionSelectorPolicy policy = core::SubscriptionSelectorPolicy::EXACT_ONLY; ///< Immutable profile.
    MuxLimits limits{};                                                 ///< Immutable finite capacities.
    core::SubscriptionFamily family = core::SubscriptionFamily::STREAM; ///< Fixed owner contract.
    std::shared_ptr<const detail::Identity> identity;                   ///< Independent fixed owner identity.
    std::unique_ptr<Record[]> records; ///< Captured provenance, without schema declarations.
    std::size_t recordCount = 0;       ///< Captured metadata count.
    std::unique_ptr<Client[]> clients; ///< Fixed client activations.
    Bank banks[2];                     ///< Both complete banks remain reserved throughout owner lifetime.
    std::size_t published = 0;         ///< Current bank index.
    std::size_t storageBytes = 0;      ///< Complete cached requested backing and provenance reserve.
    std::size_t bankBytes = 0;         ///< Requested arrays in one bank, excluding inline fixed metadata.
    std::uint64_t revision = 0;        ///< Global effective mutation barrier.
    std::uint64_t lastClient = 0;      ///< Last issued client activation, never reused.
    std::uint64_t lastMembership = 0;  ///< Last issued key activation, never reused.
    std::uint64_t preparation = 0;     ///< Current inactive-bank write identity.

    /** Grow only real client/range arrays. A smaller exact growth remains eligible when spare capacity cannot fit. */
    std::expected<MuxClient, MuxError> byteClient(MuxWork &work, void *context = nullptr,
                                                  detail::MuxStateAccess::BeforeClientPublish beforePublish = nullptr,
                                                  std::size_t requiredIndexBytes = 0) {
        using ByteError = core::detail::RecordBlockError;
        using Loan = core::detail::RecordByteReservation;
        auto &paid = *funding;
        paid.pressure.reset();

        const auto nextClient = nextInterestIdentity(lastClient);
        const auto prospective = [&](std::size_t slot) {
            MuxClient result;
            result.identity_ = identity;
            result.slot_ = slot;
            result.activation_ = *nextClient;

            return result;
        };
        const auto activate = [&](const MuxClient &result) {
            clients[result.slot_].activation = result.activation_;
            lastClient = result.activation_;
            paid.firstFree = result.slot_ + 1;
            ++revision;
            releaseValues(1 - published);

            return result;
        };

        if (!nextClient || revision == std::numeric_limits<std::uint64_t>::max())
            return std::unexpected(MuxError::IDENTITY_EXHAUSTED);

        auto required = ownBacking();

        if (!accumulate(required, requiredIndexBytes)) {
            paid.pressure = ByteError::SIZE_OVERFLOW;

            return std::unexpected(MuxError::RESOURCE_LIMIT);
        }

        if (required > paid.index->capacity) {
            paid.pressure = ByteError::CAPACITY_EXCEEDED;

            return std::unexpected(MuxError::RESOURCE_LIMIT);
        }

        const auto openView = [&](const MuxClient &token) -> std::expected<void, MuxError> {
            if (!beforePublish)
                return {};

            bool indexOccupied = false;
            auto result = beforePublish(context, token, indexOccupied);

            if (!result && indexOccupied) {
                paid.pressure = ByteError::WOULD_BLOCK;

                return std::unexpected(MuxError::RESOURCE_LIMIT);
            }

            return result;
        };

        for (std::size_t slot = paid.firstFree; slot < limits.clients; ++slot) {
            if (!charge(work.visits, 1) || !charge(work.bytes, sizeof(Client)))
                return std::unexpected(MuxError::WORK_LIMIT);

            if (!clients[slot].activation) {
                if (!charge(work.bytes, sizeof(MuxClient) + sizeof(Client) + 2 * sizeof(std::uint64_t)))
                    return std::unexpected(MuxError::WORK_LIMIT);

                const auto token = prospective(slot);

                if (const auto ready = openView(token); !ready)
                    return std::unexpected(ready.error());

                return activate(token);
            }
        }

        if (limits.clients == std::numeric_limits<std::size_t>::max())
            return std::unexpected(MuxError::RESOURCE_LIMIT);

        const auto exact = limits.clients + 1;
        const auto preferred = limits.clients && limits.clients <= std::numeric_limits<std::size_t>::max() / 2
                                   ? 2 * limits.clients
                                   : exact;
        const std::array capacities{preferred, exact};

        try {
            for (std::size_t attempt = 0; attempt < capacities.size(); ++attempt) {
                if (!attempt && preferred == exact)
                    continue;

                const auto capacity = capacities[attempt];
                const bool fallback = attempt + 1 < capacities.size();
                const auto clientBytes = core::detail::recordArrayBytes<Client>(capacity);
                const auto rangeBytes = core::detail::recordArrayBytes<Range>(capacity);
                std::size_t nextBytes = clientBytes;
                std::size_t intrinsic = required;
                std::size_t visits = 1;
                std::size_t byteWork = 0;
                std::size_t oldArrays = paid.clients.size();
                bool representable = accumulate(nextBytes, rangeBytes, 2) && accumulate(visits, limits.clients, 3) &&
                                     accumulate(visits, capacity, 3) && accumulate(byteWork, nextBytes, 2);

                for (const auto &bank : paid.banks) {
                    representable = representable && accumulate(oldArrays, bank.ranges.size());
                }

                representable = representable && accumulate(byteWork, oldArrays, 2);

                representable = representable && accumulate(intrinsic, nextBytes);

                if (!representable || intrinsic > paid.index->capacity) {
                    if (fallback)
                        continue;

                    paid.pressure = representable ? ByteError::CAPACITY_EXCEEDED : ByteError::SIZE_OVERFLOW;

                    return std::unexpected(MuxError::RESOURCE_LIMIT);
                }

                if (fallback && requiredIndexBytes) {
                    // Avoid spending this turn on spare slots when the exact view needs their credit.
                    // Occupancy may change; array admission and the native view still acquire their own loans.
                    const auto available = paid.index->capacity - paid.index->used.load(std::memory_order_relaxed);

                    if (nextBytes + requiredIndexBytes > available)
                        continue;
                }

                if (visits > work.visits || byteWork > work.bytes) {
                    if (fallback)
                        continue;

                    return std::unexpected(MuxError::WORK_LIMIT);
                }

                auto backing = Loan::adopt(paid.index, 0);

                if (auto admitted = backing.tryGrowTo(nextBytes); !admitted) {
                    if (fallback)
                        continue;

                    paid.pressure = admitted.error();

                    return std::unexpected(MuxError::RESOURCE_LIMIT);
                }

                work.visits -= visits;
                work.bytes -= byteWork;
                auto nextClients = core::detail::prepaidRecordArray<Client>(capacity, clientBytes);
                auto nextFirst = core::detail::prepaidRecordArray<Range>(capacity, rangeBytes);
                auto nextSecond = core::detail::prepaidRecordArray<Range>(capacity, rangeBytes);

                for (std::size_t slot = 0; slot < limits.clients; ++slot) {
                    nextClients[slot] = clients[slot];
                    nextFirst[slot] = banks[0].ranges[slot];
                    nextSecond[slot] = banks[1].ranges[slot];
                }

                const auto token = prospective(limits.clients);

                if (const auto ready = openView(token); !ready) {
                    if (fallback && paid.pressure == ByteError::WOULD_BLOCK) {
                        // Candidate arrays are destroyed before their loan; both attempts consume work.
                        paid.pressure.reset();
                        continue;
                    }

                    return std::unexpected(ready.error());
                }

                // From here all transfers are no-fail; the exact split sum is the admitted request.
                auto clientCredit = backing.split(clientBytes);
                auto firstCredit = backing.split(rangeBytes);
                auto secondCredit = backing.split(rangeBytes);
                auto oldClients = std::move(paid.clients);
                auto oldFirst = std::move(paid.banks[0].ranges);
                auto oldSecond = std::move(paid.banks[1].ranges);
                clients = std::move(nextClients);
                banks[0].ranges = std::move(nextFirst);
                banks[1].ranges = std::move(nextSecond);
                paid.clients = std::move(*clientCredit);
                paid.banks[0].ranges = std::move(*firstCredit);
                paid.banks[1].ranges = std::move(*secondCredit);
                limits.clients = capacity;

                return activate(token);
            }
        } catch (ByteError error) {
            paid.pressure = error;

            return std::unexpected(MuxError::RESOURCE_LIMIT);
        } catch (const std::bad_alloc &) {
            return std::unexpected(MuxError::ALLOCATION_FAILURE);
        }

        return std::unexpected(MuxError::INVALID_STATE);
    }

    void releaseValues(std::size_t index) noexcept {
        auto &bank = banks[index];
        auto &paid = funding->banks[index];
        paid.byActivation.reset();
        paid.byKey.reset();
        bank.aggregate.reset();
        bank.entries.reset();
        bank.symbols.reset();
        paid.activationCount = 0;
        bank.entryCount = bank.aggregateCount = bank.symbolCount = 0;
        paid.values = {};
    }

    /** Validate one client using only fixed metadata.
     * @param client Opaque token, possibly foreign or retired.
     * @return Whether owner identity, slot and activation all match.
     */
    bool valid(const MuxClient &client) const noexcept {
        return client.identity_ == identity && client.activation_ != 0 && client.slot_ < limits.clients &&
               clients[client.slot_].activation == client.activation_;
    }

    std::size_t ownBacking() const noexcept {
        const auto &paid = *funding;

        return paid.fixedBytes + paid.clients.size() + paid.banks[0].ranges.size() + paid.banks[1].ranges.size() +
               paid.banks[0].values.size() + paid.banks[1].values.size();
    }

    /** Include already retained sibling backing when classifying this transaction's intrinsic INDEX floor.
     * @param bytes New allocation request, not yet charged to INDEX.
     * @param scratch This preparation's already retained temporary backing.
     * @param meter Remaining initialization and eventual cleanup work credits.
     * @param intrinsicSiblingBytes Disjoint backing required on the same INDEX through commit or abandonment;
     * it is already retained, so only the admission classification includes it.
     * @return Owning reservation or typed permanent/temporary rejection preserving prior backing.
     */
    ByteResult<ByteLoan> acquireValues(std::size_t bytes, std::size_t scratch, InterestWork &meter,
                                       std::size_t intrinsicSiblingBytes) {
        auto intrinsic = ownBacking();

        if (!accumulate(intrinsic, intrinsicSiblingBytes) || !accumulate(intrinsic, scratch) ||
            !accumulate(intrinsic, bytes)) {
            funding->pressure = core::detail::RecordBlockError::SIZE_OVERFLOW;

            return std::unexpected(MuxError::RESOURCE_LIMIT);
        }

        if (intrinsic > funding->index->capacity) {
            funding->pressure = core::detail::RecordBlockError::CAPACITY_EXCEEDED;

            return std::unexpected(MuxError::RESOURCE_LIMIT);
        }

        // Charge initialization and eventual cleanup before constructing the array.
        if (!meter.take(1, 0, bytes) || !meter.take(1, 0, bytes))
            return std::unexpected(MuxError::WORK_LIMIT);

        auto loan = ByteLoan::adopt(funding->index, 0);

        if (auto ready = loan.tryGrowTo(bytes); !ready) {
            funding->pressure = ready.error();

            return std::unexpected(MuxError::RESOURCE_LIMIT);
        }

        return loan;
    }

    int compare(const core::SubscriptionKey &a, const core::SubscriptionKey &b, InterestWork &meter) const noexcept {
        if (!meter.take(1))
            return 0;

        const auto left = std::pair{*funding->schema->recordId(a.context), a.selector};
        const auto right = std::pair{*funding->schema->recordId(b.context), b.selector};

        if (left != right)
            return left < right ? -1 : 1;

        if (!meter.take(0, std::min(a.symbol.size(), b.symbol.size())))
            return 0;

        return a.symbol.compare(b.symbol);
    }

    template <class KeyAt>
    std::optional<std::size_t> search(const std::size_t *order, std::size_t size, const core::SubscriptionKey &key,
                                      InterestWork &meter, KeyAt keyAt) const noexcept {
        std::size_t first = 0;

        while (first < size && meter.ok) {
            const auto position = first + (size - first) / 2;
            const auto result = compare(keyAt(order[position]), key, meter);

            if (!result)
                return order[position];

            if (result < 0)
                first = position + 1;
            else
                size = position;
        }

        return {};
    }

    const MuxEntry *lookup(std::size_t index, Range range, const core::SubscriptionKey &key,
                           InterestWork &meter) const noexcept {
        if (!range.count)
            return nullptr;

        const auto &bank = banks[index];
        const auto found = search(funding->banks[index].byKey.get() + range.offset, range.count, key, meter,
                                  [&](auto n) -> const auto & {
                                      return bank.entries[n].key;
                                  });

        return found ? &bank.entries[*found] : nullptr;
    }

    using Matches = std::array<const MuxEntry *, 2>;

    ByteResult<Matches> matchEntries(const MuxClient &client, const core::SubscriptionKey &key,
                                     std::optional<std::int64_t> time, MuxWork &work) const noexcept {
        InterestWork meter{work};

        if (!charge(work.operations, 1))
            return std::unexpected(MuxError::WORK_LIMIT);

        if (!valid(client))
            return std::unexpected(MuxError::INVALID_CLIENT);

        if (!meter.take(
                1, !key.symbol.empty() && policy != core::SubscriptionSelectorPolicy::CANONICAL_STREAM_ALL_V1 ? 1 : 0))
            return std::unexpected(MuxError::WORK_LIMIT);

        if (const auto error = validateKey(key, true))
            return std::unexpected(*error);

        if ((family == core::SubscriptionFamily::HISTORY) != time.has_value())
            return std::unexpected(MuxError::INVALID_HISTORY);

        const auto range = banks[published].ranges[client.slot_];
        Matches result{lookup(published, range, key, meter), nullptr};

        if (result[0] && time && *time < *result[0]->historyBound)
            result[0] = nullptr;

        if (policy == core::SubscriptionSelectorPolicy::CANONICAL_STREAM_ALL_V1)
            result[1] = lookup(published, range, {key.context, u"", core::SubscriptionSelectorKind::ALL}, meter);

        if (!meter.ok)
            return std::unexpected(MuxError::WORK_LIMIT);

        if (!result[0] || (result[1] && result[1] < result[0]))
            std::swap(result[0], result[1]);

        return result;
    }

    bool hasActivation(std::size_t bankIndex, std::uint64_t activation, InterestWork &meter) const noexcept {
        const auto &paid = funding->banks[bankIndex];
        std::size_t first = 0, end = paid.activationCount;

        while (first < end && meter.take(1)) {
            const auto mid = first + (end - first) / 2;
            const auto observed = paid.byActivation[mid]->activation_;

            if (observed == activation)
                return true;

            if (observed < activation)
                first = mid + 1;
            else
                end = mid;
        }

        return false;
    }

    /** Reserve a conservative whole-operation bound before scanning or touching scratch.
     * The pass factor covers independent validation, duplicate, old-map, candidate, union and cleanup
     * passes. Eight complete State-plus-bank byte passes conservatively cover array assignments,
     * repeated range writes, inline counter resets, local tokens and final publication metadata.
     * Configured capacities intentionally overcharge short/no-op operations. Every nested
     * scan is bounded by (metadata + inputs) times (entries + inputs); text comparisons scan at most
     * symbolUnits each. Byte work includes complete scratch reset and old-bank retirement.
     * @param inputCount Borrowed input slots, already bounded by commandEntries.
     * @param work Remaining caller credits; successful earlier charges are not refunded.
     * @return Success or typed representability/work rejection.
     */
    std::expected<void, MuxError> reserve(std::size_t inputCount, MuxWork &work) const noexcept {
        constexpr std::size_t WORK_PASSES = 32;
        constexpr std::size_t REWRITE_PASSES = 8;
        std::size_t outer = 1;
        std::size_t inner = 1;
        std::size_t visits = 0;
        std::size_t text = 0;
        std::size_t bytes = 0;

        if (!accumulate(outer, limits.clients) || !accumulate(outer, recordCount) ||
            !accumulate(outer, limits.entries) || !accumulate(outer, limits.aggregateEntries) ||
            !accumulate(outer, inputCount) || !accumulate(inner, limits.entries) || !accumulate(inner, inputCount) ||
            !accumulate(visits, outer, inner) || visits > std::numeric_limits<std::size_t>::max() / WORK_PASSES) {
            return std::unexpected(MuxError::RESOURCE_LIMIT);
        }

        visits *= WORK_PASSES;

        std::size_t rewriteBytes = sizeof(State);

        if (!accumulate(text, visits, limits.symbolUnits) || !accumulate(rewriteBytes, bankBytes) ||
            !accumulate(bytes, rewriteBytes, REWRITE_PASSES)) {
            return std::unexpected(MuxError::RESOURCE_LIMIT);
        }

        if (!charge(work.visits, visits) || !charge(work.symbolUnits, text) || !charge(work.bytes, bytes)) {
            return std::unexpected(MuxError::WORK_LIMIT);
        }

        return {};
    }

    /** Validate provenance, exact symbol and HISTORY metadata.
     * @param key Borrowed exact key.
     * @return First input rejection, or no error.
     */
    std::optional<MuxError> validateKey(const core::SubscriptionKey &key, bool concrete = false) const noexcept {
        bool found = false;
        bool indexed = false;

        if (funding) {
            if (const auto id = funding->schema->recordId(key.context)) {
                found = true;
                indexed = records[static_cast<std::size_t>(*id)].indexed;
            }
        } else
            for (std::size_t i = 0; i < recordCount; ++i) {
                if (records[i].context.matches(key.context)) {
                    found = true;
                    indexed = records[i].indexed;
                    break;
                }
            }

        if (!found) {
            return MuxError::INVALID_CONTEXT;
        }

        if (key.selector != core::SubscriptionSelectorKind::EXACT &&
            key.selector != core::SubscriptionSelectorKind::ALL) {
            return MuxError::INVALID_SELECTOR;
        }

        if (key.selector == core::SubscriptionSelectorKind::ALL && (!key.symbol.empty() || concrete)) {
            return MuxError::INVALID_SELECTOR;
        }

        if (key.selector == core::SubscriptionSelectorKind::ALL &&
            policy != core::SubscriptionSelectorPolicy::CANONICAL_STREAM_ALL_V1) {
            return MuxError::UNSUPPORTED_SELECTOR;
        }

        const bool canonicalData = concrete && policy == core::SubscriptionSelectorPolicy::CANONICAL_STREAM_ALL_V1;

        if (key.symbol.data() == nullptr) {
            return MuxError::INVALID_SELECTOR;
        }

        if (!canonicalData && key.symbol.size() > limits.symbolUnits) {
            return MuxError::RESOURCE_LIMIT;
        }

        if (!canonicalData && !key.symbol.empty() && key.symbol.front() == u'*') {
            return MuxError::INVALID_SELECTOR;
        }

        if (family == core::SubscriptionFamily::HISTORY && !indexed) {
            return MuxError::INVALID_HISTORY;
        }

        return {};
    }

    /** Clear every scratch object after complete rewrite/cleanup work has been reserved.
     * @param bank Non-published bank whose fixed backing remains allocated.
     */
    void reset(Bank &bank) noexcept {
        for (std::size_t i = 0; i < limits.clients; ++i) {
            bank.ranges[i] = {};
        }

        for (std::size_t i = 0; i < limits.entries; ++i) {
            bank.entries[i] = {};
        }

        for (std::size_t i = 0; i < limits.aggregateEntries; ++i) {
            bank.aggregate[i] = {};
        }

        bank.entryCount = 0;
        bank.aggregateCount = 0;
        bank.symbolCount = 0;
    }

    /** Locate an exact key inside one client's fixed contiguous range.
     * @param bank Published or candidate bank.
     * @param range Explicit client range.
     * @param key Validated exact key.
     * @return Entry pointer, or null when absent.
     */
    const MuxEntry *find(const Bank &bank, Range range, const core::SubscriptionKey &key) const noexcept {
        for (std::size_t i = 0; i < range.count; ++i) {
            const auto &entry = bank.entries[range.offset + i];

            if (sameKey(entry.key, key)) {
                return &entry;
            }
        }

        return nullptr;
    }

    struct CommandInputs {
        std::span<const core::SubscriptionRequest> requests;
        std::span<const core::SubscriptionKey> keys;
        bool removing;

        std::size_t size() const noexcept {
            return removing ? keys.size() : requests.size();
        }

        const core::SubscriptionKey &operator()(std::size_t i) const noexcept {
            return removing ? keys[i] : requests[i].key;
        }
    };

    struct IndexedInputs {
        ByteLoan credit;
        std::unique_ptr<std::size_t[]> order;
        std::unique_ptr<InterestInput[]> info;
        std::size_t unique, existing;
        bool changed;
    };

    struct PlannedRows {
        ByteLoan credit;
        std::unique_ptr<InterestPlanRow[]> rows;
        std::unique_ptr<std::size_t[]> order;
        std::size_t size, groups, units, activations;
    };

    /** Validate in input order and retain the first position for each consistent key. */
    ByteResult<IndexedInputs> indexInputs(const CommandInputs &input, Range oldRange, InterestWork &meter,
                                          std::size_t intrinsicSiblingBytes) {
        using core::detail::prepaidRecordArray;
        using core::detail::recordArrayBytes;
        using core::detail::recordByteSum;
        const auto removing = input.removing;
        const auto &requests = input.requests;
        const auto count = input.size();
        const auto &keyAt = input;
        std::optional<MuxError> invalid;
        std::size_t validCount = 0;

        for (; validCount < count; ++validCount) {
            const auto &key = keyAt(validCount);

            if (!meter.take(1, key.symbol.empty() ? 0 : 1))
                return std::unexpected(MuxError::WORK_LIMIT);

            invalid = validateKey(key);

            if (!invalid && !removing) {
                if ((family == core::SubscriptionFamily::HISTORY) != requests[validCount].historyBound.has_value())
                    invalid = MuxError::INVALID_HISTORY;
                else if (!core::validDeliveryProjectionMask(requests[validCount].projectionMask))
                    invalid = MuxError::INVALID_SELECTOR;
            }

            if (invalid)
                break;
        }

        const auto positionsBytes = recordArrayBytes<std::size_t>(validCount);
        const auto inputBytes = recordArrayBytes<InterestInput>(validCount);
        auto inputCredit = acquireValues(recordByteSum(positionsBytes, inputBytes), 0, meter, intrinsicSiblingBytes);

        if (!inputCredit)
            return std::unexpected(inputCredit.error());

        auto order = prepaidRecordArray<std::size_t>(validCount, positionsBytes);
        auto info = prepaidRecordArray<InterestInput>(validCount, inputBytes);

        for (std::size_t i = 0; i < validCount; ++i)
            order[i] = i;

        if (!sortInterest(order.get(), validCount, meter, [&](auto a, auto b) {
                const auto cmp = compare(keyAt(a), keyAt(b), meter);

                return cmp < 0 || (!cmp && a < b);
            }))
            return std::unexpected(MuxError::WORK_LIMIT);

        std::size_t unique = 0, existing = 0;
        bool changed = false;

        for (std::size_t i = 0; i < validCount;) {
            const auto first = order[i++];
            order[unique++] = first;
            info[first].first = true;

            while (i < validCount && compare(keyAt(first), keyAt(order[i]), meter) == 0 && meter.ok) {
                const auto other = order[i++];

                if (!removing && (requests[first].historyBound != requests[other].historyBound ||
                                  requests[first].projectionMask != requests[other].projectionMask))
                    return std::unexpected(MuxError::CONTRADICTORY_INPUT);
            }

            if (!meter.ok)
                return std::unexpected(MuxError::WORK_LIMIT);

            const auto *previous = lookup(published, oldRange, keyAt(first), meter);

            if (!meter.ok)
                return std::unexpected(MuxError::WORK_LIMIT);

            info[first].previous = previous;
            existing += previous != nullptr;

            if (removing)
                changed |= previous != nullptr;
            else
                changed |= !previous || previous->historyBound != requests[first].historyBound ||
                           previous->projectionMask != requests[first].projectionMask;
        }

        if (invalid)
            return std::unexpected(*invalid);

        return IndexedInputs{std::move(*inputCredit), std::move(order), std::move(info), unique, existing, changed};
    }

    /** Preserve the published encounter order while grouping physical keys by a separately sorted index. */
    ByteResult<PlannedRows> planRows(Command command, const MuxClient &client, const CommandInputs &input,
                                     const IndexedInputs &indexed, std::size_t size, InterestWork &meter,
                                     std::size_t intrinsicSiblingBytes) {
        using core::detail::prepaidRecordArray;
        using core::detail::recordArrayBytes;
        using core::detail::recordByteSum;
        const auto removing = input.removing;
        const auto &requests = input.requests;
        const auto count = input.size();
        const auto &keyAt = input;
        const auto next = 1 - published;
        const auto &old = banks[published];
        const auto rowBytes = recordArrayBytes<InterestPlanRow>(size);
        const auto sortBytes = recordArrayBytes<std::size_t>(size);
        auto planCredit =
            acquireValues(recordByteSum(rowBytes, sortBytes), indexed.credit.size(), meter, intrinsicSiblingBytes);

        if (!planCredit)
            return std::unexpected(planCredit.error());

        auto rows = prepaidRecordArray<InterestPlanRow>(size, rowBytes);
        auto sorted = prepaidRecordArray<std::size_t>(size, sortBytes);
        std::size_t length = 0, units = 0, activations = 0;
        auto &bank = banks[next];
        const auto push = [&](std::size_t slot, const MuxEntry *previous,
                              const core::SubscriptionRequest *replacement) {
            auto &row = rows[length];
            row = {previous, replacement, slot};
            sorted[length] = length;
            ++length;
            units = recordByteSum(units, row.key().symbol.size());
            const auto mask = replacement ? replacement->projectionMask : previous->projectionMask;
            activations = recordByteSum(activations, 1 + static_cast<std::size_t>(std::popcount(mask)));
        };

        for (std::size_t slot = 0; slot < limits.clients; ++slot) {
            if (!meter.take(1, 0, sizeof(Range)))
                return std::unexpected(MuxError::WORK_LIMIT);

            bank.ranges[slot] = {length, 0};
            const bool edited = slot == client.slot_;

            if (!edited || command == Command::ADD || removing) {
                const auto range = old.ranges[slot];

                for (std::size_t i = 0; i < range.count; ++i) {
                    if (!meter.take(1))
                        return std::unexpected(MuxError::WORK_LIMIT);

                    const auto &entry = old.entries[range.offset + i];
                    const auto match =
                        edited ? search(indexed.order.get(), indexed.unique, entry.key, meter, keyAt) : std::nullopt;

                    if (!meter.ok)
                        return std::unexpected(MuxError::WORK_LIMIT);

                    if (!match || !removing)
                        push(slot, &entry, match ? &requests[*match] : nullptr);
                }
            }

            if (edited && (command == Command::ADD || command == Command::REPLACE)) {
                if (!meter.take(count))
                    return std::unexpected(MuxError::WORK_LIMIT);

                for (std::size_t i = 0; i < count; ++i)
                    if (indexed.info[i].first && (command != Command::ADD || !indexed.info[i].previous))
                        push(slot, indexed.info[i].previous, &requests[i]);
            }
        }

        if (!sortInterest(sorted.get(), size, meter, [&](auto a, auto b) {
                const auto cmp = compare(rows[a].key(), rows[b].key(), meter);

                return cmp < 0 || (!cmp && a < b);
            }))
            return std::unexpected(MuxError::WORK_LIMIT);

        std::size_t groups = 0;

        for (std::size_t i = 0; i < size;) {
            const auto first = sorted[i++];
            rows[first].leader = first;
            ++groups;

            while (i < size && compare(rows[first].key(), rows[sorted[i]].key(), meter) == 0 && meter.ok)
                rows[sorted[i++]].leader = first;

            if (!meter.ok)
                return std::unexpected(MuxError::WORK_LIMIT);
        }

        return PlannedRows{
            std::move(*planCredit), std::move(rows), std::move(sorted), size, groups, units, activations};
    }

    /** Admit the complete packed bank before allocating or constructing the first entry. */
    ByteResult<void> materializeRows(PlannedRows &plan, std::size_t inputBytes, std::uint64_t &nextActivation,
                                     InterestWork &meter, std::size_t intrinsicSiblingBytes) {
        using core::detail::prepaidRecordArray;
        using core::detail::recordArrayBytes;
        using core::detail::recordByteSum;
        const auto size = plan.size;
        const auto groups = plan.groups;
        const auto units = plan.units;
        const auto activations = plan.activations;
        const auto sortBytes = recordArrayBytes<std::size_t>(size);
        const auto next = 1 - published;
        auto &bank = banks[next];
        auto &rows = plan.rows;
        const auto &sorted = plan.order;
        const auto entryBytes = recordArrayBytes<MuxEntry>(size);
        const auto aggregateBytes = recordArrayBytes<core::SubscriptionRequest>(groups);
        const auto textBytes = recordArrayBytes<char16_t>(units);
        const auto activationBytes = recordArrayBytes<const MuxMembership *>(activations);
        const auto bankBytes = recordByteSum(recordByteSum(entryBytes, aggregateBytes),
                                             recordByteSum(recordByteSum(textBytes, activationBytes), sortBytes));
        auto values =
            acquireValues(bankBytes, recordByteSum(inputBytes, plan.credit.size()), meter, intrinsicSiblingBytes);

        if (!values)
            return std::unexpected(values.error());

        auto &index = funding->banks[next];
        index.values = std::move(*values);

        struct Candidate {
            State &state;
            std::size_t index;
            bool keep{};

            ~Candidate() {
                if (!keep)
                    state.releaseValues(index);
            }
        } candidate{*this, next};

        bank.entries = prepaidRecordArray<MuxEntry>(size, entryBytes);
        bank.aggregate = prepaidRecordArray<core::SubscriptionRequest>(groups, aggregateBytes);
        bank.symbols = prepaidRecordArray<char16_t>(units, textBytes);
        index.byKey = prepaidRecordArray<std::size_t>(size, sortBytes);
        index.byActivation = prepaidRecordArray<const MuxMembership *>(activations, activationBytes);

        for (std::size_t i = 0; i < size; ++i) {
            auto &row = rows[i];

            if (!meter.take(1 + core::MAX_DELIVERY_PROJECTIONS, row.key().symbol.size()))
                return std::unexpected(MuxError::WORK_LIMIT);

            if (auto result =
                    appendEntry(bank, row.desired(), row.previous, clients[row.slot].activation, nextActivation);
                !result)
                return std::unexpected(result.error());

            auto &entry = bank.entries[i];

            if (row.leader == i) {
                row.group = bank.aggregateCount++;
                bank.aggregate[row.group] = {entry.key, entry.historyBound};
            } else if (family == core::SubscriptionFamily::HISTORY) {
                auto &bound = bank.aggregate[rows[row.leader].group].historyBound;
                bound = std::min(*bound, *entry.historyBound);
            }

            index.byActivation[index.activationCount++] = &entry.membership;

            for (const auto &projection : entry.projectionMemberships)
                if (projection.activation_)
                    index.byActivation[index.activationCount++] = &projection;

            const auto position = sorted[i];
            auto &range = bank.ranges[rows[position].slot];
            index.byKey[range.offset + range.count++] = position;
        }

        if (!sortInterest(index.byActivation.get(), index.activationCount, meter, [&](auto *a, auto *b) {
                return meter.take(1) && a->activation_ < b->activation_;
            }))
            return std::unexpected(MuxError::WORK_LIMIT);

        candidate.keep = true;

        return {};
    }

    ByteResult<PreparedChange> prepareFunded(Command command, const MuxClient &client,
                                             std::span<const core::SubscriptionRequest> requests,
                                             std::span<const core::SubscriptionKey> keys, MuxWork &work,
                                             std::size_t intrinsicSiblingBytes) {
        InterestWork meter{work};
        funding->pressure.reset();
        const auto &old = banks[published];
        const auto oldRange = old.ranges[client.slot_];
        const CommandInputs input{requests, keys, command == Command::REMOVE};
        auto indexed = indexInputs(input, oldRange, meter, intrinsicSiblingBytes);

        if (!indexed)
            return std::unexpected(indexed.error());

        if (preparation == std::numeric_limits<std::uint64_t>::max())
            return std::unexpected(MuxError::IDENTITY_EXHAUSTED);

        ++preparation;
        funding->discarded = true;
        const auto next = 1 - published;
        releaseValues(next);
        std::size_t selected = indexed->unique;

        if (command == Command::ADD)
            selected = core::detail::recordByteSum(oldRange.count, indexed->unique - indexed->existing);

        if (input.removing)
            selected = oldRange.count - indexed->existing;

        const bool changed = command == Command::REMOVE_CLIENT || indexed->changed || selected != oldRange.count;
        auto nextActivation = lastMembership;
        const auto token = [&] {
            funding->discarded = false;

            return PreparedChange{identity,
                                  revision,
                                  preparation,
                                  nextActivation,
                                  command == Command::REMOVE_CLIENT ? std::optional{client.slot_} : std::nullopt,
                                  changed};
        };

        if (!changed)
            return token();

        if (revision == std::numeric_limits<std::uint64_t>::max())
            return std::unexpected(MuxError::IDENTITY_EXHAUSTED);

        const auto size = core::detail::recordByteSum(old.entryCount - oldRange.count, selected);
        auto plan = planRows(command, client, input, *indexed, size, meter, intrinsicSiblingBytes);

        if (!plan)
            return std::unexpected(plan.error());

        if (auto stored = materializeRows(*plan, indexed->credit.size(), nextActivation, meter, intrinsicSiblingBytes);
            !stored)
            return std::unexpected(stored.error());

        return token();
    }

    /** Append owned text, stable activation and exact aggregate demand to private scratch.
     * @param bank Non-published bank.
     * @param request Validated borrowed desired input.
     * @param previous Equal key in the same old client, or null.
     * @param clientActivation Non-reused active client identity.
     * @param nextMembership Private candidate activation counter, published only on commit.
     * @return Success or resource/identity rejection; published bank remains untouched.
     */
    std::expected<void, MuxError> appendEntry(Bank &bank, const core::SubscriptionRequest &request,
                                              const MuxEntry *previous, std::uint64_t clientActivation,
                                              std::uint64_t &nextMembership) noexcept {
        if (bank.entryCount == limits.entries ||
            request.key.symbol.size() > limits.totalSymbolUnits - bank.symbolCount) {
            return std::unexpected(MuxError::RESOURCE_LIMIT);
        }

        MuxMembership membership;

        if (previous && previous->historyBound == request.historyBound) {
            membership = previous->membership;
        } else {
            const auto issued = nextInterestIdentity(nextMembership);

            if (!issued) {
                return std::unexpected(MuxError::IDENTITY_EXHAUSTED);
            }

            membership.identity_ = identity;
            membership.clientActivation_ = clientActivation;
            membership.activation_ = nextMembership = *issued;
        }

        auto *text = request.key.symbol.empty() ? &bank.emptySymbol : bank.symbols.get() + bank.symbolCount;
        std::copy(request.key.symbol.begin(), request.key.symbol.end(), text);
        bank.symbolCount += request.key.symbol.size();
        auto &entry = bank.entries[bank.entryCount++];
        entry = {{request.key.context, {text, request.key.symbol.size()}, request.key.selector},
                 request.historyBound,
                 std::move(membership),
                 request.projectionMask,
                 {}};

        for (std::size_t i = 0; i < core::MAX_DELIVERY_PROJECTIONS; ++i) {
            const auto bit = core::DeliveryProjectionMask{1} << i;

            if (!(request.projectionMask & bit)) {
                continue;
            }

            if (previous && previous->historyBound == request.historyBound && (previous->projectionMask & bit)) {
                entry.projectionMemberships[i] = previous->projectionMemberships[i];
            } else {
                const auto issued = nextInterestIdentity(nextMembership);

                if (!issued) {
                    return std::unexpected(MuxError::IDENTITY_EXHAUSTED);
                }

                auto &projection = entry.projectionMemberships[i];
                projection.identity_ = identity;
                projection.clientActivation_ = clientActivation;
                projection.activation_ = nextMembership = *issued;
            }
        }

        return {};
    }

    std::expected<void, MuxError> append(Bank &bank, const core::SubscriptionRequest &request, const MuxEntry *previous,
                                         std::uint64_t clientActivation, std::uint64_t &nextMembership) noexcept {
        if (auto added = appendEntry(bank, request, previous, clientActivation, nextMembership); !added)
            return added;

        const auto &entry = bank.entries[bank.entryCount - 1];

        for (std::size_t i = 0; i < bank.aggregateCount; ++i) {
            auto &aggregate = bank.aggregate[i];

            if (sameKey(aggregate.key, entry.key)) {
                if (family == core::SubscriptionFamily::HISTORY && *entry.historyBound < *aggregate.historyBound) {
                    aggregate.historyBound = entry.historyBound;
                }

                return {};
            }
        }

        if (bank.aggregateCount == limits.aggregateEntries) {
            return std::unexpected(MuxError::RESOURCE_LIMIT);
        }

        bank.aggregate[bank.aggregateCount++] = {entry.key, entry.historyBound};

        return {};
    }
};

MuxState::MuxState(std::unique_ptr<State> state) noexcept : state_(std::move(state)) {
}

MuxState::~MuxState() {
    if (state_ && state_->funding) {
        // The raw State and funding wrapper must be deleted before their common reservation returns.
        auto backing = std::move(state_->funding->owner);
        state_.reset();
    }
}

MuxState::MuxState(MuxState &&other) noexcept = default;

MuxState &MuxState::operator=(MuxState &&other) noexcept {
    if (this != &other) {
        auto backing =
            state_ && state_->funding ? std::move(state_->funding->owner) : core::detail::RecordByteReservation{};
        state_.reset();
        state_ = std::move(other.state_);
    }

    return *this;
}

std::expected<MuxState, MuxError>
detail::MuxStateAccess::createFunded(std::shared_ptr<const core::LocalSchema> schema, core::SubscriptionFamily family,
                                     std::shared_ptr<core::detail::RecordByteState> index, MuxWork &work,
                                     core::SubscriptionSelectorPolicy policy,
                                     core::detail::RecordBlockError *pressure) {
    using NativeState = MuxState::State;
    using ByteError = core::detail::RecordBlockError;
    using Loan = core::detail::RecordByteReservation;

    if (!charge(work.operations, 1))
        return std::unexpected(MuxError::WORK_LIMIT);

    if (!schema || !index || !schema->sharesIdentityWith(*schema))
        return std::unexpected(MuxError::INVALID_CONFIGURATION);

    if (family != core::SubscriptionFamily::STREAM && family != core::SubscriptionFamily::TICKER &&
        family != core::SubscriptionFamily::HISTORY)
        return std::unexpected(MuxError::INVALID_STATE);

    if ((policy != core::SubscriptionSelectorPolicy::EXACT_ONLY &&
         policy != core::SubscriptionSelectorPolicy::CANONICAL_EXACT_V1 &&
         policy != core::SubscriptionSelectorPolicy::CANONICAL_STREAM_ALL_V1) ||
        (policy == core::SubscriptionSelectorPolicy::CANONICAL_STREAM_ALL_V1 &&
         family != core::SubscriptionFamily::STREAM))
        return std::unexpected(MuxError::UNSUPPORTED_SELECTOR);

    constexpr auto control = core::detail::qualifiedRecordControlBytes<detail::Identity>();

    if (!control)
        return std::unexpected(MuxError::INVALID_STATE);

    try {
        const auto records = schema->records();
        const auto recordBytes = core::detail::recordArrayBytes<NativeState::Record>(records.size());
        std::size_t total = sizeof(NativeState) + sizeof(InterestByteStorage);
        std::size_t construction = 0;

        if (!accumulate(total, recordBytes) || !accumulate(total, *control) || !accumulate(construction, total, 2)) {
            if (pressure)
                *pressure = ByteError::SIZE_OVERFLOW;

            return std::unexpected(MuxError::RESOURCE_LIMIT);
        }

        if (!charge(work.visits, records.size() + 1) || !charge(work.bytes, construction))
            return std::unexpected(MuxError::WORK_LIMIT);

        auto backing = Loan::adopt(index, 0);

        if (auto admitted = backing.tryGrowTo(total); !admitted) {
            if (pressure)
                *pressure = admitted.error();

            return std::unexpected(MuxError::RESOURCE_LIMIT);
        }

        // Keep the whole raw-object reservation local until every fallible construction has succeeded.
        auto state = std::make_unique<NativeState>();
        state->funding = std::make_unique<InterestByteStorage>();
        auto controlCredit = backing.transferToAllocator(*control);
        state->identity = std::allocate_shared<detail::Identity>(
            core::detail::RecordBlockAllocator<detail::Identity>{*controlCredit, false, true});
        state->records = core::detail::prepaidRecordArray<NativeState::Record>(records.size(), recordBytes);
        state->recordCount = records.size();
        state->policy = policy;
        state->family = family;
        state->storageBytes = total;
        const auto representable = std::numeric_limits<std::size_t>::max();
        state->limits = {records.size(), 0, representable, representable, representable, representable, representable,
                         index->capacity};

        for (std::size_t i = 0; i < records.size(); ++i) {
            state->records[i] = {schema->recordContext(static_cast<std::int32_t>(i)),
                                 records[i].hasTime && records[i].indexedTimeLayout.has_value()};
        }

        state->funding->schema = std::move(schema);
        state->funding->index = std::move(index);
        state->funding->fixedBytes = total;
        state->funding->owner = std::move(backing);

        return MuxState(std::move(state));
    } catch (ByteError error) {
        if (pressure)
            *pressure = error;

        return std::unexpected(MuxError::RESOURCE_LIMIT);
    } catch (const std::bad_alloc &) {
        return std::unexpected(MuxError::ALLOCATION_FAILURE);
    }
}

std::weak_ptr<const void> detail::MuxStateAccess::weakIdentity(const MuxState &owner) noexcept {
    return owner.state_ ? std::weak_ptr<const void>{owner.state_->identity} : std::weak_ptr<const void>{};
}

std::expected<MuxClient, MuxError> detail::MuxStateAccess::createClient(MuxState &owner, MuxWork &work,
                                                                        core::detail::RecordBlockError *pressure) {
    if (owner.state_ && owner.state_->funding)
        owner.state_->funding->pressure.reset();

    auto result = owner.createClient(work);

    if (!result && pressure && owner.state_ && owner.state_->funding && owner.state_->funding->pressure)
        *pressure = *owner.state_->funding->pressure;

    return result;
}

std::expected<MuxClient, MuxError> detail::MuxStateAccess::createClientWith(MuxState &owner, MuxWork &work,
                                                                            void *context,
                                                                            BeforeClientPublish beforePublish,
                                                                            std::size_t requiredIndexBytes,
                                                                            core::detail::RecordBlockError *pressure) {
    if (!charge(work.operations, 1))
        return std::unexpected(MuxError::WORK_LIMIT);

    if (!owner.state_ || !owner.state_->funding || !beforePublish)
        return std::unexpected(MuxError::INVALID_STATE);

    auto result = owner.state_->byteClient(work, context, beforePublish, requiredIndexBytes);

    if (!result && pressure && owner.state_->funding->pressure)
        *pressure = *owner.state_->funding->pressure;

    return result;
}

std::expected<detail::MuxStateAccess::PreparedReplace, MuxError>
detail::MuxStateAccess::prepareReplace(MuxState &owner, const MuxClient &client,
                                       std::span<const core::SubscriptionRequest> requests, MuxWork &work,
                                       core::detail::RecordBlockError *pressure, std::size_t intrinsicSiblingBytes) {
    return prepareCommand(owner, MuxState::Command::REPLACE, client, requests, {}, work, pressure,
                          intrinsicSiblingBytes);
}

std::expected<detail::MuxStateAccess::PreparedReplace, MuxError>
detail::MuxStateAccess::prepareAdd(MuxState &owner, const MuxClient &client,
                                   std::span<const core::SubscriptionRequest> requests, MuxWork &work,
                                   core::detail::RecordBlockError *pressure, std::size_t intrinsicSiblingBytes) {
    return prepareCommand(owner, MuxState::Command::ADD, client, requests, {}, work, pressure, intrinsicSiblingBytes);
}

std::expected<detail::MuxStateAccess::PreparedReplace, MuxError>
detail::MuxStateAccess::prepareRemove(MuxState &owner, const MuxClient &client,
                                      std::span<const core::SubscriptionKey> keys, MuxWork &work,
                                      core::detail::RecordBlockError *pressure, std::size_t intrinsicSiblingBytes) {
    return prepareCommand(owner, MuxState::Command::REMOVE, client, {}, keys, work, pressure, intrinsicSiblingBytes);
}

std::expected<detail::MuxStateAccess::PreparedReplace, MuxError>
detail::MuxStateAccess::prepareCommand(MuxState &owner, MuxState::Command command, const MuxClient &client,
                                       std::span<const core::SubscriptionRequest> requests,
                                       std::span<const core::SubscriptionKey> keys, MuxWork &work,
                                       core::detail::RecordBlockError *pressure, std::size_t intrinsicSiblingBytes) {
    if (owner.state_ && owner.state_->funding)
        owner.state_->funding->pressure.reset();

    auto result = owner.prepare(command, client, requests, keys, work, intrinsicSiblingBytes);

    if (!result && pressure && owner.state_ && owner.state_->funding && owner.state_->funding->pressure)
        *pressure = *owner.state_->funding->pressure;

    return result;
}

void detail::MuxStateAccess::discard(MuxState &owner, const PreparedReplace &candidate) noexcept {
    if (owner.current(candidate) && owner.state_->funding) {
        owner.state_->releaseValues(1 - owner.state_->published);
        owner.state_->funding->discarded = true;
    }
}

std::expected<MuxState, MuxError> MuxState::create(const core::LocalSchema &schema, core::SubscriptionFamily family,
                                                   MuxLimits limits, MuxWork &work,
                                                   core::SubscriptionSelectorPolicy policy) {
    if (!charge(work.operations, 1)) {
        return std::unexpected(MuxError::WORK_LIMIT);
    }

    if (family != core::SubscriptionFamily::STREAM && family != core::SubscriptionFamily::TICKER &&
        family != core::SubscriptionFamily::HISTORY) {
        return std::unexpected(MuxError::INVALID_STATE);
    }

    if ((policy != core::SubscriptionSelectorPolicy::EXACT_ONLY &&
         policy != core::SubscriptionSelectorPolicy::CANONICAL_EXACT_V1 &&
         policy != core::SubscriptionSelectorPolicy::CANONICAL_STREAM_ALL_V1) ||
        (policy == core::SubscriptionSelectorPolicy::CANONICAL_STREAM_ALL_V1 &&
         family != core::SubscriptionFamily::STREAM)) {
        return std::unexpected(MuxError::UNSUPPORTED_SELECTOR);
    }

    if (!schema.sharesIdentityWith(schema)) {
        return std::unexpected(MuxError::INVALID_CONFIGURATION);
    }

    const auto records = schema.records();

    if (records.size() > limits.schemaRecords) {
        return std::unexpected(MuxError::RESOURCE_LIMIT);
    }

    std::size_t bankBytes = 0;
    std::size_t bytes = sizeof(MuxState) + sizeof(State) + sizeof(detail::Identity);
    std::size_t visits = 1;

    if (!accumulate(bankBytes, limits.clients, sizeof(State::Range)) ||
        !accumulate(bankBytes, limits.entries, sizeof(MuxEntry)) ||
        !accumulate(bankBytes, limits.aggregateEntries, sizeof(core::SubscriptionRequest)) ||
        !accumulate(bankBytes, limits.totalSymbolUnits, sizeof(char16_t)) || !accumulate(bytes, bankBytes, 2) ||
        !accumulate(bytes, records.size(), sizeof(State::Record)) ||
        !accumulate(bytes, limits.clients, sizeof(State::Client)) || !accumulate(bytes, schema.storageBytes()) ||
        !accumulate(visits, limits.clients, 3) || !accumulate(visits, limits.entries, 2) ||
        !accumulate(visits, limits.aggregateEntries, 2) || !accumulate(visits, records.size())) {
        return std::unexpected(MuxError::INVALID_CONFIGURATION);
    }

    if (bytes > limits.residentBytes) {
        return std::unexpected(MuxError::RESOURCE_LIMIT);
    }

    std::size_t creationBytes = 0;
    std::size_t creationVisits = 0;

    // Reserve initialization and possible failure disposal, then the separate record-capture fill.
    if (!accumulate(creationBytes, bytes, 2) || !accumulate(creationBytes, records.size(), sizeof(State::Record)) ||
        !accumulate(creationVisits, visits, 2) || !accumulate(creationVisits, records.size())) {
        return std::unexpected(MuxError::INVALID_CONFIGURATION);
    }

    if (!charge(work.visits, creationVisits) || !charge(work.bytes, creationBytes)) {
        return std::unexpected(MuxError::WORK_LIMIT);
    }

    try {
        auto state = std::make_unique<State>();
        state->limits = limits;
        state->policy = policy;
        state->family = family;
        state->recordCount = records.size();
        state->storageBytes = bytes;
        state->bankBytes = bankBytes;
        state->identity = std::make_shared<detail::Identity>();
        state->records = std::make_unique<State::Record[]>(records.size());
        state->clients = std::make_unique<State::Client[]>(limits.clients);

        for (std::size_t i = 0; i < records.size(); ++i) {
            state->records[i] = {schema.recordContext(static_cast<std::int32_t>(i)),
                                 records[i].hasTime && records[i].indexedTimeLayout.has_value()};
        }

        for (auto &bank : state->banks) {
            bank.ranges = std::make_unique<State::Range[]>(limits.clients);
            bank.entries = std::make_unique<MuxEntry[]>(limits.entries);
            bank.aggregate = std::make_unique<core::SubscriptionRequest[]>(limits.aggregateEntries);
            bank.symbols = std::make_unique<char16_t[]>(limits.totalSymbolUnits);
        }

        return MuxState(std::move(state));
    } catch (const std::bad_alloc &) {
        return std::unexpected(MuxError::ALLOCATION_FAILURE);
    }
}

std::expected<MuxClient, MuxError> MuxState::createClient(MuxWork &work) {
    if (!charge(work.operations, 1)) {
        return std::unexpected(MuxError::WORK_LIMIT);
    }

    if (!state_) {
        return std::unexpected(MuxError::INVALID_STATE);
    }

    auto &state = *state_;

    if (state.funding)
        return state.byteClient(work);

    if (!charge(work.visits, state.limits.clients) ||
        !charge(work.bytes, sizeof(State::Client) + sizeof(MuxClient) + 2 * sizeof(std::uint64_t))) {
        return std::unexpected(MuxError::WORK_LIMIT);
    }

    for (std::size_t i = 0; i < state.limits.clients; ++i) {
        if (state.clients[i].activation != 0) {
            continue;
        }

        if (state.lastClient == std::numeric_limits<std::uint64_t>::max() ||
            state.revision == std::numeric_limits<std::uint64_t>::max()) {
            return std::unexpected(MuxError::IDENTITY_EXHAUSTED);
        }

        MuxClient result;
        result.identity_ = state.identity;
        result.slot_ = i;
        result.activation_ = ++state.lastClient;
        state.clients[i].activation = result.activation_;
        ++state.revision;

        return result;
    }

    return std::unexpected(MuxError::RESOURCE_LIMIT);
}

std::expected<MuxState::PreparedChange, MuxError> MuxState::prepare(Command command, const MuxClient &client,
                                                                    std::span<const core::SubscriptionRequest> requests,
                                                                    std::span<const core::SubscriptionKey> keys,
                                                                    MuxWork &work, std::size_t intrinsicSiblingBytes) {
    if (!charge(work.operations, 1)) {
        return std::unexpected(MuxError::WORK_LIMIT);
    }

    if (!state_) {
        return std::unexpected(MuxError::INVALID_STATE);
    }

    auto &state = *state_;

    if (!state.valid(client)) {
        return std::unexpected(MuxError::INVALID_CLIENT);
    }

    if (state.funding) {
        try {
            return state.prepareFunded(command, client, requests, keys, work, intrinsicSiblingBytes);
        } catch (core::detail::RecordBlockError error) {
            state.funding->pressure = error;

            return std::unexpected(MuxError::RESOURCE_LIMIT);
        } catch (const std::bad_alloc &) {
            return std::unexpected(MuxError::ALLOCATION_FAILURE);
        }
    }

    const auto inputCount = command == Command::REMOVE ? keys.size() : requests.size();

    if (inputCount > state.limits.commandEntries) {
        return std::unexpected(MuxError::RESOURCE_LIMIT);
    }

    if (const auto reserved = state.reserve(inputCount, work); !reserved) {
        return std::unexpected(reserved.error());
    }

    for (std::size_t i = 0; i < inputCount; ++i) {
        const auto &key = command == Command::REMOVE ? keys[i] : requests[i].key;

        if (const auto error = state.validateKey(key)) {
            return std::unexpected(*error);
        }

        if (command != Command::REMOVE &&
            ((state.family == core::SubscriptionFamily::HISTORY) != requests[i].historyBound.has_value())) {
            return std::unexpected(MuxError::INVALID_HISTORY);
        }

        if (command != Command::REMOVE && !core::validDeliveryProjectionMask(requests[i].projectionMask)) {
            return std::unexpected(MuxError::INVALID_SELECTOR);
        }

        if (command != Command::REMOVE) {
            for (std::size_t j = 0; j < i; ++j) {
                if (sameKey(key, requests[j].key) && (requests[i].historyBound != requests[j].historyBound ||
                                                      requests[i].projectionMask != requests[j].projectionMask)) {
                    return std::unexpected(MuxError::CONTRADICTORY_INPUT);
                }
            }
        }
    }

    if (state.preparation == std::numeric_limits<std::uint64_t>::max()) {
        return std::unexpected(MuxError::IDENTITY_EXHAUSTED);
    }

    ++state.preparation;
    const auto &old = state.banks[state.published];
    auto &candidate = state.banks[1 - state.published];
    state.reset(candidate);
    auto nextMembership = state.lastMembership;

    for (std::size_t slot = 0; slot < state.limits.clients; ++slot) {
        auto &range = candidate.ranges[slot];
        range.offset = candidate.entryCount;
        const auto oldRange = old.ranges[slot];
        const bool selected = slot == client.slot_;

        if (!selected || command == Command::ADD || command == Command::REMOVE) {
            for (std::size_t i = 0; i < oldRange.count; ++i) {
                const auto &entry = old.entries[oldRange.offset + i];
                core::SubscriptionRequest desired{entry.key, entry.historyBound, entry.projectionMask};
                bool removed = false;

                if (selected) {
                    for (std::size_t j = 0; j < inputCount; ++j) {
                        const auto &key = command == Command::REMOVE ? keys[j] : requests[j].key;

                        if (sameKey(entry.key, key)) {
                            if (command == Command::REMOVE) {
                                removed = true;
                            } else {
                                desired = requests[j];
                            }

                            break;
                        }
                    }
                }

                if (!removed) {
                    if (auto result =
                            state.append(candidate, desired, &entry, state.clients[slot].activation, nextMembership);
                        !result) {
                        return std::unexpected(result.error());
                    }
                }
            }
        }

        if (selected && (command == Command::ADD || command == Command::REPLACE)) {
            for (std::size_t i = 0; i < requests.size(); ++i) {
                const auto *previous = state.find(old, oldRange, requests[i].key);

                if (command == Command::ADD && previous) {
                    continue;
                }

                bool duplicate = false;

                for (std::size_t j = 0; j < i; ++j) {
                    if (sameKey(requests[i].key, requests[j].key)) {
                        duplicate = true;
                        break;
                    }
                }

                if (!duplicate) {
                    if (auto result =
                            state.append(candidate, requests[i], previous, client.activation_, nextMembership);
                        !result) {
                        return std::unexpected(result.error());
                    }
                }
            }
        }

        range.count = candidate.entryCount - range.offset;
    }

    const auto previousRange = old.ranges[client.slot_];
    const auto nextRange = candidate.ranges[client.slot_];
    bool changed = command == Command::REMOVE_CLIENT || previousRange.count != nextRange.count;

    for (std::size_t i = 0; !changed && i < previousRange.count; ++i) {
        const auto &entry = old.entries[previousRange.offset + i];
        const auto *next = state.find(candidate, nextRange, entry.key);
        changed = !next || next->historyBound != entry.historyBound || next->projectionMask != entry.projectionMask;
    }

    if (changed && state.revision == std::numeric_limits<std::uint64_t>::max()) {
        return std::unexpected(MuxError::IDENTITY_EXHAUSTED);
    }

    return PreparedChange{state.identity,
                          state.revision,
                          state.preparation,
                          nextMembership,
                          command == Command::REMOVE_CLIENT ? std::optional{client.slot_} : std::nullopt,
                          changed};
}

bool MuxState::current(const PreparedChange &candidate) const noexcept {
    return state_ && state_->identity == candidate.identity && state_->revision == candidate.baseRevision &&
           state_->preparation == candidate.preparation && (!state_->funding || !state_->funding->discarded);
}

std::expected<std::span<const MuxEntry>, MuxError> MuxState::preparedEntries(const PreparedChange &candidate,
                                                                             const MuxClient &client) const noexcept {
    if (!current(candidate))
        return std::unexpected(MuxError::INVALID_STATE);

    if (!state_->valid(client))
        return std::unexpected(MuxError::INVALID_CLIENT);

    const auto &bank = state_->banks[candidate.changed ? 1 - state_->published : state_->published];
    const auto range = bank.ranges[client.slot_];

    return std::span<const MuxEntry>{bank.entries.get() + range.offset, range.count};
}

std::expected<std::span<const core::SubscriptionRequest>, MuxError>
MuxState::preparedAggregate(const PreparedChange &candidate) const noexcept {
    if (!current(candidate))
        return std::unexpected(MuxError::INVALID_STATE);

    const auto &bank = state_->banks[candidate.changed ? 1 - state_->published : state_->published];

    return std::span<const core::SubscriptionRequest>{bank.aggregate.get(), bank.aggregateCount};
}

std::expected<MuxChange, MuxError> MuxState::commit(const PreparedChange &candidate) noexcept {
    if (!current(candidate)) {
        return std::unexpected(MuxError::INVALID_STATE);
    }

    auto &state = *state_;

    if (!candidate.changed) {
        return MuxChange{state.revision, false};
    }

    // All fallible work is complete. Publication changes only fixed metadata and the bank index.
    state.published = 1 - state.published;
    state.lastMembership = candidate.membership;

    if (state.funding)
        state.releaseValues(1 - state.published);

    if (candidate.retiredSlot) {
        state.clients[*candidate.retiredSlot].activation = 0;

        if (state.funding)
            state.funding->firstFree = std::min(state.funding->firstFree, *candidate.retiredSlot);
    }

    ++state.revision;

    return MuxChange{state.revision, true};
}

std::expected<MuxChange, MuxError> MuxState::apply(Command command, const MuxClient &client,
                                                   std::span<const core::SubscriptionRequest> requests,
                                                   std::span<const core::SubscriptionKey> keys, MuxWork &work) {
    const auto candidate = prepare(command, client, requests, keys, work);

    if (!candidate) {
        return std::unexpected(candidate.error());
    }

    return commit(*candidate);
}

std::expected<MuxChange, MuxError> MuxState::removeClient(const MuxClient &client, MuxWork &work) {
    return apply(Command::REMOVE_CLIENT, client, {}, {}, work);
}

std::expected<MuxChange, MuxError> MuxState::add(const MuxClient &client,
                                                 std::span<const core::SubscriptionRequest> requests, MuxWork &work) {
    return apply(Command::ADD, client, requests, {}, work);
}

std::expected<MuxChange, MuxError> MuxState::remove(const MuxClient &client,
                                                    std::span<const core::SubscriptionKey> keys, MuxWork &work) {
    return apply(Command::REMOVE, client, {}, keys, work);
}

std::expected<MuxChange, MuxError>
MuxState::replace(const MuxClient &client, std::span<const core::SubscriptionRequest> requests, MuxWork &work) {
    return apply(Command::REPLACE, client, requests, {}, work);
}

std::expected<MuxChange, MuxError> MuxState::clear(const MuxClient &client, MuxWork &work) {
    return apply(Command::CLEAR, client, {}, {}, work);
}

std::expected<std::span<const MuxEntry>, MuxError> MuxState::clientEntries(const MuxClient &client) const noexcept {
    if (!state_) {
        return std::unexpected(MuxError::INVALID_STATE);
    }

    if (!state_->valid(client)) {
        return std::unexpected(MuxError::INVALID_CLIENT);
    }

    const auto &bank = state_->banks[state_->published];
    const auto range = bank.ranges[client.slot_];

    if (range.count == 0) {
        return std::span<const MuxEntry>{};
    }

    return std::span<const MuxEntry>{bank.entries.get() + range.offset, range.count};
}

std::span<const core::SubscriptionRequest> MuxState::aggregateEntries() const noexcept {
    if (!state_ || state_->banks[state_->published].aggregateCount == 0) {
        return {};
    }

    const auto &bank = state_->banks[state_->published];

    return {bank.aggregate.get(), bank.aggregateCount};
}

std::expected<std::optional<MuxMembership>, MuxError> MuxState::select(const MuxClient &client,
                                                                       core::SubscriptionKey key,
                                                                       std::optional<std::int64_t> rawTime,
                                                                       MuxWork &work) const {
    if (state_ && state_->funding) {
        auto matches = state_->matchEntries(client, key, rawTime, work);

        if (!matches)
            return std::unexpected(matches.error());

        if (!(*matches)[0])
            return std::optional<MuxMembership>{};

        auto selected = (*matches)[0]->membership;

        if ((*matches)[1])
            selected.alternateActivation_ = (*matches)[1]->membership.activation_;

        return std::optional<MuxMembership>{std::move(selected)};
    }

    if (!charge(work.operations, 1)) {
        return std::unexpected(MuxError::WORK_LIMIT);
    }

    if (!state_) {
        return std::unexpected(MuxError::INVALID_STATE);
    }

    if (!state_->valid(client)) {
        return std::unexpected(MuxError::INVALID_CLIENT);
    }

    if (!charge(work.visits, state_->recordCount)) {
        return std::unexpected(MuxError::WORK_LIMIT);
    }

    // Exact concrete-key validation can inspect the leading UTF-16 unit.
    if (state_->policy != core::SubscriptionSelectorPolicy::CANONICAL_STREAM_ALL_V1 && !key.symbol.empty() &&
        !charge(work.symbolUnits, 1)) {
        return std::unexpected(MuxError::WORK_LIMIT);
    }

    if (const auto error = state_->validateKey(key, true)) {
        return std::unexpected(*error);
    }

    if ((state_->family == core::SubscriptionFamily::HISTORY) != rawTime.has_value()) {
        return std::unexpected(MuxError::INVALID_HISTORY);
    }

    const auto &bank = state_->banks[state_->published];

    if (state_->policy == core::SubscriptionSelectorPolicy::CANONICAL_STREAM_ALL_V1) {
        const auto range = bank.ranges[client.slot_];
        std::size_t visits = 1;
        std::size_t units = 0;

        if (!accumulate(visits, range.count, 2) || !accumulate(units, range.count, key.symbol.size()) ||
            !accumulate(units, units)) {
            return std::unexpected(MuxError::RESOURCE_LIMIT);
        }

        if (!charge(work.visits, visits) || !charge(work.symbolUnits, units)) {
            return std::unexpected(MuxError::WORK_LIMIT);
        }

        MuxMembership selected;

        for (std::size_t i = 0; i < range.count; ++i) {
            const auto &candidate = bank.entries[range.offset + i];

            if (candidate.key.context.matches(key.context) &&
                (candidate.key.selector == core::SubscriptionSelectorKind::ALL || candidate.key.symbol == key.symbol)) {
                if (selected.activation_ == 0) {
                    selected = candidate.membership;
                } else {
                    selected.alternateActivation_ = candidate.membership.activation_;
                }
            }
        }

        return selected.activation_ == 0 ? std::optional<MuxMembership>{} : std::optional<MuxMembership>{selected};
    }

    const auto range = bank.ranges[client.slot_];
    std::size_t units = 0;

    if (!accumulate(units, range.count, key.symbol.size())) {
        return std::unexpected(MuxError::RESOURCE_LIMIT);
    }

    if (!charge(work.visits, range.count) || !charge(work.symbolUnits, units)) {
        return std::unexpected(MuxError::WORK_LIMIT);
    }

    const auto *entry = state_->find(bank, range, key);

    if (!entry || (rawTime && *rawTime < *entry->historyBound)) {
        return std::optional<MuxMembership>{};
    }

    return std::optional<MuxMembership>{entry->membership};
}

std::expected<bool, MuxError> MuxState::isCurrent(const MuxClient &client, const MuxMembership &membership,
                                                  MuxWork &work) const {
    return isCurrentInBank(client, membership, work, false);
}

std::expected<bool, MuxError> MuxState::isCurrentInBank(const MuxClient &client, const MuxMembership &membership,
                                                        MuxWork &work, bool inactive) const {
    if (!charge(work.operations, 1)) {
        return std::unexpected(MuxError::WORK_LIMIT);
    }

    if (!state_) {
        return std::unexpected(MuxError::INVALID_STATE);
    }

    if (!state_->valid(client)) {
        return std::unexpected(MuxError::INVALID_CLIENT);
    }

    const auto &bank = state_->banks[inactive ? 1 - state_->published : state_->published];

    if (state_->funding) {
        InterestWork meter{work};

        if (!meter.take(1))
            return std::unexpected(MuxError::WORK_LIMIT);

        if (membership.identity_ != state_->identity || membership.clientActivation_ != client.activation_ ||
            membership.activation_ == 0)
            return false;

        const bool found = state_->hasActivation(inactive ? 1 - state_->published : state_->published,
                                                 membership.activation_, meter) ||
                           (membership.alternateActivation_ &&
                            state_->hasActivation(inactive ? 1 - state_->published : state_->published,
                                                  membership.alternateActivation_, meter));

        if (!meter.ok)
            return std::unexpected(MuxError::WORK_LIMIT);

        return found;
    }

    const auto range = bank.ranges[client.slot_];

    std::size_t visits = 1;

    if (!accumulate(visits, range.count)) {
        return std::unexpected(MuxError::RESOURCE_LIMIT);
    }

    if (membership.alternateActivation_ != 0 && !accumulate(visits, range.count)) {
        return std::unexpected(MuxError::RESOURCE_LIMIT);
    }

    if (!charge(work.visits, visits)) {
        return std::unexpected(MuxError::WORK_LIMIT);
    }

    if (membership.identity_ != state_->identity || membership.clientActivation_ != client.activation_ ||
        membership.activation_ == 0) {
        return false;
    }

    for (std::size_t i = 0; i < range.count; ++i) {
        if (bank.entries[range.offset + i].membership.activation_ == membership.activation_ ||
            (membership.alternateActivation_ != 0 &&
             bank.entries[range.offset + i].membership.activation_ == membership.alternateActivation_)) {
            return true;
        }

        for (const auto &projection : bank.entries[range.offset + i].projectionMemberships) {
            if (projection.activation_ == membership.activation_ ||
                (membership.alternateActivation_ != 0 && projection.activation_ == membership.alternateActivation_)) {
                return true;
            }
        }
    }

    return false;
}

std::expected<core::CapturedDeliveryProjections<MuxMembership>, MuxError>
MuxState::selectProjections(const MuxClient &client, core::SubscriptionKey key, std::optional<std::int64_t> rawTime,
                            MuxWork &work) const {
    if (state_ && state_->funding) {
        const auto matches = state_->matchEntries(client, key, rawTime, work);

        if (!matches)
            return std::unexpected(matches.error());

        core::CapturedDeliveryProjections<MuxMembership> result;

        for (const auto *entry : *matches) {
            if (!entry)
                break;

            if (!charge(work.visits, 1 + core::MAX_DELIVERY_PROJECTIONS))
                return std::unexpected(MuxError::WORK_LIMIT);

            if (!result.mask)
                result.physical = entry->membership;
            else
                result.physical.alternateActivation_ = entry->membership.activation_;

            for (std::size_t i = 0; i < core::MAX_DELIVERY_PROJECTIONS; ++i) {
                const auto bit = core::DeliveryProjectionMask{1} << i;

                if (!(entry->projectionMask & bit))
                    continue;

                if (result.mask & bit)
                    result.memberships[i].alternateActivation_ = entry->projectionMemberships[i].activation_;
                else
                    result.memberships[i] = entry->projectionMemberships[i];
            }

            result.mask |= entry->projectionMask;
        }

        return result;
    }

    const auto physical = select(client, key, rawTime, work);

    if (!physical) {
        return std::unexpected(physical.error());
    }

    core::CapturedDeliveryProjections<MuxMembership> result;

    if (!*physical) {
        return result;
    }

    result.physical = **physical;
    const auto &bank = state_->banks[state_->published];
    const auto range = bank.ranges[client.slot_];
    std::size_t visits = 1;
    std::size_t units = 0;

    if (!accumulate(visits, range.count, core::MAX_DELIVERY_PROJECTIONS + 2) ||
        !accumulate(units, range.count, key.symbol.size()) || !accumulate(units, units)) {
        return std::unexpected(MuxError::RESOURCE_LIMIT);
    }

    if (!charge(work.visits, visits) || !charge(work.symbolUnits, units)) {
        return std::unexpected(MuxError::WORK_LIMIT);
    }

    for (std::size_t n = 0; n < range.count; ++n) {
        const auto &entry = bank.entries[range.offset + n];

        if (!entry.key.context.matches(key.context) ||
            (entry.key.selector != core::SubscriptionSelectorKind::ALL && entry.key.symbol != key.symbol) ||
            (rawTime && *rawTime < *entry.historyBound)) {
            continue;
        }

        for (std::size_t i = 0; i < core::MAX_DELIVERY_PROJECTIONS; ++i) {
            const auto bit = core::DeliveryProjectionMask{1} << i;

            if (!(entry.projectionMask & bit)) {
                continue;
            }

            if (!(result.mask & bit)) {
                result.memberships[i] = entry.projectionMemberships[i];
            } else if (result.memberships[i].activation_ != entry.projectionMemberships[i].activation_) {
                result.memberships[i].alternateActivation_ = entry.projectionMemberships[i].activation_;
            }

            result.mask |= bit;
        }
    }

    return result;
}

std::expected<core::DeliveryProjectionMask, MuxError>
MuxState::currentProjectionMask(const MuxClient &client,
                                const core::CapturedDeliveryProjections<MuxMembership> &captured, MuxWork &work) const {
    return currentProjectionMaskInBank(client, captured, work, false);
}

std::expected<core::DeliveryProjectionMask, MuxError>
MuxState::currentProjectionMaskInBank(const MuxClient &client,
                                      const core::CapturedDeliveryProjections<MuxMembership> &captured, MuxWork &work,
                                      bool inactive) const {
    core::DeliveryProjectionMask result = 0;

    if (captured.mask == 0) {
        const auto owner = isCurrentInBank(client, {}, work, inactive);

        if (!owner) {
            return std::unexpected(owner.error());
        }

        return result;
    }

    for (std::size_t i = 0; i < core::MAX_DELIVERY_PROJECTIONS; ++i) {
        const auto bit = core::DeliveryProjectionMask{1} << i;

        if (!(captured.mask & bit)) {
            continue;
        }

        const auto current = isCurrentInBank(client, captured.memberships[i], work, inactive);

        if (!current) {
            return std::unexpected(current.error());
        }

        if (*current) {
            result |= bit;
        }
    }

    return result;
}

core::SubscriptionSelectorPolicy MuxState::selectorPolicy() const noexcept {
    return state_ ? state_->policy : core::SubscriptionSelectorPolicy::EXACT_ONLY;
}

std::uint64_t MuxState::revision() const noexcept {
    return state_ ? state_->revision : 0;
}

std::size_t MuxState::storageBytes() const noexcept {
    return state_ ? (state_->funding ? state_->ownBacking() : state_->storageBytes) : 0;
}
} // namespace org::ttldtor::qdcxx::mux
