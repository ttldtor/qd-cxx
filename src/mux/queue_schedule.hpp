// Copyright (c) 2026 ttldtor.
// SPDX-License-Identifier: BSL-1.0
#pragma once

#include "publisher_stream_batch.hpp"
#include "qd/mux/queue.hpp"
#include "queue_retention.hpp"
#include <utility>

namespace org::ttldtor::qdcxx::mux::detail {
/** Three independent owner-turn axes shared with typed projection. */
struct QueuePreOfferWork {
    std::size_t visits, textUnits, bytes;
};

/** Non-retainable prospective selection. Pins and all borrowed values expire after prepare/commit.
 * Complete record graphs remain paid in the queue; a generic retention adapter must separately reserve
 * backingBytes() in its own grant before commit. Typed-only preparation exposes no generic retain operation.
 */
class QueuePreOfferSelection {
    friend class mux::MuxQueue;
    const QueueBatch *batch_;
    std::size_t size_;
    std::size_t backingBytes_;

    std::size_t fifoRows_, fifoSlots_;
    std::size_t originalSize_, ranges_, lastRangeRows_;
    QueuePreOfferWork turnStart_;

    QueuePreOfferSelection(const QueueBatch &batch, std::size_t size, std::size_t bytes, std::size_t fifoRows,
                           std::size_t fifoSlots, QueuePreOfferWork turnStart, std::size_t originalSize = 0,
                           std::size_t ranges = SIZE_MAX, std::size_t lastRangeRows = SIZE_MAX) noexcept
        : batch_(&batch), size_(size), backingBytes_(bytes), fifoRows_(fifoRows), fifoSlots_(fifoSlots),
          originalSize_(originalSize ? originalSize : size), ranges_(ranges), lastRangeRows_(lastRangeRows),
          turnStart_(turnStart) {
    }

    public:
    QueuePreOfferSelection(const QueuePreOfferSelection &) = delete;
    QueuePreOfferSelection &operator=(const QueuePreOfferSelection &) = delete;
    /** @return Ordinary selected views, empty for compact publisher delivery. */
    [[nodiscard]] std::span<const MuxRecordView> records() const noexcept;

    /** @return Selected physical rows across ordinary views or compact ranges. */
    [[nodiscard]] std::size_t size() const noexcept {
        return size_;
    }

    /** @return Complete transitive selected graph and composite allocator requests, shared backing once. */
    [[nodiscard]] std::size_t backingBytes() const noexcept {
        return backingBytes_;
    }

    /** Upper bound for the one rebuild after accepting a positive short prefix. Querying never debits work.
     * A full or empty response needs no rebuild. An invalid or unrepresentable prefix has no allowance.
     */
    [[nodiscard]] std::optional<QueuePreOfferWork> resealWork(std::size_t rows) const noexcept;

    /** Credits entering this owner progress call, before selecting the candidate. */
    [[nodiscard]] QueuePreOfferWork turnStart() const noexcept {
        return turnStart_;
    }

    /** @return Compact range count; ordinary selections expose only records(). */
    [[nodiscard]] std::size_t rangeCount() const noexcept;
    /** @param index Valid compact range position. @return Prospective FIFO range, without logical ownership. */
    [[nodiscard]] PublisherStreamRange range(std::size_t index) const noexcept;
    /** @return Applied facade revision for this selection, absent for an unobserved registration. */
    [[nodiscard]] std::optional<std::uint64_t> appliedDesiredRevision() const noexcept;
    /** @return Exact queue epoch captured in this nonempty selection. */
    [[nodiscard]] QueueIdentity epoch() const noexcept;
};

/** Stack-only no-fail consume operation. A second consume returns false without touching the FIFO.
 * The adapter may invoke it only while its SDK fence locks are held; it cannot save or copy the token.
 */
class QueuePreOfferCommit {
    friend class mux::MuxQueue;
    void *context_;
    bool (*consume_)(void *) noexcept;
    bool consumed_ = false;

