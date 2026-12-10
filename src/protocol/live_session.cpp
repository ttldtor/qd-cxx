// Copyright (c) 2026 ttldtor.
// SPDX-License-Identifier: BSL-1.0
#include "qd/protocol/live_session.hpp"
#include "local_event_owner.hpp"
#include "shared_record_access.hpp"
#include "source_arena_allocation.hpp"
#include "source_data_limits.hpp"
#include "source_session.hpp"
#include "stripe_event_access.hpp"
#include "tape_data_limits.hpp"
#include "tape_event_bridge.hpp"

#include "../core/shared_record_block.hpp"
#include "../encoding/compact_limits.hpp"
#include "../encoding/utf_string_size.hpp"
#include "field_time_binding.hpp"
#include "live_authorization.hpp"
#include "live_decode.hpp"
#include "qd/encoding/compact.hpp"
#include "qd/encoding/penta_symbol.hpp"
#include "qd/encoding/utf_string.hpp"

#include <algorithm>
#include <array>
#include <cassert>
#include <cstring>
#include <limits>
#include <memory_resource>
#include <new>
#include <stdexcept>
#include <type_traits>
#include <utility>

namespace org::ttldtor::qdcxx::protocol {
namespace {

/** Configured backing exhaustion, distinct from an allocator failure. */
struct LiveStorageLimit {
    bool occupied = false;
};

/** Serialized owner slots over a detached atomic physical byte domain. */
class LiveStorage {
    /** Check the domain's own control before allocating it.
     * @param maximum Complete epoch physical capacity.
     * @param base Existing fixed configuration capacity.
     * @return Validated maximum; configured exhaustion allocates no counter control.
     */
    static std::size_t checkedMaximum(std::size_t maximum, std::size_t base) {
        const auto metadata = core::detail::RecordByteBudget::metadataAllocationBytes();

        if (sizeof(LiveStorage) > maximum || base > maximum - sizeof(LiveStorage) ||
            metadata > maximum - sizeof(LiveStorage) - base) {
            throw LiveStorageLimit{};
        }

        return maximum;
    }

    std::size_t references_ = 1;              ///< Session and independent owners retain this epoch identity.
    core::detail::RecordByteBudget physical_; ///< Pure state can outlive every operational owner.
    std::shared_ptr<core::detail::RecordByteState> output_; ///< Optional independent endpoint output counter.
    std::size_t base_; ///< Initial fixed reservation until transferred to the actual schema/session owners.
    std::optional<std::size_t> controlRoom_; ///< Shared input available to one serialized control attempt in isolation.
    bool occupied_ = false;
    std::size_t owners_ = 0;    ///< Distinct snapshot, event and pending-output owners.
    std::size_t maximumOwners_; ///< Finite simultaneous owner count, including candidates.

    public:
    /** Initialize an epoch after its own fixed allocation has been admitted.
     * @param maximum Maximum simultaneous backing bytes, including this ledger.
     * @param base Fixed configuration backing reservation, excluding this ledger.
     * @param owners Maximum simultaneous candidate or published owners.
     */
    LiveStorage(std::size_t maximum, std::size_t base, std::size_t owners)
        : physical_(checkedMaximum(maximum, base)), base_(base), maximumOwners_(owners) {
        const auto metadata = core::detail::RecordByteBudget::metadataAllocationBytes();

        physical_.state()->reserve(sizeof(LiveStorage) + base + metadata);
    }

    /** Adopt an existing physical domain after charging the complete epoch object and fixed backing. */
    static LiveStorage *create(const core::detail::RecordByteBudget &budget, std::size_t base, std::size_t owners,
                               std::shared_ptr<core::detail::RecordByteState> output = {}) {
        const auto bytes = core::detail::recordByteSum(sizeof(LiveStorage), base);
        const auto &state = budget.state();
        state->reserve(bytes);

        try {
            return new LiveStorage(budget, base, owners, std::move(output));
        } catch (...) {
            state->used.fetch_sub(bytes, std::memory_order_relaxed);
            throw;
        }
    }

    private:
    LiveStorage(const core::detail::RecordByteBudget &budget, std::size_t base, std::size_t owners,
                std::shared_ptr<core::detail::RecordByteState> output) noexcept
        : physical_(budget), output_(std::move(output)), base_(base), maximumOwners_(owners) {
    }

    public:
    const core::detail::RecordByteState *outputIdentity() const noexcept {
        return output_.get();
    }

    std::size_t retainedStorageBytes() const noexcept {
        return sizeof(LiveStorage) + base_;
    }

    bool independentOutput() const noexcept {
        return static_cast<bool>(output_);
    }

    /** Retain this opaque epoch; all related accesses and releases must be serialized. */
    void retain() noexcept {
        assert(references_ != std::numeric_limits<std::size_t>::max());
        ++references_;
    }

    /** Release one owner, deleting this ledger after the last owner disappears. */
    void release() noexcept {
        assert(references_ != 0);

        if (--references_ == 0) {
            assert(owners_ == 0);
            auto credit = core::detail::RecordByteReservation::adopt(physical_.state(), sizeof(LiveStorage) + base_);
            delete this;
        }
    }

    /** Reserve one distinct candidate or published owner before allocating its object.
     * @return False without changing state when the finite owner limit is exhausted.
     */
    [[nodiscard]] bool reserveOwner() noexcept {
        if (owners_ == maximumOwners_) {
            return false;
        }

        ++owners_;

        return true;
    }

    /** Inspect candidate slots remaining after all currently retained owners.
     * @return Available distinct owner slots in this serialized epoch.
     */
    [[nodiscard]] std::size_t availableOwners() const noexcept {
        return maximumOwners_ - owners_;
    }

    /** Release a destroyed owner after its separately counted backing has been released. */
    void relinquishOwner() noexcept {
        assert(owners_ != 0);
        --owners_;
    }

    /** Reserve requested bytes before allocation, including old and candidate backing.
     * @param bytes Object or array allocation request size, without allocator bookkeeping.
     * @return True after admission; false leaves the ledger unchanged.
     */
    [[nodiscard]] bool reserve(std::size_t bytes) noexcept {
        if (controlRoom_ && bytes > *controlRoom_) {
            occupied_ = false;

            return false;
        }

        const auto admission = physical_.state()->tryReserve(bytes);
        occupied_ = !admission && admission.error() == core::detail::RecordBlockError::WOULD_BLOCK;

        if (admission && controlRoom_)
            *controlRoom_ -= bytes;

        return admission.has_value();
    }

    bool occupied() const noexcept {
        return occupied_;
    }

    /** Limit scratch and candidate overlap to physical requests payable by the source in isolation. */
    void beginControl(std::size_t room) noexcept {
        controlRoom_ = room;
    }

    void endControl() noexcept {
        controlRoom_.reset();
    }

    /** Release destroyed or unsuccessfully allocated backing without refunding caller work.
     * @param bytes Previously reserved allocation request size.
     */
    void relinquish(std::size_t bytes, bool output = false) noexcept {
        if (output && output_) {
            output_->used.fetch_sub(bytes, std::memory_order_relaxed);

            return;
        }

        if (controlRoom_)
            *controlRoom_ += bytes;

        assert(bytes <= physical_.usedBytes() - sizeof(LiveStorage));
        physical_.state()->used.fetch_sub(bytes, std::memory_order_relaxed);
    }

    /** Inspect requested bytes currently held by this epoch's owners.
     * @return Live requested byte count, including fixed metadata.
     */
    [[nodiscard]] std::size_t resident() const noexcept {
        return physical_.usedBytes();
    }

    /** Inspect the highest admitted simultaneous ownership.
     * @return Requested byte peak since epoch creation, never a process RSS measurement.
     */
    [[nodiscard]] std::size_t peak() const noexcept {
        return physical_.state()->peak.load(std::memory_order_relaxed);
    }

    /** Borrow pure allocation accounting without retaining the operational owner.
     * @return Atomic epoch capacity state, safe through detached strong and weak release.
     */
    [[nodiscard]] const core::detail::RecordByteBudget &physical() const noexcept {
        return physical_;
    }

    /** Transfer existing schema capacity to its pure owner without charging it twice.
     * @param bytes Dynamic schema capacity included in the original base reservation.
     * @return Independent reservation that may outlive this serialized ledger.
     */
    core::detail::RecordByteReservation transferBase(std::size_t bytes) noexcept {
        assert(bytes <= base_);
        base_ -= bytes;

        return core::detail::RecordByteReservation::adopt(physical_.state(), bytes);
    }

    /** Transfer operational fixed backing to the session object that actually owns it.
     * @return Reservation released after the session's framer and composer are destroyed.
     */
    core::detail::RecordByteReservation transferRemainingBase() noexcept {
        return transferBase(base_);
    }
};

/** Charge each monotonic upstream block, with zero growth for fixed arenas. */
class LiveArenaUpstream final : public std::pmr::memory_resource {
    LiveStorage &storage_;
    const std::size_t limit_;
    std::size_t resident_ = 0;

    void *do_allocate(std::size_t bytes, std::size_t alignment) override {
        if (bytes > limit_ - resident_)
            throw LiveStorageLimit{};

        if (!storage_.reserve(bytes))
            throw LiveStorageLimit{storage_.occupied()};

        try {
            auto *block = detail::allocateArenaBlock(bytes, alignment);
            resident_ += bytes;

            return block;
        } catch (...) {
            storage_.relinquish(bytes);
            throw;
        }
    }

    void do_deallocate(void *pointer, std::size_t bytes, std::size_t alignment) override {
        detail::releaseArenaBlock(pointer, alignment);
        resident_ -= bytes;
        storage_.relinquish(bytes);
    }

    bool do_is_equal(const std::pmr::memory_resource &other) const noexcept override {
        return this == &other;
    }

    public:
    /** Use the arena's epoch ledger and a separate finite growth allowance.
     * @param storage Borrowed ledger kept alive by the containing arena.
     * @param limit Maximum simultaneous upstream block bytes.
     */
    LiveArenaUpstream(LiveStorage &storage, std::size_t limit) noexcept : storage_(storage), limit_(limit) {
    }

    /** Inspect the currently admitted complete upstream blocks.
     * @return Present byte charge including unused space in retained blocks.
     */
    [[nodiscard]] std::size_t resident() const noexcept {
        return resident_;
    }
};

/** Intrusive serialized epoch lease without an additional allocator control block. */
class LiveStorageLease {
    LiveStorage *storage_ = nullptr; ///< Null only for an empty or moved-from lease.

    public:
    /** Retain one existing ledger.
     * @param storage Existing ledger; null creates an empty lease.
     */
    explicit LiveStorageLease(LiveStorage *storage = nullptr) noexcept : storage_(storage) {
        if (storage_) {
            storage_->retain();
        }
    }

    /** Retain the same ledger independently.
     * @param other Source lease; no backing allocation occurs.
     */
    LiveStorageLease(const LiveStorageLease &other) noexcept : LiveStorageLease(other.storage_) {
    }

    /** Transfer one existing reference without changing its count.
     * @param other Source, made empty.
     */
    LiveStorageLease(LiveStorageLease &&other) noexcept : storage_(other.storage_) {
        other.storage_ = nullptr;
    }

    /** Release an existing reference and retain the source.
     * @param other Lease to copy; self-assignment preserves ownership.
     * @return This lease.
     */
    LiveStorageLease &operator=(const LiveStorageLease &other) noexcept {
        if (this != &other) {
            LiveStorageLease next(other);
            swap(next);
        }

        return *this;
    }

    /** Release an existing reference and transfer the source.
     * @param other Lease to transfer; self-move preserves ownership.
     * @return This lease.
     */
    LiveStorageLease &operator=(LiveStorageLease &&other) noexcept {
        if (this != &other) {
            LiveStorageLease next(static_cast<LiveStorageLease &&>(other));
            swap(next);
        }

        return *this;
    }

    /** Release this lease after its separately accounted backing has been destroyed. */
    ~LiveStorageLease() {
        if (storage_) {
            storage_->release();
        }
    }

    /** Exchange identities without allocation.
     * @param other Lease to exchange.
     */
    void swap(LiveStorageLease &other) noexcept {
        auto *previous = storage_;
        storage_ = other.storage_;
        other.storage_ = previous;
    }

    /** Inspect this retained ledger.
     * @return Ledger pointer or null; lifetime is protected by this lease.
     */
    [[nodiscard]] LiveStorage *get() const noexcept {
        return storage_;
    }
};

/** Fixed requested arena backing; container reallocation never acquires upstream storage. */
class LiveArena {
    LiveStorageLease lease_;               ///< Outlives both owned backing and the resource using it.
    std::size_t bytes_;                    ///< Entire requested arena backing, including unused and abandoned slots.
    std::unique_ptr<std::byte[]> backing_; ///< Exactly bytes_ elements, admitted before construction.
    LiveArenaUpstream upstream_;           ///< Accounts optional growth under the same epoch ledger.
    std::pmr::monotonic_buffer_resource resource_; ///< Requested backing until the entire owner retires.

    /** Allocate a complete admitted block, rolling back storage admission on allocation failure.
     * @param storage Shared serialized epoch ledger.
     * @param bytes Exact byte-array request.
     * @return Owned allocation; configured exhaustion and allocation failure remain distinguishable.
     */
    static std::unique_ptr<std::byte[]> allocate(LiveStorage &storage, std::size_t bytes) {
        if (!bytes)
            return {};

        if (!storage.reserve(bytes)) {
            throw LiveStorageLimit{storage.occupied()};
        }

        try {
            return std::unique_ptr<std::byte[]>(new std::byte[bytes]);
        } catch (...) {
            storage.relinquish(bytes);
            throw;
        }
    }

    public:
    /** Reserve one fixed arena while old owners remain accounted.
     * @param storage Epoch ledger, retained by this arena.
     * @param bytes Initial arena backing; zero is finite.
     * @param growth Additional requested backing allowed through the upstream.
     */
    LiveArena(LiveStorage &storage, std::size_t bytes, std::size_t growth = 0)
        : lease_(&storage), bytes_(bytes), backing_(allocate(storage, bytes)), upstream_(storage, growth),
          resource_(backing_.get(), bytes, &upstream_) {
    }

    /** Release the arena after every container using resource() has been destroyed. */
    ~LiveArena() {
        resource_.release();
        backing_.reset();
        lease_.get()->relinquish(bytes_);
    }

    /** Borrow the arena's allocator; its objects must die before this arena.
     * @return Resource with owner- and epoch-bounded backing.
     */
    [[nodiscard]] std::pmr::memory_resource *resource() noexcept {
        return &resource_;
    }

    /** Inspect the complete requested block, including spare and abandoned monotonic slots.
     * @return Complete block bytes admitted against the epoch ledger.
     */
    [[nodiscard]] std::size_t capacityBytes() const noexcept {
        return bytes_ + upstream_.resident();
    }
};

using Error = LiveError;
using Storage = LiveStorage;
constexpr std::size_t PREFIX_BYTES = 9;
constexpr std::int32_t HEARTBEAT = 0, DESCRIBE_PROTOCOL = 1, DESCRIBE_RECORDS = 2;
constexpr std::int32_t TICKER_DATA = 10, STREAM_DATA = 15, HISTORY_DATA = 20;

bool isSubscription(std::int32_t type) noexcept {
    switch (static_cast<SubscriptionMessage>(type)) {
    case SubscriptionMessage::TICKER_ADD:
    case SubscriptionMessage::TICKER_REMOVE:
    case SubscriptionMessage::STREAM_ADD:
    case SubscriptionMessage::STREAM_REMOVE:
    case SubscriptionMessage::HISTORY_ADD:
    case SubscriptionMessage::HISTORY_REMOVE:
        return true;
    }

    return false;
}

constexpr std::uint32_t TIME_BIT = 1, MARK_BIT = 2, DELTA_BIT = 4, LAG_BIT = 8;
constexpr std::uint32_t HEARTBEAT_MASK = TIME_BIT | MARK_BIT | DELTA_BIT | LAG_BIT;
constexpr std::size_t MAX_WIRE_COUNT = static_cast<std::size_t>(std::numeric_limits<std::int32_t>::max());
constexpr std::array<std::byte, 4> MAGIC{std::byte{'D'}, std::byte{'X'}, std::byte{'P'}, std::byte{'3'}};

/** Debit explicit turn work before executing it.
 * @param amount Requested units.
 * @param remaining Mutable remaining allowance; previous charges are never refunded.
 */
void debit(std::size_t amount, std::size_t &remaining) {
    if (amount > remaining) {
        throw Error::WORK_LIMIT;
    }

    remaining -= amount;
}

/** Add finite accounting values without wrapping.
 * @param left First term.
 * @param right Second term.
 * @return Checked sum; RESOURCE_LIMIT on overflow.
 */
std::size_t sum(std::size_t left, std::size_t right) {
    if (right > std::numeric_limits<std::size_t>::max() - left) {
        throw Error::RESOURCE_LIMIT;
    }

    return left + right;
}

/** Multiply finite accounting values without wrapping.
 * @param left First factor.
 * @param right Second factor.
 * @return Checked product; RESOURCE_LIMIT on overflow.
 */
std::size_t product(std::size_t left, std::size_t right) {
    if (left != 0 && right > std::numeric_limits<std::size_t>::max() / left) {
        throw Error::RESOURCE_LIMIT;
    }

    return left * right;
}

/** Charge a complete exact-text comparison.
 * @param left First exact borrowed text.
 * @param right Second exact borrowed text.
 * @param work Mutable caller-turn work.
 * @return Whether all UTF-16 code units match.
 */
bool same(std::u16string_view left, std::u16string_view right, LiveWork &work) {
    debit(1, work.visits);
    debit(sum(left.size(), right.size()), work.textUnits);

    return left == right;
}

/** Object metadata destroyed after all later arena/container members. */
struct OwnerLedger {
    LiveStorageLease lease; ///< Retains the ledger through every later member's destruction.
    std::size_t bytes;      ///< Already admitted exact object-allocation request.

    bool output;

    /** Adopt the factory's pre-admitted object allocation.
     * @param storage Serialized epoch ledger.
     * @param count Already reserved object bytes.
     */
    OwnerLedger(Storage &storage, std::size_t count, bool outgoing = false) noexcept
        : lease(&storage), bytes(count), output(outgoing) {
    }

    /** Keep the slot and actual object allocation admitted through destructor execution and deallocation. */
    template <class T> static void destroy(T *owner) noexcept {
        auto storage = owner->ledger.lease;
        const auto bytes = owner->ledger.bytes;
        const auto output = owner->ledger.output;
        std::destroy_at(owner);
        ::operator delete(owner);
        storage.get()->relinquish(bytes, output);
        storage.get()->relinquishOwner();
    }
};

/** One serialized owner slot and object request, reserved before candidate payload allocation. */
class OwnerAdmission {
    Storage &storage_;
    detail::SourceOutputQuota::PendingObject object_;
    const bool output_;
    bool active_ = true;

    public:
    /** Admit a slot before bytes, preserving configured refusal ahead of allocation faults.
     * @param storage Serialized ledger kept alive by the active source operation.
     * @param bytes Exact future object request, without its separately charged arena.
     */
    OwnerAdmission(Storage &storage, std::size_t bytes, bool output = false, detail::SourceOutputQuota *quota = nullptr)
        : storage_(storage), object_{bytes}, output_(output) {
        if (!storage_.reserveOwner())
            throw LiveStorageLimit{true};

        if (quota)
            return; // The complete funded envelope is priced after measurement.

        if (!storage_.reserve(bytes)) {
            storage_.relinquishOwner();
            throw LiveStorageLimit{storage_.occupied()};
        }

        object_.admitted = bytes;
    }

    /** Lend this slot's unpaid object request to a synchronous funded composer. */
    detail::SourceOutputQuota::PendingObject &pendingObject() noexcept {
        assert(active_ && output_ && object_.admitted == 0);

        return object_;
    }

    /** Adopt control payload rollback until the constructed owner's capacity takes over. */
    void reserveControlEnvelope(detail::SourceOutputQuota &quota, std::size_t capacity) {
        if (!quota.reserveEnvelope(capacity, &pendingObject()))
            throw LiveStorageLimit{};

        object_.admitted += capacity;
    }

    OwnerAdmission(const OwnerAdmission &) = delete;
    OwnerAdmission &operator=(const OwnerAdmission &) = delete;

    /** Return an unpublished slot and object request exactly once. */
    ~OwnerAdmission() {
        if (active_) {
            storage_.relinquish(object_.admitted, output_);
            storage_.relinquishOwner();
        }
    }

    /** Borrow the admitted storage while the object constructor can still fail. */
    Storage &storage(std::size_t bytes) const noexcept {
        assert(active_ && bytes == object_.bytes && object_.admitted >= bytes);

        return storage_;
    }

    /** The completed object's destroying delete now owns this slot and its backing charge. */
    void commit() noexcept {
        active_ = false;
    }
};

/** Allocate an object whose admission already precedes its candidate backing.
 * @tparam T Owner whose first member adopts an OwnerLedger without throwing.
 * @tparam Args Remaining constructor argument types.
 * @param admission Unconsumed slot/object request, rolled back if allocation fails.
 * @param args Constructor arguments.
 * @return Complete owner; failure preserves previous owners.
 */
template <typename T, typename... Args>
std::unique_ptr<T> makeAdmittedOwner(OwnerAdmission &admission, Args &&...args) {
    static_assert(alignof(T) <= alignof(std::max_align_t));
    auto *backing = ::operator new(sizeof(T));
    auto &storage = admission.storage(sizeof(T));

    try {
        auto result = std::unique_ptr<T>(::new (backing) T(storage, std::forward<Args>(args)...));
        admission.commit();

        return result;
    } catch (...) {
        // The permit remains active until after the failed object's raw allocation has been freed.
        ::operator delete(backing);
        throw;
    }
}

/** Admit and allocate one ordinary serialized owner.
 * @tparam T Owner with a first noexcept OwnerLedger member.
 * @tparam Args Remaining constructor argument types.
 * @param storage Serialized epoch ledger.
 * @param args Constructor arguments.
 * @return Complete owner or an atomic admission/allocation failure.
 */
template <typename T, typename... Args> std::unique_ptr<T> makeOwner(Storage &storage, Args &&...args) {
    OwnerAdmission admission(storage, sizeof(T));

    return makeAdmittedOwner<T>(admission, std::forward<Args>(args)...);
}

/** Scoped pre-admitted temporary backing, without a distinct retained-owner slot. */
struct TemporaryReservation {
    Storage &storage;  ///< Ledger retained by the active session operation.
    std::size_t bytes; ///< Temporary allocation allowance.

    /** Reserve temporary backing while old owners remain charged.
     * @param ledger Serialized epoch ledger.
     * @param count Complete allocation allowance.
     */
    TemporaryReservation(Storage &ledger, std::size_t count) : storage(ledger), bytes(count) {
        if (!storage.reserve(count)) {
            throw LiveStorageLimit{};
        }
    }

