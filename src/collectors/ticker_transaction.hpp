// Copyright (c) 2026 ttldtor.
// SPDX-License-Identifier: BSL-1.0

#pragma once

#include "qd/collectors/ticker.hpp"

#include "../core/subscription_state_access.hpp"
#include "native_family_bytes.hpp"

namespace org::ttldtor::qdcxx::collectors {

/** Own a prepared desired replacement and reserve its collector's preflighted cache/order state. */
class TickerCollector::PreparedReplace {
    using CoreReplace = core::detail::SubscriptionStateAccess::PreparedReplace;

    TickerViewToken view_;
    std::optional<CoreReplace> desired_;
    std::size_t ordered_;

    friend class TickerCollector;
    friend struct detail::TickerCollectorAccess;

    /** Reserve the existing cache state and input-order scratch until commit or abandonment.
     * @param view Live selection in a collector with no outstanding candidate.
     * @param desired Owned core replacement for that exact view.
     * @param ordered Number of valid preplanned cache indices.
     */
    PreparedReplace(const TickerViewToken &view, CoreReplace &&desired, std::size_t ordered) noexcept;

    public:
    /** Move the replacement and leave the source without a collector reservation.
     * @param other The candidate whose ownership transfers.
     */
    PreparedReplace(PreparedReplace &&other) noexcept = default;
    /** Release the desired candidate and cache reservation without changing published state. */
    ~PreparedReplace();
};

namespace detail {

/** Serialized owner-only access to a staged replacement and its cache maintenance. */
struct TickerCollectorAccess {
    using PreparedReplace = TickerCollector::PreparedReplace; ///< Owning transaction tied to one collector/view.

    /** Construct an empty byte-native collector on an already funded immutable catalog.
     * @param schema Aliasing owner of the exact catalog, including its allocation grant.
     * @param domains Existing lane index, total residency and nested payload funding.
     * @param options Explicit family retention, version and scheduling contracts.
     * @param work Remaining construction credits.
     * @param pressure Optional byte rejection when construction cannot fit now or at all.
     * @return Collector or typed rejection without acquiring a second catalog.
     */
    [[nodiscard]] static std::expected<TickerCollector, TickerError>
    createBytes(const NativeFamilyCatalog &catalog, const NativeCollectorDomains &domains, TickerOptions options,
                TickerWork &work, core::detail::RecordBlockError *pressure = nullptr);

    /** Open an observed view with the precise domain refusal available to a private queue registration. */
    [[nodiscard]] static std::expected<TickerViewToken, TickerError>
    open(TickerCollector &owner, TickerWork &work, std::shared_ptr<core::detail::DeliveryStatisticsState> statistics,
         core::detail::RecordBlockError *pressure = nullptr, bool *retryIndexOccupancy = nullptr);

    /** Stage a complete event and retain the exact native funding cause for the serialized queue owner. */
    [[nodiscard]] static std::expected<TickerStage, TickerError>
    stage(TickerCollector &owner, protocol::LiveEvent &&event, TickerWork &work,
          core::detail::RecordBlockError *pressure = nullptr);

    /** Precharge cache maintenance and prepare one complete desired replacement.
     * @param owner Serialized collector with no outstanding candidate.
     * @param view Exact local view.
     * @param requests Borrowed inputs, copied as needed before return.
     * @param subscriptionWork Actual remaining desired command credits.
     * @param work Actual remaining collector maintenance and release credits.
     * @param pressure Optional precise native byte rejection.
     * @param intrinsicSiblingBytes Disjoint sibling backing required on the same INDEX through this transaction;
     * exclude independently releasable foreign occupancy. Zero preserves standalone collector admission.
     * @return Candidate or typed failure preserving desired state, cache, queues and offers.
     * Mutating collector calls report INVALID_STATE while a candidate owns the reservation.
     */
    [[nodiscard]] static std::expected<PreparedReplace, TickerCommandError>
    prepareReplace(TickerCollector &owner, const TickerViewToken &view,
                   std::span<const core::SubscriptionRequest> requests, core::SubscriptionWork &subscriptionWork,
                   TickerWork &work, core::detail::RecordBlockError *pressure = nullptr,
                   std::size_t intrinsicSiblingBytes = 0);

    /** Borrow staged desired entries solely for unpublished collector/queue planning.
     * @param owner The logical collector that issued the candidate.
     * @param candidate The outstanding replacement.
     * @return Staged entries, or an empty view for an invalid candidate. Do not retain the view through owner
     * movement or candidate consumption. Destroy copied provisional tokens before abandoning the candidate.
     */
    [[nodiscard]] static std::span<const core::SubscriptionEntry> entries(const TickerCollector &owner,
                                                                          const PreparedReplace &candidate) noexcept {
        const auto *desired = owner.desired(candidate.view_);

        return desired ? core::detail::SubscriptionStateAccess::entries(*desired, *candidate.desired_)
                       : std::span<const core::SubscriptionEntry>{};
    }

    /** Find an exact key in staged desired storage without changing its input order.
     * @param owner The logical collector that issued the candidate.
     * @param candidate The outstanding replacement.
     * @param key Exact physical key, including record-context provenance.
     * @return Matching entry or null for an absent key or invalid candidate. The pointer has the same lifetime
     * as entries(owner, candidate), and must not survive candidate consumption or owner movement.
     */
    [[nodiscard]] static const core::SubscriptionEntry *
    find(const TickerCollector &owner, const PreparedReplace &candidate, const core::SubscriptionKey &key) noexcept {
        const auto *desired = owner.desired(candidate.view_);

        return desired ? core::detail::SubscriptionStateAccess::find(*desired, *candidate.desired_, key) : nullptr;
    }

    /** Inspect the revision that a valid replacement will publish.
     * @param owner The logical collector that issued the candidate.
     * @param candidate The outstanding replacement.
     * @return The resulting revision, or none when ownership or the desired revision does not match.
     */
    [[nodiscard]] static std::optional<std::uint64_t> revision(const TickerCollector &owner,
                                                               const PreparedReplace &candidate) noexcept {
        const auto *desired = owner.desired(candidate.view_);

        return desired ? core::detail::SubscriptionStateAccess::revision(*desired, *candidate.desired_) : std::nullopt;
    }

    /** Consume the candidate and publish precharged changes using nonthrowing operations.
     * @param owner The logical collector that issued the candidate.
     * @param candidate The complete replacement, discarded even when owner verification fails.
     * @return Desired application barrier or a typed rejection with no publication.
     */
    [[nodiscard]] static std::expected<core::SubscriptionChange, TickerCommandError>
    commitReplace(TickerCollector &owner, PreparedReplace candidate) noexcept {
        return owner.publishReplace(candidate);
    }

    private:
    friend class org::ttldtor::qdcxx::collectors::TickerCollector;

    static std::expected<TickerCollector, TickerError>
    createImpl(const core::LocalSchema &schema, core::LocalSchema *transfer, const NativeFamilyCatalog *pinned,
               const NativeCollectorDomains *domains, TickerLimits limits, TickerOptions options, TickerWork &work,
               core::detail::RecordBlockError *pressure);
};

} // namespace detail
} // namespace org::ttldtor::qdcxx::collectors
