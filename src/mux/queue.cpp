// Copyright (c) 2026 ttldtor.
// SPDX-License-Identifier: BSL-1.0
#include "qd/mux/queue.hpp"
#include "../collectors/history_replace.hpp"
#include "../collectors/history_replay.hpp"
#include "../collectors/stream_replace.hpp"
#include "../collectors/stream_retention.hpp"
#include "../collectors/ticker_transaction.hpp"
#include "../core/delivery_statistics.hpp"
#include "../core/qualified_record_control.hpp"
#include "../core/subscription_state_access.hpp"
#include "../protocol/shared_record_access.hpp"
#include "interest_transaction.hpp"
#include "publisher_stream_batch.hpp"
#include "qd/protocol/incoming_subscription.hpp"
#include "queue_replace.hpp"
#include "queue_retained_owner.hpp"
#include "queue_schedule.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstring>
#include <limits>
#include <map>
#include <mutex>
#include <new>
#include <stdexcept>
#include <type_traits>
#include <utility>
#include <vector>

namespace org::ttldtor::qdcxx::mux {
namespace {
constexpr std::uint64_t INITIAL_QUEUE_EPOCH = 1; ///< Initial unbound local source generation.

/** Check a requested sum before allocation or counter publication.
 * @param a First nonnegative quantity.
 * @param b Second quantity.
 * @return Exact representable sum or throw a typed local configuration error.
 */
std::size_t sum(std::size_t a, std::size_t b) {
    if (b > std::numeric_limits<std::size_t>::max() - a) {
        throw QueueError::INVALID_CONFIGURATION;
    }

    return a + b;
}

/** Check requested multiplication.
 * @param a First quantity.
 * @param b Second quantity.
 * @return Product or typed configuration failure.
 */
std::size_t product(std::size_t a, std::size_t b) {
    if (a && b > std::numeric_limits<std::size_t>::max() / a) {
        throw QueueError::INVALID_CONFIGURATION;
    }

    return a * b;
}

/** Reject a named contradictory resource setting before publishing any owner.
 * @param accepted Whether the explicitly selected profile supports the supplied setting.
 * @param setting Detached configuration checkpoint.
 */
void requirePolicySetting(bool accepted, QueueResourceSetting setting) {
    if (!accepted)
        throw QueueFailure{QueueError::RESOURCE_POLICY_CONFLICT, {}, setting};
}

/** Debit one independent work axis.
 * @param credit Remaining caller credits.
 * @param amount Conservative requested work.
 */
void debit(std::size_t &credit, std::size_t amount) {
    if (credit < amount) {
        throw QueueError::WORK_LIMIT;
    }

    credit -= amount;
}

/** Preflight all local axes before a bounded action.
 * @param w Remaining owner turn.
 * @param visits Metadata visits.
 * @param fields Field visits.
 * @param text Exact UTF16 examination/copy allowance.
 * @param bytes Backing/rewrite/disposal allowance.
 */
void spend(QueueWork &w, std::size_t visits = 0, std::size_t fields = 0, std::size_t text = 0, std::size_t bytes = 0) {
    debit(w.visits, visits);
    debit(w.fields, fields);
    debit(w.textUnits, text);
    debit(w.bytes, bytes);
}

/** Preserve a typed source failure.
 * @param error Actual component error.
 * @return WORK yield or local source failure with the exact nested category.
 */
template <class Error> QueueFailure sourceFailure(Error error) {
    return {error == Error::WORK_LIMIT ? QueueError::WORK_LIMIT : QueueError::SOURCE_FAILURE, QueueSourceError{error}};
}

/** Increment diagnostics without wrapping resource counters.
 * @param value Diagnostic target.
 * @param amount Increment.
 * @param saturated Saturation evidence.
 */
void count(std::size_t &value, std::size_t amount, bool &saturated) noexcept {
    if (amount > std::numeric_limits<std::size_t>::max() - value) {
        value = std::numeric_limits<std::size_t>::max();
        saturated = true;
    } else {
        value += amount;
    }
}

/** Atomically reserve an independently bounded quantity.
 * @param value Current charge.
 * @param amount New charge.
 * @param maximum Immutable maximum.
 * @return Whether the complete charge was reserved.
 */
bool reserve(std::atomic<std::size_t> &value, std::size_t amount, std::size_t maximum) noexcept {
    auto current = value.load(std::memory_order_relaxed);

    for (;;) {
        if (current > maximum || amount > maximum - current) {
            return false;
        }

        if (value.compare_exchange_weak(current, current + amount, std::memory_order_acq_rel)) {
            return true;
        }
    }
}
} // namespace

namespace detail {
/** Shared allocation shape, measured through the actual rebound allocator. */
enum class ControlKind : std::size_t {
    ORIGIN,         ///< Opaque origin control/object request.
    PORT,           ///< Finite producer port control/object request.
    COMPLETION,     ///< Pure result control/object request.
    RECORD,         ///< Immutable record control/object request.
    BATCH,          ///< Immutable composite control/object request.
    SLAB,           ///< Shared STREAM allocation backing, without a logical record owner.
    SHARED_RECORD,  ///< Pure shared local payload accounting owner.
    CLIENT_PAYLOAD, ///< One per-client batch retention scope.
    STREAM_RUN,     ///< One homogeneous private STREAM range backing.
    COUNT,          ///< Finite numeric layout array extent.
};
/** Exact allocation resource domain, never an execution-owner pointer. */
enum class AllocationTag {
    OWNER,               ///< Queue owner fixed metadata/object/array request.
    CLIENT,              ///< Generation fixed metadata/object/array request.
    ORIGIN,              ///< Opaque origin shared request.
    PORT,                ///< Producer port shared request.
    COMPLETION,          ///< Detached completion shared request.
    RECORD,              ///< One record owner plus its control/object bytes.
    ARENA,               ///< Record arena bytes without a second owner count.
    BATCH,               ///< One composite owner plus its control/object bytes.
    BATCH_ARRAY,         ///< Composite root/view bytes without a second owner count.
    SLAB,                ///< Shared STREAM backing control bytes without a logical record owner.
    SHARED_RECORD,       ///< Unique shared payload bytes in the aggregate record domain.
    SHARED_RECORD_ARRAY, ///< Pure aggregate batch cache backing.
    CLIENT_PAYLOAD,      ///< Per-client batch scope control bytes without a record count.
    STREAM_RUN,          ///< Private range metadata without a logical record count.
};

/** Fixed numeric request transport; no backing/object construction has occurred. */
struct Measurement {
    std::size_t bytes; ///< Exact rebound count times element size.
};

struct SharedQueuePayload;
struct PayloadIndex;

struct DeletePayloadIndex {
    void operator()(PayloadIndex *value) const noexcept;
};

/** Detached aggregate ledger and optional immutable binding; no callbacks or native/session owners. */
struct ContextLedger {
    std::size_t provenanceBytes = 0; ///< Reused source identity in the physical queue quota.
    NativeQueueLane::Context
        provenance; ///< Declared first so every local allocation lease releases before the scalar identity.
    std::shared_ptr<core::detail::RecordByteState> lane; ///< Pure queue backing shared across old and new endpoints.
    core::detail::RecordByteReservation bootstrap;       ///< Remaining prepaid constructor geometry, owner turn only.
    core::detail::RecordByteReservation *openingOwner = nullptr; ///< Stack escrow for native client-directory growth.
    bool building = false; ///< Initial fixed requests must match their single prepaid aggregate.

    /** Consume initial escrow or charge a real subsequent owner array before allocation. */
    void admitOwner(std::size_t bytes) {
        if (!lane) {
            return;
        }

        if (building) {
            if (!bootstrap.transferToAllocator(bytes)) {
                throw QueueError::INVALID_CONFIGURATION;
            }

            return;
        }

        if (openingOwner) {
            if (!openingOwner->transferToAllocator(bytes)) {
                throw QueueError::INVALID_CONFIGURATION;
            }

            return;
        }

        const auto old = ownerFloor();

        if (old > lane->capacity || bytes > lane->capacity - old) {
            throw core::detail::RecordBlockError::CAPACITY_EXCEEDED;
        }

        lane->reserve(bytes);
    }

    std::size_t ownerFloor() const noexcept {
        return fixed.load(std::memory_order_relaxed) + provenanceBytes;
    }

    std::shared_ptr<const void>
        publicationBinding;                  ///< Exact fixed metadata, held through final detached allocation lease.
    std::size_t publicationBindingBytes = 0; ///< Once-held fixed/reservedBytes charge, separate from payload windows.
    std::atomic<std::size_t> references{1};  ///< Intrusive pure metadata leases.
    QueueLimits limits{};                    ///< Immutable aggregate maxima.
    std::size_t fixedCapacity = 0;           ///< Complete preflighted owner request sum.
    std::atomic<std::size_t> permanentOwnerBytes{0}; ///< Published base/provenance/directory floor, excluding scratch.
    std::atomic<unsigned> stop{0};                   ///< Reserved aggregate admission cutoff.
    std::atomic<std::size_t> fixed{sizeof(ContextLedger)}; ///< Actual requested owner blocks, including this object.
    std::atomic<std::size_t> reservedBytes{sizeof(ContextLedger)}; ///< Owner blocks plus complete generation maxima.
    std::atomic<std::size_t> generations{0};         ///< Active or caller-retained retired generation reservations.
    std::atomic<std::size_t> reservedItems{0};       ///< Sum of immutable per-generation record slot maxima.
    std::atomic<std::size_t> reservedRecordBytes{0}; ///< Sum of immutable per-generation record byte maxima.
    std::atomic<std::size_t> reservedBatchOwners{0}; ///< Sum of immutable per-generation composite owner maxima.
    std::atomic<std::size_t> reservedBatchBytes{0};  ///< Sum of immutable per-generation composite byte maxima.
    std::atomic<std::size_t> reservedCommands{0};    ///< Finite port capacities.
    std::atomic<std::size_t> reservedResults{0};     ///< Finite port capacities.
    std::atomic<std::size_t> reservedControls{0};    ///< Finite port capacities.
    std::atomic<std::size_t> records{0};             ///< Actual requested live blocks.
    std::atomic<std::size_t> recordBytes{0};         ///< Complete charged immutable record object/arena bytes.
    std::atomic<std::size_t> batches{0};             ///< Actual requested live blocks.
    std::atomic<std::size_t> batchBytes{0};  ///< Complete charged composite object/reference/view capacity bytes.
    std::atomic<std::size_t> clientFixed{0}; ///< Actual requested live blocks.
    std::array<std::size_t, static_cast<std::size_t>(ControlKind::COUNT)>
        controlBytes{};                      ///< Qualified actual request shapes.
    std::optional<ControlKind> constructing; ///< Owner-serialized numeric single-request permit; no operation object.
    bool requestUsed = false;                ///< Reject a second request before its allocation.
    // Declared last: its raw allocator uses the still-live counters during final member destruction.
    std::unique_ptr<PayloadIndex, DeletePayloadIndex> payloadIndex;
};

/** Retain a finite internal ledger reference without wrapping.
 * @param value Existing positive reference count.
 */
void retainLedger(std::atomic<std::size_t> &value) noexcept {
    auto n = value.load();

    for (;;) {
        if (!n || n == std::numeric_limits<std::size_t>::max())
            std::terminate();

        if (value.compare_exchange_weak(n, n + 1))
            return;
    }
}

/** Pure counter lease, safe to destroy on a producer thread. */
class ContextLease {
    ContextLedger *value_ = nullptr; ///< Counter metadata only.
    public:
    /** Construct an empty lease. */
    ContextLease() noexcept = default;

    /** Adopt one newly allocated ledger reference.
     * @param value New ledger, initially referenced once.
     * @return Owning lease without allocation.
     */
    static ContextLease adopt(ContextLedger *value) noexcept {
        ContextLease r;
        r.value_ = value;

        return r;
    }

    /** Copy an independent metadata reference.
     * @param other Existing protected wrapper.
     */
    ContextLease(const ContextLease &other) noexcept : value_(other.value_) {
        if (value_)
            retainLedger(value_->references);
    }

    /** Transfer a metadata reference.
     * @param other Source made empty.
     */
    ContextLease(ContextLease &&other) noexcept : value_(std::exchange(other.value_, nullptr)) {
    }

    /** Replace one metadata reference.
     * @param other Existing wrapper.
     * @return This lease.
     */
    ContextLease &operator=(const ContextLease &other) noexcept {
        ContextLease copy(other);
        std::swap(value_, copy.value_);

        return *this;
    }

    /** Transfer one metadata reference.
     * @param other Source made empty unless self-assigned.
     * @return This lease.
     */
    ContextLease &operator=(ContextLease &&other) noexcept {
        if (this != &other) {
            ContextLease moved(std::move(other));
            std::swap(value_, moved.value_);
        }

        return *this;
    }

    /** Free scalar metadata only after its last allocation-holding lease releases. */
    ~ContextLease() {
        if (value_ && value_->references.fetch_sub(1) == 1) {
            const auto lane = value_->lane;
            delete value_;

            if (lane) {
                lane->used.fetch_sub(sizeof(ContextLedger), std::memory_order_relaxed);
            }
        }
    }

    /** Inspect detached metadata.
     * @return Existing ledger, or null.
     */
    ContextLedger *operator->() const noexcept {
        return value_;
    }

    /** Inspect the nonempty ledger.
     * @return Existing ledger reference.
     */
    ContextLedger &operator*() const noexcept {
        return *value_;
    }

    /** Test lease validity.
     * @return Whether a ledger is retained.
     */
    explicit operator bool() const noexcept {
        return value_ != nullptr;
    }

    /** Compare exact detached scope.
     * @param other Another lease.
     * @return Same backing, including two empty leases.
     */
    bool operator==(const ContextLease &other) const noexcept {
        return value_ == other.value_;
    }
};

/** One generation's pure limits/reservations, independent of callable and producer ports. */
struct ClientBudget {
    std::atomic<std::size_t> references{1}; ///< Intrusive allocation-holding leases.
    ContextLease context;                   ///< Aggregate counter lifetime only.
    ClientLimits limits{};                  ///< Immutable generation maxima.
    std::size_t fixedReservation = 0;       ///< Complete fixed/maximum reservation.
    std::size_t reservation = 0;            ///< Complete fixed/maximum reservation.
    core::detail::RecordByteReservation
        queueGrant;                     ///< Native registration's slice from the lane, through final release.
    NativeConsumerBytes::Owner logical; ///< The one detached MIXED registration, across all participating lanes.
    std::shared_ptr<core::detail::RecordByteState>
        sliceLane; ///< The physical lane for this registration's allocation requests.
    std::size_t logicalFixed =
        0; ///< Sum of this registration's irreducible fixed requests over its participating lanes.
    NativeOpenSlice *opening = nullptr;  ///< Borrowed only during serialized construction, before the port can escape.
    std::size_t fixedControlBytes = 0;   ///< Fixed client/port/context/command/result requests, excluding data arrays.
    std::atomic<std::size_t> results{0}; ///< Native detached completions, including results kept by retired callers.
    std::size_t dataMetadataBytes = 0;   ///< Actual complete data-slot array backing.
    std::size_t recordCountMaximum = 0;  ///< Legacy owner quota or a byte-derived representation/overflow bound.
    std::atomic<std::size_t> fixedLive{sizeof(ClientBudget)}; ///< Actual requested fixed blocks, including this object.
    std::atomic<std::size_t> records{0};                      ///< Actual independent live scopes.
    std::atomic<std::size_t> recordBytes{0};                  ///< Complete charged immutable record object/arena bytes.
    std::atomic<std::size_t> batches{0};                      ///< Actual independent live scopes.
    std::atomic<std::size_t> batchBytes{0}; ///< Complete charged composite object/reference/view capacity bytes.
    bool charged = false;                   ///< Full public generation was activated.
};

/** Check the complete simultaneous request against permanent floors, independently of releasable occupancy.
 * @param budget Exact active registration and its persistent lane/consumer accounts.
 * @param dynamic Complete metadata overlap beyond the registration's fixed controls.
 * @param ownerBytes Additional owner scratch concurrently allocated in the physical lane only.
 */
void requireMetadataCapacity(const ClientBudget &budget, std::size_t dynamic, std::size_t ownerBytes = 0) {
    if (sum(budget.fixedControlBytes, dynamic) > budget.fixedReservation) {
        throw QueueError::RESOURCE_LIMIT;
    }

    if (!budget.logical) {
        if (ownerBytes && sum(budget.context->permanentOwnerBytes.load(std::memory_order_acquire),
                              sum(budget.queueGrant.size(), ownerBytes)) > budget.context->lane->capacity) {
            throw QueueError::RESOURCE_LIMIT;
        }

        return;
    }

    if (sum(budget.logicalFixed, dynamic) > budget.logical->metadata.capacity) {
        throw QueueError::RESOURCE_LIMIT;
    }

    auto floor = sum(budget.context->permanentOwnerBytes.load(std::memory_order_acquire),
                     sum(budget.fixedControlBytes, sum(dynamic, ownerBytes)));

    if (budget.logical->controlLane == budget.sliceLane.get()) {
        floor = sum(floor, *core::detail::qualifiedRecordControlBytes<NativeConsumerBytes>());
    }

    if (floor > budget.sliceLane->capacity) {
        throw QueueError::RESOURCE_LIMIT;
    }
}

/** Free a pure generation after all its actual blocks were deallocated.
 * @param value Detached generation, or null.
 */
void releaseBudget(ClientBudget *value) noexcept {
    if (!value || value->references.fetch_sub(1) != 1)
        return;

    auto context = value->context;
    const auto limits = value->limits;
    const auto reservation = value->reservation;
    const bool charged = value->charged;
    const auto logical = value->logical;
    const auto sliceLane = value->sliceLane;
    auto queueGrant = std::move(value->queueGrant);
    delete value;

    if (logical) {
        logical->metadata.used.fetch_sub(sizeof(ClientBudget), std::memory_order_relaxed);
        sliceLane->used.fetch_sub(sizeof(ClientBudget), std::memory_order_relaxed);
    }

    context->clientFixed.fetch_sub(sizeof(ClientBudget));

    if (!charged)
        return;

    context->generations.fetch_sub(1);
    context->reservedBytes.fetch_sub(reservation);

    if (logical) {
        context->reservedControls.fetch_sub(2);

        return;
    }

    context->reservedItems.fetch_sub(limits.dataItems);
    context->reservedRecordBytes.fetch_sub(limits.recordBytes);
    context->reservedBatchOwners.fetch_sub(limits.batchOwners);
    context->reservedBatchBytes.fetch_sub(limits.batchBytes);
    context->reservedCommands.fetch_sub(limits.commandSlots);
    context->reservedResults.fetch_sub(limits.resultSlots);
    context->reservedControls.fetch_sub(2);
}

/** Intrusive pure generation lease; never retains a source/callback/owner. */
class BudgetLease {
    ClientBudget *value_ = nullptr; ///< Scalar accounting only.
    public:
    /** Construct an empty lease. */
    BudgetLease() noexcept = default;

    /** Adopt one newly allocated generation reference.
     * @param value New ledger with one initial reference.
     * @return Owning pure lease.
     */
    static BudgetLease adopt(ClientBudget *value) noexcept {
        BudgetLease r;
        r.value_ = value;

        return r;
    }

    /** Retain one independent generation lease.
     * @param other Existing protected wrapper.
     */
    BudgetLease(const BudgetLease &other) noexcept : value_(other.value_) {
        if (value_)
            retainLedger(value_->references);
    }

    /** Transfer one lease.
     * @param other Source made empty.
     */
    BudgetLease(BudgetLease &&other) noexcept : value_(std::exchange(other.value_, nullptr)) {
    }

    /** Replace a lease.
     * @param other Existing protected wrapper.
     * @return This lease.
     */
    BudgetLease &operator=(const BudgetLease &other) noexcept {
        BudgetLease copy(other);
        std::swap(value_, copy.value_);

        return *this;
    }

    /** Transfer a lease.
     * @param other Source made empty unless self-assigned.
     * @return This lease.
     */
    BudgetLease &operator=(BudgetLease &&other) noexcept {
        if (this != &other) {
            BudgetLease moved(std::move(other));
            std::swap(value_, moved.value_);
        }

        return *this;
    }

    /** Release only pure bounded metadata. */
    ~BudgetLease() {
        releaseBudget(value_);
    }

    /** Inspect pure generation counters.
     * @return Ledger, or null.
     */
    ClientBudget *operator->() const noexcept {
        return value_;
    }

    /** Inspect a nonempty generation.
     * @return Ledger reference.
     */
    ClientBudget &operator*() const noexcept {
        return *value_;
    }

    /** Test lease validity.
     * @return Whether a generation is retained.
     */
    explicit operator bool() const noexcept {
        return value_ != nullptr;
    }

    /** Compare exact generation storage.
     * @param other Another lease.
     * @return Same scalar ledger.
     */
    bool operator==(const BudgetLease &other) const noexcept {
        return value_ == other.value_;
    }
};

/** Prepaid immutable-record backing; allocation is serialized, release may occur on another thread. */
struct RecordSlab {
    BudgetLease budget;          ///< Pure counters retained through the actual backing release.
    std::byte *memory = nullptr; ///< One bounded backing allocation.
    std::size_t capacity = 0;    ///< Complete charged backing, including alignment gaps.
    std::size_t used = 0;        ///< Owner-thread-only allocation cursor.
    bool callbackPriced = false; ///< Owner-thread scratch; detached release never reads it.

    RecordSlab(BudgetLease source, std::size_t bytes);
    ~RecordSlab();

    /** Reserve a suballocation without publishing partially constructed records. */
    void *allocate(std::size_t bytes, std::size_t alignment) {
        if (alignment > alignof(std::max_align_t))
            throw QueueError::RESOURCE_LIMIT;

        constexpr auto ALIGNMENT = alignof(std::max_align_t);
        const auto offset = sum(used, ALIGNMENT - 1) & ~(ALIGNMENT - 1);

        if (offset > capacity || bytes > capacity - offset)
            throw QueueError::RESOURCE_LIMIT;

        used = offset + bytes;

        return memory + offset;
    }
};

/** Immutable allocator provenance, containing only pure metadata and optional prepaid backing. */
struct AllocationScope {
    ContextLease owner;                       ///< Used for owner-only fixed blocks.
    BudgetLease client;                       ///< Used for generation/data blocks.
    AllocationTag tag = AllocationTag::OWNER; ///< Exact requested-block domain.
    std::shared_ptr<RecordSlab> slab;         ///< Optional backing; never a source, callback, or execution owner.

    /** Inspect the retained aggregate counter domain.
     * @return Existing pure context.
     */
    ContextLease context() const noexcept {
        return client ? client->context : owner;
    }
};

/** Translate one control request kind.
 * @param tag Exact allocation tag.
 * @return Shared owner kind, or empty for arrays/unique objects.
 */
std::optional<ControlKind> controlKind(AllocationTag tag) noexcept {
    switch (tag) {
    case AllocationTag::ORIGIN:
        return ControlKind::ORIGIN;
    case AllocationTag::PORT:
        return ControlKind::PORT;
    case AllocationTag::COMPLETION:
        return ControlKind::COMPLETION;
    case AllocationTag::RECORD:
        return ControlKind::RECORD;
    case AllocationTag::BATCH:
        return ControlKind::BATCH;
    case AllocationTag::SLAB:
        return ControlKind::SLAB;
    case AllocationTag::SHARED_RECORD:
        return ControlKind::SHARED_RECORD;
    case AllocationTag::CLIENT_PAYLOAD:
        return ControlKind::CLIENT_PAYLOAD;
    case AllocationTag::STREAM_RUN:
        return ControlKind::STREAM_RUN;
    default:
        return {};
    }
}

/** The pure logical metric reached by this client allocation. Returned storage stays alive through the budget lease. */
core::detail::RecordByteState &logicalMetric(NativeConsumerBytes &owner, AllocationTag tag) noexcept {
    switch (tag) {
    case AllocationTag::CLIENT:
    case AllocationTag::PORT:
    case AllocationTag::COMPLETION:
        return owner.metadata;
    case AllocationTag::RECORD:
    case AllocationTag::ARENA:
    case AllocationTag::SLAB:
    case AllocationTag::CLIENT_PAYLOAD:
    case AllocationTag::STREAM_RUN:
        return owner.records;
    default:
        return owner.batches;
    }
}

/** Admit/release actual standard allocation requests without private ABI-size guesses.
 * @tparam T Actual rebound allocation element selected by the standard library.
 */
template <class T> struct QueueAllocator {
    using value_type = T;                                          ///< Standard allocator element type.
    using propagate_on_container_move_assignment = std::true_type; ///< Preserve exact block ownership during moves.
    AllocationScope scope;                                         ///< Pure counter leases only.
    bool measuring = false;                                        ///< Construction-only no-backing request discovery.
    /** Construct an empty allocator for inactive containers. */
    QueueAllocator() noexcept = default;

    /** Bind exact allocation provenance.
     * @param source Pure scoped counters.
     */
    explicit QueueAllocator(AllocationScope source) noexcept : scope(std::move(source)) {
    }

    /** Preserve exact scope across standard allocator rebinding.
     * @tparam U Original allocation element.
     * @param other Standard allocator copy.
     */
    template <class U>
    QueueAllocator(const QueueAllocator<U> &other) noexcept : scope(other.scope), measuring(other.measuring) {
    }

    /** Allocate exact requested element backing after hard admission.
     * @param count Actual requested element count.
     * @return Owned aligned storage, or typed refusal/bad_alloc without publishing an object.
     */
    T *allocate(std::size_t count) {
        const auto bytes = product(count, sizeof(T));

        if (measuring)
            throw Measurement{bytes};

        auto context = scope.context();

        if (!context)
            throw QueueError::INVALID_CONFIGURATION;

        if (const auto kind = controlKind(scope.tag)) {
            if (bytes != context->controlBytes[static_cast<std::size_t>(*kind)] ||
                (!context->lane && (context->constructing != kind || context->requestUsed))) {
                throw QueueError::INVALID_CONFIGURATION;
            }

            if (!context->lane) {
                context->requestUsed = true;
            }
        }

        auto *budget = scope.client ? &*scope.client : nullptr;
        bool ownerCount = false;

        if (scope.slab) {
            if (!budget || scope.slab->budget != scope.client ||
                (scope.tag != AllocationTag::RECORD && scope.tag != AllocationTag::ARENA))
                throw QueueError::INVALID_CONFIGURATION;

            ownerCount = scope.tag == AllocationTag::RECORD;

            if (ownerCount && !reserve(budget->records, 1, budget->recordCountMaximum))
                throw QueueError::RESOURCE_LIMIT;

            try {
                auto *memory = static_cast<T *>(scope.slab->allocate(bytes, alignof(T)));

                if (ownerCount)
                    context->records.fetch_add(1);

                return memory;
            } catch (...) {
                if (ownerCount)
                    budget->records.fetch_sub(1);

                throw;
            }
        }

        NativeBytePair clientBacking;

        if (budget && budget->logical) {
            auto &metric = logicalMetric(*budget->logical, scope.tag);

            if (!budget->opening && &metric == &budget->logical->metadata &&
                bytes > metric.capacity - budget->logicalFixed) {
                throw core::detail::RecordBlockError::CAPACITY_EXCEEDED;
            }

            clientBacking = budget->opening
                                ? budget->opening->backing.split(bytes)
                                : NativeBytePair::reserve(budget->logical, metric, budget->sliceLane, bytes);
        }

        if (scope.tag == AllocationTag::SHARED_RECORD || scope.tag == AllocationTag::SHARED_RECORD_ARRAY) {
            if (!reserve(context->recordBytes, bytes, context->limits.recordBytes))
                throw QueueError::RESOURCE_LIMIT;
        } else if (scope.tag == AllocationTag::OWNER || scope.tag == AllocationTag::ORIGIN) {
            if (context->lane) {
                context->admitOwner(bytes);
                context->reservedBytes.fetch_add(bytes);
            } else {
                if (sum(context->fixed.load(), bytes) > context->fixedCapacity)
                    throw QueueError::RESOURCE_LIMIT;

                if (!reserve(context->reservedBytes, bytes, context->limits.residentBytes))
                    throw QueueError::RESOURCE_LIMIT;
            }

            context->fixed.fetch_add(bytes);
        } else if (scope.tag == AllocationTag::CLIENT || scope.tag == AllocationTag::PORT ||
                   scope.tag == AllocationTag::COMPLETION) {
            if (!reserve(budget->fixedLive, bytes, budget->fixedReservation)) {
                if (context->lane) {
                    throw core::detail::RecordBlockError::WOULD_BLOCK;
                }

                throw QueueError::RESOURCE_LIMIT;
            }

            context->clientFixed.fetch_add(bytes);
        } else {
            const bool record = scope.tag == AllocationTag::RECORD || scope.tag == AllocationTag::ARENA ||
                                scope.tag == AllocationTag::SLAB || scope.tag == AllocationTag::CLIENT_PAYLOAD ||
                                scope.tag == AllocationTag::STREAM_RUN;
            ownerCount = scope.tag == AllocationTag::RECORD || scope.tag == AllocationTag::BATCH;
            auto &owners = record ? budget->records : budget->batches;
            auto &charge = record ? budget->recordBytes : budget->batchBytes;
            const auto maximum = record ? budget->limits.recordBytes : budget->limits.batchBytes;
            const auto countMaximum = record ? budget->recordCountMaximum : budget->limits.batchOwners;

            if (ownerCount && !reserve(owners, 1, countMaximum))
                throw QueueError::RESOURCE_LIMIT;

            if (!reserve(charge, bytes, maximum)) {
                if (ownerCount)
                    owners.fetch_sub(1);

                throw QueueError::RESOURCE_LIMIT;
            }

            if (record) {
                if (!reserve(context->recordBytes, bytes, context->limits.recordBytes)) {
                    charge.fetch_sub(bytes);

                    if (ownerCount)
                        owners.fetch_sub(1);

                    throw QueueError::RESOURCE_LIMIT;
                }
            } else {
                context->batchBytes.fetch_add(bytes);
            }

            if (ownerCount)
                (record ? context->records : context->batches).fetch_add(1);
        }

        try {
            T *result;

            if constexpr (alignof(T) > __STDCPP_DEFAULT_NEW_ALIGNMENT__) {
                result = static_cast<T *>(::operator new(bytes, std::align_val_t{alignof(T)}));
            } else {
                result = static_cast<T *>(::operator new(bytes));
            }

            clientBacking.handToAllocator();

            return result;
        } catch (...) {
            uncharge(scope, bytes, ownerCount);
            throw;
        }
    }

    /** Release backing before publishing reusable capacity.
     * @param pointer Original actual allocation.
     * @param count Original element request.
     */
    void deallocate(T *pointer, std::size_t count) noexcept {
        auto retained = scope;
        const auto bytes = count * sizeof(T);

        if (retained.slab) {
            if (retained.tag == AllocationTag::RECORD) {
                retained.client->records.fetch_sub(1);
                retained.context()->records.fetch_sub(1);
            }

            return;
        }

        if constexpr (alignof(T) > __STDCPP_DEFAULT_NEW_ALIGNMENT__)
            ::operator delete(pointer, std::align_val_t{alignof(T)});
        else
            ::operator delete(pointer);

        if (retained.client && retained.client->logical) {
            logicalMetric(*retained.client->logical, retained.tag).used.fetch_sub(bytes, std::memory_order_relaxed);
            retained.client->sliceLane->used.fetch_sub(bytes, std::memory_order_relaxed);
        }

        uncharge(retained, bytes, retained.tag == AllocationTag::RECORD || retained.tag == AllocationTag::BATCH);
    }

    /** Compare interchangeable allocation provenance.
     * @tparam U Other standard element.
     * @param other Allocator to compare.
     * @return Same exact scope and tag.
     */
    template <class U> bool operator==(const QueueAllocator<U> &other) const noexcept {
        return scope.tag == other.scope.tag && scope.owner == other.scope.owner && scope.client == other.scope.client &&
               scope.slab == other.scope.slab && measuring == other.measuring;
    }

    private:
    /** Release exact already-admitted block counters after actual deletion or a failed request.
     * @param retained Pure scope retained through underlying storage disposal.
     * @param bytes Exact original allocation request.
     * @param ownerCount Whether this request owns one logical record/batch.
     */
    static void uncharge(const AllocationScope &retained, std::size_t bytes, bool ownerCount) noexcept {
        auto context = retained.context();
        auto *budget = retained.client ? &*retained.client : nullptr;

        if (retained.tag == AllocationTag::SHARED_RECORD || retained.tag == AllocationTag::SHARED_RECORD_ARRAY) {
            context->recordBytes.fetch_sub(bytes);
        } else if (retained.tag == AllocationTag::OWNER || retained.tag == AllocationTag::ORIGIN) {
            context->fixed.fetch_sub(bytes);
            context->reservedBytes.fetch_sub(bytes);

            if (context->lane) {
                context->lane->used.fetch_sub(bytes, std::memory_order_relaxed);
            }
        } else if (retained.tag == AllocationTag::CLIENT || retained.tag == AllocationTag::PORT ||
                   retained.tag == AllocationTag::COMPLETION) {
            budget->fixedLive.fetch_sub(bytes);
            context->clientFixed.fetch_sub(bytes);
        } else {
            const bool record = retained.tag == AllocationTag::RECORD || retained.tag == AllocationTag::ARENA ||
                                retained.tag == AllocationTag::SLAB || retained.tag == AllocationTag::CLIENT_PAYLOAD ||
                                retained.tag == AllocationTag::STREAM_RUN;
            (record ? budget->recordBytes : budget->batchBytes).fetch_sub(bytes);
            (record ? context->recordBytes : context->batchBytes).fetch_sub(bytes);

            if (ownerCount) {
                (record ? budget->records : budget->batches).fetch_sub(1);
                (record ? context->records : context->batches).fetch_sub(1);
            }
        }
    }
};
/** Accounted standard contiguous storage.
 * @tparam T Exact element type.
 */
template <class T> using Vector = std::vector<T, QueueAllocator<T>>;

/** Pure fixed owner allocation scope.
 * @param context Existing scalar ledger.
 * @param tag Exact fixed/control tag.
 * @return Allocation provenance without owner/source pointers.
 */
AllocationScope ownerScope(ContextLease context, AllocationTag tag = AllocationTag::OWNER) noexcept {
    return {std::move(context), {}, tag};
}

/** Pure generation/data allocation scope.
 * @param budget Existing scalar generation ledger.
 * @param tag Exact request domain.
 * @return Allocation provenance without callback/protocol pointers.
 */
AllocationScope clientScope(BudgetLease budget, AllocationTag tag = AllocationTag::CLIENT,
                            std::shared_ptr<RecordSlab> slab = {}) noexcept {
    return {{}, std::move(budget), tag, std::move(slab)};
}

RecordSlab::RecordSlab(BudgetLease source, std::size_t bytes) : budget(std::move(source)), capacity(bytes) {
    memory = QueueAllocator<std::byte>{clientScope(budget, AllocationTag::ARENA)}.allocate(capacity);
}

RecordSlab::~RecordSlab() {
    QueueAllocator<std::byte>{clientScope(budget, AllocationTag::ARENA)}.deallocate(memory, capacity);
}

/** Construct one shared allocation with a qualified single actual request.
 * @tparam T Complete shared object.
 * @tparam Args Exact constructor argument types.
 * @param scope Pure request scope.
 * @param args Object constructor inputs.
 * @return Complete shared object, or typed refusal before publication.
 */
template <class T, class... Args> std::shared_ptr<T> shared(AllocationScope scope, Args &&...args) {
    auto context = scope.context();
    const auto kind = controlKind(scope.tag);

    if (!context || !kind)
        throw QueueError::INVALID_CONFIGURATION;

    if (context->lane) {
        // Producer and owner may construct distinct controls concurrently. Each exact native request is
        // checked by its own allocator against the immutable qualified type geometry.
        return std::allocate_shared<T>(QueueAllocator<T>{std::move(scope)}, std::forward<Args>(args)...);
    }

    if (context->constructing)
        throw QueueError::INVALID_CONFIGURATION;

    context->constructing = kind;
    context->requestUsed = false;

    /** Clear the construction-only numeric permit on success and every exception. */
    struct Permit {
        ContextLease context; ///< Pure counter lifetime only.

        ~Permit() {
            context->constructing.reset();
            context->requestUsed = false;
        }
    } permit{context};

    auto result = std::allocate_shared<T>(QueueAllocator<T>{std::move(scope)}, std::forward<Args>(args)...);

    if (!context->requestUsed)
        throw QueueError::INVALID_CONFIGURATION;

    return result;
}

/** Discover an actual request before allocation/object construction.
 * @tparam T Shared object type.
 * @tparam Args Actual constructor argument types, identical to the allocation path.
 * @param args Dummy pure inputs; no object constructor executes.
 * @return Actual rebound requested bytes, or unsupported configuration.
 */
template <class T, class... Args> std::size_t measureShared(Args &&...args) {
    QueueAllocator<T> allocator;
    allocator.measuring = true;
    try {
        auto value = std::allocate_shared<T>(allocator, std::forward<Args>(args)...);
        (void)value;
    } catch (const Measurement &m) {
        return m.bytes;
    }
    throw QueueError::INVALID_CONFIGURATION;
}

/** Free a complete typed unique object/array through the same exact allocator.
 * @tparam T Stored element type.
 */
template <class T> struct BlockDelete {
    AllocationScope scope; ///< Pure counters, never an execution owner.
    std::size_t count = 0; ///< Exact original requested elements.
    bool objects = false;  ///< Whether elements require destructor calls.

    /** Release elements and their actual backing before returning capacity.
     * @param pointer Original requested block.
     */
    void operator()(T *pointer) const noexcept {
        if (objects)
            for (std::size_t n = count; n; n--)
                std::destroy_at(pointer + n - 1);

        QueueAllocator<T>{scope}.deallocate(pointer, count);
    }
};
/** Accounted unique library object.
 * @tparam T Exact object type.
 */
template <class T> using Object = std::unique_ptr<T, BlockDelete<T>>;

/** Exact empty-map/value-node request discovery, before allocating the measured request. */
struct IndexMeasurement {
    std::size_t bytes;
    std::size_t alignment;
};

struct IndexRequest {
    std::size_t bytes = 0;
    std::size_t alignment = 0;
};

struct PayloadRegistration;

/** Only weak payload identity and an independently live registration member are indexed. */
struct PayloadIndexEntry {
    std::weak_ptr<SharedQueuePayload> owner;
    PayloadRegistration *registration = nullptr;
};

/** Lock-scoped numeric credits; no caller pointer is stored in the index. */
struct IndexCredits {
    std::optional<std::size_t> visits;
};

struct PayloadIndexLess {
    IndexCredits *credits = nullptr;

    bool operator()(std::uintptr_t left, std::uintptr_t right) const {
        if (credits && credits->visits)
            debit(*credits->visits, 1);

        return left < right;
    }
};

/** A raw allocator is valid only under the explicit ledger guards of index construction/operations/disposal.
 * It must not retain its containing ledger through the map and create an allocator self-cycle.
 */
template <class T> struct PayloadIndexAllocator {
    using value_type = T;
    PayloadIndex *index = nullptr;
    bool staging = false;

    PayloadIndexAllocator() noexcept = default;

    PayloadIndexAllocator(PayloadIndex *source, bool stage) noexcept : index(source), staging(stage) {
    }

    template <class U>
    PayloadIndexAllocator(const PayloadIndexAllocator<U> &other) noexcept : index(other.index), staging(other.staging) {
    }

    T *allocate(std::size_t count);
    void deallocate(T *pointer, std::size_t count) noexcept;

    template <class U> bool operator==(const PayloadIndexAllocator<U> &other) const noexcept {
        return index == other.index;
    }
};

using PayloadIndexMap = std::map<std::uintptr_t, PayloadIndexEntry, PayloadIndexLess,
                                 PayloadIndexAllocator<std::pair<const std::uintptr_t, PayloadIndexEntry>>>;

/** This member remains alive throughout SharedQueuePayload's destructor body; unlink precedes its destruction. */
struct PayloadRegistration {
    PayloadIndexMap::iterator position;
    bool linked = false;

    ~PayloadRegistration() noexcept {
        if (linked)
            std::terminate();
    }
};

struct IndexWork {
    IndexCredits &credits;
    std::size_t &caller;

    IndexWork(IndexCredits &target, std::size_t &remaining) : credits(target), caller(remaining) {
        if (credits.visits)
            throw QueueError::REENTRANT;

        credits.visits = caller;
    }

    ~IndexWork() {
        caller = *credits.visits;
        credits.visits.reset();
    }
};

/** Authoritative pure per-ledger discovery; the batch's global weak slot is only an optional fast hint. */
struct PayloadIndex {
    ContextLedger *context;
    IndexRequest headRequest;
    IndexRequest nodeRequest;
    std::array<void *, 2> heads{}; ///< One qualified constructor request for each map.
    bool constructing = true;
    bool measuringNode = false;
    bool preparingNode = false;
    bool nodeRequestUsed = false;
    IndexCredits ownerCredits;
    IndexCredits stagingCredits;
    std::mutex mutex;
    PayloadIndexMap owners;
    PayloadIndexMap staging;

    PayloadIndex(ContextLedger *source, IndexRequest head)
        : context(source), headRequest(head),
          owners(PayloadIndexLess{&ownerCredits}, PayloadIndexMap::allocator_type{this, false}),
          staging(PayloadIndexLess{&stagingCredits}, PayloadIndexMap::allocator_type{this, true}) {
        constructing = false;

        if (headRequest.bytes && (!heads[0] || !heads[1]))
            throw QueueError::INVALID_CONFIGURATION;
    }

    ~PayloadIndex() {
        if (!owners.empty() || !staging.empty())
            std::terminate();
    }

    static IndexRequest emptyRequest() {
        static const auto shape = [] {
            try {
                PayloadIndexMap empty(PayloadIndexLess{}, PayloadIndexMap::allocator_type{});

                return IndexRequest{};
            } catch (IndexMeasurement value) {
                return IndexRequest{value.bytes, value.alignment};
            }
        }();

        return shape;
    }

    std::shared_ptr<SharedQueuePayload> find(const ContextLease &guard, const void *batch, QueueWork &work);
    void insert(const ContextLease &guard, const std::shared_ptr<SharedQueuePayload> &owner, QueueWork &work);
    void remove(PayloadRegistration &registration) noexcept;
};

template <class T> T *PayloadIndexAllocator<T>::allocate(std::size_t count) {
    const auto bytes = product(count, sizeof(T));

    if (!index || index->measuringNode)
        throw IndexMeasurement{bytes, alignof(T)};

    auto &context = *index->context;
    const bool fixed = index->constructing;

    if (fixed) {
        if (index->heads[staging] || bytes != index->headRequest.bytes || alignof(T) != index->headRequest.alignment)
            throw QueueError::INVALID_CONFIGURATION;

        if (sum(context.fixed.load(), bytes) > context.fixedCapacity ||
            !reserve(context.reservedBytes, bytes, context.limits.residentBytes))
            throw QueueError::RESOURCE_LIMIT;

        context.fixed.fetch_add(bytes);
    } else {
        // Actual allocation is permitted only in the empty staging map, outside the index lock.
        if (!staging || !index->preparingNode || index->nodeRequestUsed || bytes != index->nodeRequest.bytes ||
            alignof(T) != index->nodeRequest.alignment)
            throw QueueError::INVALID_CONFIGURATION;

        index->nodeRequestUsed = true;

        if (!reserve(context.recordBytes, bytes, context.limits.recordBytes))
            throw QueueError::RESOURCE_LIMIT;
    }

    try {
        auto *result = std::allocator<T>{}.allocate(count);

        if (fixed)
            index->heads[staging] = result;

        return result;
    } catch (...) {
        if (fixed) {
            context.fixed.fetch_sub(bytes);
            context.reservedBytes.fetch_sub(bytes);
        } else {
            context.recordBytes.fetch_sub(bytes);
        }

        throw;
    }
}

template <class T> void PayloadIndexAllocator<T>::deallocate(T *pointer, std::size_t count) noexcept {
    const auto bytes = count * sizeof(T);
    const bool fixed = pointer == index->heads[0] || pointer == index->heads[1];
    std::allocator<T>{}.deallocate(pointer, count);

    if (fixed) {
        index->context->fixed.fetch_sub(bytes);
        index->context->reservedBytes.fetch_sub(bytes);
    } else {
        index->context->recordBytes.fetch_sub(bytes);
    }
}

void DeletePayloadIndex::operator()(PayloadIndex *value) const noexcept {
    if (!value)
        return;

    auto *context = value->context;
    std::destroy_at(value);
    std::allocator<PayloadIndex>{}.deallocate(value, 1);
    context->fixed.fetch_sub(sizeof(PayloadIndex));
    context->reservedBytes.fetch_sub(sizeof(PayloadIndex));
}

/** Fixed map storage is created under a strong factory guard; the ledger-owned deleter stays nonowning. */
std::unique_ptr<PayloadIndex, DeletePayloadIndex> makePayloadIndex(const ContextLease &guard, IndexRequest head) {
    auto &context = *guard;

    if (sum(context.fixed.load(), sizeof(PayloadIndex)) > context.fixedCapacity ||
        !reserve(context.reservedBytes, sizeof(PayloadIndex), context.limits.residentBytes))
        throw QueueError::RESOURCE_LIMIT;

    context.fixed.fetch_add(sizeof(PayloadIndex));
    PayloadIndex *raw = nullptr;
    try {
        raw = std::allocator<PayloadIndex>{}.allocate(1);
        std::construct_at(raw, &context, head);
    } catch (...) {
        if (raw)
            std::allocator<PayloadIndex>{}.deallocate(raw, 1);

        context.fixed.fetch_sub(sizeof(PayloadIndex));
        context.reservedBytes.fetch_sub(sizeof(PayloadIndex));
        throw;
    }
    std::unique_ptr<PayloadIndex, DeletePayloadIndex> result(raw);
    raw->measuringNode = true;
    try {
        raw->staging.emplace(0, PayloadIndexEntry{});
        raw->staging.clear();
        throw QueueError::INVALID_CONFIGURATION;
    } catch (IndexMeasurement request) {
        raw->nodeRequest = {request.bytes, request.alignment};
        raw->measuringNode = false;
    }

    return result;
}

/** Construct one accounted unique object.
 * @tparam T Exact complete object.
 * @tparam Args Constructor inputs.
 * @param scope Exact request domain.
 * @param args Constructor arguments.
 * @return Complete object or atomic request rollback.
 */
template <class T, class... Args> Object<T> object(AllocationScope scope, Args &&...args) {
    QueueAllocator<T> allocator{scope};
    auto *pointer = allocator.allocate(1);
    try {
        std::construct_at(pointer, std::forward<Args>(args)...);
    } catch (...) {
        allocator.deallocate(pointer, 1);
        throw;
    }

    return Object<T>{pointer, BlockDelete<T>{std::move(scope), 1, true}};
}

/** Opaque origin; allocator retains pure counters only. */
struct QueueOrigin {};

/** Independently retained bounded completion; no command port or callable. */
struct QueueCompletion {
    BudgetLease budget;                     ///< Fixed generation lifetime only.
    mutable std::mutex mutex;               ///< Numeric result publication.
    std::uint64_t id = 0;                   ///< Immutable throughout a caller ticket lifetime.
    std::optional<MuxCommandResult> result; ///< Empty until application/cancellation.

    /** Bind pure generation lifetime.
     * @param source Detached generation.
     */
    explicit QueueCompletion(BudgetLease source) : budget(std::move(source)) {
        if (budget->context->lane) {
            budget->results.fetch_add(1, std::memory_order_relaxed);
        }
    }

    ~QueueCompletion() {
        if (budget->context->lane) {
            budget->results.fetch_sub(1, std::memory_order_relaxed);
        }
    }
};
/** Bounded copied command kind. */
enum class QueueCommandKind {
    ADD,     ///< Upsert exact authoritative interests.
    REMOVE,  ///< Retire exact authoritative keys.
    REPLACE, ///< Replace the entire authoritative desired map.
    CLEAR,   ///< Retire every authoritative interest.
};

/** Preallocated copied command slot; no protocol or callback ownership. */
struct QueueCommand {
    QueueCommandKind kind = QueueCommandKind::CLEAR; ///< Exact desired operation.
    Vector<core::SubscriptionRequest> requests;      ///< Fixed request metadata.
    Vector<core::SubscriptionKey> keys;              ///< Fixed removal metadata.
    Vector<char16_t> text;                           ///< Exact fixed UTF16 copied storage.
    std::size_t count = 0;                           ///< Initialized input prefix.
    std::shared_ptr<QueueCompletion> completion;     ///< Pure finite result.
    bool occupied = false;                           ///< Accepted or executing command.

    /** Bind all storage to one fixed generation.
     * @param budget Pure resource scope.
     */
    explicit QueueCommand(BudgetLease budget)
        : requests(QueueAllocator<core::SubscriptionRequest>{clientScope(budget)}),
          keys(QueueAllocator<core::SubscriptionKey>{clientScope(budget)}),
          text(QueueAllocator<char16_t>{clientScope(budget)}) {
    }
};

/** Stable, individually funded command. A producer can append while the serialized owner reads the head. */
struct NativeCommand : QueueCommand {
    Object<NativeCommand> next;

    explicit NativeCommand(BudgetLease budget) : QueueCommand(std::move(budget)) {
    }

    ~NativeCommand() {
        // Iterative teardown also covers cancellation of a long detached queue of already-completed tickets.
        while (next) {
            auto retired = std::move(next);
            next = std::move(retired->next);
        }
    }
};

/** Producer-safe finite command/control port; no callable/source/owner. */
struct QueuePort {
    std::atomic<RetentionRefusal> retentionRefusal{RetentionRefusal::NONE}; ///< Published by the owner before terminal.
    std::atomic<bool> streamRouting{false};    ///< Native source continuation owns the metadata window before commands.
    BudgetLease budget;                        ///< Generation maxima and pure counters.
    std::shared_ptr<const QueueOrigin> origin; ///< Detached exact origin.
    std::size_t slot = 0;                      ///< Fixed internal slot, not sufficient public identity.
    std::uint64_t generation = 0;              ///< Non-reused public generation.
    Vector<core::RecordContext> contexts;      ///< Fixed pure exact producer validation.
    Object<NativeCommand> firstNative;
    NativeCommand *lastNative = nullptr;
    Vector<QueueCommand> commands;                    ///< Fixed finite ring.
    Vector<std::shared_ptr<QueueCompletion>> results; ///< Independently retained finite results.
    mutable std::mutex mutex;                         ///< Never held through user callable destruction/invocation.
    std::size_t head = 0;                             ///< Ordinary ring range.
    std::size_t tail = 0;                             ///< Ordinary ring range.
    std::size_t size = 0;                             ///< Ordinary ring range.
    std::uint64_t nextCommand = 1;                    ///< Non-reused command identity.
    std::atomic<std::uint64_t> publicOwnership{1};    ///< High bit permanently retires public acquisition.
    std::atomic<unsigned> stop{0};                    ///< Monotonic reserved stop.
    std::atomic<bool> resume{false};                  ///< Coalesced reserved resume.
    std::atomic<std::uint64_t> ack{0};                ///< Exact reset acknowledgment.
    std::atomic<std::uint64_t> advertisedNotice{0};   ///< Exact reset acknowledgment.
    std::atomic<QueueClientState> state{QueueClientState::SYNC_PENDING}; ///< Public local phase.
    std::optional<QueueResetNotice> notice;                              ///< Reserved independent reset interval.
    std::optional<QueueTerminal> terminal;                               ///< Reserved final immutable result.

    /** Initialize empty allocator-aware fixed containers.
     * @param source Pure generation scope.
     */
    explicit QueuePort(BudgetLease source)
        : budget(source), contexts(QueueAllocator<core::RecordContext>{clientScope(source)}),
          commands(QueueAllocator<QueueCommand>{clientScope(source)}),
          results(QueueAllocator<std::shared_ptr<QueueCompletion>>{clientScope(source)}) {
    }
};

struct ClientPayloadLease;

/** One aggregate charge for a complete immutable batch and its bounded client cache. */
struct SharedQueuePayload {
    using ClientSlot = std::atomic<std::weak_ptr<ClientPayloadLease>>;
    ContextLease context;
    std::shared_ptr<const core::detail::SharedRecordPayload> payload;
    std::unique_ptr<ClientSlot[], BlockDelete<ClientSlot>> clients;
    std::size_t bytes;
    std::size_t clientBytes;
    std::weak_ptr<void> identity;
    PayloadRegistration registration; ///< Unlinked under the index lock before this member's destruction.

    SharedQueuePayload(ContextLease source, std::shared_ptr<const core::detail::SharedRecordPayload> value)
        : context(std::move(source)), payload(std::move(value)),
          clients(nullptr, BlockDelete<ClientSlot>{ownerScope(context, AllocationTag::SHARED_RECORD_ARRAY), 0, true}),
          bytes(payload->residentBytes()), clientBytes(product(context->limits.clients, sizeof(ClientSlot))) {
        const auto scope = ownerScope(context, AllocationTag::SHARED_RECORD_ARRAY);
        auto *slots = QueueAllocator<ClientSlot>{scope}.allocate(context->limits.clients);

        for (std::size_t i = 0; i < context->limits.clients; ++i)
            std::construct_at(slots + i);

        clients = {slots, BlockDelete<ClientSlot>{scope, context->limits.clients, true}};

        if (!reserve(context->recordBytes, bytes, context->limits.recordBytes))
            throw QueueError::RESOURCE_LIMIT;
    }

    ~SharedQueuePayload() {
        if (context->payloadIndex)
            context->payloadIndex->remove(registration);

        auto expected = identity;
        (void)payload->queueAccounting().compare_exchange_strong(expected, {});
        payload.reset();
        context->recordBytes.fetch_sub(bytes);
    }

    [[nodiscard]] std::size_t retainedBytes() const noexcept {
        return bytes + clientBytes + context->controlBytes[static_cast<std::size_t>(ControlKind::SHARED_RECORD)] +
               (context->payloadIndex ? context->payloadIndex->nodeRequest.bytes : 0);
    }
};

std::shared_ptr<SharedQueuePayload> PayloadIndex::find(const ContextLease &scope, const void *batch, QueueWork &work) {
    auto guard = scope;

    if (&*guard != context)
        throw QueueError::INVALID_CONFIGURATION;

    PayloadIndexMap::node_type retired;
    std::shared_ptr<SharedQueuePayload> result;
    {
        std::lock_guard lock(mutex);
        IndexWork permit(ownerCredits, work.visits);
        const auto found = owners.find(reinterpret_cast<std::uintptr_t>(batch));

        if (found != owners.end()) {
            result = found->second.owner.lock();

            if (!result) {
                if (!found->second.registration || !found->second.registration->linked)
                    std::terminate();

                found->second.registration->linked = false;
                retired = owners.extract(found);
            }
        }
    }

    // retired and a last strong result can release only after the lock, under guard's lifetime.
    return result;
}

void PayloadIndex::insert(const ContextLease &scope, const std::shared_ptr<SharedQueuePayload> &owner,
                          QueueWork &work) {
    auto guard = scope;

    if (&*guard != context || !staging.empty())
        throw QueueError::INVALID_CONFIGURATION;

    PayloadIndexMap::node_type prepared;
    std::optional<PayloadIndexMap::insert_return_type> inserted;

    struct Preparing {
        PayloadIndex &index;

        explicit Preparing(PayloadIndex &value) : index(value) {
            if (index.preparingNode)
                throw QueueError::REENTRANT;

            index.preparingNode = true;
            index.nodeRequestUsed = false;
        }

        ~Preparing() {
            index.preparingNode = false;
        }
    };

    {
        // Allocation, new_handler and allocation/constructor failure cleanup happen outside mutex.
        Preparing permit(*this);
        IndexWork credits(stagingCredits, work.visits);
        auto position = staging.emplace(reinterpret_cast<std::uintptr_t>(owner->payload->batchIdentity()),
                                        PayloadIndexEntry{owner, &owner->registration});

        if (!position.second || !nodeRequestUsed)
            throw QueueError::INVALID_CONFIGURATION;

        prepared = staging.extract(position.first);
    }
    {
        std::lock_guard lock(mutex);
        IndexWork credits(ownerCredits, work.visits);
        inserted.emplace(owners.insert(std::move(prepared)));

        if (!inserted->inserted)
            throw QueueError::INVALID_STATE;

        owner->registration.position = inserted->position;
        owner->registration.linked = true;
    }
    // Both handles/results outlive the lock: a rejected node or comparator unwind cannot free under it.
}

void PayloadIndex::remove(PayloadRegistration &registration) noexcept {
    PayloadIndexMap::node_type removed;
    {
        std::lock_guard lock(mutex);

        if (registration.linked) {
            registration.linked = false;
            removed = owners.extract(registration.position);
        }
    }
    // The containing payload's strong context member survives this node's actual deallocation.
}

/** One client charge per retained input batch, shared by its independently released record controls. */
struct ClientPayloadLease {
    BudgetLease budget;
    std::shared_ptr<SharedQueuePayload> owner;
    std::size_t bytes;
    std::size_t slot;
    std::weak_ptr<ClientPayloadLease> identity;
    bool callbackPriced = false; ///< Owner-thread scratch only; never read by detached release.

    ClientPayloadLease(BudgetLease source, std::shared_ptr<SharedQueuePayload> value, std::size_t index)
        : budget(std::move(source)), owner(std::move(value)), bytes(owner->retainedBytes()), slot(index) {
        if (!reserve(budget->recordBytes, bytes, budget->limits.recordBytes))
            throw QueueError::RESOURCE_LIMIT;
    }

    ClientPayloadLease(const ClientPayloadLease &) = delete;
    ClientPayloadLease &operator=(const ClientPayloadLease &) = delete;

    ~ClientPayloadLease() {
        // The worker may concurrently inspect this weak slot when the last public batch is released.
        auto expected = identity;
        (void)owner->clients[slot].compare_exchange_strong(expected, {});
        owner.reset();
        budget->recordBytes.fetch_sub(bytes);
    }
};

/** Immutable record; payload is independently copied or retained through a pure shared owner. */
struct QueueRecord {
    BudgetLease budget;                                         ///< Pure scope, never protocol/callable ownership.
    std::unique_ptr<std::byte[], BlockDelete<std::byte>> arena; ///< Full exact accounted requested arena.
    std::size_t arenaSize = 0;  ///< Legacy row arena charge/window, including logical shared-row capacity.
    RecordSlab *slab = nullptr; ///< Borrowed from this record control allocator, which keeps the full slab alive.
    MuxRecordView view;         ///< Pure detached immutable projection.
    std::shared_ptr<ClientPayloadLease> sharedPayload; ///< No serialized protocol owner may escape here.
    const bool retainedInitial; ///< Actual cached INITIAL built in retained progress; never changed after construction.
    const bool aggregationSnapshot; ///< Initial collector value, eligible independently of a running interval.

    /** Bind the eventual arena deallocator without allocating data.
     * @param source Pure record accounting.
     * @param retainedInitial Immutable actual cached-INITIAL eligibility, assigned only at construction.
     * @param aggregationSnapshot Initial collector projection eligible during a local aggregation interval.
     */
    explicit QueueRecord(BudgetLease source, bool retainedInitial = false, bool aggregationSnapshot = false)
        : budget(source), arena(nullptr, BlockDelete<std::byte>{clientScope(source, AllocationTag::ARENA), 0, false}),
          retainedInitial(retainedInitial), aggregationSnapshot(aggregationSnapshot) {
    }
};

/** Private local STREAM metadata, shared only by disjoint logical row ranges. */
struct StreamRun {
    BudgetLease budget;
    MuxRecordView common{};
    Vector<PublisherStreamRow> rows;
    Vector<std::shared_ptr<ClientPayloadLease>> payloads;
    mutable bool callbackPriced = false; ///< Owner-thread scratch, cleared before queue mutation or dispatch.

    explicit StreamRun(BudgetLease source)
        : budget(source), rows(QueueAllocator<PublisherStreamRow>{clientScope(source, AllocationTag::ARENA)}),
          payloads(QueueAllocator<std::shared_ptr<ClientPayloadLease>>{clientScope(source, AllocationTag::ARENA)}) {
    }

    MuxRecordView view(std::size_t index) const {
        auto result = common;
        const auto &row = rows[index];
        result.symbol = row.payload->symbol();
        result.typedValues = row.payload->fields();
        result.source = row.source;
        result.eventFlags = row.source.flags;

        return result;
    }
};

/** Exclusive logical count lease; splitting transfers rows without changing reservation totals. */
struct StreamRange {
    std::shared_ptr<const StreamRun> owner;
    std::size_t first = 0;
    std::size_t count = 0;
    core::DeliveryProjectionMask remaining = 0;
    core::DeliveryProjectionMask selection = 0;
    bool logicalOwnership = true; ///< Prospective pins cannot release FIFO record reservations.

    StreamRange() = default;

    StreamRange(std::shared_ptr<const StreamRun> backing, std::size_t offset, std::size_t size,
                bool ownsRows = true) noexcept
        : owner(std::move(backing)), first(offset), count(size), remaining(owner->common.projections.mask),
          logicalOwnership(ownsRows) {
    }

    StreamRange(const StreamRange &) = delete;
    StreamRange &operator=(const StreamRange &) = delete;

    StreamRange(StreamRange &&other) noexcept
        : owner(std::move(other.owner)), first(other.first), count(std::exchange(other.count, 0)),
          remaining(other.remaining), selection(other.selection), logicalOwnership(other.logicalOwnership) {
    }

    StreamRange &operator=(StreamRange &&other) noexcept {
        if (this != &other) {
            reset();
            owner = std::move(other.owner);
            first = other.first;
            count = std::exchange(other.count, 0);
            remaining = other.remaining;
            selection = other.selection;
            logicalOwnership = other.logicalOwnership;
        }

        return *this;
    }

    ~StreamRange() {
        reset();
    }

    void reset() noexcept {
        if (!owner)
            return;

        auto budget = owner->budget;
        owner.reset();

        if (logicalOwnership) {
            budget->records.fetch_sub(count);
            budget->context->records.fetch_sub(count);
        }

        count = 0;
    }

    StreamRange take(std::size_t size) noexcept {
        StreamRange result(owner, first, size);
        result.remaining = remaining;
        result.selection = selection;
        first += size;
        count -= size;

        if (!count)
            owner.reset();

        return result;
    }
};

/** Fixed FIFO of independently owned windows, preceding any ordinary record links. */
struct StreamQueue {
    Vector<StreamRange> ranges;
    std::size_t head = 0, size = 0, count = 0;

    explicit StreamQueue(BudgetLease budget) : ranges(QueueAllocator<StreamRange>{clientScope(budget)}) {
    }

    StreamRange &at(std::size_t offset) noexcept {
        return ranges[(head + offset) % ranges.size()];
    }

    const StreamRange &at(std::size_t offset) const noexcept {
        return ranges[(head + offset) % ranges.size()];
    }

    void push(StreamRange range) noexcept {
        count += range.count;
        at(size++) = std::move(range);
    }

    StreamRange take(std::size_t rows) noexcept {
        auto result = at(0).take(rows);
        count -= rows;

        if (!at(0).count) {
            head = (head + 1) % ranges.size();
            --size;
        }

        return result;
    }
};

/** Composite immutable backing; records are shared without payload recopying. */
struct QueueBatch {
    BudgetLease budget;                                  ///< Pure generation resource scope.
    Vector<std::shared_ptr<const QueueRecord>> roots;    ///< Exact accounted record references.
    Vector<MuxRecordView> views;                         ///< Exact accounted immutable callback metadata.
    Vector<StreamRange> streamRanges;                    ///< Private logical ranges transferred from the FIFO.
    std::optional<std::uint64_t> appliedDesiredRevision; ///< Actual mapping candidate identity, never submitted state.

    /** Bind empty arrays to the batch byte domain.
     * @param source Pure generation scope.
     */
    explicit QueueBatch(BudgetLease source)
        : budget(source),
          roots(QueueAllocator<std::shared_ptr<const QueueRecord>>{clientScope(source, AllocationTag::BATCH_ARRAY)}),
          views(QueueAllocator<MuxRecordView>{clientScope(source, AllocationTag::BATCH_ARRAY)}),
          streamRanges(QueueAllocator<StreamRange>{clientScope(source, AllocationTag::BATCH_ARRAY)}) {
    }
};

// The queue implementation owns the allocated types' ABI profile, including for callers built in other TUs.
template <class T> std::size_t retainedControl() {
    constexpr auto bytes = core::detail::qualifiedRecordControlBytes<T>();

    if (!bytes)
        throw QueueError::RESOURCE_POLICY_CONFLICT;

    return *bytes;
}

template std::size_t retainedControl<RetainedPart>();
template std::size_t retainedControl<RetainedBatchOwner>();
template std::size_t retainedControl<RetainedIndex>();
template std::size_t retainedControl<RetainedSlot>();

/** Queue allocations kept by the final composite, excluding the owners it references. */
std::size_t retainedComposite(const QueueBatch &batch, std::size_t roots, std::size_t views, std::size_t ranges) {
    const auto control = batch.budget->context->controlBytes[static_cast<std::size_t>(ControlKind::BATCH)];

    return sum(control, sum(product(roots, sizeof(std::shared_ptr<const QueueRecord>)),
                            sum(product(views, sizeof(MuxRecordView)), product(ranges, sizeof(StreamRange)))));
}

/** Complete physical arrays retained even by one selected row of a homogeneous run. */
std::size_t retainedRunBytes(const StreamRun &run) {
    return sum(run.budget->context->controlBytes[static_cast<std::size_t>(ControlKind::STREAM_RUN)],
               sum(product(run.rows.capacity(), sizeof(PublisherStreamRow)),
                   product(run.payloads.capacity(), sizeof(std::shared_ptr<ClientPayloadLease>))));
}

/** Price every selected transitive owner once while all of its backing remains paid by this client.
 * @param batch Prospective batch, without logical range ownership.
 * @param work Explicit attempted graph inspections and byte arithmetic.
 * @return Aggregate queue backing for a preparation without a separate retained-domain capability.
 */
std::size_t selectedBackingBytes(const QueueBatch &batch, QueueWork &work) {
    struct PricingReset {
        const QueueBatch &batch;
        std::size_t roots = 0, ranges = 0;

        ~PricingReset() {
            for (std::size_t index = 0; index < roots; ++index) {
                const auto &record = batch.roots[index];

                if (record->slab) {
                    record->slab->callbackPriced = false;
                }

                if (record->sharedPayload) {
                    record->sharedPayload->callbackPriced = false;
                }
            }

            for (std::size_t index = 0; index < ranges; ++index) {
                const auto &range = batch.streamRanges[index];
                range.owner->callbackPriced = false;

                for (const auto &lease : range.owner->payloads) {
                    lease->callbackPriced = false;
                }
            }
        }
    } reset{batch};

    const auto &controls = batch.budget->context->controlBytes;
    auto bytes =
        retainedComposite(batch, batch.roots.capacity(), batch.views.capacity(), batch.streamRanges.capacity());
    const auto priceLease = [&](const std::shared_ptr<ClientPayloadLease> &lease) {
        if (lease && !lease->callbackPriced) {
            bytes = sum(bytes, sum(lease->bytes, controls[static_cast<std::size_t>(ControlKind::CLIENT_PAYLOAD)]));
            lease->callbackPriced = true;
        }
    };

    for (const auto &record : batch.roots) {
        const auto slab = record->slab;
        spend(work, product(sum(2, slab ? 1 : 0), 2), 0, 0,
              product(sum(sum(sizeof(QueueRecord), sizeof(ClientPayloadLease)), slab ? sizeof(RecordSlab) : 0), 2));
        ++reset.roots;

        if (slab) {
            if (!slab->callbackPriced) {
                bytes = sum(bytes, sum(slab->capacity, controls[static_cast<std::size_t>(ControlKind::SLAB)]));
                slab->callbackPriced = true;
            }
        } else {
            // Shared rows have a legacy logical arenaSize but no physical arena request of their own.
            const auto arena = record->arena ? record->arenaSize : 0;
            bytes = sum(bytes, sum(arena, controls[static_cast<std::size_t>(ControlKind::RECORD)]));
        }

        priceLease(record->sharedPayload);
    }

    for (const auto &range : batch.streamRanges) {
        const auto &run = range.owner;
        const auto groups = run->payloads.size();
        spend(work, product(sum(groups, 1), 2), 0, 0,
              product(sum(sizeof(StreamRun), product(groups, sum(sizeof(std::shared_ptr<ClientPayloadLease>),
                                                                 sizeof(ClientPayloadLease)))),
                      2));
        ++reset.ranges;

        if (run->callbackPriced) {
            continue;
        }

        run->callbackPriced = true;
        bytes = sum(bytes, retainedRunBytes(*run));

        for (const auto &lease : run->payloads) {
            priceLease(lease);
        }
    }

    return bytes;
}

void retainedPayload(RetainedAttempt &attempt, const ClientPayloadLease &lease) {
    const auto &controls = lease.budget->context->controlBytes;
    const auto &owner = *lease.owner;

    if (!attempt.edge(RetainedKind::CLIENT_PAYLOAD, &lease,
                      controls[static_cast<std::size_t>(ControlKind::CLIENT_PAYLOAD)]))
        return;

    auto bytes = sum(controls[static_cast<std::size_t>(ControlKind::SHARED_RECORD)], owner.clientBytes);

    if (owner.context->payloadIndex)
        bytes = sum(bytes, owner.context->payloadIndex->nodeRequest.bytes);

    if (!attempt.edge(RetainedKind::QUEUE_PAYLOAD, &owner, bytes))
        return;

    protocol::detail::SharedRecordAccess::visitRetainedBacking(
        *owner.payload, &attempt, [](void *context, const protocol::detail::RetainedBacking &edge) {
            using Kind = protocol::detail::RetainedBacking::Kind;
            RetainedKind kind;

            switch (edge.kind) {
            case Kind::BATCH:
                kind = RetainedKind::BATCH;
                break;
            case Kind::CATALOG:
                kind = RetainedKind::CATALOG;
                break;
            case Kind::FIXED_SOURCE:
                kind = RetainedKind::FIXED_SOURCE;
                break;
            case Kind::EVENT:
                throw QueueError::INVALID_STATE;
            }

            static_cast<RetainedAttempt *>(context)->edge(kind, edge.identity, edge.bytes);
        });
}

void retainedRecord(RetainedAttempt &attempt, const QueueRecord &record) {
    const auto &controls = record.budget->context->controlBytes;

    if (record.slab)
        attempt.edge(RetainedKind::SLAB, record.slab,
                     sum(controls[static_cast<std::size_t>(ControlKind::SLAB)], record.slab->capacity));
    else
        attempt.edge(RetainedKind::RECORD, &record,
                     sum(controls[static_cast<std::size_t>(ControlKind::RECORD)], record.arena ? record.arenaSize : 0));

    if (record.sharedPayload)
        retainedPayload(attempt, *record.sharedPayload);
}

void retainedRun(RetainedAttempt &attempt, const StreamRun &run) {
    if (attempt.edge(RetainedKind::RUN, &run, retainedRunBytes(run)))
        for (const auto &lease : run.payloads)
            retainedPayload(attempt, *lease);
}

/** Leave the last accepted prefix enough work for its single exact reseal. */
struct RetainedWorkHold {
    QueueWork &work;
    QueuePreOfferWork saved;

    RetainedWorkHold(QueueWork &remaining, QueuePreOfferWork allowance) : work(remaining), saved(allowance) {
        retainedWork(work, saved.visits, saved.bytes);
    }

    ~RetainedWorkHold() {
        work.visits += saved.visits;
        work.bytes += saved.bytes;
    }
};

std::size_t priceRetainedPrefix(RetainedAttempt &attempt, const QueueBatch &batch, const QueuePreOfferSelection &full,
                                QueueWork &work) {
    const auto stream = !batch.streamRanges.empty();
    std::size_t range = 0, inside = 0, acceptedInside = 0;
    QueuePreOfferWork fallback{};
    bool pricedAny = false;

    for (std::size_t index = 0; index < full.size(); ++index) {
        const auto rows = index + 1;
        try {
            {
                RetainedWorkHold hold(work, fallback);
                retainedWork(work, 2, sizeof(MuxRecordView));
                attempt.beginRow();

                if (stream) {
                    if (!inside)
                        retainedRun(attempt, *batch.streamRanges[range].owner);
                } else {
                    retainedRecord(attempt, *batch.roots[index]);
                }
            }

            const auto allowance = full.resealWork(rows);
            const bool deliverable = allowance && allowance->visits <= work.visits && allowance->bytes <= work.bytes;

            const auto direct =
                retainedComposite(batch, stream ? 0 : rows, batch.views.empty() ? 0 : rows, stream ? range + 1 : 0);
            attempt.accept(direct, stream ? range + 1 : 0, deliverable);
            pricedAny = true;

            if (deliverable)
                fallback = *allowance;

            if (stream) {
                ++inside;

                if (deliverable)
                    acceptedInside = inside;

                if (inside == batch.streamRanges[range].count) {
                    ++range;
                    inside = 0;
                }
            }
        } catch (RetainedScratchPressure pressure) {
            if (!attempt.selected()) {
                if (pricedAny && pressure.cause != RecordBlockError::WOULD_BLOCK)
                    throw QueueError::WORK_LIMIT;

                throw;
            }

            break;
        } catch (RecordBlockError error) {
            if (error != RecordBlockError::WOULD_BLOCK && error != RecordBlockError::CAPACITY_EXCEEDED &&
                error != RecordBlockError::SIZE_OVERFLOW)
                throw;

            if (!attempt.selected()) {
                if (pricedAny && error != RecordBlockError::WOULD_BLOCK)
                    throw QueueError::WORK_LIMIT;

                throw;
            }

            break;
        } catch (QueueError error) {
            if (error != QueueError::WORK_LIMIT || !attempt.selected())
                throw;

            break;
        }
    }

    return acceptedInside;
}

std::span<const MuxRecordView> detail::QueuePreOfferSelection::records() const noexcept {
    return std::span(batch_->views).first(std::min(size_, batch_->views.size()));
}

std::optional<detail::QueuePreOfferWork> detail::QueuePreOfferSelection::resealWork(std::size_t rows) const noexcept {
    if (rows > size_)
        return std::nullopt;

    if (!rows || rows == originalSize_)
        return QueuePreOfferWork{};

    // Every selected suffix row occupies a physical FIFO row. A range scan also visits at most fifoSlots_.
    const auto slots = std::min(fifoSlots_, fifoRows_ - (originalSize_ - rows));
    const auto slotSize = batch_->streamRanges.empty() ? sizeof(std::uint8_t) : sizeof(detail::StreamRange);
    try {
        const auto scans = product(slots, 2);

        return QueuePreOfferWork{sum(scans, product(rows, 3)), 0,
                                 sum(product(scans, slotSize), product(batch_->budget->limits.batchBytes, 2))};
    } catch (QueueError) {
        return std::nullopt;
    }
}

std::size_t detail::QueuePreOfferSelection::rangeCount() const noexcept {
    return batch_->views.empty() ? std::min(ranges_, batch_->streamRanges.size()) : 0;
}

detail::PublisherStreamRange detail::QueuePreOfferSelection::range(std::size_t index) const noexcept {
    const auto &range = batch_->streamRanges[index];
    const auto count = index + 1 == ranges_ ? std::min(lastRangeRows_, range.count) : range.count;

    return {range.owner->common, std::span(range.owner->rows).subspan(range.first, count), range.selection};
}

std::optional<std::uint64_t> detail::QueuePreOfferSelection::appliedDesiredRevision() const noexcept {
    return batch_->appliedDesiredRevision;
}

QueueIdentity detail::QueuePreOfferSelection::epoch() const noexcept {
    return batch_->views.empty() ? batch_->streamRanges.front().owner->common.epoch : batch_->views.front().epoch;
}

/** Record identity table entry; full schema ownership stays in actual existing components. */
struct ContextEntry {
    std::int32_t id;             ///< Exact caller local record ID.
    core::RecordContext context; ///< Pure owning exact provenance, independent of caller schema lifetime.
};

/** Measure actual five qualified shared request shapes, with no backing or object construction.
 * @return Numeric request sizes only; no constructor/work pointer survives.
 */
auto controlLayout() {
    BudgetLease empty;

    return std::array<std::size_t, static_cast<std::size_t>(ControlKind::COUNT)>{
        measureShared<QueueOrigin>(),
        measureShared<QueuePort>(empty),
        measureShared<QueueCompletion>(empty),
        measureShared<QueueRecord>(empty),
        measureShared<QueueBatch>(empty),
        measureShared<RecordSlab>(empty, 0),
        measureShared<SharedQueuePayload>(ContextLease{}, std::shared_ptr<const core::detail::SharedRecordPayload>{}),
        measureShared<ClientPayloadLease>(empty, std::shared_ptr<SharedQueuePayload>{}, 0),
        measureShared<StreamRun>(empty)};
}

/** Each control uses the allocator and STL specialization used by shared() below; no construction probe runs. */
template <class T> constexpr std::size_t nativeQueueControl() {
    constexpr auto bytes = core::detail::qualifiedAllocatorControlBytes<T, QueueAllocator<T>>();

    if (!bytes) {
        throw QueueError::INVALID_CONFIGURATION;
    }

    return *bytes;
}

auto nativeControlLayout() {
    return std::array<std::size_t, static_cast<std::size_t>(ControlKind::COUNT)>{
        nativeQueueControl<QueueOrigin>(),        nativeQueueControl<QueuePort>(),
        nativeQueueControl<QueueCompletion>(),    nativeQueueControl<QueueRecord>(),
        nativeQueueControl<QueueBatch>(),         nativeQueueControl<RecordSlab>(),
        nativeQueueControl<SharedQueuePayload>(), nativeQueueControl<ClientPayloadLease>(),
        nativeQueueControl<StreamRun>()};
}
} // namespace detail

namespace {
/** Non-reusable high bit of public-reference retirement. */
constexpr std::uint64_t PUBLIC_RETIRED = std::uint64_t{1} << 63;

/** Retain an already existing public reference.
 * @param port Existing source's port; copying its same object concurrently is unsupported.
 */
void retainPublic(const std::shared_ptr<detail::QueuePort> &port) noexcept {
    if (!port) {
        return;
    }

    auto current = port->publicOwnership.load(std::memory_order_relaxed);

    for (;;) {
        if (!current || (current & PUBLIC_RETIRED) || current == PUBLIC_RETIRED - 1) {
            std::terminate();
        }

        if (port->publicOwnership.compare_exchange_weak(current, current + 1, std::memory_order_acq_rel)) {
            return;
        }
    }
}

/** Record monotonic allocation-free stop.
 * @param port Detached producer port.
 * @param request Graceful1 or abort2.
 * @return Whether this request changed the fixed control.
 */
bool stop(detail::QueuePort &port, unsigned request) noexcept {
    auto current = port.stop.load(std::memory_order_relaxed);

    while (current < request) {
        if (port.stop.compare_exchange_weak(current, request, std::memory_order_release)) {
            return true;
        }
    }

    return false;
}

/** Release public ownership without source/consumer cleanup.
 * @param port Detached producer port or empty.
 */
void releasePublic(const std::shared_ptr<detail::QueuePort> &port) noexcept {
    if (!port) {
        return;
    }

    auto current = port->publicOwnership.load(std::memory_order_relaxed);

    for (;;) {
        if (!current || (current & PUBLIC_RETIRED)) {
            std::terminate();
        }

        const auto next = current == 1 ? PUBLIC_RETIRED : current - 1;

        if (port->publicOwnership.compare_exchange_weak(current, next, std::memory_order_acq_rel)) {
            if (next == PUBLIC_RETIRED) {
                stop(*port, 2);
            }

            return;
        }
    }
}

/** Copy one producer command into fully reserved buffers.
 * @param port Detached producer port.
 * @param kind Actual desired action.
 * @param size Number of borrowed inputs.
 * @param requestAt Accessor returning one borrowed command input without allocation.
 * @param work Producer-local credits.
 * @return Independent accepted result slot or immediate refusal.
 */
template <class RequestAt>
std::expected<std::shared_ptr<detail::QueueCompletion>, QueueError>
submitRequests(const std::shared_ptr<detail::QueuePort> &port, detail::QueueCommandKind kind, std::size_t size,
               RequestAt requestAt, QueueSubmitWork &work) {
    try {
        if (!port) {
            return std::unexpected(QueueError::INVALID_STATE);
        }

        if (port->stop.load(std::memory_order_acquire) || port->budget->context->stop.load() ||
            port->state.load() == QueueClientState::TERMINAL) {
            return std::unexpected(QueueError::CLOSING);
        }

        if (port->streamRouting.load(std::memory_order_acquire)) {
            return std::unexpected(QueueError::BUSY);
        }

        const auto &l = port->budget->limits;
        const bool native = static_cast<bool>(port->budget->context->lane);
        debit(work.visits,
              sum(sum(l.commandSlots, l.resultSlots), sum(product(size, sum(port->contexts.size(), 2)), 1)));
        debit(work.bytes, sum(sizeof(detail::QueueCommand),
                              product(size, sum(sizeof(core::SubscriptionRequest), sizeof(core::SubscriptionKey)))));

        if (!native && size > l.commandEntries) {
            return std::unexpected(QueueError::RESOURCE_LIMIT);
        }

        std::size_t units = 0;

        for (std::size_t i = 0; i < size; ++i) {
            const auto key = requestAt(i).key;
            bool match = false;

            for (const auto &context : port->contexts) {
                match = match || context.matches(key.context);
            }

            if (!match) {
                return std::unexpected(QueueError::INVALID_CONTEXT);
            }

            if (!key.symbol.data()) {
                return std::unexpected(QueueError::INVALID_CONTEXT);
            }

            units = sum(units, sum(key.symbol.size(), 1));
            debit(work.textUnits, key.symbol.size());
        }

        if (!native && units > l.commandSymbolUnits) {
            return std::unexpected(QueueError::RESOURCE_LIMIT);
        }

        debit(work.textUnits, units);
        debit(work.bytes, product(units, sizeof(char16_t)));
        detail::Object<detail::NativeCommand> node;
        std::shared_ptr<detail::QueueCompletion> completion;

        if (native) {
            const auto control =
                port->budget->context->controlBytes[static_cast<std::size_t>(detail::ControlKind::COMPLETION)];
            const auto fixed = sum(sizeof(detail::NativeCommand), control);
            const auto arrays =
                sum(product(size, sum(sizeof(core::SubscriptionRequest), sizeof(core::SubscriptionKey))),
                    product(units, sizeof(char16_t)));

            detail::requireMetadataCapacity(*port->budget, sum(fixed, arrays));

            debit(work.bytes, fixed);
            debit(work.visits, 4);
            node = detail::object<detail::NativeCommand>(detail::clientScope(port->budget), port->budget);
            node->requests.resize(size);
            node->keys.resize(size);
            node->text.resize(units);
            completion = detail::shared<detail::QueueCompletion>(
                detail::clientScope(port->budget, detail::AllocationTag::COMPLETION), port->budget);
        }

        std::lock_guard lock(port->mutex);

        if (port->stop.load(std::memory_order_acquire) || port->budget->context->stop.load() ||
            port->state.load() == QueueClientState::TERMINAL) {
            return std::unexpected(QueueError::CLOSING);
        }

        if (port->streamRouting.load(std::memory_order_acquire)) {
            return std::unexpected(QueueError::BUSY);
        }

        if (!native && port->size == port->commands.size()) {
            return std::unexpected(QueueError::COMMAND_LIMIT);
        }

        for (const auto &candidate : port->results) {
            if (candidate.use_count() == 1) {
                completion = candidate;
                break;
            }
        }

        if (!completion) {
            return std::unexpected(QueueError::RESULT_LIMIT);
        }

        if (port->nextCommand == std::numeric_limits<std::uint64_t>::max()) {
            return std::unexpected(QueueError::IDENTITY_EXHAUSTED);
        }

        auto &command = native ? static_cast<detail::QueueCommand &>(*node) : port->commands[port->tail];
        std::size_t offset = 0;

        for (std::size_t i = 0; i < size; ++i) {
            auto request = requestAt(i);
            const auto &key = request.key;
            auto *destination = command.text.data() + offset;
            std::copy(key.symbol.begin(), key.symbol.end(), destination);
            destination[key.symbol.size()] = 0;
            const core::SubscriptionKey copied{key.context, std::u16string_view(destination, key.symbol.size()),
                                               key.selector};
            command.keys[i] = copied;
            request.key = copied;
            command.requests[i] = std::move(request);
            offset += key.symbol.size() + 1;
        }

        {
            std::lock_guard resultLock(completion->mutex);
            completion->id = port->nextCommand++;
            completion->result.reset();
        }
        command.kind = kind;
        command.count = size;
        command.completion = completion;
        command.occupied = true;

        if (native) {
            auto *last = node.get();
            auto &link = port->lastNative ? port->lastNative->next : port->firstNative;
            link = std::move(node);
            port->lastNative = last;
        } else {
            port->tail = (port->tail + 1) % port->commands.size();
        }

        ++port->size;

        return completion;
    } catch (core::detail::RecordBlockError error) {
        return std::unexpected(error == core::detail::RecordBlockError::WOULD_BLOCK ? QueueError::BUSY
                                                                                    : QueueError::RESOURCE_LIMIT);
    } catch (const std::bad_alloc &) {
        return std::unexpected(QueueError::ALLOCATION_FAILURE);
    } catch (QueueError error) {
        return std::unexpected(error);
    }
}

/** Charge an ordinary producer attempt and submit its copied input. */
std::expected<std::shared_ptr<detail::QueueCompletion>, QueueError>
submit(const std::shared_ptr<detail::QueuePort> &port, detail::QueueCommandKind kind,
       std::span<const core::SubscriptionRequest> requests, std::span<const core::SubscriptionKey> keys,
       QueueSubmitWork &work) {
    if (work.operations == 0)
        return std::unexpected(QueueError::WORK_LIMIT);

    --work.operations;
    const bool remove = kind == detail::QueueCommandKind::REMOVE;

    return submitRequests(
        port, kind, remove ? keys.size() : requests.size(),
        [&](std::size_t i) {
            return remove ? core::SubscriptionRequest{keys[i], {}} : requests[i];
        },
        work);
}
} // namespace

bool QueueIdentity::matches(const QueueIdentity &other) const noexcept {
    return origin_ && origin_ == other.origin_ && generation_ == other.generation_;
}

std::optional<MuxCommandResult> MuxCommandTicket::result() const {
    if (!state_) {
        return {};
    }

    std::lock_guard lock(state_->mutex);

    return state_->result;
}

std::uint64_t MuxCommandTicket::id() const noexcept {
    return state_ ? state_->id : 0;
}

std::span<const MuxRecordView> OwnedMuxBatch::records() const noexcept {
    return state_ ? std::span<const MuxRecordView>(state_->views) : std::span<const MuxRecordView>{};
}

detail::PublisherStreamRange detail::PublisherStreamBatch::range(std::size_t index) const noexcept {
    const auto &range = owner_->streamRanges[index];

    return {range.owner->common, std::span(range.owner->rows).subspan(range.first, range.count), range.selection};
}

QueueIdentity OwnedMuxBatch::epoch() const noexcept {
    return state_ && !state_->views.empty() ? state_->views[0].epoch : QueueIdentity{};
}

std::optional<std::uint64_t> OwnedMuxBatch::appliedDesiredRevision() const noexcept {
    return state_ ? state_->appliedDesiredRevision : std::nullopt;
}

std::span<const MuxRecordView> BorrowedMuxBatch::records() const noexcept {
    return state_ ? std::span<const MuxRecordView>(state_->views) : std::span<const MuxRecordView>{};
}

std::optional<std::uint64_t> BorrowedMuxBatch::appliedDesiredRevision() const noexcept {
    return state_ ? state_->appliedDesiredRevision : std::nullopt;
}

OwnedMuxBatch BorrowedMuxBatch::retain() const noexcept {
    OwnedMuxBatch result;
    result.state_ = state_;

    return result;
}

MuxHandle::MuxHandle(std::shared_ptr<detail::QueuePort> port) noexcept : port_(std::move(port)) {
}

MuxHandle::MuxHandle(const MuxHandle &other) noexcept : port_(other.port_) {
    retainPublic(port_);
}

MuxHandle::MuxHandle(MuxHandle &&other) noexcept : port_(std::move(other.port_)) {
}

MuxHandle &MuxHandle::operator=(const MuxHandle &other) noexcept {
    if (this != &other) {
        auto next = other.port_;
        retainPublic(next);
        releasePublic(port_);
        port_ = std::move(next);
    }

    return *this;
}

MuxHandle &MuxHandle::operator=(MuxHandle &&other) noexcept {
    if (this != &other) {
        releasePublic(port_);
        port_ = std::move(other.port_);
    }

    return *this;
}

MuxHandle::~MuxHandle() {
    releasePublic(port_);
}

std::expected<MuxCommandTicket, QueueError> MuxHandle::add(std::span<const core::SubscriptionRequest> inputs,
                                                           QueueSubmitWork &work) {
    auto result = submit(port_, detail::QueueCommandKind::ADD, inputs, {}, work);

    if (!result) {
        return std::unexpected(result.error());
    }

    MuxCommandTicket ticket;
    ticket.state_ = std::move(*result);

    return ticket;
}

std::expected<MuxCommandTicket, QueueError> MuxHandle::remove(std::span<const core::SubscriptionKey> inputs,
                                                              QueueSubmitWork &work) {
    auto result = submit(port_, detail::QueueCommandKind::REMOVE, {}, inputs, work);

    if (!result) {
        return std::unexpected(result.error());
    }

    MuxCommandTicket ticket;
    ticket.state_ = std::move(*result);

    return ticket;
}

std::expected<MuxCommandTicket, QueueError> MuxHandle::replace(std::span<const core::SubscriptionRequest> inputs,
                                                               QueueSubmitWork &work) {
    auto result = submit(port_, detail::QueueCommandKind::REPLACE, inputs, {}, work);

    if (!result) {
        return std::unexpected(result.error());
    }

    MuxCommandTicket ticket;
    ticket.state_ = std::move(*result);

    return ticket;
}

std::expected<MuxCommandTicket, QueueError> MuxHandle::clear(QueueSubmitWork &work) {
    auto result = submit(port_, detail::QueueCommandKind::CLEAR, {}, {}, work);

    if (!result) {
        return std::unexpected(result.error());
    }

    MuxCommandTicket ticket;
    ticket.state_ = std::move(*result);

    return ticket;
}

ControlAdmission MuxHandle::requestStop(StopMode mode) noexcept {
    if (!port_ || port_->state.load() == QueueClientState::TERMINAL) {
        return ControlAdmission::CLOSED;
    }

    return stop(*port_, mode == StopMode::ABORT ? 2U : 1U) ? ControlAdmission::RECORDED : ControlAdmission::COALESCED;
}

ControlAdmission MuxHandle::requestResume() noexcept {
    if (!port_ || port_->stop.load() || port_->state.load() == QueueClientState::TERMINAL) {
        return ControlAdmission::CLOSED;
    }

    return port_->resume.exchange(true, std::memory_order_acq_rel) ? ControlAdmission::COALESCED
                                                                   : ControlAdmission::RECORDED;
}

ControlAdmission MuxHandle::acknowledgeReset(std::uint64_t sequence) noexcept {
    if (!port_) {
        return ControlAdmission::CLOSED;
    }

    if (!sequence || sequence != port_->advertisedNotice.load(std::memory_order_acquire)) {
        return ControlAdmission::STALE;
    }

    auto old = port_->ack.load(std::memory_order_relaxed);

    while (old < sequence) {
        if (port_->ack.compare_exchange_weak(old, sequence, std::memory_order_release)) {
            return ControlAdmission::RECORDED;
        }
    }

    return old == sequence ? ControlAdmission::COALESCED : ControlAdmission::STALE;
}

std::optional<QueueResetNotice> MuxHandle::resetNotice() const {
    if (!port_) {
        return {};
    }

    std::lock_guard lock(port_->mutex);

    return port_->notice;
}

std::optional<QueueTerminal> MuxHandle::terminal() const {
    if (!port_) {
        return {};
    }

    std::lock_guard lock(port_->mutex);

    return port_->terminal;
}

QueueClientState MuxHandle::state() const {
    return port_ ? port_->state.load(std::memory_order_acquire) : QueueClientState::TERMINAL;
}

namespace {
/** Checked fixed arena for one immutable record, without fallback allocations. */
struct RecordArena {
    std::byte *data;      ///< Caller-owned reserved block.
    std::size_t capacity; ///< Requested bytes and committed prefix.
    std::size_t used = 0; ///< Requested bytes and committed prefix.

    /** Reserve aligned raw slots.
     * @tparam T Trivial view/scalar storage type.
     * @param n Slot count.
     * @return Aligned stable address or typed quota failure.
     */
    template <class T> T *take(std::size_t n) {
        const auto aligned = sum(used, alignof(T) - 1) & ~(alignof(T) - 1);
        const auto end = sum(aligned, product(n, sizeof(T)));

        if (end > capacity) {
            throw QueueError::RESOURCE_LIMIT;
        }

        used = end;

        return reinterpret_cast<T *>(data + aligned);
    }

    /** Copy exact non-null text.
     * @param input Borrowed source units.
     * @return Arena-owned non-null text, including empty.
     */
    std::u16string_view text(std::u16string_view input) {
        auto *target = take<char16_t>(sum(input.size(), 1));
        std::copy(input.begin(), input.end(), target);
        target[input.size()] = 0;

        return {target, input.size()};
    }
};

/** Check a per-registration maximum.
 * @param value Proposed actual count.
 * @param maximum Immutable cap.
 */
void bound(std::size_t value, std::size_t maximum) {
    if (value > maximum) {
        throw QueueError::RESOURCE_LIMIT;
    }
}

/** Size the exact aligned payload used by both independent records and STREAM slabs. */
template <class Field>
std::size_t recordArenaBytes(std::u16string_view symbol, std::span<const std::int32_t> legacy,
                             std::span<const Field> fields) {
    std::size_t required = 0;
    const auto need = [&required](std::size_t count, std::size_t bytes, std::size_t alignment) {
        required = sum(sum(required, alignment - 1) & ~(alignment - 1), product(count, bytes));
    };
    need(sum(symbol.size(), 1), sizeof(char16_t), alignof(char16_t));
    need(legacy.size(), sizeof(std::int32_t), alignof(std::int32_t));
    need(fields.size(), sizeof(MuxFieldValueView), alignof(MuxFieldValueView));

    for (const auto &field : fields) {
        if (field.units)
            need(sum(field.units->size(), 1), sizeof(char16_t), alignof(char16_t));

        if (field.bytes)
            need(field.bytes->size(), 1, 1);
    }

    return required;
}
} // namespace

/** Unique execution state; every actual collector/protocol owner remains in this serialization domain. */
struct MuxQueue::State {
    static detail::RetentionRefusal retainedOutcome(const MuxHandle &handle) noexcept {
        return handle.port_ ? handle.port_->retentionRefusal.load(std::memory_order_acquire)
                            : detail::RetentionRefusal::NONE;
    }

    /** Paid participation in the current borrowed source offer; never retains an operational client. */
    struct RouteClientCursor {
        std::uint64_t generation = 0;
        std::size_t next = 0;
        bool excluded = true;
    };

    /** One collector-owned offer; acknowledged indices must never be dereferenced again. */
    struct RouteOffer {
        bool active = false;
        std::optional<collectors::detail::StreamRangeDelivery> range;
        std::size_t count = 0;
        std::size_t consumed = 0;
        std::size_t participant = 0;
    };

    /** Paired authoritative/view membership; text borrows the owned view's desired state only. */
    struct Mapping {
        core::SubscriptionKey key;                 ///< Stable view-owned exact key until its next controlled mutation.
        core::SubscriptionMembership core;         ///< Actual source-view activation.
        MuxMembership mux;                         ///< Corresponding authoritative activation.
        std::optional<std::int64_t> bound;         ///< Exact current source-view request.
        std::uint64_t sourceRevision = 0;          ///< Independent core revision domain.
        collectors::HistoryEpochToken sourceEpoch; ///< Actual detached HISTORY epoch.
        core::CapturedDeliveryProjections<MuxMembership> projections{}; ///< Current paired authoritative bit choices.
    };

    /** One registration; callbacks live only here, never in ports/identities/retained values. */
    struct Client {
        detail::BudgetLease budget;      ///< Retains pure accounting through unique client-object release.
        std::size_t fixedReferences = 0; ///< Stable actual fixed-backing lease count after construction locals retire.
        std::shared_ptr<detail::QueuePort> port;         ///< Fixed detached command/control domain.
        std::shared_ptr<detail::QueuePreOffer> preOffer; ///< Prepaid private adapter, never attached to retained data.
        std::shared_ptr<MuxConsumer> consumer;           ///< Guarded owner-only callback reference.
        MuxClient interest;                              ///< Actual authoritative client token.
        collectors::TickerViewToken ticker;              ///< Actual shared-cache view.
        collectors::HistoryViewToken history;            ///< Actual history view.
        detail::Vector<std::shared_ptr<const detail::QueueRecord>> records; ///< Fixed queue links.
        detail::StreamQueue streamRange;  ///< Homogeneous ready windows preceding ordinary queue links.
        detail::StreamRange candidateRun; ///< Unpublished all-client routing preparation.
        detail::Vector<core::DeliveryProjectionMask>
            remaining;                              ///< Mutable queue-link weight; detached records stay immutable.
        detail::Vector<std::uint8_t> selection;     ///< Fixed owner eligibility/cleanup scratch.
        detail::Vector<Mapping> mapping;            ///< Fixed paired source-view metadata.
        std::size_t head = 0;                       ///< Stored ranges.
        std::size_t size = 0;                       ///< Stored ranges.
        std::size_t mappingCount = 0;               ///< Stored ranges.
        std::uint64_t desiredRevision = 0;          ///< Authoritative application versus synchronization.
        std::uint64_t mappingRevision = 0;          ///< Authoritative application versus synchronization.
        std::size_t candidateLogicalSelectors = 0;  ///< APPLIED command count, independent of next-submission metadata.
        std::uint64_t candidateLogicalRevision = 0; ///< Logical revision belonging to that mapping candidate.
        bool historyReplay = false;          ///< Captured private delivery intent, qualified by this APPLIED candidate.
        bool historyReplayCommitted = false; ///< Source replay survives mapping-metadata WORK_LIMIT retries.
        bool sync = true;                    ///< Owner gates.
        bool paused = false;                 ///< A reserved pause gates later callbacks.
        bool publisherStream = false;        ///< Only a typed private registration can receive range batches.
        bool aggregationCollecting = false;  ///< TICKER batch is accumulating from its own collector.
        bool closing = false;                ///< Owner gates.
        bool sourceClosed = false;           ///< Owner gates.
        bool muxClosed = false;              ///< Owner gates.
        bool hadGap = false;   ///< Continuity is incomplete because of known or unclassified excluded delivery.
        bool epochGap = false; ///< Owner gates.
        bool unknownEligibility = false;     ///< Lost source eligibility was not classified into exact client copies.
        unsigned stopMode = 0;               ///< Applied graceful1/abort2.
        bool retireBlocked = false;          ///< Actual clear failed irrecoverably; never reuse this slot.
        std::optional<QueueFailure> primary; ///< First non-cancellation failure, preserved through stop and retirement.
        std::optional<QueueFailure> secondary; ///< Later bounded failure; never replaces the primary cause.
        QueueCounts counts;                    ///< Local evidence.
        std::shared_ptr<core::detail::DeliveryStatisticsState> statistics; ///< Optional pure facade accounting.

        /** Bind all fixed client arrays to exact requested-block accounting.
         * @param source Pure generation counters.
         */
        explicit Client(detail::BudgetLease source)
            : budget(source),
              records(detail::QueueAllocator<std::shared_ptr<const detail::QueueRecord>>{detail::clientScope(source)}),
              streamRange(source),
              remaining(detail::QueueAllocator<core::DeliveryProjectionMask>{detail::clientScope(source)}),
              selection(detail::QueueAllocator<std::uint8_t>{detail::clientScope(source)}),
              mapping(detail::QueueAllocator<Mapping>{detail::clientScope(source)}) {
        }
    };

    /** Grow one native FIFO only when the next deliverable actually needs a slot.
     * Keep old backing until the collector acknowledges; no fallible step follows publication of the new arrays.
     */
    struct FifoGrowth {
        decltype(Client::records) records;
        decltype(Client::remaining) remaining;
        decltype(Client::selection) selection;

        explicit FifoGrowth(Client &c)
            : records(c.records.get_allocator()), remaining(c.remaining.get_allocator()),
              selection(c.selection.get_allocator()) {
        }

        void prepare(Client &c, QueueWork &work) {
            if (!c.budget->context->lane || c.size < c.records.size()) {
                return;
            }

            const auto slotBytes = sizeof(typename decltype(records)::value_type) +
                                   sizeof(core::DeliveryProjectionMask) + sizeof(std::uint8_t);
            const auto count = sum(c.size, 1);
            const auto mandatory = sum(c.budget->fixedControlBytes, product(c.mapping.size(), sizeof(Mapping)));

            if (sum(mandatory, slotBytes) > c.budget->fixedReservation) {
                throw QueueError::RESOURCE_LIMIT;
            }

            const auto bytes = product(count, slotBytes);
            spend(work, product(count, 3), 0, 0, bytes);
            records.resize(count);
            remaining.resize(count);
            selection.resize(count);
        }

        void publish(Client &c) noexcept {
            if (records.empty()) {
                return;
            }

            for (std::size_t i = 0; i < c.size; ++i) {
                const auto old = (c.head + i) % c.records.size();
                records[i] = std::move(c.records[old]);
                remaining[i] = c.remaining[old];
            }

            c.records.swap(records);
            c.remaining.swap(remaining);
            c.selection.swap(selection);
            c.head = 0;
            c.budget->dataMetadataBytes = c.records.capacity() * sizeof(typename decltype(records)::value_type) +
                                          c.remaining.capacity() * sizeof(core::DeliveryProjectionMask) +
                                          c.selection.capacity() * sizeof(std::uint8_t);
        }
    };

    /** Retire an unpublished funded interest bank when a later participating owner refuses. */
    struct StagedInterest {
        MuxState *owner;
        detail::MuxStateAccess::PreparedReplace token;

        StagedInterest(MuxState *mux, const detail::MuxStateAccess::PreparedReplace &staged) noexcept
            : owner(mux), token(staged) {
        }

        StagedInterest(StagedInterest &&other) noexcept
            : owner(std::exchange(other.owner, nullptr)), token(std::move(other.token)) {
        }

        ~StagedInterest() {
            if (owner) {
                detail::MuxStateAccess::discard(*owner, token);
            }
        }

        operator const detail::MuxStateAccess::PreparedReplace &() const noexcept {
            return token;
        }
    };

    /** Candidate kept on the stack for the uninterrupted grouped owner operation. */
    struct Replacement {
        using Stream = collectors::detail::StreamReplaceAccess;
        using Ticker = collectors::detail::TickerCollectorAccess;
        using History = collectors::detail::HistoryReplaceAccess;
        State *owner;
        Client *client;
        StagedInterest interest;
        std::variant<Stream::Candidate, Ticker::PreparedReplace, History::Candidate> source;
        std::optional<detail::Vector<Mapping>> mapping;
        bool restartHistory;
        std::size_t discarded;
    };

    std::expected<Replacement, QueueFailure>
    prepareReplace(Client &client, std::span<const core::SubscriptionRequest> input, QueueWork &work,
                   detail::QueueCommandKind kind = detail::QueueCommandKind::REPLACE,
                   std::span<const core::SubscriptionKey> keys = {}, std::size_t commandBacking = 0);
    static MuxChange publishReplace(Replacement replacement, std::size_t selectors, std::uint64_t revision,
                                    bool countCommand = true) noexcept;

    /** Preserve fixed reservation until the actual serialized client object was deallocated. */
    struct DeleteClient {
        /** Dispose owner metadata after actual view/interest/callable retirement.
         * @param value Complete or partially constructed owner client.
         */
        void operator()(Client *value) const noexcept {
            auto budget = value->budget;
            std::destroy_at(value);
            detail::QueueAllocator<Client>{detail::clientScope(std::move(budget))}.deallocate(value, 1);
        }
    };

    using ClientOwner = std::unique_ptr<Client, DeleteClient>; ///< Fixed empty-deleter owner; no producer callback.
    detail::ContextLease ledger;                   ///< Pure aggregate accounting outlives every requested block.
    detail::Vector<detail::ContextEntry> contexts; ///< Exact local identities; actual components own complete schemas.
    MuxState interest;                             ///< Sole authoritative desired maps/union.
    std::size_t viewIndexBytes = 0; ///< Empty funded view request in the same INDEX as the Mux client arrays.
    detail::NativeOpenSlice *mixedOpen =
        nullptr;                         ///< Stack-only registration escrow, borrowed during a serialized open.
    core::SchemaIdentity schemaIdentity; ///< Fixed exact provenance, including empty catalogs.
    QueueCapacity capacity;              ///< Future independently enforced component/count ceilings.
    core::SubscriptionFamily family;     ///< Immutable source family.
    MuxLimits interestLimits;            ///< Actual source input/mapping capacities.
    QueueLimits limits;                  ///< Queue-domain maxima.
    std::shared_ptr<const detail::QueueOrigin> origin;    ///< Fixed source/run identity.
    detail::Object<collectors::StreamCollector> stream;   ///< One actual union source.
    detail::Object<collectors::TickerCollector> ticker;   ///< One actual shared latest source.
    detail::Object<collectors::HistoryCollector> history; ///< One actual shared indexed source.
    detail::Vector<MuxClient> fixedClients; ///< Empty authoritative slots reused only after clear/retirement.
    detail::Vector<ClientOwner> clients;    ///< Fixed generation slots.
    detail::Vector<collectors::StreamDelivery> offers; ///< Fixed source-chunk metadata.
    detail::Vector<std::shared_ptr<const core::detail::SharedRecordPayload>> sourcePayloads;
    detail::Vector<core::SubscriptionRequest> requests;                    ///< Fixed owner desired snapshot scratch.
    detail::Vector<std::shared_ptr<const detail::QueueRecord>> candidates; ///< Fixed unpublished fanout slots.
    detail::Vector<std::size_t> candidateWeights;  ///< Per-client business occurrences in the atomic routing candidate.
    detail::Vector<std::size_t> candidateCounts;   ///< Fixed per-client chunk prefix counts.
    detail::Vector<std::uint8_t> candidateFailure; ///< Fixed local failure plans.
    detail::Vector<RouteClientCursor> routeClients; ///< Byte-profile cursors in the existing paid owner domain.
    detail::Vector<std::shared_ptr<detail::ClientPayloadLease>> routePins; ///< Paid unpublished group roots.
    RouteOffer routeOffer;                      ///< Stable borrowed suffix until funded ACK/discard.
    std::optional<protocol::LiveEvent> pending; ///< Sole accepted owner; never enters producer metadata.
    enum class Pending {
        NONE,         ///< No accepted event owner remains.
        UNSTAGED,     ///< The admitted owner must stage before ordinary commands.
        ROUTING,      ///< The STREAM source prefix is still routing atomically.
        RELEASE_ONLY, ///< Only serialized owner disposal remains.
    };
    Pending pendingPhase = Pending::NONE; ///< Explicit accepted-event continuation.
    bool discardPendingSource = false;    ///< Request-only cutoff, retained through funded pending disposal.
    std::size_t pendingRecords = 0;       ///< Actual source records accepted.
    core::detail::RecordByteReservation epochFunding;     ///< Destroyed after the queue's last native epoch lease.
    std::optional<protocol::LiveIdentity> sourceIdentity; ///< Serialized pinned actual source epoch.
    QueueState state = QueueState::OPEN;                  ///< Local context lifecycle.
    QueueCounts counts;                                   ///< Context evidence.
    std::optional<QueueFailure> primary;   ///< First non-cancellation failure, preserved through stop and retirement.
    std::optional<QueueFailure> secondary; ///< Later bounded failure; never replaces the primary cause.
    std::size_t failedRegistrations = 0;   ///< Completed lifetime outcomes, not active slots.
    std::size_t abortedRegistrations = 0;  ///< Completed lifetime outcomes, not active slots.
    bool hadGap = false;                   ///< Run integrity survives generation cleanup.
    bool unknownEligibility = false;       ///< Unclassified loss survives retired registrations.
    std::optional<QueueTerminal> terminal; ///< Detached global outcome.
    std::uint64_t nextGeneration = 1;      ///< Non-reused identities.
    std::uint64_t epochGeneration = INITIAL_QUEUE_EPOCH; ///< Non-reused identities.
    std::uint64_t noticeSequence = 0;                    ///< Non-reused identities.
    std::uint64_t resetRequestSequence = 0;              ///< Non-reused identities.
    std::size_t cursor = 0;                              ///< Bounded fair owner cursors.
    std::size_t phase = 0;                               ///< Bounded fair owner cursors.
    bool executing = false;                              ///< Reentrancy and derived-union gates.
    bool observingTicker = false;                        ///< Prevent nested borrowed cache observations.
    bool unionDirty = false;                             ///< Reentrancy and derived-union gates.
    unsigned stopMode = 0;                               ///< Context reserved stop.
    std::optional<std::size_t> unionOrigin;              ///< Command responsible for a pending shared derived update.
    bool canAdmit = true;        ///< One fair owner cycle follows source acceptance before another admission.
    ResetStatus reset;           ///< Phased accepted reset.
    QueueIdentity resetFrom;     ///< Earliest affected scope.
    std::size_t resetCursor = 0; ///< Finite reset cleanup/publication cursor.
    detail::Vector<std::size_t> resetDiscards; ///< Fixed per-client known queue counts.

    /** Construct metadata after fixed preflight.
     * @param context Pure request accounting retained by every owned allocation.
     * @param mux Actual prepared desired owner.
     * @param contract Immutable family.
     * @param ml Actual desired limits.
     * @param ql Aggregate limits.
     * @param identity Exact retained schema origin, without declarations.
     * @param maxima Original enforced component ceilings, including source desired scopes.
     */
    State(detail::ContextLease context, MuxState &&mux, core::SubscriptionFamily contract, MuxLimits ml, QueueLimits ql,
          core::SchemaIdentity identity, QueueCapacity maxima)
        : ledger(context), contexts(detail::QueueAllocator<detail::ContextEntry>{detail::ownerScope(context)}),
          interest(std::move(mux)), schemaIdentity(std::move(identity)), capacity(maxima), family(contract),
          interestLimits(ml), limits(ql), fixedClients(detail::QueueAllocator<MuxClient>{detail::ownerScope(context)}),
          clients(detail::QueueAllocator<ClientOwner>{detail::ownerScope(context)}),
          offers(detail::QueueAllocator<collectors::StreamDelivery>{detail::ownerScope(context)}),
          sourcePayloads(detail::QueueAllocator<std::shared_ptr<const core::detail::SharedRecordPayload>>{
              detail::ownerScope(context)}),
          requests(detail::QueueAllocator<core::SubscriptionRequest>{detail::ownerScope(context)}),
          candidates(detail::QueueAllocator<std::shared_ptr<const detail::QueueRecord>>{detail::ownerScope(context)}),
          candidateWeights(detail::QueueAllocator<std::size_t>{detail::ownerScope(context)}),
          candidateCounts(detail::QueueAllocator<std::size_t>{detail::ownerScope(context)}),
          candidateFailure(detail::QueueAllocator<std::uint8_t>{detail::ownerScope(context)}),
          routeClients(detail::QueueAllocator<RouteClientCursor>{detail::ownerScope(context)}),
          routePins(detail::QueueAllocator<std::shared_ptr<detail::ClientPayloadLease>>{detail::ownerScope(context)}),
          resetDiscards(detail::QueueAllocator<std::size_t>{detail::ownerScope(context)}) {
    }

    /** Return current detached local epoch.
     * @return Fixed marker and scalar generation only.
     */
    QueueIdentity epoch() const noexcept {
        QueueIdentity result;
        result.origin_ = origin;
        result.generation_ = epochGeneration;

        return result;
    }

    /** Complete byte-profile scratch per offered row, including the strong planning pin. */
    static std::size_t routeScratchBytes(std::size_t clients) {
        return sum(sizeof(collectors::StreamDelivery),
                   sum(sizeof(std::shared_ptr<const core::detail::SharedRecordPayload>),
                       sum(sizeof(std::shared_ptr<detail::ClientPayloadLease>),
                           product(clients, sizeof(std::shared_ptr<const detail::QueueRecord>)))));
    }

    /** Price only backing that cannot retire while the current STREAM participants remain active. */
    std::size_t nativeStreamFloor(QueueWork &work) const {
        auto bytes = sum(ledger->permanentOwnerBytes.load(std::memory_order_acquire), epochFunding.size());
        spend(work, product(clients.size(), sum(clients.size(), 1)));

        for (std::size_t i = 0; i < clients.size(); ++i) {
            const auto &client = clients[i];

            if (!client || client->closing || client->sourceClosed) {
                continue;
            }

            const auto &budget = *client->budget;

            if (!budget.logical) {
                bytes = sum(bytes, budget.queueGrant.size());
                continue;
            }

            bytes = sum(bytes, budget.fixedControlBytes);
            bytes = sum(bytes, product(client->mapping.capacity(), sizeof(Mapping)));
            bytes =
                sum(bytes, sum(product(client->records.capacity(), sizeof(std::shared_ptr<const detail::QueueRecord>)),
                               sum(product(client->remaining.capacity(), sizeof(core::DeliveryProjectionMask)),
                                   product(client->selection.capacity(), sizeof(std::uint8_t)))));

            if (budget.logical->controlLane != ledger->lane.get()) {
                continue;
            }

            bool counted = false;

            for (std::size_t j = 0; j < i; ++j) {
                const auto &prior = clients[j];
                counted = counted || (prior && !prior->closing && !prior->sourceClosed &&
                                      prior->budget->logical == budget.logical);
            }

            if (!counted) {
                bytes = sum(bytes, *core::detail::qualifiedRecordControlBytes<detail::NativeConsumerBytes>());
            }
        }

        return bytes;
    }

    /** Fund physical offer-array retirement before acknowledging or discarding their borrowed source. */
    void preflightStreamScratchRetirement(QueueWork &work) const {
        const auto old =
            sum(product(offers.capacity(), sizeof(decltype(offers)::value_type)),
                sum(product(sourcePayloads.capacity(), sizeof(decltype(sourcePayloads)::value_type)),
                    sum(product(routePins.capacity(), sizeof(decltype(routePins)::value_type)),
                        sum(product(candidates.capacity(), sizeof(decltype(candidates)::value_type)),
                            sum(product(candidateCounts.capacity(), sizeof(decltype(candidateCounts)::value_type)),
                                product(routeClients.capacity(), sizeof(RouteClientCursor)))))));
        spend(work,
              sum(sum(offers.size(), sourcePayloads.size()),
                  sum(sum(routePins.size(), candidates.size()), sum(candidateCounts.size(), routeClients.size()))),
              0, 0, old);
    }

    /** Arrays cease owning storage before producer command gates can reopen. */
    void retireStreamScratch() noexcept {
        const auto release = [](auto &values) {
            std::remove_reference_t<decltype(values)> empty(values.get_allocator());
            values.swap(empty);
        };
        release(offers);
        release(sourcePayloads);
        release(routePins);
        release(candidates);
        release(candidateCounts);
        release(routeClients);
        limits.routeRecords = 0;
    }

    /** Prove whether an excluded client may lose any still-uncommitted selected source row.
     * @param client Exact current desired owner, retained until the borrowed offer retires.
     * @param committed Prefix already committed for this client, relative to the collector's current head.
     * @param work Explicit traversal and interest credits; refusal leaves source and client state unchanged.
     * @return False only after proving the whole remaining source has no current desired projection.
     */
    bool excludedStreamMaySelect(const Client &client, std::size_t committed, QueueWork &work) const {
        const auto desired = interest.clientEntries(client.interest);

        if (!desired)
            throw sourceFailure(desired.error());

        if (desired->empty())
            return false;

        struct Inspection {
            const State &owner;
            const Client &client;
            QueueWork &work;
            std::size_t committed;
            std::size_t visited = 0;
            bool selected = false;
        } inspection{*this, client, work, committed};

        const auto inspected = collectors::detail::StreamReplaceAccess::inspectPrefix(
            *stream, stream->queuedRecords(), &inspection,
            [](void *opaque, const protocol::LiveRecordView &record) {
                auto &inspection = *static_cast<Inspection *>(opaque);

                if (inspection.visited++ < inspection.committed || inspection.selected)
                    return;

                const core::RecordContext *context = &record.context;

                if (!context->valid()) {
                    spend(inspection.work, inspection.owner.contexts.size());

                    const auto found =
                        std::ranges::find(inspection.owner.contexts, record.localId, &detail::ContextEntry::id);

                    if (found == inspection.owner.contexts.end())
                        throw QueueError::INVALID_CONTEXT;

                    context = &found->context;
                }

                const auto selected = inspection.owner.interest.selectProjections(
                    inspection.client.interest, {*context, record.symbol}, {}, inspection.work.interest);

                if (!selected)
                    throw sourceFailure(selected.error());

                inspection.selected = selected->mask != 0;
            },
            work.stream);

        if (!inspected)
            throw sourceFailure(inspected.error());

        return inspection.selected;
    }

    /** Prepare a soft byte-work window only before an offer exists; source admission has no row-count ceiling. */
    bool prepareNativeStreamRoute(QueueWork &work) {
        preflightStreamScratchRetirement(work);
        retireStreamScratch();

        if (!stream->queuedRecords()) {
            limits.routeRecords = 0;

            return false;
        }

        const auto row = routeScratchBytes(clients.size());
        const auto directory = product(clients.size(), sum(sizeof(RouteClientCursor), sizeof(std::size_t)));
        const auto available = ledger->lane->capacity - ledger->lane->used.load(std::memory_order_relaxed);

        if (sum(nativeStreamFloor(work), sum(directory, row)) > ledger->lane->capacity) {
            throw QueueError::RESOURCE_LIMIT;
        }

        if (sum(directory, row) > available) {
            throw core::detail::RecordBlockError::WOULD_BLOCK;
        }

        // The offer must leave room for independently paid mixed-client rows and their first callback.
        // Standalone clients already own a complete physical queue grant.
        struct Price {
            State &owner;
            QueueWork &work;
            std::size_t available;
            std::size_t maximum = 0;
            std::size_t completedRows = 0;
            bool selected = false;
        } price{*this, work, available - directory - row};

        const auto quantum = std::max<std::size_t>(1, limits.resourcePolicy->routeWorkBytes / row);
        std::size_t pricedPrefix = quantum;

        try {
            const auto inspected = collectors::detail::StreamReplaceAccess::inspectPrefix(
                *stream, std::min(stream->queuedRecords(), quantum), &price,
                [](void *opaque, const protocol::LiveRecordView &record) {
                    auto &price = *static_cast<Price *>(opaque);
                    auto &owner = price.owner;
                    std::size_t actual = 0;
                    bool rowSelected = false;
                    const auto slotBytes = sum(sizeof(std::shared_ptr<const detail::QueueRecord>),
                                               sum(sizeof(core::DeliveryProjectionMask), sizeof(std::uint8_t)));

                    for (const auto &client : owner.clients) {
                        if (!client || client->closing || client->sourceClosed || !client->budget->logical) {
                            continue;
                        }

                        const auto selected = owner.interest.selectProjections(
                            client->interest, {record.context, record.symbol}, {}, price.work.interest);

                        if (!selected) {
                            throw sourceFailure(selected.error());
                        }

                        if (!selected->mask) {
                            continue;
                        }

                        rowSelected = true;

                        const auto legacy =
                            record.typedValues.empty() ? record.values : std::span<const std::int32_t>{};
                        const auto arena = recordArenaBytes(record.symbol, legacy, record.typedValues);
                        const auto &control = owner.ledger->controlBytes;
                        const auto copied = sum(control[static_cast<std::size_t>(detail::ControlKind::RECORD)], arena);
                        const auto callback =
                            sum(control[static_cast<std::size_t>(detail::ControlKind::BATCH)],
                                sum(sizeof(std::shared_ptr<const detail::QueueRecord>), sizeof(MuxRecordView)));
                        const auto delivery = sum(copied, callback);
                        const auto &budget = *client->budget;

                        // An impossible individual client is retired by routing; it cannot reject healthy siblings.
                        if (copied > budget.logical->records.capacity || callback > budget.logical->batches.capacity ||
                            sum(budget.fixedControlBytes, sum(product(client->mapping.size(), sizeof(Mapping)),
                                                              slotBytes)) > budget.fixedReservation) {
                            continue;
                        }

                        auto request = delivery;

                        if (client->size == client->records.size()) {
                            request = sum(request, product(sum(client->size, 1), slotBytes));
                        }

                        // A blocked participant cannot consume the margin needed by a reachable healthy sibling.
                        if (request <= price.available) {
                            actual = std::max(actual, request);
                        }
                    }

                    price.maximum = std::max(price.maximum, actual);
                    price.selected = price.selected || rowSelected;
                    ++price.completedRows;
                },
                work.stream);

            if (!inspected) {
                throw sourceFailure(inspected.error());
            }
        } catch (QueueFailure failure) {
            if (failure.error != QueueError::WORK_LIMIT || !price.completedRows)
                throw;

            // A completed price prefix can progress after lookup credits run out; the source suffix stays queued.
            pricedPrefix = std::min(quantum, price.completedRows);
        }

        const auto fitting = (available - directory) / sum(row, price.maximum);
        const auto window = price.selected && !price.maximum
                                ? std::size_t{1}
                                : std::min({stream->queuedRecords(), pricedPrefix, std::max<std::size_t>(1, fitting)});
        const auto cells = product(clients.size(), window);
        const auto bytes = sum(directory, product(window, row));
        spend(work, sum(product(window, 3), sum(cells, product(clients.size(), 2))), 0, 0, product(bytes, 2));
        core::detail::RecordByteReservation all(ledger->lane, bytes);

        struct Escrow {
            detail::ContextLedger &ledger;

            ~Escrow() {
                ledger.openingOwner = nullptr;
            }
        } escrow{*ledger};

        ledger->openingOwner = &all;
        decltype(offers) nextOffers(offers.get_allocator());
        decltype(sourcePayloads) nextPayloads(sourcePayloads.get_allocator());
        decltype(routePins) nextPins(routePins.get_allocator());
        decltype(candidates) nextCandidates(candidates.get_allocator());
        decltype(candidateCounts) nextCounts(candidateCounts.get_allocator());
        decltype(routeClients) nextClients(routeClients.get_allocator());
        nextOffers.resize(window);
        nextPayloads.resize(window);
        nextPins.resize(window);
        nextCandidates.resize(cells);
        nextCounts.resize(clients.size());
        nextClients.resize(clients.size());
        offers.swap(nextOffers);
        sourcePayloads.swap(nextPayloads);
        routePins.swap(nextPins);
        candidates.swap(nextCandidates);
        candidateCounts.swap(nextCounts);
        routeClients.swap(nextClients);
        limits.routeRecords = window;

        return true;
    }

    /** Resume producer commands only after the full STREAM source continuation was acknowledged or discarded. */
    void releaseStreamCommands() noexcept {
        for (const auto &client : clients) {
            if (client) {
                client->port->streamRouting.store(false, std::memory_order_release);
            }
        }
    }

    /** Complete fixed/control and physical-link requests, independent of payload length or source work quantum. */
    static detail::QueueClientStorageGeometry clientStorage(std::size_t contexts, std::size_t interestEntries,
                                                            const ClientLimits &limits, bool stream,
                                                            const auto &layout) {
        const auto control = [&](detail::ControlKind kind) {
            return layout[static_cast<std::size_t>(kind)];
        };
        auto fixed = sum(sizeof(Client), sum(sizeof(detail::ClientBudget), control(detail::ControlKind::PORT)));
        fixed = sum(fixed, product(contexts, sizeof(core::RecordContext)));
        fixed = sum(fixed, product(interestEntries, sizeof(Mapping)));
        fixed = sum(fixed, product(limits.commandSlots,
                                   sum(sizeof(detail::QueueCommand),
                                       sum(product(limits.commandEntries, sum(sizeof(core::SubscriptionRequest),
                                                                              sizeof(core::SubscriptionKey))),
                                           product(limits.commandSymbolUnits, sizeof(char16_t))))));
        fixed = sum(fixed, product(limits.resultSlots, sum(control(detail::ControlKind::COMPLETION),
                                                           sizeof(std::shared_ptr<detail::QueueCompletion>))));
        const auto range = stream && limits.compactRecordArena ? sizeof(detail::StreamRange) : 0;
        const auto slot = sum(range, sum(sizeof(std::shared_ptr<const detail::QueueRecord>),
                                         sum(sizeof(std::uint8_t), sizeof(core::DeliveryProjectionMask))));
        const auto minimum =
            std::min(control(detail::ControlKind::RECORD),
                     sum(control(detail::ControlKind::STREAM_RUN),
                         sum(sizeof(detail::PublisherStreamRow), sizeof(std::shared_ptr<detail::ClientPayloadLease>))));

        return {fixed,
                slot,
                minimum,
                control(detail::ControlKind::RECORD),
                control(detail::ControlKind::STREAM_RUN),
                control(detail::ControlKind::BATCH),
                sizeof(MuxRecordView),
                sizeof(detail::StreamRange),
                sizeof(detail::PublisherStreamRow)};
    }

    /** Create only the currently necessary family owner. Registration, mapping and FIFO backing are admitted
     * when their actual consumers exist. Old queues keep independent stop gates against the common lane.
     */
    static StateOwner createFamily(const collectors::detail::NativeFamilyCatalog &catalog,
                                   const detail::NativeLaneByteDomains &lane, core::SubscriptionFamily family,
                                   QueueByteResourcePolicy quanta, core::SubscriptionSelectorPolicy selector,
                                   QueueWork &work, core::detail::RecordBlockError *pressure) {
        if (!catalog.origin.schema || !catalog.input || !lane.queue ||
            !collectors::detail::validNativeCollectorDomains(lane.collector) || !quanta.routeWorkBytes ||
            !quanta.cleanupWorkBytes) {
            throw QueueError::INVALID_CONFIGURATION;
        }

        const auto shape = detail::nativeControlLayout();
        const auto &schema = *catalog.origin.schema;
        const auto wrapper = family == core::SubscriptionFamily::STREAM   ? sizeof(collectors::StreamCollector)
                             : family == core::SubscriptionFamily::TICKER ? sizeof(collectors::TickerCollector)
                                                                          : sizeof(collectors::HistoryCollector);
        const auto contextsBytes = product(schema.records().size(), sizeof(detail::ContextEntry));
        const auto root = shape[static_cast<std::size_t>(detail::ControlKind::ORIGIN)];
        const auto fixed =
            sum(sum(sizeof(State), sizeof(detail::ContextLedger)), sum(wrapper, sum(root, contextsBytes)));
        spend(work, sum(schema.records().size(), 4), 0, 0, fixed);
        const auto viewBytes = core::detail::SubscriptionStateAccess::emptyIndexBytes(schema);

        if (!viewBytes) {
            throw QueueError::INVALID_CONFIGURATION;
        }

        auto opening = detail::NativeQueueLane::open(lane.queue, schema, fixed);
        auto mux = detail::MuxStateAccess::createFunded(catalog.origin.schema, family, lane.collector.index,
                                                        work.interest, selector, pressure);

        if (!mux) {
            throw sourceFailure(mux.error());
        }

        auto ledger = detail::ContextLease::adopt(new detail::ContextLedger);
        ledger->lane = lane.queue;
        ledger->provenanceBytes = core::detail::FundedSchemaFactory::identityBytes(schema);
        ledger->provenance = std::move(opening.context);
        ledger->bootstrap = std::move(opening.fixed);
        (void)ledger->bootstrap.transferToAllocator(sizeof(detail::ContextLedger));
        ledger->building = true;
        ledger->fixedCapacity = fixed;
        ledger->permanentOwnerBytes.store(sum(fixed, ledger->provenanceBytes), std::memory_order_relaxed);
        ledger->controlBytes = shape;
        auto &limits = ledger->limits;
        const auto room = lane.queue->capacity;
        limits.resourcePolicy = quanta;
        limits.residentBytes = room;
        limits.batchBytes = room;
        limits.recordBytes = room;
        limits.batchRecords = room / sizeof(MuxRecordView);
        limits.cleanupRecords =
            std::max<std::size_t>(1, quanta.cleanupWorkBytes / sizeof(std::shared_ptr<const detail::QueueRecord>));
        limits.clients = room / sizeof(Client);
        limits.dataItems = room / sizeof(std::shared_ptr<const detail::QueueRecord>);
        limits.batchOwners = room / shape[static_cast<std::size_t>(detail::ControlKind::BATCH)];
        limits.commandSlots = room / sizeof(detail::QueueCommand);
        limits.resultSlots = room / shape[static_cast<std::size_t>(detail::ControlKind::COMPLETION)];
        limits.controlSlots = product(limits.clients, 2);
        const QueueCapacity capacity{sum(room, lane.queueControlBytes),
                                     sum(lane.collector.index->capacity, lane.controlBytes),
                                     sum(lane.collector.resident->capacity, lane.controlBytes),
                                     limits.clients,
                                     {}};
        detail::QueueAllocator<State> allocator{detail::ownerScope(ledger)};
        auto *raw = allocator.allocate(1);
        try {
            std::construct_at(raw, ledger, std::move(*mux), family, MuxLimits{}, limits, schema.identity(), capacity);
        } catch (...) {
            allocator.deallocate(raw, 1);
            throw;
        }
        StateOwner result(raw);
        result->viewIndexBytes = family == core::SubscriptionFamily::STREAM ? 0 : *viewBytes;
        result->contexts.reserve(schema.records().size());

        for (const auto &record : schema.records()) {
            result->contexts.push_back({record.id, schema.recordContext(record.id)});
        }

        result->origin = detail::shared<detail::QueueOrigin>(detail::ownerScope(ledger, detail::AllocationTag::ORIGIN));

        return result;
    }

    /** Reserve complete fixed owner backing before allocating arrays.
     * @param local Valid input schema.
     * @param contract Immutable family.
     * @param ml Actual desired maxima.
     * @param ql Aggregate capacities.
     * @param work Initialization/cleanup credits.
     * @param capacity Original enforced byte and desired-state capacities.
     * @return Prepared unique state or typed exception.
     */
    static StateOwner create(const core::LocalSchema &local, core::SubscriptionFamily contract, MuxLimits ml,
                             QueueLimits ql, QueueWork &work, QueueCapacity capacity,
                             core::SubscriptionSelectorPolicy policy = core::SubscriptionSelectorPolicy::EXACT_ONLY) {
        const auto shape = detail::controlLayout();
        detail::IndexRequest indexHead;

        if (ql.resourcePolicy) {
            requirePolicySetting(contract == core::SubscriptionFamily::STREAM, QueueResourceSetting::SOURCE_POLICY);
            requirePolicySetting(!ql.sourceRecords, QueueResourceSetting::SOURCE_RECORDS);
            requirePolicySetting(!ql.routeRecords, QueueResourceSetting::ROUTE_RECORDS);
            requirePolicySetting(!ql.batchRecords, QueueResourceSetting::BATCH_RECORDS);
            requirePolicySetting(!ql.cleanupRecords, QueueResourceSetting::CLEANUP_RECORDS);
            requirePolicySetting(!ql.dataItems, QueueResourceSetting::DATA_ITEMS);
            requirePolicySetting(!ql.batchOwners, QueueResourceSetting::BATCH_OWNERS);
            requirePolicySetting(ql.resourcePolicy->routeWorkBytes != 0, QueueResourceSetting::ROUTE_WORK_BYTES);
            requirePolicySetting(ql.resourcePolicy->cleanupWorkBytes != 0, QueueResourceSetting::CLEANUP_WORK_BYTES);
            const auto routeSlot = routeScratchBytes(ql.clients);
            ql.routeRecords = std::max<std::size_t>(1, ql.resourcePolicy->routeWorkBytes / routeSlot);
            ql.cleanupRecords =
                std::max<std::size_t>(1, ql.resourcePolicy->cleanupWorkBytes / sizeof(detail::StreamRange));
            const auto control = shape[static_cast<std::size_t>(detail::ControlKind::BATCH)];

            if (ql.batchBytes <= control)
                throw QueueError::INVALID_CONFIGURATION;

            ql.batchRecords = (ql.batchBytes - control) / sizeof(MuxRecordView);
            ql.batchOwners = ql.batchBytes / control;
            // This aggregate counter bounds paid slot representation only; it no longer limits retained records.
            ql.dataItems = ql.residentBytes / sizeof(std::shared_ptr<const detail::QueueRecord>);
            indexHead = detail::PayloadIndex::emptyRequest();
        }

        if (!ql.routeRecords || !ql.batchRecords || !ql.cleanupRecords ||
            (!ql.resourcePolicy && ql.routeRecords > ql.sourceRecords) || ml.clients < ql.clients)
            throw QueueError::INVALID_CONFIGURATION;

        const auto cells = product(ql.clients, ql.routeRecords);
        auto fixed = sum(sizeof(State), sum(sizeof(detail::ContextLedger),
                                            shape[static_cast<std::size_t>(detail::ControlKind::ORIGIN)]));
        fixed = sum(fixed, product(local.records().size(), sizeof(detail::ContextEntry)));
        fixed = sum(fixed, product(ql.clients, sum(sum(sizeof(ClientOwner), product(sizeof(std::size_t), 3)),
                                                   sum(sizeof(std::uint8_t), sizeof(MuxClient)))));
        fixed = sum(fixed, product(ql.routeRecords, sizeof(collectors::StreamDelivery)));
        fixed = sum(fixed, product(ql.routeRecords, sizeof(std::shared_ptr<const core::detail::SharedRecordPayload>)));
        fixed = sum(fixed, product(ml.entries, sizeof(core::SubscriptionRequest)));
        fixed = sum(fixed, product(cells, sizeof(std::shared_ptr<const detail::QueueRecord>)));

        if (ql.resourcePolicy) {
            fixed = sum(fixed, product(ql.clients, sizeof(RouteClientCursor)));
            fixed = sum(fixed, product(ql.routeRecords, sizeof(std::shared_ptr<detail::ClientPayloadLease>)));
            fixed = sum(fixed, sum(sizeof(detail::PayloadIndex), product(2, indexHead.bytes)));
        }

        fixed = sum(fixed, contract == core::SubscriptionFamily::STREAM
                               ? sizeof(collectors::StreamCollector)
                               : (contract == core::SubscriptionFamily::TICKER ? sizeof(collectors::TickerCollector)
                                                                               : sizeof(collectors::HistoryCollector)));
        bound(fixed, ql.residentBytes);
        const auto slots = sum(sum(product(ql.clients, ql.resourcePolicy ? 6 : 5), cells),
                               sum(sum(product(ql.routeRecords, ql.resourcePolicy ? 2 : 1), ml.entries),
                                   product(local.records().size(), local.records().size())));
        // The byte index adds its state, two empty maps, their actual heads and the no-backing node probe.
        const auto indexObjects = ql.resourcePolicy ? sum(4, indexHead.bytes ? 2 : 0) : 0;
        spend(work, sum(product(sum(slots, indexObjects), 2), 9), 0, 0, product(fixed, 2));
        auto mux = MuxState::create(local, contract, ml, work.interest, policy);

        if (!mux)
            throw sourceFailure(mux.error());

        auto ledger = detail::ContextLease::adopt(new detail::ContextLedger);
        ledger->limits = ql;
        ledger->controlBytes = shape;
        ledger->fixedCapacity = fixed;

        if (ql.resourcePolicy)
            ledger->payloadIndex = detail::makePayloadIndex(ledger, indexHead);

        detail::QueueAllocator<State> allocator{detail::ownerScope(ledger)};
        auto *raw = allocator.allocate(1);
        try {
            std::construct_at(raw, ledger, std::move(*mux), contract, ml, ql, local.identity(), capacity);
        } catch (...) {
            allocator.deallocate(raw, 1);
            throw;
        }
        StateOwner result(raw);
        result->contexts.reserve(local.records().size());

        for (const auto &record : local.records())
            result->contexts.push_back({record.id, local.recordContext(record.id)});

        result->origin = detail::shared<detail::QueueOrigin>(detail::ownerScope(ledger, detail::AllocationTag::ORIGIN));
        result->clients.resize(ql.clients);
        result->fixedClients.reserve(ql.clients);

        for (std::size_t i = 0; i < ql.clients; ++i) {
            auto client = result->interest.createClient(work.interest);

            if (!client)
                throw sourceFailure(client.error());

            result->fixedClients.push_back(std::move(*client));
        }

        result->offers.resize(ql.routeRecords);
        result->sourcePayloads.resize(ql.routeRecords);
        result->requests.resize(ml.entries);
        result->candidates.resize(cells);
        result->candidateCounts.resize(ql.clients);
        result->candidateWeights.resize(ql.clients);
        result->candidateFailure.resize(ql.clients);

        if (ql.resourcePolicy) {
            result->routeClients.resize(ql.clients);
            result->routePins.resize(ql.routeRecords);
        }

        result->resetDiscards.resize(ql.clients);

        return result;
    } /** Validate worst-case derived desired capacity without private-size guesses.
       * @param dl Actual source core desired limits.
       */

    void checkDesired(core::SubscriptionLimits dl) const {
        const auto entries =
            family == core::SubscriptionFamily::STREAM ? interestLimits.aggregateEntries : interestLimits.entries;

        if (dl.schemaRecords < contexts.size() || dl.entries < entries || dl.symbolUnits < interestLimits.symbolUnits ||
            dl.totalSymbolUnits < interestLimits.totalSymbolUnits || dl.peakEntries < product(entries, 2) ||
            dl.peakSymbolUnits < product(interestLimits.totalSymbolUnits, 2) || dl.commandEntries < entries) {
            throw QueueError::INVALID_CONFIGURATION;
        }
    }

    /** Check client origin without touching source state.
     * @param handle Public registration lease.
     * @return Current retained client, or null for foreign/retired.
     */
    Client *client(const MuxHandle &handle) const noexcept {
        if (!handle.port_ || handle.port_->origin != origin || handle.port_->slot >= clients.size()) {
            return nullptr;
        }

        auto *result = clients[handle.port_->slot].get();

        return result && result->port == handle.port_ ? result : nullptr;
    }

    /** Copy a current detached resource snapshot.
     * @param c Registration owner.
     * @return Known individual backing and occupancy.
     */
    ClientResources resources(const Client &c) const noexcept {
        ClientResources r;
        auto &p = *c.port;
        auto &b = *p.budget;
        r.state = p.state.load();
        r.paused = c.paused;
        r.fixedReservationBytes = b.logical ? b.fixedLive.load() : b.fixedReservation;
        r.queuedRecords = c.size + c.streamRange.count;
        r.recordOwners = b.records.load();
        r.recordBytes = b.recordBytes.load();
        r.batchOwners = b.batches.load();
        r.batchBytes = b.batchBytes.load();
        r.bytePolicy = b.context->limits.resourcePolicy.has_value();
        r.metadataByteCapacity = r.bytePolicy ? b.limits.metadataBytes : b.fixedReservation;
        r.fixedControlBytes = b.fixedControlBytes;
        r.dataMetadataByteCapacity = r.metadataByteCapacity - b.fixedControlBytes;
        r.dataMetadataBackingBytes = b.dataMetadataBytes;
        r.queueSlots = b.limits.dataItems;
        r.recordByteCapacity = b.limits.recordBytes;
        r.batchByteCapacity = b.limits.batchBytes;
        r.callbackByteWindow = b.limits.batchRecordBytes;
        std::lock_guard lock(p.mutex);
        r.resetPending = p.notice.has_value();
        r.queuedCommands = p.size;
        r.resultSlotsInUse = b.results.load(std::memory_order_relaxed);
        r.controlSlots = 2;

        for (const auto &slot : p.results) {
            if (slot.use_count() > 1) {
                ++r.resultSlotsInUse;
            }
        }

        return r;
    }

    /** Preserve primary non-cancellation failure and close callback admission.
     * @param c Affected registration.
     * @param failure Actual local/source cause.
     */
    void fail(Client &c, QueueFailure failure) noexcept {
        if (!c.primary) {
            c.primary = failure;
            count(failedRegistrations, 1, counts.saturated);
        } else if (!c.secondary) {
            c.secondary = failure;
        }

        if (!primary)
            primary = failure;
        else if (!secondary)
            secondary = failure;

        hadGap = true;
        c.hadGap = true;
        c.epochGap = true;
        c.closing = true;
        c.stopMode = 2;
        c.port->state = QueueClientState::CLOSING;
        stop(*c.port, 2);
    }

    /** Mark a shared source failure without allocating or invoking callbacks.
     * @param failure Preserved actual cause.
     */
    void failAll(QueueFailure failure) noexcept {
        if (!primary)
            primary = failure;
        else if (!secondary)
            secondary = failure;

        hadGap = true;
        ledger->stop = 2;

        for (auto &c : clients) {
            if (c && c->port->state.load() != QueueClientState::TERMINAL) {
                fail(*c, failure);
            }
        }

        state = QueueState::CLOSING;
        stopMode = 2;
    }

    /** Publish a registration's current externally visible phase.
     * @param c Current registration.
     */
    void publishState(Client &c) noexcept {
        if (c.closing) {
            c.port->state = QueueClientState::CLOSING;
        } else if (reset.phase != ResetPhase::NONE || c.port->advertisedNotice.load()) {
            c.port->state = QueueClientState::RESET_PENDING;
        } else if (c.sync) {
            c.port->state = QueueClientState::SYNC_PENDING;
        } else {
            c.port->state = c.paused ? QueueClientState::PAUSED : QueueClientState::ACTIVE;
        }
    }

    /** Publish a successful source mapping for its captured logical command.
     * @param c Registration whose actual mapping transaction committed.
     */
    void publishMapping(Client &c) noexcept {
        if (!c.statistics)
            return;

        std::lock_guard lock(c.statistics->mutex);
        auto &s = c.statistics->value;
        s.activeSelectors = c.candidateLogicalSelectors;
        s.activeDesiredRevision = c.candidateLogicalRevision;
        s.observedAt = std::chrono::steady_clock::now();

        if (c.historyReplay && c.historyReplayCommitted) {
            c.statistics->historyReplayRequired = false;
            c.historyReplay = false;
            c.historyReplayCommitted = false;
        }
    }

    /** Clear qualification when the actual mapping is cleared or its source resets.
     * @param c Registration with no complete currently applied mapping.
     */
    void clearMappingStatistics(Client &c) noexcept {
        core::detail::updateDelivery(c.statistics, [](auto &s) {
            s.activeSelectors = 0;
            s.activeDesiredRevision.reset();
        });
    }

    /** Current exact source mapping, without raw HISTORY time filtering.
     * @param c Registration.
     * @param key Actual projected exact key.
     * @param work Complete lookup allowance.
     * @return Paired current mapping or null for a retired/unrequested projection.
     */
    Mapping *mapping(Client &c, core::SubscriptionKey key, QueueWork &work) {
        if (ledger->lane && ticker) {
            const auto *desired = ticker->desired(c.ticker);

            if (!desired)
                return nullptr;

            const auto entries = desired->entries();
            const auto comparisons = std::bit_width(entries.size());
            // One fixed provenance check precedes the bounded key comparisons.
            spend(work, sum(comparisons, 1), 0, product(product(key.symbol.size(), comparisons), 2));
            const auto *entry = core::detail::SubscriptionStateAccess::find(*desired, key);

            if (!entry)
                return nullptr;

            const auto position = static_cast<std::size_t>(entry - entries.data());

            if (position >= c.mappingCount)
                return nullptr;

            auto &m = c.mapping[position];
            auto current = interest.isCurrent(c.interest, m.mux, work.interest);

            if (!current)
                throw sourceFailure(current.error());

            return *current ? &m : nullptr;
        }

        spend(work, c.mappingCount, 0, product(c.mappingCount, key.symbol.size()));

        for (std::size_t i = 0; i < c.mappingCount; ++i) {
            auto &m = c.mapping[i];

            if (m.key.selector == key.selector && m.key.context.matches(key.context) && m.key.symbol == key.symbol) {
                auto current = interest.isCurrent(c.interest, m.mux, work.interest);

                if (!current) {
                    throw sourceFailure(current.error());
                }

                return *current ? &m : nullptr;
            }
        }

        return nullptr;
    }

    /** Retire only withdrawn original FIFO bits, independently of physical-link retention or callback pause.
     * @param c Actual owner registration.
     * @param work Complete read-only query and fixed scratch/commit allowance.
     * @return Success or typed refusal before any weight is retired.
     */
    std::expected<void, QueueFailure> pruneQueuedProjections(Client &c, QueueWork &work) {
        // Prepay both the scratch-selection pass and its later commit before touching either FIFO.
        spend(work, product(sum(c.size, c.streamRange.size), 2), 0, 0,
              sum(product(c.size, sizeof(core::DeliveryProjectionMask)),
                  product(c.streamRange.size, product(sizeof(detail::StreamRange), 2))));

        for (std::size_t i = 0; i < c.streamRange.size; ++i) {
            auto &range = c.streamRange.at(i);
            const auto current =
                interest.currentProjectionMask(c.interest, range.owner->common.projections, work.interest);

            if (!current)
                return std::unexpected(sourceFailure(current.error()));

            range.selection = *current & range.remaining;
        }

        for (std::size_t i = 0; i < c.size; ++i) {
            const auto slot = (c.head + i) % c.records.size();
            const auto current =
                interest.currentProjectionMask(c.interest, c.records[slot]->view.projections, work.interest);

            if (!current) {
                return std::unexpected(sourceFailure(current.error()));
            }

            c.selection[i] = static_cast<std::uint8_t>(*current & c.remaining[slot]);
        }

        std::size_t removed = 0;

        for (std::size_t i = 0; i < c.streamRange.size; ++i) {
            auto &range = c.streamRange.at(i);
            removed += range.count * (std::popcount(range.remaining) - std::popcount(range.selection));
            range.remaining = range.selection;
        }

        for (std::size_t i = 0; i < c.size; ++i) {
            const auto slot = (c.head + i) % c.records.size();
            removed +=
                static_cast<std::size_t>(std::popcount(c.remaining[slot])) -
                static_cast<std::size_t>(std::popcount(static_cast<core::DeliveryProjectionMask>(c.selection[i])));
            c.remaining[slot] = c.selection[i];
        }

        core::detail::updateDelivery(c.statistics, [&](auto &s) {
            s.pendingEvents -= removed;
            s.discardedEvents.add(removed);
        });

        return {};
    }

    /** Publish local failures only after the shared HISTORY collector commits the complete source frame. */
    void failHistoryViews() noexcept {
        for (auto &c : clients) {
            if (c && !c->closing && history->viewState(c->history) == collectors::HistoryViewState::FAILED) {
                const auto failure = history->viewFailure(c->history);
                fail(*c, {QueueError::RESOURCE_LIMIT,
                          failure ? std::optional<QueueSourceError>{failure->cause} : std::nullopt});

                if (failure) {
                    count(c->counts.discarded, failure->pendingItemsDiscarded, c->counts.saturated);
                    count(counts.discarded, failure->pendingItemsDiscarded, counts.saturated);
                    c->unknownEligibility = failure->initialIncomplete || failure->unknownFollowingLoss;
                }
            }
        }
    }

    /** Stage before the source relinquishes ownership. Temporary refusal lets the scheduler drain older data. */
    void stageFamily(protocol::LiveEvent &event, QueueWork &work) {
        core::detail::RecordBlockError pressure = core::detail::RecordBlockError::INVALID_RANGE;
        std::optional<QueueFailure> rejected;

        if (stream) {
            const auto staged =
                collectors::detail::StreamReplaceAccess::stage(*stream, std::move(event), work.stream, &pressure);

            if (!staged) {
                if (staged.error() == collectors::StreamError::ALLOCATION_FAILURE) {
                    throw QueueError::ALLOCATION_FAILURE;
                }

                rejected = sourceFailure(staged.error());
            } else {
                pendingRecords = stream->queuedRecords();
                pendingPhase = pendingRecords ? Pending::ROUTING : Pending::NONE;
            }
        } else if (ticker) {
            const auto staged =
                collectors::detail::TickerCollectorAccess::stage(*ticker, std::move(event), work.ticker, &pressure);

            if (!staged) {
                if (staged.error() == collectors::TickerError::ALLOCATION_FAILURE) {
                    throw QueueError::ALLOCATION_FAILURE;
                }

                rejected = sourceFailure(staged.error());
            }
        } else {
            const auto staged =
                collectors::detail::HistoryReplaceAccess::stage(*history, std::move(event), work.history, &pressure);

            if (!staged) {
                if (staged.error().error == collectors::HistoryError::ALLOCATION_FAILURE) {
                    throw QueueError::ALLOCATION_FAILURE;
                }

                rejected = sourceFailure(staged.error().error);
            } else {
                failHistoryViews();
            }
        }

        if (rejected) {
            if (pressure == core::detail::RecordBlockError::WOULD_BLOCK) {
                throw QueueError::BUSY;
            }

            if (rejected->error != QueueError::WORK_LIMIT) {
                failAll(*rejected);
            }

            throw *rejected;
        }
    }

    /** Release a sole pending event only after complete current conservative disposal preflight.
     * @param work Remaining caller work.
     * @param discarded Whether this is explicit loss rather than zero-selection/control release.
     */
    void releasePending(QueueWork &work, bool discarded) {
        if (discarded)
            spend(work, clients.size(), 0, 0, sum(sizeof(QueueCounts), product(clients.size(), sizeof(Client))));

        auto gap = [this](std::size_t records) {
            if (!records)
                return;

            hadGap = true;
            unknownEligibility = true;

            for (auto &c : clients) {
                if (c && c->port->state.load() != QueueClientState::TERMINAL) {
                    c->hadGap = true;
                    c->epochGap = true;
                    c->unknownEligibility = true;
                }
            }
        };

        if (stream && pendingPhase == Pending::ROUTING) {
            if (ledger->lane) {
                preflightStreamScratchRetirement(work);
            }

            // Retained pure roots can become the final backing owners after collector discard.
            // Fund that cleanup before invalidating the borrowed offer, including a WORK_LIMIT retry.
            if (routeOffer.active) {
                std::size_t bytes = 0;

                if (!routeOffer.range)
                    for (auto i = routeOffer.consumed; i < routeOffer.count; ++i)
                        if (sourcePayloads[i])
                            bytes = sum(bytes, sourcePayloads[i]->residentBytes());

                spend(work, routeOffer.count - routeOffer.consumed, 0, 0, bytes);
            }

            auto dropped = stream->discard(work.stream);

            if (!dropped) {
                if (dropped.error() == collectors::StreamError::WORK_LIMIT)
                    throw QueueError::WORK_LIMIT;

                throw sourceFailure(dropped.error());
            }

            if (routeOffer.active) {
                if (!routeOffer.range)
                    for (auto i = routeOffer.consumed; i < routeOffer.count; ++i) {
                        offers[i] = {};
                        sourcePayloads[i].reset();
                    }

                routeOffer = {};
            }

            if (discarded) {
                count(counts.sourceRecordsDiscarded, *dropped, counts.saturated);
                gap(*dropped);
            }

            pending.reset();
            pendingRecords = 0;
            pendingPhase = Pending::NONE;

            if (ledger->lane) {
                retireStreamScratch();
            }

            releaseStreamCommands();

            return;
        }

        if (!pending) {
            pendingPhase = Pending::NONE;

            return;
        }

        spend(work, sum(pendingRecords, 1), 0, 0, sum(pending->releaseBytes(), sizeof(protocol::LiveEvent)));

        if (discarded) {
            count(counts.sourceRecordsDiscarded, pendingRecords, counts.saturated);
            gap(pendingRecords);

            if (reset.phase != ResetPhase::NONE) {
                ++reset.discardedPendingFrames;
                reset.discardedPendingRecords = sum(reset.discardedPendingRecords, pendingRecords);
                reset.unknownEligibility = reset.unknownEligibility || pendingRecords != 0;
            }
        }

        pending.reset();
        pendingRecords = 0;
        pendingPhase = Pending::NONE;
    }

    /** Build one immutable exact record with prepaid bounded eventual detached disposal.
     * @tparam Field Exact source generic field-view type.
     * @param c Target registration.
     * @param key Exact actual source key.
     * @param time Optional full raw indexed identity.
     * @param flags Produced delivery flags.
     * @param legacy Actual compact-only values.
     * @param fields Actual tagged generic values.
     * @param projections Captured physical and per-bit authoritative activations.
     * @param sourceRevision Actual collector admission revision.
     * @param raw Optional true raw provenance.
     * @param trigger Optional actual HISTORY trigger.
     * @param work Copy/initialization/disposal credits.
     * @param retainedInitial Actual cached INITIAL constructed in retained-cache progress, never a retagged FIFO.
     * @param versionDefault Explicit TICKER version-default projection.
     * @param aggregationSnapshot Initial collector projection eligible during a local aggregation interval.
     * @return Unpublished complete detached candidate.
     */
    template <class Field>
    std::shared_ptr<const detail::QueueRecord>
    record(Client &c, core::SubscriptionKey key, std::optional<std::int64_t> time, std::int32_t flags,
           std::span<const std::int32_t> legacy, std::span<const Field> fields,
           core::CapturedDeliveryProjections<MuxMembership> projections, std::uint64_t sourceRevision,
           std::optional<RawSourceMetadata> raw, std::optional<collectors::HistorySourceMetadata> trigger,
           QueueWork &work, bool retainedInitial = false, bool versionDefault = false, bool aggregationSnapshot = false,
           std::shared_ptr<detail::RecordSlab> slab = {}, std::shared_ptr<detail::ClientPayloadLease> shared = {},
           const core::detail::SharedRecordPayload *sharedRow = nullptr) {
        auto &l = c.port->budget->limits;

        if (!core::validDeliveryProjectionMask(projections.mask)) {
            throw QueueError::INVALID_CONFIGURATION;
        }

        const auto fieldCount = sum(legacy.size(), fields.size());
        std::size_t units = 0, bytes = 0;
        spend(work, 1, product(fields.size(), 2));

        for (const auto &f : fields) {
            if (f.units) {
                units = sum(units, f.units->size());
            }

            if (f.bytes) {
                bytes = sum(bytes, f.bytes->size());
            }
        }

        bound(fieldCount, l.recordFields);
        bound(key.symbol.size(), l.recordSymbolUnits);
        bound(units, l.recordFieldUnits);
        bound(bytes, l.recordByteUnits);
        const auto required = recordArenaBytes(key.symbol, legacy, fields);
        bound(required, l.recordArenaBytes);
        const auto arenaBytes = shared ? (sharedRow->selectionSensitive() ? required : sharedRow->payloadBytes())
                                : l.compactRecordArena ? required
                                                       : l.recordArenaBytes;
        const auto charge = sum(
            c.port->budget->context->controlBytes[static_cast<std::size_t>(detail::ControlKind::RECORD)], arenaBytes);
        bound(charge, l.recordBytes);

        if (ledger->lane && charge > l.recordBytes - c.budget->recordBytes.load(std::memory_order_relaxed)) {
            throw core::detail::RecordBlockError::WOULD_BLOCK;
        }

        spend(work, sum(fieldCount, 4), product(fieldCount, 2), product(sum(units, key.symbol.size()), 3),
              sum(product(charge, 3), product(bytes, 2)));
        auto out = detail::shared<detail::QueueRecord>(
            detail::clientScope(c.port->budget, detail::AllocationTag::RECORD, slab), c.port->budget, retainedInitial,
            aggregationSnapshot);
        out->arenaSize = arenaBytes;
        out->slab = slab.get();

        if (shared) {
            if (!legacy.empty())
                throw QueueError::INVALID_CONFIGURATION;

            out->sharedPayload = shared;
        } else {
            const auto arenaScope = detail::clientScope(c.port->budget, detail::AllocationTag::ARENA, std::move(slab));
            auto *memory = detail::QueueAllocator<std::byte>{arenaScope}.allocate(arenaBytes);
            out->arena = {memory, detail::BlockDelete<std::byte>{arenaScope, arenaBytes, false}};
        }

        RecordArena arena{out->arena.get(), arenaBytes};
        out->view.family = family;
        out->view.context = key.context;
        out->view.symbol = shared ? sharedRow->symbol() : arena.text(key.symbol);
        out->view.rawTime = time;
        out->view.eventFlags = flags;
        out->view.membership = projections.physical;
        out->view.projections = std::move(projections);
        out->view.revision = c.desiredRevision;
        out->view.admissionRevision = sourceRevision;
        out->view.epoch = epoch();
        out->view.source = raw;
        out->view.trigger = trigger;
        out->view.versionDefault = versionDefault;

        if (shared) {
            out->view.values = {};
            out->view.typedValues = sharedRow->fields();

            return out;
        }

        auto *scalars = arena.take<std::int32_t>(legacy.size());
        std::copy(legacy.begin(), legacy.end(), scalars);
        out->view.values = {scalars, legacy.size()};
        auto *values = arena.take<MuxFieldValueView>(fields.size());

        for (std::size_t i = 0; i < fields.size(); ++i) {
            const auto &f = fields[i];
            std::optional<std::u16string_view> copiedUnits;
            std::optional<std::span<const std::byte>> copiedBytes;

            if (f.units) {
                copiedUnits = arena.text(*f.units);
            }

            if (f.bytes) {
                auto *target = arena.take<std::byte>(f.bytes->size());
                std::copy(f.bytes->begin(), f.bytes->end(), target);
                copiedBytes = std::span<const std::byte>(target, f.bytes->size());
            }

            std::construct_at(values + i, MuxFieldValueView{f.type, f.raw, copiedUnits, copiedBytes});
        }

        out->view.typedValues = {values, fields.size()};

        return out;
    }

    /** Pool a homogeneous compact STREAM group without changing per-record reference counts.
     * A group with different keys keeps independent allocations: it may select only a small suffix.
     * Tight quotas likewise keep the old path instead of failing due to slab alignment overhead.
     */
    std::shared_ptr<detail::RecordSlab> streamSlab(Client &client, std::span<const collectors::StreamDelivery> rows,
                                                   QueueWork &work, bool metadataOnly = false) {
        const auto &budget = *client.port->budget;
        const auto &limits = budget.limits;

        if (!limits.compactRecordArena || rows.size() < 2 ||
            rows.size() > budget.recordCountMaximum - budget.records.load())
            return {};

        std::size_t bytes = 0;
        const auto &first = *rows.front().record;
        const auto control = budget.context->controlBytes[static_cast<std::size_t>(detail::ControlKind::RECORD)];
        constexpr auto ALIGNMENT = alignof(std::max_align_t);

        for (const auto &offer : rows) {
            const auto &row = *offer.record;
            spend(work, 1, row.typedValues.size(), sum(first.symbol.size(), row.symbol.size()));

            if (!row.context.matches(first.context) || row.symbol != first.symbol)
                return {};

            const auto arena =
                metadataOnly ? std::size_t{0} : recordArenaBytes(row.symbol, row.values, row.typedValues);

            if (arena > limits.recordArenaBytes)
                return {};

            bytes = sum(sum(bytes, ALIGNMENT - 1) & ~(ALIGNMENT - 1), control);

            // Every payload arena must itself start at maximal alignment for its typed views.
            if (!metadataOnly)
                bytes = sum(sum(bytes, ALIGNMENT - 1) & ~(ALIGNMENT - 1), arena);
        }

        const auto overhead = budget.context->controlBytes[static_cast<std::size_t>(detail::ControlKind::SLAB)];

        if (sum(bytes, overhead) > limits.recordBytes - budget.recordBytes.load())
            return {};

        spend(work, 1, 0, 0, sum(bytes, overhead));

        return detail::shared<detail::RecordSlab>(detail::clientScope(client.port->budget, detail::AllocationTag::SLAB),
                                                  client.port->budget, bytes);
    }

    /** Retain one whole private input batch in the aggregate and client accounting domains. */
    std::shared_ptr<detail::ClientPayloadLease>
    streamPayload(Client &c, const std::shared_ptr<const core::detail::SharedRecordPayload> &input, QueueWork &work) {
        std::shared_ptr<detail::SharedQueuePayload> shared;

        if (!input)
            return {};

        if (input->fixedOwnerIdentity() && (ledger->publicationBinding.get() != input->fixedOwnerIdentity() ||
                                            ledger->publicationBindingBytes != input->fixedOwnerBytes())) {
            throw QueueError::INVALID_CONFIGURATION;
        }

        if (!shared) {
            auto &cache = input->queueAccounting();
            shared = std::static_pointer_cast<detail::SharedQueuePayload>(cache.load().lock());

            if (!shared || shared->context != ledger) {
                spend(work, 1, 0, 0, input->residentBytes());
                shared = detail::shared<detail::SharedQueuePayload>(
                    detail::ownerScope(ledger, detail::AllocationTag::SHARED_RECORD), ledger, input);
                shared->identity = shared;
                cache.store(shared);
            }
        }

        const auto slot = c.port->slot;
        auto result = shared->clients[slot].load().lock();

        if (!result || result->budget != c.port->budget) {
            result = detail::shared<detail::ClientPayloadLease>(
                detail::clientScope(c.port->budget, detail::AllocationTag::CLIENT_PAYLOAD), c.port->budget, shared,
                slot);
            result->identity = result;
            shared->clients[slot].store(result);
        }

        return result;
    }

    /** Strong admission case; construction never depends on reacquiring a displaced weak hint. */
    struct PayloadPlan {
        std::shared_ptr<detail::SharedQueuePayload> owner;
        std::shared_ptr<detail::ClientPayloadLease> lease;
        std::size_t consumer = 0;
        std::size_t physical = 0;
    };

    PayloadPlan planPayload(const Client &c, const std::shared_ptr<const core::detail::SharedRecordPayload> &input,
                            QueueWork &work) {
        PayloadPlan result;

        if (!input)
            return result;

        if (!ledger->payloadIndex ||
            (input->fixedOwnerIdentity() && (ledger->publicationBinding.get() != input->fixedOwnerIdentity() ||
                                             ledger->publicationBindingBytes != input->fixedOwnerBytes())))
            throw QueueError::INVALID_CONFIGURATION;

        spend(work, 2);
        result.owner = std::static_pointer_cast<detail::SharedQueuePayload>(input->queueAccounting().load().lock());

        if (result.owner &&
            (result.owner->context != ledger || result.owner->payload->batchIdentity() != input->batchIdentity()))
            result.owner.reset();

        if (!result.owner)
            result.owner = ledger->payloadIndex->find(ledger, input->batchIdentity(), work);

        const auto control = [&](detail::ControlKind kind) {
            return ledger->controlBytes[static_cast<std::size_t>(kind)];
        };

        if (result.owner) {
            result.lease = result.owner->clients[c.port->slot].load().lock();

            if (result.lease && (result.lease->budget != c.port->budget || result.lease->owner != result.owner))
                result.lease.reset();

            if (result.lease)
                return result;

            result.consumer = sum(result.owner->retainedBytes(), control(detail::ControlKind::CLIENT_PAYLOAD));
            result.physical = control(detail::ControlKind::CLIENT_PAYLOAD);
        } else {
            const auto retained = sum(sum(input->residentBytes(), control(detail::ControlKind::SHARED_RECORD)),
                                      sum(product(limits.clients, sizeof(detail::SharedQueuePayload::ClientSlot)),
                                          ledger->payloadIndex->nodeRequest.bytes));
            result.consumer = result.physical = sum(retained, control(detail::ControlKind::CLIENT_PAYLOAD));
        }

        return result;
    }

    /** Acquire the pinned case after exact admission; fund every cold slot's initialization and disposal first. */
    std::shared_ptr<detail::ClientPayloadLease>
    acquirePayload(Client &c, const std::shared_ptr<const core::detail::SharedRecordPayload> &input, PayloadPlan &plan,
                   QueueWork &work) {
        if (plan.lease)
            return plan.lease;

        if (!plan.owner) {
            // Shared owner, index node and client lease each need initialization and eventual disposal.
            constexpr std::size_t PAYLOAD_OBJECT_VISITS = 6;
            spend(work, sum(product(limits.clients, 2), PAYLOAD_OBJECT_VISITS), 0, 0,
                  sum(input->residentBytes(), product(plan.physical, 2)));
            plan.owner = detail::shared<detail::SharedQueuePayload>(
                detail::ownerScope(ledger, detail::AllocationTag::SHARED_RECORD), ledger, input);
            plan.owner->identity = plan.owner;
            ledger->payloadIndex->insert(ledger, plan.owner, work);
            input->queueAccounting().store(plan.owner);
        } else {
            spend(work, 2, 0, 0,
                  product(ledger->controlBytes[static_cast<std::size_t>(detail::ControlKind::CLIENT_PAYLOAD)], 2));
        }

        plan.lease = detail::shared<detail::ClientPayloadLease>(
            detail::clientScope(c.port->budget, detail::AllocationTag::CLIENT_PAYLOAD), c.port->budget, plan.owner,
            c.port->slot);
        plan.lease->identity = plan.lease;
        plan.owner->clients[c.port->slot].store(plan.lease);

        return plan.lease;
    }

    /** Preflight receive retention after selection, without reserving a client's capacity.
     * @param c Selected client with its current detached reservations.
     * @param input One homogeneous source range, including whole-frame capacity attribution.
     * @param work Remaining bounded metadata examination credits.
     * @return Whether even cold accounting caches fit; otherwise use independent selected-row copies.
     */
    bool receiveRangeFits(Client &c, const collectors::detail::StreamRangeDelivery &input, QueueWork &work) {
        if (!input.payloads.front()->selectionSensitive())
            return true;

        try {
            const auto &context = *ledger;
            const auto &budget = *c.port->budget;
            const auto control = [&](detail::ControlKind kind) {
                return context.controlBytes[static_cast<std::size_t>(kind)];
            };
            const auto metadata = product(input.records.size(), control(detail::ControlKind::RECORD));
            std::size_t physical = 0, consumer = 0;
            const void *previous = nullptr;
            spend(work, input.payloads.size());

            for (std::size_t i = 0; i < input.payloads.size(); ++i) {
                const auto &payload = input.payloads[i];
                const auto &row = input.records[i];

                if (budget.limits.batchRecordBytes) {
                    spend(work, 0, row.typedValues.size());

                    if (sum(control(detail::ControlKind::RECORD),
                            recordArenaBytes(row.symbol, row.values, row.typedValues)) > budget.limits.batchRecordBytes)
                        return false;
                }

                if (payload->batchIdentity() == previous)
                    continue;

                previous = payload->batchIdentity();
                const auto retained =
                    sum(sum(payload->residentBytes(), control(detail::ControlKind::SHARED_RECORD)),
                        sum(product(context.limits.clients, sizeof(detail::SharedQueuePayload::ClientSlot)),
                            context.payloadIndex ? context.payloadIndex->nodeRequest.bytes : 0));
                physical = sum(physical, sum(retained, control(detail::ControlKind::CLIENT_PAYLOAD)));
                consumer = sum(consumer, sum(retained, control(detail::ControlKind::CLIENT_PAYLOAD)));
            }

            // Cold-cache bounds avoid a weak-cache final-release race between preflight and construction.
            // Actual allocators still charge only requests and leases that are really created.
            return sum(consumer, metadata) <= budget.limits.recordBytes - budget.recordBytes.load() &&
                   sum(physical, metadata) <= context.limits.recordBytes - context.recordBytes.load();
        } catch (QueueError error) {
            if (error == QueueError::RESOURCE_LIMIT)
                return false;

            throw;
        }
    }

    /** Plan once, holding every paid group in fixed scratch, then construct one exact unpublished byte-profile run. */
    detail::StreamRange byteStreamRun(Client &c, const collectors::detail::StreamRangeDelivery &input,
                                      const core::CapturedDeliveryProjections<MuxMembership> &selected, QueueWork &work,
                                      std::size_t &pins) {
        auto &budget = *c.port->budget;
        const auto &l = budget.limits;
        const auto control = ledger->controlBytes[static_cast<std::size_t>(detail::ControlKind::STREAM_RUN)];
        std::size_t rows = 0, metadata = control;
        const void *previous = nullptr;

        for (std::size_t i = 0; i < input.records.size(); ++i) {
            const auto &r = input.records[i];
            const auto &payload = input.payloads[i];
            const bool group = payload->batchIdentity() != previous;
            const auto next =
                sum(control, sum(product(rows + 1, sizeof(detail::PublisherStreamRow)),
                                 product(pins + group, sizeof(std::shared_ptr<detail::ClientPayloadLease>))));
            const auto consumer = l.recordBytes - budget.recordBytes.load();
            const auto physical = limits.recordBytes - ledger->recordBytes.load();

            if (next > consumer || next > physical)
                break;

            try {
                // Shape totals and aligned arena geometry each examine every field.
                spend(work, 1, product(r.typedValues.size(), 2));
                std::size_t units = 0, bytes = 0;

                for (const auto &field : r.typedValues) {
                    units = sum(units, field.units ? field.units->size() : 0);
                    bytes = sum(bytes, field.bytes ? field.bytes->size() : 0);
                }

                bound(r.typedValues.size(), l.recordFields);
                bound(r.symbol.size(), l.recordSymbolUnits);
                bound(units, l.recordFieldUnits);
                bound(bytes, l.recordByteUnits);
                bound(recordArenaBytes(r.symbol, r.values, r.typedValues), l.recordArenaBytes);
            } catch (QueueError error) {
                if (error != QueueError::RESOURCE_LIMIT || !rows)
                    throw;

                break;
            }

            if (group) {
                auto plan = planPayload(c, payload, work);
                // Final release can change the admission case while lookup pins its actual owner/lease.
                const auto liveConsumer = l.recordBytes - budget.recordBytes.load();
                const auto livePhysical = limits.recordBytes - ledger->recordBytes.load();

                if (next > liveConsumer || next > livePhysical || plan.consumer > liveConsumer - next ||
                    plan.physical > livePhysical - next)
                    break;

                routePins[pins++] = acquirePayload(c, payload, plan, work);
            }

            metadata = next;
            previous = payload->batchIdentity();
            ++rows;
        }

        if (!rows)
            return {};

        // All three requests and final row/root initialization/disposal are funded before construction.
        spend(work, sum(product(rows, 5), product(pins, 2)), 0, 0, product(metadata, 2));
        auto run = detail::shared<detail::StreamRun>(
            detail::clientScope(c.port->budget, detail::AllocationTag::STREAM_RUN), c.port->budget);
        run->rows.reserve(rows);
        run->payloads.reserve(pins);
        run->common.family = family;
        run->common.context = input.context;
        run->common.symbol = input.payloads.front()->symbol();
        run->common.membership = selected.physical;
        run->common.projections = selected;
        run->common.revision = c.desiredRevision;
        run->common.admissionRevision = input.revision;
        run->common.epoch = epoch();

        for (std::size_t i = 0; i < pins; ++i)
            run->payloads.push_back(routePins[i]);

        for (std::size_t i = 0; i < rows; ++i) {
            const auto &r = input.records[i];
            run->rows.push_back({input.payloads[i].get(),
                                 {r.senderId, r.cipher, r.eventFlags, r.removalTime, r.fieldTime,
                                  input.bindingGeneration, r.tapeMessageTimeMs}});
        }

        if (!reserve(budget.records, rows, budget.recordCountMaximum))
            throw QueueError::RESOURCE_LIMIT;

        ledger->records.fetch_add(rows);

        return {std::move(run), 0, rows};
    }

    /** Build one homogeneous private run; no logical row reservation escapes on failure. */
    detail::StreamRange streamRun(Client &c, const collectors::detail::StreamRangeDelivery &input,
                                  const core::CapturedDeliveryProjections<MuxMembership> &selected, QueueWork &work) {
        const auto rows = input.records;
        const auto &l = c.port->budget->limits;
        auto run = detail::shared<detail::StreamRun>(
            detail::clientScope(c.port->budget, detail::AllocationTag::STREAM_RUN), c.port->budget);
        run->rows.reserve(rows.size());
        std::size_t payloadCount = 0;
        const void *previous = nullptr;

        spend(work, rows.size(), 0, 0, product(rows.size(), sizeof(void *)));

        for (const auto &payload : input.payloads) {
            payloadCount += payload->batchIdentity() != previous;
            previous = payload->batchIdentity();
        }

        run->payloads.reserve(payloadCount);
        previous = nullptr;
        run->common.family = family;
        run->common.context = input.context;
        run->common.symbol = input.payloads.front()->symbol();
        run->common.membership = selected.physical;
        run->common.projections = selected;
        run->common.revision = c.desiredRevision;
        run->common.admissionRevision = input.revision;
        run->common.epoch = epoch();

        for (std::size_t i = 0; i < rows.size(); ++i) {
            const auto &r = rows[i];
            const auto &payload = input.payloads[i];
            std::size_t units = 0, bytes = 0;
            spend(work, 1, r.typedValues.size());

            for (const auto &field : r.typedValues) {
                units = sum(units, field.units ? field.units->size() : 0);
                bytes = sum(bytes, field.bytes ? field.bytes->size() : 0);
            }

            bound(r.typedValues.size(), l.recordFields);
            bound(r.symbol.size(), l.recordSymbolUnits);
            bound(units, l.recordFieldUnits);
            bound(bytes, l.recordByteUnits);
            bound(recordArenaBytes(r.symbol, r.values, r.typedValues), l.recordArenaBytes);
            spend(work, 4, 0, r.symbol.size(), sizeof(detail::PublisherStreamRow));

            if (payload->batchIdentity() != previous) {
                run->payloads.push_back(streamPayload(c, payload, work));
                previous = payload->batchIdentity();
            }

            run->rows.push_back({payload.get(),
                                 {r.senderId, r.cipher, r.eventFlags, r.removalTime, r.fieldTime,
                                  input.bindingGeneration, r.tapeMessageTimeMs}});
        }

        auto &budget = *c.port->budget;

        if (!reserve(budget.records, rows.size(), budget.recordCountMaximum))
            throw QueueError::RESOURCE_LIMIT;

        budget.context->records.fetch_add(rows.size());

        return {std::move(run), 0, rows.size()};
    }

    /** Publish one fully prepared queue link without allocation.
     * @param c Target client.
     * @param value Complete detached candidate.
     */
    void enqueue(Client &c, std::shared_ptr<const detail::QueueRecord> value) noexcept {
        const auto tail = (c.head + c.size) % c.records.size();
        const auto mask = value->view.projections.mask;
        c.records[tail] = std::move(value);
        c.remaining[tail] = mask;
        ++c.size;
        count(c.counts.queueAdmitted, 1, c.counts.saturated);
        count(counts.queueAdmitted, 1, counts.saturated);

        if (!ticker)
            core::detail::updateDelivery(c.statistics, [&](auto &s) {
                const auto weight = static_cast<std::size_t>(std::popcount(mask));
                s.admittedEvents.add(weight);
                s.pendingEvents += weight;
            });
    }

    /** Drop one stored link after its unlink work was reserved.
     * @param c Target client.
     * @param withdrawn Retired membership rather than explicit discard.
     */
    void drop(Client &c, bool withdrawn) noexcept {
        const auto weight = static_cast<std::size_t>(std::popcount(c.remaining[c.head]));
        c.records[c.head].reset();
        c.remaining[c.head] = 0;
        c.head = (c.head + 1) % c.records.size();
        --c.size;
        core::detail::updateDelivery(c.statistics, [&](auto &s) {
            s.pendingEvents -= weight;
            s.discardedEvents.add(weight);
        });

        if (withdrawn) {
            count(c.counts.withdrawn, 1, c.counts.saturated);
            count(counts.withdrawn, 1, counts.saturated);
        } else {
            count(c.counts.discarded, 1, c.counts.saturated);
            count(counts.discarded, 1, counts.saturated);
        }
    }

    /** Retire a private prefix after the same selection/disposal preflight as ordinary links. */
    void dropRun(Client &c, std::size_t rows, bool withdrawn) noexcept {
        std::size_t weight = 0;

        for (std::size_t remaining = rows; remaining;) {
            const auto &range = c.streamRange.at(0);
            const auto count = std::min(remaining, range.count);
            weight += count * static_cast<std::size_t>(std::popcount(range.remaining));
            c.streamRange.take(count).reset();
            remaining -= count;
        }

        core::detail::updateDelivery(c.statistics, [&](auto &s) {
            s.pendingEvents -= weight;
            s.discardedEvents.add(weight);
        });

        if (withdrawn) {
            count(c.counts.withdrawn, rows, c.counts.saturated);
            count(counts.withdrawn, rows, counts.saturated);
        } else {
            count(c.counts.discarded, rows, c.counts.saturated);
            count(counts.discarded, rows, counts.saturated);
        }
    }

    /** Serialized fallback retires actual source owners before publishing detached port completion. */
    ~State();
    /** Synchronize one derived view/union after authoritative application.
     * @param c Current serialized registration.
     * @param work Complete caller credits, including candidate disposal.
     * @return Whether the phase advanced, or typed rejection without fabricated completion.
     */
    std::expected<bool, QueueFailure> sync(Client &c, QueueWork &work);
    /** Prepare/copy/pop one actual TICKER or HISTORY projection atomically.
     * @param c Current serialized registration.
     * @param work Complete caller credits, including candidate disposal.
     * @param retainedOnly Route/select only newly constructed cached initial projections for callbacks.
     * @return Whether the phase advanced, or typed rejection without fabricated completion.
     */
    std::expected<bool, QueueFailure> route(Client &c, QueueWork &work, bool retainedOnly);
    /** Atomically prepare all clients before acknowledging one actual STREAM source chunk.
     * @param work Complete fanout, source ACK and candidate cleanup credits.
     * @return Committed routing, no action, or typed rejection with source prefix preserved.
     */
    std::expected<bool, QueueFailure> routeStream(QueueWork &work);
    /** Commit independent byte-profile client prefixes, then acknowledge only their common consumed prefix. */
    std::expected<bool, QueueFailure> routeStreamBytes(QueueWork &work);
    /** Build one immutable batch and hold its callable through return/catch.
     * @param c Current serialized registration.
     * @param work Complete caller credits, including candidate disposal.
     * @param retainedOnly Route/select only newly constructed cached initial projections for callbacks.
     * @return Whether the phase advanced, or typed rejection without fabricated completion.
     */
    std::expected<bool, QueueFailure> callbackNativeFamily(Client &c, QueueWork &work, bool retainedOnly,
                                                           detail::QueuePreOfferWork turnStart);
    std::expected<bool, QueueFailure> callback(Client &c, QueueWork &work, bool retainedOnly,
                                               detail::QueuePreOfferWork turnStart);
    /** Apply or cancel one whole accepted ordinary command.
     * @param c Current serialized registration.
     * @param work Complete caller credits, including candidate disposal.
     * @return Whether the phase advanced, or typed rejection without fabricated completion.
     */
    std::expected<bool, QueueFailure> command(Client &c, QueueWork &work);
    /** Retire one finite client source/queue/command/callable cleanup phase.
     * @param c Current serialized registration.
     * @param work Complete caller credits, including candidate disposal.
     * @param retainedOnly Preserve the actual pause origin fence during graceful source cleanup.
     * @return Whether the phase advanced, or typed rejection without fabricated completion.
     */
    std::expected<bool, QueueFailure> close(Client &c, QueueWork &work, bool retainedOnly);
    /** Advance one accepted continuing reset phase, preserving an actual committed reset across ACK yield.
     * @param work Exact current phase/source credits.
     * @return Real phase evidence, or typed nonterminal yield/failure.
     */
    std::expected<QueueProgress, QueueFailure> resetStep(QueueWork &work);
};

void MuxQueue::StateDelete::operator()(State *value) const noexcept {
    if (!value)
        return;

    auto ledger = value->ledger;
    std::destroy_at(value);
    detail::QueueAllocator<State>{detail::ownerScope(std::move(ledger))}.deallocate(value, 1);
}

MuxQueue::MuxQueue(StateOwner state) noexcept : state_(std::move(state)) {
}

MuxQueue::MuxQueue(MuxQueue &&other) noexcept = default;
MuxQueue &MuxQueue::operator=(MuxQueue &&other) noexcept = default;
MuxQueue::~MuxQueue() = default;

std::expected<MuxQueue, QueueFailure> MuxQueue::createStream(const core::LocalSchema &schema, MuxLimits ml,
                                                             core::SubscriptionLimits desired,
                                                             collectors::StreamLimits source, QueueLimits limits,
                                                             QueueWork &work, core::SubscriptionSelectorPolicy policy) {
    try {
        debit(work.operations, 1);

        requirePolicySetting(limits.resourcePolicy.has_value() == source.resourcePolicy.has_value(),
                             QueueResourceSetting::SOURCE_POLICY);

        if (!limits.resourcePolicy &&
            (source.records < limits.sourceRecords || (limits.sourceRecords && !source.frames))) {
            throw QueueError::INVALID_CONFIGURATION;
        }

        const QueueCapacity capacity{limits.residentBytes, ml.residentBytes, source.residentBytes, 1, desired};
        auto state = State::create(schema, core::SubscriptionFamily::STREAM, ml, limits, work, capacity, policy);
        state->checkDesired(desired);
        spend(work, sum(desired.schemaRecords, 1), 0, 0,
              sum(schema.storageBytes(), product(desired.schemaRecords, sizeof(core::LocalRecord))));
        auto demand = core::SubscriptionState::create(schema, core::SubscriptionFamily::STREAM, desired, policy);

        if (!demand) {
            return std::unexpected(sourceFailure(demand.error()));
        }

        auto collector = collectors::StreamCollector::create(std::move(*demand), source, work.stream);

        if (!collector) {
            return std::unexpected(sourceFailure(collector.error()));
        }

        state->stream =
            detail::object<collectors::StreamCollector>(detail::ownerScope(state->ledger), std::move(*collector));

        if (state->ledger->fixed.load() != state->ledger->fixedCapacity)
            throw QueueError::INVALID_CONFIGURATION;

        return MuxQueue(std::move(state));
    } catch (QueueFailure e) {
        return std::unexpected(e);
    } catch (QueueError e) {
        return std::unexpected(QueueFailure{e, {}});
    } catch (const std::bad_alloc &) {
        return std::unexpected(QueueFailure{QueueError::ALLOCATION_FAILURE, {}});
    }
}

std::expected<MuxQueue, QueueFailure>
detail::QueueReplaceAccess::createStreamBytes(const collectors::detail::NativeFamilyCatalog &catalog,
                                              const NativeLaneByteDomains &lane,
                                              core::SubscriptionSelectorPolicy policy, QueueByteResourcePolicy quanta,
                                              QueueWork &work, core::detail::RecordBlockError *pressure) {
    try {
        debit(work.operations, 1);
        auto state = MuxQueue::State::createFamily(catalog, lane, core::SubscriptionFamily::STREAM, quanta, policy,
                                                   work, pressure);
        auto collector = collectors::detail::StreamReplaceAccess::createBytes(catalog, lane.collector, policy,
                                                                              work.stream, pressure);

        if (!collector) {
            return std::unexpected(sourceFailure(collector.error()));
        }

        state->stream =
            detail::object<collectors::StreamCollector>(detail::ownerScope(state->ledger), std::move(*collector));

        if (state->ledger->bootstrap.size() || state->ledger->fixed.load() != state->ledger->fixedCapacity) {
            throw QueueError::INVALID_CONFIGURATION;
        }

        state->ledger->building = false;

        return MuxQueue(std::move(state));
    } catch (core::detail::RecordBlockError error) {
        if (pressure) {
            *pressure = error;
        }

        return std::unexpected(QueueFailure{QueueError::RESOURCE_LIMIT, {}});
    } catch (QueueFailure failure) {
        return std::unexpected(failure);
    } catch (QueueError error) {
        return std::unexpected(QueueFailure{error, {}});
    } catch (const std::bad_alloc &) {
        return std::unexpected(QueueFailure{QueueError::ALLOCATION_FAILURE, {}});
    }
}

std::expected<MuxQueue, QueueFailure>
detail::QueueReplaceAccess::createTickerBytes(const collectors::detail::NativeFamilyCatalog &catalog,
                                              const NativeLaneByteDomains &lane, collectors::TickerOptions options,
                                              QueueByteResourcePolicy quanta, QueueWork &work,
                                              core::detail::RecordBlockError *pressure) {
    try {
        debit(work.operations, 1);
        auto state = MuxQueue::State::createFamily(catalog, lane, core::SubscriptionFamily::TICKER, quanta,
                                                   options.selectorPolicy, work, pressure);
        auto collector = collectors::detail::TickerCollectorAccess::createBytes(catalog, lane.collector, options,
                                                                                work.ticker, pressure);

        if (!collector) {
            return std::unexpected(sourceFailure(collector.error()));
        }

        state->ticker =
            detail::object<collectors::TickerCollector>(detail::ownerScope(state->ledger), std::move(*collector));

        if (state->ledger->bootstrap.size() || state->ledger->fixed.load() != state->ledger->fixedCapacity) {
            throw QueueError::INVALID_CONFIGURATION;
        }

        state->ledger->building = false;

        return MuxQueue(std::move(state));
    } catch (core::detail::RecordBlockError error) {
        if (pressure) {
            *pressure = error;
        }

        return std::unexpected(QueueFailure{QueueError::RESOURCE_LIMIT, {}});
    } catch (QueueFailure failure) {
        return std::unexpected(failure);
    } catch (QueueError error) {
        return std::unexpected(QueueFailure{error, {}});
    } catch (const std::bad_alloc &) {
        return std::unexpected(QueueFailure{QueueError::ALLOCATION_FAILURE, {}});
    }
}

std::expected<MuxQueue, QueueFailure>
detail::QueueReplaceAccess::createHistoryBytes(const collectors::detail::NativeFamilyCatalog &catalog,
                                               const NativeLaneByteDomains &lane, collectors::HistoryOptions options,
                                               QueueByteResourcePolicy quanta, QueueWork &work,
                                               core::detail::RecordBlockError *pressure) {
    try {
        debit(work.operations, 1);
        auto state = MuxQueue::State::createFamily(catalog, lane, core::SubscriptionFamily::HISTORY, quanta,
                                                   options.selectorPolicy, work, pressure);
        auto collector = collectors::detail::HistoryReplaceAccess::createBytes(catalog, lane.collector, options,
                                                                               work.history, pressure);

        if (!collector) {
            return std::unexpected(sourceFailure(collector.error().error));
        }

        state->history =
            detail::object<collectors::HistoryCollector>(detail::ownerScope(state->ledger), std::move(*collector));

        if (state->ledger->bootstrap.size() || state->ledger->fixed.load() != state->ledger->fixedCapacity) {
            throw QueueError::INVALID_CONFIGURATION;
        }

        state->ledger->building = false;

        return MuxQueue(std::move(state));
    } catch (core::detail::RecordBlockError error) {
        if (pressure) {
            *pressure = error;
        }

        return std::unexpected(QueueFailure{QueueError::RESOURCE_LIMIT, {}});
    } catch (QueueFailure failure) {
        return std::unexpected(failure);
    } catch (QueueError error) {
        return std::unexpected(QueueFailure{error, {}});
    } catch (const std::bad_alloc &) {
        return std::unexpected(QueueFailure{QueueError::ALLOCATION_FAILURE, {}});
    }
}

std::expected<MuxQueue, QueueFailure> MuxQueue::createTicker(const core::LocalSchema &schema, MuxLimits ml,
                                                             collectors::TickerLimits source,
                                                             collectors::TickerOptions options, QueueLimits limits,
                                                             QueueWork &work) {
    try {
        debit(work.operations, 1);

        if (source.viewSlots < limits.clients) {
            throw QueueError::INVALID_CONFIGURATION;
        }

        const QueueCapacity capacity{limits.residentBytes, ml.residentBytes, source.residentBytes, source.viewSlots,
                                     source.viewSubscriptions};
        auto state =
            State::create(schema, core::SubscriptionFamily::TICKER, ml, limits, work, capacity, options.selectorPolicy);
        state->checkDesired(source.viewSubscriptions);
        auto copy = schema;
        auto collector = collectors::TickerCollector::create(std::move(copy), source, options, work.ticker);

        if (!collector) {
            return std::unexpected(sourceFailure(collector.error()));
        }

        state->ticker =
            detail::object<collectors::TickerCollector>(detail::ownerScope(state->ledger), std::move(*collector));

        if (state->ledger->fixed.load() != state->ledger->fixedCapacity)
            throw QueueError::INVALID_CONFIGURATION;

        return MuxQueue(std::move(state));
    } catch (QueueFailure e) {
        return std::unexpected(e);
    } catch (QueueError e) {
        return std::unexpected(QueueFailure{e, {}});
    } catch (const std::bad_alloc &) {
        return std::unexpected(QueueFailure{QueueError::ALLOCATION_FAILURE, {}});
    }
}

std::expected<MuxQueue, QueueFailure> MuxQueue::createHistory(const core::LocalSchema &schema, MuxLimits ml,
                                                              collectors::HistoryLimits source,
                                                              collectors::HistoryOptions options, QueueLimits limits,
                                                              QueueWork &work) {
    try {
        debit(work.operations, 1);

        if (source.viewSlots < limits.clients) {
            throw QueueError::INVALID_CONFIGURATION;
        }

        const QueueCapacity capacity{limits.residentBytes, ml.residentBytes, source.residentBytes, source.viewSlots,
                                     source.viewSubscriptions};
        auto state = State::create(schema, core::SubscriptionFamily::HISTORY, ml, limits, work, capacity,
                                   options.selectorPolicy);
        state->checkDesired(source.viewSubscriptions);
        auto copy = schema;
        auto collector = collectors::HistoryCollector::create(std::move(copy), source, options, work.history);

        if (!collector) {
            return std::unexpected(sourceFailure(collector.error().error));
        }

        state->history =
            detail::object<collectors::HistoryCollector>(detail::ownerScope(state->ledger), std::move(*collector));

        if (state->ledger->fixed.load() != state->ledger->fixedCapacity)
            throw QueueError::INVALID_CONFIGURATION;

        return MuxQueue(std::move(state));
    } catch (QueueFailure e) {
        return std::unexpected(e);
    } catch (QueueError e) {
        return std::unexpected(QueueFailure{e, {}});
    } catch (const std::bad_alloc &) {
        return std::unexpected(QueueFailure{QueueError::ALLOCATION_FAILURE, {}});
    }
}

std::expected<MuxHandle, QueueFailure> MuxQueue::open(ClientLimits limits, const std::shared_ptr<MuxConsumer> &consumer,
                                                      QueueWork &work) {
    return openImpl(limits, consumer, work, false);
}

std::expected<MuxHandle, QueueFailure> MuxQueue::openImpl(ClientLimits limits,
                                                          const std::shared_ptr<MuxConsumer> &consumer, QueueWork &work,
                                                          bool publisherStream,
                                                          const std::shared_ptr<detail::QueuePreOffer> &preparation) {
    try {
        debit(work.operations, 1);

        if (!state_) {
            throw QueueError::INVALID_STATE;
        }

        auto &s = *state_;

        if (s.executing) {
            throw QueueError::REENTRANT;
        }

        if (s.state != QueueState::OPEN || s.reset.phase != ResetPhase::NONE) {
            throw QueueError::CLOSING;
        }

        if (s.ledger->lane && s.stream && s.pendingPhase == State::Pending::ROUTING) {
            throw QueueError::BUSY;
        }

        const bool bytePolicy = s.limits.resourcePolicy.has_value();
        const bool native = static_cast<bool>(s.ledger->lane);

        if (native &&
            (limits.commandEntries || limits.commandSymbolUnits || limits.resultSlots || limits.commandSlots)) {
            throw QueueError::INVALID_CONFIGURATION;
        }

        if (bytePolicy) {
            requirePolicySetting(!limits.dataItems, QueueResourceSetting::CLIENT_DATA_ITEMS);
            requirePolicySetting(!limits.batchOwners, QueueResourceSetting::CLIENT_BATCH_OWNERS);
            requirePolicySetting(!limits.batchRecords, QueueResourceSetting::CLIENT_BATCH_RECORDS);
            requirePolicySetting(limits.metadataBytes != 0, QueueResourceSetting::CLIENT_METADATA_BYTES);
            requirePolicySetting(limits.batchRecordBytes != 0, QueueResourceSetting::CLIENT_BATCH_RECORD_BYTES);
        } else {
            requirePolicySetting(!limits.metadataBytes, QueueResourceSetting::CLIENT_METADATA_BYTES);
        }

        if (!consumer || (!bytePolicy && (!limits.batchRecords || limits.batchRecords > s.limits.batchRecords)) ||
            limits.commandEntries > s.interestLimits.commandEntries || limits.resultSlots < limits.commandSlots) {
            throw QueueError::INVALID_CONFIGURATION;
        }

        if (s.nextGeneration == std::numeric_limits<std::uint64_t>::max()) {
            throw QueueError::IDENTITY_EXHAUSTED;
        }

        spend(work, s.clients.size());
        std::size_t slot = s.clients.size();

        for (std::size_t i = 0; i < s.clients.size(); ++i) {
            if (!s.clients[i]) {
                slot = i;
                break;
            }
        }

        if (slot == s.clients.size() && !native) {
            throw QueueError::RESOURCE_LIMIT;
        }

        const auto &layout = s.ledger->controlBytes;
        const auto geometry =
            State::clientStorage(s.contexts.size(), s.interestLimits.entries, limits, s.stream != nullptr, layout);
        auto fixed = geometry.fixedControlBytes;
        const auto fixedControl = geometry.fixedControlBytes;
        const auto streamSlotBytes = s.stream && limits.compactRecordArena ? sizeof(detail::StreamRange) : 0;
        const auto dataSlotBytes = geometry.dataSlotBytes;

        if (bytePolicy) {
            requirePolicySetting(fixedControl < limits.metadataBytes &&
                                     limits.metadataBytes - fixedControl >= dataSlotBytes,
                                 QueueResourceSetting::CLIENT_METADATA_BYTES);
            limits.dataItems = (limits.metadataBytes - fixedControl) / dataSlotBytes;
            const auto batchControl = layout[static_cast<std::size_t>(detail::ControlKind::BATCH)];
            const auto oneBatch =
                sum(batchControl, sum(sizeof(MuxRecordView), sizeof(std::shared_ptr<const detail::QueueRecord>)));
            requirePolicySetting(limits.batchBytes >= oneBatch, QueueResourceSetting::CLIENT_BATCH_BYTES);
            requirePolicySetting(limits.recordBytes >= layout[static_cast<std::size_t>(detail::ControlKind::RECORD)],
                                 QueueResourceSetting::CLIENT_RECORD_BYTES);
            limits.batchOwners = limits.batchBytes / batchControl;
            // Compact callbacks retain ranges rather than allocating one view for each logical row.
            limits.batchRecords =
                publisherStream
                    ? limits.recordBytes / sizeof(detail::PublisherStreamRow)
                    : std::min(s.limits.batchRecords, (limits.batchBytes - batchControl) / sizeof(MuxRecordView));
        }

        const auto initialItems = native ? 0 : limits.dataItems;
        const auto streamSlots = streamSlotBytes ? initialItems : 0;
        const auto dataBacking = product(initialItems, dataSlotBytes);
        fixed = sum(fixedControl, dataBacking);
        const auto metadataReservation = bytePolicy ? limits.metadataBytes : fixed;
        const auto reservation = s.mixedOpen ? 0 : sum(metadataReservation, sum(limits.recordBytes, limits.batchBytes));
        const auto initializedSlots = sum(
            sum(sum(s.interestLimits.entries, product(initialItems, 3)), streamSlots),
            sum(product(limits.commandSlots, sum(product(limits.commandEntries, 2), sum(limits.commandSymbolUnits, 1))),
                sum(product(limits.resultSlots, 2), s.contexts.size())));
        constexpr std::size_t fixedPortObjects = 3; ///< Client, budget and port object initialization/disposal.
        constexpr std::size_t reservationAxes = 9;  ///< Independently rolled-back aggregate maxima.
        spend(work,
              sum(sum(product(initializedSlots, 2), limits.commandSlots),
                  product(sum(fixedPortObjects, reservationAxes), 2)),
              0, product(limits.commandSlots, limits.commandSymbolUnits),
              sum(product(sum(fixed, sizeof(detail::ContextLedger)), 2), sizeof(State)));

        detail::Vector<State::ClientOwner> added(s.clients.get_allocator());
        detail::Vector<std::size_t> discards(s.resetDiscards.get_allocator());
        core::detail::RecordByteReservation nativeGrant;

        if (native) {
            const auto grows = slot == s.clients.size();
            const auto count = grows ? sum(slot, 1) : 0;
            const auto axes = product(count, sum(sizeof(State::ClientOwner), sizeof(std::size_t)));

            if (sum(sum(s.ledger->ownerFloor(), axes), reservation) > s.ledger->lane->capacity) {
                throw core::detail::RecordBlockError::CAPACITY_EXCEEDED;
            }

            if (!s.mixedOpen) {
                nativeGrant = core::detail::RecordByteReservation(s.ledger->lane, reservation);
            }

            if (grows) {
                spend(work, product(count, 2), 0, 0, axes);
                added.resize(count);
                discards.resize(count);
            }

            const auto arena = limits.recordBytes - layout[static_cast<std::size_t>(detail::ControlKind::RECORD)];
            limits.recordFields = arena / sizeof(std::int32_t);
            limits.recordSymbolUnits = limits.recordFieldUnits = arena / sizeof(char16_t);
            limits.recordByteUnits = limits.recordArenaBytes = arena;
            limits.compactRecordArena = true;
        }

        struct Charge {
            std::atomic<std::size_t> *counter;
            std::size_t amount, maximum;
            bool done = false;
        };

        auto &l = *s.ledger;
        std::array<Charge, 9> charges{{{&l.generations, 1, s.limits.clients},
                                       {&l.reservedBytes, reservation, s.limits.residentBytes},
                                       {&l.reservedItems, limits.dataItems, s.limits.dataItems},
                                       {&l.reservedRecordBytes, limits.recordBytes, s.limits.recordBytes},
                                       {&l.reservedBatchOwners, limits.batchOwners, s.limits.batchOwners},
                                       {&l.reservedBatchBytes, limits.batchBytes, s.limits.batchBytes},
                                       {&l.reservedCommands, limits.commandSlots, s.limits.commandSlots},
                                       {&l.reservedResults, limits.resultSlots, s.limits.resultSlots},
                                       {&l.reservedControls, 2, s.limits.controlSlots}}};

        if (s.mixedOpen) {
            // Generation and terminal control ownership remain local. All data and metadata bytes follow real requests.
            for (std::size_t axis = 2; axis + 1 < charges.size(); ++axis) {
                charges[axis].amount = 0;
            }
        }

        struct Rollback {
            std::array<Charge, 9> &charges;
            bool committed = false;

            ~Rollback() {
                if (!committed)
                    for (auto &c : charges)
                        if (c.done)
                            c.counter->fetch_sub(c.amount);
            }
        } rollback{charges};

        for (auto &charge : charges) {
            if (!reserve(*charge.counter, charge.amount, charge.maximum))
                throw QueueError::RESOURCE_LIMIT;

            charge.done = true;
        }

        detail::NativeBytePair budgetBacking;

        if (s.mixedOpen) {
            if (s.mixedOpen->backing.consumer.size() != fixed) {
                throw QueueError::INVALID_CONFIGURATION;
            }

            budgetBacking = s.mixedOpen->backing.split(sizeof(detail::ClientBudget));
        }

        auto *rawBudget = new detail::ClientBudget;
        budgetBacking.handToAllocator();
        auto budget = detail::BudgetLease::adopt(rawBudget);
        budget->context = s.ledger;

        if (s.mixedOpen) {
            budget->logical = s.mixedOpen->consumer;
            budget->sliceLane = s.mixedOpen->physical;
            budget->opening = s.mixedOpen;
            budget->logicalFixed = s.mixedOpen->fixedTotal;
        }

        budget->queueGrant = std::move(nativeGrant);
        budget->limits = limits;
        budget->fixedReservation = metadataReservation;
        budget->reservation = reservation;
        budget->fixedControlBytes = fixedControl;
        budget->dataMetadataBytes = dataBacking;
        // A run row and an independently allocated record are the two paid logical-row representations.
        constexpr auto minimumRecordBytes = std::min(sizeof(detail::QueueRecord), sizeof(detail::PublisherStreamRow));
        budget->recordCountMaximum = bytePolicy ? limits.recordBytes / minimumRecordBytes : limits.dataItems;
        l.clientFixed.fetch_add(sizeof(detail::ClientBudget));
        State::ClientOwner c;
        {
            detail::QueueAllocator<State::Client> clientAllocator{detail::clientScope(budget)};
            auto *rawClient = clientAllocator.allocate(1);
            try {
                std::construct_at(rawClient, budget);
            } catch (...) {
                clientAllocator.deallocate(rawClient, 1);
                throw;
            }
            c.reset(rawClient);
        }
        auto port = detail::shared<detail::QueuePort>(detail::clientScope(budget, detail::AllocationTag::PORT), budget);
        port->origin = s.origin;
        port->slot = slot;
        port->generation = s.nextGeneration;
        port->contexts.reserve(s.contexts.size());

        for (const auto &entry : s.contexts)
            port->contexts.push_back(entry.context);

        port->commands.reserve(limits.commandSlots);

        for (std::size_t i = 0; i < limits.commandSlots; ++i) {
            port->commands.emplace_back(budget);
            auto &command = port->commands.back();
            command.requests.resize(limits.commandEntries);
            command.keys.resize(limits.commandEntries);
            command.text.resize(limits.commandSymbolUnits);
        }

        port->results.reserve(limits.resultSlots);

        for (std::size_t i = 0; i < limits.resultSlots; ++i)
            port->results.push_back(detail::shared<detail::QueueCompletion>(
                detail::clientScope(budget, detail::AllocationTag::COMPLETION), budget));

        c->port = port;
        c->consumer = consumer;
        c->preOffer = preparation;
        c->publisherStream = publisherStream;
        c->statistics = consumer->deliveryStatistics();

        if (!native) {
            c->interest = s.fixedClients[slot];
        }

        c->records.resize(initialItems);
        c->streamRange.ranges.resize(streamSlots);
        c->selection.resize(initialItems);
        c->remaining.resize(initialItems);
        c->mapping.resize(s.interestLimits.entries);
        c->desiredRevision = s.interest.revision();
        c->mappingRevision = c->desiredRevision;
        c->sync = false;

        if (budget->fixedLive.load() != fixed)
            throw QueueError::INVALID_CONFIGURATION;

        if (s.mixedOpen && s.mixedOpen->backing.consumer.size()) {
            throw QueueError::INVALID_CONFIGURATION;
        }

        budget->opening = nullptr;
        budget = {};
        c->fixedReferences =
            c->budget->references
                .load(); // This is the final fallible component operation; no published MUX mutation needs rollback.

        if (native) {
            struct ViewOpen {
                State &owner;
                State::Client &client;
                QueueWork &work;
                std::optional<QueueFailure> failure;
                core::detail::RecordBlockError pressure = core::detail::RecordBlockError::INVALID_RANGE;
            } operation{s, *c, work};

            const auto createView = [](void *argument, const MuxClient &,
                                       bool &retryIndex) noexcept -> std::expected<void, MuxError> {
                auto &op = *static_cast<ViewOpen *>(argument);
                op.failure.reset();
                op.pressure = core::detail::RecordBlockError::INVALID_RANGE;

                if (op.owner.stream) {
                    return {};
                } else if (op.owner.ticker) {
                    auto view = collectors::detail::TickerCollectorAccess::open(
                        *op.owner.ticker, op.work.ticker, op.client.statistics, &op.pressure, &retryIndex);

                    if (view) {
                        op.client.ticker = std::move(*view);

                        return {};
                    }

                    if (!retryIndex) {
                        op.failure = view.error() == collectors::TickerError::ALLOCATION_FAILURE
                                         ? QueueFailure{QueueError::ALLOCATION_FAILURE, {}}
                                         : sourceFailure(view.error());
                    }
                } else {
                    auto view = collectors::detail::HistoryReplaceAccess::open(
                        *op.owner.history, {true}, op.work.history, &op.pressure, &retryIndex);

                    if (view) {
                        op.client.history = std::move(*view);

                        return {};
                    }

                    if (!retryIndex) {
                        const bool allocation =
                            view.error().error == collectors::HistoryError::ALLOCATION_FAILURE ||
                            view.error().subscriptionError == core::SubscriptionError::ALLOCATION_FAILURE;
                        op.failure = allocation ? QueueFailure{QueueError::ALLOCATION_FAILURE, {}}
                                                : sourceFailure(view.error().error);
                    }
                }

                return std::unexpected(MuxError::INVALID_STATE);
            };
            auto muxPressure = core::detail::RecordBlockError::INVALID_RANGE;
            auto token = detail::MuxStateAccess::createClientWith(s.interest, work.interest, &operation, createView,
                                                                  s.viewIndexBytes, &muxPressure);

            if (!token) {
                if (muxPressure == core::detail::RecordBlockError::WOULD_BLOCK ||
                    operation.pressure == core::detail::RecordBlockError::WOULD_BLOCK && operation.failure) {
                    throw QueueError::BUSY;
                }

                if (token.error() == MuxError::ALLOCATION_FAILURE) {
                    throw QueueError::ALLOCATION_FAILURE;
                }

                throw operation.failure.value_or(sourceFailure(token.error()));
            }

            c->interest = std::move(*token);
            c->desiredRevision = s.interest.revision();
            c->mappingRevision = c->desiredRevision;

            if (!added.empty()) {
                std::move(s.clients.begin(), s.clients.end(), added.begin());
                s.clients.swap(added);
                s.resetDiscards.swap(discards);
                s.ledger->permanentOwnerBytes.store(sum(sum(s.ledger->fixedCapacity, s.ledger->provenanceBytes),
                                                        sum(product(s.clients.capacity(), sizeof(State::ClientOwner)),
                                                            product(s.resetDiscards.capacity(), sizeof(std::size_t)))),
                                                    std::memory_order_release);
            }
        } else if (s.ticker) {
            auto view = s.ticker->openObservedView(work.ticker, c->statistics);

            if (!view) {
                return std::unexpected(sourceFailure(view.error()));
            }

            c->ticker = std::move(*view);
        }

        if (!native && s.history) {
            auto view = s.history->openView({true}, work.history);

            if (!view) {
                return std::unexpected(sourceFailure(view.error().error));
            }

            c->history = std::move(*view);
        }

        c->budget->charged = true;
        rollback.committed = true;
        ++s.nextGeneration;
        s.publishState(*c);
        s.clients[slot] = std::move(c);

        return MuxHandle(std::move(port));
    } catch (core::detail::RecordBlockError error) {
        return std::unexpected(QueueFailure{
            error == core::detail::RecordBlockError::WOULD_BLOCK ? QueueError::BUSY : QueueError::RESOURCE_LIMIT, {}});
    } catch (QueueFailure e) {
        return std::unexpected(e);
    } catch (QueueError e) {
        return std::unexpected(QueueFailure{e, {}});
    } catch (const std::bad_alloc &) {
        return std::unexpected(QueueFailure{QueueError::ALLOCATION_FAILURE, {}});
    }
}

std::expected<detail::QueueClientStorageGeometry, QueueFailure>
detail::QueueReplaceAccess::nativeStorageGeometry(std::size_t contexts, std::size_t entries, const ClientLimits &limits,
                                                  bool stream) noexcept {
    if constexpr (!core::detail::qualifiedAllocatorControlBytes<QueuePort, QueueAllocator<QueuePort>>()) {
        return std::unexpected(QueueFailure{QueueError::INVALID_CONFIGURATION, {}});
    }

    try {
        return MuxQueue::State::clientStorage(contexts, entries, limits, stream, nativeControlLayout());
    } catch (QueueError error) {
        return std::unexpected(QueueFailure{error, {}});
    }
}

std::expected<std::array<detail::NativeOpenSlice, 3>, QueueFailure>
detail::QueueReplaceAccess::prepareOpen(std::span<const NativeQueueOpen> lanes,
                                        const NativeConsumerBytes::Owner &logical) {
    using Error = core::detail::RecordBlockError;
    try {
        std::array<NativeOpenSlice, 3> slices;

        if (!logical || lanes.empty() || lanes.size() > slices.size()) {
            throw QueueError::INVALID_CONFIGURATION;
        }

        std::array<std::size_t, 3> bytes{};
        std::array<std::size_t, 3> directory{};
        std::size_t total = 0;
        constexpr auto control = core::detail::qualifiedRecordControlBytes<NativeConsumerBytes>();

        if (!control) {
            throw QueueError::INVALID_CONFIGURATION;
        }

        for (std::size_t i = 0; i < lanes.size(); ++i) {
            const auto &entry = lanes[i];

            if (!entry.queue || !entry.queue->state_ || !entry.lane ||
                entry.limits.metadataBytes > sum(logical->metadata.capacity, *control) ||
                entry.limits.recordBytes != logical->records.capacity ||
                entry.limits.batchBytes != logical->batches.capacity) {
                throw QueueError::INVALID_CONFIGURATION;
            }

            auto &s = *entry.queue->state_;

            if (!s.limits.resourcePolicy || (!s.stream && !s.ledger->lane) ||
                (s.ledger->lane && s.ledger->lane != entry.lane) || s.executing || s.mixedOpen) {
                throw QueueError::INVALID_CONFIGURATION;
            }

            for (std::size_t j = 0; j < i; ++j) {
                if (lanes[j].queue->state_->family == s.family) {
                    throw QueueError::INVALID_CONFIGURATION;
                }
            }

            const auto shape = MuxQueue::State::clientStorage(s.contexts.size(), s.interestLimits.entries, entry.limits,
                                                              s.stream != nullptr, s.ledger->controlBytes);
            bytes[i] = shape.fixedControlBytes;

            if (s.stream && !s.ledger->lane) {
                // The existing STREAM port initializes its declared FIFO at open. Price that exact representation here.
                if (entry.limits.metadataBytes < bytes[i] ||
                    entry.limits.metadataBytes - bytes[i] < shape.dataSlotBytes) {
                    throw QueueError::RESOURCE_LIMIT;
                }

                const auto rows = (entry.limits.metadataBytes - bytes[i]) / shape.dataSlotBytes;
                bytes[i] = sum(bytes[i], product(rows, shape.dataSlotBytes));
            } else if (std::ranges::none_of(s.clients, [](const auto &client) {
                           return !client;
                       })) {
                directory[i] =
                    product(sum(s.clients.size(), 1), sum(sizeof(MuxQueue::State::ClientOwner), sizeof(std::size_t)));
            }

            total = sum(total, bytes[i]);
        }

        core::detail::RecordByteReservation all({logical, &logical->metadata}, total);

        for (std::size_t i = 0; i < lanes.size(); ++i) {
            const auto &entry = lanes[i];
            auto &s = *entry.queue->state_;
            const auto laneFixed = sum(bytes[i], directory[i]);

            if (s.ledger->lane && sum(s.ledger->ownerFloor(), laneFixed) > entry.lane->capacity) {
                throw QueueError::RESOURCE_LIMIT;
            }

            core::detail::RecordByteReservation physical(entry.lane, laneFixed);
            auto client = std::move(*physical.split(bytes[i]));
            slices[i] = {s.origin,
                         logical,
                         entry.lane,
                         {std::move(*all.split(bytes[i])), std::move(client)},
                         std::move(physical),
                         entry.limits,
                         total};
        }

        return slices;
    } catch (Error error) {
        return std::unexpected(
            QueueFailure{error == Error::WOULD_BLOCK ? QueueError::BUSY : QueueError::RESOURCE_LIMIT, {}});
    } catch (QueueError error) {
        return std::unexpected(QueueFailure{error, {}});
    }
}

std::expected<MuxHandle, QueueFailure>
detail::QueueReplaceAccess::openPrepared(MuxQueue &queue, NativeOpenSlice &slice,
                                         const std::shared_ptr<MuxConsumer> &consumer, QueueWork &work,
                                         const std::shared_ptr<QueuePreOffer> &preparation) {
    if (!queue.state_ || queue.state_->mixedOpen || !slice.consumer || !slice.backing.consumer.size() ||
        slice.queueIdentity != queue.state_->origin) {
        return std::unexpected(QueueFailure{QueueError::INVALID_CONFIGURATION, {}});
    }

    auto &s = *queue.state_;
    s.mixedOpen = &slice;
    s.ledger->openingOwner = &slice.ownerArrays;

    struct Reset {
        MuxQueue::State &state;

        ~Reset() {
            state.ledger->openingOwner = nullptr;
            state.mixedOpen = nullptr;
        }
    } reset{s};

    return queue.openImpl(slice.limits, consumer, work, false, preparation);
}

std::expected<detail::QueueClientStorageGeometry, QueueFailure>
detail::QueueScheduleAccess::clientStorageGeometry(std::size_t contexts, std::size_t interestEntries,
                                                   const ClientLimits &limits, bool stream) noexcept {
    try {
        const auto layout = detail::controlLayout();

        return MuxQueue::State::clientStorage(contexts, interestEntries, limits, stream, layout);
    } catch (QueueError error) {
        return std::unexpected(QueueFailure{error, {}});
    } catch (const std::bad_alloc &) {
        return std::unexpected(QueueFailure{QueueError::ALLOCATION_FAILURE, {}});
    }
}

std::expected<MuxHandle, QueueFailure>
detail::QueueScheduleAccess::openPrepared(MuxQueue &queue, ClientLimits limits,
                                          const std::shared_ptr<MuxConsumer> &consumer,
                                          const std::shared_ptr<QueuePreOffer> &preparation, QueueWork &work) {
    return queue.openImpl(limits, consumer, work, false, preparation);
}

std::expected<MuxHandle, QueueFailure> detail::QueueScheduleAccess::openPublisherStream(
    MuxQueue &queue, ClientLimits limits, const std::shared_ptr<PublisherStreamConsumer> &consumer, QueueWork &work) {
    if (queue.state_ && queue.state_->family != core::SubscriptionFamily::STREAM)
        return std::unexpected(QueueFailure{QueueError::INVALID_CONFIGURATION, {}});

    return queue.openImpl(limits, consumer, work, true);
}

std::expected<void, QueueFailure>
detail::QueueScheduleAccess::setPreOffer(MuxQueue &queue, const MuxHandle &handle,
                                         std::shared_ptr<QueuePreOffer> preparation) noexcept {
    if (!queue.state_) {
        return std::unexpected(QueueFailure{QueueError::INVALID_STATE, {}});
    }

    auto &owner = *queue.state_;

    if (owner.executing) {
        return std::unexpected(QueueFailure{QueueError::REENTRANT, {}});
    }

    auto *client = owner.client(handle);

    if (!client) {
        return std::unexpected(QueueFailure{QueueError::INVALID_CLIENT, {}});
    }

    if (owner.state != QueueState::OPEN || client->closing || client->port->stop.load()) {
        return std::unexpected(QueueFailure{QueueError::CLOSING, {}});
    }

    owner.executing = true;
    client->preOffer.swap(preparation);
    preparation.reset();
    owner.executing = false;

    return {};
}

std::expected<MuxQueue::State::Replacement, QueueFailure>
MuxQueue::State::prepareReplace(Client &c, std::span<const core::SubscriptionRequest> input, QueueWork &work,
                                detail::QueueCommandKind kind, std::span<const core::SubscriptionKey> keys,
                                std::size_t commandBacking) try {
    debit(work.operations, 1);
    debit(work.commands, 1);
    spend(work,
          sum(sum(product(interestLimits.entries, interestLimits.entries), product(interestLimits.entries, 4)),
              clients.size()),
          0, product(product(interestLimits.entries, interestLimits.entries), interestLimits.symbolUnits),
          sum(product(interestLimits.entries, product(sum(sizeof(Mapping), sizeof(core::SubscriptionRequest)), 2)),
              product(clients.size(), sizeof(Client))));

    core::detail::RecordBlockError pressure = core::detail::RecordBlockError::INVALID_RANGE;
    using Access = detail::MuxStateAccess;
    const auto intrinsicSourceBytes = [&]() -> std::size_t {
        if (!ledger->lane)
            return 0;

        const core::SubscriptionState *sourceDesired = nullptr;

        if (stream)
            sourceDesired = stream->desired();
        else if (ticker)
            sourceDesired = ticker->desired(c.ticker);
        else if (history)
            sourceDesired = history->desired(c.history);

        // The current source desired state cannot retire before this Mux candidate commits or is abandoned.
        return sourceDesired ? core::detail::SubscriptionStateAccess::ownedIndexBytes(*sourceDesired) : 0;
    }();
    auto next = [&] {
        switch (kind) {
        case detail::QueueCommandKind::ADD:
            return Access::prepareAdd(interest, c.interest, input, work.interest, &pressure, intrinsicSourceBytes);
        case detail::QueueCommandKind::REMOVE:
            return Access::prepareRemove(interest, c.interest, keys, work.interest, &pressure, intrinsicSourceBytes);
        case detail::QueueCommandKind::REPLACE:
            return Access::prepareReplace(interest, c.interest, input, work.interest, &pressure, intrinsicSourceBytes);
        case detail::QueueCommandKind::CLEAR:
            return Access::prepareReplace(interest, c.interest, {}, work.interest, &pressure, intrinsicSourceBytes);
        }

        std::terminate();
    }();

    if (!next) {
        if (pressure == core::detail::RecordBlockError::WOULD_BLOCK) {
            return std::unexpected(QueueFailure{QueueError::BUSY, {}});
        }

        return std::unexpected(sourceFailure(next.error()));
    }

    StagedInterest staged(ledger->lane ? &interest : nullptr, *next);

    using Stream = Replacement::Stream;
    using Ticker = Replacement::Ticker;
    using History = Replacement::History;
    using Source = decltype(Replacement::source);
    const auto desired = detail::MuxStateAccess::entries(interest, *next, c.interest);

    if (!desired)
        return std::unexpected(sourceFailure(desired.error()));

    const bool restart = history && c.statistics && [&] {
        std::lock_guard lock(c.statistics->mutex);

        return c.statistics->historyReplayRequired;
    }();

    constexpr auto releaseBytes =
        sizeof(std::shared_ptr<const detail::QueueRecord>) + 2 * sizeof(core::DeliveryProjectionMask);
    const auto discarded = restart ? sum(c.size, history->pendingCount(c.history)) : 0;

    // publishReplace consumes the range selections without further fallible work charges.
    spend(work, product(sum(c.size, c.streamRange.size), 2), 0, 0,
          sum(sum(product(c.size, restart ? releaseBytes : sizeof(core::DeliveryProjectionMask)),
                  restart && c.size ? c.port->budget->limits.recordBytes : 0),
              product(c.streamRange.size, product(sizeof(detail::StreamRange), 2))));

    for (std::size_t i = 0; i < c.streamRange.size; ++i) {
        auto &range = c.streamRange.at(i);
        const auto mask = detail::MuxStateAccess::projectionMask(interest, *next, c.interest,
                                                                 range.owner->common.projections, work.interest);

        if (!mask)
            return std::unexpected(sourceFailure(mask.error()));

        range.selection = *mask & range.remaining;
    }

    for (std::size_t i = 0; i < c.size; ++i) {
        const auto slot = (c.head + i) % c.records.size();

        if (restart) {
            c.selection[i] = 0;
            continue;
        }

        const auto mask = detail::MuxStateAccess::projectionMask(interest, *next, c.interest,
                                                                 c.records[slot]->view.projections, work.interest);

        if (!mask)
            return std::unexpected(sourceFailure(mask.error()));

        c.selection[i] = static_cast<std::uint8_t>(*mask & c.remaining[slot]);
    }

    // Both Mux banks must survive source preparation; other INDEX owners may release their own occupancy.
    const auto intrinsicSiblingBytes = ledger->lane ? interest.storageBytes() : 0;

    if (stream) {
        const auto aggregate = detail::MuxStateAccess::aggregate(interest, *next);

        if (!aggregate)
            return std::unexpected(sourceFailure(aggregate.error()));

        auto source = Stream::prepare(*stream, *aggregate, work.desired, &pressure, intrinsicSiblingBytes);

        if (!source && pressure == core::detail::RecordBlockError::WOULD_BLOCK) {
            return std::unexpected(QueueFailure{QueueError::BUSY, {}});
        }

        if (!source)
            return std::unexpected(sourceFailure(source.error()));

        return Replacement{this, &c, std::move(staged), Source(std::move(*source)), {}, false, 0};
    }

    detail::Vector<core::SubscriptionRequest> temporary(requests.get_allocator());
    auto &buffer = ledger->lane ? temporary : requests;
    std::optional<detail::Vector<Mapping>> mapping;
    std::size_t mappingSymbolUnits = 0;

    if (ledger->lane) {
        const auto count = desired->size();
        const auto visits = ticker ? 0 : product(count, count);
        std::size_t text = 0;
        spend(work, count);

        for (const auto &entry : *desired) {
            text = sum(text, entry.key.symbol.size());
        }

        mappingSymbolUnits = text;
        spend(work, sum(product(visits, 2), product(count, 4)), 0, ticker ? 0 : product(text, product(count, 2)),
              product(count, sum(sizeof(Mapping), sizeof(core::SubscriptionRequest))));
        const auto oldMapping = product(c.mapping.capacity(), sizeof(Mapping));
        const auto newMapping = count != c.mapping.size() ? product(count, sizeof(Mapping)) : 0;
        // This head and the active arrays cannot retire until the replacement is published or rejected.
        detail::requireMetadataCapacity(
            *c.budget, sum(commandBacking, sum(c.budget->dataMetadataBytes, sum(oldMapping, newMapping))),
            product(count, sizeof(core::SubscriptionRequest)));
        buffer.resize(count);

        if (count != c.mapping.size()) {
            mapping.emplace(c.mapping.get_allocator());
            mapping->resize(count);
        }
    }

    for (std::size_t i = 0; i < desired->size(); ++i) {
        const auto &entry = (*desired)[i];
        buffer[i] = {entry.key, entry.historyBound, entry.projectionMask};
    }

    struct ResetRequests {
        std::span<core::SubscriptionRequest> inputs;

        ~ResetRequests() {
            std::ranges::fill(inputs, core::SubscriptionRequest{});
        }
    } cleanup{std::span(buffer).first(desired->size())};

    auto matches = [&](std::span<const core::SubscriptionEntry> entries) {
        return entries.size() <= (mapping ? mapping->size() : c.mapping.size()) &&
               std::ranges::all_of(entries, [&](const auto &entry) {
                   return std::ranges::any_of(*desired, [&](const auto &wanted) {
                       return entry.key.selector == wanted.key.selector &&
                              entry.key.context.matches(wanted.key.context) && entry.key.symbol == wanted.key.symbol;
                   });
               });
    };

    if (ticker) {
        auto source = Ticker::prepareReplace(*ticker, c.ticker, cleanup.inputs, work.desired, work.ticker, &pressure,
                                             intrinsicSiblingBytes);

        if (!source) {
            if (pressure == core::detail::RecordBlockError::WOULD_BLOCK) {
                return std::unexpected(QueueFailure{QueueError::BUSY, {}});
            }

            return std::unexpected(source.error().subscription ? sourceFailure(*source.error().subscription)
                                                               : sourceFailure(source.error().error));
        }

        if (ledger->lane) {
            const auto entries = Ticker::entries(*ticker, *source);
            const auto comparisons = std::bit_width(entries.size());
            // Fund validation and publication, each with one provenance check and at most bit_width(M)
            // key comparisons. Each comparison inspects at most two copies of the queried UTF-16 text.
            constexpr std::size_t LOOKUP_PASSES = 2;
            const auto visits = product(product(desired->size(), sum(comparisons, 1)), LOOKUP_PASSES);
            const auto symbolUnits = product(product(mappingSymbolUnits, comparisons), 2 * LOOKUP_PASSES);
            spend(work, visits, 0, symbolUnits);
            std::size_t found = 0;

            for (const auto &wanted : *desired) {
                if (Ticker::find(*ticker, *source, wanted.key))
                    ++found;
            }

            if (entries.size() > (mapping ? mapping->size() : c.mapping.size()) || found != entries.size())
                return std::unexpected(QueueFailure{QueueError::INVALID_STATE, {}});
        } else if (!matches(Ticker::entries(*ticker, *source))) {
            return std::unexpected(QueueFailure{QueueError::INVALID_STATE, {}});
        }

        return Replacement{this, &c, std::move(staged), Source(std::move(*source)), std::move(mapping), false, 0};
    }

    auto source = History::prepare(*history, c.history, cleanup.inputs, work.desired, work.history, restart, &pressure,
                                   intrinsicSiblingBytes);

    if (!source) {
        if (pressure == core::detail::RecordBlockError::WOULD_BLOCK) {
            return std::unexpected(QueueFailure{QueueError::BUSY, {}});
        }

        return std::unexpected(source.error().subscriptionError ? sourceFailure(*source.error().subscriptionError)
                                                                : sourceFailure(source.error().error));
    }

    if (!matches(History::entries(*source)))
        return std::unexpected(QueueFailure{QueueError::INVALID_STATE, {}});

    return Replacement{this, &c, std::move(staged), Source(std::move(*source)), std::move(mapping), restart, discarded};
} catch (core::detail::RecordBlockError error) {
    return std::unexpected(QueueFailure{
        error == core::detail::RecordBlockError::WOULD_BLOCK ? QueueError::BUSY : QueueError::RESOURCE_LIMIT, {}});
} catch (const std::bad_alloc &) {
    return std::unexpected(QueueFailure{QueueError::ALLOCATION_FAILURE, {}});
} catch (QueueError error) {
    return std::unexpected(QueueFailure{error, {}});
}

MuxChange MuxQueue::State::publishReplace(Replacement replacement, std::size_t selectors, std::uint64_t revision,
                                          bool countCommand) noexcept {
    auto &s = *replacement.owner;
    auto &c = *replacement.client;
    using Stream = Replacement::Stream;
    using Ticker = Replacement::Ticker;
    using History = Replacement::History;
    collectors::HistoryEpochToken epoch;

    if (s.history)
        epoch = History::epoch(std::get<History::Candidate>(replacement.source));

    const auto applied = detail::MuxStateAccess::commitReplace(s.interest, replacement.interest);

    if (!applied)
        std::terminate();

    const core::SubscriptionState *view = nullptr;

    if (s.stream) {
        if (!Stream::commit(*s.stream, std::move(std::get<Stream::Candidate>(replacement.source))))
            std::terminate();
    } else if (s.ticker) {
        if (!Ticker::commitReplace(*s.ticker, std::move(std::get<Ticker::PreparedReplace>(replacement.source))))
            std::terminate();

        view = s.ticker->desired(c.ticker);
    } else {
        static_cast<void>(History::commit(*s.history, std::move(std::get<History::Candidate>(replacement.source))));
        view = s.history->desired(c.history);
    }

    if (view) {
        if (replacement.mapping) {
            c.mapping.swap(*replacement.mapping);
        }

        const auto desired = s.interest.clientEntries(c.interest);

        for (auto &old : c.mapping)
            old = {};

        c.mappingCount = 0;

        if (s.ledger->lane && s.ticker) {
            // Commit may replace the source backing. Reacquire its entries and preserve their encounter order.
            const auto entries = view->entries();
            c.mappingCount = entries.size();

            for (const auto &wanted : *desired) {
                const auto *entry = core::detail::SubscriptionStateAccess::find(*view, wanted.key);

                if (!entry)
                    continue;

                const auto position = static_cast<std::size_t>(entry - entries.data());
                c.mapping[position] = {entry->key,
                                       entry->membership,
                                       wanted.membership,
                                       entry->historyBound,
                                       view->revision(),
                                       epoch,
                                       {wanted.membership, wanted.projectionMask, wanted.projectionMemberships}};
            }
        } else {
            for (const auto &entry : view->entries()) {
                const auto match = std::ranges::find_if(*desired, [&](const auto &wanted) {
                    return entry.key.selector == wanted.key.selector && entry.key.context.matches(wanted.key.context) &&
                           entry.key.symbol == wanted.key.symbol;
                });
                c.mapping[c.mappingCount++] = {
                    entry.key,
                    entry.membership,
                    match->membership,
                    entry.historyBound,
                    view->revision(),
                    epoch,
                    {match->membership, match->projectionMask, match->projectionMemberships}};
            }
        }
    }

    std::size_t removed = 0;

    for (std::size_t i = 0; i < c.streamRange.size; ++i) {
        auto &range = c.streamRange.at(i);
        removed += range.count * (std::popcount(range.remaining) - std::popcount(range.selection));
        range.remaining = range.selection;
    }

    for (std::size_t i = 0; i < c.size; ++i) {
        const auto slot = (c.head + i) % c.records.size();
        removed +=
            std::popcount(c.remaining[slot]) - std::popcount(static_cast<core::DeliveryProjectionMask>(c.selection[i]));
        c.remaining[slot] = c.selection[i];

        if (replacement.restartHistory)
            c.records[slot].reset();
    }

    if (replacement.restartHistory) {
        count(c.counts.discarded, replacement.discarded, c.counts.saturated);
        count(s.counts.discarded, replacement.discarded, s.counts.saturated);
        c.head = c.size = 0;
    }

    core::detail::updateDelivery(c.statistics, [&](auto &stats) {
        stats.pendingEvents -= removed;
        stats.discardedEvents.add(removed);
    });

    c.desiredRevision = c.mappingRevision = applied->revision;
    c.candidateLogicalSelectors = selectors;
    c.candidateLogicalRevision = revision;
    c.historyReplay = c.historyReplayCommitted = replacement.restartHistory;
    c.sync = false;

    if (countCommand) {
        count(c.counts.commandsApplied, 1, c.counts.saturated);
        count(s.counts.commandsApplied, 1, s.counts.saturated);
    }

    s.publishState(c);

    return *applied;
}

std::expected<void, QueueFailure> detail::QueueReplaceAccess::replace(std::span<const QueueReplacement> replacements,
                                                                      std::size_t selectors, std::uint64_t revision,
                                                                      PrepareAggregate prepareAggregate,
                                                                      void *argument) {
    using State = MuxQueue::State;

    if (replacements.empty() || replacements.size() > 3)
        return std::unexpected(QueueFailure{QueueError::INVALID_CONFIGURATION, {}});

    std::array<std::optional<State::Replacement>, 3> prepared;
    std::array<State *, 3> owners{};
    std::array<State::Client *, 3> clients{};

    try {
        for (std::size_t i = 0; i < replacements.size(); ++i) {
            const auto &input = replacements[i];

            if (!input.queue || !input.handle || !input.work || !input.queue->state_)
                throw QueueError::INVALID_CONFIGURATION;

            auto &owner = *input.queue->state_;

            if (std::ranges::find(owners, &owner) != owners.end())
                throw QueueError::INVALID_CONFIGURATION;

            if (owner.executing)
                throw QueueError::REENTRANT;

            if (owner.state != QueueState::OPEN || owner.stopMode)
                throw QueueError::CLOSING;

            auto *client = owner.client(*input.handle);

            if (!client || client->closing || client->port->stop.load())
                throw QueueError::CLOSING;

            if (owner.reset.phase != ResetPhase::NONE || client->port->advertisedNotice.load() || client->sync ||
                owner.unionDirty || owner.pendingPhase == State::Pending::ROUTING)
                throw QueueError::BUSY;

            owners[i] = &owner;
            clients[i] = client;
        }

        for (std::size_t i = 0; i < replacements.size(); ++i) {
            const auto &input = replacements[i];
            auto candidate = owners[i]->prepareReplace(*clients[i], input.requests, *input.work);

            if (!candidate)
                return std::unexpected(candidate.error());

            prepared[i].emplace(std::move(*candidate));
        }

        if (prepareAggregate) {
            for (std::size_t i = 0; i < replacements.size(); ++i) {
                const auto candidate = detail::MuxStateAccess::aggregate(owners[i]->interest, prepared[i]->interest);

                if (!candidate)
                    return std::unexpected(sourceFailure(candidate.error()));

                const auto staged = prepareAggregate(argument, i, *candidate);

                if (!staged)
                    return staged;
            }
        }

        for (std::size_t i = 0; i < replacements.size(); ++i)
            State::publishReplace(std::move(*prepared[i]), selectors, revision);

        for (std::size_t i = 0; i < replacements.size(); ++i)
            owners[i]->publishMapping(*clients[i]);

        return {};
    } catch (core::detail::RecordBlockError error) {
        return std::unexpected(QueueFailure{
            error == core::detail::RecordBlockError::WOULD_BLOCK ? QueueError::BUSY : QueueError::RESOURCE_LIMIT, {}});
    } catch (const std::bad_alloc &) {
        return std::unexpected(QueueFailure{QueueError::ALLOCATION_FAILURE, {}});
    } catch (QueueError error) {
        return std::unexpected(QueueFailure{error, {}});
    }
}

std::expected<bool, QueueFailure> MuxQueue::State::sync(Client &c, QueueWork &work) try {
    if (!c.sync || c.closing || routeOffer.active) {
        return false;
    }

    spend(work,
          sum(sum(product(interestLimits.entries, interestLimits.entries), product(interestLimits.entries, 4)),
              clients.size()),
          0, product(product(interestLimits.entries, interestLimits.entries), interestLimits.symbolUnits),
          sum(product(interestLimits.entries, product(sum(sizeof(Mapping), sizeof(core::SubscriptionRequest)), 2)),
              product(clients.size(), sizeof(Client))));
    const auto desired = interest.clientEntries(c.interest);

    if (!desired) {
        return std::unexpected(sourceFailure(desired.error()));
    }

    if (ledger->lane) {
        detail::Vector<core::SubscriptionRequest> input(requests.get_allocator());
        spend(work, desired->size(), 0, 0, product(desired->size(), sizeof(core::SubscriptionRequest)));
        input.reserve(desired->size());

        for (const auto &entry : *desired) {
            input.push_back({entry.key, entry.historyBound, entry.projectionMask});
        }

        auto staged = prepareReplace(c, input, work);

        if (!staged) {
            if (staged.error().error == QueueError::BUSY) {
                return false;
            }

            return std::unexpected(staged.error());
        }

        publishReplace(std::move(*staged), c.candidateLogicalSelectors, c.candidateLogicalRevision, false);
        publishMapping(c);

        return true;
    }

    if (stream) {
        if (auto pruned = pruneQueuedProjections(c, work); !pruned) {
            return std::unexpected(pruned.error());
        }

        if (!unionDirty) {
            c.sync = false;
            c.mappingRevision = c.desiredRevision;
            publishMapping(c);
            publishState(c);

            return true;
        }

        const auto entries = interest.aggregateEntries();
        auto result = stream->replace(entries, work.desired);

        if (!result) {
            if (result.error() == core::SubscriptionError::WORK_LIMIT) {
                return std::unexpected(QueueFailure{QueueError::WORK_LIMIT, {}});
            }

            fail(c, sourceFailure(result.error()));

            return true;
        }

        unionDirty = false;
        unionOrigin.reset();

        for (auto &peer : clients) {
            if (peer && !peer->closing) {
                peer->sync = false;
                peer->mappingRevision = peer->desiredRevision;
                publishMapping(*peer);
                publishState(*peer);
            }
        }

        return true;
    }

    for (auto &old : c.mapping)
        old = Mapping{};

    c.mappingCount = 0;
    clearMappingStatistics(c);

    struct ClearRequests {
        State &s;
        std::size_t count;

        ~ClearRequests() {
            for (std::size_t i = 0; i < count; ++i)
                s.requests[i] = {};
        }
    } clearRequests{*this, desired->size()};

    for (std::size_t i = 0; i < desired->size(); ++i) {
        requests[i] = {(*desired)[i].key, (*desired)[i].historyBound, (*desired)[i].projectionMask};
    }

    const auto candidate = std::span<const core::SubscriptionRequest>(requests.data(), desired->size());

    if (ticker) {
        auto result = ticker->replace(c.ticker, candidate, work.desired, work.ticker);

        if (!result) {
            if (result.error().error == collectors::TickerError::WORK_LIMIT ||
                result.error().subscription == core::SubscriptionError::WORK_LIMIT) {
                return std::unexpected(QueueFailure{QueueError::WORK_LIMIT, {}});
            }

            fail(c, sourceFailure(result.error().error));

            return true;
        }
    } else {
        const bool replay = c.historyReplay && !c.historyReplayCommitted;
        const auto oldPending = replay ? history->pendingCount(c.history) : 0;
        const auto discardedTotal = replay ? sum(c.size, oldPending) : 0;

        if (replay) {
            // Fund every potentially last detached-record release before the source transaction can commit.
            constexpr auto FIFO_RELEASE_BYTES =
                sizeof(std::shared_ptr<const detail::QueueRecord>) + 2 * sizeof(core::DeliveryProjectionMask);
            spend(work, c.size, 0, 0,
                  sum(product(c.size, FIFO_RELEASE_BYTES), c.size ? c.port->budget->limits.recordBytes : 0));
        }

        auto result = replay ? collectors::detail::HistoryReplayAccess::replace(*history, c.history, candidate,
                                                                                work.desired, work.history)
                             : history->replace(c.history, candidate, work.desired, work.history);

        if (!result) {
            if (result.error().error == collectors::HistoryError::WORK_LIMIT ||
                result.error().subscriptionError == core::SubscriptionError::WORK_LIMIT) {
                return std::unexpected(QueueFailure{QueueError::WORK_LIMIT, {}});
            }

            fail(c, sourceFailure(result.error().error));

            return true;
        }

        if (replay) {
            std::size_t discardedWeight = 0;

            for (std::size_t index = 0; index < c.size; ++index) {
                const auto slot = (c.head + index) % c.records.size();
                discardedWeight += static_cast<std::size_t>(std::popcount(c.remaining[slot]));
                c.records[slot].reset();
                c.remaining[slot] = 0;
            }

            c.head = 0;
            c.size = 0;
            count(c.counts.discarded, discardedTotal, c.counts.saturated);
            count(counts.discarded, discardedTotal, counts.saturated);
            core::detail::updateDelivery(c.statistics, [&](auto &s) {
                s.pendingEvents -= discardedWeight;
                s.discardedEvents.add(discardedWeight);
            });
            c.historyReplayCommitted = true;
        }
    }

    const auto *view = ticker ? ticker->desired(c.ticker) : history->desired(c.history);

    if (!view) {
        fail(c, {QueueError::INVALID_STATE, {}});

        return true;
    }

    // Source keys own these internal text borrows; no mapping span escapes into detached records.
    c.mappingCount = 0;

    for (const auto &entry : view->entries()) {
        const MuxEntry *match = nullptr;

        for (const auto &wanted : *desired) {
            if (entry.key.selector == wanted.key.selector && entry.key.context.matches(wanted.key.context) &&
                entry.key.symbol == wanted.key.symbol) {
                match = &wanted;
                break;
            }
        }

        if (!match) {
            fail(c, {QueueError::INVALID_STATE, {}});

            return true;
        }

        Mapping m{entry.key, entry.membership, match->membership, entry.historyBound, view->revision(), {}};
        m.projections.physical = match->membership;
        m.projections.mask = match->projectionMask;
        m.projections.memberships = match->projectionMemberships;

        if (history) {
            auto status = history->rangeStatus(c.history, entry.key, work.history);

            if (!status) {
                if (status.error().error == collectors::HistoryError::WORK_LIMIT) {
                    return std::unexpected(QueueFailure{QueueError::WORK_LIMIT, {}});
                }

                fail(c, sourceFailure(status.error().error));

                return true;
            }

            m.sourceEpoch = status->epoch;
        }

        c.mapping[c.mappingCount++] = std::move(m);
    }

    if (auto pruned = pruneQueuedProjections(c, work); !pruned) {
        return std::unexpected(pruned.error());
    }

    c.sync = false;
    c.mappingRevision = c.desiredRevision;
    publishMapping(c);
    publishState(c);

    return true;
} catch (core::detail::RecordBlockError error) {
    if (error == core::detail::RecordBlockError::WOULD_BLOCK) {
        return false;
    }

    return std::unexpected(QueueFailure{QueueError::RESOURCE_LIMIT, {}});
}

std::expected<bool, QueueFailure> MuxQueue::State::command(Client &c, QueueWork &work) {
    auto &p = *c.port;

    if (!c.closing && (c.sync || (stream && (unionDirty || pendingPhase == Pending::ROUTING)))) {
        return false;
    }

    detail::QueueCommand *cmd = nullptr;
    {
        std::lock_guard lock(p.mutex);

        if (!p.size) {
            return false;
        }

        cmd = p.firstNative ? static_cast<detail::QueueCommand *>(p.firstNative.get()) : &p.commands[p.head];
    }
    const bool native = static_cast<bool>(ledger->lane);

    if (!native || c.closing || p.stop.load()) {
        debit(work.commands, 1);
    }

    spend(work, sum(cmd->count, 4), 0, 0,
          sum(sizeof(MuxCommandResult),
              sum(sizeof(Client),
                  product(cmd->count, sum(sizeof(core::SubscriptionKey), sizeof(core::SubscriptionRequest))))));
    MuxCommandResult result{cmd->completion->id, CommandStatus::CANCELLED_CLOSING, interest.revision(), false, {}};

    if (native && !c.closing && !p.stop.load()) {
        const auto input = std::span(cmd->requests).first(cmd->count);
        const auto keys = std::span(cmd->keys).first(cmd->count);
        const auto control = ledger->controlBytes[static_cast<std::size_t>(detail::ControlKind::COMPLETION)];
        const auto commandBacking = sum(sum(sizeof(detail::NativeCommand), control),
                                        sum(product(cmd->requests.capacity(), sizeof(core::SubscriptionRequest)),
                                            sum(product(cmd->keys.capacity(), sizeof(core::SubscriptionKey)),
                                                product(cmd->text.capacity(), sizeof(char16_t)))));
        auto staged = prepareReplace(c, input, work, cmd->kind, keys, commandBacking);

        if (!staged) {
            const auto error = staged.error();

            if (error.error == QueueError::BUSY) {
                return false;
            }

            if (error.error == QueueError::WORK_LIMIT || error.error == QueueError::ALLOCATION_FAILURE) {
                return std::unexpected(error);
            }

            result.status = CommandStatus::REJECTED;
            const auto *cause = error.source ? std::get_if<MuxError>(&*error.source) : nullptr;
            result.error = cause ? *cause : MuxError::RESOURCE_LIMIT;
            count(c.counts.commandsRejected, 1, c.counts.saturated);
            count(counts.commandsRejected, 1, counts.saturated);
        } else {
            auto selectors = c.candidateLogicalSelectors;
            auto revision = c.candidateLogicalRevision;

            if (c.statistics) {
                std::lock_guard lock(c.statistics->mutex);
                selectors = c.statistics->submittedSelectors;
                revision = c.statistics->submittedDesiredRevision;
            }

            const auto applied = publishReplace(std::move(*staged), selectors, revision);
            publishMapping(c);
            result.status = CommandStatus::APPLIED;
            result.revision = applied.revision;
            result.changed = applied.changed;
        }
    } else if (!c.closing && !p.stop.load()) {
        const auto input = std::span<const core::SubscriptionRequest>(cmd->requests.data(), cmd->count);
        const auto keys = std::span<const core::SubscriptionKey>(cmd->keys.data(), cmd->count);
        std::expected<MuxChange, MuxError> applied = std::unexpected(MuxError::INVALID_STATE);

        switch (cmd->kind) {
        case detail::QueueCommandKind::ADD:
            applied = interest.add(c.interest, input, work.interest);
            break;
        case detail::QueueCommandKind::REMOVE:
            applied = interest.remove(c.interest, keys, work.interest);
            break;
        case detail::QueueCommandKind::REPLACE:
            applied = interest.replace(c.interest, input, work.interest);
            break;
        case detail::QueueCommandKind::CLEAR:
            applied = interest.clear(c.interest, work.interest);
            break;
        }

        if (!applied && applied.error() == MuxError::WORK_LIMIT) {
            return std::unexpected(QueueFailure{QueueError::WORK_LIMIT, {}});
        }

        if (applied) {
            result.status = CommandStatus::APPLIED;

            if (c.statistics) {
                std::lock_guard lock(c.statistics->mutex);
                c.candidateLogicalSelectors = c.statistics->submittedSelectors;
                c.candidateLogicalRevision = c.statistics->submittedDesiredRevision;
                c.historyReplay = history && c.statistics->historyReplayRequired;
                c.historyReplayCommitted = false;
            }

            result.revision = applied->revision;
            result.changed = applied->changed;

            if (!applied->changed && !c.sync && !c.historyReplay)
                publishMapping(c);

            if (applied->changed || c.historyReplay) {
                c.desiredRevision = applied->revision;
                c.sync = true;

                if (stream) {
                    unionDirty = true;
                    unionOrigin = p.slot;
                }

                publishState(c);
            }

            count(c.counts.commandsApplied, 1, c.counts.saturated);
            count(counts.commandsApplied, 1, counts.saturated);
        } else {
            result.status = CommandStatus::REJECTED;
            result.error = applied.error();
            count(c.counts.commandsRejected, 1, c.counts.saturated);
            count(counts.commandsRejected, 1, counts.saturated);
        }
    } else {
        count(c.counts.commandsCancelled, 1, c.counts.saturated);
        count(counts.commandsCancelled, 1, counts.saturated);
    }

    auto completion = cmd->completion;
    detail::Object<detail::NativeCommand> retired;
    {
        std::lock_guard lock(completion->mutex);
        completion->result = result;
    }
    {
        std::lock_guard lock(p.mutex);

        if (p.firstNative) {
            retired = std::move(p.firstNative);
            p.firstNative = std::move(retired->next);

            if (!p.firstNative) {
                p.lastNative = nullptr;
            }
        } else {
            for (std::size_t i = 0; i < cmd->count; ++i) {
                cmd->requests[i] = {};
                cmd->keys[i] = {};
            }

            cmd->count = 0;
            cmd->completion.reset();
            cmd->occupied = false;
            p.head = (p.head + 1) % p.commands.size();
        }

        --p.size;
    }

    return true;
}

std::expected<bool, QueueFailure> MuxQueue::State::route(Client &c, QueueWork &work, bool retainedOnly) {
    if (stream || c.sync || c.sourceClosed || (c.closing && c.stopMode == 2)) {
        return false;
    }

    spend(work, 4, 0, 0, sum(sizeof(Client), sizeof(QueueCounts)));
    try {
        std::shared_ptr<const detail::QueueRecord> value;
        FifoGrowth growth(c);
        bool unwanted = false, overflow = false;
        std::size_t offeredWeight = 0, businessWeight = 0;

        if (ticker) {
            bool aggregating = false;
            bool waiting = false;

            if (c.statistics && !c.closing) {
                std::lock_guard lock(c.statistics->mutex);
                const auto requested =
                    std::max(c.statistics->endpointAggregationPeriod,
                             c.statistics->subscriptionAggregationPeriod.value_or(std::chrono::milliseconds{0}));
                waiting = std::chrono::steady_clock::now() < c.statistics->nextAggregationDelivery;
                aggregating = requested.count() != 0 || waiting ||
                              (c.paused && c.statistics->selectedAggregationPeriod.count() != 0);
            }

            if (aggregating && (c.paused || c.size >= c.port->budget->limits.batchRecords)) {
                c.aggregationCollecting = false;

                return false;
            }

            auto offer =
                waiting ? ticker->frontWithPolicy(c.ticker, work.ticker, collectors::TickerOfferPolicy::INITIAL_ONLY)
                        : ticker->front(c.ticker, work.ticker);

            if (!offer) {
                if (offer.error() == collectors::TickerError::WORK_LIMIT) {
                    return std::unexpected(QueueFailure{QueueError::WORK_LIMIT, {}});
                }

                if (offer.error() == collectors::TickerError::STALE) {
                    spend(work, clients.size(), 0, 0, product(clients.size(), sizeof(Client)));
                    failAll(sourceFailure(offer.error()));
                } else {
                    fail(c, sourceFailure(offer.error()));
                }

                return true;
            }

            if (!*offer) {
                c.aggregationCollecting = false;

                return false;
            }

            const auto &o = **offer;

            if (waiting && o.kind != collectors::TickerDeliveryKind::INITIAL) {
                c.aggregationCollecting = false;

                return false;
            }

            const auto &r = *o.value.sourceRecord;
            offeredWeight = o.projections.count();
            auto *m = mapping(c, {r.context, r.symbol}, work);
            unwanted = !m;

            if (m) {
                try {
                    growth.prepare(c, work);
                    const auto &original = o.value.rawSourceRecord ? *o.value.rawSourceRecord : r;
                    const RawSourceMetadata raw{
                        original.senderId,  original.cipher,           original.eventFlags,       original.removalTime,
                        original.fieldTime, o.value.bindingGeneration, original.tapeMessageTimeMs};
                    auto projections = m->projections;
                    projections.mask &= o.projections.mask;
                    businessWeight = projections.count();
                    value = record(c, {r.context, r.symbol}, {}, o.deliveryFlags, r.values, r.typedValues,
                                   std::move(projections), o.revision, raw, {}, work,
                                   retainedOnly && o.kind == collectors::TickerDeliveryKind::INITIAL,
                                   o.value.versionDefault, o.kind == collectors::TickerDeliveryKind::INITIAL);
                } catch (QueueError e) {
                    if (e != QueueError::RESOURCE_LIMIT) {
                        throw;
                    }

                    overflow = true;
                }
            }

            auto consumed = ticker->pop(c.ticker, work.ticker);

            if (!consumed) {
                if (consumed.error() == collectors::TickerError::WORK_LIMIT)
                    return std::unexpected(QueueFailure{QueueError::WORK_LIMIT, {}});

                fail(c, sourceFailure(consumed.error()));

                return true;
            }
        } else {
            auto offer = history->front(c.history, work.history);

            if (!offer) {
                if (offer.error().error == collectors::HistoryError::WORK_LIMIT) {
                    return std::unexpected(QueueFailure{QueueError::WORK_LIMIT, {}});
                }

                if (offer.error().error == collectors::HistoryError::STALE) {
                    spend(work, clients.size(), 0, 0, product(clients.size(), sizeof(Client)));
                    failAll(sourceFailure(offer.error().error));
                } else {
                    fail(c, sourceFailure(offer.error().error));
                }

                return true;
            }

            if (!*offer) {
                return false;
            }

            const auto &o = **offer;
            const auto &r = o.record;
            auto *m = mapping(c, {r.context, r.symbol}, work);
            unwanted = !m;

            if (m) {
                try {
                    growth.prepare(c, work);
                    std::optional<RawSourceMetadata> raw;
                    std::span<const std::int32_t> legacy;

                    if (o.sourceRecord) {
                        if (!o.trigger)
                            throw QueueError::INVALID_STATE;

                        const auto &s = *o.sourceRecord;
                        raw = RawSourceMetadata{s.senderId,         s.cipher,
                                                s.eventFlags,       s.removalTime,
                                                s.fieldTime,        o.trigger ? o.trigger->bindingGeneration : 0,
                                                s.tapeMessageTimeMs};
                        legacy = s.values;
                    }

                    businessWeight = m->projections.count();
                    value = record(c, {r.context, r.symbol}, r.rawTime, r.eventFlags, legacy, r.fields, m->projections,
                                   o.admissionRevision, raw, o.trigger, work,
                                   retainedOnly && o.kind == collectors::HistoryDeliveryKind::INITIAL, false,
                                   o.kind == collectors::HistoryDeliveryKind::INITIAL);
                } catch (QueueError e) {
                    if (e != QueueError::RESOURCE_LIMIT) {
                        throw;
                    }

                    overflow = true;
                }
            }

            auto consumed = history->pop(c.history, work.history);

            if (!consumed) {
                if (consumed.error().error == collectors::HistoryError::WORK_LIMIT)
                    return std::unexpected(QueueFailure{QueueError::WORK_LIMIT, {}});

                fail(c, sourceFailure(consumed.error().error));

                return true;
            }
        }

        if (ticker && offeredWeight > businessWeight) {
            core::detail::updateDelivery(c.statistics, [&](auto &s) {
                const auto retired = offeredWeight - businessWeight;
                s.pendingEvents -= retired;
                s.discardedEvents.add(retired);
            });
        }

        count(counts.collectorAcknowledged, 1, counts.saturated);
        count(c.counts.collectorAcknowledged, 1, c.counts.saturated);

        if (overflow) {
            fail(c, {QueueError::RESOURCE_LIMIT, {}});
            core::detail::updateDelivery(c.statistics, [&](auto &s) {
                s.droppedEvents.add(businessWeight);

                if (ticker) {
                    s.pendingEvents -= businessWeight;
                    s.evictedOverflowEvents.add(businessWeight);
                } else {
                    s.rejectedOverflowEvents.add(businessWeight);
                }
            });
            count(c.counts.discarded, 1, c.counts.saturated);
            count(counts.discarded, 1, counts.saturated);
        } else if (unwanted) {
            count(c.counts.withdrawn, 1, c.counts.saturated);
            count(counts.withdrawn, 1, counts.saturated);
        } else {
            growth.publish(c);
            enqueue(c, std::move(value));

            if (ticker && c.statistics && !c.closing) {
                std::lock_guard lock(c.statistics->mutex);
                const auto requested =
                    std::max(c.statistics->endpointAggregationPeriod,
                             c.statistics->subscriptionAggregationPeriod.value_or(std::chrono::milliseconds{0}));
                c.aggregationCollecting = requested.count() != 0 && c.size < c.port->budget->limits.batchRecords &&
                                          !c.records[(c.head + c.size - 1) % c.records.size()]->aggregationSnapshot;
            }
        }

        return true;
    } catch (core::detail::RecordBlockError error) {
        if (error == core::detail::RecordBlockError::WOULD_BLOCK) {
            return false;
        }

        return std::unexpected(QueueFailure{QueueError::RESOURCE_LIMIT, {}});
    } catch (QueueFailure e) {
        return std::unexpected(e);
    } catch (QueueError e) {
        return std::unexpected(QueueFailure{e, {}});
    } catch (const std::bad_alloc &) {
        return std::unexpected(QueueFailure{QueueError::ALLOCATION_FAILURE, {}});
    }
}

std::expected<bool, QueueFailure> MuxQueue::State::routeStream(QueueWork &work) {
    if (!stream || pendingPhase != Pending::ROUTING) {
        return false;
    }

    if (limits.resourcePolicy)
        return routeStreamBytes(work);

    struct Clear {
        State &s;
        bool active = false;
        bool rangeOnly = false;

        ~Clear() {
            if (active) {
                for (auto &client : s.clients)
                    if (client)
                        client->candidateRun.reset();

                if (rangeOnly) {
                    return;
                }

                for (auto &record : s.candidates)
                    record.reset();

                for (auto &offer : s.offers)
                    offer = {};

                for (auto &payload : s.sourcePayloads)
                    payload.reset();
            }
        }
    } clear{*this};

    try {
        const auto cells = product(clients.size(), limits.routeRecords);
        spend(work, sum(product(cells, 4), sum(product(clients.size(), 4), limits.routeRecords)), 0, 0,
              sum(product(cells, sum(product(sizeof(std::shared_ptr<const detail::QueueRecord>), 4),
                                     sum(sizeof(std::size_t), sizeof(QueueCounts)))),
                  sum(product(clients.size(), sum(sizeof(Client), product(sizeof(QueueCounts), 2))),
                      product(limits.routeRecords, sizeof(collectors::StreamDelivery)))));
        clear.active = true;
        std::fill(candidateCounts.begin(), candidateCounts.end(), 0);
        std::fill(candidateWeights.begin(), candidateWeights.end(), 0);
        std::fill(candidateFailure.begin(), candidateFailure.end(), 0);
        const bool rangeReady = std::ranges::all_of(clients, [](const auto &client) {
            return !client || client->sourceClosed || (client->closing && client->stopMode == 2) ||
                   client->port->stop.load() == 2 || (client->port->budget->limits.compactRecordArena && !client->size);
        });
        std::optional<collectors::detail::StreamRangeDelivery> range;

        if (rangeReady) {
            auto result =
                collectors::detail::StreamRetentionAccess::prepareRange(*stream, limits.routeRecords, work.stream);

            if (!result)
                return std::unexpected(result.error() == collectors::StreamError::WORK_LIMIT
                                           ? QueueFailure{QueueError::WORK_LIMIT, {}}
                                           : sourceFailure(result.error()));

            range = std::move(*result);
        }

        std::expected<std::span<const collectors::StreamDelivery>, collectors::StreamError> prepared;
        bool sharedInput = false;
        bool receivePerRow = false;

        if (range) {
            clear.rangeOnly = true;
        } else {
            prepared = stream->prepareBatch(offers, work.stream);

            if (!prepared)
                return std::unexpected(prepared.error() == collectors::StreamError::WORK_LIMIT
                                           ? QueueFailure{QueueError::WORK_LIMIT, {}}
                                           : sourceFailure(prepared.error()));

            spend(work, limits.routeRecords + prepared->size(), 0, 0,
                  product(prepared->size(), sizeof(std::shared_ptr<const core::detail::SharedRecordPayload>)));
            collectors::detail::StreamRetentionAccess::retainPrepared(*stream, *prepared, sourcePayloads);
            sharedInput = std::ranges::any_of(std::span(sourcePayloads).first(prepared->size()), [](const auto &owner) {
                return bool(owner);
            });
            receivePerRow =
                std::ranges::any_of(std::span(sourcePayloads).first(prepared->size()), [](const auto &owner) {
                    return owner && owner->selectionSensitive();
                });
        }

        for (std::size_t v = 0; v < clients.size(); ++v) {
            auto *c = clients[v].get();

            if (!c || c->sourceClosed || (c->closing && c->stopMode == 2) || c->port->stop.load() == 2) {
                continue;
            }

            if (range) {
                const auto &first = range->records.front();
                auto selected =
                    interest.selectProjections(c->interest, {range->context, first.symbol}, {}, work.interest);

                if (!selected)
                    return std::unexpected(sourceFailure(selected.error()));

                if (!selected->mask)
                    continue;

                candidateCounts[v] = range->records.size();
                candidateWeights[v] = product(range->records.size(), selected->count());

                const bool run = !range->payloads.front()->selectionSensitive();
                const bool metadataFits = run ? c->streamRange.size < c->streamRange.ranges.size()
                                              : range->records.size() <= c->records.size() - c->size;

                if (!metadataFits) {
                    candidateFailure[v] = limits.resourcePolicy ? 2 : 1;
                    continue;
                }

                try {
                    if (!range->payloads.front()->selectionSensitive()) {
                        c->candidateRun = streamRun(*c, *range, *selected, work);
                    } else {
                        const bool share = receiveRangeFits(*c, *range, work);
                        clear.rangeOnly = false;

                        for (std::size_t i = 0; i < range->records.size(); ++i) {
                            const auto &r = range->records[i];
                            const auto &payload = range->payloads[i];
                            auto lease = share ? streamPayload(*c, payload, work)
                                               : std::shared_ptr<detail::ClientPayloadLease>{};
                            const RawSourceMetadata raw{r.senderId,         r.cipher,    r.eventFlags,
                                                        r.removalTime,      r.fieldTime, range->bindingGeneration,
                                                        r.tapeMessageTimeMs};
                            candidates[v * limits.routeRecords + i] =
                                record(*c, {range->context, r.symbol}, {}, r.eventFlags, r.values, r.typedValues,
                                       *selected, range->revision, raw, {}, work, false, false, false, {},
                                       std::move(lease), share ? payload.get() : nullptr);
                        }
                    }
                } catch (QueueError error) {
                    if (error != QueueError::RESOURCE_LIMIT)
                        throw;

                    candidateFailure[v] = 1;

                    for (std::size_t i = 0; i < candidateCounts[v]; ++i)
                        candidates[v * limits.routeRecords + i].reset();
                }
                continue;
            }

            std::shared_ptr<detail::RecordSlab> slab;
            const bool cacheSelections = c->port->budget->limits.compactRecordArena;
            const protocol::LiveRecordView *previous = nullptr;
            core::CapturedDeliveryProjections<MuxMembership> selected;

            for (std::size_t offerIndex = 0; offerIndex < prepared->size(); ++offerIndex) {
                const auto &offer = (*prepared)[offerIndex];
                const auto &r = *offer.record;
                bool reuse = false;

                if (previous && r.localId == previous->localId && r.context.matches(previous->context) &&
                    r.symbol.size() == previous->symbol.size()) {
                    spend(work, 1, 0, r.symbol.size());
                    reuse = r.symbol == previous->symbol;
                }

                if (!reuse) {
                    auto current = interest.selectProjections(c->interest, {r.context, r.symbol}, {}, work.interest);

                    if (!current)
                        return std::unexpected(sourceFailure(current.error()));

                    selected = std::move(*current);
                    previous = cacheSelections ? &r : nullptr;
                }

                if (!selected.mask) {
                    continue;
                }

                const auto index = candidateCounts[v]++;
                candidateWeights[v] = sum(candidateWeights[v], selected.count());

                if (candidateFailure[v]) {
                    continue;
                }

                if (index >= c->records.size() - c->size) {
                    candidateFailure[v] = limits.resourcePolicy ? 2 : 1;

                    for (std::size_t i = 0; i < index; ++i)
                        candidates[v * limits.routeRecords + i].reset();

                    continue;
                }

                try {
                    const auto &sourcePayload = sourcePayloads[offerIndex];
                    const bool receiveFallback = sourcePayload && sourcePayload->selectionSensitive();

                    if (index == 0 && sharedInput && !receivePerRow)
                        slab = streamSlab(*c, *prepared, work, sharedInput);

                    auto clientPayload = receiveFallback ? std::shared_ptr<detail::ClientPayloadLease>{}
                                                         : streamPayload(*c, sourcePayload, work);

                    const RawSourceMetadata raw{r.senderId,         r.cipher,    r.eventFlags,
                                                r.removalTime,      r.fieldTime, offer.bindingGeneration,
                                                r.tapeMessageTimeMs};
                    candidates[v * limits.routeRecords + index] =
                        record(*c, {r.context, r.symbol}, {}, r.eventFlags, r.values, r.typedValues, selected,
                               offer.revision, raw, {}, work, false, false, false, slab, clientPayload,
                               receiveFallback ? nullptr : sourcePayload.get());
                } catch (QueueError e) {
                    if (e != QueueError::RESOURCE_LIMIT) {
                        throw;
                    }

                    candidateFailure[v] = 1;

                    for (std::size_t i = 0; i < index; ++i) {
                        candidates[v * limits.routeRecords + i].reset();
                    }
                }
            }
        }

        auto acknowledged = stream->acknowledgeBatch(work.stream);

        if (!acknowledged) {
            if (acknowledged.error() == collectors::StreamError::WORK_LIMIT)
                return std::unexpected(QueueFailure{QueueError::WORK_LIMIT, {}});

            return std::unexpected(sourceFailure(acknowledged.error()));
        }

        count(counts.collectorAcknowledged, acknowledged->records, counts.saturated);
        count(counts.withdrawn, acknowledged->withdrawn, counts.saturated);

        for (std::size_t v = 0; v < clients.size(); ++v) {
            auto *c = clients[v].get();

            if (!c)
                continue;

            count(c->counts.collectorAcknowledged, candidateCounts[v], c->counts.saturated);

            if (candidateFailure[v]) {
                fail(*c, {QueueError::RESOURCE_LIMIT,
                          {},
                          candidateFailure[v] == 2 ? std::optional(QueueResourceSetting::CLIENT_METADATA_BYTES)
                                                   : std::nullopt});
                core::detail::updateDelivery(c->statistics, [&](auto &s) {
                    s.droppedEvents.add(candidateWeights[v]);
                    s.rejectedOverflowEvents.add(candidateWeights[v]);
                });
                count(c->counts.discarded, candidateCounts[v], c->counts.saturated);
                count(counts.discarded, candidateCounts[v], counts.saturated);
            } else if (c->candidateRun.count) {
                c->streamRange.push(std::move(c->candidateRun));
                count(c->counts.queueAdmitted, candidateCounts[v], c->counts.saturated);
                count(counts.queueAdmitted, candidateCounts[v], counts.saturated);
                core::detail::updateDelivery(c->statistics, [&](auto &s) {
                    s.admittedEvents.add(candidateWeights[v]);
                    s.pendingEvents += candidateWeights[v];
                });
            } else {
                for (std::size_t i = 0; i < candidateCounts[v]; ++i) {
                    enqueue(*c, std::move(candidates[v * limits.routeRecords + i]));
                }
            }
        }

        pendingRecords = stream->queuedRecords();

        if (!pendingRecords) {
            pending.reset();
            pendingPhase = Pending::NONE;
        }

        return true;
    } catch (QueueFailure e) {
        return std::unexpected(e);
    } catch (QueueError e) {
        return std::unexpected(QueueFailure{e, {}});
    } catch (const std::bad_alloc &) {
        return std::unexpected(QueueFailure{QueueError::ALLOCATION_FAILURE, {}});
    }
}

std::expected<bool, QueueFailure> MuxQueue::State::routeStreamBytes(QueueWork &work) {
    try {
        // Native receiving carries the typed field shape, as the other native families do.
        const auto legacy = [this](const protocol::LiveRecordView &row) {
            return ledger->lane && !row.typedValues.empty() ? std::span<const std::int32_t>{} : row.values;
        };

        if (!routeOffer.active) {
            if (ledger->lane && !prepareNativeStreamRoute(work)) {
                return false;
            }

            spend(work, sum(clients.size(), limits.routeRecords), 0, 0,
                  sum(product(clients.size(), sizeof(RouteClientCursor)),
                      product(limits.routeRecords, sizeof(collectors::StreamDelivery))));
            // Source shape chooses the shared offer; each client chooses its own paid FIFO representation.
            auto preparedRange =
                collectors::detail::StreamRetentionAccess::prepareRange(*stream, limits.routeRecords, work.stream);

            if (!preparedRange)
                return std::unexpected(sourceFailure(preparedRange.error()));

            auto range = std::move(*preparedRange);

            std::size_t size = 0;

            if (range) {
                size = range->records.size();
            } else {
                auto prepared = stream->prepareBatch(offers, work.stream);

                if (!prepared)
                    return std::unexpected(sourceFailure(prepared.error()));

                size = prepared->size();
            }

            const auto scratch = routeScratchBytes(clients.size());
            std::size_t prefix = 0, bytes = 0;

            for (; prefix < size; ++prefix) {
                const auto &r = range ? range->records[prefix] : *offers[prefix].record;
                spend(work, 1, r.typedValues.size());
                const auto rowBytes = sum(scratch, recordArenaBytes(r.symbol, legacy(r), r.typedValues));
                const auto quantum = limits.resourcePolicy->routeWorkBytes;

                if (prefix && (bytes >= quantum || rowBytes > quantum - bytes))
                    break;

                bytes = sum(bytes, rowBytes);
            }

            // Shortening is permitted only before any client commit. Once active, this same offer's suffix
            // survives all owner actions; consumer capacities never choose the shared source quantum.
            if (prefix < size) {
                if (range) {
                    auto prepared =
                        collectors::detail::StreamRetentionAccess::prepareRange(*stream, prefix, work.stream);

                    if (!prepared)
                        return std::unexpected(sourceFailure(prepared.error()));

                    range = std::move(*prepared);
                } else {
                    auto prepared = stream->prepareBatch(std::span(offers).first(prefix), work.stream);

                    if (!prepared)
                        return std::unexpected(sourceFailure(prepared.error()));
                }

                for (auto i = prefix; i < size; ++i)
                    offers[i] = {};

                size = prefix;
            }

            if (!range && !ledger->lane)
                collectors::detail::StreamRetentionAccess::retainPrepared(
                    *stream, std::span<const collectors::StreamDelivery>(offers).first(size), sourcePayloads);

            // Classification may exhaust work. Publish only these snapshots after every query succeeds.
            // An ABORT after its snapshot leaves the participant active for the ordinary exclusion frontier.
            constexpr std::size_t EXCLUDED_PARTICIPANT = 1;
            constexpr std::size_t EXCLUDED_WITH_GAP = 2;

            for (std::size_t slot = 0; slot < clients.size(); ++slot) {
                const auto &c = clients[slot];
                const bool excluded =
                    !c || c->sourceClosed || (c->closing && c->stopMode == 2) || c->port->stop.load() == 2;
                const bool gap = excluded && c && !c->sourceClosed && size && excludedStreamMaySelect(*c, 0, work);
                candidateCounts[slot] = (excluded ? EXCLUDED_PARTICIPANT : 0) | (gap ? EXCLUDED_WITH_GAP : 0);
            }

            routeOffer = {true, std::move(range), size, 0, 0};

            for (std::size_t slot = 0; slot < clients.size(); ++slot) {
                const auto &c = clients[slot];
                const bool excluded = (candidateCounts[slot] & EXCLUDED_PARTICIPANT) != 0;
                routeClients[slot] = {c ? c->port->generation : 0, 0, excluded};

                if ((candidateCounts[slot] & EXCLUDED_WITH_GAP) != 0) {
                    c->hadGap = c->epochGap = true;
                    c->unknownEligibility = true;
                }
            }

            return true;
        }

        // This minimum releases source ownership only. It never chooses another client's service prefix.
        spend(work, clients.size(), 0, 0, product(clients.size(), sizeof(RouteClientCursor)));
        auto watermark = routeOffer.count;

        for (std::size_t slot = 0; slot < clients.size(); ++slot) {
            auto &cursor = routeClients[slot];
            const auto &c = clients[slot];

            if (!c || c->port->generation != cursor.generation || c->sourceClosed || (c->closing && c->stopMode == 2) ||
                c->port->stop.load() == 2) {
                if (!cursor.excluded && c && c->port->generation == cursor.generation &&
                    (cursor.next < routeOffer.count ||
                     stream->queuedRecords() > routeOffer.count - routeOffer.consumed) &&
                    excludedStreamMaySelect(*c, cursor.next - routeOffer.consumed, work)) {
                    c->hadGap = c->epochGap = true;
                    c->unknownEligibility = true;
                }

                cursor.excluded = true;
            }

            if (!cursor.excluded)
                watermark = std::min(watermark, cursor.next);
        }

        if (watermark > routeOffer.consumed || watermark == routeOffer.count) {
            std::size_t releaseBytes = 0;

            // Capture client-specific source acknowledgements while the borrowed records are still alive.
            // Excluded participants contribute only their already committed prefix, never a fabricated tail.
            for (std::size_t slot = 0; slot < clients.size(); ++slot) {
                candidateCounts[slot] = 0;
                const auto &c = clients[slot];
                const auto &cursor = routeClients[slot];

                if (!c || c->port->generation != cursor.generation)
                    continue;

                const auto end = std::min(watermark, cursor.next);

                for (auto i = routeOffer.consumed; i < end; ++i) {
                    const auto &r = routeOffer.range ? routeOffer.range->records[i] : *offers[i].record;
                    const auto &context = routeOffer.range ? routeOffer.range->context : r.context;
                    auto selected = interest.selectProjections(c->interest, {context, r.symbol}, {}, work.interest);

                    if (!selected)
                        return std::unexpected(sourceFailure(selected.error()));

                    candidateCounts[slot] += selected->mask != 0;
                }
            }

            if (!routeOffer.range) {
                for (auto i = routeOffer.consumed; i < watermark; ++i)
                    if (sourcePayloads[i])
                        releaseBytes = sum(releaseBytes, sourcePayloads[i]->residentBytes());
            }

            if (ledger->lane && watermark == routeOffer.count) {
                preflightStreamScratchRetirement(work);
            }

            spend(work, watermark - routeOffer.consumed, 0, 0, releaseBytes);
            auto acknowledged = collectors::detail::StreamRetentionAccess::acknowledgePreparedPrefix(
                *stream, watermark - routeOffer.consumed, work.stream);

            if (!acknowledged)
                return std::unexpected(sourceFailure(acknowledged.error()));

            // No record/span dereference after ACK: a final Frame may already have been destroyed.
            if (!routeOffer.range) {
                for (auto i = routeOffer.consumed; i < watermark; ++i) {
                    offers[i] = {};
                    sourcePayloads[i].reset();
                }
            }

            pendingRecords = stream->queuedRecords();
            routeOffer.consumed = watermark;
            count(counts.collectorAcknowledged, acknowledged->records, counts.saturated);
            count(counts.withdrawn, acknowledged->withdrawn, counts.saturated);

            for (std::size_t slot = 0; slot < clients.size(); ++slot)
                if (clients[slot] && clients[slot]->port->generation == routeClients[slot].generation)
                    count(clients[slot]->counts.collectorAcknowledged, candidateCounts[slot],
                          clients[slot]->counts.saturated);

            if (watermark == routeOffer.count) {
                routeOffer = {};

                if (ledger->lane) {
                    retireStreamScratch();
                }

                if (!pendingRecords) {
                    pending.reset();
                    pendingPhase = Pending::NONE;
                    releaseStreamCommands();
                }
            }

            return true;
        }

        const auto firstParticipant = routeOffer.participant;

        for (std::size_t examined = 0; examined < clients.size(); ++examined) {
            const auto slot = (firstParticipant + examined) % clients.size();
            auto &cursor = routeClients[slot];

            if (cursor.excluded || cursor.next == routeOffer.count)
                continue;

            auto &c = *clients[slot];
            try {
                auto &budget = *c.port->budget;
                const auto &l = budget.limits;
                const auto begin = cursor.next;
                std::size_t next = begin, prepared = 0, weight = 0, pins = 0;
                detail::StreamRange run;

                struct Clear {
                    State &owner;
                    std::size_t slot;
                    std::size_t &count;
                    std::size_t &pins;

                    ~Clear() {
                        for (std::size_t i = 0; i < count; ++i)
                            owner.candidates[slot * owner.limits.routeRecords + i].reset();

                        for (std::size_t i = 0; i < pins; ++i)
                            owner.routePins[i].reset();
                    }
                } clear{*this, slot, prepared, pins};

                auto rowAt = [&](std::size_t i) -> const protocol::LiveRecordView & {
                    return routeOffer.range ? routeOffer.range->records[i] : *offers[i].record;
                };
                // Range rows may defer their schema context to the paid range owner.
                auto contextAt = [&](std::size_t i) -> const core::RecordContext & {
                    return routeOffer.range ? routeOffer.range->context : rowAt(i).context;
                };
                auto releasable = [&] {
                    return !c.paused && !c.sync && c.consumer && !c.port->advertisedNotice.load() &&
                           (c.size || c.streamRange.count);
                };
                bool pressure = false;
                auto region = QueueResourceSetting::CLIENT_RECORD_BYTES;

                // A packed run occupies one physical range slot, independent of its logical row count.
                // A single linear plan pins every group before one Run construction; the weak batch hint is not
                // authority.
                if (routeOffer.range && l.compactRecordArena &&
                    !routeOffer.range->payloads[begin]->selectionSensitive() && !c.size &&
                    c.streamRange.size < c.streamRange.ranges.size() &&
                    sum(ledger->controlBytes[static_cast<std::size_t>(detail::ControlKind::BATCH)],
                        sum(sizeof(MuxRecordView), sizeof(detail::StreamRange))) <= l.batchBytes) {
                    auto selected = interest.selectProjections(c.interest, {contextAt(begin), rowAt(begin).symbol}, {},
                                                               work.interest);

                    if (!selected)
                        return std::unexpected(sourceFailure(selected.error()));

                    if (!selected->mask) {
                        next = routeOffer.count;
                    } else {
                        auto range = *routeOffer.range;
                        range.records = range.records.subspan(begin);
                        range.payloads = range.payloads.subspan(begin);
                        try {
                            run = byteStreamRun(c, range, *selected, work, pins);
                            next += run.count;
                            prepared = run.count;
                            weight = product(run.count, selected->count());
                        } catch (QueueError error) {
                            if (error != QueueError::RESOURCE_LIMIT)
                                throw;

                            for (std::size_t i = 0; i < pins; ++i)
                                routePins[i].reset();

                            pins = 0;
                            // A selected independent row can still fit when a whole-owner/run representation cannot.
                        }
                    }
                }

                if (!run.count && next == begin) {
                    FifoGrowth growth(c);

                    auto freeSlots = c.records.size() - c.size;
                    bool shareRange = false;

                    if (!ledger->lane && routeOffer.range && l.compactRecordArena &&
                        routeOffer.range->payloads[begin]->selectionSensitive()) {
                        auto suffix = *routeOffer.range;
                        suffix.records = suffix.records.subspan(begin);
                        suffix.payloads = suffix.payloads.subspan(begin);
                        shareRange = receiveRangeFits(c, suffix, work);
                    }

                    for (; next < routeOffer.count; ++next) {
                        const auto &r = rowAt(next);
                        auto selected =
                            interest.selectProjections(c.interest, {contextAt(next), r.symbol}, {}, work.interest);

                        if (!selected)
                            return std::unexpected(sourceFailure(selected.error()));

                        if (!selected->mask)
                            continue;

                        if (ledger->lane && budget.logical && !prepared) {
                            const auto slotBytes = sum(sizeof(std::shared_ptr<const detail::QueueRecord>),
                                                       sum(sizeof(core::DeliveryProjectionMask), sizeof(std::uint8_t)));
                            const auto controls = sum(
                                ledger->controlBytes[static_cast<std::size_t>(detail::ControlKind::RECORD)],
                                sum(ledger->controlBytes[static_cast<std::size_t>(detail::ControlKind::BATCH)],
                                    sum(sizeof(std::shared_ptr<const detail::QueueRecord>), sizeof(MuxRecordView))));
                            const auto scratch =
                                sum(routeScratchBytes(clients.size()),
                                    product(clients.size(), sum(sizeof(RouteClientCursor), sizeof(std::size_t))));
                            const auto delivery = sum(controls, recordArenaBytes(r.symbol, legacy(r), r.typedValues));
                            const auto minimum = sum(nativeStreamFloor(work),
                                                     sum(scratch, sum(c.records.empty() ? slotBytes : 0, delivery)));

                            if (minimum > ledger->lane->capacity) {
                                throw core::detail::RecordBlockError::CAPACITY_EXCEEDED;
                            }
                        }

                        if (ledger->lane && !prepared && !freeSlots) {
                            try {
                                growth.prepare(c, work);
                                freeSlots = growth.records.size() - c.size;
                            } catch (QueueError error) {
                                if (error != QueueError::RESOURCE_LIMIT)
                                    throw;

                                pressure = true;
                                region = QueueResourceSetting::CLIENT_METADATA_BYTES;
                                break;
                            }
                        }

                        if (prepared == freeSlots) {
                            pressure = true;
                            region = QueueResourceSetting::CLIENT_METADATA_BYTES;
                            break;
                        }

                        try {
                            const auto &payload =
                                routeOffer.range ? routeOffer.range->payloads[next] : sourcePayloads[next];
                            // Native receiving copies each selected row into its independently paid client record.
                            // The legacy publisher cache owns a separate fixed index and keeps its existing share path.
                            auto plan = ledger->lane ? PayloadPlan{} : planPayload(c, payload, work);
                            bool share = !ledger->lane && payload &&
                                         (plan.lease || !payload->selectionSensitive() || shareRange);
                            const auto control = [&](detail::ControlKind kind) {
                                return ledger->controlBytes[static_cast<std::size_t>(kind)];
                            };

                            if (plan.lease &&
                                (control(detail::ControlKind::RECORD) > l.recordBytes - budget.recordBytes.load() ||
                                 control(detail::ControlKind::RECORD) >
                                     limits.recordBytes - ledger->recordBytes.load())) {
                                pressure = true;
                                break;
                            }

                            if (share && !plan.lease) {
                                const auto metadata = control(detail::ControlKind::RECORD);
                                share = sum(metadata, plan.consumer) <= l.recordBytes - budget.recordBytes.load() &&
                                        sum(metadata, plan.physical) <= limits.recordBytes - ledger->recordBytes.load();
                            }

                            if (!share) {
                                // Copy fallback must not keep an otherwise releasable whole accounting owner pinned.
                                plan = {};
                                spend(work, 1, r.typedValues.size());
                                const auto arena = l.compactRecordArena
                                                       ? recordArenaBytes(r.symbol, legacy(r), r.typedValues)
                                                       : l.recordArenaBytes;
                                const auto copied = sum(control(detail::ControlKind::RECORD), arena);

                                if (ledger->lane && budget.logical) {
                                    const auto callback = sum(
                                        control(detail::ControlKind::BATCH),
                                        sum(sizeof(std::shared_ptr<const detail::QueueRecord>), sizeof(MuxRecordView)));
                                    const auto available = ledger->lane->capacity - ledger->lane->used.load();

                                    // Every published row leaves a physically constructible first drain callback.
                                    // A work-only routing turn must not consume that margin with another client's row.
                                    if (sum(copied, callback) > available) {
                                        throw core::detail::RecordBlockError::WOULD_BLOCK;
                                    }
                                }

                                // Proven byte pressure needs neither a candidate allocation nor an exception.
                                // Borrowed fields are still validated afresh when a later attempt can construct it.
                                if (!ledger->lane && (copied > l.recordBytes - budget.recordBytes.load() ||
                                                      copied > limits.recordBytes - ledger->recordBytes.load())) {
                                    pressure = true;
                                    break;
                                }
                            }

                            auto lease = share ? acquirePayload(c, payload, plan, work)
                                               : std::shared_ptr<detail::ClientPayloadLease>{};
                            const auto binding =
                                routeOffer.range ? routeOffer.range->bindingGeneration : offers[next].bindingGeneration;
                            const auto revision = routeOffer.range ? routeOffer.range->revision : offers[next].revision;
                            const RawSourceMetadata raw{r.senderId,  r.cipher, r.eventFlags,       r.removalTime,
                                                        r.fieldTime, binding,  r.tapeMessageTimeMs};
                            candidates[slot * limits.routeRecords + prepared] =
                                record(c, {contextAt(next), r.symbol}, {}, r.eventFlags, legacy(r), r.typedValues,
                                       *selected, revision, raw, {}, work, false, false, false, {}, std::move(lease),
                                       share ? payload.get() : nullptr);
                            weight = sum(weight, selected->count());
                            ++prepared;
                        } catch (core::detail::RecordBlockError error) {
                            if (error == core::detail::RecordBlockError::WOULD_BLOCK && prepared) {
                                pressure = true;
                                break;
                            }

                            throw;
                        } catch (QueueError error) {
                            if (error != QueueError::RESOURCE_LIMIT)
                                throw;

                            pressure = true;
                            break;
                        }
                    }

                    if (prepared) {
                        growth.publish(c);
                    }
                }

                // Every allocation and work debit precedes this client's publication. Another client's earlier
                // publication and its cursor survive a later action's WORK_LIMIT or allocation failure.
                if (c.port->generation != cursor.generation || c.port->stop.load(std::memory_order_acquire) == 2 ||
                    (c.closing && c.stopMode == 2)) {
                    if (c.port->generation == cursor.generation &&
                        excludedStreamMaySelect(c, cursor.next - routeOffer.consumed, work)) {
                        c.hadGap = c.epochGap = true;
                        c.unknownEligibility = true;
                    }

                    cursor.excluded = true;
                    routeOffer.participant = (slot + 1) % clients.size();

                    return true;
                }

                if (next == begin && pressure) {
                    if (releasable())
                        continue;

                    fail(c, {QueueError::RESOURCE_LIMIT, {}, region});
                    c.unknownEligibility = true;
                    cursor.excluded = true;
                    routeOffer.participant = (slot + 1) % clients.size();

                    return true;
                }

                if (run.count) {
                    c.streamRange.push(std::move(run));
                    count(c.counts.queueAdmitted, prepared, c.counts.saturated);
                    count(counts.queueAdmitted, prepared, counts.saturated);
                    core::detail::updateDelivery(c.statistics, [&](auto &s) {
                        s.admittedEvents.add(weight);
                        s.pendingEvents += weight;
                    });
                } else {
                    for (std::size_t i = 0; i < prepared; ++i)
                        enqueue(c, std::move(candidates[slot * limits.routeRecords + i]));
                }

                cursor.next = next;
                routeOffer.participant = (slot + 1) % clients.size();

                return true;
            } catch (core::detail::RecordBlockError error) {
                routeOffer.participant = (slot + 1) % clients.size();

                if (error == core::detail::RecordBlockError::WOULD_BLOCK) {
                    continue;
                }

                fail(c, {QueueError::RESOURCE_LIMIT, {}, QueueResourceSetting::CLIENT_METADATA_BYTES});
                c.unknownEligibility = true;
                cursor.excluded = true;

                return true;
            }
        }

        return false;
    } catch (QueueFailure error) {
        return std::unexpected(error);
    } catch (core::detail::RecordBlockError error) {
        if (error == core::detail::RecordBlockError::WOULD_BLOCK) {
            return false;
        }

        return std::unexpected(QueueFailure{QueueError::RESOURCE_LIMIT, {}});
    } catch (QueueError error) {
        return std::unexpected(QueueFailure{error, {}});
    } catch (const std::bad_alloc &) {
        return std::unexpected(QueueFailure{QueueError::ALLOCATION_FAILURE, {}});
    }
}

std::expected<bool, QueueFailure> MuxQueue::State::callback(Client &c, QueueWork &work, bool retainedOnly,
                                                            detail::QueuePreOfferWork turnStart) {
    if ((!c.size && !c.streamRange.count) || c.sync || c.paused || !c.consumer || reset.phase != ResetPhase::NONE ||
        c.port->advertisedNotice.load() || (c.closing && c.stopMode == 2) || c.port->stop.load() == 2 ||
        (c.statistics && c.statistics->sharedCallbackInFlight.load(std::memory_order_acquire))) {
        return false;
    }

    try {
        bool snapshotDuringInterval = false;
        std::size_t selected = 0, selectedWeight = 0, prefix = 0;
        std::size_t lastSelectedRow = 0, lastSelectedSlot = 0;
        const bool streamSelection = c.streamRange.count != 0;
        constexpr std::uint8_t WITHDRAWN = 0;
        constexpr std::uint8_t FENCED = static_cast<std::uint8_t>(core::ALL_DELIVERY_PROJECTIONS + 1);
        const auto selectedMask = [&](std::uint8_t value) {
            return value != WITHDRAWN && value != FENCED;
        };
        const auto dropUnselected = [&](std::uint8_t selection) {
            const bool fenced = selection == FENCED;

            if (fenced) {
                c.hadGap = c.epochGap = hadGap = true;
            }

            drop(c, !fenced);
        };
        std::size_t selectedRanges = 0;

        if (c.streamRange.count) {
            if (c.statistics && !c.closing) {
                std::lock_guard lock(c.statistics->mutex);

                if (std::chrono::steady_clock::now() < c.statistics->nextAggregationDelivery)
                    return false;
            }

            debit(work.callbacks, 1);
            const auto &limits = c.port->budget->limits;
            spend(work, c.streamRange.count, 0, 0, limits.recordBytes);
            const auto maximum = std::min(limits.batchRecords, c.streamRange.count);
            const auto control = ledger->controlBytes[static_cast<std::size_t>(detail::ControlKind::RECORD)];
            std::size_t bytes = 0;
            const bool compactBytes = c.publisherStream && this->limits.resourcePolicy.has_value();

            // The queue owns every examined root until this scope ends. Detached release never reads these marks.
            // Clear them before allocating a batch or transferring a FIFO range, including every refusal path.
            {
                struct PricingReset {
                    Client &client;
                    std::size_t examined = 0;

                    ~PricingReset() {
                        for (std::size_t i = 0; i < examined; ++i) {
                            const auto &run = client.streamRange.at(i).owner;
                            run->callbackPriced = false;

                            for (const auto &lease : run->payloads)
                                lease->callbackPriced = false;
                        }
                    }
                } pricing{c};

                const auto price = [&](const std::shared_ptr<const detail::StreamRun> &run) {
                    std::size_t additional = 0;

                    if (!run->callbackPriced) {
                        additional =
                            sum(ledger->controlBytes[static_cast<std::size_t>(detail::ControlKind::STREAM_RUN)],
                                sum(product(run->rows.capacity(), sizeof(detail::PublisherStreamRow)),
                                    product(run->payloads.capacity(),
                                            sizeof(std::shared_ptr<detail::ClientPayloadLease>))));
                        run->callbackPriced = true;
                    }

                    for (const auto &lease : run->payloads) {
                        if (!lease->callbackPriced) {
                            additional =
                                sum(additional, sum(lease->bytes, ledger->controlBytes[static_cast<std::size_t>(
                                                                      detail::ControlKind::CLIENT_PAYLOAD)]));
                            lease->callbackPriced = true;
                        }
                    }

                    return additional;
                };

                for (std::size_t index = 0; index < c.streamRange.size && selected < maximum; ++index) {
                    auto &range = c.streamRange.at(index);

                    if (compactBytes) {
                        const auto groups = range.owner->payloads.size();
                        spend(work, product(sum(groups, 1), 2), 0, 0,
                              product(sum(sizeof(detail::StreamRun),
                                          product(groups, sum(sizeof(std::shared_ptr<detail::ClientPayloadLease>),
                                                              sizeof(detail::ClientPayloadLease)))),
                                      2));
                        pricing.examined = index + 1;
                    }

                    const auto current =
                        interest.currentProjectionMask(c.interest, range.owner->common.projections, work.interest);

                    if (!current)
                        return std::unexpected(sourceFailure(current.error()));

                    range.selection = *current & range.remaining;

                    if (!range.selection || retainedOnly) {
                        prefix += range.count;
                        continue;
                    }

                    if (compactBytes) {
                        const auto pin = range.owner;
                        const auto additional = price(pin);
                        const auto next = sum(bytes, additional);

                        // A first complete owner may cross the soft window; further aliases of it add no backing.
                        if (selected && additional && limits.batchRecordBytes && next > limits.batchRecordBytes)
                            break;

                        bytes = next;
                    }

                    std::size_t rows = 0;

                    for (; rows < range.count && selected < maximum; ++rows) {
                        const auto &row = range.owner->rows[range.first + rows];
                        const auto next = compactBytes ? bytes : sum(bytes, sum(control, row.payload->payloadBytes()));

                        if (!compactBytes && selected && limits.batchRecordBytes && next > limits.batchRecordBytes)
                            break;

                        if (this->limits.resourcePolicy) {
                            const auto composite =
                                sum(ledger->controlBytes[static_cast<std::size_t>(detail::ControlKind::BATCH)],
                                    sum(product(c.publisherStream ? 0 : selected + 1, sizeof(MuxRecordView)),
                                        product(selectedRanges + 1, sizeof(detail::StreamRange))));
                            const auto available = limits.batchBytes - c.port->budget->batchBytes.load();

                            if (composite > available) {
                                if (!selected)
                                    throw QueueError::RESOURCE_LIMIT;

                                break;
                            }
                        }

                        bytes = next;
                        ++selected;
                    }

                    prefix += rows;

                    if (rows) {
                        ++selectedRanges;
                        lastSelectedRow = prefix;
                        lastSelectedSlot = index + 1;
                    }

                    if (rows != range.count)
                        break;
                }
            }

            if (!selected) {
                for (std::size_t remaining = prefix; remaining;) {
                    const auto &range = c.streamRange.at(0);
                    const auto rows = std::min(remaining, range.count);

                    if (range.selection) {
                        c.hadGap = c.epochGap = hadGap = true;
                    }

                    dropRun(c, rows, !range.selection);
                    remaining -= rows;
                }

                return prefix != 0;
            }
        } else {
            if (c.statistics && !c.closing) {
                std::lock_guard lock(c.statistics->mutex);
                const bool waiting = std::chrono::steady_clock::now() < c.statistics->nextAggregationDelivery;
                snapshotDuringInterval = waiting && c.records[c.head]->aggregationSnapshot;

                if (!snapshotDuringInterval && (waiting || (ticker && c.aggregationCollecting)))
                    return false;
            }

            debit(work.callbacks, 1);
            const auto maximum = std::min(c.port->budget->limits.batchRecords, c.size);
            spend(
                work, sum(product(c.size, 3), maximum), 0, 0,
                sum(sum(sizeof(Client), product(sizeof(QueueCounts), 2)),
                    product(product(c.size, 3), sum(sizeof(std::shared_ptr<const detail::QueueRecord>),
                                                    sum(sizeof(std::uint8_t), sizeof(core::DeliveryProjectionMask))))));
            const auto &clientBudget = *c.port->budget;
            const auto selectionBytes = clientBudget.limits.batchRecordBytes;
            const auto recordControlBytes =
                clientBudget.context->controlBytes[static_cast<std::size_t>(detail::ControlKind::RECORD)];
            std::size_t selectedBytes = 0;

            // Read-only selection first: work failure cannot withdraw an earlier queue prefix.
            for (; prefix < c.size && selected < maximum; ++prefix) {
                const auto slot = (c.head + prefix) % c.records.size();
                const auto &r = c.records[slot];

                if (snapshotDuringInterval && !r->aggregationSnapshot)
                    break;

                auto current = interest.currentProjectionMask(c.interest, r->view.projections, work.interest);

                if (!current) {
                    return std::unexpected(sourceFailure(current.error()));
                }

                const auto surviving = *current & c.remaining[slot];
                c.selection[prefix] = !surviving                            ? WITHDRAWN
                                      : retainedOnly && !r->retainedInitial ? FENCED
                                                                            : static_cast<std::uint8_t>(surviving);

                if (selectedMask(c.selection[prefix])) {
                    if (limits.resourcePolicy) {
                        const auto composite =
                            sum(ledger->controlBytes[static_cast<std::size_t>(detail::ControlKind::BATCH)],
                                product(selected + 1, sum(sizeof(MuxRecordView),
                                                          sizeof(std::shared_ptr<const detail::QueueRecord>))));
                        auto available = clientBudget.limits.batchBytes - clientBudget.batchBytes.load();

                        if (stream && ledger->lane && clientBudget.logical) {
                            available = std::min(available, ledger->lane->capacity - ledger->lane->used.load());
                        }

                        if (composite > available) {
                            if (!selected && stream && ledger->lane && composite <= clientBudget.limits.batchBytes) {
                                throw core::detail::RecordBlockError::WOULD_BLOCK;
                            }

                            if (!selected)
                                throw QueueError::RESOURCE_LIMIT;

                            break;
                        }
                    }

                    if (selectionBytes) {
                        const auto next = sum(selectedBytes, sum(recordControlBytes, r->arenaSize));

                        if (selected && next > selectionBytes)
                            break;

                        selectedBytes = next;
                    }

                    ++selected;
                    lastSelectedRow = lastSelectedSlot = prefix + 1;
                    selectedWeight = sum(selectedWeight, static_cast<std::size_t>(std::popcount(surviving)));
                }
            }

            if (!selected) {
                for (std::size_t i = 0; i < prefix; ++i) {
                    dropUnselected(c.selection[i]);
                }

                return prefix != 0;
            }
        }

        std::shared_ptr<detail::QueueBatch> batch;
        const auto buildBatch = [&] {
            const auto &limits = c.port->budget->limits;

            if (!streamSelection) {
                const auto bytes = sum(
                    c.port->budget->context->controlBytes[static_cast<std::size_t>(detail::ControlKind::BATCH)],
                    product(selected, sum(sizeof(std::shared_ptr<const detail::QueueRecord>), sizeof(MuxRecordView))));
                bound(bytes, limits.batchBytes);
            }

            // Cover construction and eventual disposal before acquiring any candidate backing.
            if (streamSelection) {
                spend(work, product(selected, 3), 0, 0, product(limits.batchBytes, 2));
            } else {
                spend(work, product(selected, 3), 0, 0, limits.batchBytes);
                spend(work, 0, 0, 0, limits.batchBytes);
            }

            batch = detail::shared<detail::QueueBatch>(
                detail::clientScope(c.port->budget, detail::AllocationTag::BATCH), c.port->budget);

            if (c.statistics)
                batch->appliedDesiredRevision = c.candidateLogicalRevision;

            if (streamSelection) {
                if (!c.publisherStream)
                    batch->views.reserve(selected);

                batch->streamRanges.reserve(selectedRanges);
                selectedWeight = 0;

                for (std::size_t index = 0, remaining = prefix; remaining; ++index) {
                    const auto &range = c.streamRange.at(index);
                    const auto rows = std::min(remaining, range.count);

                    if (range.selection) {
                        // Prospective slices pin their run without taking logical ownership of FIFO rows.
                        detail::StreamRange prospective(range.owner, range.first, rows, false);
                        prospective.selection = range.selection;
                        batch->streamRanges.push_back(std::move(prospective));
                        selectedWeight += rows * static_cast<std::size_t>(std::popcount(range.selection));

                        if (!c.publisherStream) {
                            for (std::size_t i = 0; i < rows; ++i) {
                                batch->views.push_back(range.owner->view(range.first + i));
                                batch->views.back().projections.mask = range.selection;
                            }
                        }
                    }

                    remaining -= rows;
                }
            } else {
                batch->roots.reserve(selected);
                batch->views.reserve(selected);

                for (std::size_t i = 0; i < prefix; ++i) {
                    if (selectedMask(c.selection[i])) {
                        const auto &record = c.records[(c.head + i) % c.records.size()];
                        batch->roots.push_back(record);
                        batch->views.push_back(record->view);
                        batch->views.back().projections.mask = c.selection[i];
                    }
                }
            }
        };

        buildBatch();

        auto consume = [&]() noexcept -> bool {
            if (stopMode == 2 || c.sync || c.paused || !c.consumer || reset.phase != ResetPhase::NONE ||
                c.port->advertisedNotice.load() || (c.closing && c.stopMode == 2) || c.port->stop.load() == 2 ||
                (c.statistics && c.statistics->sharedCallbackInFlight.load(std::memory_order_acquire))) {
                return false;
            }

            if (streamSelection) {
                std::size_t selectedRange = 0;

                for (std::size_t remaining = prefix; remaining;) {
                    const auto &range = c.streamRange.at(0);
                    const auto rows = std::min(remaining, range.count);

                    if (range.selection && !retainedOnly) {
                        const auto weight = rows * static_cast<std::size_t>(std::popcount(range.selection));
                        const auto oldWeight = rows * static_cast<std::size_t>(std::popcount(range.remaining));
                        batch->streamRanges[selectedRange++] = c.streamRange.take(rows);
                        core::detail::updateDelivery(c.statistics, [&](auto &s) {
                            s.pendingEvents -= oldWeight - weight;
                            s.discardedEvents.add(oldWeight - weight);
                        });
                    } else {
                        if (range.selection) {
                            c.hadGap = c.epochGap = hadGap = true;
                        }

                        dropRun(c, rows, !range.selection);
                    }

                    remaining -= rows;
                }
            } else {
                std::size_t index = 0;

                for (std::size_t i = 0; i < prefix; ++i) {
                    const auto &record = c.records[c.head];
                    const bool eligible = index < batch->roots.size() && record == batch->roots[index];

                    if (eligible) {
                        ++index;
                        const auto oldWeight = static_cast<std::size_t>(std::popcount(c.remaining[c.head]));
                        const auto nextWeight = static_cast<std::size_t>(
                            std::popcount(static_cast<core::DeliveryProjectionMask>(c.selection[i])));
                        core::detail::updateDelivery(c.statistics, [&](auto &s) {
                            s.pendingEvents -= oldWeight - nextWeight;
                            s.discardedEvents.add(oldWeight - nextWeight);
                        });
                        c.records[c.head].reset();
                        c.remaining[c.head] = 0;
                        c.head = (c.head + 1) % c.records.size();
                        --c.size;
                    } else {
                        dropUnselected(c.selection[i]);
                    }
                }
            }

            count(c.counts.callbackStartedBatches, 1, c.counts.saturated);
            count(c.counts.callbackStartedRecords, selected, c.counts.saturated);
            count(counts.callbackStartedBatches, 1, counts.saturated);
            count(counts.callbackStartedRecords, selected, counts.saturated);
            core::detail::updateDelivery(c.statistics, [&](auto &s) {
                s.pendingEvents -= selectedWeight;
                s.inFlightEvents += selectedWeight;
            });

            if (c.statistics) {
                std::lock_guard lock(c.statistics->mutex);
                const auto period =
                    std::max(c.statistics->endpointAggregationPeriod,
                             c.statistics->subscriptionAggregationPeriod.value_or(std::chrono::milliseconds{0}));
                c.statistics->selectedAggregationPeriod = period;
                c.statistics->selectedAggregationSnapshotBypass = c.closing || snapshotDuringInterval;
            }

            c.aggregationCollecting = false;
            c.port->resume.exchange(false, std::memory_order_acq_rel);

            return true;
        };

        if (c.preOffer) {
            auto preparation = c.preOffer;

            struct PreparationScope {
                bool &executing;
                detail::QueuePreOffer &preparation;
                bool consumed = false;

                ~PreparationScope() {
                    if (!consumed) {
                        preparation.abort();
                    }

                    executing = false;
                }
            } scope{executing, *preparation};

            executing = true;
            std::optional<detail::RetainedAttempt> retention;
            std::size_t maximum = selected, backingBytes = 0, ranges = SIZE_MAX, lastRangeRows = SIZE_MAX;

            if (const auto *funding = preparation->retention()) {
                try {
                    if (!funding->registry || !funding->scratch || !funding->registry->matches(funding->child))
                        return std::unexpected(QueueFailure{QueueError::INVALID_STATE, {}});

                    const auto controls = sum(detail::retainedControl<detail::RetainedIndex>(),
                                              sum(detail::retainedControl<detail::RetainedSlot>(),
                                                  detail::retainedControl<detail::RetainedBatchOwner>()));
                    detail::retainedWork(work, 6, product(controls, 2));
                    retention.emplace(*funding, work);
                    const detail::QueuePreOfferSelection full{*batch,          selected,         0,
                                                              lastSelectedRow, lastSelectedSlot, turnStart};
                    lastRangeRows = detail::priceRetainedPrefix(*retention, *batch, full, work);
                    maximum = retention->selected();

                    if (maximum < selected) {
                        retention->discardAfter(maximum);
                        retention->cut(maximum, retention->acceptedDirect());
                    }

                    ranges = retention->ranges();
                    backingBytes = retention->backing();
                    c.port->retentionRefusal.store(detail::RetentionRefusal::NONE, std::memory_order_release);
                } catch (detail::RetainedScratchPressure pressure) {
                    if (pressure.cause == core::detail::RecordBlockError::WOULD_BLOCK) {
                        c.port->retentionRefusal.store(detail::RetentionRefusal::SCRATCH_OCCUPIED,
                                                       std::memory_order_release);

                        return false;
                    }

                    c.port->retentionRefusal.store(detail::RetentionRefusal::SCRATCH_OVERSIZED,
                                                   std::memory_order_release);
                    fail(c, {QueueError::RESOURCE_LIMIT, {}});

                    return true;
                } catch (core::detail::RecordBlockError error) {
                    if (error == core::detail::RecordBlockError::WOULD_BLOCK) {
                        c.port->retentionRefusal.store(detail::RetentionRefusal::OCCUPIED, std::memory_order_release);

                        return false;
                    }

                    if (error == core::detail::RecordBlockError::CAPACITY_EXCEEDED ||
                        error == core::detail::RecordBlockError::SIZE_OVERFLOW) {
                        c.port->retentionRefusal.store(detail::RetentionRefusal::OVERSIZED, std::memory_order_release);
                        fail(c, {QueueError::RESOURCE_LIMIT, {}});

                        return true;
                    }

                    return std::unexpected(QueueFailure{QueueError::INVALID_STATE, {}});
                }
            } else {
                backingBytes = detail::selectedBackingBytes(*batch, work);
            }

            const auto prepared =
                preparation->preparePrefix({*batch, maximum, backingBytes, lastSelectedRow, lastSelectedSlot, turnStart,
                                            selected, ranges, lastRangeRows},
                                           work);

            if (!prepared) {
                return std::unexpected(prepared.error());
            }

            if (!*prepared) {
                return false;
            }

            if (*prepared > maximum)
                return std::unexpected(QueueFailure{QueueError::INVALID_STATE, {}});

            if (*prepared < selected) {
                // End at the last accepted row. Intervening withdrawn/fenced entries belong to this prefix.
                // The original per-slot masks stay frozen until consume; no matching or preparation is repeated.
                std::size_t remaining = *prepared;
                prefix = 0;
                selectedRanges = 0;
                selectedWeight = 0;

                for (std::size_t index = 0; remaining; ++index) {
                    if (streamSelection) {
                        spend(work, 2, 0, 0, product(sizeof(detail::StreamRange), 2));
                        const auto &range = c.streamRange.at(index);
                        const auto rows = range.selection ? std::min(remaining, range.count) : range.count;
                        prefix += rows;

                        if (range.selection) {
                            ++selectedRanges;
                            remaining -= rows;
                        }
                    } else {
                        spend(work, 2, 0, 0, 2 * sizeof(c.selection[index]));
                        const auto mask = c.selection[index];
                        ++prefix;

                        if (selectedMask(mask)) {
                            --remaining;
                            selectedWeight += static_cast<std::size_t>(std::popcount(mask));
                        }
                    }
                }

                selected = *prepared;

                if (retention)
                    retention->cut(selected,
                                   detail::retainedComposite(*batch, streamSelection ? 0 : selected,
                                                             batch->views.empty() ? 0 : selected, selectedRanges));

                batch.reset();
                buildBatch();
            } else if (retention) {
                retention->cut(selected,
                               detail::retainedComposite(*batch, batch->roots.capacity(), batch->views.capacity(),
                                                         batch->streamRanges.capacity()));
            }

            if (retention) {
                const auto direct = detail::retainedComposite(*batch, batch->roots.capacity(), batch->views.capacity(),
                                                              batch->streamRanges.capacity());
                retention->seal(batch, selected, direct);
            }

            detail::QueuePreOfferCommit token(&consume, [](void *context) noexcept {
                return (*static_cast<const decltype(consume) *>(context))();
            });
            preparation->commit(token);
            scope.consumed = token.consumed_;

            if (!scope.consumed) {
                return false;
            }

            if (retention)
                retention->publish();
        } else if (!consume()) {
            return false;
        }

        auto guard = c.consumer;
        executing = true;
        try {
            BatchAction action;

            if (c.publisherStream && !batch->streamRanges.empty()) {
                action = static_cast<detail::PublisherStreamConsumer &>(*guard).onStreamRanges({batch, selected});
            } else {
                BorrowedMuxBatch borrowed;
                borrowed.state_ = batch;
                action = guard->onBatch(borrowed);
            }

            executing = false;
            c.paused = action == BatchAction::PAUSE && !c.port->resume.exchange(false, std::memory_order_acq_rel);
            count(c.counts.callbackCompletedBatches, 1, c.counts.saturated);
            count(c.counts.callbackCompletedRecords, selected, c.counts.saturated);
            count(counts.callbackCompletedBatches, 1, counts.saturated);
            count(counts.callbackCompletedRecords, selected, counts.saturated);

            if (c.paused && c.closing && c.stopMode == 1) {
                c.hadGap = true;
                c.stopMode = 2;
                stop(*c.port, 2);
            }
        } catch (...) {
            executing = false;
            count(c.counts.callbackFailedBatches, 1, c.counts.saturated);
            count(c.counts.callbackFailedRecords, selected, c.counts.saturated);
            count(counts.callbackFailedBatches, 1, counts.saturated);
            count(counts.callbackFailedRecords, selected, counts.saturated);
            fail(c, {QueueError::CALLBACK_FAILURE, {}});
        }
        publishState(c);

        return true;
    } catch (QueueFailure e) {
        return std::unexpected(e);
    } catch (QueueError e) {
        if (e == QueueError::RESOURCE_LIMIT) {
            fail(c, {e, {}});

            return true;
        }

        return std::unexpected(QueueFailure{e, {}});
    } catch (const std::bad_alloc &) {
        return std::unexpected(QueueFailure{QueueError::ALLOCATION_FAILURE, {}});
    }
}

/** A native generation may wait for a sibling retained batch in its single logical quota.
 * Both the initial candidate and the sealed prefix are built before consume. On temporary pressure the same
 * queue prefix and source acknowledgements remain available to a later scheduler turn.
 */
std::expected<bool, QueueFailure> MuxQueue::State::callbackNativeFamily(Client &c, QueueWork &work, bool retainedOnly,
                                                                        detail::QueuePreOfferWork turnStart) {
    try {
        return callback(c, work, retainedOnly, turnStart);
    } catch (core::detail::RecordBlockError error) {
        if (error == core::detail::RecordBlockError::WOULD_BLOCK) {
            return false;
        }

        fail(c, {QueueError::RESOURCE_LIMIT, {}});

        return true;
    }
}

std::expected<bool, QueueFailure> MuxQueue::State::close(Client &c, QueueWork &work, bool retainedOnly) {
    if (!c.closing) {
        return false;
    }

    if (c.port->state.load() == QueueClientState::TERMINAL) {
        return false;
    }

    if (c.stopMode == 1 && pendingPhase != Pending::NONE) {
        return false;
    }

    bool queued = false;
    {
        std::lock_guard lock(c.port->mutex);
        queued = c.port->size != 0;
    }

    if (queued) {
        return command(c, work);
    }

    spend(work, sum(c.mapping.size(), 4), 0, 0,
          sum(product(c.mapping.size(), sizeof(Mapping)), sum(sizeof(Client), sizeof(QueueTerminal))));

    if (!c.sourceClosed) {
        bool plannedGap = c.hadGap, plannedUnknown = c.unknownEligibility;

        if (c.stopMode == 1) {
            if (c.paused) {
                c.hadGap = true;
                c.stopMode = 2;
                stop(*c.port, 2);

                return true;
            }

            if (!stream) {
                auto routed = route(c, work, retainedOnly);

                if (!routed || *routed)
                    return routed;

                if (history) {
                    for (std::size_t i = 0; i < c.mappingCount; ++i) {
                        auto status = history->rangeStatus(c.history, c.mapping[i].key, work.history);

                        if (!status) {
                            if (status.error().error == collectors::HistoryError::WORK_LIMIT)
                                return std::unexpected(QueueFailure{QueueError::WORK_LIMIT, {}});

                            fail(c, sourceFailure(status.error().error));
                            break;
                        }

                        if (!status->completeRequestedRange) {
                            plannedGap = true;
                        }
                    }
                }
            }
        }

        if (history && c.stopMode == 2) {
            for (std::size_t i = 0; i < c.mappingCount; ++i) {
                auto status = history->rangeStatus(c.history, c.mapping[i].key, work.history);

                if (!status && status.error().error == collectors::HistoryError::WORK_LIMIT)
                    return std::unexpected(sourceFailure(status.error().error));

                if (!status || !status->completeRequestedRange)
                    plannedGap = true;

                if (!status || status->initialPending)
                    plannedUnknown = true;
            }
        }

        if (ticker) {
            const auto pending = ticker->pendingKeys(c.ticker);
            auto closed = ticker->closeView(c.ticker, work.ticker);

            if (!closed) {
                if (closed.error() == collectors::TickerError::WORK_LIMIT)
                    return std::unexpected(QueueFailure{QueueError::WORK_LIMIT, {}});

                spend(work, clients.size(), 0, 0, product(clients.size(), sizeof(Client)));
                failAll(sourceFailure(closed.error()));
                c.retireBlocked = true;
            } else if (pending) {
                count(c.counts.discarded, *pending, c.counts.saturated);
                count(counts.discarded, *pending, counts.saturated);

                if (*pending) {
                    c.hadGap = true;
                    c.epochGap = true;
                }
            } else {
                plannedUnknown = true;
                plannedGap = true;
            }
        }

        if (history) {
            const auto pending = history->pendingCount(c.history);
            auto closed = history->closeView(c.history, work.history);

            if (!closed) {
                if (closed.error().error == collectors::HistoryError::WORK_LIMIT)
                    return std::unexpected(QueueFailure{QueueError::WORK_LIMIT, {}});

                spend(work, clients.size(), 0, 0, product(clients.size(), sizeof(Client)));
                failAll(sourceFailure(closed.error().error));
                c.retireBlocked = true;
            } else {
                count(c.counts.discarded, pending, c.counts.saturated);
                count(counts.discarded, pending, counts.saturated);

                if (pending) {
                    c.hadGap = true;
                    c.epochGap = true;
                }
            }
        }

        c.hadGap = c.hadGap || plannedGap;
        c.unknownEligibility = c.unknownEligibility || plannedUnknown;

        for (auto &m : c.mapping) {
            m = Mapping{};
        }

        c.mappingCount = 0;
        c.sourceClosed = true;
        c.historyReplay = false;
        c.historyReplayCommitted = false;

        if (c.statistics) {
            std::lock_guard lock(c.statistics->mutex);
            c.statistics->historyReplayRequired = false;
        }

        clearMappingStatistics(c);

        return true;
    }

    if (c.streamRange.count) {
        if (c.stopMode == 1)
            return false;

        const auto rows = std::min(c.streamRange.count, limits.cleanupRecords);
        spend(work, rows, 0, 0, c.port->budget->limits.recordBytes);
        c.hadGap = true;
        dropRun(c, rows, false);

        return true;
    }

    if (c.size) {
        if (c.stopMode == 1) {
            return false;
        }

        const auto n = std::min(c.size, limits.cleanupRecords);
        spend(work, n, 0, 0, product(n, sizeof(std::shared_ptr<const detail::QueueRecord>)));
        c.hadGap = true;

        for (std::size_t i = 0; i < n; ++i) {
            drop(c, false);
        }

        return true;
    }

    if (!c.muxClosed && !c.retireBlocked) {
        // ABORT already fences callbacks and may clean owned rows above. Shared desired mutation must
        // wait for the borrowed offer, without first sync-blocking healthy consumers.
        if (routeOffer.active)
            return false;

        spend(work, clients.size(), 0, 0, product(clients.size(), sizeof(Client)));
        auto cleared =
            ledger->lane ? interest.removeClient(c.interest, work.interest) : interest.clear(c.interest, work.interest);

        if (!cleared) {
            if (cleared.error() == MuxError::WORK_LIMIT)
                return std::unexpected(QueueFailure{QueueError::WORK_LIMIT, {}});

            c.retireBlocked = true;
            failAll(sourceFailure(cleared.error()));

            return true;
        }

        c.muxClosed = true;

        if (stream && cleared->changed) {
            unionDirty = true;
            unionOrigin = c.port->slot;

            for (auto &peer : clients) {
                if (peer && !peer->closing) {
                    peer->sync = true;
                    publishState(*peer);
                }
            }
        }

        return true;
    }

    // Callable retirement is owner-serialized and deliberately outside every port lock.
    executing = true;
    c.preOffer.reset();
    c.consumer.reset();
    executing = false;
    c.stopMode = std::max(c.stopMode, c.port->stop.load(std::memory_order_acquire));
    QueueTerminal result;
    result.outcome = c.primary ? TerminalOutcome::FAILED
                               : (c.stopMode == 1 && !c.hadGap ? TerminalOutcome::DRAINED : TerminalOutcome::ABORTED);
    result.primary = c.primary;
    result.secondary = c.secondary;
    result.counts = c.counts;
    result.authoritativeRevision = c.desiredRevision;

    if (result.outcome == TerminalOutcome::ABORTED)
        count(abortedRegistrations, 1, counts.saturated);

    hadGap = hadGap || c.hadGap;
    unknownEligibility = unknownEligibility || c.unknownEligibility;
    result.epoch = epoch();
    result.unknownEligibility = c.unknownEligibility;
    result.hadGap = c.hadGap;
    result.unknownUpstreamLoss = c.hadGap;
    result.reset = reset;
    {
        std::lock_guard lock(c.port->mutex);
        c.port->terminal = result;
        c.port->state = QueueClientState::TERMINAL;
    }

    return true;
}

std::expected<void, QueueFailure> MuxQueue::validateBinding(const core::LocalSchema &schema,
                                                            core::SubscriptionFamily family,
                                                            core::SubscriptionSelectorPolicy policy,
                                                            QueueWork &work) const {
    try {
        debit(work.operations, 1);

        if (!state_)
            throw QueueError::INVALID_STATE;

        const auto &s = *state_;

        if (s.executing)
            throw QueueError::REENTRANT;

        if (s.state != QueueState::OPEN || s.stopMode)
            throw QueueError::CLOSING;

        if (s.reset.phase != ResetPhase::NONE || s.epochGeneration != INITIAL_QUEUE_EPOCH || s.sourceIdentity ||
            s.pendingPhase != State::Pending::NONE)
            throw QueueError::INVALID_STATE;

        spend(work, 2, 0, 0, sizeof(core::SchemaIdentity));

        if (!s.schemaIdentity.matches(schema.identity()))
            throw QueueError::INVALID_CONTEXT;

        if (s.family != family || s.interest.selectorPolicy() != policy)
            throw QueueError::INVALID_CONFIGURATION;

        return {};
    } catch (QueueError error) {
        return std::unexpected(QueueFailure{error, {}});
    }
}

std::expected<void, QueueFailure> MuxQueue::validateReceiverBinding(const core::LocalSchema &schema,
                                                                    core::SubscriptionFamily family,
                                                                    core::SubscriptionSelectorPolicy policy,
                                                                    QueueWork &work) const {
    try {
        debit(work.operations, 1);

        if (!state_)
            throw QueueError::INVALID_STATE;

        const auto &s = *state_;

        if (s.executing)
            throw QueueError::REENTRANT;

        if (s.state != QueueState::OPEN || s.stopMode)
            throw QueueError::CLOSING;

        // New receivers share the immutable schema even after source admission or reset.
        // Recovery adoption retains validateBinding's separate pristine-source requirement.
        spend(work, 2, 0, 0, sizeof(core::SchemaIdentity));

        if (!s.schemaIdentity.matches(schema.identity()))
            throw QueueError::INVALID_CONTEXT;

        if (s.family != family || s.interest.selectorPolicy() != policy)
            throw QueueError::INVALID_CONFIGURATION;

        return {};
    } catch (QueueError error) {
        return std::unexpected(QueueFailure{error, {}});
    }
}

QueueCapacity MuxQueue::capacity() const noexcept {
    if (!state_)
        return {};

    auto result = state_->capacity;
    result.resourcePolicy = state_->limits.resourcePolicy;
    result.fixedBytes = state_->ledger->fixedCapacity;

    if (const auto &lane = state_->ledger->lane) {
        result.fixedBytes = state_->ledger->ownerFloor() + result.queueBytes - lane->capacity;
    }

    if (state_->stream) {
        const auto source = state_->stream->capacity();
        result.sourceFixedBytes = source.fixedBytes;
        result.sourceMetadataBytes = source.metadataBytes;
        result.sourceMetadataBackingBytes = source.metadataBackingBytes;
        result.sourceStagedBytes = source.stagedBytes;
    }

    return result;
}

std::expected<MuxCommandTicket, QueueError>
MuxQueue::submitIncomingSubscription(const MuxHandle &client, const protocol::IncomingSubscriptionBatch &batch,
                                     QueueSubmitWork &work) {
    if (work.operations == 0)
        return std::unexpected(QueueError::WORK_LIMIT);

    --work.operations;

    if (!state_)
        return std::unexpected(QueueError::INVALID_STATE);

    if (state_->executing)
        return std::unexpected(QueueError::REENTRANT);

    if (!state_->client(client) || client.state() == QueueClientState::TERMINAL)
        return std::unexpected(QueueError::INVALID_CLIENT);

    using enum core::SubscriptionFamily;
    using enum protocol::SubscriptionMessage;
    auto family = TICKER;
    auto kind = detail::QueueCommandKind::ADD;

    switch (batch.message) {
    case TICKER_REMOVE:
        kind = detail::QueueCommandKind::REMOVE;
        [[fallthrough]];
    case TICKER_ADD:
        break;
    case STREAM_REMOVE:
        kind = detail::QueueCommandKind::REMOVE;
        [[fallthrough]];
    case STREAM_ADD:
        family = STREAM;
        break;
    case HISTORY_REMOVE:
        kind = detail::QueueCommandKind::REMOVE;
        [[fallthrough]];
    case HISTORY_ADD:
        family = HISTORY;
        break;
    default:
        return std::unexpected(QueueError::INVALID_SUBSCRIPTION);
    }

    if (family != state_->family)
        return std::unexpected(QueueError::INVALID_SUBSCRIPTION);

    const bool boundRequired = family == HISTORY && kind == detail::QueueCommandKind::ADD;
    auto result = submitRequests(
        client.port_, kind, batch.entries.size(),
        [&](std::size_t i) {
            const auto &entry = batch.entries[i];

            if (entry.historyBound.has_value() != boundRequired)
                throw QueueError::INVALID_SUBSCRIPTION;

            return core::SubscriptionRequest{{entry.context, entry.symbol}, entry.historyBound};
        },
        work);

    if (!result)
        return std::unexpected(result.error());

    MuxCommandTicket ticket;
    ticket.state_ = std::move(*result);

    return ticket;
}

std::expected<ResetAdmission, QueueFailure> MuxQueue::resetSource(QueueWork &work) {
    try {
        debit(work.operations, 1);

        if (!state_)
            throw QueueError::INVALID_STATE;

        auto &s = *state_;

        if (s.executing)
            throw QueueError::REENTRANT;

        if (s.state != QueueState::OPEN || s.reset.phase == ResetPhase::FAILED)
            throw QueueError::CLOSING;

        spend(work, 2, 0, 0, sizeof(ResetStatus));

        if (s.resetRequestSequence == std::numeric_limits<std::uint64_t>::max() ||
            s.epochGeneration == std::numeric_limits<std::uint64_t>::max() ||
            s.clients.size() > (std::numeric_limits<std::uint64_t>::max() - s.noticeSequence) / 2)
            throw QueueError::IDENTITY_EXHAUSTED;

        const auto sequence = ++s.resetRequestSequence;

        if (s.reset.phase != ResetPhase::NONE) {
            s.reset.requestSequence = sequence;
            s.reset.coalescedRequests = sum(s.reset.coalescedRequests, 1);

            return ResetAdmission{ResetAdmissionKind::COALESCED, sequence};
        }

        s.reset = ResetStatus{};
        s.reset.phase = ResetPhase::FREEZE_OLD;
        s.reset.requestSequence = sequence;
        s.resetFrom = s.epoch();
        s.resetCursor = 0;
        s.canAdmit = false;

        return ResetAdmission{ResetAdmissionKind::ACCEPTED, sequence};
    } catch (QueueError e) {
        return std::unexpected(QueueFailure{e, {}});
    }
}

std::expected<QueueProgress, QueueFailure> MuxQueue::State::resetStep(QueueWork &work) {
    spend(work, 3, 0, 0, sum(sizeof(ResetStatus), sizeof(QueueProgress)));
    auto progress = [this](QueueProgressKind kind) {
        return QueueProgress{kind, state};
    };
    auto failed = [this, &work](QueueFailure error) -> std::expected<QueueProgress, QueueFailure> {
        reset.failure = error;
        reset.phase = ResetPhase::FAILED;

        for (auto &c : clients) {
            if (!c || c->port->state.load() == QueueClientState::TERMINAL)
                continue;

            QueueResetNotice notice;
            notice.sequence = ++noticeSequence;
            notice.fromEpoch = resetFrom;

            if (reset.sourceCommitted)
                notice.toEpoch = epoch();

            notice.sourceCommitted = reset.sourceCommitted;
            notice.globalAckPending = reset.sourceCommitted && !reset.globalAcknowledged;
            notice.firstCause = error;
            notice.unknownEligibility = reset.unknownEligibility;
            {
                std::lock_guard lock(c->port->mutex);

                if (c->port->notice) {
                    notice.fromEpoch = c->port->notice->fromEpoch;
                }

                c->port->notice = notice;
                c->port->advertisedNotice = notice.sequence;
            }
        }

        failAll(error);

        return QueueProgress{QueueProgressKind::CONTROL, state};
    };

    switch (reset.phase) {
    case ResetPhase::FREEZE_OLD:

        if (resetCursor < clients.size()) {
            const auto v = resetCursor++;
            auto &c = clients[v];
            resetDiscards[v] = 0;

            if (c && c->port->state.load() != QueueClientState::TERMINAL) {
                c->hadGap = true;
                c->epochGap = true;
                publishState(*c);
            }

            return progress(QueueProgressKind::CONTROL);
        }

        resetCursor = 0;
        reset.phase = ResetPhase::DISCARD_OLD_PENDING;

        return progress(QueueProgressKind::CONTROL);
    case ResetPhase::DISCARD_OLD_PENDING:
        releasePending(work, true);
        reset.phase = ResetPhase::DISCARD_OLD_QUEUES;

        return progress(QueueProgressKind::RELEASED);
    case ResetPhase::DISCARD_OLD_QUEUES:

        if (resetCursor < clients.size()) {
            auto &c = clients[resetCursor];

            if (c && c->streamRange.count) {
                const auto rows = std::min(c->streamRange.at(0).count, limits.cleanupRecords);
                spend(work, rows, 0, 0, c->port->budget->limits.recordBytes);
                const auto current = interest.currentProjectionMask(
                    c->interest, c->streamRange.at(0).owner->common.projections, work.interest);

                if (!current)
                    return std::unexpected(sourceFailure(current.error()));

                dropRun(*c, rows, !*current);
                resetDiscards[resetCursor] = sum(resetDiscards[resetCursor], rows);

                return progress(QueueProgressKind::CLEANUP);
            }

            if (c && c->size) {
                const auto n = std::min(c->size, limits.cleanupRecords);
                spend(work, product(n, 2), 0, 0,
                      product(n, sum(sizeof(std::shared_ptr<const detail::QueueRecord>),
                                     sum(sizeof(std::uint8_t), sizeof(core::DeliveryProjectionMask)))));

                for (std::size_t i = 0; i < n; ++i) {
                    auto current = interest.currentProjectionMask(
                        c->interest, c->records[(c->head + i) % c->records.size()]->view.projections, work.interest);

                    if (!current)
                        return std::unexpected(sourceFailure(current.error()));

                    c->selection[i] = *current ? 1 : 0;
                }

                for (std::size_t i = 0; i < n; ++i) {
                    drop(*c, !c->selection[i]);
                }

                resetDiscards[resetCursor] = sum(resetDiscards[resetCursor], n);

                return progress(QueueProgressKind::CLEANUP);
            }

            ++resetCursor;

            return progress(QueueProgressKind::CONTROL);
        }

        resetCursor = 0;
        reset.phase = ResetPhase::SOURCE_RESET_PENDING;

        return progress(QueueProgressKind::CONTROL);
    case ResetPhase::SOURCE_RESET_PENDING: {
        // Reserve every fixed commit/failure recording write BEFORE irreversible source reset.
        spend(work, sum(product(clients.size(), 2), 4), 0, 0,
              sum(product(clients.size(), sum(sizeof(Client), sizeof(QueueResetNotice))),
                  sum(sum(sizeof(ResetStatus), sizeof(QueueIdentity)),
                      sourceIdentity ? sourceIdentity->releaseBytes() : 0)));
        std::uint64_t sequence = 0;
        std::size_t discarded = 0;
        bool sourceSaturated = false, unknownLoss = true;

        if (stream) {
            auto result = stream->resetSource(work.stream);

            if (!result) {
                if (result.error() == collectors::StreamError::WORK_LIMIT)
                    return std::unexpected(QueueFailure{QueueError::WORK_LIMIT, {}});

                return failed(sourceFailure(result.error()));
            }

            sequence = result->sequence;
            discarded = result->discarded;
            sourceSaturated = result->countsSaturated;
            unknownLoss = result->unknownLoss;
        } else if (ticker) {
            auto result = ticker->reset(work.ticker);

            if (!result) {
                if (result.error() == collectors::TickerError::WORK_LIMIT)
                    return std::unexpected(QueueFailure{QueueError::WORK_LIMIT, {}});

                return failed(sourceFailure(result.error()));
            }

            sequence = result->sequence;
            discarded = result->discarded;
            sourceSaturated = result->saturated;
            unknownLoss = result->unknownLoss;
        } else {
            auto result = history->reset(work.history);

            if (!result) {
                if (result.error().error == collectors::HistoryError::WORK_LIMIT)
                    return std::unexpected(QueueFailure{QueueError::WORK_LIMIT, {}});

                return failed(sourceFailure(result.error().error));
            }

            sequence = result->sequence;
            discarded = result->discardedPending;
            sourceSaturated = result->countsSaturated;
            unknownLoss = result->unknownLoss;
        }

        reset.discardedSourceProjections = discarded;
        reset.sourceCountsSaturated = sourceSaturated;
        reset.unknownSourceLoss = unknownLoss;
        reset.unknownEligibility = reset.unknownEligibility || discarded != 0 || sourceSaturated;
        count(counts.discarded, discarded, counts.saturated);
        counts.saturated = counts.saturated || sourceSaturated;
        reset.actualSourceSequence = sequence;
        reset.sourceCommitted = true;
        // STREAM has no extra collector ACK: its synchronous source barrier is already complete.
        reset.globalAcknowledged = stream != nullptr;
        ++epochGeneration;
        sourceIdentity.reset();
        epochFunding = {};
        reset.phase = ResetPhase::NOTICE_PUBLICATION_PENDING;
        resetCursor = 0;

        for (auto &c : clients) {
            if (c && !c->closing) {
                c->sync = true;
                c->historyReplayCommitted = false;
                clearMappingStatistics(*c);
                publishState(*c);
            }
        }

        return progress(QueueProgressKind::CONTROL);
    }
    case ResetPhase::NOTICE_PUBLICATION_PENDING:

        if (resetCursor < clients.size()) {
            auto &c = clients[resetCursor];

            if (c && c->port->state.load() != QueueClientState::TERMINAL) {
                spend(work, 2, 0, 0, sizeof(QueueResetNotice));
                QueueResetNotice notice;
                notice.sequence = ++noticeSequence;
                notice.fromEpoch = resetFrom;
                notice.toEpoch = epoch();
                notice.knownDiscardedQueueRecords = resetDiscards[resetCursor];
                notice.sourceCommitted = true;
                notice.globalAckPending = !reset.globalAcknowledged;
                notice.unknownEligibility = reset.unknownEligibility;
                c->unknownEligibility = c->unknownEligibility || reset.unknownEligibility;
                notice.skippedResets = reset.coalescedRequests;
                {
                    std::lock_guard lock(c->port->mutex);

                    if (c->port->notice) {
                        auto &old = *c->port->notice;
                        notice.fromEpoch = old.fromEpoch;
                        count(notice.knownDiscardedQueueRecords, old.knownDiscardedQueueRecords,
                              notice.countsSaturated);
                        count(notice.skippedResets, sum(old.skippedResets, 1), notice.countsSaturated);
                        notice.firstCause = old.firstCause;
                        notice.secondaryCause = old.secondaryCause;
                        notice.unknownEligibility = notice.unknownEligibility || old.unknownEligibility;
                    }

                    c->port->notice = notice;
                    c->port->advertisedNotice.store(notice.sequence, std::memory_order_release);
                }
                ++reset.publishedClients;
            }

            ++resetCursor;

            return progress(QueueProgressKind::CONTROL);
        }

        reset.phase = ResetPhase::GLOBAL_ACK_PENDING;

        return progress(QueueProgressKind::CONTROL);
    case ResetPhase::GLOBAL_ACK_PENDING: {
        // TICKER/HISTORY acknowledge their source resets; STREAM completed its barrier at commit.
        spend(work, sum(product(clients.size(), 2), 2), 0, 0,
              sum(sizeof(ResetStatus), product(clients.size(), sum(sizeof(Client), sizeof(QueueResetNotice)))));

        if (ticker) {
            auto result = ticker->acknowledgeReset(*reset.actualSourceSequence, work.ticker);

            if (!result) {
                if (result.error() == collectors::TickerError::WORK_LIMIT)
                    return std::unexpected(QueueFailure{QueueError::WORK_LIMIT, {}});

                return failed(sourceFailure(result.error()));
            }
        } else if (history) {
            auto result = history->acknowledgeReset(*reset.actualSourceSequence);

            if (!result)
                return failed(sourceFailure(result.error().error));
        }

        reset.globalAcknowledged = true;
        reset.phase = ResetPhase::NONE;

        for (auto &c : clients) {
            if (c) {
                {
                    std::lock_guard lock(c->port->mutex);

                    if (c->port->notice)
                        c->port->notice->globalAckPending = false;
                    else if (!c->closing)
                        c->epochGap = false;
                }
                publishState(*c);
            }
        }

        return progress(QueueProgressKind::CONTROL);
    }
    case ResetPhase::FAILED:
        return progress(QueueProgressKind::CONTROL);
    case ResetPhase::NONE:
        return progress(QueueProgressKind::IDLE);
    }

    return progress(QueueProgressKind::IDLE);
}

std::expected<QueueAdmission, QueueFailure> MuxQueue::admit(protocol::LiveEvent &&event, QueueWork &work) {
    try {
        debit(work.operations, 1);

        if (!state_)
            throw QueueError::INVALID_STATE;

        auto &s = *state_;

        if (s.executing)
            throw QueueError::REENTRANT;

        if (s.state != QueueState::OPEN || s.stopMode)
            throw QueueError::CLOSING;

        if (s.discardPendingSource || s.pendingPhase != State::Pending::NONE || !s.canAdmit ||
            s.reset.phase != ResetPhase::NONE || s.unionDirty)
            throw QueueError::BUSY;

        spend(work, s.clients.size() + 2, 0, 0, sizeof(protocol::LiveEvent));

        for (const auto &c : s.clients) {
            if (c && ((c->closing && !c->sourceClosed) || (!c->closing && c->sync)))
                throw QueueError::BUSY;
        }

        if (!event.residentBytes())
            throw QueueError::INVALID_EVENT;

        const bool data = event.kind() == protocol::LiveEventKind::DATA;
        const auto type = s.family == core::SubscriptionFamily::STREAM
                              ? 15
                              : (s.family == core::SubscriptionFamily::TICKER ? 10 : 20);

        if (data && event.messageType() != type)
            throw QueueError::INVALID_EVENT;

        const auto rows = protocol::detail::SharedRecordAccess::rows(event);

        if (!s.limits.resourcePolicy && rows.records.size() > s.limits.sourceRecords)
            throw QueueError::RESOURCE_LIMIT;

        if (!s.ledger->lane && s.limits.resourcePolicy && s.stream && data &&
            event.residentBytes() > s.stream->capacity().stagedBytes)
            throw QueueFailure{QueueError::RESOURCE_LIMIT, {}, QueueResourceSetting::SOURCE_STAGED_BYTES};

        spend(work, product(rows.records.size(), s.contexts.size()));

        for (const auto &record : rows.records) {
            bool matched = false;

            for (const auto &entry : s.contexts) {
                if (entry.id == record.localId && rows.matches(record, entry.context)) {
                    matched = true;
                    break;
                }
            }

            if (!matched)
                throw QueueError::INVALID_CONTEXT;
        }

        if (!s.ledger->lane) {
            for (const auto &payload : protocol::detail::SharedRecordAccess::payloads(event, rows.records)) {
                spend(work, 1);

                if (payload && payload->fixedOwnerIdentity() &&
                    (s.ledger->publicationBinding.get() != payload->fixedOwnerIdentity() ||
                     s.ledger->publicationBindingBytes != payload->fixedOwnerBytes())) {
                    throw QueueError::INVALID_CONFIGURATION;
                }
            }
        }

        const auto identity = event.snapshot().identity();

        if (s.sourceIdentity && !s.sourceIdentity->sameEpoch(identity))
            throw QueueError::INVALID_EPOCH;

        const auto n = rows.records.size();
        const auto kind = data ? AdmissionKind::DATA : AdmissionKind::RELEASE_ONLY;

        if (s.ledger->lane) {
            struct StreamCommands {
                State *owner;
                bool committed = false;

                ~StreamCommands() {
                    if (owner && !committed) {
                        owner->releaseStreamCommands();
                    }
                }
            } commands{s.stream && data ? &s : nullptr};

            if (commands.owner) {
                for (const auto &client : s.clients) {
                    if (!client || client->closing || client->sourceClosed) {
                        continue;
                    }

                    std::lock_guard lock(client->port->mutex);

                    if (client->port->size) {
                        throw QueueError::BUSY;
                    }

                    client->port->streamRouting.store(true, std::memory_order_release);
                }
            }

            core::detail::RecordByteReservation candidateEpoch;

            if (!s.sourceIdentity) {
                const auto bytes = collectors::detail::nativeEpochBackingBytes(identity, work.visits);

                if (sum(s.ledger->ownerFloor(), bytes) > s.ledger->lane->capacity) {
                    throw QueueError::RESOURCE_LIMIT;
                }

                candidateEpoch = core::detail::RecordByteReservation(s.ledger->lane, bytes);
            }

            spend(work, sum(s.clients.size(), 1), 0, 0, event.releaseBytes());

            if (data) {
                s.stageFamily(event, work);
            }

            protocol::LiveEvent consumed(std::move(event));

            if (!s.sourceIdentity) {
                s.epochFunding = std::move(candidateEpoch);
            }

            commands.committed = s.stream && s.pendingPhase == State::Pending::ROUTING;
        } else {
            s.pending.emplace(std::move(event));
            s.pendingRecords = n;
            s.pendingPhase = data ? State::Pending::UNSTAGED : State::Pending::RELEASE_ONLY;
        }

        s.sourceIdentity = identity;
        s.canAdmit = false;
        count(s.counts.acceptedFrames, 1, s.counts.saturated);
        count(s.counts.acceptedRecords, n, s.counts.saturated);

        return QueueAdmission{kind, n, s.epoch()};
    } catch (const collectors::detail::NativeFrameWorkLimit &) {
        return std::unexpected(QueueFailure{QueueError::WORK_LIMIT, {}});
    } catch (core::detail::RecordBlockError error) {
        return std::unexpected(QueueFailure{
            error == core::detail::RecordBlockError::WOULD_BLOCK ? QueueError::BUSY : QueueError::RESOURCE_LIMIT, {}});
    } catch (QueueFailure failure) {
        return std::unexpected(failure);
    } catch (QueueError e) {
        return std::unexpected(QueueFailure{e, {}});
    }
}

void MuxQueue::requestDiscardPendingSource() noexcept {
    if (state_ && !state_->terminal) {
        state_->discardPendingSource = true;
    }
}

void MuxQueue::requestStop(StopMode mode) noexcept {
    if (!state_ || state_->terminal)
        return;

    auto &s = *state_;
    const auto requested = mode == StopMode::ABORT ? 2U : 1U;
    s.stopMode = std::max(s.stopMode, requested);
    s.ledger->stop.store(s.stopMode, std::memory_order_release);
    s.state = QueueState::CLOSING;
}

std::expected<QueueProgress, QueueFailure> MuxQueue::progress(QueueWork &work) {
    return progressImpl(work, ProgressMode::NORMAL);
}

std::expected<QueueProgress, QueueFailure> MuxQueue::progressWithoutCallbacks(QueueWork &work) {
    return progressImpl(work, ProgressMode::DEFER_CALLBACKS);
}

std::expected<QueueProgress, QueueFailure> MuxQueue::progressRetainedCache(QueueWork &work) {
    return progressImpl(work, ProgressMode::RETAINED);
}

std::expected<QueueProgress, QueueFailure> MuxQueue::progressImpl(QueueWork &work, ProgressMode mode) {
    const detail::QueuePreOfferWork turnStart{work.visits, work.textUnits, work.bytes};
    try {
        debit(work.operations, 1);

        if (!state_)
            throw QueueError::INVALID_STATE;

        auto &s = *state_;

        if (s.executing)
            throw QueueError::REENTRANT;

        if (s.terminal)
            return QueueProgress{QueueProgressKind::TERMINAL, QueueState::TERMINAL};

        spend(work, 3, 0, 0, sum(product(sum(sizeof(s.cursor), sizeof(s.phase)), 2), sizeof(s.canAdmit)));

        if (s.discardPendingSource) {
            const bool uncommitted =
                s.pendingPhase == State::Pending::UNSTAGED || s.pendingPhase == State::Pending::ROUTING;
            s.releasePending(work, uncommitted);
            // Commit only after complete funded disposal; WORK_LIMIT leaves the cutoff/admission fence live.
            s.discardPendingSource = false;

            return QueueProgress{QueueProgressKind::RELEASED, s.state};
        }

        if (s.reset.phase != ResetPhase::NONE && s.reset.phase != ResetPhase::FAILED && !s.stopMode)
            return s.resetStep(work);

        auto result = [&s](QueueProgressKind kind) {
            return QueueProgress{kind, s.state};
        };

        if (s.stopMode == 2 && s.pendingPhase != State::Pending::NONE) {
            s.releasePending(work, true);

            return result(QueueProgressKind::RELEASED);
        }

        if (s.pendingPhase == State::Pending::RELEASE_ONLY) {
            s.releasePending(work, false);

            return result(QueueProgressKind::RELEASED);
        }

        if (s.pendingPhase == State::Pending::UNSTAGED) {
            spend(work, s.clients.size() + 2, 0, 0,
                  sum(sizeof(QueueCounts), product(s.clients.size(), sizeof(State::Client))));
            bool staged = false;

            if (s.stream) {
                auto r = s.stream->stage(std::move(*s.pending), work.stream);

                if (!r) {
                    if (r.error() == collectors::StreamError::WORK_LIMIT)
                        throw QueueError::WORK_LIMIT;

                    s.failAll(sourceFailure(r.error()));

                    return result(QueueProgressKind::CONTROL);
                }

                staged = r->selected != 0;
                s.pendingRecords = r->selected;
                s.pendingPhase = staged ? State::Pending::ROUTING : State::Pending::RELEASE_ONLY;
            } else if (s.ticker) {
                auto r = s.ticker->stage(std::move(*s.pending), work.ticker);

                if (!r) {
                    if (r.error() == collectors::TickerError::WORK_LIMIT)
                        throw QueueError::WORK_LIMIT;

                    s.failAll(sourceFailure(r.error()));

                    return result(QueueProgressKind::CONTROL);
                }

                staged = true;
                s.pendingPhase = s.pending->residentBytes() ? State::Pending::RELEASE_ONLY : State::Pending::NONE;
            } else {
                auto r = s.history->stage(std::move(*s.pending), work.history);

                if (!r) {
                    if (r.error().error == collectors::HistoryError::WORK_LIMIT)
                        throw QueueError::WORK_LIMIT;

                    s.failAll(sourceFailure(r.error().error));

                    return result(QueueProgressKind::CONTROL);
                }

                staged = true;
                s.pendingPhase = s.pending->residentBytes() ? State::Pending::RELEASE_ONLY : State::Pending::NONE;

                s.failHistoryViews();
            }

            if (s.pendingPhase == State::Pending::NONE) {
                s.pending.reset();
                s.pendingRecords = 0;
            }

            return result(staged ? QueueProgressKind::STAGED : QueueProgressKind::RELEASED);
        }

        const auto slots = s.clients.size();
        const auto v = slots ? s.cursor : 0;
        auto *c = slots ? s.clients[v].get() : nullptr;
        const auto activePhase = s.phase;
        auto advance = [&s, slots]() {
            if (++s.cursor >= std::max<std::size_t>(slots, 1)) {
                s.cursor = 0;

                if (++s.phase == detail::QUEUE_PHASES) {
                    s.phase = 0;

                    if (s.pendingPhase == State::Pending::NONE && s.reset.phase == ResetPhase::NONE)
                        s.canAdmit = true;
                }
            }
        };

        // Control flags are fixed; a paused/empty slot is still a debited scheduler visit.
        if (c && c->port->state.load() != QueueClientState::TERMINAL) {
            spend(work, 3, 0, 0, sizeof(State::Client));
            const auto requested = std::max(c->port->stop.load(std::memory_order_acquire), s.stopMode);

            if (requested) {
                if (requested == 1 && c->stopMode < 2 && c->sync && !c->closing && s.ticker) {
                    spend(work, 1);
                    const auto desired = s.interest.clientEntries(c->interest);

                    if (!desired)
                        throw sourceFailure(desired.error());

                    if (desired->empty()) {
                        // Applied withdrawal has no unread desired projection. Finish its existing
                        // paid source transaction before closing; insufficient work retries this frontier.
                        auto synced = s.sync(*c, work);

                        if (!synced)
                            throw synced.error();
                    }
                }

                c->closing = true;
                c->stopMode = std::max(c->stopMode, requested);

                if (c->sync && c->stopMode == 1) {
                    c->hadGap = true;
                    c->stopMode = 2;
                }
            }

            if (c->paused && c->port->resume.exchange(false, std::memory_order_acq_rel) && !c->closing)
                c->paused = false;

            const auto ack = c->port->ack.load(std::memory_order_acquire);

            if (ack && ack == c->port->advertisedNotice.load(std::memory_order_acquire)) {
                std::lock_guard lock(c->port->mutex);

                if (c->port->notice && c->port->notice->sequence == ack) {
                    c->port->notice.reset();
                    c->port->advertisedNotice = 0;
                    c->port->ack = 0;

                    if (s.reset.globalAcknowledged && s.reset.phase == ResetPhase::NONE && !c->closing)
                        c->epochGap = false;
                }
            }

            s.publishState(*c);
        }

        const bool retainedOnly = mode == ProgressMode::RETAINED;
        std::expected<bool, QueueFailure> action = false;
        QueueProgressKind kind = QueueProgressKind::IDLE;

        if (activePhase == 0) {
            if (s.stream) {
                if (s.cursor == 0)
                    action = s.routeStream(work);
            } else if (c && !c->closing)
                action = s.route(*c, work, retainedOnly);

            kind = QueueProgressKind::ROUTED;
        } else if (activePhase == 1) {
            if (c && s.pendingPhase != State::Pending::ROUTING && s.reset.phase != ResetPhase::FAILED)
                action = s.command(*c, work);

            kind = QueueProgressKind::COMMAND;
        } else if (activePhase == 2) {
            if (c && mode != ProgressMode::DEFER_CALLBACKS) {
                const bool nativeFamily = s.ledger->lane && (c->budget->logical || s.stream);
                action = nativeFamily ? s.callbackNativeFamily(*c, work, retainedOnly, turnStart)
                                      : s.callback(*c, work, retainedOnly, turnStart);
            }

            kind = QueueProgressKind::CALLBACK;
        } else if (activePhase == 3) {
            if (c && c->closing)
                action = s.close(*c, work, retainedOnly);

            kind = QueueProgressKind::CLEANUP;

            if (c && c->port->state.load() == QueueClientState::TERMINAL && !c->retireBlocked) {
                auto &p = *c->port;
                spend(work, p.results.size() + 1, 0, 0, sizeof(State::Client));
                bool free = p.publicOwnership.load() == PUBLIC_RETIRED && p.budget->records.load() == 0 &&
                            p.budget->batches.load() == 0 && p.budget->references.load() == c->fixedReferences;
                {
                    std::lock_guard lock(p.mutex);

                    for (const auto &ticket : p.results)
                        free = free && ticket.use_count() == 1;
                }

                if (free) {
                    s.clients[v].reset();
                    c = nullptr;
                    action = true;
                }
            }
        } else {
            if (s.stream && s.unionDirty && !s.routeOffer.active) {
                spend(work, s.clients.size() + s.interest.aggregateEntries().size(), 0, 0,
                      product(s.clients.size(), sizeof(State::Client)));
                auto synced = s.stream->replace(s.interest.aggregateEntries(), work.desired);

                if (!synced) {
                    if (synced.error() == core::SubscriptionError::WORK_LIMIT)
                        throw QueueError::WORK_LIMIT;

                    if (s.unionOrigin && s.clients[*s.unionOrigin] && !s.clients[*s.unionOrigin]->closing)
                        s.fail(*s.clients[*s.unionOrigin], sourceFailure(synced.error()));
                    else
                        s.failAll(sourceFailure(synced.error()));
                } else {
                    s.unionDirty = false;
                    s.unionOrigin.reset();

                    for (auto &peer : s.clients)
                        if (peer && !peer->closing) {
                            peer->sync = false;
                            peer->mappingRevision = peer->desiredRevision;
                            s.publishMapping(*peer);
                            s.publishState(*peer);
                        }
                }

                action = true;
            } else if (c)
                action = s.sync(*c, work);

            kind = QueueProgressKind::SYNCHRONIZED;
        }

        if (!action)
            return std::unexpected(action.error());

        advance();

        if (s.state == QueueState::CLOSING && s.pendingPhase == State::Pending::NONE) {
            spend(work, s.clients.size(), 0, 0, sizeof(QueueTerminal));
            bool done = true;
            std::size_t failed = 0;

            for (const auto &peer : s.clients)
                if (peer) {
                    done = done && peer->port->state.load() == QueueClientState::TERMINAL;

                    if (peer->primary)
                        ++failed;
                }

            if (done) {
                if (s.stream) {
                    auto discarded = s.stream->discard(work.stream);

                    if (!discarded) {
                        if (discarded.error() == collectors::StreamError::WORK_LIMIT)
                            throw QueueError::WORK_LIMIT;

                        throw sourceFailure(discarded.error());
                    }

                    count(s.counts.sourceRecordsDiscarded, *discarded, s.counts.saturated);
                    s.unknownEligibility = s.unknownEligibility || *discarded != 0;
                } else if (s.ticker) {
                    auto cleared = s.ticker->reset(work.ticker);

                    if (!cleared) {
                        if (cleared.error() == collectors::TickerError::WORK_LIMIT)
                            throw QueueError::WORK_LIMIT;

                        throw sourceFailure(cleared.error());
                    }
                } else {
                    auto cleared = s.history->reset(work.history);

                    if (!cleared) {
                        if (cleared.error().error == collectors::HistoryError::WORK_LIMIT)
                            throw QueueError::WORK_LIMIT;

                        throw sourceFailure(cleared.error().error);
                    }
                }

                QueueTerminal terminal;
                terminal.outcome =
                    s.primary ? TerminalOutcome::FAILED
                              : (s.stopMode == 1 && !s.abortedRegistrations && !s.hadGap ? TerminalOutcome::DRAINED
                                                                                         : TerminalOutcome::ABORTED);
                terminal.counts = s.counts;
                terminal.authoritativeRevision = s.interest.revision();
                terminal.epoch = s.epoch();
                terminal.failedRegistrationCount = s.failedRegistrations;
                terminal.reset = s.reset;
                terminal.primary = s.primary;
                terminal.secondary = s.secondary;
                terminal.hadGap = s.hadGap;
                terminal.unknownEligibility = s.unknownEligibility || s.reset.unknownEligibility;
                terminal.unknownUpstreamLoss = s.hadGap;

                for (const auto &peer : s.clients)
                    if (peer && peer->primary && !terminal.primary)
                        terminal.primary = peer->primary;

                s.terminal = terminal;
                s.state = QueueState::TERMINAL;

                return result(QueueProgressKind::TERMINAL);
            }
        }

        return result(*action ? kind : QueueProgressKind::IDLE);
    } catch (QueueFailure e) {
        return std::unexpected(e);
    } catch (QueueError e) {
        return std::unexpected(QueueFailure{e, {}});
    } catch (const std::bad_alloc &) {
        return std::unexpected(QueueFailure{QueueError::ALLOCATION_FAILURE, {}});
    }
}

std::expected<TickerLatestObservation, QueueFailure>
MuxQueue::visitTickerLatest(const MuxHandle &handle, core::SubscriptionKey key, QueueWork &work, void *context,
                            void (*visitor)(void *, const collectors::TickerValue &) noexcept) const {
    try {
        debit(work.operations, 1);

        if (!state_ || !state_->ticker || !visitor)
            throw QueueError::INVALID_STATE;

        auto &s = *state_;

        if (s.observingTicker)
            throw QueueError::REENTRANT;

        auto *client = s.client(handle);

        if (!client || client->sourceClosed || !client->consumer)
            throw QueueError::INVALID_CLIENT;

        if (s.state != QueueState::OPEN || s.stopMode || client->port->stop.load() || client->sync || client->closing ||
            s.reset.phase != ResetPhase::NONE || client->port->advertisedNotice.load() ||
            client->mappingRevision != client->desiredRevision)
            throw QueueError::INVALID_STATE;

        auto *mapping = s.mapping(*client, key, work);

        if (!mapping)
            return TickerLatestObservation::UNMAPPED;

        auto latest = s.ticker->latest(key, work.ticker);

        if (!latest) {
            if (latest.error() == collectors::TickerError::WORK_LIMIT)
                throw QueueError::WORK_LIMIT;

            throw sourceFailure(latest.error());
        }

        if (!*latest || !(**latest).current)
            return TickerLatestObservation::ABSENT;

        struct Guard {
            State &state;
            bool wasExecuting;

            ~Guard() {
                state.executing = wasExecuting;
                state.observingTicker = false;
            }
        } guard{s, s.executing};

        // A delivery callback may inspect the already committed cache. Keep its original
        // execution gate active and deny any nested borrowed observation.
        s.executing = true;
        s.observingTicker = true;
        visitor(context, **latest);

        return TickerLatestObservation::VISITED;
    } catch (QueueFailure error) {
        return std::unexpected(error);
    } catch (QueueError error) {
        return std::unexpected(QueueFailure{error, {}});
    }
}

std::expected<QueueRangeStatus, QueueFailure> MuxQueue::rangeStatus(const MuxHandle &handle, core::SubscriptionKey key,
                                                                    QueueWork &work) const {
    try {
        debit(work.operations, 1);

        if (!state_ || !state_->history)
            throw QueueError::INVALID_STATE;

        auto &s = *state_;

        if (s.executing)
            throw QueueError::REENTRANT;

        auto *c = s.client(handle);

        if (!c || c->sourceClosed)
            throw QueueError::INVALID_CLIENT;

        auto entries = s.interest.clientEntries(c->interest);

        if (!entries)
            throw sourceFailure(entries.error());

        spend(work, sum(sum(entries->size(), c->size), product(s.interestLimits.entries, 2)), 0,
              product(sum(sum(entries->size(), c->mappingCount), c->size), key.symbol.size()));
        const MuxEntry *wanted = nullptr;

        for (const auto &entry : *entries)
            if (entry.key.selector == key.selector && entry.key.context.matches(key.context) &&
                entry.key.symbol == key.symbol) {
                wanted = &entry;
                break;
            }

        if (!wanted || !wanted->historyBound)
            throw QueueError::INVALID_CONTEXT;

        QueueRangeStatus result;
        result.epoch = s.epoch();
        result.authoritativeRevision = s.interest.revision();
        result.clientDesiredRevision = c->desiredRevision;
        result.mappingDesiredRevision = c->mappingRevision;
        result.membership = wanted->membership;
        result.requestedFrom = *wanted->historyBound;
        result.acceptedUnstagedData = s.pendingPhase == State::Pending::UNSTAGED;
        result.paused = c->paused;
        result.resetPending = s.reset.phase != ResetPhase::NONE || c->port->advertisedNotice.load() != 0;
        result.hadGap = c->epochGap;
        auto source = s.history->rangeStatus(c->history, key, work.history);

        if (source)
            result.source = *source;
        else if (source.error().error == collectors::HistoryError::WORK_LIMIT)
            throw QueueError::WORK_LIMIT;
        else if (source.error().error != collectors::HistoryError::INVALID_KEY)
            throw sourceFailure(source.error().error);

        auto *map = s.mapping(*c, key, work);

        if (map && result.source) {
            const auto *view = s.history->desired(c->history);
            result.mappingCurrent =
                s.state == QueueState::OPEN && !s.stopMode && !c->port->stop.load() && !c->sync && !c->closing &&
                !result.resetPending && !c->epochGap && s.history->state() == collectors::HistoryState::CURRENT &&
                c->mappingRevision == c->desiredRevision && map->bound == wanted->historyBound &&
                result.source->requestedFrom == result.requestedFrom &&
                map->sourceRevision == result.source->revision && map->sourceEpoch.matches(result.source->epoch) &&
                view && view->isCurrent(map->core) && view->isCurrent(result.source->membership);
        }

        for (std::size_t i = 0; i < c->size; ++i) {
            const auto &r = c->records[(c->head + i) % c->records.size()]->view;

            if (r.context.matches(key.context) && r.symbol == key.symbol)
                ++result.queuedForKey;
        }

        result.completeDeliveredRange = result.mappingCurrent && result.source &&
                                        result.source->completeRequestedRange && !result.acceptedUnstagedData &&
                                        !result.queuedForKey && !result.executingForKey;

        return result;
    } catch (QueueFailure e) {
        return std::unexpected(e);
    } catch (QueueError e) {
        return std::unexpected(QueueFailure{e, {}});
    }
}

std::expected<collectors::HistoryRetainedRange, QueueFailure>
MuxQueue::retainedHistoryRange(const MuxHandle &handle, const collectors::HistoryRetainedQuery &query,
                               QueueWork &work) const {
    const auto status = rangeStatus(handle, query.key, work);

    if (!status)
        return std::unexpected(status.error());

    if (!status->mappingCurrent || status->acceptedUnstagedData || status->requestedFrom > query.from)
        return collectors::HistoryRetainedRange{};

    auto cut = state_->history->retainedRange(query, work.history);

    if (!cut) {
        switch (cut.error().error) {
        case collectors::HistoryError::RESOURCE_LIMIT:
            return std::unexpected(QueueFailure{QueueError::RESOURCE_LIMIT, {}});
        case collectors::HistoryError::ALLOCATION_FAILURE:
            return std::unexpected(QueueFailure{QueueError::ALLOCATION_FAILURE, {}});
        default:
            return std::unexpected(sourceFailure(cut.error().error));
        }
    }

    return std::move(*cut);
}

std::expected<std::vector<QueueRangeObservation>, QueueFailure> MuxQueue::rangeSnapshot(const MuxHandle &handle,
                                                                                        QueueWork &work) const {
    try {
        debit(work.operations, 1);

        if (!state_ || !state_->history)
            throw QueueError::INVALID_STATE;

        auto &s = *state_;

        if (s.executing)
            throw QueueError::REENTRANT;

        auto *client = s.client(handle);

        if (!client || client->sourceClosed)
            throw QueueError::INVALID_CLIENT;

        auto entries = s.interest.clientEntries(client->interest);

        if (!entries)
            throw sourceFailure(entries.error());

        std::size_t units = 0;

        for (const auto &entry : *entries)
            units = sum(units, sum(entry.key.symbol.size(), 1));

        // Preparation plus final disposal; fixed string slack covers the qualified native STL profiles.
        const auto bytes = sum(product(entries->size(), sum(sizeof(QueueRangeObservation), 64)),
                               product(product(units, sizeof(char16_t)), 2));
        spend(work, entries->size(), 0, units, product(bytes, 2));
        std::vector<QueueRangeObservation> result;
        result.reserve(entries->size());

        for (const auto &entry : *entries) {
            auto status = rangeStatus(handle, entry.key, work);

            if (!status)
                throw status.error();

            result.push_back(
                {entry.key.context, std::u16string(entry.key.symbol), entry.key.selector, std::move(*status)});
        }

        // Reserved stop can be admitted concurrently; it cannot leave an earlier row current-complete.
        if (client->port->stop.load(std::memory_order_acquire)) {
            for (auto &row : result) {
                row.status.mappingCurrent = false;
                row.status.completeDeliveredRange = false;
            }
        }

        return result;
    } catch (const std::bad_alloc &) {
        return std::unexpected(QueueFailure{QueueError::ALLOCATION_FAILURE, {}});
    } catch (const std::length_error &) {
        return std::unexpected(QueueFailure{QueueError::RESOURCE_LIMIT, {}});
    } catch (QueueFailure error) {
        return std::unexpected(error);
    } catch (QueueError error) {
        return std::unexpected(QueueFailure{error, {}});
    }
}

std::expected<void, QueueFailure>
detail::QueueScheduleAccess::bindPublicationSchema(MuxQueue &queue, std::shared_ptr<const void> binding,
                                                   std::size_t bytes) noexcept {
    if (!queue.state_ || !binding || !bytes) {
        return std::unexpected(QueueFailure{QueueError::INVALID_STATE, {}});
    }

    auto &ledger = *queue.state_->ledger;

    if (ledger.publicationBinding || ledger.generations.load() || queue.state_->pendingRecords) {
        return std::unexpected(QueueFailure{QueueError::INVALID_STATE, {}});
    }

    try {
        const auto fixed = sum(ledger.fixedCapacity, bytes);

        if (!reserve(ledger.reservedBytes, bytes, ledger.limits.residentBytes)) {
            return std::unexpected(QueueFailure{QueueError::RESOURCE_LIMIT, {}});
        }

        ledger.fixedCapacity = fixed;
        ledger.permanentOwnerBytes.fetch_add(bytes, std::memory_order_release);
        ledger.fixed.fetch_add(bytes);
        ledger.publicationBindingBytes = bytes;
        ledger.publicationBinding = std::move(binding);

        return {};
    } catch (QueueError error) {
        return std::unexpected(QueueFailure{error, {}});
    }
}

std::size_t detail::QueueScheduleAccess::streamQueuedRecords(const MuxQueue &queue) noexcept {
    return queue.state_ && queue.state_->stream ? queue.state_->stream->queuedRecords() : 0;
}

detail::RetentionRefusal detail::QueueScheduleAccess::retentionRefusal(const MuxHandle &handle) noexcept {
    return MuxQueue::State::retainedOutcome(handle);
}

std::size_t detail::QueueScheduleAccess::pendingRecords(const MuxQueue &queue) noexcept {
    return queue.state_ ? queue.state_->pendingRecords : 0;
}

std::size_t detail::QueueScheduleAccess::dataItems(const MuxQueue &queue) noexcept {
    return queue.state_ ? queue.state_->ledger->records.load() : 0;
}

std::expected<detail::QueueScheduleClient, QueueFailure>
detail::QueueScheduleAccess::client(const MuxQueue &queue, const MuxHandle &handle) noexcept {
    if (!queue.state_)
        return std::unexpected(QueueFailure{QueueError::INVALID_STATE, {}});

    const auto *client = queue.state_->client(handle);

    if (!client)
        return std::unexpected(QueueFailure{QueueError::INVALID_CLIENT, {}});

    const auto &port = *client->port;
    const auto &budget = *port.budget;

    return QueueScheduleClient{port.state.load(), budget.records.load(), budget.recordBytes.load(),
                               client->size + client->streamRange.count};
}

QueueResources MuxQueue::resources() const noexcept {
    QueueResources r;

    if (!state_)
        return r;

    auto &s = *state_;
    auto &l = *s.ledger;
    r.fixedBytes = l.fixed.load();
    r.residentBytes = l.fixed.load() + l.clientFixed.load() + l.recordBytes.load() + l.batchBytes.load();
    r.reservedBytes = l.reservedBytes.load();

    if (l.lane) {
        const auto bootstrap = s.capacity.queueBytes - l.lane->capacity;
        r.fixedBytes += bootstrap + l.provenanceBytes;
        r.residentBytes += bootstrap + l.provenanceBytes;
        r.reservedBytes = bootstrap + l.lane->used.load(std::memory_order_relaxed);
    }

    r.generations = l.generations.load();
    r.dataItems = l.records.load();
    r.recordBytes = l.recordBytes.load();
    r.batchOwners = l.batches.load();
    r.batchBytes = l.batchBytes.load();
    r.reservedItems = l.reservedItems.load();
    r.reservedRecordBytes = l.reservedRecordBytes.load();
    r.reservedBatchOwners = l.reservedBatchOwners.load();
    r.reservedBatchBytes = l.reservedBatchBytes.load();
    r.reservedCommandSlots = l.reservedCommands.load();
    r.reservedResultSlots = l.reservedResults.load();
    r.reservedControlSlots = l.reservedControls.load();
    r.muxBytes = s.interest.storageBytes();

    if (s.stream) {
        r.collectorBytes = s.stream->residentBytes();
        r.eventBytes = s.stream->stagedBytes();
    }

    if (s.ticker) {
        r.collectorBytes = s.ticker->residentBytes();
        r.eventBytes = s.ticker->cacheBytes();
    }

    if (s.history) {
        r.collectorBytes = s.history->residentBytes();
        r.eventBytes = s.history->eventBytes();
    }

    if (s.pending)
        r.eventBytes += s.pending->residentBytes();

    r.pendingRecords = s.pendingRecords;
    r.resetPhase = s.reset.phase;

    return r;
}

std::expected<ClientResources, QueueFailure> MuxQueue::resources(const MuxHandle &handle) const noexcept {
    if (!state_)
        return std::unexpected(QueueFailure{QueueError::INVALID_STATE, {}});

    auto *c = state_->client(handle);

    if (!c)
        return std::unexpected(QueueFailure{QueueError::INVALID_CLIENT, {}});

    return state_->resources(*c);
}

ResetStatus MuxQueue::resetStatus() const noexcept {
    return state_ ? state_->reset : ResetStatus{};
}

std::span<const core::SubscriptionRequest> MuxQueue::aggregateEntries() const noexcept {
    return state_ ? state_->interest.aggregateEntries() : std::span<const core::SubscriptionRequest>{};
}

std::uint64_t MuxQueue::revision() const noexcept {
    return state_ ? state_->interest.revision() : 0;
}

QueueState MuxQueue::state() const noexcept {
    return state_ ? state_->state : QueueState::TERMINAL;
}

std::optional<QueueTerminal> MuxQueue::terminal() const noexcept {
    return state_ ? state_->terminal : std::optional<QueueTerminal>{};
}

MuxQueue::State::~State() {
    if (executing)
        std::terminate();

    executing = true;

    if (ledger)
        ledger->stop = 2;

    // Finite library traversal, without caller credits or application-destructor latency guarantees.
    const auto rawPending = stream && pendingPhase == Pending::ROUTING ? stream->queuedRecords() : pendingRecords;

    for (auto &c : clients) {
        if (!c || c->sourceClosed || c->port->state.load() == QueueClientState::TERMINAL)
            continue;

        std::size_t known = 0;

        if (ticker) {
            const auto n = ticker->pendingKeys(c->ticker);

            if (n)
                known = *n;
            else
                c->unknownEligibility = true;
        }

        if (history) {
            known = history->pendingCount(c->history);
            c->unknownEligibility = true;
        }

        count(c->counts.discarded, known, c->counts.saturated);
        c->unknownEligibility = c->unknownEligibility || rawPending != 0;
        c->hadGap = c->hadGap || known != 0 || c->unknownEligibility;
    }

    pending.reset();
    stream.reset();
    ticker.reset();
    history.reset();
    sourceIdentity.reset();
    epochFunding = {};
    {
        auto retired = std::move(interest);
    }

    for (auto &c : clients) {
        if (!c || c->port->state.load() == QueueClientState::TERMINAL)
            continue;

        c->closing = true;
        stop(*c->port, 2);
        c->hadGap = c->hadGap || c->size != 0 || c->streamRange.count != 0;

        std::size_t discardedWeight = 0;

        if (c->streamRange.count)
            dropRun(*c, c->streamRange.count, false);

        for (std::size_t i = 0; i < c->size; ++i) {
            const auto slot = (c->head + i) % c->records.size();
            discardedWeight += static_cast<std::size_t>(std::popcount(c->remaining[slot]));
            c->records[slot].reset();
            c->remaining[slot] = 0;
            count(c->counts.discarded, 1, c->counts.saturated);
        }

        core::detail::updateDelivery(c->statistics, [&](auto &s) {
            s.pendingEvents -= discardedWeight;
            s.discardedEvents.add(discardedWeight);
        });

        c->size = 0;
        clearMappingStatistics(*c);
        c->preOffer.reset();
        c->consumer.reset();
        QueueTerminal result;
        result.outcome = c->primary ? TerminalOutcome::FAILED : TerminalOutcome::ABORTED;
        result.primary = c->primary;
        result.secondary = c->secondary;
        result.counts = c->counts;
        result.epoch = epoch();
        result.authoritativeRevision = c->desiredRevision;
        result.hadGap = c->hadGap;
        result.unknownEligibility = true;
        result.unknownUpstreamLoss = true;
        result.reset = reset;
        detail::Object<detail::NativeCommand> retired;
        std::lock_guard lock(c->port->mutex);

        for (auto &cmd : c->port->commands)
            if (cmd.occupied) {
                {
                    std::lock_guard completionLock(cmd.completion->mutex);
                    cmd.completion->result = MuxCommandResult{
                        cmd.completion->id, CommandStatus::CANCELLED_CLOSING, c->desiredRevision, false, {}};
                }
                cmd.completion.reset();
                cmd.occupied = false;

                for (std::size_t i = 0; i < cmd.count; ++i) {
                    cmd.requests[i] = {};
                    cmd.keys[i] = {};
                }

                cmd.count = 0;
            }

        for (auto *cmd = c->port->firstNative.get(); cmd; cmd = cmd->next.get()) {
            std::lock_guard complete(cmd->completion->mutex);
            cmd->completion->result =
                MuxCommandResult{cmd->completion->id, CommandStatus::CANCELLED_CLOSING, c->desiredRevision, false, {}};
        }

        retired = std::move(c->port->firstNative);
        c->port->lastNative = nullptr;
        c->port->size = 0;
        c->port->terminal = result;
        c->port->state = QueueClientState::TERMINAL;
    }
}

} // namespace org::ttldtor::qdcxx::mux