    /** Release temporary ownership without refunding turn work. */
    ~TemporaryReservation() {
        storage.relinquish(bytes);
    }
};

/** Pure local catalog, moved once after all session-creation allocations succeed. */
struct ReceiveCatalog {
    core::detail::RecordByteReservation reservation; ///< Original dynamic schema charge, outliving operational state.
    std::optional<core::LocalSchema> schema;         ///< Engaged once by the final noexcept session construction.
    const std::size_t capacityBytes; ///< Dynamic declarations plus actual catalog shared-control request.
    core::detail::FundedSchemaOrigin sharedSchema{}; ///< Immutable prepaid endpoint registry or empty.

    const core::LocalSchema &local() const noexcept {
        return sharedSchema.schema ? *sharedSchema.schema : *schema;
    }

    /** Adopt the already charged dynamic schema capacity.
     * @param storage Pure reservation transferred from the session's initial base.
     * @param capacity Complete shared-control and dynamic declaration capacity.
     */
    ReceiveCatalog(core::detail::RecordByteReservation storage, std::size_t capacity) noexcept
        : reservation(std::move(storage)), capacityBytes(capacity) {
    }
};

/** Pure growth resource; release never visits a live session or its owner-slot ledger. */
class ReceiveArenaUpstream final : public std::pmr::memory_resource {
    std::shared_ptr<core::detail::RecordByteState> physical_;
    const std::size_t maximum_;
    std::size_t used_ = 0;

    void *do_allocate(std::size_t bytes, std::size_t alignment) override {
        if (bytes > maximum_ - used_)
            throw LiveStorageLimit{};

        try {
            physical_->reserve(bytes);
        } catch (core::detail::RecordBlockError error) {
            throw LiveStorageLimit{error == core::detail::RecordBlockError::WOULD_BLOCK};
        }

        try {
            auto *memory = detail::allocateArenaBlock(bytes, alignment);
            used_ += bytes;

            return memory;
        } catch (...) {
            physical_->used.fetch_sub(bytes, std::memory_order_relaxed);
            throw;
        }
    }

    void do_deallocate(void *memory, std::size_t bytes, std::size_t alignment) override {
        detail::releaseArenaBlock(memory, alignment);
        used_ -= bytes;
        physical_->used.fetch_sub(bytes, std::memory_order_relaxed);
    }

    bool do_is_equal(const std::pmr::memory_resource &other) const noexcept override {
        return this == &other;
    }

    public:
    /** Limit actual monotonic growth requests in one frame.
     * @param physical Pure epoch byte domain, retained through final deallocation.
     * @param maximum Remaining frame backing allowance.
     */
    ReceiveArenaUpstream(std::shared_ptr<core::detail::RecordByteState> physical, std::size_t maximum) noexcept
        : physical_(std::move(physical)), maximum_(maximum) {
    }

    /** Inspect actual requested growth capacity.
     * @return Complete outstanding upstream block bytes.
     */
    std::size_t capacityBytes() const noexcept {
        return used_;
    }
};

/** Frame backing and allocator with only pure atomic final-release dependencies. */
class ReceiveArena {
    core::detail::RecordByteReservation reservation_;
    const std::size_t initial_;
    std::unique_ptr<std::byte[]> backing_;
    ReceiveArenaUpstream upstream_;
    std::pmr::monotonic_buffer_resource resource_;

    public:
    /** Reserve before allocating, preserving the combined control/backing frame cap.
     * @param physical Pure epoch accounting.
     * @param initial Initial actual byte-array request.
     * @param growth Maximum additional actual block requests.
     */
    ReceiveArena(const core::detail::RecordByteBudget &physical, std::size_t initial, std::size_t growth)
        : reservation_(physical.state(), initial), initial_(initial),
          backing_(std::make_unique_for_overwrite<std::byte[]>(initial)), upstream_(physical.state(), growth),
          resource_(backing_.get(), initial, &upstream_) {
    }

    /** Resource destruction precedes initial backing and its reservation by member order. */
    ~ReceiveArena() = default;

    /** Borrow the permanent resource for decoder and immutable descriptors.
     * @return Allocator valid until this arena dies.
     */
    std::pmr::memory_resource *resource() noexcept {
        return &resource_;
    }

    /** Inspect all retained initial, growth, abandoned and spare capacity.
     * @return Complete actual backing requests, excluding the shared owner control.
     */
    std::size_t capacityBytes() const noexcept {
        return initial_ + upstream_.capacityBytes();
    }
};

/** One frozen decoded frame; aliases retain no operational state or strong self references. */
struct ReceiveRecordBatch : core::detail::SharedRecordPayload::Batch {
    std::shared_ptr<const ReceiveCatalog> catalog;     ///< Complete local declarations and preserved provenance.
    const core::detail::RecordSourceGeneration source; ///< Stable pure epoch and committed generation labels.
    const std::size_t controlBytes; ///< Actual original allocate_shared request, retained through weak controls.
    ReceiveArena arena;             ///< Permanent decoder and descriptor backing, destroyed after every PMR object.
    detail::PmrStreamDataResult decoded;           ///< Owning exact values and complete physical source metadata.
    std::pmr::vector<core::FieldValueView> fields; ///< Frozen core descriptors, without operational view dependencies.
    std::pmr::vector<core::detail::SharedRecordPayload>
        payloads; ///< Non-owning row descriptors; no strong self aliases.

    /** Construct permanently before the decoder can create inline payload storage.
     * @param physical Pure epoch capacity domain.
     * @param binding Immutable complete local schema.
     * @param generation Selected committed source generation.
     * @param control Actual derived shared-control request.
     * @param initial Initial frame backing request after control admission.
     * @param growth Additional frame backing allowance.
     */
    ReceiveRecordBatch(const core::detail::RecordByteBudget &physical, std::shared_ptr<const ReceiveCatalog> binding,
                       core::detail::RecordSourceGeneration generation, std::size_t control, std::size_t initial,
                       std::size_t growth)
        : Batch(std::unique_ptr<std::byte[]>{}, 0), catalog(std::move(binding)), source(generation),
          controlBytes(control), arena(physical, initial, growth), decoded(*arena.resource()), fields(arena.resource()),
          payloads(arena.resource()) {
        storageKind = StorageKind::RECEIVE_FRAME;
        Batch::schema = &catalog->local();
        Batch::sourceGeneration = source.generation;
        Batch::sourceOrigin = source.origin;
    }

    /** Build final descriptors after decode has stopped moving even inline strings.
     * @param work Remaining descriptor-construction credits.
     */
    void complete(LiveWork &work) {
        std::size_t count = 0;

        for (const auto &record : decoded.records) {
            debit(1, work.visits);
            count = sum(count, record.typedValues.size());
        }

        debit(sum(count, decoded.records.size()), work.visits);
        fields.reserve(count);
        payloads.reserve(decoded.records.size());

        for (const auto &record : decoded.records) {
            const auto start = fields.size();
            auto bytes = sum(product(record.symbol.units.size(), sizeof(char16_t)),
                             product(record.typedValues.size(), sizeof(core::FieldValueView)));

            for (const auto &field : record.typedValues) {
                fields.push_back(
                    {field.type, field.raw,
                     field.units ? std::optional<std::u16string_view>{*field.units} : std::nullopt,
                     field.bytes ? std::optional<std::span<const std::byte>>{*field.bytes} : std::nullopt});
                bytes = sum(bytes, field.units ? product(field.units->size(), sizeof(char16_t)) : 0);
                bytes = sum(bytes, field.bytes ? field.bytes->size() : 0);
            }

            payloads.emplace_back(
                this, std::u16string_view(record.symbol.units),
                std::span<const core::FieldValueView>(fields).subspan(start, record.typedValues.size()), bytes);
        }

        rows = payloads.data();
    }

    /** Publish the final complete retained capacity after wrapper descriptors are allocated. */
    void freeze() noexcept {
        bytes = arena.capacityBytes() + controlBytes + catalog->capacityBytes -
                core::detail::SharedRecordPayload::controlBytes();
    }
};

/** Exact nullable property owned exclusively by an explicit arena. */
struct Property {
    std::optional<std::pmr::u16string> key;   ///< Exact nullable key.
    std::optional<std::pmr::u16string> value; ///< Exact nullable value.
};

/** Directional message with owned local property overrides. */
struct Message {
    std::int32_t id;                         ///< Numeric wire identity.
    std::optional<std::pmr::u16string> name; ///< Exact nullable wire name.
    std::pmr::vector<Property> properties;   ///< Local overrides, merged by exact nullable key.

    /** Adopt identity and the explicit property allocator.
     * @param value Numeric identity.
     * @param text Exact optional name.
     * @param resource Explicit arena resource.
     */
    Message(std::int32_t value, std::optional<std::pmr::u16string> text, std::pmr::memory_resource &resource)
        : id(value), name(std::move(text)), properties(&resource) {
    }
};

/** Complete or delta peer metadata, with no endpoint/socket state. */
struct Protocol {
    std::pmr::vector<Property> properties; ///< Top-level exact properties.
    std::pmr::vector<Message> send;        ///< Peer send declarations.
    std::pmr::vector<Message> receive;     ///< Peer receive declarations.
    bool received = false;                 ///< A complete valid descriptor has been admitted.

    /** Select the sole allocator for every container.
     * @param resource Explicit arena resource.
     */
    explicit Protocol(std::pmr::memory_resource &resource)
        : properties(&resource), send(&resource), receive(&resource) {
    }
};

/** Borrow exact nullable text without allocating.
 * @param text Owned optional text.
 * @return Exact nullable immutable view.
 */
std::optional<std::u16string_view> view(const std::optional<std::pmr::u16string> &text) noexcept {
    return text ? std::optional<std::u16string_view>{*text} : std::nullopt;
}

/** Clone exact nullable text into an explicitly owned arena.
 * @param text Borrowed nullable text.
 * @param resource Candidate arena resource.
 * @param work Mutable caller-turn credits.
 * @return Independent exact nullable text.
 */
std::optional<std::pmr::u16string> clone(std::optional<std::u16string_view> text, std::pmr::memory_resource &resource,
                                         LiveWork &work) {
    if (!text) {
        return {};
    }

    debit(text->size(), work.textUnits);

    return std::pmr::u16string(*text, &resource);
}

/** Compare nullable property keys through charged exact code units.
 * @param left First nullable key.
 * @param right Second nullable key.
 * @param work Mutable caller-turn credits.
 * @return Whether nullability and all code units match.
 */
bool sameKey(std::optional<std::u16string_view> left, std::optional<std::u16string_view> right, LiveWork &work) {
    debit(1, work.visits);

    return left.has_value() == right.has_value() && (!left || same(*left, *right, work));
}

/** Find effective property text without changing its nullable representation.
 * @param properties Immutable property list.
 * @param key Exact non-null lookup key.
 * @param work Mutable turn comparison credits.
 * @return Pointer to its nullable value, or null when absent.
 */
const std::optional<std::pmr::u16string> *property(const std::pmr::vector<Property> &properties,
                                                   std::u16string_view key, LiveWork &work) {
    for (const auto &entry : properties) {
        debit(1, work.visits);

        if (entry.key && same(*entry.key, key, work)) {
            return &entry.value;
        }
    }

    return nullptr;
}

/** Recognize exact known protocol message names.
 * @param id Numeric identity.
 * @return Exact known name, or empty for an unknown identity.
 */
std::u16string_view messageName(std::int32_t id) noexcept {
    switch (id) {
    case 0:
        return u"HEARTBEAT";
    case 1:
        return u"DESCRIBE_PROTOCOL";
    case 2:
        return u"DESCRIBE_RECORDS";
    case 4:
        return u"PART";
    case 5:
        return u"RAW_DATA";
    case 10:
        return u"TICKER_DATA";
    case 11:
        return u"TICKER_ADD_SUBSCRIPTION";
    case 12:
        return u"TICKER_REMOVE_SUBSCRIPTION";
    case 15:
        return u"STREAM_DATA";
    case 16:
        return u"STREAM_ADD_SUBSCRIPTION";
    case 17:
        return u"STREAM_REMOVE_SUBSCRIPTION";
    case 20:
        return u"HISTORY_DATA";
    case 21:
        return u"HISTORY_ADD_SUBSCRIPTION";
    case 22:
        return u"HISTORY_REMOVE_SUBSCRIPTION";
    default:
        return {};
    }
}

/** Resolve Java's name-only sentinel.
 * @param name Nullable exact peer name.
 * @return Known numeric identity or minus one.
 */
std::int32_t messageId(std::optional<std::u16string_view> name) noexcept {
    if (name) {
        for (const auto id : {0, 1, 2, 4, 5, 10, 11, 12, 15, 16, 17, 20, 21, 22}) {
            if (messageName(id) == *name) {
                return id;
            }
        }
    }

    return -1;
}

/** Match capability by both numeric identity and exact known name.
 * @param messages Effective directional declarations.
 * @param id Required identity.
 * @param work Mutable turn comparison credits.
 * @return True only for a matching known declaration.
 */
bool capability(const std::pmr::vector<Message> &messages, std::int32_t id, LiveWork &work) {
    for (const auto &message : messages) {
        debit(1, work.visits);

        if (message.id == id) {
            return message.name && same(*message.name, messageName(id), work);
        }
    }

    return false;
}

/** Recognize an exact hs comma token; unknown options remain informational.
 * @param options Exact nullable effective option value.
 * @return Whether an hs token occurs without normalization.
 */
bool hasHistorySnapshot(const std::optional<std::pmr::u16string> *options) noexcept {
    if (!options || !*options) {
        return false;
    }

    const std::u16string_view text(**options);
    std::size_t start = 0;

    while (start <= text.size()) {
        const auto end = text.find(u',', start);

        if (text.substr(start, end == text.npos ? text.size() - start : end - start) == u"hs") {
            return true;
        }

        if (end == text.npos) {
            break;
        }

        start = end + 1;
    }

    return false;
}

/** Merge exact properties by key; authorization secrets never enter published state.
 * @param target Candidate-owned properties.
 * @param incoming Complete borrowed delta.
 * @param resource Candidate arena.
 * @param work Mutable turn credits.
 */
void mergeProperties(std::pmr::vector<Property> &target, const std::pmr::vector<Property> &incoming,
                     std::pmr::memory_resource &resource, LiveWork &work) {
    debit(target.size(), work.visits);
    target.reserve(sum(target.size(), incoming.size()));

    for (const auto &entry : incoming) {
        debit(1, work.visits);

        if (entry.key && same(*entry.key, u"authorization", work)) {
            continue;
        }

        Property *destination = nullptr;

        for (auto &old : target) {
            if (sameKey(view(old.key), view(entry.key), work)) {
                destination = &old;
                break;
            }
        }

        auto value = clone(view(entry.value), resource, work);

        if (destination) {
            destination->value.reset();

            if (value) {
                destination->value.emplace(std::move(*value));
            }
        } else {
            target.push_back({clone(view(entry.key), resource, work), std::move(value)});
        }
    }
}

/** Merge directional declarations by ID, retaining the first name.
 * @param target Candidate-owned declarations.
 * @param incoming Complete borrowed delta.
 * @param resource Candidate arena.
 * @param work Mutable turn credits.
 */
void mergeMessages(std::pmr::vector<Message> &target, const std::pmr::vector<Message> &incoming,
                   std::pmr::memory_resource &resource, LiveWork &work) {
    debit(target.size(), work.visits);
    target.reserve(sum(target.size(), incoming.size()));

    for (const auto &entry : incoming) {
        Message *destination = nullptr;

        for (auto &old : target) {
            debit(1, work.visits);

            if (old.id == entry.id) {
                destination = &old;
                break;
            }
        }

        if (!destination) {
            target.emplace_back(entry.id, clone(view(entry.name), resource, work), resource);
            destination = &target.back();
        }

        mergeProperties(destination->properties, entry.properties, resource, work);
    }
}

/** Bounded DXP3 reader using the explicit scratch arena and shared primitives. */
class ProtocolParser {
    std::span<const std::byte> payload_;  ///< Borrowed complete payload.
    TapeDescriptorLimits limits_;         ///< Finite aggregate descriptor bounds.
    LiveWork &work_;                      ///< Mutable turn work.
    std::pmr::memory_resource &resource_; ///< Fixed scratch allocator.
    LiveDiagnostic &diagnostic_;          ///< Static/numeric checkpoints.
    std::size_t cursor_ = 0;              ///< Committed examination position.
    std::size_t units_ = 0;               ///< Successfully decoded text units.
    std::size_t properties_ = 0;          ///< Charged property pairs across all lists.
    std::size_t messages_ = 0;            ///< Charged directional messages.

    /** Read a shared compact primitive and commit exact examination.
     * @param wide Whether to retain compact-long rather than projected compact-int width.
     * @return Signed value; malformed input throws a static category.
     */
    std::int64_t number(bool wide) {
        diagnostic_.consumed = cursor_;
        const auto bytes = payload_.subspan(cursor_);

        if (wide) {
            const auto result = encoding::readCompactLong(bytes);
            cursor_ += result.consumed;
            diagnostic_.consumed = cursor_;

            if (result.status != encoding::Status::OK) {
                throw Error::MALFORMED;
            }

            return result.value;
        }

        const auto result = encoding::readCompactInt(bytes);
        cursor_ += result.consumed;
        diagnostic_.consumed = cursor_;

        if (result.status != encoding::Status::OK) {
            throw Error::MALFORMED;
        }

        return result.value;
    }

    /** Admit a finite count before allocating or iterating.
     * @param wide Whether the wire count uses compact-long.
     * @param used Already admitted aggregate entries.
     * @param maximum Aggregate finite bound.
     * @return Bounded nonnegative count, charged before subsequent work.
     */
    std::size_t count(bool wide, std::size_t &used, std::size_t maximum) {
        const auto value = number(wide);

        if (value < 0 || value > static_cast<std::int64_t>(MAX_WIRE_COUNT)) {
            throw Error::MALFORMED;
        }

        const auto result = static_cast<std::size_t>(value);

        if (result > maximum - used) {
            throw Error::RESOURCE_LIMIT;
        }

        used += result;
        debit(result, work_.visits);

        return result;
    }

    /** Read nullable text through the shared allocator-aware UTFString primitive.
     * @return Exact owning scratch text; primitive failures retain charged work.
     */
    std::optional<std::pmr::u16string> text() {
        diagnostic_.consumed = cursor_;
        const auto allowance = std::min(limits_.text.codeUnits, limits_.textUnits - units_);
        debit(std::min(allowance, payload_.size() - cursor_), work_.textUnits);
        auto decoded =
            encoding::readUtfString(payload_.subspan(cursor_), {limits_.text.bodyBytes, allowance}, resource_);
        cursor_ += decoded.consumed;
        diagnostic_.consumed = cursor_;

        if (decoded.status != encoding::Status::OK) {
            throw decoded.status == encoding::Status::RESOURCE_LIMIT ? Error::RESOURCE_LIMIT : Error::MALFORMED;
        }

        units_ += decoded.value ? decoded.value->size() : 0;

        return std::move(decoded.value);
    }

    /** Parse complete local property pairs into scratch-owned storage.
     * @param target Selected property list.
     */
    void properties(std::pmr::vector<Property> &target) {
        const auto size = count(true, properties_, limits_.properties);
        target.reserve(size);

        for (std::size_t index = 0; index < size; ++index) {
            auto key = text();
            auto value = text();
            target.push_back({std::move(key), std::move(value)});
        }
    }

    /** Parse one directional list without deriving capability from ID alone.
     * @param target Selected scratch-owned list.
     */
    void messages(std::pmr::vector<Message> &target) {
        const auto size = count(false, messages_, limits_.messages);
        target.reserve(size);

        for (std::size_t index = 0; index < size; ++index) {
            const auto rawId = static_cast<std::int32_t>(number(false));
            auto name = text();

            if (rawId == -1) {
                constexpr std::size_t KNOWN_IDENTITIES = 14;
                debit(KNOWN_IDENTITIES, work_.visits);
                debit(product(name ? name->size() : 0, KNOWN_IDENTITIES), work_.textUnits);
            }

            const auto id = rawId == -1 ? messageId(view(name)) : rawId;
            target.emplace_back(id, std::move(name), resource_);
            properties(target.back().properties);
        }
    }

    /** Consume one standard optional peer EndpointId without publishing routing identity.
     * The null JVMId read context uses ordinary nullable byte-array framing, not reference IDs.
     * UID bytes stay inside the bounded frame; nullable name uses the existing scratch/text limits.
     */
    void endpoint() {
        diagnostic_.stage = "descriptor-endpoint";
        constexpr std::size_t ENDPOINT_PRIMITIVE_VISITS = 3;
        debit(ENDPOINT_PRIMITIVE_VISITS, work_.visits);
        const auto length = number(true);

        if (length < -1 || length > static_cast<std::int64_t>(MAX_WIRE_COUNT)) {
            throw Error::MALFORMED;
        }

        if (length == -1) {
            return;
        }

        const auto bytes = static_cast<std::size_t>(length);

        if (bytes > payload_.size() - cursor_) {
            throw Error::MALFORMED;
        }

        debit(bytes, work_.visits);
        cursor_ += bytes;
        diagnostic_.consumed = cursor_;
        static_cast<void>(text());
        static_cast<void>(number(true));
    }

    public:
    /** Bind complete input and explicitly owned scratch allocation.
     * @param payload Complete DXP3 body, excluding frame/type.
     * @param limits Finite descriptor bounds.
     * @param work Mutable turn credits.
     * @param resource Fixed scratch allocator.
     * @param diagnostic Static/numeric parsing checkpoints.
     */
    ProtocolParser(std::span<const std::byte> payload, TapeDescriptorLimits limits, LiveWork &work,
                   std::pmr::memory_resource &resource, LiveDiagnostic &diagnostic)
        : payload_(payload), limits_(limits), work_(work), resource_(resource), diagnostic_(diagnostic) {
    }

