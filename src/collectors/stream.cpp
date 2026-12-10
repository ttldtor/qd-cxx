// Copyright (c) 2026 ttldtor.
// SPDX-License-Identifier: BSL-1.0
#include "qd/collectors/stream.hpp"
#include "../protocol/shared_record_access.hpp"
#include "qd/encoding/penta_symbol.hpp"
#include "stream_replace.hpp"
#include "stream_retention.hpp"

#include <algorithm>
#include <limits>
#include <new>
#include <type_traits>
#include <utility>

namespace org::ttldtor::qdcxx::collectors {
namespace {
using Error = StreamError;
constexpr std::int32_t STREAM_DATA = 15;

/** Release a fixed metadata array using the allocation form that created it.
 * @tparam T One initialized frame or item slot.
 */
template <class T> struct MetadataDelete {
    std::size_t allocated = 0; ///< Exact allocator count in byte mode; zero preserves the legacy new[] owner.

    /** Destroy initialized slots before returning their complete backing.
     * @param value Existing array; unique_ptr never calls this for null.
     */
    void operator()(T *value) const noexcept {
        if (!allocated) {
            delete[] value;

            return;
        }

        std::destroy_n(value, allocated);
        std::allocator<T>{}.deallocate(value, allocated);
    }
};

/** Fixed ring backing with an exact allocation-form owner.
 * @tparam T One frame or item slot.
 */
template <class T> using MetadataArray = std::unique_ptr<T[], MetadataDelete<T>>;

/** Prepare fixed metadata without an implementation-defined new[] cookie in the byte accounting profile.
 * @tparam T One initialized frame or item slot.
 * @param count Complete fixed ring capacity, already checked and charged to work.
 * @param bytePolicy Use an allocator request of exactly count*sizeof(T); legacy preserves its allocation form.
 * @return Owning fully initialized array, or propagate allocation failure without publishing ownership.
 */
template <class T> MetadataArray<T> metadataArray(std::size_t count, bool bytePolicy) {
    static_assert(std::is_nothrow_default_constructible_v<T>);

    if (!count)
        return {};

    if (!bytePolicy)
        return MetadataArray<T>(new T[count]);

    std::allocator<T> allocator;
    auto *value = allocator.allocate(count);

    try {
        std::uninitialized_value_construct_n(value, count);
    } catch (...) {
        allocator.deallocate(value, count);
        throw;
    }

    return MetadataArray<T>(value, MetadataDelete<T>{count});
}

/** Debit before work; failures do not refund earlier charges.
 * @param amount Required conservative units.
 * @param remaining Mutable remaining turn credits.
 */
void debit(std::size_t amount, std::size_t &remaining) {
    if (amount > remaining) {
        throw Error::WORK_LIMIT;
    }

    remaining -= amount;
}

/** Check requested backing arithmetic before allocation.
 * @param left First count.
 * @param right Additional count.
 * @return Exact sum or RESOURCE_LIMIT.
 */
std::size_t sum(std::size_t left, std::size_t right) {
    if (right > std::numeric_limits<std::size_t>::max() - left) {
        throw Error::RESOURCE_LIMIT;
    }

    return left + right;
}

/** Check array allocation arithmetic.
 * @param count Required slots.
 * @param bytes One slot's object size.
 * @return Exact requested backing or RESOURCE_LIMIT.
 */
std::size_t product(std::size_t count, std::size_t bytes) {
    if (count > std::numeric_limits<std::size_t>::max() / bytes) {
        throw Error::RESOURCE_LIMIT;
    }

    return count * bytes;
}

/** Advance a cumulative diagnostic without confusing overflow with an exact count.
 * @param counter Counter to update.
 * @param amount Known local count.
 * @param saturated Shared explicit diagnostic overflow indicator.
 */
void accumulate(std::size_t &counter, std::size_t amount, bool &saturated) noexcept {
    if (amount > std::numeric_limits<std::size_t>::max() - counter) {
        counter = std::numeric_limits<std::size_t>::max();
        saturated = true;
    } else {
        counter += amount;
    }
}
} // namespace

struct StreamCollector::Impl {
    /** Exclusive delivery offer; single and batch acknowledgement cannot be mixed. */
    enum class OfferKind { NONE, SINGLE, BATCH };

    /** One immutable frame and the selected items retaining it. */
    struct Frame {
        std::optional<protocol::LiveEvent> event; ///< Full owner, never a decoder prefix.
        bool sharedRange = false;                 ///< Every row of the homogeneous frame owns a pure local payload.
        std::size_t remaining = 0;                ///< Number of selected items still queued.
        std::size_t bytes = 0;                    ///< Unique event backing reserved in this collector scope.
    };

    /** Selection metadata; record contents remain in the owning immutable frame. */
    struct Item {
        const protocol::LiveRecordView *record = nullptr; ///< Stable event-arena address.
        core::SubscriptionMembership membership; ///< Admission activation, independent of symbol-view lifetime.
        std::uint64_t revision = 0;              ///< Whole-frame desired revision.
        std::size_t frame = 0;                   ///< Fixed frame ring index.
        std::size_t count = 1;                   ///< Contiguous rows sharing this exact admission activation.
    };

    /** Persistent funds precede the arrays whose physical destruction they cover. */
    struct Native {
        core::detail::RecordByteReservation axes;
        core::detail::RecordByteReservation base;
        detail::NativeCollectorDomains domains;
        std::shared_ptr<const core::LocalSchema> schema;
        detail::NativeFramePin catalog;
        detail::NativeFramePin epoch;
        MetadataArray<detail::NativeFramePin> pins;

        /** Desired indexes and every queued membership have already been destroyed before this last owner. */
        ~Native() {
            catalog.releaseSchema(schema);
        }
    };

