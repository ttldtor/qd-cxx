// Copyright (c) 2026 ttldtor.
// SPDX-License-Identifier: BSL-1.0
#pragma once

#include "../core/subscription_state_access.hpp"
#include "native_family_bytes.hpp"
#include "qd/collectors/history.hpp"

namespace org::ttldtor::qdcxx::collectors::detail {
/** Owner-only staged replacement. Keep the candidate inside one uninterrupted owner turn. */
struct HistoryReplaceAccess {
    /** Construct a byte-native collector from one prepaid immutable schema origin and existing lane budgets. */
    [[nodiscard]] static std::expected<HistoryCollector, HistoryFailure>
    createBytes(const NativeFamilyCatalog &catalog, const NativeCollectorDomains &domains, HistoryOptions options,
                HistoryWork &work, core::detail::RecordBlockError *pressure = nullptr);

    /** Allocate one real view against the shared index and preserve its typed admission failure. */
    [[nodiscard]] static std::expected<HistoryViewToken, HistoryFailure>
    open(HistoryCollector &owner, HistoryViewOptions options, HistoryWork &work,
         core::detail::RecordBlockError *pressure = nullptr, bool *retryIndexOccupancy = nullptr);

    /** Preserve the native byte refusal for queue-level conservation and retry. */
    [[nodiscard]] static std::expected<HistoryStage, HistoryFailure> stage(HistoryCollector &owner,
                                                                           protocol::LiveEvent &&event,
                                                                           HistoryWork &work,
                                                                           core::detail::RecordBlockError *pressure);

    /** Synchronous owner-only capture into independently prepaid storage. No callback or row is retained.
     * reserve is called once for a certified range and must provide all storage before append runs.
     * Both functions belong to the serialized SDK owner and must not reenter the collector.
     */
    [[nodiscard]] static std::expected<HistoryRetainedState, HistoryFailure>
    retained(const HistoryCollector &owner, const HistoryRetainedQuery &query, HistoryWork &work, void *target,
             std::expected<void, HistoryFailure> (*reserve)(void *, std::size_t),
             void (*append)(void *, const HistoryRetainedRecord &));

    class Candidate {
        friend struct HistoryReplaceAccess;
        HistoryCollector *owner_;
        HistoryViewToken view_;
        core::detail::SubscriptionStateAccess::PreparedReplace desired_;
        bool publishBank_;

        Candidate(HistoryCollector &owner, const HistoryViewToken &view,
                  core::detail::SubscriptionStateAccess::PreparedReplace desired, bool publishBank) noexcept;

        public:
        Candidate(Candidate &&other) noexcept;
        ~Candidate();
    };

    /** Prepare the complete desired and history metadata before any participating owner publishes.
     * @param owner Serialized collector with no outstanding candidate.
     * @param view Exact local view.
     * @param requests Borrowed desired inputs, copied before return.
     * @param coreWork Remaining desired preparation and disposal credits.
     * @param work Remaining history preparation and disposal credits.
     * @param restartInitial Whether to prepare a fresh initial snapshot.
     * @param pressure Optional precise native byte rejection.
     * @param intrinsicSiblingBytes Disjoint sibling backing required on the same INDEX through this transaction;
     * exclude independently releasable foreign occupancy. Zero preserves standalone collector admission.
     * @return Owning candidate or typed rejection preserving published desired and history state.
     */
    [[nodiscard]] static std::expected<Candidate, HistoryFailure>
    prepare(HistoryCollector &owner, const HistoryViewToken &view, std::span<const core::SubscriptionRequest> requests,
            core::SubscriptionWork &coreWork, HistoryWork &work, bool restartInitial,
            core::detail::RecordBlockError *pressure = nullptr, std::size_t intrinsicSiblingBytes = 0);

    /** Borrow the fully reconciled desired entries from the prepared replacement. */
    [[nodiscard]] static std::span<const core::SubscriptionEntry> entries(const Candidate &candidate) noexcept;

    /** Return the desired revision that the prepared mappings will reference. */
    [[nodiscard]] static std::uint64_t revision(const Candidate &candidate) noexcept;

    /** Capture the unchanged source epoch for all mappings in the prepared replacement. */
    [[nodiscard]] static HistoryEpochToken epoch(const Candidate &candidate) noexcept;

    /** Publish a candidate from the same unmodified collector, consuming its desired reservation. */
    [[nodiscard]] static core::SubscriptionChange commit(HistoryCollector &owner, Candidate candidate) noexcept;
};
} // namespace org::ttldtor::qdcxx::collectors::detail
