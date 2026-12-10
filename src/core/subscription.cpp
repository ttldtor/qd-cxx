// Copyright (c) 2026 ttldtor.
// SPDX-License-Identifier: BSL-1.0

#include "subscription_state_access.hpp"

#include "funded_record_array.hpp"
#include "funded_schema_copy.hpp"
#include "qualified_record_control.hpp"

#include <algorithm>
#include <bit>
#include <limits>
#include <new>
#include <numeric>
#include <utility>

namespace org::ttldtor::qdcxx::core {

/** Fixed owner token retained independently of desired entries to prevent address-reuse ABA. */
struct SubscriptionMembership::Identity {
    struct Funding;
    const Funding *asFunding() const noexcept;
    bool funded = false;                    ///< Set only on the allocator-backed Funding subtype.
    mutable bool candidateReserved = false; ///< Accessed only by the serialized desired-state owner and candidate.
};

namespace {
/** Numerical indexes own no membership tokens or contexts. */
struct DesiredLookup {
    std::unique_ptr<std::size_t[]> keys;
    std::unique_ptr<std::uint64_t[]> activations;
    std::size_t activationCount{};
};

/** One sorted position and one publication-order marker per borrowed input. */
struct DesiredInputSlot {
    static constexpr std::size_t ABSENT = std::numeric_limits<std::size_t>::max();
    std::size_t position{};
    std::size_t appendOrdinal = ABSENT;
};

} // namespace

/** The serialized owner and its sole candidate release their lookup arrays before detached tokens outlive them. */
struct SubscriptionMembership::Identity::Funding final : SubscriptionMembership::Identity {
    std::shared_ptr<detail::RecordByteState> index; ///< Shared index domain; no operational owner.
    std::size_t baseBytes = 0; ///< Own control and schema facts are required throughout desired-state operations.
    mutable detail::RecordByteReservation records;   ///< Schema facts until the serialized owner releases them.
    mutable detail::RecordByteReservation published; ///< Published desired entries and UTF-16 backing.
    mutable detail::RecordByteReservation staged;    ///< Candidate, or replaced backing until its destructor finishes.

    mutable DesiredLookup currentLookup;
    mutable DesiredLookup stagedLookup;

    void finishIndexes(std::span<const SubscriptionEntry> entries, std::span<DesiredInputSlot> input,
                       bool firstPublication, SubscriptionWork &work) const;

    /** Admit one desired allocation without misclassifying mandatory transaction overlap as foreign occupancy.
     * @param bytes New allocation request, not yet charged to INDEX.
     * @param scratch This preparation's already retained temporary backing.
     * @param intrinsicSiblingBytes Disjoint sibling backing already retained on the same INDEX until commit
     * or abandonment. These bytes classify the intrinsic floor and must not be reserved a second time.
     * @return Owning reservation or precise intrinsic/temporary byte refusal, preserving all prior backing.
     */
    std::expected<detail::RecordByteReservation, detail::RecordBlockError>
    reserve(std::size_t bytes, std::size_t scratch = 0, std::size_t intrinsicSiblingBytes = 0) const noexcept {
        const auto available = index->capacity - baseBytes - published.size();

        if (intrinsicSiblingBytes > available)
            return std::unexpected(detail::RecordBlockError::CAPACITY_EXCEEDED);

        const auto remaining = available - intrinsicSiblingBytes;

        if (scratch > remaining || bytes > remaining - scratch)
            return std::unexpected(detail::RecordBlockError::CAPACITY_EXCEEDED);

        auto loan = detail::RecordByteReservation::adopt(index, 0);

        if (auto result = loan.tryGrowTo(bytes); !result)
            return std::unexpected(result.error());

        return loan;
    }

