// Copyright (c) 2026 ttldtor.
// SPDX-License-Identifier: BSL-1.0
#pragma once

#include "../protocol/source_session.hpp"
#include "bootstrap_lease.hpp"

namespace org::ttldtor::qdcxx::transport::detail {

/** Private plain assembly path shared by public facade creation and stable recovery borrows. */
struct TcpRuntimeFactory {
    /** Retire only this owned runtime and return its final native/protocol counters.
     * @param runtime Existing serialized-owner handle, kept alive until all owned completions return.
     * @return Detached final cut; no application callback is invoked.
     */
    [[nodiscard]] static ConnectionStatistics retireStatistics(TcpRuntime &runtime) noexcept;
    /** Create one independent native attempt from stable process state.
     * @param lease Live process borrow retained by the outer owner through all attempts.
     * @param schema Owned schema, adopted only after preparation succeeds.
     * @param composer Owned composer, adopted only after preparation succeeds.
     * @param sessionLimits Explicit finite pure-session allowances.
     * @param options Explicit finite native configuration.
     * @param work Caller-owned preparation credits; original debit/error order applies.
     * @return Prepared native owner or static refusal, without starting I/O.
     */
    [[nodiscard]] static std::expected<TcpRuntime, TcpDiagnostic>
    create(const BootstrapLease &lease, core::LocalSchema &&schema, protocol::SubscriptionWriter &&composer,
           protocol::LiveLimits sessionLimits, TcpOptions options, protocol::LiveWork &work);

    /** Fence a plain attempt for reuse, classifying only its subsequent owned local read cancellation.
     * @param runtime Existing owner; no state is allocated or transferred.
     * @return Existing owner-thread/moved rejection or accepted native cutoff.
     */
    [[nodiscard]] static std::expected<void, TcpDiagnostic> requestPause(TcpRuntime &runtime) noexcept;

    /** Prepare a physical source epoch; the synchronous gate alone records actual SDK entry.
     * @param lease Counted process state retained through retirement.
     * @param source Prepared domains and writer; no borrowed factory pointer survives creation.
     * @param limits Finite session settings with credential-free plain policy.
     * @param options Explicit endpoint and native limits.
     * @param work Actual preparation credits, without refunds.
     * @param pressure Optional synchronous physical refusal output.
     * @param context Caller-owned gate state, borrowed only by this synchronous call.
     * @param tryEnter Nonthrowing gate, invoked immediately before native initialization.
     * @return Prepared native owner or refusal preserving pre-entry attempt accounting.
     */
    [[nodiscard]] static std::expected<TcpRuntime, TcpDiagnostic>
    createForSource(const BootstrapLease &lease, protocol::detail::SourceSession &source, protocol::LiveLimits limits,
                    TcpOptions options, protocol::LiveWork &work, core::detail::RecordBlockError *pressure,
                    void *context, bool (*tryEnter)(void *) noexcept);
    /** Borrow the epoch's physical output floor while its runtime remains alive.
     * @param owner Existing serialized runtime, possibly empty after a move.
     * @return Quota until runtime retirement, or null for an empty or legacy owner.
     */
    [[nodiscard]] static protocol::detail::SourceOutputQuota *sourceOutput(TcpRuntime &owner) noexcept;
    /** @return Actual source epoch's absolute mandatory INPUT floor, or zero for a legacy or empty owner. */
    [[nodiscard]] static std::size_t sourceFixedInputBytes(const TcpRuntime &owner) noexcept;

    private:
    friend class transport::TcpRuntime;
    /** Shared implementation; nullable State preserves public factory failure ordering.
     * @param bootstrap Stable process state, possibly absent after a facade move.
     * @param schema Owned schema.
     * @param composer Owned composer.
     * @param sessionLimits Explicit pure-session allowances.
     * @param options Explicit native configuration.
     * @param work Caller-owned preparation credits.
     * @return Prepared owner or static refusal.
     */
    [[nodiscard]] static std::expected<TcpRuntime, TcpDiagnostic>
    create(RuntimeBootstrap::State *bootstrap, core::LocalSchema &&schema, protocol::SubscriptionWriter &&composer,
           protocol::LiveLimits sessionLimits, TcpOptions options, protocol::LiveWork &work);
};

} // namespace org::ttldtor::qdcxx::transport::detail