    /** Parse one whole delta and at most one standard optional EndpointId.
     * @return Complete scratch-owned delta, never partial published state.
     */
    Protocol parse() {
        diagnostic_.stage = "protocol";
        debit(payload_.size(), work_.bytes);

        for (const auto byte : MAGIC) {
            if (cursor_ == payload_.size() || payload_[cursor_++] != byte) {
                throw Error::MALFORMED;
            }
        }

        Protocol result(resource_);
        properties(result.properties);
        messages(result.send);
        messages(result.receive);

        if (cursor_ != payload_.size()) {
            endpoint();
            diagnostic_.stage = "protocol";
        }

        if (cursor_ != payload_.size()) {
            diagnostic_.stage = "descriptor-extension";
            diagnostic_.consumed = cursor_;
            throw Error::UNSUPPORTED;
        }

        result.received = true;

        return result;
    }
};

/** Validate explicitly excluded live timing/type semantics.
 * @param protocol Whole effective candidate; opaque informational properties remain accepted.
 * @param work Mutable turn comparison credits.
 */
void validatePeer(const Protocol &protocol, LiveWork &work) {
    const auto *time = property(protocol.properties, u"time", work);

    if (time && *time && !(**time).empty() && !same(**time, u"NONE", work) && !same(**time, u"none", work)) {
        throw Error::UNSUPPORTED;
    }

    const auto *type = property(protocol.properties, u"type", work);

    if (type && *type && !(**type).empty() && !same(**type, u"qtp", work)) {
        throw Error::UNSUPPORTED;
    }
}

/** Map a description failure without publishing its completed prefix.
 * @param status Ordinary parser outcome.
 * @return Static live category.
 */
Error descriptionError(DescriptionStatus status) noexcept {
    if (status == DescriptionStatus::RESOURCE_LIMIT) {
        return Error::RESOURCE_LIMIT;
    }

    if (status == DescriptionStatus::ALLOCATION_FAILURE) {
        return Error::ALLOCATION_FAILURE;
    }

    return Error::MALFORMED;
}

/** Map a binding failure without replacing old state.
 * @param error Ordinary exact-type planner failure.
 * @return Static live category.
 */
Error bindingError(BindingError error) noexcept {
    if (error == BindingError::RESOURCE_LIMIT) {
        return Error::RESOURCE_LIMIT;
    }

    if (error == BindingError::ALLOCATION_FAILURE) {
        return Error::ALLOCATION_FAILURE;
    }

    if (error == BindingError::UNSUPPORTED_PROFILE) {
        return Error::UNSUPPORTED;
    }

    return Error::MALFORMED;
}

/** Map a complete-data failure without exposing its completed prefix.
 * @param status Ordinary decoder outcome.
 * @return Static live category.
 */
Error dataError(StreamDataStatus status) noexcept {
    if (status == StreamDataStatus::RESOURCE_LIMIT) {
        return Error::RESOURCE_LIMIT;
    }

    if (status == StreamDataStatus::ALLOCATION_FAILURE) {
        return Error::ALLOCATION_FAILURE;
    }

    if (status == StreamDataStatus::UNSUPPORTED_PROFILE) {
        return Error::UNSUPPORTED;
    }

    return Error::MALFORMED;
}

/** Map a composer rejection without poisoning the session.
 * @param error Existing composer failure.
 * @return Static live category.
 */
Error writerError(SubscriptionWriterError error) noexcept {
    if (error == SubscriptionWriterError::RESOURCE_LIMIT) {
        return Error::RESOURCE_LIMIT;
    }

    if (error == SubscriptionWriterError::WORK_LIMIT) {
        return Error::WORK_LIMIT;
    }

    if (error == SubscriptionWriterError::ALLOCATION_FAILURE) {
        return Error::ALLOCATION_FAILURE;
    }

    if (error == SubscriptionWriterError::INVALID_STATE) {
        return Error::INVALID_STATE;
    }

    if (error == SubscriptionWriterError::UNSUPPORTED_DATA_FLAGS ||
        error == SubscriptionWriterError::UNSUPPORTED_DATA_REMOVAL) {
        return Error::UNSUPPORTED;
    }

    return Error::INVALID_CONFIGURATION;
}

/** Reserve bounded parse work before shared description loops execute.
 * @param limits Finite per-batch allowances.
 * @param payload Complete payload bytes.
 * @param work Mutable turn credits.
 * @param variableArena Whether the byte-derived profile uses actual payload bounds.
 */
void chargeDescriptions(DescriptionLimits limits, std::size_t payload, LiveWork &work) {
    debit(sum(limits.descriptions, limits.totalFields), work.visits);
    debit(product(limits.totalNameUnits, 2), work.textUnits);
    debit(payload, work.bytes);
}

/** Reserve complete data loops, symbol copies and sparse lookups before decoding.
 * @param limits Finite per-frame allowances.
 * @param descriptions Effective lookup length.
 * @param payload Complete payload bytes.
 * @param work Mutable turn credits.
 */
void chargeData(StreamDataLimits limits, std::size_t descriptions, std::size_t payload, LiveWork &work,
                bool variableArena) {
    if (variableArena) {
        // Each attempted row needs at least a symbol and a compact record ID. A trailing byte can
        // still start an unsuccessful attempt.
        const auto rows = payload / 2 + payload % 2;
        limits.processedRecords = std::min(limits.processedRecords, rows);
        limits.emittedRecords = std::min(limits.emittedRecords, rows);
    }

    const auto lookups = product(limits.processedRecords, sum(descriptions, 1));
    debit(sum(sum(lookups, limits.wireFields), sum(limits.emittedValues, limits.emittedRecords)), work.visits);
    const auto symbols = product(product(limits.processedRecords, limits.symbol.codeUnits), 3);
    debit(sum(symbols, product(limits.fieldUnits, 2)), work.textUnits);
    debit(product(payload, 2), work.bytes);
}
} // namespace

struct LiveSnapshot::State {
    static void operator delete(State *owner, std::destroying_delete_t) noexcept {
        OwnerLedger::destroy(owner);
    }

    OwnerLedger ledger;                            ///< Destroyed after all allocator-aware members and backing.
    core::detail::FundedSchemaOrigin sourceOrigin; ///< Retained after local contexts and arena backing are destroyed.
    std::size_t firstProvenancePlan =
        std::numeric_limits<std::size_t>::max(); ///< One stable representative of the snapshot's shared local identity.
    LiveArena arena;                             ///< Complete requested backing, including abandoned container growth.
    std::optional<TemporaryReservation> fixedMetadataReservation;
    std::shared_ptr<const core::detail::RecordBlockBinding> fixedMetadata;
    std::size_t references = 1; ///< Serialized intrusive handle count.
    std::uint64_t generation;   ///< Non-reused effective peer generation.
    Protocol protocol;          ///< Complete effective descriptor, without authorization secrets.
    std::pmr::vector<detail::PmrWireRecordDescription> descriptions; ///< Complete directional sender table.
    detail::PmrStreamDataContext context;                            ///< Immutable exact binding plans/defaults.
    std::pmr::vector<LivePropertyView> propertyViews;                ///< Stable top-level property views.
    std::pmr::vector<LivePropertyView> messageProperties;            ///< Flattened stable local-property views.
    std::pmr::vector<LiveMessageView> sendViews;                     ///< Stable directional send views.
    std::pmr::vector<LiveMessageView> receiveViews;                  ///< Stable directional receive views.
    std::pmr::vector<LiveFieldDescriptionView> fieldViews;           ///< Flattened stable physical-field views.
    std::pmr::vector<LiveRecordDescriptionView> descriptionViews;    ///< Stable effective description views.

    /** Initialize a complete candidate arena before variable metadata construction.
     * @param storage Ledger with pre-admitted object bytes.
     * @param bytes Exact arena capacity.
     * @param profile Immutable local exact-type policy.
     * @param value Candidate generation.
     */
    State(Storage &storage, std::size_t bytes, core::LocalProfile profile, std::uint64_t value, std::size_t growth = 0)
        : ledger(storage, sizeof(State)), arena(storage, bytes, growth), generation(value), protocol(*arena.resource()),
          descriptions(arena.resource()), context(profile, *arena.resource()), propertyViews(arena.resource()),
          messageProperties(arena.resource()), sendViews(arena.resource()), receiveViews(arena.resource()),
          fieldViews(arena.resource()), descriptionViews(arena.resource()) {
    }

    /** Clone complete old metadata without changing its owner.
     * @param old Immutable previous generation.
     * @param work Mutable turn credits.
     */
    void cloneFrom(const State &old, LiveWork &work) {
        mergeProperties(protocol.properties, old.protocol.properties, *arena.resource(), work);
        mergeMessages(protocol.send, old.protocol.send, *arena.resource(), work);
        mergeMessages(protocol.receive, old.protocol.receive, *arena.resource(), work);
        protocol.received = old.protocol.received;
        mergeDescriptions(old.descriptions, work);
    }

    /** Replace exact sender declarations in order using independent candidate ownership.
     * @param incoming Whole valid parsed batch or previous immutable table.
     * @param work Mutable turn credits.
     */
    void mergeDescriptions(const std::pmr::vector<detail::PmrWireRecordDescription> &incoming, LiveWork &work) {
        debit(descriptions.size(), work.visits);
        descriptions.reserve(sum(descriptions.size(), incoming.size()));

        for (const auto &record : incoming) {
            debit(1, work.visits);
            debit(record.name.size(), work.textUnits);
            detail::PmrWireRecordDescription next(record.senderId, std::pmr::u16string(record.name, arena.resource()),
                                                  *arena.resource());
            next.fields.reserve(record.fields.size());

            for (const auto &field : record.fields) {
                debit(1, work.visits);
                debit(field.name.size(), work.textUnits);
                next.fields.push_back({std::pmr::u16string(field.name, arena.resource()), field.serialTypeId});
            }

            auto found = descriptions.end();

            for (auto iter = descriptions.begin(); iter != descriptions.end(); ++iter) {
                debit(1, work.visits);

                if (iter->senderId == record.senderId) {
                    found = iter;
                    break;
                }
            }

            if (found == descriptions.end()) {
                descriptions.push_back(std::move(next));
            } else {
                *found = std::move(next);
            }
        }
    }

    /** Price the two arrays complete() reserves for an initial snapshot with no peer declarations.
     * Both element types have the same alignment. Their successive arrays need no padding inside
     * a suitably aligned byte-array allocation. Default field values own no text or byte payload.
     */
    static std::size_t initialArenaBytes(const core::LocalSchema &schema, std::size_t room, LiveWork &work) {
        namespace geometry = qdcxx::detail::storage_geometry;
        static_assert(geometry::translationUnitProfile() == geometry::Profile::UNKNOWN ||
                      (alignof(detail::PmrDefaultShape) == alignof(detail::PmrFieldValue) &&
                       alignof(detail::PmrDefaultShape) <= alignof(std::max_align_t)));
        std::size_t total = 0;
        const auto addArray = [&](std::size_t count, std::size_t width) {
            if (count > (room - total) / width)
                throw core::detail::RecordBlockError::CAPACITY_EXCEEDED;

            total += count * width;
        };

        addArray(schema.records().size(), sizeof(detail::PmrDefaultShape));

        if (schema.profile() != core::LocalProfile::COMPACT_INT_V1) {
            debit(schema.records().size(), work.visits);

            for (const auto &record : schema.records())
                addArray(record.fields.size(), sizeof(detail::PmrFieldValue));
        }

        return total;
    }

    /** Build complete shared-algorithm bindings and stable published views.
     * @param schema Immutable local schema.
     * @param limits Complete-generation finite bounds.
     * @param policy Explicit virtual-prefix recognition policy.
     * @param protocolLimits Complete effective descriptor bounds.
     * @param work Mutable turn credits.
     */
    void complete(const core::LocalSchema &schema, ContextLimits limits, FieldTimePolicy policy,
                  TapeDescriptorLimits protocolLimits, LiveWork &work, bool subscriptionOnly = false) {
        if (descriptions.size() > limits.descriptions) {
            throw Error::RESOURCE_LIMIT;
        }

        std::size_t properties = protocol.properties.size();
        std::size_t units = 0;
        /** Check one complete effective nullable text value.
         * @param text Exact optional text.
         */
        const auto checkText = [&](const std::optional<std::pmr::u16string> &text) {
            if (!text) {
                return;
            }

            debit(text->size(), work.textUnits);

            if (text->size() > protocolLimits.text.codeUnits) {
                throw Error::RESOURCE_LIMIT;
            }

            units = sum(units, text->size());

            if (units > protocolLimits.textUnits) {
                throw Error::RESOURCE_LIMIT;
            }
        };
        /** Check every complete property without flattening inheritance.
         * @param entries Candidate-owned exact properties.
         */
        const auto checkProperties = [&](const std::pmr::vector<Property> &entries) {
            for (const auto &entry : entries) {
                debit(1, work.visits);
                checkText(entry.key);
                checkText(entry.value);
            }
        };
        checkProperties(protocol.properties);

        for (const auto *messages : {&protocol.send, &protocol.receive}) {
            for (const auto &message : *messages) {
                debit(1, work.visits);
                properties = sum(properties, message.properties.size());
                checkText(message.name);
                checkProperties(message.properties);
            }
        }

        if (properties > protocolLimits.properties ||
            sum(protocol.send.size(), protocol.receive.size()) > protocolLimits.messages) {
            throw Error::RESOURCE_LIMIT;
        }

        validatePeer(protocol, work);
        const auto schemaLookups = limits.schema.lookups;
        const auto schemaNames = limits.schema.totalNameUnits;

        if (schema.records().size() > limits.schema.records) {
            throw Error::RESOURCE_LIMIT;
        }

        context.shapes.reserve(schema.records().size());
        context.plans.reserve(descriptions.size());

        for (const auto &record : schema.records()) {
            debit(1, work.visits);

            if (record.fields.size() > limits.schema.fields || record.lookups.size() > limits.schema.lookups ||
                record.name.size() > limits.schema.nameUnits || record.name.size() > limits.schema.totalNameUnits) {
                throw Error::RESOURCE_LIMIT;
            }

            limits.schema.fields -= record.fields.size();
            limits.schema.lookups -= record.lookups.size();
            limits.schema.totalNameUnits -= record.name.size();

            for (const auto &lookup : record.lookups) {
                debit(1, work.visits);
                debit(lookup.name.size(), work.textUnits);

                if (lookup.name.size() > limits.schema.nameUnits || lookup.name.size() > limits.schema.totalNameUnits) {
                    throw Error::RESOURCE_LIMIT;
                }

                limits.schema.totalNameUnits -= lookup.name.size();
            }

            if (schema.profile() != core::LocalProfile::COMPACT_INT_V1) {
                context.shapes.emplace_back(*arena.resource());
                context.shapes.back().values.reserve(record.fields.size());

                for (const auto &field : record.fields) {
                    debit(1, work.visits);
                    context.shapes.back().values.emplace_back(static_cast<core::SerialFieldType>(field.serialTypeId),
                                                              0);
                }
            }
        }

        std::size_t totalFields = 0;

        for (const auto &description : descriptions) {
            debit(1, work.visits);
            const auto fields = description.fields.size();
            totalFields = sum(totalFields, fields);
            debit(sum(sum(schema.records().size(), product(fields, 3)), product(fields, schemaLookups)), work.visits);
            std::size_t names = description.name.size();

            for (const auto &field : description.fields) {
                debit(1, work.visits);
                names = sum(names, field.name.size());
            }

            debit(product(sum(names, schemaNames), sum(sum(fields, schema.records().size()), 1)), work.textUnits);

            if (subscriptionOnly) {
                if (fields > limits.bindings.fields || names > limits.bindings.totalNameUnits ||
                    description.name.size() > limits.bindings.nameUnits ||
                    std::ranges::any_of(description.fields, [&](const auto &field) {
                        return field.name.size() > limits.bindings.nameUnits;
                    }))
                    throw Error::RESOURCE_LIMIT;

                limits.bindings.fields -= fields;
                limits.bindings.totalNameUnits -= names;
                detail::PmrRecordBinding binding(description.senderId, *arena.resource());
                const auto local =
                    std::ranges::find(schema.records(), std::u16string_view(description.name), [](const auto &record) {
                        return std::u16string_view(record.name);
                    });

                if (local != schema.records().end())
                    binding.localRecordId = local->id;

                context.plans.push_back(detail::PmrStreamRecordPlan{std::move(binding)});
                continue;
            }

            auto plan = detail::preparePmrPlan(description, schema, limits.bindings, policy, *arena.resource());

            if (!plan)
                throw bindingError(plan.error());

            limits.bindings.fields -= fields;
            limits.bindings.totalNameUnits -= names;

            if (plan->context.valid() && firstProvenancePlan == std::numeric_limits<std::size_t>::max())
                firstProvenancePlan = context.plans.size();

            context.plans.push_back(std::move(*plan));
        }

        propertyViews.reserve(protocol.properties.size());

        for (const auto &entry : protocol.properties) {
            debit(1, work.visits);
            propertyViews.push_back({view(entry.key), view(entry.value)});
        }

        messageProperties.reserve(properties - protocol.properties.size());
        /** Build stable directional views after reserving all flattened property slots.
         * @param source Owned candidate message declarations.
         * @param target Stable published directional views.
         */
        const auto publishMessages = [&](const std::pmr::vector<Message> &source,
                                         std::pmr::vector<LiveMessageView> &target) {
            target.reserve(source.size());

            for (const auto &message : source) {
                debit(1, work.visits);
                const auto start = messageProperties.size();

                for (const auto &entry : message.properties) {
                    debit(1, work.visits);
                    messageProperties.push_back({view(entry.key), view(entry.value)});
                }

                target.push_back({message.id, view(message.name),
                                  std::span(messageProperties).subspan(start, message.properties.size())});
            }
        };
        publishMessages(protocol.send, sendViews);
        publishMessages(protocol.receive, receiveViews);
        fieldViews.reserve(totalFields);
        descriptionViews.reserve(descriptions.size());

        for (const auto &description : descriptions) {
            debit(1, work.visits);
            const auto start = fieldViews.size();

            for (const auto &field : description.fields) {
                debit(1, work.visits);
                fieldViews.push_back({field.name, field.serialTypeId});
            }

            descriptionViews.push_back({description.senderId, description.name,
                                        std::span(fieldViews).subspan(start, description.fields.size())});
        }
    }
};

struct LiveEvent::State {
    static void operator delete(State *owner, std::destroying_delete_t) noexcept {
        OwnerLedger::destroy(owner);
    }

    OwnerLedger ledger;                                    ///< Released after every later member.
    LiveArena arena;                                       ///< Full fixed data/view backing.
    std::optional<TemporaryReservation> sharedReservation; ///< Serialized charge while external bytes remain retained.
    LiveSnapshot snapshot;                                 ///< Independently retained immutable peer generation.
    LiveEventKind kind;                                    ///< Whole-envelope kind.
    bool boundContexts = false;                            ///< Unprojected provenance resides in the snapshot.
    std::shared_ptr<ReceiveRecordBatch> received;          ///< Pure network payload; wrapper release stays serialized.
    std::size_t retainedAliasBytes = 0;      ///< Already physically charged pure receive backing retained by a slice.
    std::optional<std::int32_t> messageType; ///< Original message type, absent only for an empty envelope.
    std::optional<LiveHeartbeat> heartbeat;  ///< Selected explicit type0 fields.
    detail::PmrStreamDataResult decoded;     ///< Complete decoded owner, unpublished on failure.
    std::pmr::vector<LiveFieldValueView> fields; ///< Flattened stable value views.
    std::pmr::vector<LiveRecordView> records;    ///< Stable whole-frame local record views.
    std::pmr::vector<std::shared_ptr<const core::detail::SharedRecordPayload>> sharedRows;

    /** Borrow the schema pinned by this bound local event.
     * @return Snapshot-owned schema while contexts are deferred, or null for fully projected and eager events.
     */
    [[nodiscard]] const core::LocalSchema *boundSchema() const noexcept {
        return boundContexts ? &snapshot.state_->fixedMetadata->schema : nullptr;
    }

    /** Initialize a counted event arena without user-code execution.
     * @param storage Serialized epoch ledger.
     * @param bytes Complete arena capacity.
     * @param peer Immutable peer-generation handle.
     * @param value Whole-frame kind.
     * @param growth Optional additional backing allowance for DATA.
     * @param receive Optional pure decoded-data owner; its arena also holds wrapper-only descriptors.
     */
    State(Storage &storage, std::size_t bytes, LiveSnapshot peer, LiveEventKind value, std::size_t growth = 0,
          std::shared_ptr<ReceiveRecordBatch> receive = {})
        : ledger(storage, sizeof(State)), arena(storage, bytes, growth), snapshot(std::move(peer)), kind(value),
          received(std::move(receive)), decoded(*arena.resource()),
          fields(received ? received->arena.resource() : arena.resource()),
          records(received ? received->arena.resource() : arena.resource()),
          sharedRows(received ? received->arena.resource() : arena.resource()) {
    }