    QueuePreOfferCommit(void *context, bool (*consume)(void *) noexcept) noexcept
        : context_(context), consume_(consume) {
    }

    public:
    QueuePreOfferCommit(const QueuePreOfferCommit &) = delete;
    QueuePreOfferCommit &operator=(const QueuePreOfferCommit &) = delete;

    /** @return True only for the first successful consumption; false also means a queue fence refused. */
    [[nodiscard]] bool consume() noexcept {
        if (!consume_) {
            return false;
        }

        const auto consume = std::exchange(consume_, nullptr);
        consumed_ = consume(context_);

        return consumed_;
    }
};

/** Private adapter transaction. No application callback or host executor operation may occur here.
 * The supplied object and its captures must be prepaid by the owning adapter's grant before registration.
 * Its shared reference is part of the queue's measured fixed client storage.
 */
struct QueuePreOffer {
    virtual ~QueuePreOffer() = default;

    /** Return the detached generic-retention capability, when this generation exposes funded retain. */
    virtual const QueueRetention *retention() const noexcept {
        return nullptr;
    }

    /** Prepare a fully paid candidate with completion unarmed. False means temporary occupancy.
     * @param selection Exact borrowed selection, never retained by the preparer.
     * @param work Explicit caller turn; attempted work is not refunded.
     * @return Ready, temporary refusal, or typed work/allocation refusal. No FIFO/counter/host-post effects.
     */
    virtual std::expected<bool, QueueFailure> prepare(const QueuePreOfferSelection &selection, QueueWork &work) = 0;

    /** Prepare an exact prefix of selected physical rows, with all surviving projections of each row.
     * Return zero to retry without consuming. The default preserves whole-selection preparation.
     * A shorter accepted prefix is resealed by the owner before commit. A failed reseal calls abort().
     * @param selection Borrowed for this call only, including its record and range views.
     * @param work Explicit caller turn. Attempted work is not refunded.
     */
    virtual std::expected<std::size_t, QueueFailure> preparePrefix(const QueuePreOfferSelection &selection,
                                                                   QueueWork &work) {
        const auto ready = prepare(selection, work);

        if (!ready)
            return std::unexpected(ready.error());

        return *ready ? selection.size() : 0;
    }

