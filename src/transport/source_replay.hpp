// Copyright (c) 2026 ttldtor.
// SPDX-License-Identifier: BSL-1.0
#pragma once

#include "qd/transport/recovery.hpp"
#include "source_recovery_profile.hpp"

#include <array>
#include <chrono>
#include <limits>
#include <memory>
#include <span>

namespace org::ttldtor::qdcxx::transport::detail {

/** One physical bank. The detached credit is released after its actual arrays. */
struct SourceReplayBank {
    core::detail::RecordByteReservation backing; ///< Detached physical array credit; destroyed after its arrays.
    std::unique_ptr<core::SubscriptionRequest[]> entries; ///< Owned requests borrowing only this bank's text.
    std::unique_ptr<char16_t[]> text; ///< Packed exact UTF-16 backing, including non-null empty views.
    std::size_t size{};               ///< Initialized request prefix.
    std::size_t units{};              ///< Initialized UTF-16 prefix.
    /** Copy into pre-admitted arrays without allocation.
     * @param request Borrowed source whose symbol is copied before this method returns.
     */
    void append(const core::SubscriptionRequest &request) noexcept;
};

/** Operations preserve old emitted order for withdrawals/bound updates, then aggregate order for additions. */
struct SourceReplayStep {
    static constexpr std::size_t ABSENT = std::numeric_limits<std::size_t>::max();
    std::size_t previous = ABSENT;
    std::size_t target = ABSENT;
};

/** Both sides of an in-flight diff remain independently owned across output refusal or desired revision change. */
struct SourceReplay {
    core::detail::RecordByteReservation backing; ///< Detached physical array credit; destroyed after its arrays.
    SourceReplayBank previous;
    SourceReplayBank target;
    std::unique_ptr<SourceReplayStep[]> steps;
    std::unique_ptr<bool[]> withdrawn;
    std::size_t count{};
    std::size_t applied{};
    std::uint64_t revision{};

    /** @return Total detached physical bytes retained by this replay and both banks. */
    [[nodiscard]] std::size_t bytes() const noexcept;
    /** Replace the remaining diff transactionally, preserving already admitted wire operations.
     * @param desired Current aggregate, borrowed only through this synchronous copy.
     * @param nextRevision Exact source revision identifying the desired aggregate.
     * @param output Physical domain shared by immutable output owners.
     * @param otherFixed Bytes required alongside this candidate, including the old replay.
     * @param work Actual scan/copy/disposal credits, retained on failure.
     * @return Success or a physical refusal; refusal preserves the previous replay frontier.
     */
    [[nodiscard]] std::expected<void, core::detail::RecordBlockError>
    refresh(std::span<const core::SubscriptionRequest> desired, std::uint64_t nextRevision,
            const std::shared_ptr<core::detail::RecordByteState> &output, std::size_t otherFixed, RecoveryWork &work);
    /** Read the next whole operation; the caller must first observe a nonempty diff.
     * @param remove Receives true for a withdrawal, false for an ADD or bound replacement.
     * @return Bank-owned request borrowed until commit, refresh, reset or destruction.
     */
    [[nodiscard]] const core::SubscriptionRequest &next(bool &remove) const noexcept;
    /** Borrow one same-kind contiguous bank prefix, bounded by conservative subscription body bytes.
     * The diff must be nonempty. The first indivisible item is always returned for the ordinary composer's
     * exact legality/size check, even when its conservative upper bound exceeds the body allowance.
     * @param maximumBodyBytes Writer's body limit, including message identity and excluding length prefix.
     * @param remove Receives true for withdrawals, false for ADDs or HISTORY bound replacements.
     * @param work Actual inspection credits; successful charges are retained on refusal.
     * @return Nonempty bank-owned ordered span, valid only until commit, refresh, reset or destruction.
     */
    [[nodiscard]] std::span<const core::SubscriptionRequest> nextPrefix(std::size_t maximumBodyBytes, bool &remove,
                                                                        RecoveryWork &work) const;
    /** Commit only after complete output admission; a refused compose never advances this frontier.
     * @param operations Admitted prefix length in [1, count - applied], without retaining its borrowed span.
     */
    void commit(std::size_t operations = 1) noexcept;
    /** Release both banks only after native retirement has made their old epoch unreachable. */
    void reset() noexcept;
};

/** Stable source identity declared before the dependent RecoveryCore and backend bases. */
struct SourceRecoveryState {
    SourceRecoveryProfile profile;
    std::array<SourceReplay, 3> replay;
    std::size_t epochOutputFixed{}; ///< Root, persistent blueprint, composer and its declarations.
    std::optional<std::chrono::steady_clock::time_point> admissionDeadline;
    /** @return Physical bytes retained by all three family replay maps in this source owner. */
    [[nodiscard]] std::size_t heldOutputBytes() const noexcept;
};

} // namespace org::ttldtor::qdcxx::transport::detail
