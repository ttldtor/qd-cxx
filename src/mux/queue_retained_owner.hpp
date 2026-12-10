// Copyright (c) 2026 ttldtor.
// SPDX-License-Identifier: BSL-1.0
#pragma once

#include "../core/shared_record_block.hpp"
#include "qd/mux/queue.hpp"
#include "queue_retention.hpp"

#include <algorithm>
#include <bit>
#include <compare>
#include <map>
#include <span>

namespace org::ttldtor::qdcxx::mux::detail {
using core::detail::RecordBlockAllocator;
using core::detail::RecordBlockError;
using core::detail::RecordByteReservation;
using core::detail::RecordByteState;

/** A distinct address in an explicit ownership class; independent objects can share a numeric address. */
enum class RetainedKind { RECORD, SLAB, RUN, CLIENT_PAYLOAD, QUEUE_PAYLOAD, BATCH, CATALOG, FIXED_SOURCE };

/** Stable only while the candidate queue graph or a previous immutable holder keeps the object alive. */
struct RetainedKey {
    RetainedKind kind;
    const void *address;
    bool operator==(const RetainedKey &) const = default;

    auto operator<=>(const RetainedKey &other) const noexcept {
        if (kind != other.kind)
            return kind <=> other.kind;

        return std::compare_three_way{}(address, other.address);
    }
};

using core::detail::recordByteSum;

/** @return Exact allocator element payload, or SIZE_OVERFLOW before any request. */
inline std::size_t retainedMultiply(std::size_t count, std::size_t size) {
    if (size && count > SIZE_MAX / size)
        throw RecordBlockError::SIZE_OVERFLOW;

    return count * size;
}

/** @tparam T Non-array shared type. @return Qualified single control request without probing the allocator. */
template <class T> std::size_t retainedControl();

/** Transfer the control portion before allocate_shared; its allocator refunds through the last weak reference. */
template <class T, class... Args> std::shared_ptr<T> retainedShared(RecordByteReservation &loan, Args &&...args) {
    auto state = loan.transferToAllocator(retainedControl<T>());

    if (!state)
        throw QueueError::INVALID_STATE;

    return std::allocate_shared<T>(RecordBlockAllocator<T>{*state, false, true}, std::forward<Args>(args)...);
}

inline RecordByteReservation retainedSplit(RecordByteReservation &loan, std::size_t bytes) {
    auto part = loan.split(bytes);

    if (!part)
        throw QueueError::INVALID_STATE;

    return std::move(*part);
}

inline void retainedWork(QueueWork &work, std::size_t visits, std::size_t bytes) {
    if (work.visits < visits || work.bytes < bytes)
        throw QueueError::WORK_LIMIT;

    work.visits -= visits;
    work.bytes -= bytes;
}

/** Allocation context used only while the owner turn is building its temporary ordered directory. */
struct RetainedScratchPressure {
    RecordBlockError cause;
};

struct RetainedScratch {
    const QueueRetention &funding;
    QueueWork &work;
    std::size_t live = 0;
};

template <class T> struct RetainedScratchAllocator {
    using value_type = T;
    RetainedScratch *scope;

    explicit RetainedScratchAllocator(RetainedScratch *value) : scope(value) {
    }

    template <class U>
    RetainedScratchAllocator(const RetainedScratchAllocator<U> &other) noexcept : scope(other.scope) {
    }

    T *allocate(std::size_t n) {
        const auto bytes = retainedMultiply(n, sizeof(T));
        retainedWork(scope->work, 2, retainedMultiply(bytes, 2));
        const auto addition = recordByteSum(scope->live, bytes);
        const auto &funding = scope->funding;

        if (funding.scratchFloor > funding.scratch->capacity ||
            addition > funding.scratch->capacity - funding.scratchFloor)
            throw RetainedScratchPressure{RecordBlockError::CAPACITY_EXCEEDED};

        auto reserved = funding.scratch->tryReserve(bytes);

        if (!reserved)
            throw RetainedScratchPressure{reserved.error()};

        auto loan = RecordByteReservation::adopt(funding.scratch, bytes);
        auto *result = std::allocator<T>{}.allocate(n);
        (void)loan.transferToAllocator(bytes);
        scope->live = addition;

        return result;
    }

    void deallocate(T *p, std::size_t n) noexcept {
        std::allocator<T>{}.deallocate(p, n);
        const auto bytes = n * sizeof(T);
        scope->funding.scratch->used.fetch_sub(bytes, std::memory_order_relaxed);
        scope->live -= bytes;
    }

    template <class U> bool operator==(const RetainedScratchAllocator<U> &other) const noexcept {
        return scope == other.scope;
    }
};

/** Independent physical debt. Several immutable directories can refer to the same part. */
struct RetainedPart {
    RecordByteReservation charge;