    /** Revalidate SDK fences under endpoint-before-subscription locks, consume, then arm one completion.
     * @param token Stack-only no-fail commit. Return without consuming to refuse; after consuming, only arm.
     * No application callback or host post occurs until the later ordinary onBatch/onStreamRanges call.
     */
    virtual void commit(QueuePreOfferCommit &token) noexcept = 0;
    /** Discard an unarmed preparation. Never acknowledge, retire a completion, or subtract inFlight. */
    virtual void abort() noexcept = 0;
};

/** Actual private request geometry shared by client admission and publisher byte-profile construction. */
struct QueueClientStorageGeometry {
    std::size_t fixedControlBytes;     ///< Client, budget, port, contexts, mapping and complete command/result arrays.
    std::size_t dataSlotBytes;         ///< Paired record/selection/remaining/range arrays per physical FIFO position.
    std::size_t minimumRecordBytes;    ///< Lower bound for one independently queued physical representation.
    std::size_t recordControlBytes;    ///< Complete ordinary record/control request.
    std::size_t streamRunControlBytes; ///< Complete shared run/control request.
    std::size_t batchControlBytes;     ///< Complete composite/control request.
    std::size_t recordViewBytes;       ///< One ordinary callback view, absent from the trusted compact path.
    std::size_t streamRangeBytes;      ///< One retained range entry.
    std::size_t streamRowBytes;        ///< One run row, independently of its retained payload.
};

/** Number of fair visits to each configured client slot before source admission can reopen. */
inline constexpr std::size_t QUEUE_PHASES = 5;

/** Scheduling observations that do not inspect producer command or completion slots. */
struct QueueScheduleClient {
    QueueClientState state;
    std::size_t recordOwners;
    std::size_t recordBytes;
    std::size_t queuedRecords;
};

/** Narrow observations for the serialized execution owner; never call concurrently with queue mutation.
 * Detached lease release may run concurrently; its record reservations remain atomic.
 */
struct QueueScheduleAccess {
    /** Observe this exact generic registration, including after terminal publication and queue destruction. */
    static RetentionRefusal retentionRefusal(const MuxHandle &handle) noexcept;
    /** Atomically register an ordinary consumer and its prepaid private transaction.
     * @param queue Serialized queue owner.
     * @param limits Existing finite client reservations.
     * @param consumer Ordinary callback owner.
     * @param preparation Prepaid pure transaction, or empty for ordinary dispatch.
     * @param work Remaining registration work.
     * @return Complete registration or original atomic open refusal; no hook is installed later.
     */
    static std::expected<MuxHandle, QueueFailure> openPrepared(MuxQueue &queue, ClientLimits limits,
                                                               const std::shared_ptr<MuxConsumer> &consumer,
                                                               const std::shared_ptr<QueuePreOffer> &preparation,
                                                               QueueWork &work);
    /** Install or clear one prepaid adapter hook using serialized owner access; refusal changes nothing.
     * @param queue Existing open owner, not executing any callback or pre-offer operation.
     * @param handle Exact current nonclosing registration.
     * @param preparation Prepaid adapter transaction, or empty for ordinary legacy dispatch.
     * @return Success or the existing invalid-state/client/reentrancy/closing diagnostic.
     */
    static std::expected<void, QueueFailure> setPreOffer(MuxQueue &queue, const MuxHandle &handle,
                                                         std::shared_ptr<QueuePreOffer> preparation) noexcept;
    /** Measure the same fixed/data geometry used by open, without a dummy registration or backing allocation. */
    static std::expected<QueueClientStorageGeometry, QueueFailure> clientStorageGeometry(std::size_t contexts,
                                                                                         std::size_t interestEntries,
                                                                                         const ClientLimits &limits,
                                                                                         bool stream) noexcept;
    /** Open the publisher's STREAM callback using the ordinary client limits and registration transaction.
     * @return A handle with compact delivery enabled, or the original open diagnostic.
     */
    static std::expected<MuxHandle, QueueFailure>
    openPublisherStream(MuxQueue &queue, ClientLimits limits, const std::shared_ptr<PublisherStreamConsumer> &consumer,
                        QueueWork &work);
    /** Reserve one immutable publisher binding in the detached context before opening clients.
     * @param queue Serialized queue with no active/retained generations or pending input.
     * @param binding Exact pure metadata owner, retained by every detached context lease.
     * @param bytes Complete modelled binding capacity, separate from payload windows.
     * @return Success or atomic invalid-state/capacity failure.
     */
    static std::expected<void, QueueFailure> bindPublicationSchema(MuxQueue &queue, std::shared_ptr<const void> binding,
                                                                   std::size_t bytes) noexcept;
    /** @return Unrouted source records, or zero for an empty owner. */
    [[nodiscard]] static std::size_t pendingRecords(const MuxQueue &queue) noexcept;
    /** Observe the actual STREAM collector without consulting the queue's cached pending count.
     * @param queue Serialized execution owner; no concurrent queue mutation is permitted.
     * @return Actual queued source rows, or zero for an empty/non-STREAM queue.
     */
    [[nodiscard]] static std::size_t streamQueuedRecords(const MuxQueue &queue) noexcept;
    /** @return Retained record owners, or zero for an empty queue owner. */
    [[nodiscard]] static std::size_t dataItems(const MuxQueue &queue) noexcept;
    /** @return Scheduling occupancy, or INVALID_STATE/INVALID_CLIENT for an empty owner/foreign handle. */
    [[nodiscard]] static std::expected<QueueScheduleClient, QueueFailure> client(const MuxQueue &queue,
                                                                                 const MuxHandle &handle) noexcept;
};
} // namespace org::ttldtor::qdcxx::mux::detail