    /** Build views only after the whole data decoder succeeds.
     * @param work Mutable turn credits.
     * @param tapeMessageTimeMs Optional inherited tape MESSAGE cursor time, absent on network input.
     */
    void complete(LiveWork &work, std::optional<std::int64_t> tapeMessageTimeMs = std::nullopt) {
        if (received) {
            received->complete(work);
            debit(sum(received->fields.size(), received->decoded.records.size()), work.visits);
            fields.reserve(received->fields.size());
            records.reserve(received->decoded.records.size());
            sharedRows.reserve(received->decoded.records.size());

            for (std::size_t i = 0; i < received->decoded.records.size(); ++i) {
                const auto &record = received->decoded.records[i];
                const auto &payload = received->payloads[i];
                const auto start = fields.size();

                for (const auto &field : payload.fields())
                    fields.push_back({field.type, field.raw, field.units, field.bytes});

                records.push_back({record.localId, record.senderId, record.context, payload.symbol(),
                                   record.symbol.cipher, record.symbol.eventFlags, record.values,
                                   std::span(fields).subspan(start, payload.fields().size()), record.removalTime,
                                   record.fieldTime, tapeMessageTimeMs});
                sharedRows.emplace_back(received, &payload);
            }

            received->freeze();

            return;
        }

        std::size_t count = 0;

        for (const auto &record : decoded.records) {
            debit(1, work.visits);
            count = sum(count, record.typedValues.size());
        }

        debit(sum(count, decoded.records.size()), work.visits);
        fields.reserve(count);
        records.reserve(decoded.records.size());

        for (const auto &record : decoded.records) {
            const auto start = fields.size();

            for (const auto &field : record.typedValues) {
                fields.push_back(
                    {field.type, field.raw, view(field.units),
                     field.bytes ? std::optional<std::span<const std::byte>>{*field.bytes} : std::nullopt});
            }

            records.push_back({record.localId, record.senderId, record.context, record.symbol.units,
                               record.symbol.cipher, record.symbol.eventFlags, record.values,
                               std::span(fields).subspan(start, record.typedValues.size()), record.removalTime,
                               record.fieldTime, tapeMessageTimeMs});
        }
    }
};

std::size_t detail::TapeEventBridge::sourceEpochBytes() noexcept {
    return sizeof(Storage) + sizeof(LiveSnapshot::State);
}

detail::TapeEventBridge::TapeEventBridge(LiveSnapshot epoch, std::size_t eventBytes,
                                         std::size_t permanentBytes) noexcept
    : epoch_(std::move(epoch)), eventBytes_(eventBytes), fixedEpochBytes_(permanentBytes),
      dataOwnerFits_(epoch_.state_->ledger.lease.get()->availableOwners() != 0) {
}

TapeReader detail::TapeEventBridge::makeFixedSchemaReader(const core::LocalSchema &schema, TapeLimits limits,
                                                          StreamDataLimits dataPerFrame, FieldTimePolicy fieldTime,
                                                          SourceFrameStorage *storage,
                                                          core::LocalSchema *preparedSchema,
                                                          SourceTapeMetadata *metadata) {
    const auto provenance =
        preparedSchema ? TapeReader::SchemaProvenance::FUNDED_CONFIGURED : TapeReader::SchemaProvenance::CONFIGURED;

    return TapeReader(schema, limits, TapeMode::BINARY_CATALOG_V1, fieldTime, TapeExternalTimePolicy::DISABLED,
                      provenance, dataPerFrame, storage, preparedSchema, metadata);
}

std::expected<detail::TapeEventBridge, LiveError> detail::TapeEventBridge::create(LiveLimits limits, LiveWork &work) {
    return open(limits, work, nullptr);
}

std::expected<detail::TapeEventBridge, LiveError>
detail::TapeEventBridge::open(LiveLimits limits, LiveWork &work, const core::detail::RecordByteBudget *inputBudget) {
    constexpr auto fundedMetadata = core::detail::qualifiedRecordControlBytes<core::detail::RecordByteState>();

    if (inputBudget && !fundedMetadata)
        return std::unexpected(Error::INVALID_CONFIGURATION);

    try {
        debit(1, work.operations);
        debit(sizeof(Storage) + sizeof(LiveSnapshot::State), work.bytes);

        if (!inputBudget && limits.residentBytes < sizeof(Storage)) {
            return std::unexpected(Error::RESOURCE_LIMIT);
        }

        const auto release = [](Storage *value) {
            value->release();
        };
        std::unique_ptr<Storage, decltype(release)> storage(inputBudget
                                                                ? Storage::create(*inputBudget, 0, limits.owners)
                                                                : new Storage(limits.residentBytes, 0, limits.owners),
                                                            release);
        auto snapshot = makeOwner<LiveSnapshot::State>(*storage, 0, core::LocalProfile::BINARY_FIELDS_V1, 0);
        const auto fee =
            inputBudget ? fundedMetadata.value() : core::detail::RecordByteBudget::metadataAllocationBytes();
        const auto permanentBytes = sizeof(Storage) + sizeof(LiveSnapshot::State) + fee;

        return TapeEventBridge(LiveSnapshot(snapshot.release()), limits.eventBytes, permanentBytes);
    } catch (core::detail::RecordBlockError) {
        return std::unexpected(Error::RESOURCE_LIMIT);
    } catch (Error error) {
        return std::unexpected(error);
    } catch (const LiveStorageLimit &) {
        return std::unexpected(Error::RESOURCE_LIMIT);
    } catch (const std::bad_alloc &) {
        return std::unexpected(Error::ALLOCATION_FAILURE);
    }
}

std::expected<LiveEvent, detail::TapeDecodeFailure>
detail::TapeEventBridge::decodeData(TapeReader &reader, const Frame &frame, std::int32_t messageType,
                                    std::size_t frameBytes, LiveWork &work, std::optional<std::size_t> sourceCapacity,
                                    const SourceTapeMetadata *metadata) const {
    constexpr std::int32_t RAW_DATA = 5;

    if (!epoch_.state_ || reader.mode_ != TapeMode::BINARY_CATALOG_V1 || (!reader.context_ && !metadata) ||
        reader.status_ != TapeStatus::EVENT || frame.kind != FrameKind::MESSAGE ||
        (messageType != TICKER_DATA && messageType != STREAM_DATA && messageType != HISTORY_DATA) ||
        (frame.type != RAW_DATA && frame.type != messageType)) {
        return std::unexpected(TapeDecodeFailure{Error::INVALID_CONFIGURATION});
    }

    auto &storage = *epoch_.state_->ledger.lease.get();
    const auto capacity = storage.physical().state()->capacity;

    if (sourceCapacity)
        frameBytes = std::min(frameBytes, *sourceCapacity);

    if (!dataOwnerFits_ || frameBytes <= sizeof(LiveEvent::State) ||
        (!sourceCapacity && frameBytes > capacity - fixedEpochBytes_))
        return std::unexpected(TapeDecodeFailure{Error::RESOURCE_LIMIT});

    constexpr std::size_t initialBlockBytes = 4096;
    const auto arenaLimit = frameBytes - sizeof(LiveEvent::State);
    const auto initial = sourceCapacity ? std::min(arenaLimit, initialBlockBytes) : arenaLimit;
    const auto initialOwner = sizeof(LiveEvent::State) + initial;

    if (storage.availableOwners() == 0 || initialOwner > capacity - storage.resident())
        return std::unexpected(TapeDecodeFailure{Error::RESOURCE_LIMIT, true});

    reader.diagnostic_ = {};
    reader.diagnostic_.frameStart = frame.startOffset;
    reader.diagnostic_.payloadStart = frame.endOffset - frame.payload.size();

    if (reader.timingEvents_ == reader.limits_.timingEvents) {
        reader.fail(TapeError::RESOURCE_LIMIT, "timing");

        return std::unexpected(TapeDecodeFailure{Error::RESOURCE_LIMIT});
    }

    reader.diagnostic_.stage = "data";
    auto limits = reader.dataBudget();
    bool allocatingOwner = false;

    try {
        debit(1, work.operations);

        if (metadata) {
            std::size_t wire = 0, local = 0;
            debit(sum(metadata->context.plans.size(), metadata->context.shapes.size()), work.visits);

            for (const auto &plan : metadata->context.plans)
                wire = std::max(wire, plan.binding.fields.size());

            for (const auto &shape : metadata->context.shapes)
                local = std::max(local, shape.values.size());

            const auto shape = sourceDataLimits(limits, frame.payload.size(), wire, local);

            for (const auto member : TAPE_DATA_TOTALS)
                limits.*member = std::min(limits.*member, shape.*member);
        }

        chargeData(limits, metadata ? metadata->descriptions.size() : reader.descriptions_.size(), frame.payload.size(),
                   work, true);
        debit(initialOwner, work.bytes);
        allocatingOwner = true;
        auto event = makeOwner<LiveEvent::State>(storage, initial, epoch_, LiveEventKind::DATA, arenaLimit - initial);
        allocatingOwner = false;
        event->messageType = messageType;
        auto &decoded = event->decoded;
        decoded = metadata ? decodePmrStreamData(frame.payload, metadata->context, limits,
                                                 DataEventPolicy::BINARY_CATALOG_V1, *event->arena.resource(), true)
                           : decodePmrStreamData(frame.payload, *reader.context_, limits,
                                                 DataEventPolicy::BINARY_CATALOG_V1, *event->arena.resource());

        if (decoded.status != StreamDataStatus::OK) {
            if (decoded.status != StreamDataStatus::ALLOCATION_FAILURE)
                reader.dataStatus(decoded);

            return std::unexpected(TapeDecodeFailure{dataError(decoded.status)});
        }

        std::size_t values = 0;
        std::size_t symbolUnits = 0;

        for (auto &row : decoded.records) {
            if (row.fieldTime)
                row.fieldTime->sourceOrdinal += static_cast<std::uint64_t>(reader.records_);

            values += row.values.size() + row.typedValues.size();
            symbolUnits += row.symbol.units.size();
        }

        const auto time = reader.timing_.timestampMs ? std::optional{reader.timing_.eventTimeMs()} : std::nullopt;
        event->complete(work, time);
        reader.commitData(decoded, decoded.records.size(), values, symbolUnits);
        ++reader.timingEvents_;
        reader.dataStatus(decoded);

        return LiveEvent(std::move(event));
    } catch (Error error) {
        return std::unexpected(TapeDecodeFailure{error});
    } catch (const LiveStorageLimit &failure) {
        // The per-frame arena already excludes this source's permanently resident backing.
        return std::unexpected(TapeDecodeFailure{Error::RESOURCE_LIMIT, allocatingOwner || failure.occupied});
    } catch (const std::bad_alloc &) {
        return std::unexpected(TapeDecodeFailure{Error::ALLOCATION_FAILURE});
    } catch (const std::length_error &) {
        return std::unexpected(TapeDecodeFailure{Error::RESOURCE_LIMIT});
    }
}

std::expected<LiveEvent, LiveError> detail::TapeEventBridge::copy(const TapeFeedResult &result,
                                                                  std::int32_t messageType, LiveWork &work) const {
    constexpr std::int32_t RAW_DATA = 5;

    if (!epoch_.state_ || result.status != TapeStatus::EVENT || !result.frame ||
        (messageType != TICKER_DATA && messageType != STREAM_DATA && messageType != HISTORY_DATA) ||
        (result.frame->type != RAW_DATA && result.frame->type != messageType)) {
        return std::unexpected(Error::INVALID_CONFIGURATION);
    }

    try {
        debit(1, work.operations);
        debit(result.records.size(), work.visits);
        debit(sum(sizeof(LiveEvent::State), eventBytes_), work.bytes);
        auto event =
            makeOwner<LiveEvent::State>(*epoch_.state_->ledger.lease.get(), eventBytes_, epoch_, LiveEventKind::DATA);
        event->messageType = messageType;
        auto &records = event->decoded.records;
        auto *resource = event->arena.resource();
        records.reserve(result.records.size());

        for (const auto &source : result.records) {
            debit(sum(source.typedValues.size(), source.values.size()), work.visits);
            debit(source.symbol.units.size(), work.textUnits);
            detail::PmrStreamDataRecord record{source.localId,
                                               encoding::PmrSymbolValue(*resource),
                                               std::pmr::vector<std::int32_t>(resource),
                                               std::pmr::vector<detail::PmrFieldValue>(resource),
                                               source.context,
                                               source.senderId,
                                               source.removalTime,
                                               source.fieldTime};
            record.symbol.units.assign(source.symbol.units);
            record.symbol.cipher = source.symbol.cipher;
            record.symbol.eventFlags = source.symbol.eventFlags;
            record.symbol.eventFlagsBytes = source.symbol.eventFlagsBytes;
            record.values.assign(source.values.begin(), source.values.end());
            record.typedValues.reserve(source.typedValues.size());

            for (const auto &field : source.typedValues) {
                auto &value = record.typedValues.emplace_back(field.type, field.raw);

                if (field.units) {
                    debit(field.units->size(), work.textUnits);
                    value.units.emplace(field.units->data(), field.units->size(), resource);
                }

                if (field.bytes) {
                    debit(field.bytes->size(), work.bytes);
                    value.bytes.emplace(field.bytes->begin(), field.bytes->end(), resource);
                }
            }

            records.push_back(std::move(record));
        }

        const auto messageTime =
            result.timing && result.timing->timestampMs ? std::optional{result.timing->eventTimeMs()} : std::nullopt;
        event->complete(work, messageTime);

        return LiveEvent(std::move(event));
    } catch (Error error) {
        return std::unexpected(error);
    } catch (const LiveStorageLimit &) {
        return std::unexpected(Error::RESOURCE_LIMIT);
    } catch (const std::bad_alloc &) {
        return std::unexpected(Error::ALLOCATION_FAILURE);
    } catch (const std::length_error &) {
        return std::unexpected(Error::RESOURCE_LIMIT);
    }
}

detail::LocalEventOwner::LocalEventOwner(LiveSnapshot epoch, std::size_t eventBytes) noexcept
    : epoch_(std::move(epoch)), eventBytes_(eventBytes), fixedBytes_(epoch_.state_->ledger.lease.get()->resident()) {
}

detail::LocalStreamCapacity detail::LocalEventOwner::streamCapacity() const noexcept {
    const auto &storage = *epoch_.state_->ledger.lease.get();
    const auto maximum = storage.physical().state()->capacity;

    return {maximum - fixedBytes_, maximum - storage.resident()};
}

std::expected<detail::LocalEventOwner, LiveError>
detail::LocalEventOwner::create(LiveLimits limits, LiveWork &work,
                                std::shared_ptr<const core::detail::RecordBlockBinding> binding) {
    try {
        debit(1, work.operations);
        debit(sizeof(Storage) + sizeof(LiveSnapshot::State), work.bytes);

        if (limits.residentBytes < sizeof(Storage))
            return std::unexpected(Error::RESOURCE_LIMIT);

        const auto release = [](Storage *value) {
            value->release();
        };
        std::unique_ptr<Storage, decltype(release)> storage(new Storage(limits.residentBytes, 0, limits.owners),
                                                            release);
        auto snapshot = makeOwner<LiveSnapshot::State>(*storage, 0, core::LocalProfile::BINARY_FIELDS_V1, 0);

        if (binding) {
            debit(binding->retainedCapacityBytes(), work.bytes);
            snapshot->fixedMetadataReservation.emplace(*storage, binding->retainedCapacityBytes());
            snapshot->fixedMetadata = std::move(binding);
        }

        return LocalEventOwner(LiveSnapshot(snapshot.release()), limits.eventBytes);
    } catch (Error error) {
        return std::unexpected(error);
    } catch (const LiveStorageLimit &) {
        return std::unexpected(Error::RESOURCE_LIMIT);
    } catch (const std::bad_alloc &) {
        return std::unexpected(Error::ALLOCATION_FAILURE);
    }
}

std::size_t detail::LocalEventOwner::sourcePreparationBytes() noexcept {
    return sizeof(Storage) + sizeof(LiveSnapshot::State);
}

std::expected<detail::LocalEventOwner, LiveError>
detail::LocalEventOwner::createForSource(const core::detail::FundedSchemaOrigin &origin,
                                         const core::detail::RecordByteBudget &input, std::size_t permanentInputBytes,
                                         std::size_t decodedFrameBytes, LiveLimits limits, LiveWork &work,
                                         core::detail::RecordBlockError *pressure) {
    using Physical = core::detail::RecordBlockError;

    if (!origin.schema || !input.state() || !decodedFrameBytes)
        return std::unexpected(Error::INVALID_CONFIGURATION);

    try {
        debit(1, work.operations);
        const auto epochBytes = sourcePreparationBytes();
        debit(epochBytes, work.bytes);
        const auto capacity = input.state()->capacity;

        if (!limits.owners || permanentInputBytes > capacity || epochBytes > capacity - permanentInputBytes) {
            if (pressure)
                *pressure = Physical::CAPACITY_EXCEEDED;

            return std::unexpected(Error::RESOURCE_LIMIT);
        }

        const auto release = [](Storage *value) {
            value->release();
        };
        std::unique_ptr<Storage, decltype(release)> storage(Storage::create(input, 0, limits.owners), release);
        auto snapshot = makeOwner<LiveSnapshot::State>(*storage, 0, origin.schema->profile(), 0);
        LocalEventOwner owner(LiveSnapshot(snapshot.release()), decodedFrameBytes);
        owner.fixedBytes_ = permanentInputBytes + epochBytes;
        owner.epoch_.state_->sourceOrigin = origin;

        return owner;
    } catch (core::detail::RecordBlockError failure) {
        if (pressure)
            *pressure = failure;

        return std::unexpected(Error::RESOURCE_LIMIT);
    } catch (const LiveStorageLimit &failure) {
        if (pressure)
            *pressure = failure.occupied ? Physical::WOULD_BLOCK : Physical::CAPACITY_EXCEEDED;

        return std::unexpected(Error::RESOURCE_LIMIT);
    } catch (Error error) {
        return std::unexpected(error);
    } catch (const std::bad_alloc &) {
        return std::unexpected(Error::ALLOCATION_FAILURE);
    }
}

std::expected<LiveEvent, LiveError>
detail::LocalEventOwner::quoteForSource(std::int32_t localId, const core::RecordContext &context,
                                        std::u16string_view symbol, std::span<const core::FieldValueView> fields,
                                        std::optional<FieldEventTime> eventTime, LiveWork &work,
                                        core::detail::RecordBlockError *pressure) const {
    using Physical = core::detail::RecordBlockError;

    const auto &origin = epoch_.state_->sourceOrigin;

    if (!origin.schema || origin.schema->recordId(context) != std::optional{localId})
        return std::unexpected(Error::INVALID_CONFIGURATION);

    try {
        debit(fields.size() + 1, work.visits);
        std::size_t units = symbol.size(), opaque = 0;

        for (const auto &field : fields) {
            if (field.units)
                units = sum(units, field.units->size());

            if (field.bytes)
                opaque = sum(opaque, field.bytes->size());
        }

        const auto measured = compactStorage(1, fields.size(), units, opaque, false, 0);

        if (!measured) {
            if (pressure)
                *pressure = Physical::SIZE_OVERFLOW;

            return std::unexpected(measured.error());
        }

        auto &storage = *epoch_.state_->ledger.lease.get();
        const auto room = storage.physical().state()->capacity - fixedBytes_;

        if (measured->totalBytes > eventBytes_ || measured->totalBytes > room) {
            if (pressure)
                *pressure = Physical::CAPACITY_EXCEEDED;

            return std::unexpected(Error::RESOURCE_LIMIT);
        }

        struct ControlRoom {
            Storage &storage;

            ControlRoom(Storage &value, std::size_t bytes) noexcept : storage(value) {
                storage.beginControl(bytes);
            }

            ~ControlRoom() {
                storage.endControl();
            }
        } control(storage, room);

        const LocalStreamRow row{localId, context, symbol, fields};
        auto event = stream({&row, 1}, work, true, LiveDataMessage::TICKER_DATA, pressure);

        if (event)
            event->state_->records.front().fieldTime = eventTime;

        return event;
    } catch (Error error) {
        if (pressure && error == Error::RESOURCE_LIMIT)
            *pressure = Physical::SIZE_OVERFLOW;

        return std::unexpected(error);
    }
}

std::expected<LiveEvent, LiveError> detail::LocalEventOwner::quote(const core::RecordContext &context,
                                                                   std::u16string_view symbol,
                                                                   std::span<const core::FieldValue> fields,
                                                                   std::optional<FieldEventTime> eventTime,
                                                                   LiveWork &work) const {
    return record(LiveDataMessage::TICKER_DATA, 0, context, symbol, fields, 0, {}, eventTime, work);
}

std::expected<LiveEvent, LiveError>
detail::LocalEventOwner::record(LiveDataMessage type, std::int32_t localId, const core::RecordContext &context,
                                std::u16string_view symbol, std::span<const core::FieldValueView> fields,
                                std::int32_t flags, std::optional<std::int64_t> removalTime, LiveWork &work) const {
    return copyRecord(type, localId, context, symbol, fields, flags, removalTime, {}, work);
}

std::expected<LiveEvent, LiveError>
detail::LocalEventOwner::record(LiveDataMessage type, std::int32_t localId, const core::RecordContext &context,
                                std::u16string_view symbol, std::span<const core::FieldValue> fields,
                                std::int32_t flags, std::optional<std::int64_t> removalTime,
                                std::optional<FieldEventTime> eventTime, LiveWork &work) const {
    return copyRecord(type, localId, context, symbol, fields, flags, removalTime, eventTime, work);
}

template <typename Field>
void detail::LocalEventOwner::appendRecord(LiveEvent::State &event, std::int32_t localId,
                                           const core::RecordContext &context, std::u16string_view symbol,
                                           std::span<const Field> fields, std::int32_t flags,
                                           std::optional<std::int64_t> removalTime,
                                           std::optional<FieldEventTime> eventTime, LiveWork &work) {
    auto *resource = event.arena.resource();
    detail::PmrStreamDataRecord record{localId,
                                       encoding::PmrSymbolValue(*resource),
                                       std::pmr::vector<std::int32_t>(resource),
                                       std::pmr::vector<detail::PmrFieldValue>(resource),
                                       context,
                                       localId,
                                       removalTime,
                                       eventTime};
    record.symbol.units.assign(symbol);
    record.symbol.eventFlags = flags;

    if (const auto encoded = encoding::encodePentaSymbol(symbol))
        record.symbol.cipher = encoded->cipher;

    record.typedValues.reserve(fields.size());

    for (const auto &field : fields) {
        auto &value = record.typedValues.emplace_back(field.type, field.raw);

        if (field.units) {
            debit(field.units->size(), work.textUnits);
            value.units.emplace(resource);

            if (!field.units->empty())
                value.units->assign(field.units->data(), field.units->size());
        }

        if (field.bytes) {
            value.bytes.emplace(resource);

            if (!field.bytes->empty())
                value.bytes->assign(field.bytes->begin(), field.bytes->end());
        }
    }

    event.decoded.records.push_back(std::move(record));
}

std::expected<detail::LocalStreamStorage, LiveError>
detail::LocalEventOwner::compactStorage(std::size_t rows, std::size_t fields, std::size_t textUnits,
                                        std::size_t opaqueBytes, bool shared, std::size_t retainedBytes) noexcept {
    try {
        constexpr auto padding = alignof(LiveRecordView) + alignof(LiveFieldValueView) + alignof(char16_t) - 3;
        auto arena = sum(sum(product(rows, sizeof(LiveRecordView)), product(fields, sizeof(LiveFieldValueView))),
                         sum(sum(product(textUnits, sizeof(char16_t)), opaqueBytes), padding));

        if (shared) {
            arena = sum(arena, sum(product(rows, sizeof(std::shared_ptr<const core::detail::SharedRecordPayload>)),
                                   alignof(std::shared_ptr<const core::detail::SharedRecordPayload>) - 1));
        }

        const auto owner = sizeof(LiveEvent::State);

        return LocalStreamStorage{owner, arena, retainedBytes, sum(sum(owner, arena), retainedBytes)};
    } catch (LiveError error) {
        return std::unexpected(error);
    }
}

std::unique_ptr<LiveEvent::State> detail::LocalEventOwner::compactEvent(std::size_t rows, std::size_t fields,
                                                                        std::size_t units, std::size_t opaque,
                                                                        std::size_t retained, LiveDataMessage type,
                                                                        LiveWork &work) const {
    const auto measured = compactStorage(rows, fields, units, opaque, retained != 0, retained);

    if (!measured)
        throw measured.error();

    const auto bytes = measured->arenaBytes;
    debit(sum(measured->ownerBytes, bytes), work.bytes);
    debit(sum(fields, rows), work.visits);
    debit(units, work.textUnits);
    auto event = makeOwner<LiveEvent::State>(*epoch_.state_->ledger.lease.get(), bytes, epoch_, LiveEventKind::DATA);
    event->messageType = std::to_underlying(type);
    event->fields.reserve(fields);
    event->records.reserve(rows);

    if (retained) {
        event->sharedReservation.emplace(*epoch_.state_->ledger.lease.get(), retained);
        event->sharedRows.reserve(rows);
    }

    return event;
}

std::expected<LiveEvent, LiveError> detail::LocalEventOwner::boundStream(std::span<const BoundLocalRange> ranges,
                                                                         LiveDataMessage type, LiveWork &work) const {
    if (ranges.empty() || !epoch_.state_ || !epoch_.state_->fixedMetadata)
        return std::unexpected(Error::INVALID_CONFIGURATION);

    try {
        const auto &binding = epoch_.state_->fixedMetadata;
        debit(1, work.operations);
        std::size_t rows = 0, fields = 0, retained = 0;
        const core::detail::BoundRecordBatch *previous = nullptr;

        for (const auto &range : ranges) {
            const auto &block = range.block;

            if (!block || block->binding != binding || !block->rows || !block->metadata || !range.count ||
                range.first >= block->count || range.count > block->count - range.first)
                throw Error::INVALID_CONFIGURATION;

            rows = sum(rows, range.count);

            if (block.get() != previous) {
                retained = sum(retained, block->rows[range.first].residentBytes());
                previous = block.get();
            }

            for (std::size_t i = range.first; i < range.first + range.count; ++i) {
                const auto &metadata = block->metadata[i];
                const auto count = metadata.source.removalTime ? 0 : block->rows[i].fields().size();
                debit(sum(count, 1), work.visits);

                if (metadata.localId < 0 ||
                    static_cast<std::size_t>(metadata.localId) >= binding->schema.records().size())
                    throw Error::INVALID_CONFIGURATION;

                fields = sum(fields, count);
            }
        }

        // A public whole-frame view may later inspect and project every stable slot once.
        debit(rows, work.visits);
        auto event = compactEvent(rows, fields, 0, 0, retained, type, work);
        event->boundContexts = true;

        for (const auto &range : ranges) {
            for (std::size_t i = range.first; i < range.first + range.count; ++i) {
                const auto &metadata = range.block->metadata[i];
                const auto &payload = range.block->rows[i];
                const auto first = event->fields.size();

                if (!metadata.source.removalTime) {
                    for (const auto &field : payload.fields())
                        event->fields.emplace_back(field.type, field.raw, field.units, field.bytes);
                }

                const auto symbol = payload.symbol();
                const auto cipher = encoding::encodePentaSymbol(symbol);
                event->sharedRows.emplace_back(range.block, &payload);
                event->records.push_back({metadata.localId,
                                          metadata.localId,
                                          {},
                                          symbol,
                                          cipher ? cipher->cipher : 0,
                                          metadata.source.flags,
                                          {},
                                          std::span(event->fields).subspan(first),
                                          metadata.source.removalTime,
                                          {}});
            }
        }

        return LiveEvent(std::move(event));
    } catch (Error error) {
        return std::unexpected(error);
    } catch (const LiveStorageLimit &) {
        return std::unexpected(Error::RESOURCE_LIMIT);
    } catch (const std::bad_alloc &) {
        return std::unexpected(Error::ALLOCATION_FAILURE);
    } catch (const std::length_error &) {
        return std::unexpected(Error::RESOURCE_LIMIT);
    }
}

std::expected<LiveEvent, LiveError> detail::LocalEventOwner::stream(std::span<const LocalStreamRow> rows,
                                                                    LiveWork &work, bool compact, LiveDataMessage type,
                                                                    core::detail::RecordBlockError *pressure) const {
    if (rows.empty())
        return std::unexpected(Error::INVALID_CONFIGURATION);

    try {
        debit(1, work.operations);

        if (compact) {
            std::size_t fields = 0, units = 0, opaque = 0, retained = 0;
            const void *previousBatch = nullptr;

            for (const auto &row : rows) {
                debit(row.fields.size() + 1, work.visits);
                fields = sum(fields, row.fields.size());

                if (row.shared) {
                    if (row.shared->fixedOwnerIdentity() &&
                        (!epoch_.state_->fixedMetadata ||
                         epoch_.state_->fixedMetadata.get() != row.shared->fixedOwnerIdentity() ||
                         epoch_.state_->fixedMetadata->retainedCapacityBytes() != row.shared->fixedOwnerBytes() ||
                         epoch_.state_->fixedMetadata->schema.recordId(row.context) != std::optional{row.localId})) {
                        throw Error::INVALID_CONFIGURATION;
                    }

                    if ((!row.removalTime && (row.fields.data() != row.shared->fields().data() ||
                                              row.fields.size() != row.shared->fields().size())) ||
                        row.symbol != row.shared->symbol())
                        throw Error::INVALID_CONFIGURATION;

                    if (previousBatch != row.shared->batchIdentity()) {
                        retained = sum(retained, row.shared->residentBytes());
                        previousBatch = row.shared->batchIdentity();
                    }

                    continue;
                }

                units = sum(units, row.symbol.size());

                for (const auto &field : row.fields) {
                    if (field.units)
                        units = sum(units, field.units->size());

                    if (field.bytes)
                        opaque = sum(opaque, field.bytes->size());
                }
            }

            auto event = compactEvent(rows.size(), fields, units, opaque, retained, type, work);

            auto *resource = event->arena.resource();
            auto *text = units
                             ? static_cast<char16_t *>(resource->allocate(units * sizeof(char16_t), alignof(char16_t)))
                             : nullptr;
            auto *binary = opaque ? static_cast<std::byte *>(resource->allocate(opaque, alignof(std::byte))) : nullptr;
            const auto copyText = [&text](std::u16string_view source) {
                if (source.empty())
                    return std::u16string_view(u"");

                const std::u16string_view result(text, source.size());
                text = std::uninitialized_copy(source.begin(), source.end(), text);

                return result;
            };
            const auto copyBytes = [&binary](std::span<const std::byte> source) {
                if (source.empty())
                    return std::span<const std::byte>{};

                const std::span<const std::byte> result(binary, source.size());
                binary = std::uninitialized_copy(source.begin(), source.end(), binary);

                return result;
            };

            for (const auto &row : rows) {
                const auto start = event->fields.size();

                if (retained)
                    event->sharedRows.push_back(row.shared);

                for (const auto &field : row.fields) {
                    auto &value = event->fields.emplace_back(field.type, field.raw, std::nullopt, std::nullopt);

                    if (field.units)
                        value.units = row.shared ? *field.units : copyText(*field.units);

                    if (field.bytes)
                        value.bytes = row.shared ? *field.bytes : copyBytes(*field.bytes);
                }

                const auto cipher = encoding::encodePentaSymbol(row.symbol);
                event->records.push_back({row.localId,
                                          row.localId,
                                          row.context,
                                          row.shared ? row.symbol : copyText(row.symbol),
                                          cipher ? cipher->cipher : 0,
                                          row.flags,
                                          {},
                                          std::span(event->fields).subspan(start, row.fields.size()),
                                          row.removalTime,
                                          {}});
            }

            return LiveEvent(std::move(event));
        }

        const auto bytes = product(eventBytes_, rows.size());
        debit(sum(sizeof(LiveEvent::State), bytes), work.bytes);
        auto event =
            makeOwner<LiveEvent::State>(*epoch_.state_->ledger.lease.get(), bytes, epoch_, LiveEventKind::DATA);
        event->messageType = std::to_underlying(type);
        event->decoded.records.reserve(rows.size());

        for (const auto &row : rows) {
            debit(row.fields.size() + 1, work.visits);
            debit(row.symbol.size(), work.textUnits);
            appendRecord(*event, row.localId, row.context, row.symbol, row.fields, row.flags, row.removalTime, {},
                         work);
        }

        event->complete(work);

        return LiveEvent(std::move(event));
    } catch (Error error) {
        return std::unexpected(error);
    } catch (const LiveStorageLimit &failure) {
        if (pressure)
            *pressure = failure.occupied ? core::detail::RecordBlockError::WOULD_BLOCK
                                         : core::detail::RecordBlockError::CAPACITY_EXCEEDED;

        return std::unexpected(Error::RESOURCE_LIMIT);
    } catch (const std::bad_alloc &) {
        return std::unexpected(Error::ALLOCATION_FAILURE);
    } catch (const std::length_error &) {
        return std::unexpected(Error::RESOURCE_LIMIT);
    }
}

template <typename Field>
std::expected<LiveEvent, LiveError>
detail::LocalEventOwner::copyRecord(LiveDataMessage type, std::int32_t localId, const core::RecordContext &context,
                                    std::u16string_view symbol, std::span<const Field> fields, std::int32_t flags,
                                    std::optional<std::int64_t> removalTime, std::optional<FieldEventTime> eventTime,
                                    LiveWork &work) const {
    try {
        debit(1, work.operations);
        debit(fields.size() + 1, work.visits);
        debit(symbol.size(), work.textUnits);
        debit(sum(sizeof(LiveEvent::State), eventBytes_), work.bytes);
        auto event =
            makeOwner<LiveEvent::State>(*epoch_.state_->ledger.lease.get(), eventBytes_, epoch_, LiveEventKind::DATA);
        event->messageType = std::to_underlying(type);
        appendRecord(*event, localId, context, symbol, fields, flags, removalTime, eventTime, work);
        event->complete(work);

        return LiveEvent(std::move(event));
    } catch (Error error) {
        return std::unexpected(error);
    } catch (const LiveStorageLimit &) {
        return std::unexpected(Error::RESOURCE_LIMIT);
    } catch (const std::bad_alloc &) {
        return std::unexpected(Error::ALLOCATION_FAILURE);
    } catch (const std::length_error &) {
        return std::unexpected(Error::RESOURCE_LIMIT);
    }
}

struct LivePendingOutput::State {
    static void operator delete(State *owner, std::destroying_delete_t) noexcept {
        OwnerLedger::destroy(owner);
    }

