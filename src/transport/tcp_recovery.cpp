// Copyright (c) 2026 ttldtor.
// SPDX-License-Identifier: BSL-1.0
#include "qd/transport/tcp_recovery.hpp"

#include "recovery_copy_profile.hpp"
#include "recovery_core.hpp"
#include "recovery_core_support.hpp"
#include "source_replay.hpp"
#include "tcp_recovery_factory.hpp"
#include "tcp_runtime_factory.hpp"

#include <bit>
#include <exception>
#include <limits>
#include <new>
#include <utility>

namespace org::ttldtor::qdcxx::transport {
namespace {

/** Embedded real TCP adapter; constructing it creates no native or protocol owner. */
class PlainRecoveryBackend final : public detail::RecoveryBackend {
    detail::BootstrapLease bootstrap_;  ///< First member: stable process borrow released after every native attempt.
    std::optional<TcpRuntime> runtime_; ///< At most one prepared/active/retiring attempt.
    TcpDiagnostic last_{};              ///< Actual latest direct failure, without native formatted text.

    std::size_t fixedOutput_{};

    static TcpOptions tcpOptions(const detail::RecoveryConfiguration &configuration) noexcept {
        const auto &settings = configuration.endpoint.settings();
        const auto &dns = configuration.options.dns;
        const auto &limits = settings.budgets.tcp;

        return TcpOptions{settings.host,
                          settings.port,
                          {dns.servers.data(), dns.serverCount},
                          dns.port,
                          settings.timeouts.dns,
                          settings.timeouts.connect,
                          settings.timeouts.read,
                          settings.timeouts.write,
                          settings.timeouts.poll,
                          {limits.inputBytes, limits.writeBytes, limits.addresses, limits.cnameDepth,
                           limits.contextBytes, limits.handlerBytes, limits.residentBytes}};
    }

    /** Preserve actual direct method evidence.
     * @param value Actual synchronous result.
     * @return Same admission or common typed diagnostic.
     */
    std::expected<void, RecoveryDiagnostic> result(std::expected<void, TcpDiagnostic> value) {
        last_ = value ? TcpDiagnostic{} : value.error();

        if (!value)
            return std::unexpected(detail::recoveryTransportDiagnostic(value.error()));

        return {};
    }

    template <class Compose> std::expected<void, RecoveryDiagnostic> output(Compose compose) {
        if (!fixedOutput_)
            return result(compose());

        auto *quota = detail::TcpRuntimeFactory::sourceOutput(*runtime_);

        if (!quota)
            return result(compose());

        auto pressure = core::detail::RecordBlockError::INVALID_RANGE;
        auto composed = quota->observe(pressure, compose);

        if (!composed && pressure == core::detail::RecordBlockError::WOULD_BLOCK) {
            last_ = {TcpError::RESOURCE_LIMIT, "source-output-occupied"};

            return std::unexpected(detail::recoveryTransportDiagnostic(last_));
        }

        return result(std::move(composed));
    }

    public:
    /** Retain stable process state across every native attempt and idle gap.
     * @param bootstrap Counted process borrow, released after all dependent children.
     */
    explicit PlainRecoveryBackend(detail::BootstrapLease &&bootstrap) noexcept : bootstrap_(std::move(bootstrap)) {
    }

    std::expected<void, RecoveryDiagnostic> prepare(detail::RecoveryConfiguration &configuration,
                                                    protocol::SubscriptionWriter &&writer,
                                                    RecoveryTurnWork &work) override {
        const auto &settings = configuration.endpoint.settings();
        auto schema = configuration.endpoint.schema().boundedCopy(settings.budgets.schema);

        if (!schema) {
            return std::unexpected(RecoveryDiagnostic{schema.error() == core::SchemaError::ALLOCATION_FAILURE
                                                          ? RecoveryError::ALLOCATION_FAILURE
                                                          : RecoveryError::RESOURCE_LIMIT,
                                                      "recovery-attempt-schema"});
        }

        const auto peak = configuration.capacity.schemaCopies;

        if (!detail::recoverySchemaFits(*schema,
                                        {peak.records / 3, peak.fields / 3, peak.lookups / 3, peak.nameUnits / 3})) {
            return std::unexpected(
                RecoveryDiagnostic{RecoveryError::UNSUPPORTED_PROFILE, "recovery-attempt-copy-profile"});
        }

        const auto options = tcpOptions(configuration);
        auto prepared = detail::TcpRuntimeFactory::create(bootstrap_, std::move(*schema), std::move(writer),
                                                          settings.budgets.session, options, work.session);

        if (!prepared) {
            last_ = prepared.error();

            return std::unexpected(detail::recoveryTransportDiagnostic(prepared.error()));
        }

        runtime_.emplace(std::move(*prepared));
        last_ = {};

        return {};
    }