    /** Bind bookkeeping to the existing lane index.
     * @param bank Pure domain retained until the last membership control is deallocated.
     */
    explicit Funding(std::shared_ptr<detail::RecordByteState> bank) noexcept : index(std::move(bank)) {
        funded = true;
    }
};

const SubscriptionMembership::Identity::Funding *SubscriptionMembership::Identity::asFunding() const noexcept {
    return funded ? static_cast<const Funding *>(this) : nullptr;
}

SubscriptionState::Candidate::Candidate(const SubscriptionState &owner) noexcept
    : identity_(owner.identity_), baseRevision_(owner.revision_) {
    identity_->candidateReserved = true;
}

SubscriptionState::Candidate::~Candidate() {
    if (identity_) {
        entries_.reset();
        symbols_.reset();

        if (identity_->funded) {
            const auto &funding = *identity_->asFunding();
            funding.stagedLookup = {};
            funding.staged = {};
        }

        identity_->candidateReserved = false;
    }
}

std::expected<SubscriptionChange, SubscriptionError>
detail::SubscriptionStateAccess::commitReplace(SubscriptionState &owner, PreparedReplace candidate) noexcept {
    return owner.publish(std::move(candidate));
}

std::span<const SubscriptionEntry> detail::SubscriptionStateAccess::entries(const SubscriptionState &owner,
                                                                            const PreparedReplace &candidate) noexcept {
    if (!owner.owns(candidate)) {
        return {};
    }

    return candidate.changed_ ? std::span(candidate.entries_.get(), candidate.size_) : owner.entries();
}

std::optional<std::uint64_t> detail::SubscriptionStateAccess::revision(const SubscriptionState &owner,
                                                                       const PreparedReplace &candidate) noexcept {
    if (!owner.owns(candidate)) {
        return {};
    }

    return candidate.baseRevision_ + candidate.changed_;
}

bool detail::SubscriptionStateAccess::isCurrent(const SubscriptionState &owner, const PreparedReplace &candidate,
                                                const SubscriptionMembership &membership) noexcept {
    return owner.owns(candidate) && owner.isCurrentIn(entries(owner, candidate), membership);
}

/** Immutable schema facts retained without copying unrelated declaration storage. */
struct SubscriptionState::Record {
    RecordContext context;
    bool indexed = false;
};

namespace {

/** Internal unwinding carries only a fixed typed cause; it never escapes the command boundary. */
struct Rejected {
    SubscriptionError error;
};

/** Debit work before starting the corresponding bounded step.
 * @param remaining Remaining caller-owned turn credits.
 * @param amount Required work in the counter's units.
 */
void charge(std::size_t &remaining, std::size_t amount) {
    if (amount > remaining) {
        throw Rejected{SubscriptionError::WORK_LIMIT};
    }

    remaining -= amount;
}

/** Add logical backing capacity without wraparound.
 * @param current Capacity already accounted in this scope.
 * @param extra Additional requested units or slots.
 * @param maximum Finite maximum in the same units.
 * @return Sum, or a resource rejection before overflow.
 */
std::size_t addCapacity(std::size_t current, std::size_t extra, std::size_t maximum) {
    if (current > maximum || extra > maximum - current) {
        throw Rejected{SubscriptionError::RESOURCE_LIMIT};
    }

    return current + extra;
}

/** Compare exact keys while charging each visited key and each examined UTF-16 pair.
 * @param left First borrowed exact key.
 * @param right Second borrowed exact key.
 * @param work Remaining caller turn credits.
 * @return Whether provenance and every UTF-16 unit agree.
 */
bool equalKey(const SubscriptionKey &left, const SubscriptionKey &right, SubscriptionWork &work) {
    charge(work.keyVisits, 1);

    if (left.selector != right.selector || !left.context.matches(right.context) ||
        left.symbol.size() != right.symbol.size()) {
        return false;
    }

    for (std::size_t i = 0; i < left.symbol.size(); ++i) {
        charge(work.symbolUnits, 2);

        if (left.symbol[i] != right.symbol[i]) {
            return false;
        }
    }

    return true;
}

/** Both stored keys have already passed provenance validation against one complete schema. */
int compareDesiredKeys(const SubscriptionKey &a, const SubscriptionKey &b, SubscriptionWork *work) {
    if (work)
        charge(work->keyVisits, 1);

    const auto left = std::pair{detail::FundedSchemaFactory::localRecordId(a.context), a.selector};
    const auto right = std::pair{detail::FundedSchemaFactory::localRecordId(b.context), b.selector};

    if (left != right)
        return left < right ? -1 : 1;

    if (work) {
        const auto bound = std::min(a.symbol.size(), b.symbol.size());
        charge(work->symbolUnits, bound);
        charge(work->symbolUnits, bound);
    }

    return a.symbol.compare(b.symbol);
}

/** Locate a matching position in a sorted array without materializing keys. */
template <class At>
std::optional<std::size_t> locateKey(std::size_t count, const SubscriptionKey &key, At at,
                                     SubscriptionWork *work = nullptr) {
    std::size_t first = 0;

    while (first < count) {
        const auto mid = first + (count - first) / 2;
        const auto comparison = compareDesiredKeys(at(mid), key, work);

        if (!comparison)
            return mid;

        if (comparison < 0)
            first = mid + 1;
        else
            count = mid;
    }

    return {};
}

/** Sort validated borrowed keys without changing the original order or owning their text.
 * Each slot's position participates in sorted order. Its marker is addressed by the original input ordinal.
 */
template <class KeyAt>
std::expected<void, SubscriptionError> indexInputs(std::span<DesiredInputSlot> input,
                                                   std::span<const SubscriptionRequest> requests, bool removing,
                                                   std::span<const SubscriptionEntry> previous,
                                                   const DesiredLookup &lookup, KeyAt keyAt, SubscriptionWork &work) {
    for (std::size_t i = 0; i < input.size(); ++i)
        input[i].position = i;

    std::sort(input.begin(), input.end(), [&](const auto &a, const auto &b) {
        const auto result = compareDesiredKeys(keyAt(a.position), keyAt(b.position), &work);

        return result < 0 || (!result && a.position < b.position);
    });

    for (std::size_t i = 0; i < input.size();) {
        const auto first = input[i++].position;

        while (i < input.size() && !compareDesiredKeys(keyAt(first), keyAt(input[i].position), &work)) {
            const auto duplicate = input[i++].position;

            if (!removing && (requests[duplicate].historyBound != requests[first].historyBound ||
                              requests[duplicate].projectionMask != requests[first].projectionMask))
                return std::unexpected(SubscriptionError::CONTRADICTORY_INPUT);
        }

        if (!removing && !locateKey(
                             previous.size(), keyAt(first),
                             [&](std::size_t n) -> const auto & {
                                 return previous[lookup.keys[n]].key;
                             },
                             &work))
            input[first].appendOrdinal = 0;
    }

    return {};
}

} // namespace

void SubscriptionMembership::Identity::Funding::finishIndexes(std::span<const SubscriptionEntry> entries,
                                                              std::span<DesiredInputSlot> input, bool firstPublication,
                                                              SubscriptionWork &work) const {
    auto &index = stagedLookup;

    if (firstPublication) {
        // The first publication already has a sorted input. Map distinct first occurrences onto stable output.
        charge(work.keyVisits, input.size());
        charge(work.keyVisits, input.size());
        std::size_t position = 0;

        for (std::size_t i = 0; i < input.size(); ++i)
            if (input[i].appendOrdinal != DesiredInputSlot::ABSENT)
                input[i].appendOrdinal = position++;

        position = 0;

        for (std::size_t i = 0; i < input.size(); ++i) {
            auto entry = input[input[i].position].appendOrdinal;

            if (entry != DesiredInputSlot::ABSENT)
                index.keys[position++] = entry;
        }
    } else {
        charge(work.keyVisits, entries.size());
        std::iota(index.keys.get(), index.keys.get() + entries.size(), std::size_t{0});
        std::sort(index.keys.get(), index.keys.get() + entries.size(), [&](auto a, auto b) {
            return compareDesiredKeys(entries[a].key, entries[b].key, &work) < 0;
        });
    }

    bool sorted = true;
    const auto appendActivation = [&](const SubscriptionMembership &member) {
        charge(work.keyVisits, 1);

        if (member.activation_) {
            if (index.activationCount && index.activations[index.activationCount - 1] > member.activation_)
                sorted = false;

            index.activations[index.activationCount++] = member.activation_;
        }
    };

    for (const auto &entry : entries) {
        appendActivation(entry.membership);

        for (const auto &projection : entry.projectionMemberships)
            appendActivation(projection);
    }

    if (!sorted)
        std::sort(index.activations.get(), index.activations.get() + index.activationCount, [&](auto a, auto b) {
            charge(work.keyVisits, 1);

            return a < b;
        });
}

const SubscriptionEntry *detail::SubscriptionStateAccess::findIn(const SubscriptionState &owner,
                                                                 std::span<const SubscriptionEntry> entries,
                                                                 const SubscriptionKey &key) noexcept {
    if (entries.empty() || !key.symbol.data())
        return nullptr;

    if (const auto *funding = owner.identity_->asFunding()) {
        const auto id = FundedSchemaFactory::localRecordId(key.context);

        if (id < 0 || static_cast<std::size_t>(id) >= owner.recordCount_ ||
            !owner.records_[id].context.matches(key.context))
            return nullptr;

        const auto &lookup = entries.data() == owner.entries_.get() ? funding->currentLookup : funding->stagedLookup;
        const auto found = locateKey(entries.size(), key, [&](std::size_t n) -> const auto & {
            return entries[lookup.keys[n]].key;
        });

        return found ? &entries[lookup.keys[*found]] : nullptr;
    }

    for (const auto &entry : entries)
        if (entry.key.context.matches(key.context) && entry.key.selector == key.selector &&
            entry.key.symbol == key.symbol)
            return &entry;

    return nullptr;
}

const SubscriptionEntry *detail::SubscriptionStateAccess::find(const SubscriptionState &owner,
                                                               const SubscriptionKey &key) noexcept {
    return findIn(owner, owner.entries(), key);
}

const SubscriptionEntry *detail::SubscriptionStateAccess::find(const SubscriptionState &owner,
                                                               const PreparedReplace &candidate,
                                                               const SubscriptionKey &key) noexcept {
    return findIn(owner, entries(owner, candidate), key);
}

CapturedDeliveryProjections<SubscriptionMembership>
captureDeliveryProjections(const SubscriptionEntry &first, const SubscriptionEntry *second) noexcept {
    CapturedDeliveryProjections<SubscriptionMembership> result;
    result.physical = second ? SubscriptionMembership::anyOf(first.membership, second->membership) : first.membership;

    for (std::size_t i = 0; i < MAX_DELIVERY_PROJECTIONS; ++i) {
        const auto bit = DeliveryProjectionMask{1} << i;
        const bool a = (first.projectionMask & bit) != 0;
        const bool b = second && (second->projectionMask & bit) != 0;

        if (!a && !b) {
            continue;
        }

        result.mask |= bit;
        result.memberships[i] = a ? first.projectionMemberships[i] : second->projectionMemberships[i];

        if (a && b) {
            result.memberships[i] =
                SubscriptionMembership::anyOf(first.projectionMemberships[i], second->projectionMemberships[i]);
        }
    }

    return result;
}

SubscriptionKey allSymbols(RecordContext context) noexcept {
    return {std::move(context), u"", SubscriptionSelectorKind::ALL};
}

SubscriptionMembership SubscriptionMembership::anyOf(const SubscriptionMembership &first,
                                                     const SubscriptionMembership &second) noexcept {
    if (!first.identity_ || first.identity_ != second.identity_ || first.activation_ == 0 || second.activation_ == 0 ||
        first.alternateActivation_ != 0 || second.alternateActivation_ != 0) {
        return {};
    }

    auto result = first;

    if (first.activation_ != second.activation_) {
        result.alternateActivation_ = second.activation_;
    }

    return result;
}

SubscriptionSelectorPolicy SubscriptionState::selectorPolicy() const noexcept {
    return identity_ ? selectorPolicy_ : SubscriptionSelectorPolicy::EXACT_ONLY;
}

SubscriptionState::SubscriptionState() noexcept = default;

void SubscriptionState::releaseFundedBacking() noexcept {
    if (identity_ && identity_->funded) {
        const auto &funding = static_cast<const SubscriptionMembership::Identity::Funding &>(*identity_);
        records_.reset();
        entries_.reset();
        symbols_.reset();
        funding.currentLookup = {};
        funding.records = {};
        funding.published = {};
    }
}

SubscriptionState::~SubscriptionState() {
    releaseFundedBacking();
}

SubscriptionState::SubscriptionState(SubscriptionState &&other) noexcept {
    *this = std::move(other);
}

SubscriptionState &SubscriptionState::operator=(SubscriptionState &&other) noexcept {
    if (this == &other) {
        return *this;
    }

    releaseFundedBacking();
    records_ = std::move(other.records_);
    recordCount_ = std::exchange(other.recordCount_, 0);
    identity_ = std::move(other.identity_);
    family_ = other.family_;
    selectorPolicy_ = other.selectorPolicy_;
    limits_ = other.limits_;
    entries_ = std::move(other.entries_);
    symbols_ = std::move(other.symbols_);
    size_ = std::exchange(other.size_, 0);
    symbolUnits_ = std::exchange(other.symbolUnits_, 0);
    revision_ = std::exchange(other.revision_, 0);
    lastActivation_ = std::exchange(other.lastActivation_, 0);

    return *this;
}

std::expected<SubscriptionState, SubscriptionError> SubscriptionState::create(const LocalSchema &schema,
                                                                              SubscriptionFamily family,
                                                                              SubscriptionLimits limits,
                                                                              SubscriptionSelectorPolicy policy) {
    return createImpl(schema, family, limits, policy, {}, nullptr);
}

std::expected<std::size_t, SubscriptionError>
detail::SubscriptionStateAccess::emptyIndexBytes(const LocalSchema &schema) noexcept {
    using Funding = decltype(SubscriptionState::identity_)::element_type::Funding;
    constexpr auto control = qualifiedRecordControlBytes<Funding>();

    if (!control || !schema.sharesIdentityWith(schema))
        return std::unexpected(SubscriptionError::INVALID_STATE);

    try {
        return recordByteSum(*control, recordArrayBytes<SubscriptionState::Record>(schema.records().size()));
    } catch (RecordBlockError) {
        return std::unexpected(SubscriptionError::RESOURCE_LIMIT);
    }
}

std::size_t detail::SubscriptionStateAccess::ownedIndexBytes(const SubscriptionState &owner) noexcept {
    const auto *funding = owner.identity_ ? owner.identity_->asFunding() : nullptr;

    return funding ? funding->baseBytes + funding->published.size() + funding->staged.size() : 0;
}

std::expected<SubscriptionState, SubscriptionError> detail::SubscriptionStateAccess::createFunded(
    const LocalSchema &schema, SubscriptionFamily family, SubscriptionSelectorPolicy policy,
    const std::shared_ptr<RecordByteState> &index, RecordBlockError *pressure) {
    if (!index) {
        return std::unexpected(SubscriptionError::INVALID_STATE);
    }

    // Borrowed duplicate inputs consume work only. Physical arrays are admitted together by their actual bytes.
    constexpr auto REPRESENTABLE = std::numeric_limits<std::size_t>::max();
    const SubscriptionLimits limits{schema.records().size(), REPRESENTABLE, REPRESENTABLE, REPRESENTABLE,
                                    REPRESENTABLE,           REPRESENTABLE, REPRESENTABLE};

    return SubscriptionState::createImpl(schema, family, limits, policy, index, pressure);
}

std::expected<SubscriptionState, SubscriptionError>
SubscriptionState::createImpl(const LocalSchema &schema, SubscriptionFamily family, SubscriptionLimits limits,
                              SubscriptionSelectorPolicy policy, const std::shared_ptr<detail::RecordByteState> &index,
                              detail::RecordBlockError *pressure) {
    if (family != SubscriptionFamily::STREAM && family != SubscriptionFamily::TICKER &&
        family != SubscriptionFamily::HISTORY) {
        return std::unexpected(SubscriptionError::INVALID_STATE);
    }

    if ((policy != SubscriptionSelectorPolicy::EXACT_ONLY && policy != SubscriptionSelectorPolicy::CANONICAL_EXACT_V1 &&
         policy != SubscriptionSelectorPolicy::CANONICAL_STREAM_ALL_V1) ||
        (policy == SubscriptionSelectorPolicy::CANONICAL_STREAM_ALL_V1 && family != SubscriptionFamily::STREAM)) {
        return std::unexpected(SubscriptionError::UNSUPPORTED_SELECTOR);
    }

    const auto count = schema.records().size();

    if (count > limits.schemaRecords || count > std::numeric_limits<std::size_t>::max() / sizeof(Record)) {
        return std::unexpected(SubscriptionError::RESOURCE_LIMIT);
    }

    try {
        SubscriptionState state;

        state.family_ = family;
        state.selectorPolicy_ = policy;
        state.limits_ = limits;

        if (index) {
            using Funding = SubscriptionMembership::Identity::Funding;
            constexpr auto qualified = detail::qualifiedRecordControlBytes<Funding>();

            const auto bytes = detail::SubscriptionStateAccess::emptyIndexBytes(schema);

            if (!bytes) {
                if (pressure && bytes.error() == SubscriptionError::RESOURCE_LIMIT)
                    *pressure = detail::RecordBlockError::SIZE_OVERFLOW;

                return std::unexpected(bytes.error());
            }

            const auto control = *qualified;
            const auto records = *bytes - control;
            auto all = detail::RecordByteReservation::adopt(index, 0);

            if (auto admitted = all.tryGrowTo(*bytes); !admitted) {
                if (pressure)
                    *pressure = admitted.error();

                return std::unexpected(SubscriptionError::RESOURCE_LIMIT);
            }

            auto paid = all.transferToAllocator(control);
            auto identity =
                std::allocate_shared<Funding>(detail::RecordBlockAllocator<Funding>{*paid, false, true}, index);
            identity->baseBytes = *bytes;
            state.identity_ = identity;
            identity->records = std::move(all);
            state.records_ = detail::prepaidRecordArray<Record>(count, records);
        } else {
            state.identity_ = std::make_shared<SubscriptionMembership::Identity>();

            if (count != 0) {
                state.records_ = std::make_unique<Record[]>(count);
            }
        }

        for (std::size_t i = 0; i < count; ++i) {
            state.records_[i] = {schema.recordContext(static_cast<std::int32_t>(i)),
                                 schema.records()[i].hasTime && schema.records()[i].indexedTimeLayout.has_value()};
        }

        state.recordCount_ = count;

        return state;
    } catch (detail::RecordBlockError error) {
        if (pressure) {
            *pressure = error;
        }

        return std::unexpected(SubscriptionError::RESOURCE_LIMIT);
    } catch (const std::bad_alloc &) {
        return std::unexpected(SubscriptionError::ALLOCATION_FAILURE);
    }
}

std::expected<SubscriptionState::Candidate, SubscriptionError>
SubscriptionState::prepare(Command command, std::span<const SubscriptionRequest> requests,
                           std::span<const SubscriptionKey> keys, SubscriptionWork &work,
                           detail::RecordBlockError *pressure, std::size_t intrinsicSiblingBytes) {
    try {
        charge(work.commands, 1);

        if (!identity_ || identity_->candidateReserved) {
            throw Rejected{SubscriptionError::INVALID_STATE};
        }

        const auto inputSize = command == Command::REMOVE ? keys.size() : requests.size();

        if (inputSize > limits_.commandEntries) {
            throw Rejected{SubscriptionError::RESOURCE_LIMIT};
        }

        const auto *funding = identity_->asFunding();
        const auto keyAt = [&](std::size_t i) -> const SubscriptionKey & {
            return command == Command::REMOVE ? keys[i] : requests[i].key;
        };
        const auto validate = [&](std::size_t i) -> std::optional<SubscriptionError> {
            const auto &key = keyAt(i);
            charge(work.keyVisits, 1);

            bool found = false;
            bool indexed = false;

            if (funding) {
                const auto record = detail::FundedSchemaFactory::localRecordId(key.context);
                charge(work.keyVisits, 1);

                if (record >= 0 && static_cast<std::size_t>(record) < recordCount_ &&
                    records_[record].context.matches(key.context)) {
                    found = true;
                    indexed = records_[record].indexed;
                }
            } else
                for (std::size_t record = 0; record < recordCount_; ++record) {
                    charge(work.keyVisits, 1);

                    if (key.context.matches(records_[record].context)) {
                        found = true;
                        indexed = records_[record].indexed;

                        break;
                    }
                }

            if (!found) {
                return SubscriptionError::INVALID_CONTEXT;
            }

            if (key.selector != SubscriptionSelectorKind::EXACT && key.selector != SubscriptionSelectorKind::ALL) {
                return SubscriptionError::INVALID_SELECTOR;
            }

            if (key.selector == SubscriptionSelectorKind::ALL && !key.symbol.empty()) {
                return SubscriptionError::INVALID_SELECTOR;
            }

            if (key.selector == SubscriptionSelectorKind::ALL &&
                selectorPolicy_ != SubscriptionSelectorPolicy::CANONICAL_STREAM_ALL_V1) {
                return SubscriptionError::UNSUPPORTED_SELECTOR;
            }

            if (key.symbol.data() == nullptr) {
                return SubscriptionError::INVALID_SELECTOR;
            }

            if (key.symbol.size() > limits_.symbolUnits) {
                return SubscriptionError::RESOURCE_LIMIT;
            }

            // Conservatively charge every input unit, including duplicates and reserved strings.
            charge(work.symbolUnits, key.symbol.size());

            constexpr char16_t RESERVED_PREFIX = u'*';

            if (!key.symbol.empty() && key.symbol.front() == RESERVED_PREFIX) {
                return SubscriptionError::INVALID_SELECTOR;
            }

            if (family_ == SubscriptionFamily::HISTORY && !indexed) {
                return SubscriptionError::INVALID_HISTORY;
            }

            if (command != Command::REMOVE) {
                if (!validDeliveryProjectionMask(requests[i].projectionMask)) {
                    return SubscriptionError::INVALID_SELECTOR;
                }

                const auto hasBound = requests[i].historyBound.has_value();

                if ((family_ == SubscriptionFamily::HISTORY && !hasBound) ||
                    (family_ != SubscriptionFamily::HISTORY && hasBound)) {
                    return SubscriptionError::INVALID_HISTORY;
                }
            }

            return {};
        };
        std::size_t validated = 0;
        std::optional<SubscriptionError> invalid;

        for (; validated < inputSize; ++validated) {
            invalid = validate(validated);

            if (invalid)
                break;

            if (funding)
                continue;

            const auto i = validated;
            const auto &key = keyAt(i);

            for (std::size_t previous = 0; previous < i; ++previous) {
                const auto &previousKey = command == Command::REMOVE ? keys[previous] : requests[previous].key;

                if (equalKey(key, previousKey, work) && command != Command::REMOVE &&
                    (requests[i].historyBound != requests[previous].historyBound ||
                     requests[i].projectionMask != requests[previous].projectionMask)) {
                    throw Rejected{SubscriptionError::CONTRADICTORY_INPUT};
                }
            }
        }

        detail::RecordByteReservation scratch;
        std::unique_ptr<DesiredInputSlot[]> inputStorage;
        DesiredInputSlot single;
        auto *input = &single;

        if (funding) {
            if (validated > 1) {
                auto bytes = detail::recordArrayBytes<DesiredInputSlot>(validated);
                auto admitted = funding->reserve(bytes, 0, intrinsicSiblingBytes);

                if (!admitted) {
                    if (pressure)
                        *pressure = admitted.error();

                    return std::unexpected(SubscriptionError::RESOURCE_LIMIT);
                }

                scratch = std::move(*admitted);
                charge(work.keyVisits, validated);
                inputStorage = detail::prepaidRecordArray<DesiredInputSlot>(validated, bytes);
                input = inputStorage.get();
            }

            if (const auto result = indexInputs(std::span(input, validated), requests, command == Command::REMOVE,
                                                entries(), funding->currentLookup, keyAt, work);
                !result)
                return std::unexpected(result.error());
        }

        if (invalid)
            return std::unexpected(*invalid);

        const auto findInput = [&](const SubscriptionKey &key) -> std::optional<std::size_t> {
            if (funding) {
                const auto found = locateKey(
                    inputSize, key,
                    [&](std::size_t n) -> const auto & {
                        return keyAt(input[n].position);
                    },
                    &work);

                return found ? std::optional(input[*found].position) : std::nullopt;
            }

            for (std::size_t i = 0; i < inputSize; ++i) {
                const auto &inputKey = command == Command::REMOVE ? keys[i] : requests[i].key;

                if (equalKey(key, inputKey, work)) {
                    return i;
                }
            }

            return std::nullopt;
        };

        /** Enumerate the complete candidate without allocating temporary maps or key copies. */
        const auto visitCandidate = [&](const auto &visit) {
            if (command == Command::CLEAR) {
                return;
            }

            for (std::size_t i = 0; i < size_; ++i) {
                charge(work.keyVisits, 1);

                const auto &entry = entries_[i];
                const auto input = findInput(entry.key);

                if ((command == Command::REMOVE && input) || (command == Command::REPLACE && !input)) {
                    continue;
                }

                const auto bound =
                    input && command != Command::REMOVE ? requests[*input].historyBound : entry.historyBound;

                const auto mask =
                    input && command != Command::REMOVE ? requests[*input].projectionMask : entry.projectionMask;
                visit(entry.key, bound, mask, &entry);
            }

            if (command == Command::REMOVE) {
                return;
            }

            for (std::size_t i = 0; i < requests.size(); ++i) {
                charge(work.keyVisits, 1);

                if (funding) {
                    if (input[i].appendOrdinal != DesiredInputSlot::ABSENT)
                        visit(requests[i].key, requests[i].historyBound, requests[i].projectionMask, nullptr);

                    continue;
                }

                bool present = false;

                for (std::size_t previous = 0; previous < i && !present; ++previous) {
                    present = equalKey(requests[i].key, requests[previous].key, work);
                }

                for (std::size_t old = 0; old < size_ && !present; ++old) {
                    present = equalKey(requests[i].key, entries_[old].key, work);
                }

                if (!present) {
                    visit(requests[i].key, requests[i].historyBound, requests[i].projectionMask, nullptr);
                }
            }
        };

        std::size_t candidateSize = 0;
        std::size_t candidateUnits = 0;
        std::uint64_t activations = 0;
        std::size_t lookupActivations = 0;
        bool changed = false;

        visitCandidate([&](const SubscriptionKey &key, std::optional<std::int64_t> bound, DeliveryProjectionMask mask,
                           const SubscriptionEntry *previous) {
            candidateSize = addCapacity(candidateSize, 1, limits_.entries);
            candidateUnits = addCapacity(candidateUnits, key.symbol.size(), limits_.totalSymbolUnits);

            if (funding)
                lookupActivations = detail::recordByteSum(lookupActivations, 1U + std::popcount(mask));

            const bool renewed = !previous || previous->historyBound != bound;
            const auto issue = [&] {
                if (activations == std::numeric_limits<std::uint64_t>::max()) {
                    throw Rejected{SubscriptionError::IDENTITY_EXHAUSTED};
                }

                ++activations;
            };

            if (renewed || (mask & ~previous->projectionMask)) {
                issue();
            }

            for (std::size_t i = 0; i < MAX_DELIVERY_PROJECTIONS; ++i) {
                const auto bit = DeliveryProjectionMask{1} << i;

                if ((mask & bit) && (renewed || !(previous->projectionMask & bit))) {
                    issue();
                }
            }

            changed = changed || renewed || previous->projectionMask != mask;
        });

        changed = changed || candidateSize != size_;

        if (!changed) {
            return Candidate(*this);
        }

        if (revision_ == std::numeric_limits<std::uint64_t>::max() ||
            activations > std::numeric_limits<std::uint64_t>::max() - lastActivation_) {
            throw Rejected{SubscriptionError::IDENTITY_EXHAUSTED};
        }

        (void)addCapacity(size_, candidateSize, limits_.peakEntries);
        (void)addCapacity(symbolUnits_, candidateUnits, limits_.peakSymbolUnits);

        if (candidateSize > std::numeric_limits<std::size_t>::max() / sizeof(SubscriptionEntry) ||
            candidateUnits > std::numeric_limits<std::size_t>::max() / sizeof(char16_t)) {
            throw Rejected{SubscriptionError::RESOURCE_LIMIT};
        }

        // Reserve initialization and disposal visits even if a later copy exhausts its turn.
        charge(work.keyVisits, candidateSize);
        charge(work.keyVisits, candidateSize);

        Candidate candidate(*this);

        if (funding) {
            const auto entries = detail::recordArrayBytes<SubscriptionEntry>(candidateSize);
            const auto symbols = detail::recordArrayBytes<char16_t>(candidateUnits);
            const auto order = detail::recordArrayBytes<std::size_t>(candidateSize);
            const auto active = detail::recordArrayBytes<std::uint64_t>(lookupActivations);
            const auto bytes =
                detail::recordByteSum(detail::recordByteSum(entries, symbols), detail::recordByteSum(order, active));
            auto admitted = funding->reserve(bytes, scratch.size(), intrinsicSiblingBytes);

            if (!admitted) {
                if (pressure)
                    *pressure = admitted.error();

                return std::unexpected(SubscriptionError::RESOURCE_LIMIT);
            }

            funding->staged = std::move(*admitted);
            candidate.entries_ = detail::prepaidRecordArray<SubscriptionEntry>(candidateSize, entries);
            candidate.symbols_ = detail::prepaidRecordArray<char16_t>(candidateUnits, symbols);
            funding->stagedLookup.keys = detail::prepaidRecordArray<std::size_t>(candidateSize, order);
            funding->stagedLookup.activations = detail::prepaidRecordArray<std::uint64_t>(lookupActivations, active);
        } else {
            if (candidateSize != 0) {
                candidate.entries_ = std::make_unique<SubscriptionEntry[]>(candidateSize);
            }

            if (candidateUnits != 0) {
                candidate.symbols_ = std::make_unique_for_overwrite<char16_t[]>(candidateUnits);
            }
        }

        std::size_t entryOffset = 0;
        std::size_t symbolOffset = 0;
        auto lastActivation = lastActivation_;

        visitCandidate([&](const SubscriptionKey &key, std::optional<std::int64_t> bound, DeliveryProjectionMask mask,
                           const SubscriptionEntry *previous) {
            charge(work.symbolUnits, key.symbol.size());

            const auto *symbol = u"";

            if (!key.symbol.empty()) {
                std::copy_n(key.symbol.data(), key.symbol.size(), candidate.symbols_.get() + symbolOffset);
                symbol = candidate.symbols_.get() + symbolOffset;
            }

            auto &entry = candidate.entries_[entryOffset++];

            entry.key = {key.context, std::u16string_view(symbol, key.symbol.size()), key.selector};
            entry.historyBound = bound;
            entry.projectionMask = mask;

            if (previous && previous->historyBound == bound && !(mask & ~previous->projectionMask)) {
                entry.membership = previous->membership;
            } else {
                entry.membership.identity_ = identity_;
                entry.membership.activation_ = ++lastActivation;
            }

            for (std::size_t i = 0; i < MAX_DELIVERY_PROJECTIONS; ++i) {
                const auto bit = DeliveryProjectionMask{1} << i;

                if (!(mask & bit)) {
                    continue;
                }

                if (previous && previous->historyBound == bound && (previous->projectionMask & bit)) {
                    entry.projectionMemberships[i] = previous->projectionMemberships[i];
                } else {
                    entry.projectionMemberships[i].identity_ = identity_;
                    entry.projectionMemberships[i].activation_ = ++lastActivation;
                }
            }

            symbolOffset += key.symbol.size();
        });

        if (funding && candidateSize)
            funding->finishIndexes(std::span(candidate.entries_.get(), candidateSize), std::span(input, inputSize),
                                   size_ == 0, work);

        // Releasing old entry owners is also finite command work, reserved before publication.
        charge(work.keyVisits, size_);

        candidate.size_ = candidateSize;
        candidate.symbolUnits_ = candidateUnits;
        candidate.lastActivation_ = lastActivation;
        candidate.changed_ = true;

        return candidate;
    } catch (detail::RecordBlockError error) {
        if (pressure) {
            *pressure = error;
        }

        return std::unexpected(SubscriptionError::RESOURCE_LIMIT);
    } catch (const Rejected &rejection) {
        return std::unexpected(rejection.error);
    } catch (const std::bad_alloc &) {
        return std::unexpected(SubscriptionError::ALLOCATION_FAILURE);
    }
}

bool SubscriptionState::owns(const Candidate &candidate) const noexcept {
    return identity_ && candidate.identity_ == identity_ && candidate.baseRevision_ == revision_;
}

std::expected<SubscriptionChange, SubscriptionError> SubscriptionState::publish(Candidate &&candidate) noexcept {
    if (!owns(candidate)) {
        return std::unexpected(SubscriptionError::INVALID_STATE);
    }

    if (candidate.changed_) {
        entries_.swap(candidate.entries_);
        symbols_.swap(candidate.symbols_);

        if (identity_->funded) {
            const auto &funding = static_cast<const SubscriptionMembership::Identity::Funding &>(*identity_);
            std::swap(funding.staged, funding.published);
            std::swap(funding.stagedLookup, funding.currentLookup);
        }

        size_ = candidate.size_;
        symbolUnits_ = candidate.symbolUnits_;
        lastActivation_ = candidate.lastActivation_;
        ++revision_;
    }

    return SubscriptionChange{revision_, candidate.changed_};
}

std::expected<SubscriptionChange, SubscriptionError>
SubscriptionState::apply(Command command, std::span<const SubscriptionRequest> requests,
                         std::span<const SubscriptionKey> keys, SubscriptionWork &work) {
    auto candidate = prepare(command, requests, keys, work);

    if (!candidate) {
        return std::unexpected(candidate.error());
    }

    return publish(std::move(*candidate));
}

std::expected<SubscriptionChange, SubscriptionError>
SubscriptionState::add(std::span<const SubscriptionRequest> requests, SubscriptionWork &work) {
    return apply(Command::ADD, requests, {}, work);
}

std::expected<SubscriptionChange, SubscriptionError> SubscriptionState::remove(std::span<const SubscriptionKey> keys,
                                                                               SubscriptionWork &work) {
    return apply(Command::REMOVE, {}, keys, work);
}

std::expected<SubscriptionChange, SubscriptionError>
SubscriptionState::replace(std::span<const SubscriptionRequest> requests, SubscriptionWork &work) {
    return apply(Command::REPLACE, requests, {}, work);
}

std::expected<SubscriptionChange, SubscriptionError> SubscriptionState::clear(SubscriptionWork &work) {
    return apply(Command::CLEAR, {}, {}, work);
}

std::span<const SubscriptionEntry> SubscriptionState::entries() const noexcept {
    return {entries_.get(), size_};
}

bool SubscriptionState::isCurrentIn(std::span<const SubscriptionEntry> selected,
                                    const SubscriptionMembership &membership) const noexcept {
    if (!identity_ || membership.identity_ != identity_ || membership.activation_ == 0) {
        return false;
    }

    if (const auto *funding = identity_->asFunding()) {
        if (selected.empty())
            return false;

        const auto &lookup = selected.data() == entries_.get() ? funding->currentLookup : funding->stagedLookup;
        const auto live = std::span(lookup.activations.get(), lookup.activationCount);

        return std::ranges::binary_search(live, membership.activation_) ||
               (membership.alternateActivation_ && std::ranges::binary_search(live, membership.alternateActivation_));
    }

    for (const auto &entry : selected) {
        if (entry.membership.activation_ == membership.activation_ ||
            (membership.alternateActivation_ != 0 && entry.membership.activation_ == membership.alternateActivation_)) {
            return true;
        }

        for (const auto &projection : entry.projectionMemberships) {
            if (projection.activation_ == membership.activation_ ||
                (membership.alternateActivation_ != 0 && projection.activation_ == membership.alternateActivation_)) {
                return true;
            }
        }
    }

    return false;
}

bool SubscriptionState::isCurrent(const SubscriptionMembership &membership) const noexcept {
    return isCurrentIn(entries(), membership);
}

DeliveryProjectionMask SubscriptionState::currentProjectionMask(
    const CapturedDeliveryProjections<SubscriptionMembership> &captured) const noexcept {
    DeliveryProjectionMask result = 0;

    for (std::size_t i = 0; i < MAX_DELIVERY_PROJECTIONS; ++i) {
        const auto bit = DeliveryProjectionMask{1} << i;

        if ((captured.mask & bit) && isCurrent(captured.memberships[i])) {
            result |= bit;
        }
    }

    return result;
}

std::uint64_t SubscriptionState::revision() const noexcept {
    return revision_;
}

SubscriptionFamily SubscriptionState::family() const noexcept {
    return family_;
}

} // namespace org::ttldtor::qdcxx::core