    OwnerLedger ledger;                   ///< Retains epoch/object accounting until all backing is released.
    std::unique_ptr<std::byte[]> backing; ///< Fixed requested control allocation, when not a composer owner.
    std::optional<PendingSubscriptionOutput> subscription; ///< Whole writer-backed output.
    std::size_t capacity = 0;              ///< Globally charged full backing, including unused/consumed slots.
    std::size_t size = 0;                  ///< Exposed initialized envelope bytes.
    std::size_t consumed = 0;              ///< Local partial-write cursor, never peer acknowledgement.
    std::uint64_t subscriptionRecords = 0; ///< Exact composed ADD/REMOVE occurrences; zero for controls.

    /** Adopt pre-admitted output metadata.
     * @param storage Serialized epoch ledger.
     */
    explicit State(Storage &storage, std::size_t prepaidCapacity = 0) noexcept
        : ledger(storage, sizeof(State), true), capacity(prepaidCapacity) {
    }

    /** Destroy backing before relinquishing global credits. */
    ~State() {
        subscription.reset();
        backing.reset();
        ledger.lease.get()->relinquish(capacity, true);
    }

    /** Borrow complete initialized envelope bytes.
     * @return Immutable bytes owned by this state.
     */
    [[nodiscard]] std::span<const std::byte> bytes() const noexcept {
        return subscription ? subscription->bytes() : std::span<const std::byte>(backing.get(), size);
    }
};

namespace {
/** Canonical control composer writing only admitted output backing. */
class ControlWriter {
    std::span<std::byte> output_;    ///< Fixed admitted capacity.
    LiveWork &work_;                 ///< Mutable turn credits.
    encoding::UtfStringLimits text_; ///< Finite per-string bounds.
    std::size_t prefixSpace_;
    std::size_t cursor_;
    bool measuring_;

    public:
    /** Begin one exact message in admitted storage.
     * @param output Whole backing, including prefix staging.
     * @param work Mutable turn credits.
     * @param text Finite UTFString bounds.
     * @param type Known nonnegative message identity.
     */
    ControlWriter(std::span<std::byte> output, LiveWork &work, encoding::UtfStringLimits text, std::int32_t type,
                  std::size_t prefixSpace, bool measuring = false)
        : output_(output), work_(work), text_(text), prefixSpace_(prefixSpace), cursor_(prefixSpace),
          measuring_(measuring) {
        integer(type);
    }

    /** Append canonical compact-long preserving signed64 bits.
     * @param value Exact raw value.
     */
    void number(std::int64_t value) {
        std::array<std::byte, PREFIX_BYTES> encoded{};
        const auto result = encoding::writeCompactLong(value, encoded);
        raw(std::span(encoded).first(result.written));
    }

    /** Append canonical compact-int preserving its five-byte negative representation.
     * @param value Exact signed32 value.
     */
    void integer(std::int32_t value) {
        std::array<std::byte, PREFIX_BYTES> encoded{};
        const auto result = encoding::writeCompactInt(value, encoded);
        raw(std::span(encoded).first(result.written));
    }

    /** Copy already encoded fixed bytes.
     * @param bytes Borrowed initialized bytes.
     */
    void raw(std::span<const std::byte> bytes) {
        debit(bytes.size(), work_.bytes);

        if (measuring_) {
            cursor_ = sum(cursor_, bytes.size());

            return;
        }

        if (bytes.size() > output_.size() - cursor_) {
            throw Error::RESOURCE_LIMIT;
        }

        std::copy(bytes.begin(), bytes.end(), output_.begin() + static_cast<std::ptrdiff_t>(cursor_));
        cursor_ += bytes.size();
    }

    /** Encode exact nullable UTFString through the shared canonical primitive.
     * @param value Borrowed exact text or Java null.
     */
    void text(std::optional<std::u16string_view> value) {
        debit(value ? product(value->size(), 2) : 0, work_.textUnits);
        debit(sum(PREFIX_BYTES, product(value ? value->size() : 0, 3)), work_.bytes);

        if (measuring_) {
            const auto body = encoding::detail::utfStringBodySize(value, text_);

            if (body.status != encoding::Status::OK)
                throw body.status == encoding::Status::RESOURCE_LIMIT ? Error::RESOURCE_LIMIT
                                                                      : Error::INVALID_CONFIGURATION;

            const auto prefix = encoding::detail::compactLongSize(value ? static_cast<std::int64_t>(body.written) : -1);
            cursor_ = sum(cursor_, sum(prefix, body.written));

            return;
        }

        const auto result = encoding::writeUtfString(value, output_.subspan(cursor_), text_);

        if (result.status != encoding::Status::OK) {
            throw result.status == encoding::Status::RESOURCE_LIMIT ||
                    result.status == encoding::Status::INSUFFICIENT_OUTPUT
                ? Error::RESOURCE_LIMIT
                : Error::INVALID_CONFIGURATION;
        }

        cursor_ += result.written;
    }

    /** Encode complete nullable property pairs.
     * @param properties Borrowed bounded list.
     */
    void properties(std::span<const LivePropertyView> properties) {
        if (properties.size() > MAX_WIRE_COUNT) {
            throw Error::RESOURCE_LIMIT;
        }

        integer(static_cast<std::int32_t>(properties.size()));

        for (const auto &entry : properties) {
            debit(1, work_.visits);
            text(entry.key);
            text(entry.value);
        }
    }

    /** Encode one directional list.
     * @param messages Borrowed bounded declarations.
     */
    void messages(std::span<const LiveMessageView> messages) {
        if (messages.size() > MAX_WIRE_COUNT) {
            throw Error::RESOURCE_LIMIT;
        }

        integer(static_cast<std::int32_t>(messages.size()));

        for (const auto &message : messages) {
            debit(1, work_.visits);
            integer(message.id);
            text(message.name);
            properties(message.properties);
        }
    }

    std::size_t bodyBytes() const noexcept {
        return cursor_ - prefixSpace_;
    }

    /** Admit body size and compact prefix staging in place.
     * @param maximumBody Finite body-byte bound, including type.
     * @param maximumOutput Finite initialized envelope-byte bound.
     * @return Complete initialized size; requested capacity remains fully charged.
     */
    std::size_t finish(std::size_t maximumBody, std::size_t maximumOutput) {
        const auto body = cursor_ - prefixSpace_;

        if (body > maximumBody || body > static_cast<std::size_t>(std::numeric_limits<std::int64_t>::max())) {
            throw Error::RESOURCE_LIMIT;
        }

        std::array<std::byte, PREFIX_BYTES> prefix{};
        const auto size = encoding::writeCompactLong(static_cast<std::int64_t>(body), prefix).written;
        const auto total = sum(body, size);

        if (total > maximumOutput) {
            throw Error::RESOURCE_LIMIT;
        }

        debit(total, work_.bytes);

        if (measuring_)
            return total;

        if (size != prefixSpace_)
            std::memmove(output_.data() + size, output_.data() + prefixSpace_, body);

        std::copy_n(prefix.begin(), size, output_.begin());

        return total;
    }
};

/** Decode selected heartbeat fields with shared compact primitives and no timing effects.
 * @param payload Complete type0 body, excluding type.
 * @param work Mutable turn credits.
 * @return Exact field presence and raw bits, without reading a clock.
 */
LiveHeartbeat heartbeat(std::span<const std::byte> payload, LiveWork &work) {
    debit(payload.size(), work.bytes);
    LiveHeartbeat result;

    if (payload.empty()) {
        result.hasPayload = false;

        return result;
    }

    const auto content = encoding::readCompactInt(payload);

    if (content.status != encoding::Status::OK) {
        throw Error::MALFORMED;
    }

    const auto bits = static_cast<std::uint32_t>(content.value);

    if ((bits & ~HEARTBEAT_MASK) != 0) {
        throw Error::UNSUPPORTED;
    }

    std::size_t cursor = content.consumed;
    /** Read and commit one exact selected field primitive.
     * @param wide Whether this field retains compact-long width.
     * @return Exact signed value; malformed input throws before event publication.
     */
    const auto number = [&](bool wide) -> std::int64_t {
        if (wide) {
            const auto value = encoding::readCompactLong(payload.subspan(cursor));
            cursor += value.consumed;

            if (value.status != encoding::Status::OK) {
                throw Error::MALFORMED;
            }

            return value.value;
        }

        const auto value = encoding::readCompactInt(payload.subspan(cursor));
        cursor += value.consumed;

        if (value.status != encoding::Status::OK) {
            throw Error::MALFORMED;
        }

        return value.value;
    };

    if ((bits & TIME_BIT) != 0) {
        result.timeMillis = number(true);
    }

    if ((bits & MARK_BIT) != 0) {
        result.timeMark = static_cast<std::int32_t>(number(false));
    }

    if ((bits & DELTA_BIT) != 0) {
        result.deltaMark = static_cast<std::int32_t>(number(false));
    }

    if ((bits & LAG_BIT) != 0) {
        result.lagMark = static_cast<std::int32_t>(number(false));
    }

    if (cursor != payload.size()) {
        throw Error::MALFORMED;
    }

    return result;
}
} // namespace

struct LiveSession::Impl {
    /** Fixed INPUT and embedded composer OUTPUT cover the actual enclosing object until deallocation. */
    static void operator delete(Impl *owner, std::destroying_delete_t) noexcept {
        auto input = std::move(owner->baseReservation);
        auto output = std::move(owner->writerObject);
        std::destroy_at(owner);
        ::operator delete(owner);
    }

    LiveStorageLease lease;                              ///< Destroyed last, after actual owners and backing.
    core::detail::RecordByteReservation baseReservation; ///< Fixed backing follows its actual operational owner.
    LiveLimits limits;                                   ///< Immutable finite bounds and profile choices.
    const std::shared_ptr<const ReceiveCatalog> catalog; ///< One immutable identity for this entire native session.
    core::detail::RecordByteReservation writerObject;
    core::detail::RecordByteReservation writerSchema;
    core::detail::RecordByteReservation writerLayout;
    std::optional<detail::SourceFrameStorage> frameStorage;
    std::optional<detail::SourceFrameResult> waitingFrame;
    bool retryFrame = false;
    std::size_t decodedBytes = 0;
    std::size_t outgoingBody = 0;
    SubscriptionWriter composer;                ///< Fresh outgoing layouts and exact composer output credits.
    std::unique_ptr<FrameReader> framer;        ///< Independent fixed framing state.
    LiveSnapshot peer;                          ///< Current complete immutable protocol/binding generation.
    LiveStatus status = LiveStatus::NEED_INPUT; ///< Input lifecycle.
    LiveDiagnostic diagnostic;                  ///< First terminal static/numeric evidence.
    LiveInputStatistics statistics;             ///< Serialized framing/commit totals, independent of event retention.
    LiveAuthentication authentication = LiveAuthentication::UNCHALLENGED; ///< Protocol-derived auth state.
    bool historySnapshot = false;                                         ///< Cached exact negotiated hs intersection.
    std::optional<IncomingSubscriptionLimits> subscriptions; ///< Enabled only for an explicit server session.

    /** Commit noexcept ownership transfers after all prior allocations succeed.
     * @param storage Ledger retained by the first member.
     * @param bounds Immutable limits.
     * @param local Validated local schema.
     * @param binding Preallocated pure catalog, populated only after every allocation succeeds.
     * @param writer Fresh matching composer.
     * @param frame Fully allocated independent framer.
     * @param snapshot Complete initial peer generation.
     */
    Impl(Storage &storage, LiveLimits bounds, core::LocalSchema *local, std::shared_ptr<ReceiveCatalog> binding,
         SubscriptionWriter &&writer, std::unique_ptr<FrameReader> frame, LiveSnapshot snapshot,
         detail::SourceSession *source, std::optional<detail::SourceFrameStorage> sourceFraming,
         std::size_t fixedOutput) noexcept
        : lease(&storage), baseReservation(storage.transferRemainingBase()), limits(bounds), catalog(binding),
          frameStorage(std::move(sourceFraming)), decodedBytes(source ? source->decodedFrameBytes : 0),
          outgoingBody(source ? source->outputFrameBytes : limits.frame.maximumBodyBytes),
          composer(source ? source->writer.takeComposer(source->outputFrameBytes, fixedOutput) : std::move(writer)),
          framer(std::move(frame)), peer(std::move(snapshot)) {
        if (source) {
            binding->sharedSchema = std::move(source->writer.origin);
            writerSchema = std::move(source->writer.schemaBacking);
            writerLayout = std::move(source->writer.layoutBacking);
        } else {
            binding->schema.emplace(std::move(*local));
        }
    }

    /** Borrow the immutable pure catalog for serialized binding and outgoing composition.
     * @return Local schema retained independently by every receive batch using it.
     */
    const core::LocalSchema &schema() const noexcept {
        return catalog->local();
    }

    /** Record the first terminal input failure without retaining peer text.
     * @param error Static typed category.
     */
    void fail(Error error) noexcept {
        if (status != LiveStatus::FAILED) {
            diagnostic.error = error;
            diagnostic.accepted = framer->totalAccepted();
            retryFrame = false;
            status = LiveStatus::FAILED;
        }
    }

    /** Refuse failed or closed state before examining caller-owned inputs. */
    void requireOpen() const {
        if (status == LiveStatus::FAILED || status == LiveStatus::CLOSED) {
            throw Error::INVALID_STATE;
        }
    }

