// Copyright (c) 2026 ttldtor.
// SPDX-License-Identifier: BSL-1.0
#pragma once

#include "../core/shared_record_block.hpp"
#include "qd/mux/interest.hpp"

namespace org::ttldtor::qdcxx::mux::detail {

/** Serialized owner-only access to a staged fixed-bank replacement. */
struct MuxStateAccess {
    /** Create an empty interest owner whose actual allocations use the shared native index domain.
     * @param schema Paid immutable schema owner, preserving the source provenance.
     * @param family Fixed delivery contract.
     * @param index Shared native index capacity, including other lanes and staged replacements.
     * @param work Remaining initialization credits.
     * @param policy Accepted exact/all selector profile.
     * @param pressure Optional byte admission cause; non-byte failures leave it unchanged.
     * @return Empty owner or typed refusal with no partial publication.
     */
    [[nodiscard]] static std::expected<MuxState, MuxError>
    createFunded(std::shared_ptr<const core::LocalSchema> schema, core::SubscriptionFamily family,
                 std::shared_ptr<core::detail::RecordByteState> index, MuxWork &work,
                 core::SubscriptionSelectorPolicy policy = core::SubscriptionSelectorPolicy::EXACT_ONLY,
                 core::detail::RecordBlockError *pressure = nullptr);

    /** Activate one actual client, reporting temporary byte occupancy separately from intrinsic refusal. */
    [[nodiscard]] static std::expected<MuxClient, MuxError>
    createClient(MuxState &owner, MuxWork &work, core::detail::RecordBlockError *pressure = nullptr);

    using BeforeClientPublish = std::expected<void, MuxError> (*)(void *, const MuxClient &,
                                                                  bool &indexOccupied) noexcept;

    /** Run the owner-only non-reentrant callback after preparing the prospective token and all backing.
     * requiredIndexBytes is the new view's exact additional backing on this same INDEX. Independently
     * closable views are foreign occupancy. Only a refusal due to that INDEX may set indexOccupied,
     * permitting another call with smaller arrays. A failed callback must release all tentative ownership.
     * A refusal preserves the published ranges, client slots, activations and revision.
     */
    [[nodiscard]] static std::expected<MuxClient, MuxError>
    createClientWith(MuxState &owner, MuxWork &work, void *context, BeforeClientPublish beforePublish,
                     std::size_t requiredIndexBytes, core::detail::RecordBlockError *pressure = nullptr);

    /** Borrow the identity control for conformance checks without retaining schema or mutable state.
     * @param owner Serialized interest owner, possibly moved from.
     * @return Weak pure identity; allocator charge remains until its final weak release.
     */
    [[nodiscard]] static std::weak_ptr<const void> weakIdentity(const MuxState &owner) noexcept;

    using PreparedReplace = MuxState::PreparedChange; ///< Opaque identity and inactive-bank publication token.

    /** Prepare a replacement without changing the published bank.
     * @param owner Serialized mutable interest owner.
     * @param client Exact local interest client.
     * @param requests Borrowed input, copied before return.
     * @param work Actual remaining turn credits.
     * @param pressure Optional precise native byte rejection.
     * @param intrinsicSiblingBytes Disjoint sibling backing already retained on the same INDEX through this
     * transaction. Exclude this owner's backing and independently releasable foreign occupancy.
     * @return Candidate token, or typed refusal preserving the published bank.
     */
    [[nodiscard]] static std::expected<PreparedReplace, MuxError>
    prepareReplace(MuxState &owner, const MuxClient &client, std::span<const core::SubscriptionRequest> requests,
                   MuxWork &work, core::detail::RecordBlockError *pressure = nullptr,
                   std::size_t intrinsicSiblingBytes = 0);

    /** Stage an upsert without publishing the new bank.
     * @param owner Serialized mutable interest owner.
     * @param client Exact local interest client.
     * @param requests Borrowed input, copied before return.
     * @param work Actual remaining turn credits.
     * @param pressure Optional precise native byte rejection.
     * @param intrinsicSiblingBytes Disjoint sibling backing already retained on the same INDEX through this
     * transaction. Exclude this owner's backing and independently releasable foreign occupancy.
     * @return Candidate token, or typed refusal preserving the published bank.
     */
    [[nodiscard]] static std::expected<PreparedReplace, MuxError>
    prepareAdd(MuxState &owner, const MuxClient &client, std::span<const core::SubscriptionRequest> requests,
               MuxWork &work, core::detail::RecordBlockError *pressure = nullptr,
               std::size_t intrinsicSiblingBytes = 0);

    /** Stage key removal without publishing the new bank.
     * @param owner Serialized mutable interest owner.
     * @param client Exact local interest client.
     * @param keys Borrowed exact keys, copied before return.
     * @param work Actual remaining turn credits.
     * @param pressure Optional precise native byte rejection.
     * @param intrinsicSiblingBytes Disjoint sibling backing already retained on the same INDEX through this
     * transaction. Exclude this owner's backing and independently releasable foreign occupancy.
     * @return Candidate token, or typed refusal preserving the published bank.
     */
    [[nodiscard]] static std::expected<PreparedReplace, MuxError>
    prepareRemove(MuxState &owner, const MuxClient &client, std::span<const core::SubscriptionKey> keys, MuxWork &work,
                  core::detail::RecordBlockError *pressure = nullptr, std::size_t intrinsicSiblingBytes = 0);

    /** Release the matching funded candidate after a downstream refusal. Stale tokens have no effect. */
    static void discard(MuxState &owner, const PreparedReplace &candidate) noexcept;

    /** Borrow one client's candidate view before publication. */
    [[nodiscard]] static auto entries(const MuxState &owner, const PreparedReplace &candidate,
                                      const MuxClient &client) noexcept {
        return owner.preparedEntries(candidate, client);
    }

    /** Borrow the candidate union used by STREAM. */
    [[nodiscard]] static auto aggregate(const MuxState &owner, const PreparedReplace &candidate) noexcept {
        return owner.preparedAggregate(candidate);
    }

    /** Check original queued projection activations against the prepared replacement. */
    [[nodiscard]] static std::expected<core::DeliveryProjectionMask, MuxError>
    projectionMask(const MuxState &owner, const PreparedReplace &candidate, const MuxClient &client,
                   const core::CapturedDeliveryProjections<MuxMembership> &captured, MuxWork &work) {
        if (!owner.current(candidate))
            return std::unexpected(MuxError::INVALID_STATE);

        return owner.currentProjectionMaskInBank(client, captured, work, candidate.changed);
    }

    /** Publish the candidate only if the owner and inactive bank still match.
     * @param owner Serialized mutable interest owner.
     * @param candidate Exact successful preparation from this owner.
     * @return Local publication outcome, or typed stale candidate refusal.
     */
    [[nodiscard]] static std::expected<MuxChange, MuxError> commitReplace(MuxState &owner,
                                                                          const PreparedReplace &candidate) noexcept {
        return owner.commit(candidate);
    }

    private:
    static std::expected<PreparedReplace, MuxError>
    prepareCommand(MuxState &owner, MuxState::Command command, const MuxClient &client,
                   std::span<const core::SubscriptionRequest> requests, std::span<const core::SubscriptionKey> keys,
                   MuxWork &work, core::detail::RecordBlockError *pressure, std::size_t intrinsicSiblingBytes);
};

} // namespace org::ttldtor::qdcxx::mux::detail