    std::unique_ptr<Native> native;    ///< Present only for the private dynamically funded factory.
    protocol::LiveIdentity epoch;      ///< Retained through drain; destruction follows all frame releases.
    core::SubscriptionState desired;   ///< Unique mutable eligibility owner.
    StreamLimits limits;               ///< Immutable configured capacities.
    MetadataArray<Frame> frames;       ///< Fixed initialized frame slots and their exact allocation-form owner.
    MetadataArray<Item> items;         ///< Fixed initialized selected-record slots and their allocation-form owner.
    std::size_t fixedBytes;            ///< Impl plus requested fixed array backing.
    std::size_t stagedBytes = 0;       ///< Unique whole-event backing currently retained.
    std::size_t frameHead = 0;         ///< First retained frame slot.
    std::size_t frameCount = 0;        ///< Retained whole frame owners.
    std::size_t itemHead = 0;          ///< First queued record slot.
    std::size_t itemCount = 0;         ///< Queued selected records, including pending withdrawals.
    std::size_t metadataUsed = 0;      ///< Occupied ring positions: dense Items in byte mode, legacy sparse row cells.
    bool pinned = false;               ///< First selected admission established the epoch.
    std::uint64_t resetSequence = 0;   ///< Explicit committed source resets, never reused.
    OfferKind offer = OfferKind::NONE; ///< Most recent successful single/batch offer.
    std::size_t batchPrefix = 0;       ///< Queued items covered by the prepared batch, including retired items.
    std::size_t batchSelected = 0;     ///< Eligible records in the prepared batch.
    StreamCounts counts;               ///< Explicit cumulative observations.
    StreamDiagnostic diagnostic;       ///< Inline control evidence unaffected by ordinary queue saturation.

    /** Transfer only after every fallible factory step.
     * @param state Validated desired owner.
     * @param bounds Immutable capacities.
     * @param frameSlots Fully initialized frame ring.
     * @param itemSlots Fully initialized item ring.
     * @param backing Exact fixed requested bytes.
     */
    Impl(core::SubscriptionState &&state, StreamLimits bounds, MetadataArray<Frame> frameSlots,
         MetadataArray<Item> itemSlots, std::size_t backing) noexcept
        : desired(std::move(state)), limits(bounds), frames(std::move(frameSlots)), items(std::move(itemSlots)),
          fixedBytes(backing) {
    }

    /** Keep object backing charged through every member and the Impl allocation itself. */
    static void operator delete(Impl *object, std::destroying_delete_t) noexcept {
        core::detail::RecordByteReservation fixed;

        if (object->native) {
            fixed = std::move(object->native->base);
        }

        object->~Impl();
        ::operator delete(object);
    }

    ~Impl() {
        if (native) {
            for (std::size_t i = 0; i < limits.frames; ++i) {
                native->pins[i].release(&frames[i].event);
            }

            native->epoch.releaseIdentity(epoch);
        }
    }

    /** A whole new ring is unpublished until its arrays and incoming physical graph have all been paid. */
    struct Growth {
        core::detail::RecordByteReservation credit;
        MetadataArray<Frame> frames;
        MetadataArray<Item> items;
        MetadataArray<detail::NativeFramePin> pins;
        detail::NativeSourcePins incoming;
        std::size_t frameSlots = 0;
        std::size_t itemSlots = 0;
        std::size_t fixed = 0;
        bool changes = false;

        void prepare(Impl &owner, const protocol::LiveEvent &event, const protocol::LiveIdentity &identity,
                     std::size_t metadata, StreamWork &work) {
            changes = owner.frameCount == owner.limits.frames || metadata > owner.limits.records - owner.metadataUsed;
            frameSlots = changes ? sum(owner.frameCount, 1) : owner.limits.frames;
            itemSlots = changes ? sum(owner.metadataUsed, metadata) : owner.limits.records;
            const auto frameBytes = sum(sizeof(Frame), sizeof(detail::NativeFramePin));
            const auto bytes = changes ? sum(product(frameSlots, frameBytes), product(itemSlots, sizeof(Item))) : 0;
            const auto minimum = sum(frameBytes, product(metadata, sizeof(Item)));
            fixed = sum(owner.native->base.size(), changes ? bytes : owner.native->axes.size());
            debit(sum(sum(frameSlots, itemSlots), sum(owner.frameCount, owner.metadataUsed)), work.visits);
            debit(sum(product(bytes, 2), changes ? owner.native->axes.size() : 0), work.bytes);
            incoming = detail::pinNativeStreamSource(owner.native->domains, &owner, owner.native->base.size(), bytes,
                                                     minimum, credit, event, owner.pinned ? nullptr : &identity,
                                                     work.visits, work.bytes);

            if (changes) {
                frames = metadataArray<Frame>(frameSlots, true);
                items = metadataArray<Item>(itemSlots, true);
                pins = metadataArray<detail::NativeFramePin>(frameSlots, true);
            }
        }

        void publish(Impl &owner) noexcept {
            if (!changes) {
                return;
            }

            const auto oldFrames = owner.limits.frames;

            for (std::size_t i = 0, slot = owner.frameHead; i < owner.frameCount; ++i) {
                frames[i] = std::move(owner.frames[slot]);
                pins[i] = std::move(owner.native->pins[slot]);
                slot = slot + 1 == oldFrames ? 0 : slot + 1;
            }

            for (std::size_t i = 0; i < owner.metadataUsed; ++i) {
                auto &item = items[i];
                item = std::move(owner.items[owner.index(i)]);
                item.frame = item.frame >= owner.frameHead ? item.frame - owner.frameHead
                                                           : oldFrames - owner.frameHead + item.frame;
            }

            owner.frames.swap(frames);
            owner.items.swap(items);
            owner.native->pins.swap(pins);
            std::swap(owner.native->axes, credit);
            owner.limits.frames = frameSlots;
            owner.limits.records = itemSlots;
            owner.frameHead = owner.itemHead = 0;
            owner.fixedBytes = fixed;
        }
    };