    explicit RetainedPart(RecordByteReservation value) : charge(std::move(value)) {
    }
};

struct RetainedEntry {
    RetainedKey key{};
    std::shared_ptr<RetainedPart> part;
};

/** Exactly one array allocation at its element allocator; backing refunds only after deallocation. */
struct RetainedEntries {
    RetainedEntry *storage = nullptr;
    std::size_t constructed = 0;
    RecordByteReservation backing;

    void allocate(RecordByteReservation &loan, std::size_t count) {
        auto charge = retainedSplit(loan, retainedMultiply(count, sizeof(RetainedEntry)));

        if (count)
            storage = std::allocator<RetainedEntry>{}.allocate(count);

        backing = std::move(charge);
    }

    void append(RetainedEntry value) noexcept {
        std::construct_at(storage + constructed, std::move(value));
        ++constructed;
    }

    std::span<const RetainedEntry> view() const noexcept {
        return {storage, constructed};
    }

    void reset() noexcept {
        if (storage) {
            std::destroy_n(storage, constructed);
            std::allocator<RetainedEntry>{}.deallocate(storage, backing.size() / sizeof(RetainedEntry));
            storage = nullptr;
            constructed = 0;
        }

        backing = {};
    }

    ~RetainedEntries() {
        reset();
    }
};

struct RetainedBatchOwner;

/** One slot per concurrently observed queue batch. Only its weak reference is touched on an application thread. */
struct RetainedSlot {
    std::atomic<std::weak_ptr<RetainedBatchOwner>> owner;
    std::shared_ptr<RetainedSlot> next;
};

/** A directory lives while an offer or an application-owned packet can use it. */
struct RetainedIndex {
    std::shared_ptr<RetainedRegistry> registry;
    std::weak_ptr<RetainedIndex> identity;
    std::shared_ptr<RetainedSlot> slots;

    explicit RetainedIndex(std::shared_ptr<RetainedRegistry> value) : registry(std::move(value)) {
    }

    ~RetainedIndex() {
        while (slots) {
            auto slot = std::move(slots);
            slots = std::move(slot->next);
        }

        auto expected = identity;
        (void)registry->active.compare_exchange_strong(expected, {});
    }
};

/** Own the actual resealed graph; release it before returning the corresponding retained-domain credit. */
struct RetainedBatchOwner {
    std::shared_ptr<RetainedIndex> index;
    std::shared_ptr<RetainedSlot> slot; ///< Pins the atomic through store even when the next writer unlinks it.
    RecordByteReservation graph;
    RetainedEntries entries;
    std::shared_ptr<QueueBatch> actual;

    ~RetainedBatchOwner() {
        actual.reset();
        entries.reset();
        graph = {};

        if (slot)
            slot->owner.store({});
    }
};

extern template std::size_t retainedControl<RetainedPart>();
extern template std::size_t retainedControl<RetainedBatchOwner>();
extern template std::size_t retainedControl<RetainedIndex>();
extern template std::size_t retainedControl<RetainedSlot>();

/** Distinguish an empty slot from a control whose last strong destructor is still releasing its graph. */
template <class T> bool retainedHasOwner(const std::weak_ptr<T> &owner) noexcept {
    const std::weak_ptr<T> empty;

    return owner.owner_before(empty) || empty.owner_before(owner);
}

/** Single-writer admission only; final application release never acquires this permit. */
struct RetainedWriter {
    RetainedRegistry &registry;

    explicit RetainedWriter(RetainedRegistry &value) : registry(value) {
        if (registry.preparing.test_and_set(std::memory_order_acquire))
            throw RecordBlockError::WOULD_BLOCK;
    }