    IncomingSubscriptionBatch receiveSubscription(const Frame &frame, LiveWork &work) {
        diagnostic.frameStart = frame.startOffset;
        diagnostic.stage = "subscription";
        diagnostic.consumed = 0;
        diagnostic.detail = 0;
        const auto &protocol = peer.state_->protocol;

        if (!protocol.received || !capability(protocol.send, *frame.type, work))
            throw Error::NOT_READY;

        if (authentication == LiveAuthentication::REQUIRED ||
            authentication == LiveAuthentication::AUTHORIZATION_EMITTED)
            throw Error::AUTHENTICATION_REQUIRED;

        const auto &plans = peer.state_->context.plans;

        if (plans.size() > subscriptions->senderRecords)
            throw Error::RESOURCE_LIMIT;

        const auto mappingBytes = product(plans.size(), sizeof(IncomingSubscriptionRecord));
        debit(mappingBytes, work.bytes);
        TemporaryReservation reservation(*lease.get(), mappingBytes);
        std::vector<IncomingSubscriptionRecord> mapping;
        mapping.reserve(plans.size());

        debit(plans.size(), work.visits);

        for (const auto &plan : plans)
            mapping.push_back({plan.binding.senderId, plan.binding.localRecordId});

        std::ranges::sort(mapping, [&](const auto &left, const auto &right) {
            debit(1, work.visits);

            return left.senderId < right.senderId;
        });
        IncomingSubscriptionWork input{work.operations, work.bytes, work.visits, work.textUnits};
        auto result = decodeIncomingSubscription(frame, schema(), mapping, *subscriptions, input);
        work = {input.frames, input.visits, input.textUnits, input.inputBytes};

        if (result)
            return std::move(*result);

        diagnostic.detail = static_cast<std::size_t>(result.error());

        switch (result.error()) {
        case IncomingSubscriptionError::ALLOCATION_FAILURE:
            throw Error::ALLOCATION_FAILURE;
        case IncomingSubscriptionError::WORK_LIMIT:
            throw Error::WORK_LIMIT;
        case IncomingSubscriptionError::RESOURCE_LIMIT:
            throw Error::RESOURCE_LIMIT;
        default:
            throw Error::MALFORMED;
        }
    }

    /** Construct a full candidate without publishing it.
     * @param work Mutable turn credits.
     * @return Independently owned cloned candidate, before final bindings/views.
     */
    std::unique_ptr<LiveSnapshot::State> candidate(LiveWork &work, std::size_t growth) {
        const auto generation = peer.state_->generation;

        if (generation == std::numeric_limits<std::uint64_t>::max()) {
            throw Error::IDENTITY_EXHAUSTED;
        }

        auto next = makeOwner<LiveSnapshot::State>(*lease.get(), frameStorage ? 0 : limits.snapshotBytes,
                                                   schema().profile(), generation + 1, growth);
        next->cloneFrom(*peer.state_, work);

        return next;
    }

    /** Admit one whole envelope before making any records or candidate state visible.
     * @param frame Complete owning frame, borrowed during dispatch.
     * @param work Mutable turn credits.
     * @return Complete immutable event; a failed frame exposes no decoder prefix.
     */
    LiveEvent dispatch(const Frame &frame, LiveWork &work) {
        const bool metadata = frame.type == DESCRIBE_PROTOCOL || frame.type == DESCRIBE_RECORDS;
        const bool data = frame.type == TICKER_DATA || frame.type == STREAM_DATA || frame.type == HISTORY_DATA;

        struct ControlAttempt {
            Storage *storage = nullptr;

            ~ControlAttempt() {
                if (storage)
                    storage->endControl();
            }
        } control;

        auto frameCapacity = decodedBytes;
        std::size_t snapshotGrowth = 0;

        if (frameStorage) {
            const auto slots = metadata ? 2u : 1u;

            // The committed peer snapshot holds one slot throughout a candidate attempt.
            if (limits.owners <= slots)
                throw LiveStorageLimit{};

            if (lease.get()->availableOwners() < slots)
                throw LiveStorageLimit{true};

            const auto available = frameStorage->decodedCapacity(waitingFrame->payload.size());
            frameCapacity = std::min(decodedBytes, available);

            if (!data) {
                const auto retained = sizeof(LiveEvent::State) + (metadata ? sizeof(LiveSnapshot::State) : 0);

                if (retained > frameCapacity)
                    throw LiveStorageLimit{};

                snapshotGrowth = frameCapacity - retained;
                control.storage = lease.get();
                control.storage->beginControl(available);
            }
        }

        diagnostic.frameStart = frame.startOffset;
        diagnostic.consumed = 0;
        diagnostic.detail = 0;
        diagnostic.stage = "message";
        auto kind = LiveEventKind::EMPTY_HEARTBEAT;
        std::optional<LiveHeartbeat> beat;
        std::unique_ptr<LiveSnapshot::State> next;

        if (frame.kind == FrameKind::EMPTY_HEARTBEAT) {
            kind = LiveEventKind::EMPTY_HEARTBEAT;
        } else if (frame.type == HEARTBEAT) {
            diagnostic.stage = "heartbeat";
            beat = heartbeat(frame.payload, work);
            kind = LiveEventKind::HEARTBEAT;
        } else if (frame.type == DESCRIBE_PROTOCOL) {
            LiveArena scratch(*lease.get(), frameStorage ? 0 : limits.scratchBytes,
                              frameStorage ? lease.get()->physical().state()->capacity : 0);
            auto incoming =
                ProtocolParser(frame.payload, limits.protocol, work, *scratch.resource(), diagnostic).parse();
            next = candidate(work, snapshotGrowth);
            mergeProperties(next->protocol.properties, incoming.properties, *next->arena.resource(), work);
            mergeMessages(next->protocol.send, incoming.send, *next->arena.resource(), work);
            mergeMessages(next->protocol.receive, incoming.receive, *next->arena.resource(), work);
            next->protocol.received = true;
            next->complete(schema(), limits.context, limits.fieldTime, limits.protocol, work,
                           subscriptions.has_value());
            kind = LiveEventKind::PROTOCOL;
        } else if (frame.type == DESCRIBE_RECORDS) {
            diagnostic.stage = "descriptions";
            LiveArena scratch(*lease.get(), frameStorage ? 0 : limits.scratchBytes,
                              frameStorage ? lease.get()->physical().state()->capacity : 0);
            chargeDescriptions(limits.descriptions, frame.payload.size(), work);
            auto incoming = detail::parsePmrDescriptions(frame.payload, limits.descriptions, *scratch.resource());
            diagnostic.consumed = incoming.consumed;
            diagnostic.detail = static_cast<std::size_t>(incoming.stage);

            if (incoming.status != DescriptionStatus::OK) {
                throw descriptionError(incoming.status);
            }

            next = candidate(work, snapshotGrowth);
            next->mergeDescriptions(incoming.descriptions, work);
            next->complete(schema(), limits.context, limits.fieldTime, limits.protocol, work,
                           subscriptions.has_value());
            kind = LiveEventKind::DESCRIPTIONS;
        } else if (frame.type == TICKER_DATA || frame.type == STREAM_DATA || frame.type == HISTORY_DATA) {
            if (subscriptions)
                throw Error::UNSUPPORTED;

            debit(peer.state_->protocol.send.size(), work.visits);

            if (!peer.state_->protocol.received || !capability(peer.state_->protocol.send, *frame.type, work)) {
                throw Error::NOT_READY;
            }

            if (authentication == LiveAuthentication::REQUIRED ||
                authentication == LiveAuthentication::AUTHORIZATION_EMITTED) {
                throw Error::AUTHENTICATION_REQUIRED;
            }

            kind = LiveEventKind::DATA;
        } else {
            throw Error::UNSUPPORTED;
        }

        LiveSnapshot selected = next ? LiveSnapshot(next.release()) : peer;
        const bool fundedData = kind == LiveEventKind::DATA && decodedBytes != 0;

        if (fundedData && frameCapacity <= sizeof(LiveEvent::State))
            throw LiveStorageLimit{};

        const auto dataArena = fundedData ? frameCapacity - sizeof(LiveEvent::State) : limits.dataEventBytes;
        const bool variableArena = kind == LiveEventKind::DATA && dataArena != 0;
        constexpr std::size_t DATA_INITIAL_BLOCK_BYTES = 4096;
        const auto bytes =
            variableArena ? std::min(dataArena, DATA_INITIAL_BLOCK_BYTES) : (frameStorage ? 0 : limits.eventBytes);
        const auto growth = variableArena ? dataArena - bytes : 0;
        // The validated profile determines legacy output before parsing, without another decode.
        const bool detached =
            kind == LiveEventKind::DATA && selected.state_->context.profile() != core::LocalProfile::COMPACT_INT_V1;
        std::optional<OwnerAdmission> admission;
        std::shared_ptr<ReceiveRecordBatch> received;

        if (fundedData) {
            const auto control = detached ? *core::detail::qualifiedRecordControlBytes<ReceiveRecordBatch>() : 0;

            if (control > dataArena)
                throw LiveStorageLimit{};

            const auto fixed =
                sizeof(LiveEvent::State) + control + std::min(dataArena - control, DATA_INITIAL_BLOCK_BYTES);

            if (fixed > lease.get()->physical().state()->capacity - lease.get()->resident())
                throw LiveStorageLimit{true};
        }

        if (detached) {
            admission.emplace(*lease.get(), sizeof(LiveEvent::State));
            const auto &physical = lease.get()->physical();
            // A funded endpoint shares its counter across sessions. The detached batch retains its session's catalog.
            const void *origin = frameStorage ? static_cast<const void *>(catalog.get()) : physical.state().get();
            const core::detail::RecordSourceGeneration source{
                static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(origin)), selected.state_->generation};
            std::shared_ptr<const ReceiveCatalog> binding = catalog;
            const auto control =
                frameStorage ? *core::detail::qualifiedRecordControlBytes<ReceiveRecordBatch>()
                             : core::detail::recordControlBytes<ReceiveRecordBatch>(physical, binding, source, 0, 0, 0);
            const auto maximum = variableArena ? dataArena : limits.eventBytes;

            if (control > maximum)
                throw LiveStorageLimit{};

            const auto initial =
                variableArena ? std::min(maximum - control, DATA_INITIAL_BLOCK_BYTES) : maximum - control;

            try {
                received = std::allocate_shared<ReceiveRecordBatch>(
                    core::detail::RecordBlockAllocator<ReceiveRecordBatch>{physical.state()}, physical,
                    std::move(binding), source, control, initial, maximum - control - initial);
            } catch (core::detail::RecordBlockError error) {
                throw LiveStorageLimit{error == core::detail::RecordBlockError::WOULD_BLOCK};
            }
        }

        auto event = detached
                         ? makeAdmittedOwner<LiveEvent::State>(*admission, 0, selected, kind, 0, std::move(received))
                         : makeOwner<LiveEvent::State>(*lease.get(), bytes, selected, kind, growth);
        event->messageType = frame.type;
        event->heartbeat = beat;

        if (kind == LiveEventKind::DATA) {
            diagnostic.stage = "data";
            auto dataLimits = limits.data;

            if (fundedData) {
                std::size_t wireFields = 0, localFields = 0;
                debit(sum(selected.state_->context.plans.size(), schema().records().size()), work.visits);

                for (const auto &plan : selected.state_->context.plans)
                    wireFields = std::max(wireFields, plan.binding.fields.size());

                for (const auto &record : schema().records())
                    localFields = std::max(localFields, record.fields.size());

                dataLimits = detail::sourceDataLimits(limits.data, frame.payload.size(), wireFields, localFields);
            }

            chargeData(dataLimits, selected.state_->descriptions.size(), frame.payload.size(), work, variableArena);
            auto &decoded = event->received ? event->received->decoded : event->decoded;
            auto *resource = event->received ? event->received->arena.resource() : event->arena.resource();
            decoded = detail::decodePmrStreamData(frame.payload, selected.state_->context, dataLimits, limits.events,
                                                  *resource, variableArena);
            diagnostic.consumed = decoded.consumed;
            diagnostic.detail = static_cast<std::size_t>(decoded.stage);

            if (decoded.status != StreamDataStatus::OK) {
                throw dataError(decoded.status);
            }

            event->complete(work);
            statistics.dataRecords.add(decoded.processedRecords);
        }

        auto nextAuthentication = authentication;
        auto nextHistorySnapshot = historySnapshot;

        if (kind == LiveEventKind::PROTOCOL) {
            debit(product(selected.state_->protocol.properties.size(), 2), work.visits);
            const auto *auth = property(selected.state_->protocol.properties, u"authentication", work);

            if (auth && *auth) {
                nextAuthentication = (**auth).empty() ? LiveAuthentication::ACKNOWLEDGED : LiveAuthentication::REQUIRED;
            }

            const auto *options = property(selected.state_->protocol.properties, u"opt", work);
            debit(options && *options ? (**options).size() : 0, work.textUnits);
            nextHistorySnapshot = limits.historySnapshot && hasHistorySnapshot(options);
        }

        // Only type1 processes protocol authentication. A type2 binding change cannot acknowledge credentials.
        if (kind == LiveEventKind::PROTOCOL || kind == LiveEventKind::DESCRIPTIONS) {
            if (frameStorage) {
                control.storage->endControl();
                frameStorage->replaceSnapshotBacking(peer.state_->arena.capacityBytes(),
                                                     selected.state_->arena.capacityBytes());
            }

            peer = selected;
            authentication = nextAuthentication;
            historySnapshot = nextHistorySnapshot;
        }

        return LiveEvent(std::move(event));
    }

    /** Reserve bounded control backing before any variable output allocation.
     * @return Output metadata plus uninitialized fixed backing and zero cursor.
     */
    template <class Emit>
    std::unique_ptr<LivePendingOutput::State> controlOutput(std::int32_t type, LiveWork &work, Emit emit) {
        auto prefixSpace = PREFIX_BYTES;
        auto capacity = limits.outputBytes;

        if (lease.get()->independentOutput()) {
            ControlWriter measure({}, work, limits.protocol.text, type, 0, true);
            emit(measure);
            capacity = measure.finish(outgoingBody, limits.outputBytes);
            prefixSpace = capacity - measure.bodyBytes();
        } else {
            capacity = sum(capacity, PREFIX_BYTES);
        }

        auto *quota = lease.get()->independentOutput() ? detail::SourceWriter::outputQuota(composer) : nullptr;
        OwnerAdmission admission(*lease.get(), sizeof(LivePendingOutput::State), true, quota);

        if (quota)
            admission.reserveControlEnvelope(*quota, capacity);

        auto output = makeAdmittedOwner<LivePendingOutput::State>(admission, quota ? capacity : 0);

        if (!quota) {
            if (!lease.get()->reserve(capacity))
                throw LiveStorageLimit{};

            output->capacity = capacity;
        }

        output->backing.reset(new std::byte[capacity]);
        ControlWriter writer({output->backing.get(), capacity}, work, limits.protocol.text, type, prefixSpace);
        emit(writer);
        output->size = writer.finish(outgoingBody, limits.outputBytes);

        return output;
    }

    /** Compose through the writer after global maximum-operation backing reservation.
     * @tparam Compose Synchronous operation borrowing this call's exact inputs.
     * @param compose Operation invoked with the writer's mutable turn credits.
     * @param subscriptionRecords Exact outgoing ADD/REMOVE occurrence count, zero for other frames.
     * @param work Mutable turn credits synchronized on every writer outcome.
     * @return Whole globally counted immutable output.
     */
    template <typename Compose>
    LivePendingOutput writerOutput(Compose compose, std::size_t subscriptionRecords, LiveWork &work) {
        auto *quota = lease.get()->independentOutput() ? detail::SourceWriter::outputQuota(composer) : nullptr;
        OwnerAdmission admission(*lease.get(), sizeof(LivePendingOutput::State), true, quota);
        std::unique_ptr<LivePendingOutput::State> output;
        const auto maximum = quota ? 0 : composer.maximumOutputBytes();

        if (!quota) {
            output = makeAdmittedOwner<LivePendingOutput::State>(admission);

            if (!lease.get()->reserve(maximum))
                throw LiveStorageLimit{};

            output->capacity = maximum;
        }

        SubscriptionWriterWork credits{work.operations, work.visits, work.textUnits, work.bytes};
        auto result = quota ? quota->withPending(admission.pendingObject(),
                                                 [&] {
                                                     return compose(credits);
                                                 })
                            : compose(credits);
        work.operations = credits.operations;
        work.visits = credits.visits;
        work.textUnits = credits.textUnits;
        work.bytes = credits.outputBytes;

        if (!result) {
            throw writerError(result.error());
        }

        const auto actual = result->bytes().size();

        if (quota) {
            output = makeAdmittedOwner<LivePendingOutput::State>(admission);
        } else {
            if (actual > maximum)
                throw Error::RESOURCE_LIMIT;

            lease.get()->relinquish(maximum - actual, true);
            output->capacity = actual;
        }

        output->size = actual;
        output->subscription.emplace(std::move(*result));
        output->subscriptionRecords = subscriptionRecords;

        return LivePendingOutput(std::move(output));
    }
};

LiveIdentity::LiveIdentity(void *epoch, std::uint64_t generation) noexcept : epoch_(epoch), generation_(generation) {
    if (epoch_) {
        static_cast<Storage *>(epoch_)->retain();
    }
}

LiveIdentity::LiveIdentity(const LiveIdentity &other) noexcept : LiveIdentity(other.epoch_, other.generation_) {
}

LiveIdentity::LiveIdentity(LiveIdentity &&other) noexcept
    : epoch_(std::exchange(other.epoch_, nullptr)), generation_(std::exchange(other.generation_, 0)) {
}

LiveIdentity &LiveIdentity::operator=(const LiveIdentity &other) noexcept {
    if (this != &other) {
        LiveIdentity next(other);
        std::swap(epoch_, next.epoch_);
        std::swap(generation_, next.generation_);
    }

    return *this;
}

LiveIdentity &LiveIdentity::operator=(LiveIdentity &&other) noexcept {
    if (this != &other) {
        LiveIdentity next(std::move(other));
        std::swap(epoch_, next.epoch_);
        std::swap(generation_, next.generation_);
    }

    return *this;
}

LiveIdentity::~LiveIdentity() {
    if (epoch_) {
        static_cast<Storage *>(epoch_)->release();
    }
}

bool LiveIdentity::matches(const LiveIdentity &other) const noexcept {
    return epoch_ && epoch_ == other.epoch_ && generation_ == other.generation_;
}

bool LiveIdentity::sameEpoch(const LiveIdentity &other) const noexcept {
    return epoch_ && epoch_ == other.epoch_;
}

std::uint64_t LiveIdentity::generation() const noexcept {
    return generation_;
}

std::size_t LiveIdentity::releaseBytes() const noexcept {
    return epoch_ ? sizeof(Storage) : 0;
}

LiveSnapshot::LiveSnapshot(State *state) noexcept : state_(state) {
}

LiveSnapshot::LiveSnapshot(const LiveSnapshot &other) noexcept : state_(other.state_) {
    if (state_) {
        ++state_->references;
    }
}

LiveSnapshot::LiveSnapshot(LiveSnapshot &&other) noexcept : state_(std::exchange(other.state_, nullptr)) {
}

LiveSnapshot &LiveSnapshot::operator=(const LiveSnapshot &other) noexcept {
    if (this != &other) {
        LiveSnapshot next(other);
        std::swap(state_, next.state_);
    }

    return *this;
}

LiveSnapshot &LiveSnapshot::operator=(LiveSnapshot &&other) noexcept {
    if (this != &other) {
        LiveSnapshot next(std::move(other));
        std::swap(state_, next.state_);
    }

    return *this;
}

LiveSnapshot::~LiveSnapshot() {
    if (state_ && --state_->references == 0) {
        delete state_;
    }
}

LiveProtocolView LiveSnapshot::protocol() const noexcept {
    return state_ ? LiveProtocolView{state_->propertyViews, state_->sendViews, state_->receiveViews}
                  : LiveProtocolView{};
}

std::span<const LiveRecordDescriptionView> LiveSnapshot::descriptions() const noexcept {
    return state_ ? std::span<const LiveRecordDescriptionView>(state_->descriptionViews)
                  : std::span<const LiveRecordDescriptionView>{};
}

LiveIdentity LiveSnapshot::identity() const noexcept {
    return state_ ? LiveIdentity(state_->ledger.lease.get(), state_->generation) : LiveIdentity{};
}

LiveEvent::LiveEvent(std::unique_ptr<State> state) noexcept : state_(std::move(state)) {
}

LiveEvent::LiveEvent(LiveEvent &&other) noexcept = default;
LiveEvent &LiveEvent::operator=(LiveEvent &&other) noexcept = default;
LiveEvent::~LiveEvent() = default;

LiveEventKind LiveEvent::kind() const noexcept {
    return state_ ? state_->kind : LiveEventKind::EMPTY_HEARTBEAT;
}

std::optional<std::int32_t> LiveEvent::messageType() const noexcept {
    return state_ ? state_->messageType : std::nullopt;
}

std::span<const LiveRecordView> LiveEvent::records() const noexcept {
    if (!state_)
        return {};

    if (const auto *schema = state_->boundSchema()) {
        for (auto &row : state_->records) {
            if (!row.context.valid())
                row.context = schema->recordContext(row.localId);
        }

        state_->boundContexts = false;
    }

    return state_->records;
}

std::optional<LiveHeartbeat> LiveEvent::heartbeat() const noexcept {
    return state_ ? state_->heartbeat : std::nullopt;
}

LiveSnapshot LiveEvent::snapshot() const noexcept {
    return state_ ? state_->snapshot : LiveSnapshot{};
}

std::size_t LiveEvent::residentBytes() const noexcept {
    // Both reservations coexist in one finite ledger, so their sum is representable.
    return state_
               ? sizeof(State) + state_->arena.capacityBytes() + state_->retainedAliasBytes +
                     (state_->sharedReservation ? state_->sharedReservation->bytes : 0) +
                     (state_->received ? state_->received->arena.capacityBytes() + state_->received->controlBytes : 0)
               : 0;
}

bool detail::SharedRecordAccess::hasSharedRecords(const LiveEvent &event) noexcept {
    return event.state_ && !event.state_->sharedRows.empty();
}

detail::EventRecordRows detail::SharedRecordAccess::rows(const LiveEvent &event) noexcept {
    return event.state_ ? EventRecordRows{event.state_->records, event.state_->boundSchema()} : EventRecordRows{};
}

const LiveRecordView &detail::SharedRecordAccess::publicRow(const LiveEvent &event,
                                                            const LiveRecordView &row) noexcept {
    const auto *schema = event.state_->boundSchema();

    if (!schema || row.context.valid())
        return row;

    auto &slot = event.state_->records[static_cast<std::size_t>(&row - event.state_->records.data())];
    slot.context = schema->recordContext(row.localId);

    return slot;
}

std::span<const std::shared_ptr<const core::detail::SharedRecordPayload>>
detail::SharedRecordAccess::payloads(const LiveEvent &event, std::span<const LiveRecordView> records) noexcept {
    if (!event.state_ || event.state_->sharedRows.empty() || records.empty())
        return {};

    const auto index = static_cast<std::size_t>(records.data() - event.state_->records.data());

    return std::span(event.state_->sharedRows).subspan(index, records.size());
}