    /** Empty rings have no borrowers and return physical storage before publishing reusable credit. */
    void trimEmpty() noexcept {
        if (!native || itemCount) {
            return;
        }

        frames.reset();
        items.reset();
        native->pins.reset();
        native->axes = {};
        fixedBytes = native->base.size();
        limits.frames = limits.records = 0;
        frameHead = itemHead = 0;
    }

    /** Map an offset without overflowing head plus offset.
     * @param offset Logical offset below records capacity.
     * @return Fixed record ring index; only called for a nonzero capacity.
     */
    [[nodiscard]] std::size_t index(std::size_t offset) const noexcept {
        const auto suffix = limits.records - itemHead;

        return offset < suffix ? itemHead + offset : offset - suffix;
    }

    /** Advance through one complete descriptor in the configured physical ring geometry.
     * @param item Existing descriptor; its logical row count can exceed byte-mode slot capacity.
     * @return One paid physical Item in byte mode, or the preserved legacy sparse row span.
     */
    [[nodiscard]] std::size_t metadataStep(const Item &item) const noexcept {
        return limits.resourcePolicy ? 1 : item.count;
    }

    /** Locate an exact current subscription; no work or allocation occurs here.
     * @param rows Immutable event rows and their optional batch provenance.
     * @param record Whole-frame local record.
     * @return Original matched activation(s), or absent for unsolicited data; no event owner is copied.
     */
    [[nodiscard]] std::optional<core::SubscriptionMembership>
    match(const protocol::detail::EventRecordRows &rows, const protocol::LiveRecordView &record) const noexcept {
        std::optional<core::SubscriptionMembership> selected;

        for (const auto &entry : desired.entries()) {
            if (rows.matches(record, entry.key.context) &&
                (entry.key.selector == core::SubscriptionSelectorKind::ALL || entry.key.symbol == record.symbol)) {
                selected =
                    selected ? core::SubscriptionMembership::anyOf(*selected, entry.membership) : entry.membership;
            }
        }

        return selected;
    }

    /** Invalidate all borrowed delivery offers after an effective queue/state change. */
    void invalidate() noexcept {
        offer = OfferKind::NONE;
        batchPrefix = 0;
        batchSelected = 0;
    }

    /** Retain only core eligibility and scalar provenance in a delivery offer.
     * @param item Selected immutable queued item.
     * @param offset Public row index relative to this contiguous selection.
     * @return Borrowed record plus independently owning fixed core membership.
     */
    [[nodiscard]] StreamDelivery delivery(const Item &item, std::size_t offset = 0) const noexcept {
        const auto &event = *frames[item.frame].event;

        return {&protocol::detail::SharedRecordAccess::publicRow(event, item.record[offset]), item.revision,
                item.membership, event.snapshot().identity().generation()};
    }

    /** Remove one front item after all possible failures and work charges.
     * Counts are updated by the caller according to delivery/withdrawal/discard intent.
     */
    void removeFront(std::size_t count = 1) noexcept {
        while (count) {
            auto &item = items[itemHead];
            const auto frameSlot = item.frame;
            auto &frame = frames[frameSlot];
            const auto removed = std::min(count, item.count);
            item.count -= removed;
            item.record += removed;
            itemCount -= removed;
            count -= removed;

            if (limits.resourcePolicy) {
                if (!item.count) {
                    item = Item{};
                    itemHead = index(1);
                    --metadataUsed;
                }
            } else if (item.count) {
                // The sole range descriptor stays at the logical head until its last row is consumed.
                const auto next = index(removed);
                items[next] = std::move(item);
                item = Item{};
                itemHead = next;
            } else {
                item = Item{};
                itemHead = index(removed);
            }

            if (!limits.resourcePolicy)
                metadataUsed -= removed;

            frame.remaining -= removed;

            if (frame.remaining == 0) {
                stagedBytes -= frame.bytes;
                frame.sharedRange = false;

                if (native) {
                    native->pins[frameSlot].release(&frame.event);
                } else {
                    frame.event.reset();
                }

                frame.bytes = 0;
                --frameCount;
                frameHead = frameHead + 1 == limits.frames ? 0 : frameHead + 1;
            }
        }

        trimEmpty();
    }

    /** Fund a complete acknowledgement before changing ring positions, borrowed offers or owning Frames.
     * @param prefix Raw logical source prefix, including withdrawn rows.
     * @param work Caller credits; a refusal preserves all source ownership and prepared metadata.
     */
    void preflightAcknowledge(std::size_t prefix, StreamWork &work) const {
        debit(prefix, work.visits);

        for (std::size_t offset = 0, slot = 0; offset < prefix;) {
            const auto &item = items[index(slot)];
            const auto count = std::min(item.count, prefix - offset);
            const auto next = slot + metadataStep(item);
            const bool last =
                count == item.count && (offset + count == itemCount || items[index(next)].frame != item.frame);

            if (last) {
                debit(1, work.visits);
                debit(frames[item.frame].event->releaseBytes(), work.bytes);
            }

            offset += count;
            slot = next;
        }
    }

    /** Reserve all discard traversal and event disposal before changing the queue.
     * @param work Caller credits; failures leave every owner and offer unchanged.
     */
    void preflightDiscard(StreamWork &work) const {
        debit(itemCount, work.visits);
        debit(frameCount, work.visits);

        for (std::size_t i = 0, slot = frameHead; i < frameCount; ++i) {
            debit(frames[slot].event->releaseBytes(), work.bytes);
            slot = slot + 1 == limits.frames ? 0 : slot + 1;
        }
    }