    ~RetainedWriter() {
        registry.preparing.clear(std::memory_order_release);
    }
};

struct RetainedCandidate {
    std::size_t bytes;
    std::size_t firstRow;
    std::shared_ptr<RetainedPart> warm;
};

/** Temporary lookup and all map/sentinel requests are funded by the separate callback child. */
class RetainedAttempt {
    const QueueRetention &funding_;
    RetainedWriter writer_;
    std::shared_ptr<RetainedIndex> index_;
    using Pair = std::pair<const RetainedKey, RetainedCandidate>;
    RetainedScratch scratch_;
    std::map<RetainedKey, RetainedCandidate, std::less<>, RetainedScratchAllocator<Pair>> parts_;
    RecordByteReservation loan_;
    QueueWork &work_;
    std::shared_ptr<RetainedBatchOwner> sealed_;
    std::shared_ptr<RetainedSlot> slot_;
    std::size_t row_ = 0;
    std::size_t graph_ = 0;
    std::size_t cold_ = 0;
    std::size_t selected_ = 0;
    std::size_t acceptedBacking_ = 0;
    std::size_t acceptedDirect_ = 0;
    std::size_t acceptedRanges_ = 0;
    std::size_t finalDirect_ = 0;

    std::shared_ptr<RetainedPart> findWarm(RetainedKey key, std::size_t bytes) {
        if (!index_)
            return {};

        for (auto *slot = index_->slots.get(); slot; slot = slot->next.get()) {
            retainedWork(work_, 1, sizeof(RetainedSlot));
            const auto ref = slot->owner.load();
            const auto owner = ref.lock();

            if (!owner) {
                if (retainedHasOwner(ref))
                    throw RecordBlockError::WOULD_BLOCK;

                continue;
            }

            const auto entries = owner->entries.view();
            const auto visits = std::bit_width(entries.size()) + 1;
            retainedWork(work_, visits, retainedMultiply(visits, sizeof(RetainedEntry)));
            const auto pos = std::ranges::lower_bound(entries, key, {}, &RetainedEntry::key);

            if (pos != entries.end() && pos->key == key) {
                if (pos->part->charge.size() != bytes)
                    throw QueueError::INVALID_STATE;

                return pos->part;
            }
        }

        return {};
    }

    public:
    RetainedAttempt(const QueueRetention &funding, QueueWork &work)
        : funding_(funding), writer_(*funding.registry), scratch_{funding, work},
          parts_(std::less<>{}, RetainedScratchAllocator<Pair>{&scratch_}),
          loan_(RecordByteReservation::adopt(funding.child, 0)), work_(work) {
        const auto discovery = funding.registry->active.load();
        index_ = discovery.lock();

        if (!index_ && retainedHasOwner(discovery))
            throw RecordBlockError::WOULD_BLOCK;

        if (index_) {
            auto *link = &index_->slots;

            while (*link) {
                retainedWork(work_, 1, sizeof(RetainedSlot));
                auto &slot = **link;

                if (!retainedHasOwner(slot.owner.load())) {
                    auto retired = std::move(*link);
                    *link = std::move(retired->next);
                } else {
                    link = &slot.next;
                }
            }
        }
    }

    void beginRow() {
        ++row_;
    }

    /** Report a physical edge and return whether its transitive children need visiting in this pass. */
    bool edge(RetainedKind kind, const void *address, std::size_t bytes) {
        if (!address)
            throw QueueError::INVALID_STATE;

        const RetainedKey key{kind, address};
        const auto visits = recordByteSum(retainedMultiply(2, std::bit_width(parts_.size())), 4);
        retainedWork(work_, visits, retainedMultiply(visits, sizeof(Pair)));
        const auto pos = parts_.lower_bound(key);

        if (pos != parts_.end() && pos->first == key) {
            if (pos->second.bytes != bytes)
                throw QueueError::INVALID_STATE;

            return false;
        }

        auto warm = findWarm(key, bytes);
        // Pay the final traversal, sorted directory write, disposal and possible suffix rollback now.
        retainedWork(work_, 6, recordByteSum(sizeof(RetainedEntry) * 2, retainedControl<RetainedPart>() * 2));
        const auto liability = recordByteSum(bytes, retainedControl<RetainedPart>());

        if (!warm)
            cold_ = recordByteSum(cold_, liability);

        graph_ = recordByteSum(graph_, bytes);
        parts_.emplace_hint(pos, key, RetainedCandidate{bytes, row_, std::move(warm)});

        return true;
    }

