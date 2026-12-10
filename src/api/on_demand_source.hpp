// Copyright (c) 2026 ttldtor.
// SPDX-License-Identifier: BSL-1.0
#pragma once

#include "../core/source_byte_domains.hpp"
#include "../protocol/local_event_owner.hpp"
#include "on_demand_playback_clock.hpp"
#include "on_demand_wire.hpp"
#include "qd/client/endpoint_options.hpp"
#include "qd/transport/tcp_runtime.hpp"

namespace org::ttldtor::qdcxx::transport::detail {
class RawByteOwner;
} // namespace org::ttldtor::qdcxx::transport::detail

namespace org::ttldtor::qdcxx::api::detail {

/** One finite worker-owned POST, replay cursor and local event owner. */
class OnDemandSource {
    using Clock = std::chrono::steady_clock;

    OnDemandRequest request_;
    protocol::detail::LocalEventOwner owner_; ///< The paid origin outlives the source context.
    core::RecordContext context_;
    std::int32_t localId_ = 0;
    bool funded_ = false;
    std::unique_ptr<transport::detail::RawByteOwner> network_;
    static constexpr auto MAXIMUM_RESPONSE_BYTES = ON_DEMAND_MAXIMUM_HEADER + ON_DEMAND_MAXIMUM_BODY;
    using ResponseBytes = std::array<std::byte, MAXIMUM_RESPONSE_BYTES>;
    core::detail::RecordByteReservation responseBacking_; ///< Released only after the response array.
    std::unique_ptr<ResponseBytes> received_;
    std::size_t receivedSize_ = 0;
    Clock::time_point deadline_;
    std::optional<OnDemandResponse> response_;
    OnDemandPlaybackClock playbackClock_;
    std::size_t next_ = 0;
    bool closing_ = false;

    OnDemandSource(const OnDemandRequest &request, core::RecordContext context, std::int32_t localId,
                   protocol::detail::LocalEventOwner owner, std::unique_ptr<transport::detail::RawByteOwner> network,
                   core::detail::RecordByteReservation responseBacking, std::unique_ptr<ResponseBytes> received,
                   Clock::time_point deadline) noexcept;
    [[nodiscard]] std::int64_t currentTime() const noexcept;

    [[nodiscard]] std::expected<void, Diagnostic> pollNetwork(transport::TcpWork &nativeWork, protocol::LiveWork &work,
                                                              Clock::time_point now);

    public:
    OnDemandSource(const OnDemandRequest &request, const core::LocalSchema &schema, const EndpointOptions &options,
                   const client::EndpointSettings &settings, const transport::detail::BootstrapLease &bootstrap,
                   protocol::LiveWork &work);
    ~OnDemandSource();
    OnDemandSource(OnDemandSource &&other) noexcept;
    OnDemandSource &operator=(OnDemandSource &&other) = delete;

    /** Prepare one HTTP/replay source on the endpoint's original physical INPUT and OUTPUT domains.
     * @param request Bounded owning replay intent; copied inline only after validation.
     * @param context Exact selected Quote provenance, independent of the record's local ordinal.
     * @param origin Paid immutable catalog containing context.
     * @param domains Persistent endpoint counters retained by actual raw/event/backing owners.
     * @param permanentInputBytes Other permanent source backing, including endpoint/catalog/native controls.
     * @param decodedFrameBytes Maximum complete additional local Quote event request.
     * @param options Original explicit high-level timeout and polling preferences.
     * @param settings Validated local native/session settings, prepared at the endpoint boundary.
     * @param bootstrap Counted process state retained through the final owned native callback.
     * @param work Actual preparation/copy credits, without refunds.
     * @param pressure Optional synchronous physical refusal discriminator; never retained.
     * @return Prepared and started existing HTTP profile, or refusal before publication of any source.
     */
    [[nodiscard]] static std::expected<OnDemandSource, Diagnostic>
    createForSource(const OnDemandRequest &request, const core::RecordContext &context,
                    const core::detail::FundedSchemaOrigin &origin, const core::detail::SourceByteDomains &domains,
                    std::size_t permanentInputBytes, std::size_t decodedFrameBytes, const EndpointOptions &options,
                    const client::EndpointSettings &settings, const transport::detail::BootstrapLease &bootstrap,
                    protocol::LiveWork &work, core::detail::RecordBlockError *pressure = nullptr);

    /** Advance the one HTTP exchange or retire its already completed socket independently of delivery. */
    [[nodiscard]] std::expected<void, Diagnostic> progressNetwork(transport::TcpWork &nativeWork,
                                                                  protocol::LiveWork &work, Clock::time_point now);
    /** Start the playback clock when the endpoint's delivery path is ready. */
    void beginPlayback(Clock::time_point now) noexcept;
    /** Settle the old rate before applying a validated new rate and report one coherent observation. */
    [[nodiscard]] OnDemandPlayback playback(double speed, Clock::time_point now) noexcept;
    [[nodiscard]] std::expected<std::optional<protocol::LiveEvent>, Diagnostic>
    next(protocol::LiveWork &work, core::detail::RecordBlockError *pressure = nullptr);

    /** Continue native retirement with the same finite worker credits. */
    void close(transport::TcpWork &nativeWork, protocol::LiveWork &work) noexcept;

    /** @return Absolute mandatory source INPUT while current owners live, excluding rows, foreign owners and DNS
     * startup; zero for legacy. */
    [[nodiscard]] std::size_t fixedInputBytes() const noexcept;

    [[nodiscard]] bool covered() const noexcept;
    [[nodiscard]] bool finished() const noexcept;
    [[nodiscard]] bool retired() const noexcept;
    [[nodiscard]] Clock::time_point nextWake(Clock::time_point now) const noexcept;
};

} // namespace org::ttldtor::qdcxx::api::detail