    void sourceReplayBytes(std::size_t bytes) noexcept override {
        if (runtime_) {
            if (auto *quota = detail::TcpRuntimeFactory::sourceOutput(*runtime_))
                quota->fixed = fixedOutput_ + bytes;
        }
    }

    std::size_t sourceFixedInputBytes() const noexcept override {
        return runtime_ ? detail::TcpRuntimeFactory::sourceFixedInputBytes(*runtime_) : 0;
    }

    std::expected<void, RecoveryDiagnostic> prepareSource(detail::RecoveryConfiguration &configuration,
                                                          RecoveryTurnWork &work, void *context,
                                                          bool (*tryEnter)(void *) noexcept,
                                                          core::detail::RecordBlockError &pressure) override {
        using namespace protocol::detail;
        using Error = core::detail::RecordBlockError;
        const auto &source = configuration.source->profile;
        const auto &settings = configuration.endpoint.settings();
        const auto &output = source.domains.output();
        const auto replay = configuration.source->heldOutputBytes();
        const auto other = core::detail::recordByteSum(source.permanentOutputBytes, replay);
        const auto fixed = core::detail::recordByteSum(
            *core::detail::qualifiedRecordControlBytes<core::detail::RecordByteState>(), other);
        auto schema = core::detail::copyFundedSchema(source.origin.schema, settings.budgets.schema, output, fixed);

        if (!schema) {
            using S = core::detail::SchemaCopyError;

            if (schema.error() == S::OCCUPIED)
                pressure = Error::WOULD_BLOCK;
            else if (schema.error() == S::OVERSIZED)
                pressure = Error::CAPACITY_EXCEEDED;

            const auto code = schema.error() == S::ALLOCATION_FAILURE    ? RecoveryError::ALLOCATION_FAILURE
                              : schema.error() == S::UNSUPPORTED_PROFILE ? RecoveryError::UNSUPPORTED_PROFILE
                              : schema.error() == S::INVALID_INPUT       ? RecoveryError::INVALID_CONFIGURATION
                                                                         : RecoveryError::RESOURCE_LIMIT;

            return std::unexpected(RecoveryDiagnostic{code, "source-epoch-schema"});
        }

        auto layouts =
            SourceWriterLayouts::copy(configuration.descriptions(), output,
                                      core::detail::recordByteSum(fixed, schema->backing.size()), work.writer);

        if (!layouts) {
            using S = SourceLayoutError;

            if (layouts.error() == S::OCCUPIED)
                pressure = Error::WOULD_BLOCK;
            else if (layouts.error() == S::OVERSIZED)
                pressure = Error::CAPACITY_EXCEEDED;

            const auto code = layouts.error() == S::WORK_LIMIT            ? RecoveryError::WORK_LIMIT
                              : layouts.error() == S::ALLOCATION_FAILURE  ? RecoveryError::ALLOCATION_FAILURE
                              : layouts.error() == S::UNSUPPORTED_PROFILE ? RecoveryError::UNSUPPORTED_PROFILE
                              : layouts.error() == S::INVALID_LAYOUT      ? RecoveryError::INVALID_CONFIGURATION
                                                                          : RecoveryError::RESOURCE_LIMIT;

            return std::unexpected(RecoveryDiagnostic{code, "source-epoch-layout"});
        }

        SourceWriterInputs inputs{source.origin,
                                  std::move(schema->backing),
                                  std::move(layouts->backing),
                                  std::move(schema->schema),
                                  std::move(layouts->records),
                                  output};
        auto writer = SourceWriter::create(inputs, settings.budgets.layout, settings.budgets.writer, work.writer,
                                           configuration.options.selectors, other, &pressure);

        if (!writer) {
            const auto code = writer.error() == protocol::SubscriptionWriterError::WORK_LIMIT
                                  ? RecoveryError::WORK_LIMIT
                              : writer.error() == protocol::SubscriptionWriterError::ALLOCATION_FAILURE
                                  ? RecoveryError::ALLOCATION_FAILURE
                              : writer.error() == protocol::SubscriptionWriterError::RESOURCE_LIMIT
                                  ? RecoveryError::RESOURCE_LIMIT
                                  : RecoveryError::INVALID_CONFIGURATION;
            RecoveryDiagnostic diagnostic{code, "source-epoch-writer"};
            diagnostic.writer = writer.error();

            return std::unexpected(diagnostic);
        }

        SourceSession session{
            source.domains, *writer, source.decodedFrameBytes, source.outputFrameBytes, source.permanentInputBytes,
            other};
        auto prepared = detail::TcpRuntimeFactory::createForSource(bootstrap_, session, settings.budgets.session,
                                                                   tcpOptions(configuration), work.session, &pressure,
                                                                   context, tryEnter);

        if (!prepared) {
            last_ = prepared.error();

            return std::unexpected(detail::recoveryTransportDiagnostic(last_));
        }

        runtime_.emplace(std::move(*prepared));
        fixedOutput_ = detail::TcpRuntimeFactory::sourceOutput(*runtime_)->fixed - replay;
        configuration.source->epochOutputFixed = fixedOutput_;
        last_ = {};

        return {};
    }