    void accept(std::size_t direct, std::size_t ranges, bool deliverable) {
        const auto metadata = recordByteSum(retainedControl<RetainedSlot>(),
                                            recordByteSum(retainedControl<RetainedBatchOwner>(),
                                                          retainedMultiply(parts_.size(), sizeof(RetainedEntry))));
        const auto common = recordByteSum(direct, metadata);
        const auto intrinsic = recordByteSum(
            retainedControl<RetainedIndex>(),
            recordByteSum(common,
                          recordByteSum(graph_, retainedMultiply(parts_.size(), retainedControl<RetainedPart>()))));

        if (intrinsic > funding_.child->capacity)
            throw RecordBlockError::CAPACITY_EXCEEDED;

        const auto demand = recordByteSum(common, recordByteSum(index_ ? 0 : retainedControl<RetainedIndex>(), cold_));
        auto grown = loan_.tryGrowTo(demand);

        if (!grown)
            throw grown.error();

        if (!deliverable)
            return;

        selected_ = row_;
        acceptedDirect_ = direct;
        acceptedBacking_ = recordByteSum(direct, graph_);
        acceptedRanges_ = ranges;
    }

    std::size_t selected() const noexcept {
        return selected_;
    }

    std::size_t acceptedDirect() const noexcept {
        return acceptedDirect_;
    }

    std::size_t backing() const noexcept {
        return acceptedBacking_;
    }

    std::size_t ranges() const noexcept {
        return acceptedRanges_;
    }

    /** Drop all candidate references to backing needed only by a refused suffix. */
    void discardAfter(std::size_t rows) {
        for (auto pos = parts_.begin(); pos != parts_.end();) {
            if (pos->second.firstRow > rows)
                pos = parts_.erase(pos);
            else
                ++pos;
        }
    }

    /** Trim the admitted credit before constructing a smaller exact composite. */
    void cut(std::size_t rows, std::size_t direct) {
        if (!rows || rows > selected_)
            throw QueueError::INVALID_STATE;

        if (rows < selected_)
            discardAfter(rows);

        auto needed = recordByteSum(
            direct, recordByteSum(retainedControl<RetainedSlot>(), retainedControl<RetainedBatchOwner>()));
        needed = recordByteSum(needed, retainedMultiply(parts_.size(), sizeof(RetainedEntry)));

        if (!index_)
            needed = recordByteSum(needed, retainedControl<RetainedIndex>());

        for (const auto &[key, entry] : parts_) {
            if (!entry.warm)
                needed = recordByteSum(needed, recordByteSum(entry.bytes, retainedControl<RetainedPart>()));
        }

        if (!loan_.trimTo(needed))
            throw QueueError::INVALID_STATE;

        finalDirect_ = direct;
    }

    /** Build the final alias from prepaid credit, leaving registry publication to successful consume. */
    void seal(std::shared_ptr<QueueBatch> &batch, std::size_t rows, std::size_t direct) {
        if (!rows || rows > selected_ || direct != finalDirect_)
            throw QueueError::INVALID_STATE;

        const auto count = parts_.size();
        auto index = index_ ? index_ : retainedShared<RetainedIndex>(loan_, funding_.registry);
        auto slot = retainedShared<RetainedSlot>(loan_);
        auto holder = retainedShared<RetainedBatchOwner>(loan_);
        holder->entries.allocate(loan_, count);
        holder->graph = retainedSplit(loan_, direct);

        for (auto &[key, entry] : parts_) {
            auto part = std::move(entry.warm);

            if (!part)
                part = retainedShared<RetainedPart>(loan_, retainedSplit(loan_, entry.bytes));

            holder->entries.append({key, std::move(part)});
        }

        holder->actual = std::move(batch);
        holder->index = index;
        auto *pointer = holder->actual.get();
        batch = {holder, pointer};
        sealed_ = std::move(holder);
        slot_ = std::move(slot);
    }

    /** Publish only after consume accepted; abort has no directory side effects. */
    void publish() noexcept {
        auto &holder = sealed_;
        auto &slot = slot_;
        auto &index = holder->index;
        holder->slot = slot;
        slot->owner.store(holder);
        slot->next = std::move(index->slots);
        index->slots = std::move(slot);

        if (!index_) {
            index->identity = index;
            funding_.registry->active.store(index);
        }
    }
};
} // namespace org::ttldtor::qdcxx::mux::detail