    /** Commit a fully prepaid discard without allocating or invoking user code.
     * @return Actual selected records removed; the epoch pin remains unchanged.
     */
    std::size_t discardItems() noexcept {
        const auto count = itemCount;

        removeFront(itemCount);

        invalidate();
        accumulate(counts.discarded, count, counts.saturated);

        return count;
    }
};

StreamCollector::StreamCollector(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {
}

StreamCollector::StreamCollector(StreamCollector &&other) noexcept : impl_(std::move(other.impl_)) {
    if (impl_ && impl_->offer == Impl::OfferKind::BATCH) {
        impl_->invalidate();
    }
}

StreamCollector &StreamCollector::operator=(StreamCollector &&other) noexcept {
    if (this != &other) {
        impl_ = std::move(other.impl_);

        if (impl_ && impl_->offer == Impl::OfferKind::BATCH) {
            impl_->invalidate();
        }
    }

    return *this;
}

StreamCollector::~StreamCollector() = default;

std::expected<StreamCollector, StreamError>
detail::StreamReplaceAccess::createBytes(const NativeFamilyCatalog &catalog, const NativeCollectorDomains &domains,
                                         core::SubscriptionSelectorPolicy policy, StreamWork &work,
                                         core::detail::RecordBlockError *pressure) {
    using Impl = StreamCollector::Impl;

    try {
        debit(1, work.operations);

        if (!catalog.origin.schema || !catalog.input || !validNativeCollectorDomains(domains)) {
            return std::unexpected(Error::INVALID_BYTE_CONFIGURATION);
        }

        const auto fixed = sum(sizeof(Impl), sizeof(Impl::Native));
        core::detail::RecordByteReservation base;
        detail::NativeFramePin catalogPin;
        catalogPin = detail::pinNativeCatalog(domains, &catalogPin, catalog, fixed, base, work.visits, work.bytes);
        const auto indexBytes = core::detail::SubscriptionStateAccess::emptyIndexBytes(*catalog.origin.schema);

        if (!indexBytes) {
            return std::unexpected(Error::INVALID_BYTE_CONFIGURATION);
        }

        debit(catalog.origin.schema->records().size(), work.visits);
        debit(*indexBytes, work.bytes);
        auto desired = core::detail::SubscriptionStateAccess::createFunded(
            *catalog.origin.schema, core::SubscriptionFamily::STREAM, policy, domains.index, pressure);

        if (!desired) {
            return std::unexpected(desired.error() == core::SubscriptionError::ALLOCATION_FAILURE
                                       ? Error::ALLOCATION_FAILURE
                                       : Error::RESOURCE_LIMIT);
        }

        debit(fixed, work.bytes);
        auto native = std::make_unique<Impl::Native>();
        native->domains = domains;
        native->schema = catalog.origin.schema;
        StreamLimits limits{};
        limits.resourcePolicy.emplace();
        limits.residentBytes = domains.resident->capacity;
        limits.stagedBytes = domains.payload->capacity;
        auto impl = std::unique_ptr<Impl>(new Impl(std::move(*desired), limits, {}, {}, fixed));
        impl->native = std::move(native);
        impl->native->base = std::move(base);
        catalogPin.adoptGeneration(impl.get());
        impl->native->catalog = std::move(catalogPin);

        return StreamCollector(std::move(impl));
    } catch (const detail::NativeFrameWorkLimit &) {
        return std::unexpected(Error::WORK_LIMIT);
    } catch (core::detail::RecordBlockError error) {
        if (pressure) {
            *pressure = error;
        }

        return std::unexpected(Error::RESOURCE_LIMIT);
    } catch (const std::bad_alloc &) {
        return std::unexpected(Error::ALLOCATION_FAILURE);
    } catch (Error error) {
        return std::unexpected(error);
    }
}

std::expected<StreamCollector, StreamError> StreamCollector::create(core::SubscriptionState &&desired,
                                                                    StreamLimits limits, StreamWork &work) {
    try {
        debit(1, work.operations);

        if (desired.family() != core::SubscriptionFamily::STREAM) {
            throw Error::INVALID_FAMILY;
        }

        debit(desired.entries().size(), work.visits);
        core::SubscriptionWork validation{1, desired.entries().size(), 0};

        if (!desired.add({}, validation)) {
            throw Error::INVALID_FAMILY;
        }

        if (limits.resourcePolicy) {
            if (limits.frames)
                throw Error::BYTE_POLICY_FRAMES_CONFLICT;

            if (limits.records)
                throw Error::BYTE_POLICY_RECORDS_CONFLICT;

            // Reserve whole-event capacity independently; only the remaining region funds metadata arrays.
            const auto reserved = sum(sizeof(Impl), limits.stagedBytes);
            const auto slotBytes = sum(sizeof(Impl::Frame), sizeof(Impl::Item));

            if (!limits.stagedBytes || reserved > limits.residentBytes || limits.residentBytes - reserved < slotBytes)
                throw Error::INVALID_BYTE_CONFIGURATION;

            limits.frames = limits.records = (limits.residentBytes - reserved) / slotBytes;
        }

        const auto bytes = sum(sizeof(Impl), sum(product(limits.frames, sizeof(Impl::Frame)),
                                                 product(limits.records, sizeof(Impl::Item))));

        if (bytes > limits.residentBytes) {
            throw Error::RESOURCE_LIMIT;
        }

        debit(limits.frames, work.visits);
        debit(limits.records, work.visits);
        debit(bytes, work.bytes);
        auto frames = metadataArray<Impl::Frame>(limits.frames, limits.resourcePolicy.has_value());
        auto items = metadataArray<Impl::Item>(limits.records, limits.resourcePolicy.has_value());

        auto impl =
            std::unique_ptr<Impl>(new Impl(std::move(desired), limits, std::move(frames), std::move(items), bytes));

        return StreamCollector(std::move(impl));
    } catch (Error error) {
        return std::unexpected(error);
    } catch (const std::bad_alloc &) {
        return std::unexpected(Error::ALLOCATION_FAILURE);
    }
}

std::expected<core::SubscriptionChange, core::SubscriptionError>
StreamCollector::add(std::span<const core::SubscriptionRequest> requests, core::SubscriptionWork &work) {
    if (!impl_ || impl_->diagnostic.error) {
        return std::unexpected(core::SubscriptionError::INVALID_STATE);
    }

    const auto result = impl_->desired.add(requests, work);

    if (result && result->changed) {
        impl_->invalidate();
    }

    return result;
}

std::expected<core::SubscriptionChange, core::SubscriptionError>
StreamCollector::remove(std::span<const core::SubscriptionKey> keys, core::SubscriptionWork &work) {
    if (!impl_) {
        return std::unexpected(core::SubscriptionError::INVALID_STATE);
    }

    const auto result = impl_->desired.remove(keys, work);

    if (result && result->changed) {
        impl_->invalidate();
    }

    return result;
}

std::expected<core::SubscriptionChange, core::SubscriptionError>
StreamCollector::replace(std::span<const core::SubscriptionRequest> requests, core::SubscriptionWork &work) {
    if (!impl_ || impl_->diagnostic.error) {
        return std::unexpected(core::SubscriptionError::INVALID_STATE);
    }

    const auto result = impl_->desired.replace(requests, work);

    if (result && result->changed) {
        impl_->invalidate();
    }

    return result;
}

std::expected<detail::StreamReplaceAccess::Candidate, core::SubscriptionError>
detail::StreamReplaceAccess::prepare(StreamCollector &owner, std::span<const core::SubscriptionRequest> requests,
                                     core::SubscriptionWork &work, core::detail::RecordBlockError *pressure,
                                     std::size_t intrinsicSiblingBytes) {
    if (!owner.impl_ || owner.impl_->diagnostic.error)
        return std::unexpected(core::SubscriptionError::INVALID_STATE);

    return core::detail::SubscriptionStateAccess::prepareReplace(owner.impl_->desired, requests, work, pressure,
                                                                 intrinsicSiblingBytes);
}

std::expected<core::SubscriptionChange, core::SubscriptionError>
detail::StreamReplaceAccess::commit(StreamCollector &owner, Candidate candidate) noexcept {
    if (!owner.impl_ || owner.impl_->diagnostic.error)
        return std::unexpected(core::SubscriptionError::INVALID_STATE);

    const auto result =
        core::detail::SubscriptionStateAccess::commitReplace(owner.impl_->desired, std::move(candidate));

    if (result && result->changed)
        owner.impl_->invalidate();

    return result;
}

std::expected<core::SubscriptionChange, core::SubscriptionError> StreamCollector::clear(core::SubscriptionWork &work) {
    if (!impl_) {
        return std::unexpected(core::SubscriptionError::INVALID_STATE);
    }

    const auto result = impl_->desired.clear(work);

    if (result && result->changed) {
        impl_->invalidate();
    }

    return result;
}

std::expected<StreamStage, StreamError> StreamCollector::stage(protocol::LiveEvent &&event, StreamWork &work) {
    return detail::StreamReplaceAccess::stage(*this, std::move(event), work);
}

std::expected<StreamStage, StreamError> detail::StreamReplaceAccess::stage(StreamCollector &owner,
                                                                           protocol::LiveEvent &&event,
                                                                           StreamWork &work,
                                                                           core::detail::RecordBlockError *pressure) {
    using Impl = StreamCollector::Impl;
    auto *impl_ = owner.impl_.get();

    try {
        debit(1, work.operations);

        if (!impl_ || impl_->diagnostic.error) {
            throw Error::INVALID_STATE;
        }

        if (event.kind() != protocol::LiveEventKind::DATA || event.messageType() != STREAM_DATA) {
            throw Error::INVALID_EVENT;
        }

        const auto identity = event.snapshot().identity();

        if (impl_->pinned && !impl_->epoch.sameEpoch(identity)) {
            throw Error::INVALID_EPOCH;
        }

        std::size_t selected = 0;
        const auto rows = protocol::detail::SharedRecordAccess::rows(event);
        const bool sharedInput = protocol::detail::SharedRecordAccess::hasSharedRecords(event);
        bool homogeneous = sharedInput && !rows.records.empty();
        bool previousRequested = false;

        if (homogeneous) {
            const auto &first = rows.records.front();

            for (const auto &record : rows.records) {
                debit(1, work.visits);
                debit(record.symbol.size(), work.textUnits);

                if (!rows.sameRecord(record, first) || record.symbol != first.symbol) {
                    homogeneous = false;

                    break;
                }
            }
        }

        // Reserve both matching passes before writing any free ring slot or transferring ownership.
        for (const auto &record : rows.records) {
            debit(1, work.visits);

            if (impl_->desired.selectorPolicy() != core::SubscriptionSelectorPolicy::EXACT_ONLY) {
                // Canonical validation and two captured-choice retain/release passes precede all writes.
                debit(8, work.visits);
                debit(7, work.textUnits);

                if (!encoding::isCanonicalPentaSymbol(record.symbol, record.cipher)) {
                    throw Error::UNSUPPORTED_SYMBOL_DOMAIN;
                }
            }

            bool requested = false;

            if (homogeneous && &record != rows.records.data()) {
                requested = previousRequested;
            } else
                for (const auto &entry : impl_->desired.entries()) {
                    debit(2, work.visits);
                    debit(record.symbol.size(), work.textUnits);
                    debit(entry.key.symbol.size(), work.textUnits);
                    debit(record.symbol.size(), work.textUnits);
                    debit(entry.key.symbol.size(), work.textUnits);

                    if (rows.matches(record, entry.key.context) &&
                        (entry.key.selector == core::SubscriptionSelectorKind::ALL ||
                         entry.key.symbol == record.symbol)) {
                        requested = true;
                    }
                }

            if (requested) {
                ++selected;
            }

            previousRequested = requested;
        }

        const auto ignored = rows.records.size() - selected;
        const auto revision = impl_->desired.revision();

        if (selected == 0) {
            accumulate(impl_->counts.ignored, ignored, impl_->counts.saturated);

            return StreamStage{0, ignored, revision};
        }

        const auto bytes = event.residentBytes();

        const auto metadataNeeded = impl_->limits.resourcePolicy && homogeneous ? std::size_t{1} : selected;
        const auto nextRows = sum(impl_->itemCount, selected);
        const auto nextBytes = sum(impl_->stagedBytes, bytes);

        if (!impl_->native && (impl_->frameCount == impl_->limits.frames ||
                               metadataNeeded > impl_->limits.records - impl_->metadataUsed ||
                               bytes > impl_->limits.stagedBytes - impl_->stagedBytes ||
                               bytes > impl_->limits.residentBytes - impl_->fixedBytes - impl_->stagedBytes)) {
            impl_->diagnostic = {Error::RESOURCE_LIMIT, impl_->itemCount, selected};
            impl_->invalidate();

            throw Error::RESOURCE_LIMIT;
        }

        bool sharedRange = false;

        if (homogeneous) {
            debit(selected, work.visits);
            const auto payloads = protocol::detail::SharedRecordAccess::payloads(event, rows.records);
            sharedRange = std::ranges::all_of(payloads, [](const auto &payload) {
                return bool(payload);
            });
        }

        Impl::Growth growth;

        if (impl_->native) {
            growth.prepare(*impl_, event, identity, metadataNeeded, work);
            growth.publish(*impl_);
        }

        const auto frameSuffix = impl_->limits.frames - impl_->frameHead;
        const auto frameIndex =
            impl_->frameCount < frameSuffix ? impl_->frameHead + impl_->frameCount : impl_->frameCount - frameSuffix;
        std::size_t offset = impl_->metadataUsed;

        if (homogeneous) {
            auto &item = impl_->items[impl_->index(offset)];
            item = {rows.records.data(), *impl_->match(rows, rows.records.front()), revision, frameIndex, selected};
        } else
            for (const auto &record : rows.records) {
                if (const auto membership = impl_->match(rows, record)) {
                    auto &item = impl_->items[impl_->index(offset++)];
                    item.record = &record;
                    item.membership = *membership;
                    item.revision = revision;
                    item.frame = frameIndex;
                    item.count = 1;
                }
            }

        auto &frame = impl_->frames[frameIndex];
        frame.sharedRange = sharedRange;
        frame.event.emplace(std::move(event));
        frame.remaining = selected;
        frame.bytes = bytes;

        if (impl_->native) {
            impl_->native->pins[frameIndex] = std::move(growth.incoming.frame);
        }

        impl_->itemCount = nextRows;
        impl_->metadataUsed += metadataNeeded;
        ++impl_->frameCount;
        impl_->stagedBytes = nextBytes;
        impl_->invalidate();

        if (!impl_->pinned) {
            impl_->epoch = identity;
            impl_->pinned = true;

            if (impl_->native) {
                impl_->native->epoch = std::move(growth.incoming.epoch);
            }
        }

        accumulate(impl_->counts.staged, selected, impl_->counts.saturated);
        accumulate(impl_->counts.ignored, ignored, impl_->counts.saturated);

        return StreamStage{selected, ignored, revision};
    } catch (Error error) {
        return std::unexpected(error);
    } catch (const detail::NativeFrameWorkLimit &) {
        return std::unexpected(Error::WORK_LIMIT);
    } catch (core::detail::RecordBlockError error) {
        if (pressure) {
            *pressure = error;
        }

        return std::unexpected(Error::RESOURCE_LIMIT);
    } catch (const std::bad_alloc &) {
        return std::unexpected(Error::ALLOCATION_FAILURE);
    }
}

std::expected<std::optional<StreamDelivery>, StreamError> StreamCollector::front(StreamWork &work) {
    try {
        debit(1, work.operations);

        if (!impl_ || impl_->diagnostic.error) {
            throw Error::INVALID_STATE;
        }

        std::size_t withdrawn = 0;

        for (std::size_t metadata = 0; withdrawn < impl_->itemCount;) {
            const auto &item = impl_->items[impl_->index(metadata)];
            debit(1, work.visits);
            debit(impl_->desired.entries().size(), work.visits);

            if (impl_->desired.selectorPolicy() == core::SubscriptionSelectorPolicy::CANONICAL_STREAM_ALL_V1) {
                debit(impl_->desired.entries().size(), work.visits);
            }

            if (impl_->desired.isCurrent(item.membership)) {
                break;
            }

            const auto next = metadata + impl_->metadataStep(item);
            const bool last =
                withdrawn + item.count == impl_->itemCount || impl_->items[impl_->index(next)].frame != item.frame;

            if (last) {
                debit(1, work.visits);
                debit(impl_->frames[item.frame].event->releaseBytes(), work.bytes);
            }

            withdrawn += item.count;
            metadata = next;
        }

        impl_->removeFront(withdrawn);

        accumulate(impl_->counts.withdrawn, withdrawn, impl_->counts.saturated);
        impl_->invalidate();
        impl_->offer = impl_->itemCount != 0 ? Impl::OfferKind::SINGLE : Impl::OfferKind::NONE;

        if (impl_->offer != Impl::OfferKind::SINGLE) {
            return std::optional<StreamDelivery>{};
        }

        const auto &item = impl_->items[impl_->itemHead];

        return std::optional<StreamDelivery>{impl_->delivery(item)};
    } catch (Error error) {
        return std::unexpected(error);
    }
}

std::expected<void, StreamError> StreamCollector::pop(StreamWork &work) {
    try {
        debit(1, work.operations);

        if (!impl_ || impl_->diagnostic.error) {
            throw Error::INVALID_STATE;
        }

        if (impl_->offer != Impl::OfferKind::SINGLE) {
            throw Error::NO_OFFER;
        }

        debit(1, work.visits);
        const auto &frame = impl_->frames[impl_->items[impl_->itemHead].frame];

        if (frame.remaining == 1) {
            debit(1, work.visits);
            debit(frame.event->releaseBytes(), work.bytes);
        }

        impl_->removeFront();
        impl_->invalidate();
        accumulate(impl_->counts.delivered, 1, impl_->counts.saturated);

        return {};
    } catch (Error error) {
        return std::unexpected(error);
    }
}

std::expected<void, StreamError>
detail::StreamReplaceAccess::inspectPrefix(const StreamCollector &owner, std::size_t maximum, void *context,
                                           void (*visit)(void *, const protocol::LiveRecordView &), StreamWork &work) {
    try {
        debit(1, work.operations);

        if (!owner.impl_ || owner.impl_->diagnostic.error || !visit) {
            throw Error::INVALID_STATE;
        }

        const auto &state = *owner.impl_;
        std::size_t selected = 0;

        for (std::size_t offset = 0, slot = 0; offset < state.itemCount && selected < maximum;) {
            const auto &item = state.items[state.index(slot)];
            debit(sum(1, state.desired.entries().size()), work.visits);

            if (state.desired.isCurrent(item.membership)) {
                const auto count = std::min(item.count, maximum - selected);
                debit(count, work.visits);

                for (std::size_t i = 0; i < count; ++i) {
                    visit(context, item.record[i]);
                }

                selected += count;
            }

            offset += item.count;
            slot += state.metadataStep(item);
        }

        return {};
    } catch (Error error) {
        return std::unexpected(error);
    }
}

std::expected<std::span<const StreamDelivery>, StreamError>
StreamCollector::prepareBatch(std::span<StreamDelivery> storage, StreamWork &work) {
    try {
        debit(1, work.operations);

        if (!impl_ || impl_->diagnostic.error) {
            throw Error::INVALID_STATE;
        }

        std::size_t prefix = 0;
        std::size_t selected = 0;
        std::size_t metadata = 0;

        while (prefix < impl_->itemCount && selected < storage.size()) {
            debit(2, work.visits);
            debit(impl_->desired.entries().size(), work.visits);

            if (impl_->desired.selectorPolicy() == core::SubscriptionSelectorPolicy::CANONICAL_STREAM_ALL_V1) {
                debit(impl_->desired.entries().size(), work.visits);
            }

            debit(impl_->desired.entries().size(), work.visits);

            if (impl_->desired.selectorPolicy() == core::SubscriptionSelectorPolicy::CANONICAL_STREAM_ALL_V1) {
                debit(impl_->desired.entries().size(), work.visits);
            }

            const auto &item = impl_->items[impl_->index(metadata)];

            if (impl_->desired.isCurrent(item.membership)) {
                const auto count = std::min(item.count, storage.size() - selected);
                selected += count;
                prefix += count;
            } else {
                prefix += item.count;
            }

            metadata += impl_->metadataStep(item);
        }

        // Overwriting caller slots releases only fixed immutable core identities, never live owners.
        debit(selected, work.visits);
        debit(selected, work.visits);
        std::size_t output = 0;

        for (std::size_t offset = 0, slot = 0; offset < prefix;) {
            const auto &item = impl_->items[impl_->index(slot)];
            const auto count = std::min(item.count, prefix - offset);

            if (impl_->desired.isCurrent(item.membership)) {
                for (std::size_t i = 0; i < count; ++i) {
                    storage[output++] = impl_->delivery(item, i);
                }
            }

            offset += count;
            slot += impl_->metadataStep(item);
        }

        impl_->invalidate();
        impl_->offer = Impl::OfferKind::BATCH;
        impl_->batchPrefix = prefix;
        impl_->batchSelected = selected;

        return std::span<const StreamDelivery>(storage.data(), selected);
    } catch (Error error) {
        return std::unexpected(error);
    }
}

std::expected<std::optional<detail::StreamRangeDelivery>, StreamError>
detail::StreamRetentionAccess::prepareRange(StreamCollector &collector, std::size_t maximum, StreamWork &work) {
    try {
        auto &state = *collector.impl_;

        if (state.diagnostic.error || !state.itemCount || !maximum)
            return std::optional<StreamRangeDelivery>{};

        const auto &item = state.items[state.itemHead];
        const auto count = std::min(item.count, maximum);
        const auto &event = *state.frames[item.frame].event;

        if (!state.frames[item.frame].sharedRange)
            return std::optional<StreamRangeDelivery>{};

        debit(1, work.operations);
        debit(product(state.desired.entries().size(), 2), work.visits);

        if (!state.desired.isCurrent(item.membership))
            return std::optional<StreamRangeDelivery>{};

        state.invalidate();
        state.offer = StreamCollector::Impl::OfferKind::BATCH;
        state.batchPrefix = count;
        state.batchSelected = count;

        const auto rows = protocol::detail::SharedRecordAccess::rows(event);

        return std::optional<StreamRangeDelivery>{
            {{item.record, count},
             protocol::detail::SharedRecordAccess::payloads(event, {item.record, count}),
             item.revision,
             event.snapshot().identity().generation(),
             rows.schema ? rows.schema->recordContext(item.record->localId) : item.record->context}};
    } catch (Error error) {
        return std::unexpected(error);
    }
}

void detail::StreamRetentionAccess::retainPrepared(
    const StreamCollector &collector, std::span<const StreamDelivery> offers,
    std::span<std::shared_ptr<const core::detail::SharedRecordPayload>> storage) noexcept {
    const auto &state = *collector.impl_;
    std::size_t output = 0;

    for (std::size_t offset = 0, slot = 0; offset < state.batchPrefix && output < offers.size();) {
        const auto &item = state.items[state.index(slot)];

        for (std::size_t i = 0; i < item.count && output < offers.size(); ++i) {
            if (item.record + i == offers[output].record)
                storage[output++] =
                    protocol::detail::SharedRecordAccess::retain(*state.frames[item.frame].event, item.record[i]);
        }

        offset += item.count;
        slot += state.metadataStep(item);
    }
}

std::expected<StreamAcknowledged, StreamError> StreamCollector::acknowledgeBatch(StreamWork &work) {
    try {
        debit(1, work.operations);

        if (!impl_ || impl_->diagnostic.error) {
            throw Error::INVALID_STATE;
        }

        if (impl_->offer != Impl::OfferKind::BATCH) {
            throw Error::NO_OFFER;
        }

        impl_->preflightAcknowledge(impl_->batchPrefix, work);

        const auto selected = impl_->batchSelected;
        const auto withdrawn = impl_->batchPrefix - selected;
        const auto prefix = impl_->batchPrefix;

        impl_->removeFront(prefix);

        impl_->invalidate();
        accumulate(impl_->counts.delivered, selected, impl_->counts.saturated);
        accumulate(impl_->counts.withdrawn, withdrawn, impl_->counts.saturated);

        return StreamAcknowledged{selected, withdrawn};
    } catch (Error error) {
        return std::unexpected(error);
    }
}

std::expected<StreamAcknowledged, StreamError>
detail::StreamRetentionAccess::acknowledgePreparedPrefix(StreamCollector &collector, std::size_t eligibleRows,
                                                         StreamWork &work) {
    try {
        debit(1, work.operations);

        if (!collector.impl_ || collector.impl_->diagnostic.error || !collector.impl_->limits.resourcePolicy)
            throw Error::INVALID_STATE;

        auto &state = *collector.impl_;

        if (state.offer != StreamCollector::Impl::OfferKind::BATCH)
            throw Error::NO_OFFER;

        if (eligibleRows > state.batchSelected)
            throw Error::INVALID_STATE;

        std::size_t prefix = 0;

        if (eligibleRows == state.batchSelected) {
            // This also consumes an all-withdrawn prepared offer and the final trailing withdrawn cells.
            prefix = state.batchPrefix;
        } else {
            std::size_t selected = 0;

            for (std::size_t slot = 0; prefix < state.batchPrefix;) {
                const auto &item = state.items[state.index(slot)];
                debit(1, work.visits);
                debit(product(state.desired.entries().size(), 2), work.visits);

                if (state.desired.isCurrent(item.membership)) {
                    if (selected == eligibleRows)
                        break;

                    const auto count = std::min(item.count, eligibleRows - selected);
                    prefix += count;
                    selected += count;

                    if (count != item.count)
                        break;
                } else {
                    prefix += std::min(item.count, state.batchPrefix - prefix);
                }

                slot += state.metadataStep(item);
            }
        }

        state.preflightAcknowledge(prefix, work);
        const auto suffix = state.batchPrefix - prefix;
        const auto remainingSelected = state.batchSelected - eligibleRows;
        const auto withdrawn = prefix - eligibleRows;
        state.removeFront(prefix);
        accumulate(state.counts.delivered, eligibleRows, state.counts.saturated);
        accumulate(state.counts.withdrawn, withdrawn, state.counts.saturated);

        // No source record or Frame pointer is inspected after the possibly final owning release.
        state.batchPrefix = suffix;
        state.batchSelected = remainingSelected;
        state.offer = suffix ? StreamCollector::Impl::OfferKind::BATCH : StreamCollector::Impl::OfferKind::NONE;

        return StreamAcknowledged{eligibleRows, withdrawn};
    } catch (Error error) {
        return std::unexpected(error);
    }
}

std::expected<std::size_t, StreamError> StreamCollector::discard(StreamWork &work) {
    try {
        debit(1, work.operations);

        if (!impl_) {
            throw Error::INVALID_STATE;
        }

        impl_->preflightDiscard(work);

        return impl_->discardItems();
    } catch (Error error) {
        return std::unexpected(error);
    }
}

std::expected<StreamReset, StreamError> StreamCollector::resetSource(StreamWork &work) {
    try {
        debit(1, work.operations);

        if (!impl_ || impl_->diagnostic.error || impl_->resetSequence == std::numeric_limits<std::uint64_t>::max()) {
            throw Error::INVALID_STATE;
        }

        debit(impl_->epoch.releaseBytes(), work.bytes);
        impl_->preflightDiscard(work);

        const auto discarded = impl_->discardItems();

        if (impl_->native) {
            impl_->native->epoch.releaseIdentity(impl_->epoch);
        } else {
            impl_->epoch = {};
        }

        impl_->pinned = false;
        ++impl_->resetSequence;

        return StreamReset{impl_->resetSequence, discarded, impl_->counts.saturated, true};
    } catch (Error error) {
        return std::unexpected(error);
    }
}

const core::SubscriptionState *StreamCollector::desired() const noexcept {
    return impl_ ? &impl_->desired : nullptr;
}

std::size_t StreamCollector::queuedRecords() const noexcept {
    return impl_ ? impl_->itemCount : 0;
}

std::size_t StreamCollector::residentBytes() const noexcept {
    return impl_ ? impl_->fixedBytes + impl_->stagedBytes : 0;
}

std::size_t StreamCollector::stagedBytes() const noexcept {
    return impl_ ? impl_->stagedBytes : 0;
}

StreamCounts StreamCollector::counts() const noexcept {
    return impl_ ? impl_->counts : StreamCounts{};
}

StreamDiagnostic StreamCollector::diagnostic() const noexcept {
    return impl_ ? impl_->diagnostic : StreamDiagnostic{};
}

StreamCapacity StreamCollector::capacity() const noexcept {
    if (!impl_)
        return {};

    const auto &limits = impl_->limits;

    if (impl_->native) {
        return {true,
                limits.residentBytes,
                impl_->native->base.size(),
                limits.residentBytes - impl_->native->base.size(),
                impl_->native->axes.size(),
                limits.stagedBytes,
                limits.frames,
                limits.records};
    }

    const auto backing = impl_->fixedBytes - sizeof(Impl);
    const auto metadata = limits.resourcePolicy ? limits.residentBytes - sizeof(Impl) - limits.stagedBytes : backing;
    const auto staged = std::min(limits.stagedBytes, limits.residentBytes - impl_->fixedBytes);

    return {limits.resourcePolicy.has_value(),
            limits.residentBytes,
            sizeof(Impl),
            metadata,
            backing,
            staged,
            limits.frames,
            limits.records};
}

} // namespace org::ttldtor::qdcxx::collectors