    std::expected<void, RecoveryDiagnostic> start() override {
        return result(runtime_->start());
    }

    std::expected<TcpPollResult, RecoveryDiagnostic> poll(RecoveryTurnWork &work, bool decodeInput) override {
        detail::RecoveryDecodeGate gate(work.session, decodeInput);
        auto polled = runtime_->poll(work.runtime, work.session);
        last_ = polled ? TcpDiagnostic{} : polled.error();

        if (!polled)
            return std::unexpected(detail::recoveryTransportDiagnostic(polled.error()));

        return std::move(*polled);
    }

    std::expected<void, RecoveryDiagnostic> protocol(protocol::LiveProtocolView descriptor,
                                                     protocol::LiveWork &work) override {
        return output([&] {
            return runtime_->composeProtocol(descriptor, work);
        });
    }

    std::expected<void, RecoveryDiagnostic> describe(std::span<const std::int32_t> ids,
                                                     protocol::LiveWork &work) override {
        return output([&] {
            return runtime_->describe(ids, work);
        });
    }

    std::expected<void, RecoveryDiagnostic> subscribe(protocol::SubscriptionMessage message,
                                                      std::span<const core::SubscriptionRequest> requests,
                                                      protocol::LiveWork &work) override {
        return output([&] {
            return runtime_->subscribe(message, requests, work);
        });
    }

    std::expected<void, RecoveryDiagnostic> heartbeat(protocol::LiveWork &work) override {
        return output([&] {
            return runtime_->composeHeartbeat(protocol::LiveHeartbeat{false}, work);
        });
    }

    void abort() noexcept override {
        if (runtime_)
            (void)runtime_->requestClose();
    }

    void suspend() noexcept override {
        if (runtime_) {
            (void)detail::TcpRuntimeFactory::requestPause(*runtime_);
        }
    }

    void dispose() noexcept override {
        runtime_.reset();
    }

    ConnectionStatistics statistics() const noexcept override {
        return runtime_ ? runtime_->statistics() : ConnectionStatistics{};
    }

    ConnectionStatistics retireStatistics() noexcept override {
        const auto result = runtime_ ? detail::TcpRuntimeFactory::retireStatistics(*runtime_) : ConnectionStatistics{};
        dispose();

        return result;
    }

    detail::RecoveryAttemptFacts facts() const noexcept override {
        if (!runtime_)
            return {};

        const auto authentication = runtime_->authentication();

        return {true,
                runtime_->state() == TcpState::CONNECTED,
                authentication == protocol::LiveAuthentication::UNCHALLENGED ||
                    authentication == protocol::LiveAuthentication::ACKNOWLEDGED,
                runtime_->terminal().has_value(),
                runtime_->peer().identity().generation(),
                authentication,
                runtime_->resources().pendingOperations};
    }

