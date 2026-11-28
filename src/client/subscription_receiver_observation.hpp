// Copyright (c) 2026 ttldtor.
// SPDX-License-Identifier: BSL-1.0
#pragma once

#include "../events/candle_restore_plan.hpp"
#include "../mux/queue_schedule.hpp"
#include "qd/client/subscription_receiver.hpp"
#include "qd/collectors/ticker.hpp"
#include "receiver_grants.hpp"

namespace org::ttldtor::qdcxx::client::detail {

/** Pure prepaid transaction bound by the receiver to its exact owned immutable plan.
 * Neither the plan nor the selection may escape prepare. The adapter and all captures must already
 * be paid by the caller; this bridge does not price projections or grant generic retention.
 * Lifetime is retained through the registration and its selected callbacks, without a receiver owner cycle.
 */
struct ReceiverPreOffer {
    virtual ~ReceiverPreOffer() = default;
    /** Prepare without application callbacks or host operations.
     * @param plan Exact live receiver-owned plan, borrowed only for this call.
     * @param selection Exact prospective queue selection, borrowed only for this transaction.
     * @param work Explicit caller turn, consumed also on refusal.
     * @return Ready, temporary refusal, or the original typed queue refusal.
     */
    virtual std::expected<bool, mux::QueueFailure>
    prepare(const ReceiverPlan &plan, const mux::detail::QueuePreOfferSelection &selection, mux::QueueWork &work) = 0;

    virtual std::expected<std::size_t, mux::QueueFailure>
    preparePrefix(const ReceiverPlan &plan, const mux::detail::QueuePreOfferSelection &selection,
                  mux::QueueWork &work) {
        const auto ready = prepare(plan, selection, work);

        if (!ready)
            return std::unexpected(ready.error());

        return *ready ? selection.size() : 0;
    }

    /** Revalidate SDK fences, consume once, then arm only; no application callback or host operation.
     * @param token Borrowed stack-only consume operation, never retained.
     */
    virtual void commit(mux::detail::QueuePreOfferCommit &token) noexcept = 0;
    /** Release an unarmed preparation without acknowledging or retiring a callback. */
    virtual void abort() noexcept = 0;
};

/** Requested route, mapper and descriptor array backing for one validated binding.
 * @param schema Immutable schema for this native lane.
 * @param binding Selected binding, including its physical record ID and projection.
 * @return Checked allocator request bytes, excluding separately owned schema and shared controls.
 */
[[nodiscard]] std::size_t registrationRouteBytes(const core::LocalSchema &schema,
                                                 const PreparedSubscriptionBinding &binding);

/** Exact allocator request for the charged native adapter, including its shared control. */
[[nodiscard]] std::size_t registrationAdapterBytes(bool retains);

/** Prepare one receiver and optionally expose its plan while the exact queue registration stays alive.
 * @param queue Existing queue owner.
 * @param schema Exact immutable schema.
 * @param family Existing queue contract.
 * @param policy Existing selector profile.
 * @param bindings Bounded immutable typed routes.
 * @param consumer Callback owner.
 * @param receiverLimits Finite receiver reservations.
 * @param clientLimits Finite queue reservations.
 * @param receiverWork Remaining receiver work.
 * @param queueWork Remaining queue work.
 * @param observationPlan Optional output; borrowed only while the successful registration remains alive.
 * @param preparation Optional prepaid pure adapter, installed before registration publication.
 * @param admission Optional logical generation and exact per-attempt allocator evidence.
 * @return Successful handle or original atomic refusal.
 */
[[nodiscard]] std::expected<mux::MuxHandle, ReceiverFailure> openObservedSubscriptionReceiver(
    mux::MuxQueue &queue, const core::LocalSchema &schema, core::SubscriptionFamily family,
    core::SubscriptionSelectorPolicy policy, std::span<const PreparedSubscriptionBinding> bindings,
    const std::shared_ptr<SubscriptionConsumer> &consumer, ReceiverLimits receiverLimits,
    mux::ClientLimits clientLimits, ReceiverWork &receiverWork, mux::QueueWork &queueWork,
    const ReceiverPlan **observationPlan, const std::shared_ptr<ReceiverPreOffer> &preparation = {},
    ReceiverGrantOpen *admission = nullptr);

/** Prepare all selected delegates of one exact prospective queue record without callback or host post.
 * @param plan Exact independently owned adapter plan, live throughout this operation.
 * @param record Prospective selected view, preserving its queue epoch, desired revision and projection mask.
 * @param work Finite aggregate conversion/copy credits, consumed on refusal before output allocation.
 * @return Complete owning fixed group or typed refusal. No generic source backing escapes.
 * The caller prepays callback output storage and revalidates its epoch/desired/listener/close fences
 * in the no-fail queue commit before arming a completion; successful projection alone grants no delivery.
 */
[[nodiscard]] std::expected<SubscriptionProjectionGroup, ReceiverProjectionFailure>
projectReceiverRecord(const ReceiverPlan &plan, const mux::MuxRecordView &record, ReceiverProjectionWork &work);
/** Materialize the prospective row through its actual route with the same detached callback child supplied at
 * registration. Physical pressure remains distinguishable from public mapping and logical-work errors. Only a pre-offer
 * transaction may use this entry point.
 */
using FundedProjectionFailure = std::variant<ReceiverProjectionFailure, core::detail::RecordBlockError>;

struct ReceiverFieldPrice {
    std::size_t bytes = 0; ///< Final fields and detached Candle States in this physical row.
    std::size_t peak = 0;  ///< Maximum simultaneous field and scratch backing inside the row.
    std::size_t size = 0;  ///< Number of complete business events in the row.
};

[[nodiscard]] std::expected<ReceiverFieldPrice, FundedProjectionFailure>
priceReceiverRecord(const ReceiverPlan &plan, const mux::MuxRecordView &record, ReceiverProjectionWork &work,
                    const events::detail::CandleFunding &funding);
[[nodiscard]] std::expected<SubscriptionProjectionGroup, FundedProjectionFailure>
projectFundedReceiverRecord(const ReceiverPlan &plan, const mux::MuxRecordView &record, ReceiverProjectionWork &work,
                            const events::detail::CandleFunding &funding);
/** Project one actual owner-borrowed TICKER value through its already prepared native route.
 * @param plan Exact live adapter plan, borrowed only within the validated queue visitor.
 * @param value Current collector value, borrowed until the visitor returns.
 * @param work Finite conversion and prepared projection work; consumed on refusal.
 * @return Owning projection or typed refusal. No source pointer is retained.
 */
[[nodiscard]] std::expected<SubscriptionProjection, ReceiverProjectionFailure>
projectTickerLatest(const ReceiverPlan &plan, const collectors::TickerValue &value, ReceiverProjectionWork &work);

/** Project one retained HISTORY row with the already prepared native mapper.
 * @param plan Exact immutable adapter plan, borrowed for the call.
 * @param value Borrowed retained source row.
 * @param work Remaining aggregate result conversion and copy credits.
 * @return One owning value without delivery flags or typed refusal.
 */
[[nodiscard]] std::expected<SubscriptionProjection, ReceiverProjectionFailure>
projectHistoryRetained(const ReceiverPlan &plan, const collectors::HistoryRetainedRecord &value,
                       ReceiverProjectionWork &work);

} // namespace org::ttldtor::qdcxx::client::detail