std::shared_ptr<const core::detail::SharedRecordPayload>
detail::SharedRecordAccess::retain(const LiveEvent &event, const LiveRecordView &record) noexcept {
    if (!event.state_ || event.state_->sharedRows.empty())
        return {};

    // The collector passes only an item from this exact event's immutable record array.
    const auto index = static_cast<std::size_t>(&record - event.state_->records.data());

    return event.state_->sharedRows[index];
}

std::size_t LiveEvent::releaseBytes() const noexcept {
    return state_ ? state_->ledger.lease.get()->resident() : 0;
}

namespace {
class RetainedBackingWalk {
    using Edge = detail::RetainedBacking;
    using Kind = Edge::Kind;
    using Batch = core::detail::SharedRecordPayload::Batch;
    void *context_;
    void (*visit_)(void *, const Edge &);

    public:
    RetainedBackingWalk(void *context, void (*visit)(void *, const Edge &)) noexcept
        : context_(context), visit_(visit) {
    }

    void edge(Kind kind, const void *identity, std::size_t bytes) const {
        if (identity && bytes)
            visit_(context_, {kind, identity, bytes});
    }

    void counter(const core::detail::RecordByteState *identity) const {
        if (!identity)
            return;

        // Each legacy live epoch prices this allocator before creating its first event or retained row.
        constexpr auto known = core::detail::qualifiedRecordControlBytes<core::detail::RecordByteState>();

        if constexpr (known.has_value())
            edge(Kind::FIXED_SOURCE, identity, *known);
        else
            edge(Kind::FIXED_SOURCE, identity, core::detail::RecordByteBudget::metadataAllocationBytes());
    }

    void ledger(const Storage &storage) const {
        edge(Kind::FIXED_SOURCE, &storage, storage.retainedStorageBytes());
        counter(storage.physical().state().get());
        counter(storage.outputIdentity());
    }

    /** Every legacy schema's capacity includes its shared provenance allocation. */
    void ownedSchema(const void *owner, std::size_t capacity, const core::LocalSchema &schema) const {
        using Factory = core::detail::FundedSchemaFactory;
        const auto identityBytes = Factory::identityBytes(schema);
        assert(capacity >= identityBytes);
        edge(Kind::CATALOG, owner, capacity - identityBytes);
        edge(Kind::FIXED_SOURCE, Factory::identityKey(schema), identityBytes);
    }

    void provenance(const core::RecordContext &context) const {
        using Factory = core::detail::FundedSchemaFactory;
        edge(Kind::FIXED_SOURCE, Factory::identityKey(context), Factory::identityBytes(context));
    }

    void binding(const core::detail::RecordBlockBinding &owner) const {
        ownedSchema(&owner, owner.retainedCapacityBytes(), owner.schema);
        counter(owner.schemaReservation.stateIdentity());
    }

    void origin(const core::detail::FundedSchemaOrigin &source, const core::detail::RecordByteState *input) const {
        edge(Kind::FIXED_SOURCE, source.wrapperKey, source.wrapperBytes);
        edge(Kind::FIXED_SOURCE, source.schema.get(), source.registryBytes);
        edge(Kind::FIXED_SOURCE, source.identityKey, source.identityBytes);
        counter(input);
    }

    void receive(const ReceiveRecordBatch &owner) const {
        edge(Kind::BATCH, static_cast<const Batch *>(&owner), owner.controlBytes + owner.arena.capacityBytes());
        const auto &catalog = *owner.catalog;

        if (catalog.schema)
            ownedSchema(&catalog, catalog.capacityBytes, *catalog.schema);
        else
            edge(Kind::CATALOG, &catalog, catalog.capacityBytes);

        origin(catalog.sharedSchema, catalog.reservation.stateIdentity());
    }

    void row(const core::detail::SharedRecordPayload &payload) const {
        const auto *batch = static_cast<const Batch *>(payload.batchIdentity());

        switch (batch->storageKind) {
        case Batch::StorageKind::RECEIVE_FRAME:
            receive(*static_cast<const ReceiveRecordBatch *>(batch));
            break;
        case Batch::StorageKind::BOUND_RECORD: {
            const auto &bound = *static_cast<const core::detail::BoundRecordBatch *>(batch);
            edge(Kind::BATCH, batch, bound.accounting.backingAllocationBytes + bound.accounting.controlAllocationBytes);
            binding(*bound.binding);
            counter(bound.backingReservation.stateIdentity());
            break;
        }
        case Batch::StorageKind::PACKED:
            edge(Kind::BATCH, batch, payload.residentBytes());
            break;
        }
    }
};
} // namespace

void detail::SharedRecordAccess::visitRetainedBacking(const LiveEvent &event, void *context,
                                                      void (*visit)(void *, const RetainedBacking &)) {
    if (!event.state_)
        return;

    using Kind = RetainedBacking::Kind;
    const RetainedBackingWalk walk(context, visit);
    const auto &state = *event.state_;
    walk.edge(Kind::EVENT, &state, sizeof(LiveEvent::State) + state.arena.capacityBytes());
    walk.ledger(*state.ledger.lease.get());

    if (const auto *snapshot = state.snapshot.state_) {
        walk.edge(Kind::FIXED_SOURCE, snapshot, sizeof(LiveSnapshot::State) + snapshot->arena.capacityBytes());

        if (snapshot->ledger.lease.get() != state.ledger.lease.get())
            walk.ledger(*snapshot->ledger.lease.get());

        if (snapshot->firstProvenancePlan < snapshot->context.plans.size())
            walk.provenance(snapshot->context.plans[snapshot->firstProvenancePlan].context);

        if (snapshot->fixedMetadata)
            walk.binding(*snapshot->fixedMetadata);

        if (snapshot->sourceOrigin.schema)
            walk.origin(snapshot->sourceOrigin, snapshot->ledger.lease.get()->physical().state().get());
    }

    if (state.received) {
        walk.receive(*state.received);

        return;
    }

    for (const auto &record : state.records)
        walk.provenance(record.context);

    for (const auto &row : state.sharedRows) {
        if (row)
            walk.row(*row);
    }
}

void detail::SharedRecordAccess::visitRetainedBacking(const core::detail::FundedSchemaOrigin &origin,
                                                      const core::detail::RecordByteState *input, void *context,
                                                      void (*visit)(void *, const RetainedBacking &)) {
    RetainedBackingWalk(context, visit).origin(origin, input);
}

void detail::SharedRecordAccess::visitRetainedBacking(const LiveIdentity &identity, void *context,
                                                      void (*visit)(void *, const RetainedBacking &)) {
    if (identity.epoch_)
        RetainedBackingWalk(context, visit).ledger(*static_cast<const Storage *>(identity.epoch_));
}

void detail::SharedRecordAccess::visitRetainedBacking(const core::detail::SharedRecordPayload &row, void *context,
                                                      void (*visit)(void *, const RetainedBacking &)) {
    RetainedBackingWalk(context, visit).row(row);
}

std::shared_ptr<core::detail::RecordByteState>
detail::SharedRecordAccess::physicalState(const LiveEvent &event) noexcept {
    return event.state_ ? event.state_->ledger.lease.get()->physical().state() : nullptr;
}

std::expected<detail::StripeEventAccounting, LiveError>
detail::StripeEventAccess::measure(const LiveEvent &source, std::span<const std::size_t> rows, StripeEventLimits limits,
                                   LiveWork &work) {
    try {
        debit(1, work.operations);

        if (!source.state_ || source.state_->kind != LiveEventKind::DATA) {
            throw Error::INVALID_CONFIGURATION;
        }

        StripeEventAccounting result;
        result.records = rows.size();
        std::size_t previous = 0;

        for (std::size_t selection = 0; selection < rows.size(); ++selection) {
            debit(1, work.visits);
            const auto index = rows[selection];

            if (index >= source.state_->records.size() || (selection && index <= previous)) {
                throw Error::INVALID_CONFIGURATION;
            }

            previous = index;
            const auto &record = source.state_->records[index];
            result.fields = sum(result.fields, record.typedValues.size());
            result.legacyValues = sum(result.legacyValues, record.values.size());
            debit(sum(record.values.size(), record.typedValues.size()), work.visits);
            const auto payload = SharedRecordAccess::retain(source, record);

            if (payload) {
                result.sharedRows = true;
                bool first = true;

                for (std::size_t prior = 0; prior < selection; ++prior) {
                    debit(1, work.visits);
                    const auto preceding = SharedRecordAccess::retain(source, source.state_->records[rows[prior]]);

                    if (preceding && preceding->batchIdentity() == payload->batchIdentity()) {
                        first = false;
                        break;
                    }
                }

                if (first) {
                    result.retainedPayloadBytes = sum(result.retainedPayloadBytes, payload->residentBytes());
                }
            } else {
                debit(record.symbol.size(), work.textUnits);
                result.copiedTextUnits = sum(result.copiedTextUnits, record.symbol.size());

                for (const auto &field : record.typedValues) {
                    if (field.units) {
                        debit(field.units->size(), work.textUnits);
                        result.copiedTextUnits = sum(result.copiedTextUnits, field.units->size());
                    }

                    if (field.bytes) {
                        result.copiedOpaqueBytes = sum(result.copiedOpaqueBytes, field.bytes->size());
                    }
                }
            }
        }

        result.copiedPayloadBytes =
            sum(product(result.copiedTextUnits, sizeof(char16_t)),
                sum(result.copiedOpaqueBytes, product(result.legacyValues, sizeof(std::int32_t))));
        auto descriptors =
            sum(product(result.records, sizeof(LiveRecordView)), product(result.fields, sizeof(LiveFieldValueView)));

        if (result.sharedRows) {
            descriptors = sum(
                descriptors, product(result.records, sizeof(std::shared_ptr<const core::detail::SharedRecordPayload>)));
        }

        constexpr auto padding = alignof(LiveRecordView) + alignof(LiveFieldValueView) +
                                 alignof(std::shared_ptr<const core::detail::SharedRecordPayload>) +
                                 alignof(std::int32_t) + alignof(char16_t) - 5;
        result.metadataBytes = sum(sizeof(LiveEvent::State), sum(descriptors, padding));

        if (result.metadataBytes > limits.metadataBytes || result.copiedPayloadBytes > limits.copiedPayloadBytes ||
            result.retainedPayloadBytes > limits.retainedPayloadBytes) {
            throw Error::RESOURCE_LIMIT;
        }

        debit(sum(result.metadataBytes, result.copiedPayloadBytes), work.bytes);

        return result;
    } catch (Error error) {
        return std::unexpected(error);
    }
}

std::expected<LiveEvent, LiveError> detail::StripeEventAccess::select(const LiveEvent &source,
                                                                      std::span<const std::size_t> rows,
                                                                      StripeEventLimits limits, LiveWork &work) {
    const auto measured = measure(source, rows, limits, work);

    if (!measured) {
        return std::unexpected(measured.error());
    }

    try {
        debit(sum(rows.size(), sum(measured->fields, measured->legacyValues)), work.visits);
        const auto bytes = sum(measured->metadataBytes - sizeof(LiveEvent::State), measured->copiedPayloadBytes);
        auto &storage = *source.state_->ledger.lease.get();
        auto result = makeOwner<LiveEvent::State>(storage, bytes, source.state_->snapshot, LiveEventKind::DATA);
        result->messageType = source.state_->messageType;
        result->heartbeat = source.state_->heartbeat;
        result->records.reserve(rows.size());
        result->fields.reserve(measured->fields);

        if (measured->sharedRows) {
            result->sharedRows.reserve(rows.size());

            if (source.state_->sharedReservation) {
                result->sharedReservation.emplace(storage, measured->retainedPayloadBytes);
            } else {
                // Receive backing already owns its physical reservation in this same epoch domain.
                result->retainedAliasBytes = measured->retainedPayloadBytes;
            }
        }

        auto *resource = result->arena.resource();
        auto *values = measured->legacyValues
                           ? static_cast<std::int32_t *>(resource->allocate(
                                 product(measured->legacyValues, sizeof(std::int32_t)), alignof(std::int32_t)))
                           : nullptr;

        auto *text = measured->copiedTextUnits
                         ? static_cast<char16_t *>(resource->allocate(
                               product(measured->copiedTextUnits, sizeof(char16_t)), alignof(char16_t)))
                         : nullptr;
        auto *opaque =
            measured->copiedOpaqueBytes
                ? static_cast<std::byte *>(resource->allocate(measured->copiedOpaqueBytes, alignof(std::byte)))
                : nullptr;
        const auto copyText = [&text](std::u16string_view input) {
            if (input.empty()) {
                return std::u16string_view(u"");
            }

            const std::u16string_view output(text, input.size());
            text = std::uninitialized_copy(input.begin(), input.end(), text);

            return output;
        };

        for (const auto index : rows) {
            const auto &record = source.state_->records[index];
            const auto payload = SharedRecordAccess::retain(source, record);
            const auto first = result->fields.size();

            for (const auto &field : record.typedValues) {
                auto copied = field;

                if (!payload && field.units) {
                    copied.units = copyText(*field.units);
                }

                if (!payload && field.bytes) {
                    copied.bytes = std::span<const std::byte>{};

                    if (!field.bytes->empty()) {
                        copied.bytes = std::span<const std::byte>(opaque, field.bytes->size());
                        opaque = std::uninitialized_copy(field.bytes->begin(), field.bytes->end(), opaque);
                    }
                }

                result->fields.push_back(copied);
            }

            auto copied = record;

            if (const auto *schema = source.state_->boundSchema(); schema && !copied.context.valid())
                copied.context = schema->recordContext(record.localId);

            copied.symbol = payload ? payload->symbol() : copyText(record.symbol);
            copied.values = {};
            copied.typedValues = std::span(result->fields).subspan(first, record.typedValues.size());

            if (!record.values.empty()) {
                copied.values = std::span<const std::int32_t>(values, record.values.size());
                values = std::uninitialized_copy(record.values.begin(), record.values.end(), values);
            }

            result->records.push_back(copied);

            if (measured->sharedRows) {
                result->sharedRows.push_back(payload);
            }
        }

        return LiveEvent(std::move(result));
    } catch (Error error) {
        return std::unexpected(error);
    } catch (const LiveStorageLimit &) {
        return std::unexpected(Error::RESOURCE_LIMIT);
    } catch (const std::bad_alloc &) {
        return std::unexpected(Error::ALLOCATION_FAILURE);
    } catch (const std::length_error &) {
        return std::unexpected(Error::RESOURCE_LIMIT);
    }
}

LivePendingOutput::LivePendingOutput(std::unique_ptr<State> state) noexcept : state_(std::move(state)) {
}

LivePendingOutput::LivePendingOutput(LivePendingOutput &&other) noexcept = default;
LivePendingOutput &LivePendingOutput::operator=(LivePendingOutput &&other) noexcept = default;
LivePendingOutput::~LivePendingOutput() = default;

std::span<const std::byte> LivePendingOutput::bytes() const noexcept {
    return state_ ? state_->bytes() : std::span<const std::byte>{};
}

std::uint64_t LivePendingOutput::subscriptionRecords() const noexcept {
    return state_ ? state_->subscriptionRecords : 0;
}

std::span<const std::byte> LivePendingOutput::pendingBytes() const noexcept {
    return state_ ? state_->bytes().subspan(state_->consumed) : std::span<const std::byte>{};
}

std::expected<void, LiveError> LivePendingOutput::consume(std::size_t count) noexcept {
    if (!state_ || count > state_->size - state_->consumed) {
        return std::unexpected(Error::INVALID_CONSUMPTION);
    }

    state_->consumed += count;

    return {};
}