    detail::RecoveryAttemptFailure failure() const noexcept override {
        if (!runtime_)
            return {};

        if (runtime_->authentication() == protocol::LiveAuthentication::REQUIRED ||
            runtime_->authentication() == protocol::LiveAuthentication::AUTHORIZATION_EMITTED) {
            return {{RecoveryError::AUTHENTICATION, "recovery-plain-authentication-required"},
                    detail::RecoveryCause::AUTHENTICATION,
                    false};
        }

        if (const auto terminal = runtime_->terminal()) {
            auto failure = detail::recoveryTransportFailure(terminal->primary);

            if (terminal->secondary.error != TcpError::NONE) {
                failure.secondary = detail::recoveryTransportDiagnostic(terminal->secondary);
            }

            return failure;
        }

        return last_.error == TcpError::NONE ? detail::RecoveryAttemptFailure{}
                                             : detail::recoveryTransportFailure(last_);
    }

    std::optional<TcpTerminal> wireTerminal() const noexcept override {
        return runtime_ ? runtime_->terminal() : std::nullopt;
    }

    std::optional<detail::RecoveryClock::time_point> nextWake() const noexcept override {
        return runtime_ ? runtime_->nextWake() : std::nullopt;
    }
};

/** Detached moved-from rejection.
 * @return Static owner evidence without native access.
 */
RecoveryDiagnostic moved() noexcept {
    return {RecoveryError::INVALID_STATE, "recovery-moved-owner"};
}

} // namespace

struct TcpRecovery::Impl {
    PlainRecoveryBackend backend; ///< Declared first, so it outlives Core's fallback disposal.
    detail::RecoveryCore core;    ///< Stable final origin and callback continuation owner.