LiveSession::LiveSession(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {
}

LiveSession::LiveSession(LiveSession &&other) noexcept = default;
LiveSession &LiveSession::operator=(LiveSession &&other) noexcept = default;
LiveSession::~LiveSession() = default;

LiveInputStatistics LiveSession::inputStatistics() const noexcept {
    return impl_ ? impl_->statistics : LiveInputStatistics{};
}

std::expected<LiveSession, LiveError> LiveSession::create(core::LocalSchema &&schema, SubscriptionWriter &&composer,
                                                          LiveLimits limits, LiveWork &work) {
    return createImpl(schema, &schema, composer, limits, work, nullptr);
}

std::expected<LiveSession, LiveError> detail::SourceSession::create(LiveLimits limits, LiveWork &work) {
    outputPressure = false;

    if (!writer.origin.schema || !writer.schemaBacking.belongsTo(domains.output()) ||
        !writer.layoutBacking.belongsTo(domains.output()) || !decodedFrameBytes || !outputFrameBytes)
        return std::unexpected(Error::INVALID_CONFIGURATION);

    limits.outputBytes = SourceWriter::envelopeLimit(outputFrameBytes);

    return LiveSession::createImpl(*writer.origin.schema, nullptr, writer.composer, limits, work, this);
}

detail::SourceOutputQuota *detail::SourceSession::outputQuota(LiveSession &session) noexcept {
    return session.impl_ ? SourceWriter::outputQuota(session.impl_->composer) : nullptr;
}

bool detail::SourceSession::retryInput(const LiveSession &session) noexcept {
    return session.impl_ && session.impl_->retryFrame;
}

std::size_t detail::SourceSession::fixedInputBytes(const LiveSession &session) noexcept {
    return session.impl_ && session.impl_->frameStorage ? session.impl_->frameStorage->fixedBytes() : 0;
}

std::expected<LiveSession, LiveError> LiveSession::createImpl(const core::LocalSchema &schema, core::LocalSchema *owned,
                                                              SubscriptionWriter &composer, LiveLimits limits,
                                                              LiveWork &work, detail::SourceSession *source) {
    try {
        debit(1, work.operations);
        debit(1, work.visits);

        if (!composer.matchesSchema(schema) || composer.retainedBytes() != 0) {
            return std::unexpected(Error::INVALID_CONFIGURATION);
        }

        if ((limits.credentials != LiveCredentialPolicy::CREDENTIAL_FREE_PLAIN &&
             limits.credentials != LiveCredentialPolicy::VERIFIED_TLS_BASIC) ||
            (limits.fieldTime != FieldTimePolicy::DISABLED && limits.fieldTime != FieldTimePolicy::READ) ||
            (limits.events != DataEventPolicy::ZERO_FLAGS && limits.events != DataEventPolicy::BINARY_CATALOG_V1) ||
            ((limits.fieldTime == FieldTimePolicy::READ || limits.events == DataEventPolicy::BINARY_CATALOG_V1) &&
             schema.profile() != core::LocalProfile::BINARY_FIELDS_V1)) {
            return std::unexpected(Error::INVALID_CONFIGURATION);
        }

        if (limits.frame.maximumBodyBytes > static_cast<std::size_t>(std::numeric_limits<std::int64_t>::max()) ||
            limits.frame.maximumBodyBytes > std::numeric_limits<std::size_t>::max() - PREFIX_BYTES ||
            limits.frame.maximumPendingBytes < limits.frame.maximumBodyBytes + PREFIX_BYTES) {
            return std::unexpected(Error::INVALID_CONFIGURATION);
        }

        auto base = sum(sizeof(Impl), sizeof(FrameReader));

        if (source)
            base -= sizeof(SubscriptionWriter);
        else
            base = sum(base, sum(sum(schema.storageBytes() - sizeof(core::LocalSchema), composer.storageBytes()),
                                 sum(limits.frame.maximumBodyBytes, PREFIX_BYTES)));

        if (!source && sum(base, sizeof(Storage)) > limits.residentBytes) {
            return std::unexpected(Error::RESOURCE_LIMIT);
        }

        debit(schema.records().size(), work.visits);
        std::optional<detail::SourceFrameStorage> sourceFraming;
        std::size_t initialArena = limits.snapshotBytes;
        std::size_t fixedOutput = 0;
        core::detail::RecordByteReservation writerObject;

        if (source) {
            if (!limits.owners)
                return std::unexpected(Error::RESOURCE_LIMIT);

            using core::detail::recordByteSum;
            const auto epoch = recordByteSum(recordByteSum(base, sizeof(Storage)), sizeof(LiveSnapshot::State));
            const auto fixed = recordByteSum(recordByteSum(source->permanentInputBytes, epoch),
                                             *core::detail::qualifiedRecordControlBytes<ReceiveCatalog>());
            const auto needed = recordByteSum(recordByteSum(fixed, PREFIX_BYTES), source->startupInputBytes);

            if (needed > source->domains.input()->capacity)
                throw core::detail::RecordBlockError::CAPACITY_EXCEEDED;

            initialArena =
                LiveSnapshot::State::initialArenaBytes(schema, source->domains.input()->capacity - needed, work);

            try {
                const auto root = *core::detail::qualifiedRecordControlBytes<core::detail::RecordByteState>();

                fixedOutput = recordByteSum(recordByteSum(root, source->otherOutputBytes), source->writer.epochBytes());

                if (fixedOutput > source->domains.output()->capacity)
                    throw core::detail::RecordBlockError::CAPACITY_EXCEEDED;

                writerObject =
                    core::detail::RecordByteReservation(source->domains.output(), sizeof(SubscriptionWriter));
            } catch (core::detail::RecordBlockError) {
                source->outputPressure = true;
                throw;
            }

            sourceFraming.emplace(source->domains.input(), fixed);

            if (auto *startup = source->startupBacking)
                startup->credit = core::detail::RecordByteReservation(source->domains.input(), startup->bytes);
        }

        /** Release only the factory's initial root lease, after candidate owners die.
         * @param value Fresh serialized ledger.
         */
        const auto release = [](Storage *value) {
            value->release();
        };
        std::unique_ptr<Storage, decltype(release)> storage(
            source ? Storage::create(source->domains.inputBudget(), base, limits.owners, source->domains.output())
                   : new Storage(limits.residentBytes, base, limits.owners),
            release);
        auto framer =
            source ? sourceFraming->allocatedReader(limits.frame) : std::make_unique<FrameReader>(limits.frame);
        auto snapshot = makeOwner<LiveSnapshot::State>(*storage, initialArena, schema.profile(), 0);
        snapshot->complete(schema, limits.context, limits.fieldTime, limits.protocol, work);

        if (source)
            sourceFraming->replaceSnapshotBacking(0, snapshot->arena.capacityBytes());

        LiveSnapshot initial(snapshot.release());
        const auto schemaBytes = source ? 0 : schema.storageBytes() - sizeof(core::LocalSchema);
        const auto catalogControl = source ? *core::detail::qualifiedRecordControlBytes<ReceiveCatalog>()
                                           : core::detail::recordControlBytes<ReceiveCatalog>(
                                                 core::detail::RecordByteReservation{}, std::size_t{0});
        auto catalog = [&] {
            try {
                return std::allocate_shared<ReceiveCatalog>(
                    core::detail::RecordBlockAllocator<ReceiveCatalog>{storage->physical().state()},
                    storage->transferBase(schemaBytes), sum(schemaBytes, catalogControl));
            } catch (core::detail::RecordBlockError error) {
                throw LiveStorageLimit{error == core::detail::RecordBlockError::WOULD_BLOCK};
            }
        }();
        static_assert(std::is_nothrow_move_constructible_v<core::LocalSchema>);
        static_assert(std::is_nothrow_move_constructible_v<SubscriptionWriter>);
        auto implementation = std::unique_ptr<Impl>(new Impl(*storage, limits, owned, std::move(catalog),
                                                             std::move(composer), std::move(framer), std::move(initial),
                                                             source, std::move(sourceFraming), fixedOutput));
        implementation->writerObject = std::move(writerObject);

        return LiveSession(std::move(implementation));
    } catch (core::detail::RecordBlockError failure) {
        if (source && source->pressure)
            *source->pressure = failure;

        return std::unexpected(Error::RESOURCE_LIMIT);
    } catch (Error error) {
        return std::unexpected(error);
    } catch (const LiveStorageLimit &failure) {
        if (source && source->pressure)
            *source->pressure = failure.occupied ? core::detail::RecordBlockError::WOULD_BLOCK
                                                 : core::detail::RecordBlockError::CAPACITY_EXCEEDED;

        return std::unexpected(Error::RESOURCE_LIMIT);
    } catch (const std::bad_alloc &) {
        return std::unexpected(Error::ALLOCATION_FAILURE);
    } catch (const std::length_error &) {
        return std::unexpected(Error::ALLOCATION_FAILURE);
    }
}

std::expected<LiveSession, LiveError> LiveSession::createServer(core::LocalSchema &&schema,
                                                                SubscriptionWriter &&composer, LiveLimits limits,
                                                                IncomingSubscriptionLimits subscriptions,
                                                                LiveWork &work) {
    auto created = create(std::move(schema), std::move(composer), limits, work);

    if (created)
        created->impl_->subscriptions = subscriptions;

    return created;
}

LiveFeedResult LiveSession::feed(std::span<const std::byte> input, LiveWork &work) {
    return feedImpl(input, work, false);
}

LiveServerFeedResult LiveSession::feedServer(std::span<const std::byte> input, LiveWork &work) {
    if (!impl_ || !impl_->subscriptions)
        return {{0, LiveStatus::FAILED, {}}, {}};

    return feedImpl(input, work, true);
}

LiveServerFeedResult LiveSession::feedImpl(std::span<const std::byte> input, LiveWork &work, bool server) {
    LiveServerFeedResult result;

    if (!impl_) {
        result.status = LiveStatus::FAILED;

        return result;
    }

    if (impl_->status == LiveStatus::FAILED || impl_->status == LiveStatus::CLOSED) {
        result.status = impl_->status;

        return result;
    }

    try {
        debit(1, work.operations);
        debit(std::min(input.size(), impl_->limits.frame.maximumPendingBytes), work.bytes);
        const auto bytes = input.first(std::min(input.size(), impl_->limits.frame.maximumPendingBytes));
        std::optional<TemporaryReservation> payload;
        FeedResult ordinary{};

        if (!impl_->frameStorage) {
            payload.emplace(*impl_->lease.get(), impl_->limits.frame.maximumBodyBytes);
            ordinary = impl_->framer->feed(bytes);
            result.accepted = ordinary.accepted;
        } else if (!impl_->waitingFrame) {
            auto next = impl_->frameStorage->read(*impl_->framer, bytes);
            result.accepted = next.feed.accepted;

            if (next.pressure) {
                if (*next.pressure == core::detail::RecordBlockError::CAPACITY_EXCEEDED)
                    throw Error::RESOURCE_LIMIT;

                impl_->retryFrame = true;
                result.status = impl_->status;

                return result;
            }

            impl_->retryFrame = false;

            if (next.feed.frame) {
                impl_->waitingFrame.emplace(std::move(next));
                impl_->statistics.messages.add(1);
            } else {
                ordinary = std::move(next.feed);
            }
        }

        auto &framed = impl_->waitingFrame ? impl_->waitingFrame->feed : ordinary;

        if (framed.status == FrameStatus::FAILED) {
            impl_->diagnostic.stage = "frame";
            impl_->diagnostic.frameStart = impl_->framer->errorOffset();
            impl_->diagnostic.detail = static_cast<std::size_t>(impl_->framer->error());
            impl_->fail(impl_->framer->error() == FrameError::ALLOCATION_FAILURE ? Error::ALLOCATION_FAILURE
                        : impl_->framer->error() == FrameError::BODY_LIMIT       ? Error::RESOURCE_LIMIT
                        : impl_->framer->error() == FrameError::OFFSET_OVERFLOW  ? Error::IDENTITY_EXHAUSTED
                                                                                 : Error::MALFORMED);
        } else if (framed.status == FrameStatus::FRAME_READY) {
            if (!impl_->frameStorage)
                impl_->statistics.messages.add(1);

            const auto type = framed.frame->type;

            if (server && type && isSubscription(*type))
                result.subscription.emplace(impl_->receiveSubscription(*framed.frame, work));
            else
                result.event.emplace(impl_->dispatch(*framed.frame, work));

            impl_->waitingFrame.reset();
            impl_->retryFrame = false;
            result.status = LiveStatus::EVENT;

            return result;
        }
    } catch (Error error) {
        if (error == Error::WORK_LIMIT && impl_->waitingFrame) {
            impl_->retryFrame = true;
            result.status = impl_->status;

            return result;
        }

        impl_->fail(error);
    } catch (const LiveStorageLimit &limit) {
        if (limit.occupied && impl_->waitingFrame) {
            impl_->retryFrame = true;
            result.status = impl_->status;

            return result;
        }

        impl_->fail(Error::RESOURCE_LIMIT);
    } catch (const std::bad_alloc &) {
        impl_->fail(Error::ALLOCATION_FAILURE);
    } catch (const std::length_error &) {
        impl_->fail(Error::ALLOCATION_FAILURE);
    }
    result.status = impl_->status;

    return result;
}

LiveStatus LiveSession::finish() noexcept {
    if (!impl_) {
        return LiveStatus::FAILED;
    }

    if (impl_->status == LiveStatus::FAILED || impl_->status == LiveStatus::CLOSED) {
        return impl_->status;
    }

    const auto state = impl_->framer->finish();

    if (state == FrameStatus::FAILED || !impl_->peer.state_->protocol.received) {
        impl_->diagnostic.stage = "finish";
        impl_->diagnostic.frameStart = impl_->framer->errorOffset();
        impl_->fail(Error::MALFORMED);
    } else {
        impl_->status = LiveStatus::CLOSED;
    }

    return impl_->status;
}

namespace {
/** Refuse unsupported local advertisements and generic credential-bearing properties.
 * @param properties Borrowed explicit properties.
 * @param historySnapshot Whether hs is implemented locally.
 * @param work Mutable turn credits.
 */
void validateOutgoingProperties(std::span<const LivePropertyView> properties, bool historySnapshot, LiveWork &work) {
    for (const auto &entry : properties) {
        debit(1, work.visits);

        if (!entry.key) {
            continue;
        }

        if (same(*entry.key, u"authorization", work) || same(*entry.key, u"authentication", work)) {
            throw Error::CREDENTIALS_FORBIDDEN;
        }

        if (same(*entry.key, u"opt", work) && entry.value && !entry.value->empty() &&
            (!historySnapshot || !same(*entry.value, u"hs", work))) {
            throw Error::UNSUPPORTED;
        }

        if (same(*entry.key, u"time", work) && entry.value && !entry.value->empty() &&
            !same(*entry.value, u"NONE", work) && !same(*entry.value, u"none", work)) {
            throw Error::UNSUPPORTED;
        }

        if (same(*entry.key, u"type", work) && entry.value && !entry.value->empty() &&
            !same(*entry.value, u"qtp", work)) {
            throw Error::UNSUPPORTED;
        }
    }
}
} // namespace

std::expected<LivePendingOutput, LiveError> LiveSession::composeProtocol(LiveProtocolView descriptor, LiveWork &work) {
    try {
        debit(1, work.operations);

        if (!impl_) {
            return std::unexpected(Error::INVALID_STATE);
        }

        impl_->requireOpen();
        std::size_t properties = descriptor.properties.size();
        std::size_t units = 0;
        /** Validate complete exact properties and charge aggregate units.
         * @param entries Borrowed local or top-level list.
         */
        const auto checkProperties = [&](std::span<const LivePropertyView> entries) {
            validateOutgoingProperties(entries, impl_->limits.historySnapshot, work);

            for (const auto &entry : entries) {
                units = sum(units, sum(entry.key ? entry.key->size() : 0, entry.value ? entry.value->size() : 0));
            }
        };
        checkProperties(descriptor.properties);

        if (sum(descriptor.send.size(), descriptor.receive.size()) > impl_->limits.protocol.messages) {
            throw Error::RESOURCE_LIMIT;
        }

        /** Refuse every unimplemented locally advertised message.
         * @param messages Directional borrowed declarations.
         * @param send Whether these are local send rather than receive capabilities.
         */
        const auto checkMessages = [&](std::span<const LiveMessageView> messages, bool send) {
            for (const auto &message : messages) {
                debit(1, work.visits);
                const auto known = messageName(message.id);
                const bool common =
                    message.id == HEARTBEAT || message.id == DESCRIBE_PROTOCOL || message.id == DESCRIBE_RECORDS;
                const bool data = message.id == TICKER_DATA || message.id == STREAM_DATA || message.id == HISTORY_DATA;
                const bool subscription = isSubscription(message.id);
                const bool supported = common || (data && (send || !impl_->subscriptions)) ||
                                       (subscription && (send != impl_->subscriptions.has_value()));

                if (!supported || !message.name || !same(*message.name, known, work)) {
                    throw Error::UNSUPPORTED;
                }

                properties = sum(properties, message.properties.size());
                units = sum(units, message.name->size());
                checkProperties(message.properties);
            }
        };
        checkMessages(descriptor.send, true);
        checkMessages(descriptor.receive, false);

        if (properties > impl_->limits.protocol.properties || units > impl_->limits.protocol.textUnits) {
            throw Error::RESOURCE_LIMIT;
        }

        auto output = impl_->controlOutput(DESCRIBE_PROTOCOL, work, [&](ControlWriter &writer) {
            writer.raw(MAGIC);
            writer.properties(descriptor.properties);
            writer.messages(descriptor.send);
            writer.messages(descriptor.receive);
        });

        return LivePendingOutput(std::move(output));
    } catch (Error error) {
        return std::unexpected(error);
    } catch (const LiveStorageLimit &) {
        return std::unexpected(Error::RESOURCE_LIMIT);
    } catch (const std::bad_alloc &) {
        return std::unexpected(Error::ALLOCATION_FAILURE);
    } catch (const std::length_error &) {
        return std::unexpected(Error::ALLOCATION_FAILURE);
    }
}

std::expected<LivePendingOutput, LiveError> LiveSession::composeHeartbeat(LiveHeartbeat heartbeat, LiveWork &work) {
    try {
        debit(1, work.operations);

        if (!impl_) {
            return std::unexpected(Error::INVALID_STATE);
        }

        impl_->requireOpen();

        if (!heartbeat.hasPayload &&
            (heartbeat.timeMillis || heartbeat.timeMark || heartbeat.deltaMark || heartbeat.lagMark)) {
            throw Error::INVALID_CONFIGURATION;
        }

        auto output = impl_->controlOutput(HEARTBEAT, work, [&](ControlWriter &writer) {
            if (heartbeat.hasPayload) {
                const auto bits = (heartbeat.timeMillis ? TIME_BIT : 0U) | (heartbeat.timeMark ? MARK_BIT : 0U) |
                                  (heartbeat.deltaMark ? DELTA_BIT : 0U) | (heartbeat.lagMark ? LAG_BIT : 0U);
                writer.integer(static_cast<std::int32_t>(bits));

                if (heartbeat.timeMillis) {
                    writer.number(*heartbeat.timeMillis);
                }

                if (heartbeat.timeMark) {
                    writer.integer(*heartbeat.timeMark);
                }

                if (heartbeat.deltaMark) {
                    writer.integer(*heartbeat.deltaMark);
                }

                if (heartbeat.lagMark) {
                    writer.integer(*heartbeat.lagMark);
                }
            }
        });

        return LivePendingOutput(std::move(output));
    } catch (Error error) {
        return std::unexpected(error);
    } catch (const LiveStorageLimit &) {
        return std::unexpected(Error::RESOURCE_LIMIT);
    } catch (const std::bad_alloc &) {
        return std::unexpected(Error::ALLOCATION_FAILURE);
    } catch (const std::length_error &) {
        return std::unexpected(Error::ALLOCATION_FAILURE);
    }
}

std::expected<LivePendingOutput, LiveError> LiveSession::authorize(std::u16string_view basicToken, LiveWork &work) {
    auto result = detail::LiveAuthorization::prepare(*this, basicToken, work);

    if (result)
        detail::LiveAuthorization::commit(*this);

    return result;
}

std::expected<std::size_t, LiveError>
detail::LiveAuthorization::sourceMaximumBytes(std::size_t tokenUnits, LiveLimits limits,
                                              std::size_t outputFrameBytes) noexcept {
    try {
        constexpr std::u16string_view BASIC_PREFIX = u"Basic ";

        if (tokenUnits <= BASIC_PREFIX.size() || tokenUnits > limits.protocol.text.codeUnits)
            return std::unexpected(Error::RESOURCE_LIMIT);

        // Each suffix unit can use a three-byte BMP representation.
        const auto valueBody = sum(BASIC_PREFIX.size(), product(tokenUnits - BASIC_PREFIX.size(), 3));

        if (valueBody > limits.protocol.text.bodyBytes)
            return std::unexpected(Error::RESOURCE_LIMIT);

        constexpr auto MAXIMUM = std::numeric_limits<std::size_t>::max();
        LiveWork work{1, 1, MAXIMUM, MAXIMUM};
        ControlWriter measure({}, work, limits.protocol.text, DESCRIBE_PROTOCOL, 0, true);
        measure.raw(MAGIC);
        measure.integer(1);
        measure.text(u"authorization");
        measure.number(static_cast<std::int64_t>(valueBody));
        measure.messages({});
        measure.messages({});
        const auto body = sum(measure.bodyBytes(), valueBody);

        if (body > outputFrameBytes || body > static_cast<std::size_t>(std::numeric_limits<std::int64_t>::max()))
            return std::unexpected(Error::RESOURCE_LIMIT);

        const auto frame = sum(body, encoding::detail::compactLongSize(static_cast<std::int64_t>(body)));

        return sum(sizeof(LivePendingOutput::State), frame);
    } catch (Error error) {
        return std::unexpected(error);
    }
}

std::expected<LivePendingOutput, LiveError>
detail::LiveAuthorization::prepare(LiveSession &session, std::u16string_view basicToken, LiveWork &work) {
    try {
        debit(1, work.operations);
        const auto &impl = session.impl_;

        if (!impl) {
            return std::unexpected(Error::INVALID_STATE);
        }

        impl->requireOpen();

        if (impl->limits.credentials != LiveCredentialPolicy::VERIFIED_TLS_BASIC) {
            throw Error::CREDENTIALS_FORBIDDEN;
        }

        debit(basicToken.size(), work.textUnits);

        if (!basicToken.starts_with(u"Basic ") || basicToken.size() <= std::u16string_view(u"Basic ").size()) {
            throw Error::INVALID_CONFIGURATION;
        }

        const LivePropertyView property{u"authorization", basicToken};
        auto output = impl->controlOutput(DESCRIBE_PROTOCOL, work, [&](ControlWriter &writer) {
            writer.raw(MAGIC);
            writer.properties(std::span(&property, 1));
            writer.messages({});
            writer.messages({});
        });

        return LivePendingOutput(std::move(output));
    } catch (Error error) {
        return std::unexpected(error);
    } catch (const LiveStorageLimit &) {
        return std::unexpected(Error::RESOURCE_LIMIT);
    } catch (const std::bad_alloc &) {
        return std::unexpected(Error::ALLOCATION_FAILURE);
    } catch (const std::length_error &) {
        return std::unexpected(Error::ALLOCATION_FAILURE);
    }
}

void detail::LiveAuthorization::commit(LiveSession &session) noexcept {
    session.impl_->authentication = LiveAuthentication::AUTHORIZATION_EMITTED;
}

std::expected<LivePendingOutput, LiveError> LiveSession::describe(std::span<const std::int32_t> senderIds,
                                                                  LiveWork &work) {
    try {
        debit(1, work.operations);

        if (!impl_) {
            return std::unexpected(Error::INVALID_STATE);
        }

        impl_->requireOpen();

        return impl_->writerOutput(
            [&](SubscriptionWriterWork &credits) {
                return impl_->composer.describe(senderIds, credits);
            },
            0, work);
    } catch (Error error) {
        return std::unexpected(error);
    } catch (const LiveStorageLimit &) {
        return std::unexpected(Error::RESOURCE_LIMIT);
    } catch (const std::bad_alloc &) {
        return std::unexpected(Error::ALLOCATION_FAILURE);
    } catch (const std::length_error &) {
        return std::unexpected(Error::ALLOCATION_FAILURE);
    }
}

std::expected<LivePendingOutput, LiveError> LiveSession::subscribe(SubscriptionMessage message,
                                                                   std::span<const core::SubscriptionRequest> requests,
                                                                   LiveWork &work) {
    try {
        debit(1, work.operations);

        if (!impl_) {
            return std::unexpected(Error::INVALID_STATE);
        }

        impl_->requireOpen();

        if (impl_->subscriptions)
            throw Error::UNSUPPORTED;

        const auto id = static_cast<std::int32_t>(message);
        const auto add = id == 11 || id == 12 ? 11 : id == 16 || id == 17 ? 16 : id == 21 || id == 22 ? 21 : -1;

        if (add == -1) {
            throw Error::INVALID_CONFIGURATION;
        }

        debit(product(impl_->peer.state_->protocol.receive.size(), 2), work.visits);

        if (!impl_->peer.state_->protocol.received || !capability(impl_->peer.state_->protocol.receive, add, work) ||
            !capability(impl_->peer.state_->protocol.receive, id, work)) {
            throw Error::NOT_READY;
        }

        if (impl_->authentication == LiveAuthentication::REQUIRED ||
            impl_->authentication == LiveAuthentication::AUTHORIZATION_EMITTED) {
            throw Error::AUTHENTICATION_REQUIRED;
        }

        return impl_->writerOutput(
            [&](SubscriptionWriterWork &credits) {
                return impl_->composer.compose(message, requests, credits);
            },
            requests.size(), work);
    } catch (Error error) {
        return std::unexpected(error);
    } catch (const LiveStorageLimit &) {
        return std::unexpected(Error::RESOURCE_LIMIT);
    } catch (const std::bad_alloc &) {
        return std::unexpected(Error::ALLOCATION_FAILURE);
    } catch (const std::length_error &) {
        return std::unexpected(Error::ALLOCATION_FAILURE);
    }
}

struct LiveSession::StreamPrefix {
    std::size_t targetPayloadBytes;
    std::size_t maxFrameBytes;
    std::size_t &writtenRecords;
};

std::expected<LivePendingOutput, LiveError> LiveSession::publishDataImpl(LiveDataMessage message,
                                                                         std::span<const LiveDataRecordView> records,
                                                                         LiveWork &work, const StreamPrefix *prefix) {
    try {
        debit(1, work.operations);

        if (!impl_) {
            return std::unexpected(Error::INVALID_STATE);
        }

        impl_->requireOpen();
        const auto id = std::to_underlying(message);

        if (id != TICKER_DATA && id != STREAM_DATA && id != HISTORY_DATA) {
            throw Error::INVALID_CONFIGURATION;
        }

        const auto &protocol = impl_->peer.state_->protocol;
        debit(protocol.receive.size(), work.visits);

        if (!protocol.received || !capability(protocol.receive, id, work)) {
            throw Error::NOT_READY;
        }

        if (impl_->authentication == LiveAuthentication::REQUIRED ||
            impl_->authentication == LiveAuthentication::AUTHORIZATION_EMITTED) {
            throw Error::AUTHENTICATION_REQUIRED;
        }

        std::size_t writtenRecords = 0;
        auto output = impl_->writerOutput(
            [&](SubscriptionWriterWork &credits) {
                if (prefix) {
                    return impl_->composer.composeStreamPrefix(records, impl_->historySnapshot,
                                                               prefix->targetPayloadBytes, prefix->maxFrameBytes,
                                                               writtenRecords, credits);
                }

                return impl_->composer.composeData(message, records, impl_->historySnapshot, credits);
            },
            0, work);

        if (prefix) {
            prefix->writtenRecords = writtenRecords;
        }

        return output;
    } catch (Error error) {
        return std::unexpected(error);
    } catch (const LiveStorageLimit &) {
        return std::unexpected(Error::RESOURCE_LIMIT);
    } catch (const std::bad_alloc &) {
        return std::unexpected(Error::ALLOCATION_FAILURE);
    } catch (const std::length_error &) {
        return std::unexpected(Error::ALLOCATION_FAILURE);
    }
}

std::expected<LivePendingOutput, LiveError>
LiveSession::publishData(LiveDataMessage message, std::span<const LiveDataRecordView> records, LiveWork &work) {
    return publishDataImpl(message, records, work, nullptr);
}

std::expected<LivePendingOutput, LiveError>
LiveSession::publishStreamPrefix(std::span<const LiveDataRecordView> records, std::size_t targetPayloadBytes,
                                 std::size_t maxFrameBytes, std::size_t &writtenRecords, LiveWork &work) {
    const StreamPrefix prefix{targetPayloadBytes, maxFrameBytes, writtenRecords};

    return publishDataImpl(LiveDataMessage::STREAM_DATA, records, work, &prefix);
}

LiveSnapshot LiveSession::peer() const noexcept {
    return impl_ ? impl_->peer : LiveSnapshot{};
}

LiveAuthentication LiveSession::authentication() const noexcept {
    return impl_ ? impl_->authentication : LiveAuthentication::UNCHALLENGED;
}

bool LiveSession::historySnapshotEnabled() const noexcept {
    return impl_ && impl_->historySnapshot;
}

LiveDiagnostic LiveSession::diagnostic() const noexcept {
    return impl_ ? impl_->diagnostic : LiveDiagnostic{Error::INVALID_STATE};
}

std::size_t LiveSession::residentBytes() const noexcept {
    return impl_ ? impl_->lease.get()->resident() : 0;
}

std::size_t LiveSession::peakBytes() const noexcept {
    return impl_ ? impl_->lease.get()->peak() : 0;
}

} // namespace org::ttldtor::qdcxx::protocol