    /** Construct before the final nonthrowing input adoption.
     * @param bootstrap Counted stable process borrow, released after backend/Core retirement.
     * @param configuration Complete uncommitted candidate.
     * @param retirement Copied final Core/event retirement allowance.
     */
    Impl(detail::BootstrapLease &&bootstrap, detail::RecoveryConfiguration &&configuration,
         RecoveryWork retirement) noexcept
        : backend(std::move(bootstrap)), core(std::move(configuration), backend, retirement) {
    }
};

TcpRecovery::TcpRecovery(std::shared_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {
}

TcpRecovery::TcpRecovery(TcpRecovery &&other) noexcept : impl_(std::move(other.impl_)) {
}

TcpRecovery &TcpRecovery::operator=(TcpRecovery &&other) noexcept {
    if (this != &other) {
        if (impl_)
            impl_->core.cutoff();

        impl_ = std::move(other.impl_);
    }

    return *this;
}

TcpRecovery::~TcpRecovery() {
    if (impl_)
        impl_->core.cutoff();
}

std::expected<TcpRecovery, RecoveryDiagnostic>
TcpRecovery::create(RuntimeBootstrap &bootstrap, const client::EndpointOptions &endpoint,
                    std::vector<protocol::OutgoingRecord> &&blueprint, RecoveryQueues &&queues,
                    const RecoveryOptions &options, RecoveryPreparationWork &work) {
    return detail::TcpRecoveryFactory::create(bootstrap.state_.get(), endpoint, std::move(blueprint), std::move(queues),
                                              options, work);
}

std::expected<TcpRecovery, RecoveryDiagnostic>
detail::TcpRecoveryFactory::create(const BootstrapLease &bootstrap, const client::EndpointOptions &endpoint,
                                   std::vector<protocol::OutgoingRecord> &&blueprint, RecoveryQueues &&queues,
                                   const RecoveryOptions &options, RecoveryPreparationWork &work) {
    return create(bootstrap.state(), endpoint, std::move(blueprint), std::move(queues), options, work);
}

std::expected<TcpRecovery, RecoveryDiagnostic>
detail::TcpRecoveryFactory::create(RuntimeBootstrap::State *bootstrap, const client::EndpointOptions &endpoint,
                                   std::vector<protocol::OutgoingRecord> &&blueprint, RecoveryQueues &&queues,
                                   const RecoveryOptions &options, RecoveryPreparationWork &work) {
    auto candidate = detail::RecoveryConfiguration::prepare(endpoint, blueprint, queues, options,
                                                            client::EndpointSecurity::CREDENTIAL_FREE_PLAIN, work);

    if (!candidate)
        return std::unexpected(candidate.error());

    const auto retirement = detail::admitRecoveryOwner(*candidate, sizeof(TcpRecovery::Impl), work.recovery);

    if (!retirement)
        return std::unexpected(retirement.error());

    auto bootstrapLease = detail::BootstrapLease::acquire(bootstrap);

    if (!bootstrapLease) {
        return std::unexpected(detail::recoveryTransportDiagnostic(bootstrapLease.error()));
    }

    try {
        auto impl = std::make_shared<TcpRecovery::Impl>(std::move(*bootstrapLease), std::move(*candidate), *retirement);

        if (!impl->core.adopt(std::move(blueprint), std::move(queues)))
            std::terminate();

        return TcpRecovery(std::move(impl));
    } catch (const std::bad_alloc &) {
        return std::unexpected(RecoveryDiagnostic{RecoveryError::ALLOCATION_FAILURE, "recovery-owner-storage"});
    }
}

std::weak_ptr<const void> detail::TcpRecoveryFactory::weakControl(const TcpRecovery &owner) noexcept {
    return owner.impl_;
}

detail::SourceRecoveryWork detail::sourceRecoveryWork(const SourceRecoveryProfile &profile,
                                                      const std::array<mux::QueueWork, 3> &lanes) noexcept {
    const auto maximum = std::numeric_limits<std::size_t>::max();
    const auto add = [maximum](std::size_t a, std::size_t b) {
        return b > maximum - a ? maximum : a + b;
    };
    const auto times = [maximum](std::size_t a, std::size_t b) {
        return b && a > maximum / b ? maximum : a * b;
    };
    const auto input = profile.domains.input()->capacity, output = profile.domains.output()->capacity;
    const auto records = output / sizeof(core::SubscriptionRequest);
    const auto levels = std::bit_width(records);
    // Each merge level moves each key once and compares it at most once per consumed key.
    // Each emitted key costs at most one binary search and one equality comparison.
    // A turn may reconcile each of three lanes.
    constexpr std::size_t families = 3;
    const auto visits = add(16, times(families, times(add(records, 1), add(24, times(3, levels)))));
    const auto text = times(families, times(output / sizeof(char16_t), add(4, times(2, levels))));
    const auto bytes = add(input, times(families, times(output, 3)));
    const auto &settings = profile.endpoint.settings().budgets;
    auto session = settings.protocolTurn;

    // Event release is charged to session work and can cover every owner sharing INPUT.
    // Keep the ordinary protocol byte allowance available after that conservative debit.
    session.bytes = add(input, session.bytes);

    // A queue or collector may preflight several retained events from the same INPUT ledger.
    // Each event also spends a metadata visit, so existing visits bound repeated domain debits.
    // The queue additionally charges its LiveEvent facade; all ordinary work coordinates remain intact.
    auto queues = lanes;
    const auto queueRelease = add(input, sizeof(protocol::LiveEvent));

    for (auto &queue : queues) {
        queue.bytes = add(queue.bytes, times(queueRelease, queue.visits));
        queue.stream.bytes = add(queue.stream.bytes, times(input, queue.stream.visits));
        queue.ticker.bytes = add(queue.ticker.bytes, times(input, queue.ticker.visits));
        queue.history.bytes = add(queue.history.bytes, times(input, queue.history.visits));
    }

    const auto &r = settings.runtimeTurn;
    const TcpWork runtime{r.steps, r.handlers, r.socketBytes, r.dnsCalls, r.dnsPackets, r.dnsBytes, r.dnsUnits};

    // Three lane inspections and four control visits. The owner and its retirement are each precharged.
    return {{{2, 7, 0, times(input, 3)}, settings.writerPreparation, lanes},
            {{4, visits, text, bytes}, settings.writerPreparation, runtime, session, queues}};
}

std::expected<TcpRecovery, RecoveryDiagnostic>
detail::TcpRecoveryFactory::createForSource(const BootstrapLease &bootstrap, SourceRecoveryProfile profile,
                                            RecoveryQueues &&queues, const RecoveryOptions &options,
                                            RecoveryPreparationWork &work, core::detail::RecordBlockError *pressure) {
    struct Owner final : SourceRecoveryState, TcpRecovery::Impl {
        static RecoveryConfiguration &&bind(RecoveryConfiguration &configuration, SourceRecoveryState &state) noexcept {
            configuration.source = &state;

            return std::move(configuration);
        }

        Owner(SourceRecoveryProfile &&p, BootstrapLease &&lease, RecoveryConfiguration &&c,
              RecoveryWork retirement) noexcept
            : SourceRecoveryState{std::move(p)}, TcpRecovery::Impl(std::move(lease), bind(c, *this), retirement) {
        }
    };

    constexpr auto bytes = core::detail::qualifiedRecordControlBytes<Owner>();

    if (!bytes)
        return std::unexpected(RecoveryDiagnostic{RecoveryError::UNSUPPORTED_PROFILE, "source-recovery-control"});

    auto candidate = RecoveryConfiguration::prepareSource(profile, queues, options,
                                                          client::EndpointSecurity::CREDENTIAL_FREE_PLAIN, work);

    if (!candidate)
        return std::unexpected(candidate.error());

    auto retire = admitRecoveryOwner(*candidate, *bytes, work.recovery, profile.domains.input()->capacity);

    if (!retire)
        return std::unexpected(retire.error());

    auto lease = BootstrapLease::acquire(bootstrap);

    if (!lease)
        return std::unexpected(recoveryTransportDiagnostic(lease.error()));

    const auto &input = profile.domains.input();
    auto admitted =
        profile.permanentInputBytes > input->capacity || *bytes > input->capacity - profile.permanentInputBytes
            ? std::expected<void, core::detail::RecordBlockError>(
                  std::unexpected(core::detail::RecordBlockError::CAPACITY_EXCEEDED))
            : input->tryReserve(*bytes);

    if (!admitted) {
        if (pressure)
            *pressure = admitted.error();

        return std::unexpected(RecoveryDiagnostic{RecoveryError::RESOURCE_LIMIT, "source-recovery-control"});
    }

    profile.permanentInputBytes += *bytes;
    try {
        auto alloc = core::detail::RecordBlockAllocator<Owner>{input, false, true};
        auto owner =
            std::allocate_shared<Owner>(alloc, std::move(profile), std::move(*lease), std::move(*candidate), *retire);

        if (!owner->core.adopt({}, std::move(queues)))
            std::terminate();

        return TcpRecovery(std::move(owner));
    } catch (const std::bad_alloc &) {
        return std::unexpected(RecoveryDiagnostic{RecoveryError::ALLOCATION_FAILURE, "source-recovery-control"});
    }
}

std::expected<void, RecoveryDiagnostic> TcpRecovery::start() noexcept {
    const auto lease = impl_;

    return lease ? lease->core.start() : std::unexpected(moved());
}

std::expected<RecoveryStatus, RecoveryDiagnostic> TcpRecovery::poll(RecoveryTurnWork &work) {
    const auto lease = impl_; // Taken before any callback can destroy or replace the public handle.

    return lease ? lease->core.poll(work) : std::unexpected(moved());
}

std::expected<void, RecoveryDiagnostic> TcpRecovery::requestDisconnect(bool clear) noexcept {
    const auto lease = impl_;

    return lease ? lease->core.requestDisconnect(clear) : std::unexpected(moved());
}

std::expected<void, RecoveryDiagnostic> TcpRecovery::requestReconnect() noexcept {
    const auto lease = impl_;

    return lease ? lease->core.requestReconnect() : std::unexpected(moved());
}

std::expected<void, RecoveryDiagnostic> TcpRecovery::requestStop() noexcept {
    const auto lease = impl_;

    return lease ? lease->core.requestStop() : std::unexpected(moved());
}

std::expected<void, RecoveryDiagnostic>
TcpRecovery::requestDrain(std::chrono::steady_clock::time_point deadline) noexcept {
    const auto lease = impl_;

    return lease ? lease->core.requestDrain(deadline) : std::unexpected(moved());
}

RecoveryStatus TcpRecovery::status() const noexcept {
    if (impl_)
        return impl_->core.status();

    RecoveryStatus result;
    result.phase = RecoveryPhase::CLOSED;
    result.stopped = true;

    return result;
}

ConnectionStatistics TcpRecovery::statistics() const noexcept {
    return impl_ ? impl_->core.statistics() : ConnectionStatistics{};
}

detail::RecoveryCore &detail::TcpRecoveryFactory::core(TcpRecovery &recovery) noexcept {
    return recovery.impl_->core;
}

void detail::TcpRecoveryFactory::setCallbackRetirementFence(TcpRecovery &recovery,
                                                            CallbackRetirementFence *fence) noexcept {
    if (recovery.impl_)
        recovery.impl_->core.setCallbackRetirementFence(fence);
}

ConnectionStatistics detail::TcpRecoveryFactory::retireStatistics(TcpRecovery &recovery) noexcept {
    return recovery.impl_ ? recovery.impl_->core.retireStatistics() : ConnectionStatistics{};
}

std::expected<void, RecoveryDiagnostic>
detail::TcpRecoveryFactory::requestAggregationPeriod(TcpRecovery &recovery,
                                                     std::optional<std::chrono::milliseconds> period) noexcept {
    return recovery.impl_ ? recovery.impl_->core.requestAggregationPeriod(period) : std::unexpected(moved());
}

std::optional<AggregationPeriodInfo>
detail::TcpRecoveryFactory::aggregationPeriodInfo(const TcpRecovery &recovery) noexcept {
    return recovery.impl_ ? recovery.impl_->core.aggregationPeriodInfo() : std::nullopt;
}

std::expected<collectors::HistoryRetainedRange, RecoveryDiagnostic>
detail::TcpRecoveryFactory::retainedHistoryRange(const TcpRecovery &recovery, const mux::MuxHandle &handle,
                                                 const collectors::HistoryRetainedQuery &query, mux::QueueWork &work) {
    const auto lease = recovery.impl_;

    return lease ? lease->core.retainedHistoryRange(handle, query, work) : std::unexpected(moved());
}

std::expected<mux::TickerLatestObservation, RecoveryDiagnostic>
detail::TcpRecoveryFactory::visitTickerLatest(const TcpRecovery &recovery, const mux::MuxHandle &handle,
                                              core::SubscriptionKey key, mux::QueueWork &work, void *context,
                                              void (*visitor)(void *, const collectors::TickerValue &) noexcept) {
    const auto lease = recovery.impl_;

    return lease ? lease->core.visitTickerLatest(handle, key, work, context, visitor) : std::unexpected(moved());
}

std::expected<mux::MuxHandle, RecoveryReceiverFailure>
detail::TcpRecoveryFactory::openObservedReceiver(TcpRecovery &recovery, core::SubscriptionFamily family,
                                                 std::span<const client::PreparedSubscriptionBinding> bindings,
                                                 const std::shared_ptr<client::SubscriptionConsumer> &consumer,
                                                 client::ReceiverLimits receiverLimits, mux::ClientLimits clientLimits,
                                                 client::ReceiverWork &receiverWork, mux::QueueWork &queueWork,
                                                 const client::detail::ReceiverPlan **observationPlan) {
    const auto lease = recovery.impl_;

    if (!lease)
        return std::unexpected(RecoveryReceiverFailure{moved()});

    return lease->core.openSubscriptionReceiver(family, bindings, consumer, receiverLimits, clientLimits, receiverWork,
                                                queueWork, observationPlan);
}

RecoveryCapacity TcpRecovery::capacity() const noexcept {
    return impl_ ? impl_->core.capacity() : RecoveryCapacity{};
}

std::expected<mux::QueueRangeStatus, RecoveryDiagnostic>
TcpRecovery::historyRangeStatus(const mux::MuxHandle &handle, core::SubscriptionKey key, mux::QueueWork &work) const {
    const auto lease = impl_;

    return lease ? lease->core.historyRangeStatus(handle, key, work) : std::unexpected(moved());
}

std::expected<std::vector<mux::QueueRangeObservation>, RecoveryDiagnostic>
TcpRecovery::historyRangeSnapshot(const mux::MuxHandle &handle, mux::QueueWork &work) const {
    const auto lease = impl_;

    return lease ? lease->core.historyRangeSnapshot(handle, work) : std::unexpected(moved());
}

std::expected<mux::MuxHandle, RecoveryReceiverFailure> TcpRecovery::openSubscriptionReceiver(
    core::SubscriptionFamily family, std::span<const client::PreparedSubscriptionBinding> bindings,
    const std::shared_ptr<client::SubscriptionConsumer> &consumer, client::ReceiverLimits receiverLimits,
    mux::ClientLimits clientLimits, client::ReceiverWork &receiverWork, mux::QueueWork &queueWork) {
    const auto lease = impl_;

    if (!lease) {
        return std::unexpected(RecoveryReceiverFailure{moved()});
    }

    return lease->core.openSubscriptionReceiver(family, bindings, consumer, receiverLimits, clientLimits, receiverWork,
                                                queueWork);
}

std::optional<std::chrono::steady_clock::time_point> TcpRecovery::nextWake() const noexcept {
    return impl_ ? impl_->core.nextWake() : std::nullopt;
}

} // namespace org::ttldtor::qdcxx::transport
