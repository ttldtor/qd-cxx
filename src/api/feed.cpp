// Copyright (c) 2026 ttldtor.
// SPDX-License-Identifier: BSL-1.0
#include "qd/api/feed.hpp"
#include "../core/delivery_statistics.hpp"
#include "qd/api/feed_filter.hpp"
#include "qd/api/indexed_event_model.hpp"
#include "qd/api/time_series_subscription.hpp"

#include "../client/subscription_receiver_observation.hpp"
#include "../transport/recovery_core.hpp"
#include "../transport/tcp_recovery_factory.hpp"
#if defined(ORG_TTLDTOR_QDCXX_FEED_HAS_TLS)
#    include "../transport/tls_recovery_factory.hpp"
#endif
#include "endpoint_configuration.hpp"
#include "event_registry_defaults.hpp"
#include "feed_internal.hpp"
#include "history_observation.hpp"
#include "on_demand_source.hpp"
#include "receiving_byte_defaults.hpp"
#include "receiving_byte_endpoint.hpp"
#include "receiving_byte_symbol_validation.hpp"
#include "receiving_profile.hpp"
#include "subscription_desired.hpp"
#include "subscription_observer.hpp"
#include "system_dns.hpp"
#include "tape_file_source.hpp"

#include <algorithm>
#include <bit>
#include <charconv>
#include <climits>
#include <cmath>
#include <exception>
#include <limits>
#include <new>
#include <optional>
#include <utility>

namespace org::ttldtor::qdcxx::api {
namespace {
constexpr unsigned char FIRST_PRINTABLE_ASCII = 0x20; ///< Exact selector minimum byte.
constexpr unsigned char LAST_PRINTABLE_ASCII = 0x7e;  ///< Exact selector maximum byte.

/** Throw a detached synchronous rejection without formatting caller or peer data.
 * @param code High-level category.
 * @param stage Static library-owned checkpoint.
 */
[[noreturn]] void reject(ErrorCode code, std::string_view stage) {
    throw Error({code, stage});
}

/** Acquire the owned constructor's lease while its parameter still retains process ownership.
 * @param bootstrap Newly created owner, kept alive through every delegated-constructor failure.
 * @return Counted lease or the existing typed bootstrap refusal; no allocation or SDK initialization.
 */
transport::detail::BootstrapLease acquireOwnedBootstrap(transport::RuntimeBootstrap &bootstrap) {
    auto lease = transport::detail::BootstrapLease::acquireForRuntime(bootstrap);

    if (!lease) {
        throw Error({ErrorCode::BOOTSTRAP_FAILURE, lease.error().stage, lease.error().nativeCode,
                     static_cast<std::uint32_t>(lease.error().error)});
    }

    return std::move(*lease);
}

/** Translate only allocation/capacity exceptions at one public producer boundary.
 * @tparam Action Callable with the required producer operation.
 * @param action Operation; existing Error remains unchanged.
 * @return Operation's original result.
 */
template <class Action> decltype(auto) producerAction(Action &&action) {
    try {
        return std::forward<Action>(action)();
    } catch (const std::bad_alloc &) {
        reject(ErrorCode::ALLOCATION_FAILURE, "api-allocation");
    } catch (const std::length_error &) {
        reject(ErrorCode::RESOURCE_LIMIT, "api-capacity");
    }
}

/** Coalesce a wake without retaining or accessing the native runtime.
 * @param weak Detached runtime control, allowed to expire after shutdown.
 */
void wake(const std::weak_ptr<detail::RuntimeControl> &weak) noexcept {
    if (const auto control = weak.lock()) {
        {
            std::lock_guard lock(control->mutex);
            ++control->wakeSequence;
        }

        control->condition.notify_one();
    }
}

/** The first policy transaction commits this candidate pool only after all its reservations succeed. */
std::shared_ptr<detail::CallbackSlotPool> callbackPool(const detail::RuntimeControl &control, bool bytePolicy,
                                                       std::span<detail::SubscriptionPort *const> targets) {
    const auto &parent = control.callbackBytes;
    const auto fixed = detail::CallbackSlotPool::storageBytes(parent->slots);

    if (fixed >= parent->capacity) {
        if (bytePolicy)
            detail::refuseRegistrationBytes(ReceivingResourceDomain::CALLBACK_DELIVERY,
                                            core::detail::RecordBlockError::CAPACITY_EXCEEDED);

        reject(ErrorCode::RESOURCE_LIMIT, "callback-pool-budget");
    }

    if (!parent->maximumPolicies || (!bytePolicy && detail::CallbackSlotPool::PACKET_BYTES > parent->capacity - fixed))
        reject(ErrorCode::RESOURCE_LIMIT, "callback-packet-budget");

    if (control.callbackPool)
        return control.callbackPool;

    try {
        return detail::CallbackSlotPool::create(parent,
                                                bytePolicy ? targets : std::span<detail::SubscriptionPort *const>{});
    } catch (core::detail::RecordBlockError error) {
        if (bytePolicy)
            detail::refuseRegistrationBytes(ReceivingResourceDomain::CALLBACK_DELIVERY, error);

        reject(ErrorCode::RESOURCE_LIMIT, "callback-pool-budget");
    }
}

const ReceivingByteResourcePolicy *receivingBytes(const EndpointOptions &options) noexcept {
    return options.receivingResourcePolicy ? std::get_if<ReceivingByteResourcePolicy>(&*options.receivingResourcePolicy)
                                           : nullptr;
}

/** Validate the network allowance without creating a worker or publishing OUTPUT. Caller holds the port mutex. */
std::optional<ReceivingOutputBytes> receivingNetworkOutput(const detail::EndpointPort &port) {
    if (!port.receivingBytes) {
        return std::nullopt;
    }

    const auto &policy = std::get<ReceivingByteResourcePolicy>(*port.options.receivingResourcePolicy);
    auto output = policy.output;

    if (!output && port.receivingPolicyDefault) {
        output = detail::defaultReceivingNetworkOutput();
    }

    if (!output) {
        reject(ErrorCode::INVALID_ARGUMENT, "receiving-byte-network-output");
    }

    return output;
}

/** Attach only after worker creation succeeds, before publishing the first network intent under the port mutex. */
void prepareReceivingNetwork(detail::EndpointPort &port, ReceivingOutputBytes output) {
    const auto attached = port.receivingBytes->profile->attachNetworkOutput(output.residentBytes);

    if (!attached) {
        const auto error = attached.error();

        if (error.cause == detail::ByteCatalogError::ALLOCATION_FAILURE) {
            reject(ErrorCode::ALLOCATION_FAILURE, "receiving-byte-network-output");
        }

        if (error.cause == detail::ByteCatalogError::UNSUPPORTED_PROFILE) {
            reject(ErrorCode::UNSUPPORTED_PROFILE, "receiving-byte-network-output");
        }

        if (error.cause == detail::ByteCatalogError::INVALID_INPUT) {
            reject(ErrorCode::INVALID_ARGUMENT, "receiving-byte-network-output");
        }

        throw Error({ErrorCode::RESOURCE_LIMIT, "receiving-byte-network-output", 0, 0,
                     ReceivingResourceRefusal{ReceivingResourceDomain::OUTPUT, ReceivingResourceCause::OVERSIZED}});
    }

    auto &policy = std::get<ReceivingByteResourcePolicy>(*port.options.receivingResourcePolicy);

    if (!policy.output) {
        policy.output = output;
    }
}

void applyCallbackPolicy(detail::RuntimeControl &control, detail::SubscriptionPort &port, bool custom) {
    detail::SubscriptionPort *ports[]{&port};
    detail::applyCallbackPolicies(control, ports, custom, static_cast<bool>(port.receivingGrants.callback));
}

void requestEndpointClose(const std::shared_ptr<detail::EndpointPort> &port) noexcept {
    publishEndpointCutoff(port, true);
}

/** Release a charged callable slot only after its application captures have been destroyed.
 * @param ledger Detached callback reservation and notification routes.
 */
void releaseListenerReservation(const std::shared_ptr<detail::ListenerLedger> &ledger) noexcept {
    ledger->count.fetch_sub(1, std::memory_order_acq_rel);

    if (const auto endpoint = ledger->endpoint.lock()) {
        {
            // Pair with the inactive main wait's predicate-to-wait interval; no callable is destroyed here.
            std::lock_guard lock(endpoint->mutex);
        }

        endpoint->retiredCondition.notify_all();
    }

    wake(ledger->control);
}

/** Invoke one complete state-observer selection without a control lock.
 * @tparam Port Detached endpoint or subscription port.
 * @tparam State Its public lifecycle enum.
 * @param port Detached owner, kept alive through callbacks and exception observation.
 * @param listeners Immutable selection made atomically with the transition.
 * @param oldState Actual preceding observation.
 * @param newState Actual newly published observation.
 */
template <class Port, class State>
void notifyState(const std::shared_ptr<Port> &port, const std::shared_ptr<const detail::ListenerSnapshot> &listeners,
                 State oldState, State newState) noexcept {
    if (!listeners) {
        return;
    }

    for (const auto &entry : *listeners) {
        try {
            std::get<std::function<void(State, State)>>(entry.callback->function)(oldState, newState);
        } catch (...) {
            std::lock_guard lock(port->mutex);

            if (port->stateListeners.diagnostic.code == ErrorCode::NONE) {
                port->stateListeners.diagnostic = {ErrorCode::CALLBACK_FAILURE, "state-change-listener"};
            }
        }
    }
}

/** Publish one coherent replay observation and retain selected captures through the call. */
void publishOnDemandPlayback(const std::shared_ptr<detail::EndpointPort> &port, OnDemandPlayback current) noexcept {
    OnDemandPlaybackChange change;
    std::shared_ptr<const detail::ListenerSnapshot> listeners;
    {
        std::lock_guard lock(port->mutex);

        if (!port->onDemandPlayback || *port->onDemandPlayback == current)
            return;

        change = {*port->onDemandPlayback, current};
        port->onDemandPlayback = current;
        listeners = port->onDemandListeners.snapshot;
    }

    if (!listeners)
        return;

    for (const auto &entry : *listeners) {
        try {
            std::get<Endpoint::OnDemandPlaybackListener>(entry.callback->function)(change);
        } catch (...) {
            std::lock_guard lock(port->mutex);
            auto &diagnostic = port->onDemandListeners.diagnostic;

            if (diagnostic.code == ErrorCode::NONE)
                diagnostic = {ErrorCode::CALLBACK_FAILURE, "ondemand-playback-listener"};
        }
    }
}

/** Publish the terminal rate and last applied cursor once. */
void finishOnDemandPlayback(const std::shared_ptr<detail::EndpointPort> &port) noexcept {
    std::optional<OnDemandPlayback> terminal;
    {
        std::lock_guard lock(port->mutex);
        terminal = port->onDemandPlayback;
    }

    if (terminal) {
        terminal->active = false;
        terminal->speed = 0;
        publishOnDemandPlayback(port, *terminal);
    }
}

/** Reserve and publish one actual endpoint transition under its mutex, after caller admission.
 * @param port Detached endpoint with one free preallocated ring slot.
 * @param next Newly published state; the current state differs and is not absorbing.
 */
void queueStateChange(detail::EndpointPort &port, EndpointState next) noexcept {
    if (port.stateChangeCount == port.stateChanges.size()) {
        std::terminate();
    }

    const auto tail = (port.stateChangeHead + port.stateChangeCount) % port.stateChanges.size();
    auto &entry = port.stateChanges[tail];
    entry.previous = port.state;
    entry.current = next;
    entry.listeners = port.stateListeners.snapshot;
    ++port.stateChangeCount;
    port.state = next;
}

/** Dispatch a finite allowance of complete endpoint selections, keeping executing leases charged.
 * Only the claimed execution domain enters this helper; reentrant producers can only append.
 * @param port Detached endpoint, kept alive through selection/capture destruction.
 * @param allowance Fixed entry allowance for this call; producer refills do not extend it.
 * @return True when no notification remains after this allowance.
 */
bool dispatchStateChanges(const std::shared_ptr<detail::EndpointPort> &port, std::size_t allowance) noexcept {
    for (std::size_t dispatched = 0; dispatched < allowance; ++dispatched) {
        detail::EndpointStateChange selected;
        {
            std::lock_guard lock(port->mutex);

            if (port->stateChangeCount == 0 || port->stateChangeDispatching) {
                return port->stateChangeCount == 0;
            }

            port->stateChangeDispatching = true;
            selected = std::move(port->stateChanges[port->stateChangeHead]);
        }

        notifyState(port, selected.listeners, selected.previous, selected.current);
        // This notification's lease, including any final application destructors, ends outside every lock.
        selected.listeners.reset();
        {
            std::lock_guard lock(port->mutex);
            port->stateChangeHead = (port->stateChangeHead + 1) % port->stateChanges.size();
            --port->stateChangeCount;
            port->stateChangeDispatching = false;
        }

        port->retiredCondition.notify_all();
    }

    std::lock_guard lock(port->mutex);

    return port->stateChangeCount == 0;
}

/** Publish a distinct owning-domain observation without bypassing producer publication order.
 * @tparam Port Detached endpoint or subscription port.
 * @tparam State Its public lifecycle enum.
 * @param port Owner with serialized native/claimed creator dispatch.
 * @param next Actual new state; CLOSED/FAILED are absorbing.
 * @param revision Endpoint control revision captured before native progress; absent for final retirement.
 */
template <class Port, class State>
void observeState(const std::shared_ptr<Port> &port, State next,
                  std::optional<std::uint64_t> revision = std::nullopt) noexcept {
    std::shared_ptr<const detail::ListenerSnapshot> listeners;
    State previous;
    {
        std::lock_guard lock(port->mutex);
        previous = port->state;

        if (previous == next || previous == State::CLOSED || previous == State::FAILED) {
            return;
        }

        if constexpr (std::is_same_v<Port, detail::EndpointPort>) {
            if (port->stateChangeCount != 0 || (revision && *revision != port->connectionRevision)) {
                return;
            }

            queueStateChange(*port, next);
        } else {
            port->state = next;
            listeners = port->stateListeners.snapshot;
        }
    }

    port->stateCondition.notify_all();

    if constexpr (std::is_same_v<Port, detail::EndpointPort>) {
        // Pending debt has its separate per-turn allowance; this one new native observation is bounded by poll work.
        static_cast<void>(dispatchStateChanges(port, 1));
    } else {
        notifyState(port, listeners, previous, next);
    }
}

/** Drain bounded producer publication debt before native/final observations, including every failure path.
 * @param port Endpoint whose pending transitions already own complete selected snapshots.
 * @return True if all earlier published selections have retired; producer refills cannot extend this call.
 */
bool notifyConnecting(const std::shared_ptr<detail::EndpointPort> &port) noexcept {
    return dispatchStateChanges(port, port->limits.maximumPendingStateChangesPerEndpoint);
}

/** Producer controls; physical intent can coalesce without losing complete published observation selections. */
enum class ConnectionRequest { DISCONNECT, CLEAR, RECONNECT };

/** Admit a nonterminal lifecycle control atomically, without I/O or callable release under locks.
 * @param port Detached endpoint with fixed notification storage.
 * @param request Explicit pause, clear or restart intent.
 */
void requestConnectionChange(const std::shared_ptr<detail::EndpointPort> &port, ConnectionRequest request) {
    producerAction([&] {
        const bool restart = request == ConnectionRequest::RECONNECT;
        const bool clear = request == ConnectionRequest::CLEAR;
        const auto next = restart ? EndpointState::CONNECTING : EndpointState::NOT_CONNECTED;
        {
            std::lock_guard lock(port->mutex);

            if (port->state == EndpointState::CLOSED || port->state == EndpointState::FAILED ||
                (restart && (!port->connectRequested || !port->connectionIntent)) ||
                (!restart && !clear && !port->connectionIntent)) {
                return;
            }

            if (port->closeRequested.load(std::memory_order_acquire)) {
                reject(ErrorCode::CLOSED, "endpoint-closed");
            }

            if (port->tape || port->onDemand || port->onDemandTransition ||
                (port->onDemandPlayback && port->address.empty())) {
                reject(ErrorCode::UNSUPPORTED_PROFILE,
                       port->tape ? "tape-connection-control" : "ondemand-connection-control");
            }

            if (port->connectionRevision == std::numeric_limits<std::uint64_t>::max() ||
                (port->state != next && port->stateChangeCount == port->stateChanges.size())) {
                reject(ErrorCode::RESOURCE_LIMIT, "endpoint-control-admission");
            }

            ++port->connectionRevision;
            port->connectionIntent = restart;

            if (clear) {
                port->clearRevision = port->connectionRevision;
            }

            if (port->state != next) {
                queueStateChange(*port, next);
            }
        }

        port->stateCondition.notify_all();
        wake(port->control);
    });
}

/** Record detached failure and admission cutoff without invoking application code.
 * @param port Detached subscription. @param diagnostic Static/numeric failure.
 * @return False only after CLOSED admission.
 */
bool recordSubscriptionFailure(const std::shared_ptr<detail::SubscriptionPort> &port, Diagnostic diagnostic) noexcept {
    std::lock_guard lock(port->mutex);

    if (port->state == SubscriptionState::CLOSED)
        return false;

    if (port->diagnostic.code == ErrorCode::NONE)
        port->diagnostic = diagnostic;

    publishSubscriptionCutoff(port);

    return true;
}

/** Preserve the existing immediate failure publication on the SDK worker.
 * @param port Detached subscription. @param diagnostic Static/numeric failure.
 */
void failSubscription(const std::shared_ptr<detail::SubscriptionPort> &port, Diagnostic diagnostic) noexcept {
    if (recordSubscriptionFailure(port, diagnostic))
        observeState(port, SubscriptionState::FAILED);
}

/** Host event execution requests failure without dispatching the separate state-observer channel.
 * @param port Detached subscription. @param diagnostic Static/numeric failure, with no application text.
 */
void requestSubscriptionFailure(const std::shared_ptr<detail::SubscriptionPort> &port, Diagnostic diagnostic) noexcept {
    if (recordSubscriptionFailure(port, diagnostic))
        wake(port->control);
}

/** Publish requested failure from worker progress or existing owner retirement.
 * @param port Detached subscription; no callback packet or control lock is held by this caller.
 */
void publishRequestedSubscriptionFailure(const std::shared_ptr<detail::SubscriptionPort> &port) noexcept {
    bool requested;
    {
        std::lock_guard lock(port->mutex);
        requested = port->diagnostic.code != ErrorCode::NONE;
    }

    if (requested)
        observeState(port, SubscriptionState::FAILED);
}

/** Preserve an endpoint's first bounded asynchronous failure.
 * @param port Detached producer state.
 * @param diagnostic Static/numeric failure snapshot.
 */
void failEndpoint(const std::shared_ptr<detail::EndpointPort> &port, Diagnostic diagnostic) noexcept {
    publishEndpointCutoff(port, false);
    notifyConnecting(port);
    {
        std::lock_guard lock(port->mutex);

        if (port->state == EndpointState::CLOSED) {
            return;
        }

        if (port->diagnostic.code == ErrorCode::NONE) {
            port->diagnostic = diagnostic;
        }
    }

    observeState(port, EndpointState::FAILED);
}

/** Allocation-free stack node for creator-thread capture-retirement reentry checks. */
struct RetirementFrame {
    detail::EndpointPort *port; ///< Endpoint currently releasing application captures on this thread.
    RetirementFrame *previous;  ///< Earlier nested cleanup, including A-to-B-to-A cycles.
};

thread_local RetirementFrame *retirementFrame = nullptr; ///< Current thread's active cleanup chain.

/** Track every final accepted callable destruction, including producer-side listener removal. */
class RetirementGuard final {
    RetirementFrame frame_;

    public:
    /** Push one allocation-free nested destruction scope.
     * @param port Endpoint whose accepted callable is being destroyed on this thread.
     */
    explicit RetirementGuard(detail::EndpointPort *port) noexcept : frame_{port, retirementFrame} {
        retirementFrame = &frame_;
    }

    /** Restore the enclosing scope after all application destructors return. */
    ~RetirementGuard() {
        retirementFrame = frame_.previous;
    }
};

/** Inspect the complete nested cleanup chain without allocation or locking.
 * @param port Detached endpoint considered for a blocking await.
 * @return True when that await would wait for its own enclosing callable destruction.
 */
bool retirementReentered(const detail::EndpointPort *port) noexcept {
    for (auto *frame = retirementFrame; frame; frame = frame->previous) {
        if (frame->port == port) {
            return true;
        }
    }

    return false;
}

/** Wait on a detached port's current state without selecting observers or performing lifecycle work.
 * @tparam Port EndpointPort or SubscriptionPort, retaining immutable creator affinity.
 * @tparam State The matching public lifecycle enum; its contiguous range ends with FAILED.
 * @param port Strong ownership lasts through cancellation callback deregistration.
 * @param target Requested current state, not a remembered transition.
 * @param deadline Absolute steady-clock deadline, or max for no deadline.
 * @param stop Application-owned cancellation token.
 * @return One state/diagnostic snapshot with target, terminal, cancellation, deadline precedence.
 */
template <class Port, class State>
StateWaitResult<State> awaitCurrentState(std::shared_ptr<Port> port, State target,
                                         std::chrono::steady_clock::time_point deadline, std::stop_token stop) {
    if (std::this_thread::get_id() != port->owner) {
        reject(ErrorCode::WRONG_THREAD, "state-await-thread");
    }

    if (retirementFrame || detail::subscriptionObserverCallbackActive()) {
        reject(ErrorCode::INVALID_STATE, "state-await-retirement-reentry");
    }

    if (target < State{} || target > State::FAILED) {
        reject(ErrorCode::INVALID_ARGUMENT, "state-await-target");
    }

    // Registration may invoke inline for a pre-cancelled token. It must precede locking the port.
    // This object is destroyed after the later unique_lock, so deregistration cannot join under that lock.
    std::stop_callback cancellation(stop, [port] {
        {
            // Synchronize with the predicate-to-wait interval, even though stop_requested is atomic.
            std::lock_guard lock(port->mutex);
        }

        port->stateCondition.notify_all();
    });
    std::unique_lock lock(port->mutex);

    for (;;) {
        if (port->state == target) {
            return {WaitStatus::REACHED, port->state, port->diagnostic};
        }

        if (port->state == State::CLOSED || port->state == State::FAILED) {
            return {WaitStatus::TERMINAL, port->state, port->diagnostic};
        }

        // Sample time before the monotonic stop flag: an expired result then has a point at which stop was false.
        const auto observedAt = std::chrono::steady_clock::now();

        if (stop.stop_requested()) {
            return {WaitStatus::CANCELLED, port->state, port->diagnostic};
        }

        if (observedAt >= deadline) {
            return {WaitStatus::DEADLINE_EXPIRED, port->state, port->diagnostic};
        }

        if (deadline == std::chrono::steady_clock::time_point::max()) {
            port->stateCondition.wait(lock);
        } else {
            port->stateCondition.wait_until(lock, deadline);
        }
    }
}

/** Retire accepted snapshots outside all locks, then publish actual callback quiescence.
 * @param port Subscription whose worker registration and executing callbacks have already retired.
 * @return True only after accepted and producer-held removed callable captures have all retired.
 */
bool retireSubscription(const std::shared_ptr<detail::SubscriptionPort> &port) noexcept {
    publishSubscriptionCutoff(port);
    publishRequestedSubscriptionFailure(port);
    std::shared_ptr<detail::CallbackSlotPool> callbackPool;
    std::size_t callbackSlot;
    {
        std::lock_guard lock(port->mutex);
        callbackPool = port->callbackPool;
        callbackSlot = port->callbackSlot;
    }

    if (callbackPool) {
        callbackPool->cancel(callbackSlot, {ErrorCode::CALLBACK_CANCELLED, "callback-close"});

        if (!callbackPool->snapshot(callbackSlot).quiescent)
            return false;
    }

    detail::closeSubscriptionObservers(port);
    observeState(port, SubscriptionState::CLOSING);
    std::shared_ptr<const detail::ListenerSnapshot> listeners;
    std::shared_ptr<CallbackExecutor> eventExecutor;
    {
        std::lock_guard lock(port->mutex);
        listeners = std::move(port->listeners);
        eventExecutor = std::move(port->eventExecutor);
    }
    eventExecutor.reset();
    listeners.reset();

    if (port->listenerLedger->count.load(std::memory_order_acquire) != 0 ||
        port->observers.ledger->count.load(std::memory_order_acquire) != 0) {
        return false;
    }

    observeState(port, SubscriptionState::CLOSED);
    {
        std::lock_guard lock(port->mutex);
        listeners = std::move(port->stateListeners.snapshot);
    }

    listeners.reset();

    if (port->stateListeners.ledger->count.load(std::memory_order_acquire) != 0) {
        return false;
    }

    {
        // Publish under the wait predicate's mutex so notification cannot fall between its check and wait.
        std::lock_guard lock(port->mutex);

        if (port->callbackPool) {
            const auto customRevision = port->callbackPool->snapshot(port->callbackSlot).retirementRevision;
            port->callbackSynchronousRetirementRevision =
                customRevision > UINT64_MAX - port->callbackSynchronousRetirementRevision
                    ? UINT64_MAX
                    : customRevision + port->callbackSynchronousRetirementRevision;
            port->callbackPool->release(port->callbackSlot);
            port->callbackPool.reset();
            port->callbackSlot = detail::CallbackSlotPool::NO_SLOT;
        }

        port->statistics->update([](auto &s) {
            s.activeSelectors = 0;
            s.activeDesiredRevision.reset();
            s.sourceEpoch.reset();
            s.final = true;
        });
        port->receivingGrants = {};
        port->history.final = true;
        port->history.state = HistoryObservationState::RETIRED;

        for (auto &range : port->history.ranges)
            range.status.completeDeliveredRange = false;

        port->retired.store(true, std::memory_order_release);
    }

    return true;
}

/** Complete an unserved passive request at the owner retirement boundary. */
void retireLatestRead(detail::EndpointPort &port) noexcept {
    std::shared_ptr<detail::LatestEventRead> request;
    {
        std::lock_guard lock(port.mutex);
        request = std::move(port.latestRead);
    }

    if (request) {
        {
            std::lock_guard lock(request->mutex);
            request->completed = true;
        }
        request->condition.notify_one();
    }
}

constexpr Diagnostic TAPE_LATEST_REQUEST_REFUSAL{ErrorCode::UNSUPPORTED_PROFILE, "latest-event-request-tape"};
constexpr Diagnostic TAPE_HISTORY_SNAPSHOT_REFUSAL{ErrorCode::UNSUPPORTED_PROFILE, "history-snapshot-tape"};

/** Publish exactly one terminal outcome while holding the request mutex. */
bool finishLatestRequest(detail::LatestEventRequestState &request, Diagnostic failure,
                         std::optional<RegisteredEvent> result = std::nullopt) noexcept {
    if (request.done)
        return false;

    request.failure = failure;
    request.result = std::move(result);
    request.done = true;
    request.condition.notify_all();

    return true;
}

/** Admit expiry before other terminal offers. */
bool expireLatestRequest(detail::LatestEventRequestState &request) noexcept {
    return std::chrono::steady_clock::now() >= request.deadline &&
           finishLatestRequest(request, {ErrorCode::REQUEST_TIMED_OUT, "latest-event-request-deadline"});
}

/** Allow an initially offline request to bind only to the first subsequent explicit connection. */
bool advanceLatestRequestEpoch(const detail::EndpointPort &port, detail::LatestEventRequestState &request) noexcept {
    if (request.clearRevision != port.clearRevision)
        return false;

    if (request.connectionRevision == port.connectionRevision)
        return true;

    if (request.boundToSource || !port.connectionIntent || port.connectionRevision < request.connectionRevision ||
        port.connectionRevision - request.connectionRevision != 1)
        return false;

    request.connectionRevision = port.connectionRevision;
    request.boundToSource = true;

    return true;
}

/** Complete an outstanding request before publishing endpoint retirement. */
void retireLatestRequest(detail::EndpointPort &port, std::optional<Diagnostic> sourceFailure) noexcept {
    std::shared_ptr<detail::LatestEventRequestBatch> batch;
    {
        std::lock_guard endpointLock(port.mutex);
        batch = std::move(port.latestEventRequest);

        if (!batch)
            return;

        auto failure = sourceFailure.value_or(Diagnostic{ErrorCode::CLOSED, "latest-event-request-closed"});

        if (port.tape)
            failure = TAPE_LATEST_REQUEST_REFUSAL;
        else if ((sourceFailure || port.state == EndpointState::FAILED) && port.diagnostic.code != ErrorCode::NONE)
            failure = port.diagnostic;

        for (const auto &request : batch->requests) {
            std::lock_guard requestLock(request->mutex);

            if (request->done || expireLatestRequest(*request))
                continue;

            const bool sameSource = port.tape || advanceLatestRequestEpoch(port, *request);
            const auto current =
                sameSource ? failure : Diagnostic{ErrorCode::REQUEST_CANCELLED, "latest-event-request-source-change"};
            static_cast<void>(finishLatestRequest(*request, current));
        }
    }
    batch->demand.reset();
}

/** Publish one terminal snapshot outcome under the operation's completion mutex. */
bool finishHistorySnapshot(detail::HistorySnapshotOperation &operation, Diagnostic failure = {},
                           HistorySnapshot<RegisteredEvent> result = {}) noexcept {
    if (operation.done)
        return false;

    operation.failure = failure;
    operation.result = std::move(result);
    operation.done = true;
    operation.condition.notify_all();

    return true;
}

bool expireHistorySnapshot(detail::HistorySnapshotOperation &operation) noexcept {
    if (std::chrono::steady_clock::now() < operation.deadline)
        return false;

    return finishHistorySnapshot(operation, {operation.passive ? ErrorCode::WORK_LIMIT : ErrorCode::REQUEST_TIMED_OUT,
                                             "history-snapshot-deadline"});
}

/** Recheck accepted endpoint state under endpoint then completion locking. */
void checkHistorySnapshotFence(const detail::EndpointPort &port, detail::HistorySnapshotOperation &operation) noexcept {
    if (operation.done || expireHistorySnapshot(operation))
        return;

    if (port.closeRequested.load(std::memory_order_acquire)) {
        finishHistorySnapshot(operation, {ErrorCode::CLOSED, "history-snapshot-closed"});

        return;
    }

    if (port.state == EndpointState::FAILED) {
        finishHistorySnapshot(operation, port.diagnostic);

        return;
    }

    if (!operation.passive && !operation.boundToConnection && port.connectionIntent &&
        port.connectionRevision > operation.connectionRevision &&
        port.connectionRevision - operation.connectionRevision == 1) {
        operation.connectionRevision = port.connectionRevision;
        operation.boundToConnection = true;
    }

    if (operation.connectionRevision != port.connectionRevision || operation.clearRevision != port.clearRevision) {
        const Diagnostic failure = operation.passive
                                       ? Diagnostic{}
                                       : Diagnostic{ErrorCode::REQUEST_CANCELLED, "history-snapshot-source-change"};
        finishHistorySnapshot(operation, failure);
    }
}

/** Close detached waiters before publishing endpoint retirement. */
void retireHistorySnapshots(detail::EndpointPort &port, std::optional<Diagnostic> failure) noexcept {
    std::shared_ptr<detail::HistorySnapshotOperation> read;
    std::vector<std::shared_ptr<detail::HistorySnapshotOperation>> requests;
    {
        std::lock_guard lock(port.mutex);
        read = std::move(port.historySnapshotRead);
        requests.swap(port.historySnapshotRequests);
    }

    const auto retire = [&](const std::shared_ptr<detail::HistorySnapshotOperation> &operation) {
        if (operation) {
            std::lock_guard lock(operation->mutex);
            static_cast<void>(expireHistorySnapshot(*operation));
            finishHistorySnapshot(*operation,
                                  failure.value_or(Diagnostic{ErrorCode::CLOSED, "history-snapshot-closed"}));
            operation->demand.reset();
        }
    };
    retire(read);

    for (const auto &request : requests)
        retire(request);
}

/** Retire all producer snapshots after the endpoint's native/receiver owners are gone.
 * @param port Detached endpoint.
 * @param result Actual detached local outcome.
 * @param latestSourceFailure Actual terminal native cause for a still-pending latest-event request.
 * @return True only after every native, selected and producer-held callable capture has retired.
 */
bool retireEndpoint(const std::shared_ptr<detail::EndpointPort> &port, CloseResult result,
                    std::optional<Diagnostic> latestSourceFailure = std::nullopt) noexcept {
    if (port->retired.load(std::memory_order_acquire)) {
        return true;
    }

    publishEndpointCutoff(port, false);
    bool expected = false;
    port->retirementClaimed.compare_exchange_strong(expected, true, std::memory_order_acq_rel);

    if (port->retirementOnMain.load(std::memory_order_acquire) && std::this_thread::get_id() != port->owner) {
        return false;
    }

    RetirementGuard guard(port.get());
    retireLatestRead(*port);
    retireLatestRequest(*port, latestSourceFailure);
    retireHistorySnapshots(*port, latestSourceFailure);
    finishOnDemandPlayback(port);
    notifyConnecting(port);
    observeState(port, EndpointState::CLOSING);

    bool complete = true;
    {
        std::lock_guard lock(port->mutex);

        if (!port->retirementResultPrepared) {
            result.deadlineExpired = result.deadlineExpired || port->terminal.deadlineExpired;
            result.drained = result.drained && !result.deadlineExpired;
            port->terminal = result;
            port->retirementResultPrepared = true;
        }
    }

    for (std::size_t index = 0; index < port->subscriptions.size(); ++index) {
        std::shared_ptr<detail::SubscriptionPort> subscription;
        {
            std::lock_guard lock(port->mutex);
            subscription = port->subscriptions[index];
        }

        if (subscription && !subscription->retired.load(std::memory_order_acquire)) {
            complete = retireSubscription(subscription) && complete;
        }
    }

    if (!complete) {
        return false;
    }

    {
        std::lock_guard lock(port->mutex);
        port->terminal.diagnostic = port->diagnostic;
    }

    std::shared_ptr<CallbackExecutor> eventExecutor;
    {
        std::lock_guard lock(port->mutex);
        eventExecutor = std::move(port->eventExecutor);
    }
    eventExecutor.reset();
    observeState(port,
                 port->terminal.diagnostic.code == ErrorCode::NONE ? EndpointState::CLOSED : EndpointState::FAILED);
    std::shared_ptr<const detail::ListenerSnapshot> listeners;
    std::shared_ptr<const detail::ListenerSnapshot> replayListeners;
    {
        std::lock_guard lock(port->mutex);
        listeners = std::move(port->stateListeners.snapshot);
        replayListeners = std::move(port->onDemandListeners.snapshot);
    }

    listeners.reset();
    replayListeners.reset();

    if (port->stateListeners.ledger->count.load(std::memory_order_acquire) != 0 ||
        (port->onDemandListeners.ledger && port->onDemandListeners.ledger->count.load(std::memory_order_acquire) != 0))
        return false;

    {
        // Publish under the wait predicate's mutex so notification cannot fall between its check and wait.
        std::lock_guard lock(port->mutex);
        port->statistics.final = true;
        port->statistics.observedAt = std::chrono::steady_clock::now();
        port->retired.store(true, std::memory_order_release);
    }
    port->retiredCondition.notify_all();
    wake(port->control);

    return true;
}

/** Observe producer-held callable leases after accepted snapshots have been cleared.
 * @param port Detached closed endpoint, protected by its mutex for the slot scan.
 * @return True only when all independently charged callable boxes have been destroyed.
 */
bool capturesRetired(const detail::EndpointPort &port) noexcept {
    if (!port.stateListeners.snapshot && port.stateListeners.ledger->count.load(std::memory_order_acquire) != 0) {
        return false;
    }

    if (!port.onDemandListeners.snapshot && port.onDemandListeners.ledger &&
        port.onDemandListeners.ledger->count.load(std::memory_order_acquire) != 0)
        return false;

    return std::ranges::all_of(port.subscriptions, [](const auto &subscription) {
        if (!subscription) {
            return true;
        }

        std::lock_guard lock(subscription->mutex);

        return subscription->listenerLedger->count.load(std::memory_order_acquire) == 0 &&
               subscription->observers.ledger->count.load(std::memory_order_acquire) == 0 &&
               (subscription->stateListeners.snapshot ||
                subscription->stateListeners.ledger->count.load(std::memory_order_acquire) == 0);
    });
}

/** Finish an already claimed inactive creator-thread cleanup without starting a worker.
 * @param port Detached endpoint; runtime control gate published MAIN ownership before calling.
 */
void finishInactiveRetirement(const std::shared_ptr<detail::EndpointPort> &port) {
    while (!retireEndpoint(port, CloseResult{true})) {
        std::unique_lock lock(port->mutex);
        port->retiredCondition.wait(lock, [&] {
            return capturesRetired(*port);
        });
    }
}

/** TLS wire octets are observable, but the backend does not count plaintext QTP. */
void markTlsProtocolCounters(transport::ConnectionStatistics &statistics) noexcept {
    using core::StatisticAvailability;
    statistics.readMessages.availability = StatisticAvailability::UNSUPPORTED;
    statistics.writtenMessages.availability = StatisticAvailability::UNSUPPORTED;
    statistics.readDataRecords.availability = StatisticAvailability::UNSUPPORTED;
    statistics.writtenSubscriptionRecords.availability = StatisticAvailability::UNSUPPORTED;
}

/** Translate original recovery evidence without retaining its source owner.
 * @param value Existing static/numeric recovery failure.
 * @return Detached high-level diagnostic preserving original native/nested categories.
 */
Diagnostic recoveryDiagnostic(const transport::RecoveryDiagnostic &value) noexcept {
    auto code = ErrorCode::TRANSPORT_FAILURE;

    switch (value.error) {
    case transport::RecoveryError::NONE:
        code = ErrorCode::NONE;
        break;
    case transport::RecoveryError::RESOURCE_LIMIT:
        code = ErrorCode::RESOURCE_LIMIT;
        break;
    case transport::RecoveryError::WORK_LIMIT:
        code = ErrorCode::WORK_LIMIT;
        break;
    case transport::RecoveryError::ALLOCATION_FAILURE:
        code = ErrorCode::ALLOCATION_FAILURE;
        break;
    case transport::RecoveryError::PROTOCOL_FAILURE:
    case transport::RecoveryError::AUTHENTICATION:
        code = ErrorCode::PROTOCOL_FAILURE;
        break;
    case transport::RecoveryError::UNSUPPORTED_PROFILE:
    case transport::RecoveryError::INVALID_CONFIGURATION:
        code = ErrorCode::UNSUPPORTED_PROFILE;
        break;
    default:
        break;
    }

    return {code, value.stage, value.transport.nativeCode, static_cast<std::uint32_t>(value.error)};
}

/** Classify a real queue refusal without weakening its failure to an endless retry.
 * @param error Original queue category.
 * @param stage Static API checkpoint.
 * @return Detached category and original enum ordinal.
 */
Diagnostic queueDiagnostic(mux::QueueError error, std::string_view stage) noexcept {
    const auto code = error == mux::QueueError::WORK_LIMIT           ? ErrorCode::WORK_LIMIT
                      : error == mux::QueueError::ALLOCATION_FAILURE ? ErrorCode::ALLOCATION_FAILURE
                                                                     : ErrorCode::RESOURCE_LIMIT;

    return {code, stage, 0, static_cast<std::uint32_t>(error)};
}

/** Reject producer mutations after either logical or enclosing endpoint cutoff.
 * @param port Detached subscription, protected by its mutex during mutation.
 */
void requireOpen(const detail::SubscriptionPort &port) {
    const auto endpoint = port.endpoint.lock();

    if (port.closeRequested.load(std::memory_order_acquire) || port.retired.load(std::memory_order_acquire) ||
        !endpoint || endpoint->closeRequested.load(std::memory_order_acquire) ||
        endpoint->retired.load(std::memory_order_acquire)) {
        reject(ErrorCode::CLOSED, "subscription-closed");
    }
}

/** Prepare a detached state-observer reservation before publishing its owner.
 * @param endpoint Enclosing endpoint whose wait includes final capture retirement.
 * @param maximum Explicit positive count of accepted and still selected/retiring observers.
 * @return Empty state-observer selection and its independent detached ledger.
 */
detail::StateListeners makeStateListeners(const std::shared_ptr<detail::EndpointPort> &endpoint, std::size_t maximum) {
    detail::StateListeners result;
    result.ledger = std::make_shared<detail::ListenerLedger>();
    result.ledger->maximum = maximum;
    result.ledger->control = endpoint->control;
    result.ledger->endpoint = endpoint;
    result.snapshot = std::make_shared<const detail::ListenerSnapshot>();

    return result;
}

/** Check state-observer admission while the enclosing port mutex is held.
 * @tparam Port Detached endpoint or subscription port.
 * @param port Owner whose close cutoff also fences ordinary observer admission.
 */
template <class Port> void requireStateOpen(const Port &port) {
    if constexpr (std::is_same_v<Port, detail::SubscriptionPort>) {
        requireOpen(port);
    } else if (port.closeRequested.load(std::memory_order_acquire) || port.retired.load(std::memory_order_acquire)) {
        reject(ErrorCode::CLOSED, "endpoint-closed");
    }
}

/** Add one bounded advisory observer without copying or destroying application functors under locks.
 * @tparam Port Detached endpoint or subscription port.
 * @tparam Function Exact public state-observer callable type.
 * @param port Owner of the accepted snapshot.
 * @param listener Owning nonempty callable, moved into one charged shared box.
 * @return Non-reused identity; throws Error for invalid input, closed admission or exhausted capacity.
 */
template <class Port, class Function>
std::uint64_t addStateListener(const std::shared_ptr<Port> &port, Function listener,
                               detail::StateListeners Port::*member = &Port::stateListeners) {
    return producerAction([&]() -> std::uint64_t {
        if (!listener) {
            reject(ErrorCode::INVALID_ARGUMENT, "state-change-listener");
        }

        const auto ledger = (port.get()->*member).ledger;
        {
            std::lock_guard lock(port->mutex);
            requireStateOpen(*port);
            auto count = ledger->count.load(std::memory_order_acquire);

            do {
                if (count >= ledger->maximum) {
                    reject(ErrorCode::RESOURCE_LIMIT, "state-change-listener-count");
                }
            } while (!ledger->count.compare_exchange_weak(count, count + 1, std::memory_order_acq_rel));
        }

        std::shared_ptr<detail::ListenerBox> callback;

        try {
            callback = std::make_shared<detail::ListenerBox>(ledger, std::move(listener));
        } catch (...) {
            releaseListenerReservation(ledger);
            throw;
        }

        std::shared_ptr<const detail::ListenerSnapshot> previous;
        std::uint64_t id = 0;
        {
            std::lock_guard lock(port->mutex);
            requireStateOpen(*port);
            auto &state = port.get()->*member;

            if (state.nextListener == std::numeric_limits<std::uint64_t>::max()) {
                reject(ErrorCode::RESOURCE_LIMIT, "state-change-listener-identity");
            }

            auto candidate = std::make_shared<detail::ListenerSnapshot>(*state.snapshot);
            id = state.nextListener;
            candidate->push_back({id, callback});
            previous = std::move(state.snapshot);
            state.snapshot = std::move(candidate);
            ++state.nextListener;
        }

        previous.reset();

        return id;
    });
}

/** Remove an advisory observer without revoking an already selected invocation.
 * @tparam Port Detached endpoint or subscription port.
 * @param port Owner of the accepted snapshot, possibly already closed.
 * @param id Non-reused state-observer identity; absence is an idempotent no-op.
 */
template <class Port>
void removeStateListener(const std::shared_ptr<Port> &port, std::uint64_t id,
                         detail::StateListeners Port::*member = &Port::stateListeners) {
    producerAction([&] {
        std::shared_ptr<const detail::ListenerSnapshot> previous;
        {
            std::lock_guard lock(port->mutex);
            auto &snapshot = (port.get()->*member).snapshot;

            if (!snapshot) {
                return;
            }

            const auto found = std::ranges::find(*snapshot, id, &detail::ListenerEntry::id);

            if (found == snapshot->end()) {
                return;
            }

            auto candidate = std::make_shared<detail::ListenerSnapshot>(*snapshot);
            candidate->erase(candidate->begin() + (found - snapshot->begin()));
            previous = std::move(snapshot);
            snapshot = std::move(candidate);
        }

        previous.reset();
    });
}

/** Validate and own one exact canonical ASCII selector before publication.
 * @param symbol Caller text, borrowed only for validation/copy.
 * @param maximumUnits Explicit runtime selector ceiling.
 * @return Owned exact UTF16 spelling, without case folding or normalization.
 */
std::u16string exactSymbol(std::string_view symbol, std::size_t maximumUnits) {
    if (symbol.empty() || symbol.size() > maximumUnits || symbol.front() == '*' ||
        !std::ranges::all_of(symbol, [](unsigned char value) {
            return value >= FIRST_PRINTABLE_ASCII && value <= LAST_PRINTABLE_ASCII;
        })) {
        reject(ErrorCode::INVALID_ARGUMENT, "subscription-symbol");
    }

    return {symbol.begin(), symbol.end()};
}

/** Accepted desired-state mutation kind; there is no producer command FIFO. */
using detail::SymbolMutation;
enum class ChangeDispatch { ENABLED, NO_OBSERVERS };

/** Validate a typed value before copying caller-owned text or publishing any desired state.
 * @param port Detached logical owner with immutable selector bounds.
 * @param kind Explicit selector kind.
 * @param source Stored indexed source, zero otherwise.
 * @param text Exact borrowed spelling.
 * @param mutation Removal does not repeat regional representability checks.
 */
void validateSelector(const detail::SubscriptionPort &port, SubscriptionSymbolKind kind, std::int32_t source,
                      std::u16string_view text, SymbolMutation mutation) {
    const auto endpoint = port.endpoint.lock();

    if (kind == SubscriptionSymbolKind::TIME_SERIES && (port.timeSeries || !endpoint ||
                                                        (endpoint->options.contract != DeliveryContract::HISTORY &&
                                                         endpoint->options.contract != DeliveryContract::MIXED) ||
                                                        !std::ranges::all_of(port.eventTypes, isTimeSeriesEventType))) {
        reject(ErrorCode::UNSUPPORTED_PROFILE, "subscription-time-series");
    }

    if (kind == SubscriptionSymbolKind::TIME_SERIES && endpoint &&
        endpoint->options.contract == DeliveryContract::MIXED && !port.snapshotDemand)
        reject(ErrorCode::UNSUPPORTED_PROFILE, "subscription-mixed-use-time-series-subscription");

    if (port.timeSeries && kind != SubscriptionSymbolKind::PLAIN) {
        reject(ErrorCode::UNSUPPORTED_PROFILE, "subscription-time-series-nested-symbol");
    }

    if (kind == SubscriptionSymbolKind::ALL && !endpoint) {
        reject(ErrorCode::CLOSED, "subscription-closed");
    }

    if (kind == SubscriptionSymbolKind::ALL) {
        if (!endpoint || !endpoint->options.enableWildcard || endpoint->options.contract != DeliveryContract::STREAM) {
            reject(ErrorCode::UNSUPPORTED_PROFILE, "subscription-wildcard");
        }

        return;
    }

    if (text.empty() || text.size() > port.maximumSymbolUnits || text.front() == u'*' ||
        !std::ranges::all_of(text, [](char16_t unit) {
            return unit >= FIRST_PRINTABLE_ASCII && unit <= LAST_PRINTABLE_ASCII;
        })) {
        reject(ErrorCode::INVALID_ARGUMENT, "subscription-symbol");
    }

    if (mutation != SymbolMutation::REMOVE && endpoint) {
        if (const auto *candleRoutes = port.candleRouteView()) {
            if (source > 0 && endpoint->options.contract != DeliveryContract::MIXED)
                reject(ErrorCode::UNSUPPORTED_PROFILE, "subscription-candle-source");

            if (source <= 0)
                (void)detail::resolveReceivingCandle(*candleRoutes, text);
        }

        if (endpoint->receivingBytes) {
            const auto validate = [&](DeliveryContract family, detail::EventSelection selection) {
                if (!static_cast<unsigned>(selection))
                    return;

                const auto catalog = endpoint->receivingBytes->profile->catalog(family);

                if (!catalog)
                    reject(ErrorCode::UNSUPPORTED_PROFILE, "subscription-unregistered-event");

                if (!detail::receivingByteSymbolRepresentable(*catalog, selection, text))
                    reject(ErrorCode::INVALID_ARGUMENT, "subscription-symbol-representation");
            };

            if (endpoint->options.contract == DeliveryContract::MIXED) {
                const auto split =
                    detail::splitMixedEventSelection(port.eventSelection, port.timeSeries || port.snapshotDemand);
                validate(DeliveryContract::TICKER, split.ticker);
                validate(DeliveryContract::STREAM, split.stream);
                validate(DeliveryContract::HISTORY, split.history);
            } else {
                validate(endpoint->options.contract, port.eventSelection);
            }
        } else {
            detail::validateReceivingSymbol(endpoint->options.eventRegistry ? &*endpoint->options.eventRegistry
                                                                            : nullptr,
                                            port.eventSelection, text);
        }
    }
}

/** Validate every argument before preparing or publishing the immutable candidate. */
template <class Validate>
void mutateDesired(const std::shared_ptr<detail::SubscriptionPort> &port, detail::DesiredInputs inputs,
                   SymbolMutation mutation, Validate validate, ChangeDispatch dispatch = ChangeDispatch::ENABLED) {
    producerAction([&] {
        {
            detail::SubscriptionObserverAdmission admission(port->changes);
            std::lock_guard lock(port->mutex);
            validate();
            requireOpen(*port);
            detail::mutateSubscriptionDesiredLocked(*port, inputs, mutation, port->fromTime);
        }
        wake(port->control);

        if (dispatch == ChangeDispatch::ENABLED)
            detail::dispatchSubscriptionChanges(port->changes);
    });
}

detail::DesiredInput plainAscii(const std::string_view &text) noexcept {
    return {SubscriptionSymbolKind::PLAIN, 0, 0, {}, text};
}

void mutateSymbols(const std::shared_ptr<detail::SubscriptionPort> &port, std::span<const std::string_view> inputs,
                   SymbolMutation mutation) {
    mutateDesired(port, detail::desiredInputs<std::string_view, plainAscii>(inputs), mutation, [&] {
        std::size_t longest = 0;

        for (const auto input : inputs) {
            if (input.empty() || input.size() > port->maximumSymbolUnits)
                reject(ErrorCode::INVALID_ARGUMENT, "subscription-symbol");

            longest = std::max(longest, input.size());
        }

        const auto bytes = detail::desiredArrayBytes<char16_t>(longest);
        detail::DesiredCredit credit(port->desiredBytes, detail::unavoidableDesiredBytes(*port), bytes);
        auto backing = credit.backing(bytes);
        std::vector<char16_t> text(longest);

        for (const auto input : inputs) {
            std::ranges::transform(input, text.begin(), [](unsigned char c) {
                return static_cast<char16_t>(c);
            });
            validateSelector(*port, SubscriptionSymbolKind::PLAIN, 0, {text.data(), input.size()}, mutation);
        }
    });
}

void mutateSelectors(const std::shared_ptr<detail::SubscriptionPort> &port,
                     std::span<const SubscriptionSelector> inputs, SymbolMutation mutation,
                     ChangeDispatch dispatch = ChangeDispatch::ENABLED) {
    if (!port->desiredBytes && inputs.size() > port->maximumSymbols)
        reject(ErrorCode::RESOURCE_LIMIT, "subscription-selector-arguments");

    mutateDesired(
        port, detail::desiredInputs<SubscriptionSelector, detail::DesiredInput::from>(inputs), mutation,
        [&] {
            for (const auto &input : inputs)
                validateSelector(*port, input.kind(), input.sourceId().value_or(0), input.eventSymbol(), mutation);
        },
        dispatch);
}

detail::DesiredInput plainCandle(const events::CandleSymbol &input) noexcept {
    return {SubscriptionSymbolKind::PLAIN, 0, 0, input.getSymbol().value_or(std::u16string_view{}), {}};
}

void mutateCandleSymbols(const std::shared_ptr<detail::SubscriptionPort> &port,
                         std::span<const events::CandleSymbol> inputs, SymbolMutation mutation) {
    mutateDesired(port, detail::desiredInputs<events::CandleSymbol, plainCandle>(inputs), mutation, [&] {
        for (const auto &input : inputs) {
            const auto text = input.getSymbol();
            validateSelector(*port, SubscriptionSymbolKind::PLAIN, 0, text.value_or(std::u16string_view{}), mutation);

            if (port->candleRouteView() && events::CandleSymbol::valueOf(text).getPeriod() != input.getPeriod())
                reject(ErrorCode::UNSUPPORTED_PROFILE, "subscription-candle-period");
        }
    });
}

} // namespace

Error::Error(Diagnostic diagnostic) : std::runtime_error(diagnostic.stage.data()), diagnostic_(diagnostic) {
}

Diagnostic Error::diagnostic() const noexcept {
    return diagnostic_;
}

namespace detail {

/** Reserve the first absolute drain deadline before publishing its monotonic cutoff.
 * A listener may block the SDK worker; that delay must not restart the admitted close allowance.
 * @param port Detached endpoint whose immutable drain policy remains available.
 */
void publishEndpointCutoff(const std::shared_ptr<detail::EndpointPort> &port, bool drain) noexcept {
    const auto admitted = drain ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    std::lock_guard fence(port->credentialCloseMutex);

    if (!drain)
        port->callbackAbortCutoff = true;

    if (drain) {
        const auto deadline = admitted + port->options.drainTimeout;
        std::chrono::steady_clock::duration::rep expected = 0;
        port->closeDeadline.compare_exchange_strong(expected, deadline.time_since_epoch().count(),
                                                    std::memory_order_acq_rel);
    }

    port->closeRequested.store(true, std::memory_order_release);
}

void publishSubscriptionCutoff(const std::shared_ptr<detail::SubscriptionPort> &port) noexcept {
    const auto endpoint = port->endpoint.lock();

    if (endpoint) {
        std::lock_guard cutoff(endpoint->credentialCloseMutex);
        port->closeRequested.store(true, std::memory_order_release);
    } else {
        port->closeRequested.store(true, std::memory_order_release);
    }
}

void applyCallbackPolicies(RuntimeControl &control, std::span<SubscriptionPort *const> targets, bool custom,
                           bool bytePolicy) {
    auto pool = custom ? callbackPool(control, bytePolicy, targets) : control.callbackPool;

    if (pool) {
        pool->applyPolicy(targets, custom);
        control.callbackPool = std::move(pool);
    }
}

ListenerBox::~ListenerBox() {
    const auto endpoint = ledger->endpoint.lock();
    RetirementGuard guard(endpoint.get());
    function.emplace<0>();
    releaseListenerReservation(ledger);
}
} // namespace detail

template <class Event>
Subscription<Event>::Subscription(std::shared_ptr<detail::SubscriptionPort> port) noexcept : port_(std::move(port)) {
}

template <class Event> SubscriptionSnapshot Subscription<Event>::getSnapshot() const {
    return producerAction([&] {
        std::lock_guard lock(port_->mutex);

        return detail::subscriptionSnapshotLocked(*port_);
    });
}

template <class Event> std::int64_t Subscription<Event>::getFromTime() const {
    std::lock_guard lock(port_->mutex);

    if (!port_->timeSeries)
        reject(ErrorCode::UNSUPPORTED_PROFILE, "subscription-time-series-mode");

    return *port_->fromTime;
}

template <class Event> void Subscription<Event>::setFromTime(std::int64_t fromTime) {
    producerAction([&] {
        {
            detail::SubscriptionObserverAdmission admission(port_->changes);
            std::lock_guard lock(port_->mutex);
            requireOpen(*port_);
            detail::replaceSubscriptionFromTimeLocked(*port_, fromTime);
        }
        wake(port_->control);
        detail::dispatchSubscriptionChanges(port_->changes);
    });
}

template <class Event> SubscriptionStatistics Subscription<Event>::getStatistics() const noexcept {
    return port_->statistics->snapshot();
}

template <class Event>
std::optional<std::chrono::milliseconds> Subscription<Event>::getAggregationPeriod() const noexcept {
    std::lock_guard lock(port_->statistics->mutex);

    return port_->statistics->subscriptionAggregationPeriod;
}

template <class Event> void Subscription<Event>::setAggregationPeriod(std::optional<std::chrono::milliseconds> period) {
    if (period && (period->count() < 0 || *period > MAXIMUM_LOCAL_AGGREGATION_PERIOD))
        reject(ErrorCode::INVALID_ARGUMENT, "subscription-local-aggregation-period");

    {
        std::lock_guard lock(port_->mutex);
        requireOpen(*port_);
        std::lock_guard statisticsLock(port_->statistics->mutex);
        port_->statistics->subscriptionAggregationPeriod = period;
    }
    wake(port_->control);
}

template <class Event>
std::optional<std::chrono::milliseconds> Subscription<Event>::getAggregationPeriodInfo() const noexcept {
    std::lock_guard lock(port_->statistics->mutex);

    return port_->statistics->deliveredAggregationPeriod;
}

template <class Event> HistorySubscriptionSnapshot Subscription<Event>::getHistorySnapshot() const {
    return producerAction([&] {
        return detail::copyHistorySnapshot(port_);
    });
}

template <class Event> std::vector<EventType> Subscription<Event>::getEventTypes() const {
    return producerAction([&] {
        return port_->eventTypes;
    });
}

template <class Event> bool Subscription<Event>::containsEventType(EventType type) const noexcept {
    return std::ranges::find(port_->eventTypes, type) != port_->eventTypes.end();
}

template <class Event>
typename Subscription<Event>::ChangeListenerId Subscription<Event>::addChangeListener(ChangeListener listener) {
    return producerAction([&] {
        return detail::addSubscriptionObserver(port_, std::move(listener));
    });
}

template <class Event> void Subscription<Event>::removeChangeListener(ChangeListenerId id) {
    producerAction([&] {
        detail::removeSubscriptionObserver(port_, id);
    });
}

template <class Event> Diagnostic Subscription<Event>::getChangeDiagnostic() const noexcept {
    std::lock_guard lock(port_->changes->mutex);

    return port_->observers.diagnostic;
}

template <class Event>
typename Subscription<Event>::StateChangeListenerId
Subscription<Event>::addStateChangeListener(StateChangeListener listener) {
    return addStateListener(port_, std::move(listener));
}

template <class Event> void Subscription<Event>::removeStateChangeListener(StateChangeListenerId id) {
    removeStateListener(port_, id);
}

template <class Event> Diagnostic Subscription<Event>::getStateChangeDiagnostic() const noexcept {
    std::lock_guard lock(port_->mutex);

    return port_->stateListeners.diagnostic;
}

template <class Event> Subscription<Event>::~Subscription() {
    close();
}

template <class Event>
typename Subscription<Event>::ListenerId Subscription<Event>::addEventListener(Listener listener) {
    return producerAction([&]() -> ListenerId {
        if (!listener) {
            reject(ErrorCode::INVALID_ARGUMENT, "subscription-listener");
        }

        auto ledger = port_->listenerLedger;
        {
            std::lock_guard lock(port_->mutex);
            requireOpen(*port_);
            auto count = ledger->count.load(std::memory_order_acquire);

            do {
                if (count >= ledger->maximum) {
                    reject(ErrorCode::RESOURCE_LIMIT, "subscription-listener-count");
                }
            } while (!ledger->count.compare_exchange_weak(count, count + 1, std::memory_order_acq_rel));
        }

        std::shared_ptr<detail::ListenerBox> callback;

        try {
            callback = std::make_shared<detail::ListenerBox>(ledger, std::move(listener));
        } catch (...) {
            releaseListenerReservation(ledger);
            throw;
        }

        std::shared_ptr<const detail::ListenerSnapshot> previous;
        ListenerId id = 0;
        {
            std::lock_guard lock(port_->mutex);
            requireOpen(*port_);

            if (port_->nextListener == std::numeric_limits<ListenerId>::max()) {
                reject(ErrorCode::RESOURCE_LIMIT, "subscription-listener-identity");
            }

            auto candidate = std::make_shared<detail::ListenerSnapshot>(*port_->listeners);
            id = port_->nextListener;
            candidate->push_back({id, callback});
            previous = std::move(port_->listeners);
            port_->listeners = std::move(candidate);
            ++port_->nextListener;
        }

        previous.reset();
        wake(port_->control);

        return id;
    });
}

template <class Event> void Subscription<Event>::removeEventListener(ListenerId id) {
    producerAction([&] {
        std::shared_ptr<const detail::ListenerSnapshot> previous;
        {
            std::lock_guard lock(port_->mutex);
            requireOpen(*port_);
            const auto found = std::ranges::find(*port_->listeners, id, &detail::ListenerEntry::id);

            if (found == port_->listeners->end()) {
                return;
            }

            auto candidate = std::make_shared<detail::ListenerSnapshot>(*port_->listeners);
            candidate->erase(candidate->begin() + (found - port_->listeners->begin()));
            previous = std::move(port_->listeners);
            port_->listeners = std::move(candidate);
        }

        previous.reset();
        wake(port_->control);
    });
}

template <class Event> void Subscription<Event>::addSymbols(std::string_view symbol) {
    mutateSymbols(port_, std::span(&symbol, 1), SymbolMutation::ADD);
}

template <class Event> void Subscription<Event>::addSymbols(std::initializer_list<std::string_view> symbols) {
    mutateSymbols(port_, std::span(symbols.begin(), symbols.size()), SymbolMutation::ADD);
}

template <class Event> void Subscription<Event>::removeSymbols(std::string_view symbol) {
    mutateSymbols(port_, std::span(&symbol, 1), SymbolMutation::REMOVE);
}

template <class Event> void Subscription<Event>::setSymbols(std::initializer_list<std::string_view> symbols) {
    mutateSymbols(port_, std::span(symbols.begin(), symbols.size()), SymbolMutation::REPLACE);
}

template <class Event> void Subscription<Event>::addSymbols(const events::CandleSymbol &symbol) {
    mutateCandleSymbols(port_, std::span(&symbol, 1), SymbolMutation::ADD);
}

template <class Event> void Subscription<Event>::addCandleSymbols(std::span<const events::CandleSymbol> symbols) {
    mutateCandleSymbols(port_, symbols, SymbolMutation::ADD);
}

template <class Event> void Subscription<Event>::removeSymbols(const events::CandleSymbol &symbol) {
    mutateCandleSymbols(port_, std::span(&symbol, 1), SymbolMutation::REMOVE);
}

template <class Event> void Subscription<Event>::setCandleSymbols(std::span<const events::CandleSymbol> symbols) {
    mutateCandleSymbols(port_, symbols, SymbolMutation::REPLACE);
}

template <class Event> void Subscription<Event>::addSelectors(std::span<const SubscriptionSelector> selectors) {
    mutateSelectors(port_, selectors, SymbolMutation::ADD);
}

template <class Event> void Subscription<Event>::setSelectors(std::span<const SubscriptionSelector> selectors) {
    mutateSelectors(port_, selectors, SymbolMutation::REPLACE);
}

template <class Event> void Subscription<Event>::setAttachedSelectors(std::span<const SubscriptionSelector> selectors) {
    mutateSelectors(port_, selectors, SymbolMutation::REPLACE, ChangeDispatch::NO_OBSERVERS);
}

template <class Event> void Subscription<Event>::removeSelector(const SubscriptionSelector &selector) {
    mutateSelectors(port_, std::span(&selector, 1), SymbolMutation::REMOVE);
}

template <class Event> void Subscription<Event>::clearSymbols() {
    mutateSymbols(port_, {}, SymbolMutation::REPLACE);
}

template <class Event> void Subscription<Event>::close() noexcept {
    if (port_) {
        publishSubscriptionCutoff(port_);
        detail::closeSubscriptionObservers(port_, false);
        wake(port_->control);
    }
}

template <class Event> SubscriptionState Subscription<Event>::getState() const noexcept {
    std::lock_guard lock(port_->mutex);

    return port_->state;
}

template <class Event>
StateWaitResult<SubscriptionState> Subscription<Event>::awaitState(SubscriptionState target,
                                                                   std::chrono::steady_clock::time_point deadline,
                                                                   std::stop_token stop) const {
    return awaitCurrentState(port_, target, deadline, stop);
}

template <class Event> Diagnostic Subscription<Event>::getDiagnostic() const noexcept {
    std::lock_guard lock(port_->mutex);

    return port_->diagnostic;
}

std::shared_ptr<detail::SubscriptionPort> Feed::createSubscriptionPort(EventType type) {
    return createSubscriptionPort(std::span(&type, 1), false);
}

std::shared_ptr<Subscription<RegisteredEvent>> Feed::createSubscription(std::span<const EventType> types) {
    return producerAction([&] {
        auto subscription = std::shared_ptr<Subscription<RegisteredEvent>>(new Subscription<RegisteredEvent>({}));
        subscription->port_ = createSubscriptionPort(types, true);

        return subscription;
    });
}

std::shared_ptr<Subscription<RegisteredEvent>> Feed::createSubscription(std::initializer_list<EventType> types) {
    return createSubscription(std::span(types.begin(), types.size()));
}

std::shared_ptr<Subscription<RegisteredEvent>> Feed::createCatalogSubscription() {
    if (port_->options.contract != DeliveryContract::MIXED)
        reject(ErrorCode::UNSUPPORTED_PROFILE, "subscription-mixed-catalog");

    constexpr auto types = [] {
        std::array<EventType, std::popcount(static_cast<unsigned>(detail::EventSelection::ALL))> result{};

        for (std::size_t i = 0; i < result.size(); ++i)
            result[i] = static_cast<EventType>(i);

        return result;
    }();

    return createSubscription(types);
}

std::shared_ptr<Subscription<RegisteredEvent>> Feed::createTimeSeriesSubscription(std::span<const EventType> types) {
    return producerAction([&] {
        auto subscription = std::shared_ptr<Subscription<RegisteredEvent>>(new Subscription<RegisteredEvent>({}));
        subscription->port_ = createSubscriptionPort(types, true, true);

        return subscription;
    });
}

std::shared_ptr<Subscription<RegisteredEvent>>
Feed::createTimeSeriesSubscription(std::initializer_list<EventType> types) {
    return createTimeSeriesSubscription(std::span(types.begin(), types.size()));
}

std::shared_ptr<detail::SubscriptionPort> Feed::createSubscriptionPort(std::span<const EventType> types,
                                                                       bool registeredDelivery, bool timeSeries,
                                                                       bool snapshotDemand) {
    return producerAction([&] {
        if (types.size() > port_->limits.maximumEventTypeArgumentsPerSubscription) {
            reject(ErrorCode::RESOURCE_LIMIT, "subscription-event-type-arguments");
        }

        if (types.empty()) {
            reject(ErrorCode::INVALID_ARGUMENT, "subscription-event-types");
        }

        bool quote = false;
        bool profile = false;
        bool trade = false;
        bool tradeETH = false;
        bool summary = false;
        bool textMessage = false;
        bool textConfiguration = false;
        bool message = false;
        bool configuration = false;
        bool order = false;
        bool marketMaker = false;
        bool spreadOrder = false;
        bool analyticOrder = false;
        bool otcMarketsOrder = false;
        bool orderImbalance = false;
        bool series = false;
        bool greeks = false;
        bool underlying = false;
        bool theoPrice = false;
        bool candle = false;
        bool timeAndSale = false;
        bool optionSale = false;
        bool nuamTrade = false;
        bool nuamTimeAndSale = false;
        bool nuamOrder = false;

        for (const auto type : types) {
            switch (type) {
            case EventType::QUOTE:
                quote = true;
                break;
            case EventType::PROFILE:
                profile = true;
                break;
            case EventType::TRADE:
                trade = true;
                break;
            case EventType::TRADE_ETH:
                tradeETH = true;
                break;
            case EventType::MESSAGE:
                message = true;
                break;
            case EventType::CONFIGURATION:
                configuration = true;
                break;
            case EventType::SUMMARY:
                summary = true;
                break;
            case EventType::TEXT_MESSAGE:
                textMessage = true;
                break;
            case EventType::TEXT_CONFIGURATION:
                textConfiguration = true;
                break;
            case EventType::ORDER:
                order = true;
                break;
            case EventType::MARKET_MAKER:
                marketMaker = true;
                break;
            case EventType::SPREAD_ORDER:
                spreadOrder = true;
                break;
            case EventType::ANALYTIC_ORDER:
                analyticOrder = true;
                break;
            case EventType::OTC_MARKETS_ORDER:
                otcMarketsOrder = true;
                break;
            case EventType::SERIES:
                series = true;
                break;
            case EventType::GREEKS:
                greeks = true;
                break;
            case EventType::UNDERLYING:
                underlying = true;
                break;
            case EventType::THEO_PRICE:
                theoPrice = true;
                break;
            case EventType::CANDLE:
                candle = true;
                break;
            case EventType::TIME_AND_SALE:
                timeAndSale = true;
                break;
            case EventType::OPTION_SALE:
                optionSale = true;
                break;
            case EventType::NUAM_ORDER:
                nuamOrder = true;
                break;
            case EventType::NUAM_TIME_AND_SALE:
                nuamTimeAndSale = true;
                break;
            case EventType::NUAM_TRADE:
                nuamTrade = true;
                break;
            case EventType::ORDER_IMBALANCE:
                orderImbalance = true;
                break;
            default:
                reject(ErrorCode::INVALID_ARGUMENT, "subscription-event-types");
            }
        }

        const auto selection = static_cast<detail::EventSelection>(
            (quote ? 1U : 0U) | (profile ? 2U : 0U) | (trade ? 4U : 0U) | (tradeETH ? 8U : 0U) | (summary ? 16U : 0U) |
            (textMessage ? 32U : 0U) | (textConfiguration ? 64U : 0U) | (message ? 128U : 0U) |
            (configuration ? 256U : 0U) | (order ? 512U : 0U) | (marketMaker ? 1024U : 0U) |
            (spreadOrder ? 1U << 11 : 0U) | (analyticOrder ? 1U << 12 : 0U) | (otcMarketsOrder ? 1U << 13 : 0U) |
            (orderImbalance ? 1U << 14 : 0U) | (series ? 1U << 15 : 0U) | (greeks ? 1U << 16 : 0U) |
            (underlying ? 1U << 17 : 0U) | (theoPrice ? 1U << 18 : 0U) | (candle ? 1U << 19 : 0U) |
            (timeAndSale ? 1U << 20 : 0U) | (optionSale ? 1U << 21 : 0U) | (nuamTrade ? 1U << 22 : 0U) |
            (nuamTimeAndSale ? 1U << 23 : 0U) | (nuamOrder ? 1U << 24 : 0U));
        const auto delivery = registeredDelivery  ? detail::EventDelivery::REGISTERED
                              : quote             ? detail::EventDelivery::QUOTE
                              : profile           ? detail::EventDelivery::PROFILE
                              : trade             ? detail::EventDelivery::TRADE
                              : tradeETH          ? detail::EventDelivery::TRADE_ETH
                              : summary           ? detail::EventDelivery::SUMMARY
                              : textMessage       ? detail::EventDelivery::TEXT_MESSAGE
                              : textConfiguration ? detail::EventDelivery::TEXT_CONFIGURATION
                              : message           ? detail::EventDelivery::MESSAGE
                              : marketMaker       ? detail::EventDelivery::MARKET_MAKER
                              : spreadOrder       ? detail::EventDelivery::SPREAD_ORDER
                              : analyticOrder     ? detail::EventDelivery::ANALYTIC_ORDER
                              : otcMarketsOrder   ? detail::EventDelivery::OTC_MARKETS_ORDER
                              : orderImbalance    ? detail::EventDelivery::ORDER_IMBALANCE
                              : series            ? detail::EventDelivery::SERIES
                              : greeks            ? detail::EventDelivery::GREEKS
                              : underlying        ? detail::EventDelivery::UNDERLYING
                              : theoPrice         ? detail::EventDelivery::THEO_PRICE
                              : candle            ? detail::EventDelivery::CANDLE
                              : timeAndSale       ? detail::EventDelivery::TIME_AND_SALE
                              : optionSale        ? detail::EventDelivery::OPTION_SALE
                              : nuamOrder         ? detail::EventDelivery::NUAM_ORDER
                              : nuamTimeAndSale   ? detail::EventDelivery::NUAM_TIME_AND_SALE
                              : nuamTrade         ? detail::EventDelivery::NUAM_TRADE
                              : order             ? detail::EventDelivery::ORDER
                                                  : detail::EventDelivery::CONFIGURATION;
        const auto control = port_->control.lock();

        if (!control)
            reject(ErrorCode::CLOSED, "runtime-closed");

        std::unique_lock policyGate(control->callbackPolicyMutex);
        auto subscription = std::make_shared<detail::SubscriptionPort>();
        subscription->statistics = std::make_shared<core::detail::DeliveryStatisticsState>();
        subscription->statistics->endpointAggregationPeriod = port_->options.aggregationPeriod;
        subscription->statistics->value.ownerIdentity = std::make_shared<const std::byte>();
        subscription->statistics->value.observedAt = std::chrono::steady_clock::now();
        subscription->history.ownerIdentity = subscription->statistics->value.ownerIdentity;
        subscription->control = port_->control;
        subscription->endpoint = port_;
        subscription->owner = port_->owner;
        subscription->eventTypes.assign(types.begin(), types.end());
        std::ranges::sort(subscription->eventTypes);
        const auto uniqueTypes = std::ranges::unique(subscription->eventTypes);
        subscription->eventTypes.erase(uniqueTypes.begin(), uniqueTypes.end());
        subscription->eventSelection = selection;
        subscription->eventDelivery = delivery;
        subscription->timeSeries = timeSeries;
        subscription->snapshotDemand = snapshotDemand;

        if (timeSeries)
            subscription->fromTime = TIME_SERIES_FROM_TIME_DISABLED;

        subscription->desiredBytes = port_->desiredBytes;
        subscription->maximumSymbols = port_->limits.maximumSymbolsPerSubscription;
        subscription->maximumSymbolUnits = port_->limits.maximumSymbolUnits;
        subscription->listenerLedger = std::make_shared<detail::ListenerLedger>();
        subscription->listenerLedger->maximum = port_->limits.maximumListenersPerSubscription;
        subscription->listenerLedger->control = port_->control;
        subscription->listenerLedger->endpoint = port_;
        subscription->listeners = std::make_shared<const detail::ListenerSnapshot>();
        subscription->stateListeners = makeStateListeners(port_, port_->limits.maximumStateListenersPerSubscription);
        detail::initializeSubscriptionObservers(subscription, port_->limits);
        {
            std::lock_guard lock(port_->mutex);

            if (port_->closeRequested.load(std::memory_order_acquire) ||
                port_->retired.load(std::memory_order_acquire)) {
                reject(ErrorCode::CLOSED, "endpoint-closed");
            }

            const bool mixed = port_->options.contract == DeliveryContract::MIXED;

            if (timeSeries && ((!mixed && port_->options.contract != DeliveryContract::HISTORY) ||
                               !std::ranges::all_of(subscription->eventTypes, isTimeSeriesEventType))) {
                reject(ErrorCode::UNSUPPORTED_PROFILE, "subscription-time-series-event-type");
            }

            if (!mixed) {
                // Business capability is explicit; an indexed layout alone does not make a TimeSeriesEvent.
                constexpr auto historyTypes = static_cast<unsigned>(detail::EventSelection::ORDER) |
                                              static_cast<unsigned>(detail::EventSelection::MARKET_MAKER) |
                                              static_cast<unsigned>(detail::EventSelection::SPREAD_ORDER) |
                                              static_cast<unsigned>(detail::EventSelection::ANALYTIC_ORDER) |
                                              static_cast<unsigned>(detail::EventSelection::OTC_MARKETS_ORDER) |
                                              static_cast<unsigned>(detail::EventSelection::SERIES) |
                                              static_cast<unsigned>(detail::EventSelection::GREEKS) |
                                              static_cast<unsigned>(detail::EventSelection::UNDERLYING) |
                                              static_cast<unsigned>(detail::EventSelection::THEO_PRICE) |
                                              static_cast<unsigned>(detail::EventSelection::CANDLE) |
                                              static_cast<unsigned>(detail::EventSelection::TIME_AND_SALE) |
                                              static_cast<unsigned>(detail::EventSelection::NUAM_TIME_AND_SALE) |
                                              static_cast<unsigned>(detail::EventSelection::NUAM_ORDER) |
                                              static_cast<unsigned>(detail::EventSelection::OPTION_SALE);

                if (port_->options.contract == DeliveryContract::HISTORY &&
                    (static_cast<unsigned>(selection) & ~historyTypes)) {
                    reject(ErrorCode::UNSUPPORTED_PROFILE, "subscription-history-event-type");
                }

                if ((order && port_->options.contract == DeliveryContract::STREAM) ||
                    ((marketMaker || spreadOrder || analyticOrder || otcMarketsOrder) &&
                     port_->options.contract != DeliveryContract::HISTORY)) {
                    reject(ErrorCode::UNSUPPORTED_PROFILE, "order-requires-history");
                }

                if (optionSale && port_->options.contract != DeliveryContract::HISTORY) {
                    reject(ErrorCode::UNSUPPORTED_PROFILE, "option-sale-requires-history");
                }

                if (series && port_->options.contract != DeliveryContract::HISTORY) {
                    reject(ErrorCode::UNSUPPORTED_PROFILE, "series-requires-history");
                }

                if ((greeks || underlying || theoPrice) && port_->options.contract == DeliveryContract::STREAM) {
                    reject(ErrorCode::UNSUPPORTED_PROFILE, greeks       ? "greeks-requires-ticker-or-history"
                                                           : underlying ? "underlying-requires-ticker-or-history"
                                                                        : "theo-price-requires-ticker-or-history");
                }

                if (candle && port_->options.contract == DeliveryContract::STREAM)
                    reject(ErrorCode::UNSUPPORTED_PROFILE, "subscription-candle-contract");

                if (timeAndSale && port_->options.contract == DeliveryContract::TICKER)
                    reject(ErrorCode::UNSUPPORTED_PROFILE, "time-and-sale-requires-stream-or-history");

                if (orderImbalance && port_->options.contract != DeliveryContract::TICKER) {
                    reject(ErrorCode::UNSUPPORTED_PROFILE, "order-imbalance-requires-ticker");
                }

                if (message && port_->options.contract != DeliveryContract::STREAM) {
                    reject(ErrorCode::UNSUPPORTED_PROFILE, "message-stream-contract");
                }

                if (textMessage && port_->options.contract != DeliveryContract::STREAM) {
                    reject(ErrorCode::UNSUPPORTED_PROFILE, "text-message-requires-stream");
                }

                bool registeredQuote = !port_->options.eventRegistry;
                bool registeredProfile = !port_->options.eventRegistry;
                bool registeredTrade = !port_->options.eventRegistry;
                bool registeredTradeETH = !port_->options.eventRegistry;
                bool registeredSummary = !port_->options.eventRegistry;
                bool registeredTextMessage = !port_->options.eventRegistry;
                bool registeredTextConfiguration = !port_->options.eventRegistry;
                bool registeredMessage = !port_->options.eventRegistry;
                bool registeredConfiguration = !port_->options.eventRegistry;
                bool registeredOrder =
                    !port_->options.eventRegistry && port_->options.contract != DeliveryContract::STREAM;
                bool registeredMarketMaker =
                    !port_->options.eventRegistry && port_->options.contract == DeliveryContract::HISTORY;

                bool registeredSpreadOrder = registeredMarketMaker;
                bool registeredAnalyticOrder = registeredMarketMaker;
                bool registeredOtcMarketsOrder = registeredMarketMaker;
                bool registeredSeries = registeredMarketMaker;
                bool registeredGreeks = !port_->options.eventRegistry;
                bool registeredUnderlying = registeredGreeks;
                bool registeredTheoPrice = registeredGreeks;
                bool registeredTimeAndSale = !port_->options.eventRegistry;
                bool registeredOptionSale = registeredMarketMaker;
                bool registeredNuamTrade = !port_->options.eventRegistry;
                bool registeredNuamOrder =
                    !port_->options.eventRegistry && port_->options.contract == DeliveryContract::HISTORY;
                bool registeredNuamTimeAndSale =
                    !port_->options.eventRegistry && port_->options.contract != DeliveryContract::TICKER;
                bool registeredOrderImbalance =
                    !port_->options.eventRegistry && port_->options.contract == DeliveryContract::TICKER;

                if (port_->options.eventRegistry) {
                    for (const auto &registration : port_->options.eventRegistry->registrations()) {
                        if (!detail::receivingRouteSupportsContract(registration, port_->options.contract)) {
                            continue;
                        }

                        registeredMarketMaker = registeredMarketMaker || registration.type == EventType::MARKET_MAKER;
                        registeredSpreadOrder = registeredSpreadOrder || registration.type == EventType::SPREAD_ORDER;
                        registeredAnalyticOrder =
                            registeredAnalyticOrder || registration.type == EventType::ANALYTIC_ORDER;
                        registeredOtcMarketsOrder =
                            registeredOtcMarketsOrder || registration.type == EventType::OTC_MARKETS_ORDER;
                        registeredOrderImbalance =
                            registeredOrderImbalance || registration.type == EventType::ORDER_IMBALANCE;
                        registeredSeries = registeredSeries || registration.type == EventType::SERIES;
                        registeredGreeks = registeredGreeks || registration.type == EventType::GREEKS;
                        registeredUnderlying = registeredUnderlying || registration.type == EventType::UNDERLYING;
                        registeredTheoPrice = registeredTheoPrice || registration.type == EventType::THEO_PRICE;
                        registeredTimeAndSale = registeredTimeAndSale || registration.type == EventType::TIME_AND_SALE;
                        registeredOptionSale = registeredOptionSale || registration.type == EventType::OPTION_SALE;
                        registeredNuamTrade = registeredNuamTrade || registration.type == EventType::NUAM_TRADE;
                        registeredNuamOrder = registeredNuamOrder || registration.type == EventType::NUAM_ORDER;
                        registeredNuamTimeAndSale =
                            registeredNuamTimeAndSale || registration.type == EventType::NUAM_TIME_AND_SALE;
                        registeredMessage = registeredMessage || registration.type == EventType::MESSAGE;
                        registeredConfiguration =
                            registeredConfiguration || registration.type == EventType::CONFIGURATION;
                        registeredOrder = registeredOrder || registration.type == EventType::ORDER;
                        registeredQuote = registeredQuote || registration.type == EventType::QUOTE;
                        registeredProfile = registeredProfile || registration.type == EventType::PROFILE;
                        registeredTrade = registeredTrade || registration.type == EventType::TRADE;
                        registeredTradeETH = registeredTradeETH || registration.type == EventType::TRADE_ETH;
                        registeredSummary = registeredSummary || registration.type == EventType::SUMMARY;
                        registeredTextMessage = registeredTextMessage || registration.type == EventType::TEXT_MESSAGE;
                        registeredTextConfiguration =
                            registeredTextConfiguration || registration.type == EventType::TEXT_CONFIGURATION;
                    }
                }

                const auto missingQuote = quote && !registeredQuote;
                const auto missingProfile = profile && !registeredProfile;

                if (missingQuote || missingProfile || (trade && !registeredTrade) ||
                    (tradeETH && !registeredTradeETH) || (summary && !registeredSummary) ||
                    (textMessage && !registeredTextMessage) || (textConfiguration && !registeredTextConfiguration) ||
                    (message && !registeredMessage) || (configuration && !registeredConfiguration) ||
                    (order && !registeredOrder) || (marketMaker && !registeredMarketMaker) ||
                    (spreadOrder && !registeredSpreadOrder) || (analyticOrder && !registeredAnalyticOrder) ||
                    (otcMarketsOrder && !registeredOtcMarketsOrder) || (orderImbalance && !registeredOrderImbalance) ||
                    (series && !registeredSeries) || (greeks && !registeredGreeks) ||
                    (underlying && !registeredUnderlying) || (theoPrice && !registeredTheoPrice) ||
                    (timeAndSale && !registeredTimeAndSale) || (optionSale && !registeredOptionSale) ||
                    (nuamTrade && !registeredNuamTrade) || (nuamTimeAndSale && !registeredNuamTimeAndSale) ||
                    (nuamOrder && !registeredNuamOrder)) {
                    reject(ErrorCode::UNSUPPORTED_PROFILE, "subscription-unregistered-event");
                }
            }

            if (candle) {
                if (port_->receivingBytes) {
                    const bool history = timeSeries || snapshotDemand;
                    const auto family = mixed ? (history ? DeliveryContract::HISTORY : DeliveryContract::TICKER)
                                              : port_->options.contract;
                    const auto catalog = port_->receivingBytes->profile->catalog(family);

                    if (catalog && catalog->candle)
                        subscription->byteCandleRoutes =
                            std::shared_ptr<const events::PreparedCandleRoutes>(catalog, &*catalog->candle);
                } else {
                    auto options = port_->options;

                    if (mixed)
                        options.contract = timeSeries ? DeliveryContract::HISTORY : DeliveryContract::TICKER;

                    subscription->candleRoutes =
                        detail::prepareReceivingCandleRoutes(options, subscription->maximumSymbolUnits);
                }

                if (!subscription->candleRouteView())
                    reject(ErrorCode::UNSUPPORTED_PROFILE, "subscription-unregistered-event");
            }

            const auto free = std::ranges::find_if(port_->subscriptions, [](const auto &item) {
                return !item || item->retired.load(std::memory_order_acquire);
            });

            if (free == port_->subscriptions.end()) {
                reject(ErrorCode::RESOURCE_LIMIT, "endpoint-subscription-count");
            }

            if (const auto *policy = receivingBytes(port_->options))
                subscription->receivingGrants = detail::grantTypedRegistration(
                    *control, policy->consumer, selection, mixed, timeSeries || subscription->snapshotDemand);

            if (port_->eventExecutor)
                applyCallbackPolicy(*control, *subscription, true);

            *free = subscription;
        }
        policyGate.unlock();
        wake(port_->control);

        return subscription;
    });
}

template <class Event> void Subscription<Event>::setEventExecutor(std::shared_ptr<CallbackExecutor> executor) {
    producerAction([&] {
        const auto control = port_->control.lock();
        const auto endpoint = port_->endpoint.lock();

        if (!control || !endpoint)
            reject(ErrorCode::CLOSED, "callback-policy-closed");

        std::shared_ptr<CallbackExecutor> previous;
        {
            std::lock_guard gate(control->callbackPolicyMutex);
            std::lock_guard endpointLock(endpoint->mutex);
            std::lock_guard lock(port_->mutex);

            if (port_->closeRequested.load(std::memory_order_acquire) ||
                endpoint->closeRequested.load(std::memory_order_acquire))
                reject(ErrorCode::CLOSED, "callback-policy-closed");

            const bool custom = executor || endpoint->eventExecutor;
            applyCallbackPolicy(*control, *port_, custom);
            previous = std::exchange(port_->eventExecutor, std::move(executor));
        }
        previous.reset();
    });
}

template <class Event> std::shared_ptr<CallbackExecutor> Subscription<Event>::getEventExecutor() const {
    std::lock_guard lock(port_->mutex);

    return port_->eventExecutor;
}

template <class Event> Diagnostic Subscription<Event>::getCallbackDispatchDiagnostic() const noexcept {
    std::lock_guard lock(port_->mutex);

    return port_->callbackDispatchDiagnostic;
}

void Endpoint::setEventExecutor(std::shared_ptr<CallbackExecutor> executor) {
    producerAction([&] {
        const auto control = port_->control.lock();

        if (!control)
            reject(ErrorCode::CLOSED, "callback-policy-closed");

        std::shared_ptr<CallbackExecutor> previous;
        {
            std::lock_guard gate(control->callbackPolicyMutex);
            std::lock_guard endpointLock(port_->mutex);

            if (port_->closeRequested.load(std::memory_order_acquire))
                reject(ErrorCode::CLOSED, "callback-policy-closed");

            if (executor || control->callbackPool) {
                std::vector<std::unique_lock<std::mutex>> locks;
                std::vector<detail::SubscriptionPort *> ports;
                locks.reserve(port_->subscriptions.size());
                ports.reserve(port_->subscriptions.size());

                for (const auto &sub : port_->subscriptions) {
                    if (!sub)
                        continue;

                    locks.emplace_back(sub->mutex);

                    if (!sub->retired.load(std::memory_order_acquire) && !sub->eventExecutor)
                        ports.push_back(sub.get());
                }

                detail::applyCallbackPolicies(*control, ports, executor != nullptr,
                                              receivingBytes(port_->options) != nullptr);
            }

            previous = std::exchange(port_->eventExecutor, std::move(executor));
        }
        previous.reset();
    });
}

std::shared_ptr<CallbackExecutor> Endpoint::getEventExecutor() const {
    std::lock_guard lock(port_->mutex);

    return port_->eventExecutor;
}

template class Subscription<events::Quote>;
template class Subscription<events::Profile>;
template class Subscription<events::Trade>;
template class Subscription<events::NuamTrade>;
template class Subscription<events::TradeETH>;
template class Subscription<events::Summary>;
template class Subscription<events::TextMessage>;
template class Subscription<events::TextConfiguration>;
template class Subscription<events::Message>;
template class Subscription<events::Configuration>;
template class Subscription<events::Order>;
template class Subscription<events::MarketMaker>;
template class Subscription<events::SpreadOrder>;
template class Subscription<events::AnalyticOrder>;
template class Subscription<events::OtcMarketsOrder>;
template class Subscription<events::OrderImbalance>;
template class Subscription<events::Series>;
template class Subscription<events::Greeks>;
template class Subscription<events::Underlying>;
template class Subscription<events::TheoPrice>;
template class Subscription<events::Candle>;
template class Subscription<events::TimeAndSale>;
template class Subscription<events::NuamTimeAndSale>;
template class Subscription<events::NuamOrder>;
template class Subscription<events::OptionSale>;
template class Subscription<RegisteredEvent>;

Feed::Feed(std::shared_ptr<detail::EndpointPort> port) : port_(std::move(port)) {
}

Endpoint::Endpoint(std::shared_ptr<detail::EndpointPort> port) : port_(std::move(port)), feed_(new Feed(port_)) {
}

Endpoint::StateChangeListenerId Endpoint::addStateChangeListener(StateChangeListener listener) {
    return addStateListener(port_, std::move(listener));
}

void Endpoint::removeStateChangeListener(StateChangeListenerId id) {
    removeStateListener(port_, id);
}

Diagnostic Endpoint::getStateChangeDiagnostic() const noexcept {
    std::lock_guard lock(port_->mutex);

    return port_->stateListeners.diagnostic;
}

Endpoint::OnDemandPlaybackListenerId Endpoint::addOnDemandPlaybackListener(OnDemandPlaybackListener listener) {
    producerAction([&] {
        if (!listener)
            reject(ErrorCode::INVALID_ARGUMENT, "ondemand-playback-listener");

        std::lock_guard lock(port_->mutex);
        requireStateOpen(*port_);

        if (!port_->onDemandListeners.ledger)
            port_->onDemandListeners = makeStateListeners(port_, port_->limits.maximumStateListenersPerEndpoint);
    });

    return addStateListener(port_, std::move(listener), &detail::EndpointPort::onDemandListeners);
}

void Endpoint::removeOnDemandPlaybackListener(OnDemandPlaybackListenerId id) {
    removeStateListener(port_, id, &detail::EndpointPort::onDemandListeners);
}

std::optional<OnDemandPlayback> Endpoint::getOnDemandPlayback() const noexcept {
    std::lock_guard lock(port_->mutex);

    return port_->onDemandPlayback;
}

Diagnostic Endpoint::getOnDemandPlaybackDiagnostic() const noexcept {
    std::lock_guard lock(port_->mutex);

    return port_->onDemandListeners.diagnostic;
}

Endpoint::~Endpoint() {
    close();
}

std::shared_ptr<Feed> Endpoint::getFeed() const noexcept {
    return feed_;
}

FeedFilter Endpoint::createFilter(std::span<const FeedFilterCategory> categories,
                                  std::shared_ptr<FeedFilterContext> context) const {
    return producerAction([&] {
        std::optional<EventRegistry> registry;
        DeliveryContract contract;
        {
            std::lock_guard lock(port_->mutex);
            registry = port_->options.eventRegistry;
            contract = port_->options.contract;
        }

        if (!registry) {
            if (contract == DeliveryContract::MIXED)
                reject(ErrorCode::UNSUPPORTED_PROFILE, "endpoint-mixed-filter");

            auto prepared = detail::defaultReceivingRegistry(contract);

            if (!prepared) {
                auto code = ErrorCode::UNSUPPORTED_PROFILE;

                if (const auto *own = std::get_if<EventRegistryError>(&prepared.error().cause)) {
                    code = *own == EventRegistryError::ALLOCATION_FAILURE ? ErrorCode::ALLOCATION_FAILURE
                           : *own == EventRegistryError::WORK_LIMIT       ? ErrorCode::WORK_LIMIT
                           : *own == EventRegistryError::RESOURCE_LIMIT   ? ErrorCode::RESOURCE_LIMIT
                                                                          : ErrorCode::INVALID_ARGUMENT;
                }

                throw Error({code, "endpoint-filter-registry"});
            }

            registry = std::move(*prepared);
        }

        FeedFilter::Builder builder(std::move(*registry), contract);
        builder.withResourceContext(std::move(context));

        for (const auto &category : categories) {
            builder.withCategory(category.name, category.expression);
        }

        return builder.build();
    });
}

void Endpoint::connect(std::string_view address) {
    producerAction([&] {
        auto parsed = detail::parseEndpointAddress(address);
        const auto control = port_->control.lock();

        if (!control) {
            reject(ErrorCode::CLOSED, "runtime-closed");
        }

        {
            // Pins worker creation and dispatch lifetime; all fallible preparation precedes publication.
            std::lock_guard gate(control->mutex);

            if (!control->runtime || control->stopping) {
                reject(ErrorCode::CLOSED, "runtime-closed");
            }

            std::lock_guard lock(port_->mutex);

            if (port_->closeRequested.load(std::memory_order_acquire) ||
                port_->retired.load(std::memory_order_acquire) || port_->state == EndpointState::FAILED) {
                reject(ErrorCode::INVALID_STATE, "endpoint-connect-state");
            }

            if (port_->connectRequested) {
                if (port_->address != parsed.spelling) {
                    reject(ErrorCode::INVALID_STATE, "endpoint-address-fixed");
                }

                if (port_->connectionIntent) {
                    return;
                }
            }

            if (port_->connectionRevision == std::numeric_limits<std::uint64_t>::max()) {
                reject(ErrorCode::RESOURCE_LIMIT, "endpoint-control-identity");
            }

            if (port_->state != EndpointState::CONNECTING && port_->stateChangeCount == port_->stateChanges.size()) {
                reject(ErrorCode::RESOURCE_LIMIT, "endpoint-state-notification-count");
            }

            const auto output = receivingNetworkOutput(*port_);
            control->runtime->startWorker();

            if (output) {
                prepareReceivingNetwork(*port_, *output);
            }

            if (!port_->connectRequested) {
                port_->address = std::move(parsed.spelling);
                port_->host = std::move(parsed.host);
                port_->port = parsed.port;
                port_->connectRequested = true;
            }

            ++port_->connectionRevision;
            port_->connectionIntent = true;

            if (port_->state != EndpointState::CONNECTING) {
                queueStateChange(*port_, EndpointState::CONNECTING);
            }

            ++control->wakeSequence;
        }

        port_->stateCondition.notify_all();
        control->condition.notify_one();
    });
}

void Endpoint::connectOnDemand(std::uint16_t loopbackPort, std::u16string_view symbol,
                               std::chrono::sys_time<std::chrono::milliseconds> from) {
    connectOnDemand(loopbackPort, symbol, from, 1);
}

namespace {
double checkedOnDemandSpeed(double speed) {
    if (!std::isfinite(speed) || speed < 0 || speed > MAXIMUM_ON_DEMAND_SPEED)
        reject(ErrorCode::INVALID_ARGUMENT, "ondemand-speed");

    return speed == 0 ? 0.0 : speed;
}
} // namespace

void Endpoint::setOnDemandSpeed(double speed) {
    speed = checkedOnDemandSpeed(speed);
    {
        std::lock_guard lock(port_->mutex);
        requireStateOpen(*port_);

        if (!port_->onDemand || port_->onDemandTransition)
            reject(ErrorCode::INVALID_STATE, "ondemand-replay-inactive");

        if (port_->onDemandSpeed == speed)
            return;

        port_->onDemandSpeed = speed;
    }

    wake(port_->control);
}

namespace {
void requestOnDemandTransition(const std::shared_ptr<detail::EndpointPort> &port,
                               std::optional<detail::EndpointAddress> live) {
    const auto control = port->control.lock();

    if (!control)
        reject(ErrorCode::CLOSED, "runtime-closed");

    {
        std::lock_guard gate(control->mutex);

        if (!control->runtime || control->stopping)
            reject(ErrorCode::CLOSED, "runtime-closed");

        std::lock_guard lock(port->mutex);
        requireStateOpen(*port);

        if (port->onDemandTransition) {
            const auto &accepted = port->onDemandTransition->live;

            if ((!accepted && !live) || (accepted && live && accepted->spelling == live->spelling))
                return;

            reject(ErrorCode::INVALID_STATE, "ondemand-transition-pending");
        }

        if (!port->onDemandPlayback || (!port->onDemand && !port->address.empty())) {
            if (live && port->onDemandPlayback && port->address == live->spelling)
                return;

            reject(ErrorCode::INVALID_STATE, "ondemand-transition-mode");
        }

        if (!port->onDemand && !live)
            return;

        if (port->connectionRevision == std::numeric_limits<std::uint64_t>::max() ||
            port->stateChangeCount == port->stateChanges.size())
            reject(ErrorCode::RESOURCE_LIMIT, "ondemand-transition-identity");

        const auto now = std::chrono::steady_clock::now();
        port->onDemandTransition.emplace(detail::OnDemandTransition{std::move(live), now + port->options.drainTimeout});
        ++port->connectionRevision;
        port->clearRevision = port->connectionRevision;
        port->connectionIntent = false;
        port->pausedReplayFence = 0;
        port->statistics.connection.sourceEpoch.reset();
        ++control->wakeSequence;
    }

    control->condition.notify_one();
}
} // namespace

void Endpoint::stopOnDemandAndClear() {
    producerAction([&] {
        requestOnDemandTransition(port_, std::nullopt);
    });
}

void Endpoint::stopOnDemandAndResume(std::string_view liveAddress) {
    producerAction([&] {
        requestOnDemandTransition(port_, detail::parseEndpointAddress(liveAddress));
    });
}

void Endpoint::pauseOnDemand() {
    setOnDemandSpeed(0);
}

void Endpoint::connectOnDemand(std::uint16_t loopbackPort, std::u16string_view symbol,
                               std::chrono::sys_time<std::chrono::milliseconds> from, double speed) {
    speed = checkedOnDemandSpeed(speed);
    producerAction([&] {
        if (symbol.size() > std::min(port_->limits.maximumSymbolUnits, detail::ON_DEMAND_MAXIMUM_SYMBOL))
            reject(ErrorCode::INVALID_ARGUMENT, "ondemand-request");

        detail::OnDemandRequest request{symbol, from, loopbackPort};

        if (!detail::validOnDemandRequest(request))
            reject(ErrorCode::INVALID_ARGUMENT, "ondemand-request");

        if (port_->options.contract != DeliveryContract::TICKER || port_->options.eventRegistry || port_->options.tls)
            reject(ErrorCode::UNSUPPORTED_PROFILE, "ondemand-profile");

        const auto control = port_->control.lock();

        if (!control)
            reject(ErrorCode::CLOSED, "runtime-closed");

        {
            std::lock_guard gate(control->mutex);

            if (!control->runtime || control->stopping)
                reject(ErrorCode::CLOSED, "runtime-closed");

            std::lock_guard lock(port_->mutex);

            if (port_->connectRequested || port_->closeRequested.load(std::memory_order_acquire) ||
                port_->retired.load(std::memory_order_acquire))
                reject(ErrorCode::INVALID_STATE, "ondemand-source-fixed");

            const bool exactDemand = std::ranges::any_of(port_->subscriptions, [&](const auto &subscription) {
                if (!subscription || subscription->eventSelection != detail::EventSelection::QUOTE ||
                    subscription->closeRequested.load(std::memory_order_acquire))
                    return false;

                std::lock_guard desiredLock(subscription->mutex);

                return std::ranges::any_of(subscription->symbols, [&](const auto &selector) {
                    return selector.kind() == SubscriptionSymbolKind::PLAIN && selector.eventSymbol() == symbol;
                });
            });

            if (!exactDemand || port_->latestEventRequest)
                reject(ErrorCode::UNSUPPORTED_PROFILE, "ondemand-demand");

            if (port_->connectionRevision == std::numeric_limits<std::uint64_t>::max() ||
                port_->stateChangeCount == port_->stateChanges.size())
                reject(ErrorCode::RESOURCE_LIMIT, "endpoint-control-admission");

            const auto output = receivingNetworkOutput(*port_);
            control->runtime->startWorker();

            if (output) {
                prepareReceivingNetwork(*port_, *output);
            }

            port_->onDemand.emplace(std::move(request));
            port_->onDemandSpeed = speed;
            port_->onDemandPlayback = OnDemandPlayback{0, from, true, false};
            port_->connectRequested = true;
            port_->connectionIntent = true;
            ++port_->connectionRevision;
            auto &connection = port_->statistics.connection;

            for (auto *counter :
                 {&connection.readBytes, &connection.writtenBytes, &connection.readMessages,
                  &connection.writtenMessages, &connection.readDataRecords, &connection.writtenSubscriptionRecords,
                  &connection.connectionAttempts, &connection.establishedConnections, &connection.closedConnections}) {
                counter->availability = core::StatisticAvailability::UNSUPPORTED;
            }

            queueStateChange(*port_, EndpointState::CONNECTING);
            ++control->wakeSequence;
        }

        port_->stateCondition.notify_all();
        control->condition.notify_one();
    });
}

void Endpoint::connectTape(const std::filesystem::path &path, TapeSourceOptions options) {
    producerAction([&] {
        if (port_->options.contract == DeliveryContract::MIXED)
            reject(ErrorCode::UNSUPPORTED_PROFILE, "endpoint-mixed-tape");

        if (port_->options.tls)
            reject(ErrorCode::UNSUPPORTED_PROFILE, "endpoint-tls-tape");

        constexpr std::size_t MAXIMUM_PATH_UNITS = 4096;
        const auto &native = path.native();

        if (native.empty() || native.size() > MAXIMUM_PATH_UNITS || options.maximumFileBytes == 0 ||
            options.maximumFrames == 0 || !detail::validTapePlayback(options) ||
            std::ranges::find(native, std::filesystem::path::value_type{}) != native.end()) {
            reject(ErrorCode::INVALID_ARGUMENT, "tape-source-options");
        }

        detail::TapeSourceRequest request{path, options};
        const auto control = port_->control.lock();

        if (!control) {
            reject(ErrorCode::CLOSED, "runtime-closed");
        }

        {
            std::lock_guard gate(control->mutex);

            if (!control->runtime || control->stopping) {
                reject(ErrorCode::CLOSED, "runtime-closed");
            }

            std::lock_guard lock(port_->mutex);

            if (port_->connectRequested || port_->closeRequested.load(std::memory_order_acquire) ||
                port_->retired.load(std::memory_order_acquire)) {
                reject(ErrorCode::INVALID_STATE, "tape-source-fixed");
            }

            if (port_->connectionRevision == std::numeric_limits<std::uint64_t>::max() ||
                port_->stateChangeCount == port_->stateChanges.size()) {
                reject(ErrorCode::RESOURCE_LIMIT, "endpoint-control-admission");
            }

            control->runtime->startWorker();
            port_->tape.emplace(std::move(request));
            port_->tapePaused = options.initiallyPaused;

            if (const auto &latest = port_->latestEventRequest) {
                for (const auto &child : latest->requests) {
                    std::lock_guard requestLock(child->mutex);
                    static_cast<void>(expireLatestRequest(*child));
                    static_cast<void>(finishLatestRequest(*child, TAPE_LATEST_REQUEST_REFUSAL));
                }
            }

            for (const auto &snapshot : port_->historySnapshotRequests) {
                if (!snapshot)
                    continue;

                std::lock_guard requestLock(snapshot->mutex);
                static_cast<void>(expireHistorySnapshot(*snapshot));
                static_cast<void>(finishHistorySnapshot(*snapshot, TAPE_HISTORY_SNAPSHOT_REFUSAL));
            }

            port_->connectRequested = true;
            port_->connectionIntent = true;
            ++port_->connectionRevision;
            auto &connection = port_->statistics.connection;

            for (auto *counter :
                 {&connection.readBytes, &connection.writtenBytes, &connection.readMessages,
                  &connection.writtenMessages, &connection.readDataRecords, &connection.writtenSubscriptionRecords,
                  &connection.connectionAttempts, &connection.establishedConnections, &connection.closedConnections}) {
                counter->availability = core::StatisticAvailability::UNSUPPORTED;
            }

            queueStateChange(*port_, EndpointState::CONNECTING);
            ++control->wakeSequence;
        }
        port_->stateCondition.notify_all();
        control->condition.notify_one();
    });
}

void Endpoint::setTapePaused(bool paused) {
    {
        std::lock_guard lock(port_->mutex);

        if (!port_->tape || port_->closeRequested.load(std::memory_order_acquire) ||
            port_->retired.load(std::memory_order_acquire)) {
            reject(ErrorCode::INVALID_STATE, "tape-pause-source");
        }

        if (port_->tapePaused == paused) {
            return;
        }

        port_->tapePaused = paused;
    }

    wake(port_->control);
}

void Endpoint::restartTape() {
    {
        std::lock_guard lock(port_->mutex);

        if (!port_->tape || port_->closeRequested.load(std::memory_order_acquire) ||
            port_->retired.load(std::memory_order_acquire)) {
            reject(ErrorCode::INVALID_STATE, "tape-restart-source");
        }

        if (port_->clearRevision > port_->clearedRevision) {
            return;
        }

        if (port_->state != EndpointState::CONNECTED) {
            reject(ErrorCode::INVALID_STATE, "tape-restart-source");
        }

        if (port_->connectionRevision == std::numeric_limits<std::uint64_t>::max() ||
            port_->stateChangeCount == port_->stateChanges.size()) {
            reject(ErrorCode::RESOURCE_LIMIT, "endpoint-control-admission");
        }

        ++port_->connectionRevision;
        port_->clearRevision = port_->connectionRevision;
        port_->tapeRestartDeadline = std::chrono::steady_clock::now() + port_->options.drainTimeout;
        queueStateChange(*port_, EndpointState::CONNECTING);
    }

    port_->stateCondition.notify_all();
    wake(port_->control);
}

void Endpoint::stopTape(TapeStopMode mode) {
    if (mode != TapeStopMode::DRAIN && mode != TapeStopMode::ABORT) {
        reject(ErrorCode::INVALID_ARGUMENT, "tape-stop-mode");
    }

    {
        std::lock_guard lock(port_->mutex);

        if (!port_->tape || port_->state == EndpointState::CLOSED || port_->state == EndpointState::FAILED) {
            reject(ErrorCode::INVALID_STATE, "tape-stop-source");
        }

        port_->tapeAbortRequested = port_->tapeAbortRequested || mode == TapeStopMode::ABORT;
        requestEndpointClose(port_);
    }

    wake(port_->control);
}

std::optional<std::chrono::milliseconds> Endpoint::getRequestedAggregationPeriod() const noexcept {
    std::lock_guard lock(port_->mutex);

    return port_->requestedAggregationPeriod;
}

void Endpoint::setRequestedAggregationPeriod(std::optional<std::chrono::milliseconds> period) {
    producerAction([&] {
        if (period && (period->count() < 0 || *period > transport::MAXIMUM_REQUESTED_AGGREGATION_PERIOD))
            reject(ErrorCode::INVALID_ARGUMENT, "endpoint-aggregation-period");

        {
            std::lock_guard lock(port_->mutex);

            if (port_->requestedAggregationPeriod == period)
                return;

            if (port_->requestedAggregationRevision == std::numeric_limits<std::uint64_t>::max())
                reject(ErrorCode::RESOURCE_LIMIT, "endpoint-aggregation-revision");

            port_->requestedAggregationPeriod = period;
            ++port_->requestedAggregationRevision;
        }

        if (const auto control = port_->control.lock()) {
            {
                std::lock_guard gate(control->mutex);
                ++control->wakeSequence;
            }
            control->condition.notify_one();
        }
    });
}

std::optional<transport::AggregationPeriodInfo> Endpoint::getAggregationPeriodInfo() const noexcept {
    std::lock_guard lock(port_->mutex);

    if (!port_->connectionIntent || port_->closeRequested.load(std::memory_order_acquire) ||
        port_->retired.load(std::memory_order_acquire) || port_->state == EndpointState::FAILED ||
        port_->aggregationSourceRevision != port_->connectionRevision)
        return {};

    return port_->aggregationInfo;
}

void Endpoint::connect() {
    producerAction([&] {
        const auto configuration = port_->configuration->snapshot();

        if (!configuration.configuredAddress) {
            reject(ErrorCode::INVALID_ARGUMENT, "endpoint-address-not-configured");
        }

        connect(*configuration.configuredAddress);
    });
}

EndpointConfigurationSnapshot Endpoint::getEffectiveConfiguration() const {
    return producerAction([&] {
        auto snapshot = port_->configuration->snapshot();
        std::lock_guard lock(port_->mutex);

        if (port_->receivingPolicyApplied)
            snapshot.appliedReceivingResourcePolicy =
                port_->options.receivingResourcePolicy.value_or(ReceivingResourcePolicy{ReceivingLegacyCountPolicy{}});

        if (port_->connectRequested && !port_->tape && !port_->onDemand) {
            snapshot.acceptedAddress = port_->address;
        }

        snapshot.activationRequested =
            port_->connectionIntent && !port_->closeRequested.load(std::memory_order_acquire) &&
            !port_->retired.load(std::memory_order_acquire) && port_->state != EndpointState::FAILED;
        snapshot.connectionRevision = port_->connectionRevision;
        snapshot.requestedAggregationRevision = port_->requestedAggregationRevision;

        if (port_->requestedAggregationRevision != 0) {
            for (auto &property : snapshot.properties) {
                if (property.key == "dxfeed.requestedAggregationPeriod") {
                    property.requestedValue = detail::aggregationPropertyValue(port_->requestedAggregationPeriod);
                    property.effectiveValue = property.requestedValue;
                    property.origin = EndpointPropertyOrigin::RUNTIME_UPDATE;
                }
            }
        }

        return snapshot;
    });
}

void Endpoint::disconnect() {
    requestConnectionChange(port_, ConnectionRequest::DISCONNECT);
}

void Endpoint::disconnectAndClear() {
    requestConnectionChange(port_, ConnectionRequest::CLEAR);
}

void Endpoint::reconnect() {
    requestConnectionChange(port_, ConnectionRequest::RECONNECT);
}

void Endpoint::close() noexcept {
    requestEndpointClose(port_);
    wake(port_->control);
}

CloseResult Endpoint::closeAndAwaitTermination() {
    const auto control = port_->control.lock();

    if (std::this_thread::get_id() != port_->owner) {
        reject(ErrorCode::WRONG_THREAD, "endpoint-await-thread");
    }

    if (retirementReentered(port_.get()) || detail::subscriptionObserverCallbackActive()) {
        reject(ErrorCode::INVALID_STATE, "endpoint-retirement-reentry");
    }

    close();

    if (control) {
        std::unique_lock gate(control->mutex);

        if (control->runtime && !control->runtime->worker.joinable()) {
            port_->retirementOnMain.store(true, std::memory_order_release);
            bool expected = false;
            port_->retirementClaimed.compare_exchange_strong(expected, true, std::memory_order_acq_rel);
            gate.unlock();
            finishInactiveRetirement(port_);
        }
    }

    std::unique_lock lock(port_->mutex);
    port_->retiredCondition.wait(lock, [&] {
        return port_->retired.load(std::memory_order_acquire);
    });

    return port_->terminal;
}

EndpointState Endpoint::getState() const noexcept {
    std::lock_guard lock(port_->mutex);

    return port_->state;
}

EndpointStatistics Endpoint::getStatistics() const noexcept {
    std::lock_guard lock(port_->mutex);

    return port_->statistics;
}

StateWaitResult<EndpointState>
Endpoint::awaitState(EndpointState target, std::chrono::steady_clock::time_point deadline, std::stop_token stop) const {
    return awaitCurrentState(port_, target, deadline, stop);
}

Diagnostic Endpoint::getDiagnostic() const noexcept {
    std::lock_guard lock(port_->mutex);

    return port_->diagnostic;
}

namespace detail {
namespace {
/** Finite fair owner actions before a cadence wait, identical for normal operation and local drain.
 * All polls in this burst share one unchanged RecoveryTurnWork seed; no exhausted coordinate is refilled.
 */
constexpr std::size_t MAXIMUM_RECOVERY_POLLS_PER_TURN = RECEIVING_OWNER_POLLS_PER_TURN;

/** Receiver adapter projects the entire typed batch before selecting any application callback. */
class TypedConsumer : public client::SubscriptionConsumer {
    protected:
    std::shared_ptr<SubscriptionPort> port_; ///< Detached state; callback capture cycles end at runtime retirement.
    client::ReceiverProjectionWork projectionWork_; ///< Finite whole-callback seed, never shared with queue work.
    core::SubscriptionFamily family_;

    enum class DispatchOutcome { DISCARDED, DELIVERED, CALLBACK_FAILED };

    /** Finalize selected events after all adapter-local callback captures and callback scopes have retired. */
    struct DispatchCompletion {
        std::shared_ptr<core::detail::DeliveryStatisticsState> state;
        std::size_t events = 0;
        DispatchOutcome outcome = DispatchOutcome::DISCARDED;
        bool active = false;
        std::shared_ptr<SubscriptionPort> synchronousPort;

        void finish() noexcept {
            if (!std::exchange(active, false))
                return;

            state->update([&](auto &s) {
                s.inFlightEvents -= events;
                auto &counter = outcome == DispatchOutcome::DELIVERED         ? s.deliveredEvents
                                : outcome == DispatchOutcome::CALLBACK_FAILED ? s.callbackFailedEvents
                                                                              : s.discardedEvents;
                counter.add(events);
            });

            if (synchronousPort) {
                std::lock_guard lock(synchronousPort->mutex);
                synchronousPort->callbackSynchronousExecuting = false;

                if (synchronousPort->callbackSynchronousRetirementRevision != UINT64_MAX)
                    ++synchronousPort->callbackSynchronousRetirementRevision;
            }
        }

        ~DispatchCompletion() {
            finish();
        }
    };

    template <class Visitor> static decltype(auto) withEventType(EventDelivery delivery, Visitor &&visitor) {
        switch (delivery) {
        case EventDelivery::QUOTE:
            return visitor.template operator()<events::Quote>();
        case EventDelivery::PROFILE:
            return visitor.template operator()<events::Profile>();
        case EventDelivery::TRADE:
            return visitor.template operator()<events::Trade>();
        case EventDelivery::TRADE_ETH:
            return visitor.template operator()<events::TradeETH>();
        case EventDelivery::MESSAGE:
            return visitor.template operator()<events::Message>();
        case EventDelivery::CONFIGURATION:
            return visitor.template operator()<events::Configuration>();
        case EventDelivery::SUMMARY:
            return visitor.template operator()<events::Summary>();
        case EventDelivery::MARKET_MAKER:
            return visitor.template operator()<events::MarketMaker>();
        case EventDelivery::SPREAD_ORDER:
            return visitor.template operator()<events::SpreadOrder>();
        case EventDelivery::ANALYTIC_ORDER:
            return visitor.template operator()<events::AnalyticOrder>();
        case EventDelivery::OTC_MARKETS_ORDER:
            return visitor.template operator()<events::OtcMarketsOrder>();
        case EventDelivery::SERIES:
            return visitor.template operator()<events::Series>();
        case EventDelivery::GREEKS:
            return visitor.template operator()<events::Greeks>();
        case EventDelivery::UNDERLYING:
            return visitor.template operator()<events::Underlying>();
        case EventDelivery::THEO_PRICE:
            return visitor.template operator()<events::TheoPrice>();
        case EventDelivery::CANDLE:
            return visitor.template operator()<events::Candle>();
        case EventDelivery::NUAM_ORDER:
            return visitor.template operator()<events::NuamOrder>();
        case EventDelivery::NUAM_TIME_AND_SALE:
            return visitor.template operator()<events::NuamTimeAndSale>();
        case EventDelivery::TIME_AND_SALE:
            return visitor.template operator()<events::TimeAndSale>();
        case EventDelivery::OPTION_SALE:
            return visitor.template operator()<events::OptionSale>();
        case EventDelivery::NUAM_TRADE:
            return visitor.template operator()<events::NuamTrade>();
        case EventDelivery::ORDER_IMBALANCE:
            return visitor.template operator()<events::OrderImbalance>();
        case EventDelivery::ORDER:
            return visitor.template operator()<events::Order>();
        case EventDelivery::TEXT_MESSAGE:
            return visitor.template operator()<events::TextMessage>();
        case EventDelivery::TEXT_CONFIGURATION:
            return visitor.template operator()<events::TextConfiguration>();
        case EventDelivery::REGISTERED:
            return visitor.template operator()<RegisteredEvent>();
        default:
            throw Error({ErrorCode::UNSUPPORTED_PROFILE, "subscription-event-type"});
        }
    }

    template <class Event>
    static void appendGroup(std::vector<Event> &projectedEvents, client::SubscriptionProjectionGroup &group) {
        for (std::size_t output = 0; output < group.size; ++output) {
            auto &projected = group.values[output];

            if constexpr (std::is_same_v<Event, RegisteredEvent>) {
                std::visit(
                    [&](auto &&value) {
                        using Value = std::remove_cvref_t<decltype(value)>;

                        if constexpr (std::is_same_v<Value, std::monostate>) {
                            throw Error({ErrorCode::PROTOCOL_FAILURE, "subscription-projection"});
                        } else {
                            projectedEvents.emplace_back(std::move(value));
                        }
                    },
                    std::move(projected.value));
            } else {
                if (!std::holds_alternative<Event>(projected.value)) {
                    throw Error({ErrorCode::PROTOCOL_FAILURE, "subscription-projection"});
                }

                projectedEvents.push_back(std::get<Event>(std::move(projected.value)));
            }
        }
    }

    template <class Event>
    static std::vector<Event> project(const client::SubscriptionBatch &batch,
                                      client::ReceiverProjectionWork projectionWork) {
        std::vector<Event> projectedEvents;
        projectedEvents.reserve(batch.eventCount());
        auto work = projectionWork;

        for (std::size_t index = 0; index < batch.records().size(); ++index) {
            auto group = batch.projectAll(index, work);

            if (!group) {
                throw Error({ErrorCode::PROTOCOL_FAILURE, "subscription-projection"});
            }

            appendGroup(projectedEvents, *group);
        }

        return projectedEvents;
    }

    template <class Event>
    static mux::BatchAction invoke(const std::shared_ptr<SubscriptionPort> &port_,
                                   const std::vector<Event> &projectedEvents,
                                   const std::shared_ptr<const ListenerSnapshot> &listeners,
                                   DispatchCompletion &completion, bool asynchronous = false) {
        // One selection lasts through the whole underlying batch. Reentrant mutation affects a later batch.
        bool complete = true;

        bool began = false;

        for (const auto &listener : *listeners) {
            if (port_->closeRequested.load(std::memory_order_acquire)) {
                complete = false;
                break;
            }

            if (!began) {
                std::lock_guard lock(port_->statistics->mutex);
                port_->statistics->deliveredAggregationPeriod = port_->statistics->selectedAggregationPeriod;

                if (!port_->statistics->selectedAggregationSnapshotBypass)
                    port_->statistics->nextAggregationDelivery =
                        std::chrono::steady_clock::now() + port_->statistics->selectedAggregationPeriod;

                began = true;
            }

            port_->statistics->update([](auto &s) {
                s.callbackCalls.add(1);
            });
            const auto started = std::chrono::steady_clock::now();
            bool failed = false;
            try {
                std::get<typename Subscription<Event>::Listener>(listener.callback->function)(projectedEvents);
            } catch (...) {
                failed = true;
            }
            const auto elapsed =
                std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - started)
                    .count();
            port_->statistics->update([&](auto &s) {
                if (failed)
                    s.callbackFailures.add(1);

                const auto duration = static_cast<std::uint64_t>(std::max<decltype(elapsed)>(0, elapsed));

                if (s.callbackDurationTotal.availability == core::StatisticAvailability::NO_SAMPLE)
                    s.callbackDurationTotal.availability = core::StatisticAvailability::AVAILABLE;

                s.callbackDurationTotal.add(duration);

                if (s.callbackDurationMaximum.availability == core::StatisticAvailability::NO_SAMPLE)
                    s.callbackDurationMaximum.availability = core::StatisticAvailability::AVAILABLE;

                s.callbackDurationMaximum.value = std::max(s.callbackDurationMaximum.value, duration);
                s.callbackDurationSamples.add(1);
            });

            if (failed) {
                completion.outcome = DispatchOutcome::CALLBACK_FAILED;

                if (asynchronous)
                    requestSubscriptionFailure(port_, {ErrorCode::CALLBACK_FAILURE, "subscription-listener"});
                else
                    failSubscription(port_, {ErrorCode::CALLBACK_FAILURE, "subscription-listener"});

                return mux::BatchAction::PAUSE;
            }
        }

        if (complete)
            completion.outcome = DispatchOutcome::DELIVERED;

        return mux::BatchAction::CONTINUE;
    }

    /** One HISTORY invocation claim, distinct from task execution and close admission. */
    enum class HistoryBegin { CURRENT, OBSOLETE, CLOSED };

    /** @param port Detached owner; its private delivery intent shares the command-publication mutex. */
    static void requireHistoryReplay(SubscriptionPort &port) noexcept {
        std::lock_guard lock(port.statistics->mutex);
        port.statistics->historyReplayRequired = true;
    }

    /** Claim one complete HISTORY invocation against accepted state, outside every pool lock.
     * @param port Detached subscription; the mutex defines BEGIN before any user instruction.
     * @param revision Immutable actually applied selection, absent for unchanged TICKER/STREAM semantics.
     * @return CURRENT permits invocation; OBSOLETE requests replay; CLOSED preserves the close fence.
     */
    static HistoryBegin claimHistoryBegin(SubscriptionPort &port, std::optional<std::uint64_t> revision) {
        if (!revision)
            return HistoryBegin::CURRENT;

        std::lock_guard lock(port.mutex);

        if (port.closeRequested.load(std::memory_order_acquire))
            return HistoryBegin::CLOSED;

        if (port.revision != *revision) {
            requireHistoryReplay(port);

            return HistoryBegin::OBSOLETE;
        }

        return HistoryBegin::CURRENT;
    }

    /** Linearize historical callback BEGIN against the producer's replay cutoff. */
    static bool claimReplayBegin(SubscriptionPort &port, std::optional<std::uint64_t> revision) noexcept {
        if (!revision)
            return true;

        const auto endpoint = port.endpoint.lock();

        if (!endpoint)
            return false;

        std::lock_guard lock(endpoint->mutex);

        return endpoint->connectionRevision == *revision;
    }

    template <class Event> struct Invocation final : CallbackInvocation {
        std::shared_ptr<SubscriptionPort> port;
        std::shared_ptr<const ListenerSnapshot> listeners;
        std::shared_ptr<CallbackExecutor> executor;
        const client::SubscriptionBatch *batch;
        client::ReceiverProjectionWork projectionWork;
        std::vector<Event> events;
        DispatchCompletion completion;
        const std::optional<std::uint64_t> historyRevision;
        const std::optional<std::uint64_t> replayRevision;
        bool obsolete = false;
        bool obsoleteReplay = false;

        Invocation(std::shared_ptr<SubscriptionPort> port, std::shared_ptr<const ListenerSnapshot> listeners,
                   std::shared_ptr<CallbackExecutor> executor, const client::SubscriptionBatch &batch,
                   client::ReceiverProjectionWork work, std::optional<std::uint64_t> historyRevision,
                   std::optional<std::uint64_t> replayRevision)
            : port(std::move(port)), listeners(std::move(listeners)), executor(std::move(executor)), batch(&batch),
              projectionWork(work),
              completion{this->port->statistics, batch.eventCount(), DispatchOutcome::DISCARDED, true},
              historyRevision(historyRevision), replayRevision(replayRevision) {
        }

        Invocation(const std::shared_ptr<SubscriptionPort> &port,
                   const std::shared_ptr<const ListenerSnapshot> &listeners,
                   const std::shared_ptr<CallbackExecutor> &executor, std::size_t count,
                   std::optional<std::uint64_t> history, std::optional<std::uint64_t> replay)
            : port(port), listeners(listeners), executor(executor), batch(nullptr), projectionWork{},
              completion{port->statistics, count}, historyRevision(history), replayRevision(replay) {
        }

        void prepare() override {
            events = project<Event>(*batch, projectionWork);
            batch = nullptr;
        }

        CallbackPostResult post(CallbackTask task) override {
            return executor->post(std::move(task));
        }

        void execute() noexcept override {
            obsoleteReplay = !claimReplayBegin(*port, replayRevision);

            if (obsoleteReplay)
                return;

            const auto begin = claimHistoryBegin(*port, historyRevision);
            obsolete = begin == HistoryBegin::OBSOLETE;

            if (begin == HistoryBegin::CURRENT)
                static_cast<void>(invoke<Event>(port, events, listeners, completion, true));
        }

        void finish(Diagnostic diagnostic) noexcept override {
            if (obsoleteReplay && diagnostic.code == ErrorCode::NONE)
                diagnostic = {ErrorCode::CALLBACK_CANCELLED, "callback-ondemand-transition"};

            if (obsolete && diagnostic.code == ErrorCode::NONE)
                diagnostic = {ErrorCode::CALLBACK_CANCELLED, "callback-history-revision"};

            if (historyRevision && diagnostic.code == ErrorCode::CALLBACK_CANCELLED &&
                diagnostic.stage == "callback-history-revision")
                requireHistoryReplay(*port);

            if (diagnostic.code != ErrorCode::NONE) {
                {
                    std::lock_guard lock(port->mutex);
                    port->callbackDispatchDiagnostic = diagnostic;
                }

                if (diagnostic.code == ErrorCode::CALLBACK_CANCELLED) {
                    if (auto endpoint = port->endpoint.lock()) {
                        std::lock_guard lock(endpoint->mutex);
                        endpoint->terminal.hadGap = endpoint->terminal.hadGap || completion.events != 0;
                    }
                } else {
                    requestSubscriptionFailure(port, diagnostic);
                }
            }

            listeners.reset();
            executor.reset();
            events.clear();
            completion.finish();
        }
    };

    template <class Event>
    mux::BatchAction deliver(const client::SubscriptionBatch &batch, std::shared_ptr<const ListenerSnapshot> &listeners,
                             std::shared_ptr<CallbackExecutor> &executor, DispatchCompletion &completion,
                             std::optional<std::uint64_t> historyRevision,
                             std::optional<std::uint64_t> replayRevision) {
        if (executor) {
            auto packet = std::make_unique<Invocation<Event>>(port_, std::move(listeners), std::move(executor), batch,
                                                              projectionWork_, historyRevision, replayRevision);
            completion.active = false; // The packet now owns the exact selected statistics completion.
            port_->callbackPool->submit(port_->callbackSlot, std::move(packet));

            return mux::BatchAction::PAUSE;
        }

        auto values = project<Event>(batch, projectionWork_);

        if (!claimReplayBegin(*port_, replayRevision) ||
            claimHistoryBegin(*port_, historyRevision) != HistoryBegin::CURRENT)
            return mux::BatchAction::CONTINUE;

        return invoke<Event>(port_, values, listeners, completion);
    }

    public:
    /** Retain only detached state and an explicit complete callback projection profile.
     * @param port Detached logical subscription.
     * @param projectionWork Finite independently replenished callback-boundary seed.
     */
    TypedConsumer(std::shared_ptr<SubscriptionPort> port, client::ReceiverProjectionWork projectionWork,
                  core::SubscriptionFamily family)
        : SubscriptionConsumer(port->statistics), port_(std::move(port)), projectionWork_(projectionWork),
          family_(family) {
    }

    /** Invoke ready owning values with no control mutex held.
     * @param batch Existing callback-scoped generic/projection view.
     * @return Queue action; application exceptions fail only this logical subscription.
     */
    mux::BatchAction onBatch(const client::SubscriptionBatch &batch) override {
        std::optional<SubscriptionDataCallbackScope> callbackScope;
        DispatchCompletion completion{port_->statistics, batch.eventCount(), DispatchOutcome::DISCARDED, true};
        {
            std::lock_guard lock(port_->mutex);
            port_->callbackSynchronousExecuting = true;
            completion.synchronousPort = port_;
        }
        const auto endpoint = port_->endpoint.lock();

        if (port_->closeRequested.load(std::memory_order_acquire) || !endpoint) {
            return mux::BatchAction::PAUSE;
        }

        std::shared_ptr<const ListenerSnapshot> listeners;
        std::optional<std::uint64_t> historyRevision;
        std::optional<std::uint64_t> replayRevision;
        std::shared_ptr<CallbackExecutor> executor;
        bool customPrepared = false;
        Diagnostic preparationDiagnostic;
        {
            // Endpoint-to-subscription order makes the whole selection atomic with producer source/clear fences.
            std::lock_guard endpointLock(endpoint->mutex);

            const bool currentSource =
                endpoint->connectionIntent && endpoint->activeDeliveryRevision == endpoint->connectionRevision;
            const bool retainedCache =
                !endpoint->connectionIntent && endpoint->pausedReplayFence == endpoint->connectionRevision;

            if ((!currentSource && !retainedCache) || endpoint->clearRevision > endpoint->clearedRevision ||
                endpoint->tapeAbortRequested) {
                endpoint->terminal.hadGap = endpoint->terminal.hadGap || !batch.records().empty();

                // Consume an obsolete offer without permanently pausing this still-live stable registration.
                return mux::BatchAction::CONTINUE;
            }

            std::lock_guard lock(port_->mutex);

            if (family_ == core::SubscriptionFamily::HISTORY && batch.appliedDesiredRevision() != port_->revision) {
                if (!port_->closeRequested.load(std::memory_order_acquire) && port_->listeners &&
                    !port_->listeners->empty() && !batch.records().empty())
                    requireHistoryReplay(*port_);

                return mux::BatchAction::CONTINUE;
            }

            if (family_ == core::SubscriptionFamily::HISTORY)
                historyRevision = batch.appliedDesiredRevision();

            if (endpoint->onDemand)
                replayRevision = endpoint->connectionRevision;

            listeners = port_->listeners;
            executor = port_->eventExecutor ? port_->eventExecutor : endpoint->eventExecutor;
            const auto customRevision =
                port_->callbackPool ? port_->callbackPool->snapshot(port_->callbackSlot).retirementRevision : 0;

            if (customRevision >= UINT64_MAX - port_->callbackSynchronousRetirementRevision) {
                preparationDiagnostic = {ErrorCode::RESOURCE_LIMIT, "callback-retirement-revision"};
            } else if (executor && listeners && !listeners->empty()) {
                try {
                    port_->callbackPool->begin(port_->callbackSlot,
                                               {port_->changes, &endpoint->callbackFence, port_->control});

                    if (endpoint->options.contract == DeliveryContract::MIXED)
                        port_->statistics->sharedCallbackInFlight.store(true, std::memory_order_release);

                    // Transfer one selected completion without a false-quiescent intermediate cut.
                    port_->callbackSynchronousExecuting = false;
                    completion.synchronousPort.reset();
                    customPrepared = true;
                    port_->callbackHistoryRevision = historyRevision;
                } catch (const Error &error) {
                    preparationDiagnostic = error.diagnostic();
                }
            }
        }

        if (!customPrepared) {
            callbackScope.emplace(port_->changes);
        }

        if (preparationDiagnostic.code != ErrorCode::NONE) {
            failSubscription(port_, preparationDiagnostic);

            return mux::BatchAction::PAUSE;
        }

        if (!listeners || listeners->empty()) {
            return mux::BatchAction::CONTINUE;
        }

        try {
            return withEventType(port_->eventDelivery, [&]<class Event>() {
                return deliver<Event>(batch, listeners, executor, completion, historyRevision, replayRevision);
            });
        } catch (const std::bad_alloc &) {
            failSubscription(port_, {ErrorCode::ALLOCATION_FAILURE, "subscription-projection"});
        } catch (...) {
            failSubscription(port_, {ErrorCode::RESOURCE_LIMIT, "subscription-projection"});
        }

        if (customPrepared && completion.active) {
            callbackScope.emplace(port_->changes);
            listeners.reset();
            executor.reset();
            completion.finish();
            port_->callbackPool->abortPreparation(port_->callbackSlot);
        }

        return mux::BatchAction::PAUSE;
    }
};

/** A synchronous packet stores only the vector matching the immutable public event shape. */
template <class Variant> struct TypedVectors;

template <class... Event> struct TypedVectors<std::variant<Event...>> {
    using Type = std::variant<std::monostate, std::vector<Event>..., std::vector<RegisteredEvent>>;
};

class FundedTypedConsumer final : public TypedConsumer, public client::detail::ReceiverPreOffer {
    using ByteError = core::detail::RecordBlockError;
    using Loan = core::detail::RecordByteReservation;
    using Work = client::ReceiverProjectionWork;

    struct Cut {
        std::uint64_t source, active, clear, cleared, pause, revision, retirement;
        const void *listeners;
        const void *executor;
        bool connected, onDemand, closing, abort, historyStale, idle;

        bool operator==(const Cut &) const = default;
    };

    struct Candidate {
        CallbackPacketLease lease; // Last to refund after every packet member and synchronous completion.
        DispatchCompletion synchronous;
        std::shared_ptr<EndpointPort> endpoint;
        std::shared_ptr<const ListenerSnapshot> listeners;
        std::shared_ptr<CallbackExecutor> executor;
        typename TypedVectors<RegisteredEvent>::Type vectors;
        std::unique_ptr<CallbackInvocation> invocation;
        DispatchCompletion *completion = nullptr;
        std::optional<std::uint64_t> history, replay;
        Cut cut{};
        bool discard = false;
    };

    std::shared_ptr<core::detail::RecordByteState> child_;
    std::size_t fixed_;
    mux::detail::QueuePreOfferWork queueQuantum_;
    std::optional<Candidate> pending_;

    Cut observe(const EndpointPort &endpoint, std::optional<std::uint64_t> applied) const noexcept {
        const auto retirement = callbackRetirementSnapshotLocked(*port_);
        const auto ticks = endpoint.closeDeadline.load(std::memory_order_acquire);
        const bool closing = endpoint.closeRequested.load(std::memory_order_acquire);
        const auto now = std::chrono::steady_clock::now().time_since_epoch().count();

        return {endpoint.connectionRevision,
                endpoint.activeDeliveryRevision,
                endpoint.clearRevision,
                endpoint.clearedRevision,
                endpoint.pausedReplayFence,
                port_->revision,
                retirement.retirementRevision,
                port_->listeners.get(),
                port_->eventExecutor ? port_->eventExecutor.get() : endpoint.eventExecutor.get(),
                endpoint.connectionIntent,
                endpoint.onDemand.has_value(),
                closing,
                endpoint.tapeAbortRequested || endpoint.callbackAbortCutoff || (closing && (!ticks || now >= ticks)),
                family_ == core::SubscriptionFamily::HISTORY && applied != port_->revision,
                retirement.quiescent};
    }

    static bool sourceEligible(const Cut &cut) noexcept {
        return cut.clear == cut.cleared && (cut.connected ? cut.active == cut.source : cut.pause == cut.source);
    }

    static Diagnostic projectionError(const client::ReceiverProjectionFailure &failure) {
        if (const auto *receiver = std::get_if<client::ReceiverError>(&failure)) {
            if (*receiver == client::ReceiverError::WORK_LIMIT)
                return {ErrorCode::WORK_LIMIT, "subscription-projection"};

            if (*receiver == client::ReceiverError::ALLOCATION_FAILURE)
                return {ErrorCode::ALLOCATION_FAILURE, "subscription-projection"};

            if (*receiver == client::ReceiverError::RESOURCE_LIMIT)
                return {ErrorCode::RESOURCE_LIMIT, "subscription-projection"};
        }

        if (const auto *mapper = std::get_if<events::MappingError>(&failure)) {
            if (*mapper == events::MappingError::ALLOCATION_FAILURE)
                return {ErrorCode::ALLOCATION_FAILURE, "subscription-projection"};

            if (*mapper == events::MappingError::RESOURCE_LIMIT)
                return {ErrorCode::RESOURCE_LIMIT, "subscription-projection"};
        }

        return {ErrorCode::PROTOCOL_FAILURE, "subscription-projection"};
    }

    [[noreturn]] static void projectionFailure(const client::detail::FundedProjectionFailure &failure,
                                               bool canYieldWork) {
        if (const auto *budget = std::get_if<ByteError>(&failure))
            throw *budget;

        const auto error = projectionError(std::get<client::ReceiverProjectionFailure>(failure));

        if (canYieldWork && error.code == ErrorCode::WORK_LIMIT)
            throw mux::QueueError::WORK_LIMIT;

        throw error;
    }

    static std::size_t vectorBytes(std::size_t count, std::size_t element) {
        if (count > std::numeric_limits<std::size_t>::max() / element)
            throw ByteError::SIZE_OVERFLOW;

        return count * element;
    }

    void grow(Loan &loan, std::size_t total) const {
        if (core::detail::recordByteSum(fixed_, total) > child_->capacity)
            throw ByteError::CAPACITY_EXCEEDED;

        if (total > loan.size()) {
            if (auto admission = loan.tryGrowTo(total); !admission)
                throw admission.error();
        }
    }

    struct Prefix {
        std::size_t rows = 0, outputs = 0, fields = 0, fieldPeak = 0, peak = 0;
        Work build{};
    };

    /** Try both full selection and the last affordable short rebuild. Only the chosen DTOs are constructed. */
    Prefix price(const client::detail::ReceiverPlan &plan, const mux::detail::QueuePreOfferSelection &selection,
                 std::size_t element, std::size_t invocationBytes, mux::QueueWork &turn, Loan &loan) {
        using core::detail::recordByteSum;
        Prefix prospective, guaranteed;
        Work held{}; // Guaranteed construction and (only for a short response) its Mux rebuild.
        // The catalog prices one physical row group; callback work remains cumulative in turn and held.
        const auto &rowAllowance = projectionWork_;
        const auto supplied = selection.turnStart();
        const bool fullTurn = supplied.visits >= queueQuantum_.visits &&
                              supplied.textUnits >= queueQuantum_.textUnits && supplied.bytes >= queueQuantum_.bytes;
        const auto insufficientWork = [&] {
            if (fullTurn)
                throw Diagnostic{ErrorCode::WORK_LIMIT, prospective.rows ? "subscription-pre-offer-reseal-work"
                                                                         : "subscription-pre-offer-group"};

            throw mux::QueueError::WORK_LIMIT;
        };

        for (const auto &row : selection.records()) {
            try {
                const auto outputs = recordByteSum(prospective.outputs, row.projections.count());
                const auto storage = recordByteSum(invocationBytes, vectorBytes(outputs, element));
                const auto before = recordByteSum(storage, prospective.fields);
                grow(loan, recordByteSum(storage, prospective.fieldPeak));
                events::detail::CandlePacketCredit credit{loan, before};
                const Work start{std::min(rowAllowance.visits, turn.visits - held.visits),
                                 std::min(rowAllowance.textUnits, turn.textUnits - held.textUnits),
                                 std::min(rowAllowance.bytes, turn.bytes - held.bytes)};
                auto left = start;
                const auto result = client::detail::priceReceiverRecord(plan, row, left, {child_, fixed_, &credit});
                const Work cost{start.visits - left.visits, start.textUnits - left.textUnits, start.bytes - left.bytes};
                const bool fullProjection = start.visits == rowAllowance.visits &&
                                            start.textUnits == rowAllowance.textUnits &&
                                            start.bytes == rowAllowance.bytes;
                turn.visits -= cost.visits;
                turn.textUnits -= cost.textUnits;
                turn.bytes -= cost.bytes;

                if (!result) {
                    if (!prospective.rows && fullProjection) {
                        const auto *projection = std::get_if<client::ReceiverProjectionFailure>(&result.error());
                        const auto *receiver = projection ? std::get_if<client::ReceiverError>(projection) : nullptr;

                        if (receiver && *receiver == client::ReceiverError::WORK_LIMIT)
                            throw Diagnostic{ErrorCode::WORK_LIMIT, "subscription-projection-group"};
                    }

                    projectionFailure(result.error(), true);
                }

                if (result->size != row.projections.count())
                    throw Diagnostic{ErrorCode::PROTOCOL_FAILURE, "subscription-projection-count"};

                const auto fieldPeak = std::max(prospective.fieldPeak, recordByteSum(prospective.fields, result->peak));
                const auto peak = recordByteSum(storage, fieldPeak);
                grow(loan, peak);
                const Work build{recordByteSum(prospective.build.visits, cost.visits),
                                 recordByteSum(prospective.build.textUnits, cost.textUnits),
                                 recordByteSum(prospective.build.bytes, cost.bytes)};

                if (build.visits > turn.visits || build.textUnits > turn.textUnits || build.bytes > turn.bytes)
                    throw mux::QueueError::WORK_LIMIT;

                prospective = {prospective.rows + 1,
                               outputs,
                               recordByteSum(prospective.fields, result->bytes),
                               fieldPeak,
                               peak,
                               build};
                const auto reseal = selection.resealWork(prospective.rows);

                if (reseal && reseal->visits <= turn.visits - build.visits &&
                    reseal->bytes <= turn.bytes - build.bytes) {
                    guaranteed = prospective;
                    held = {build.visits + reseal->visits, build.textUnits, build.bytes + reseal->bytes};
                }

                // An intermediate prefix without rebuild credit may still reach the original full batch.
            } catch (ByteError pressure) {
                if (pressure != ByteError::WOULD_BLOCK && pressure != ByteError::CAPACITY_EXCEEDED &&
                    pressure != ByteError::SIZE_OVERFLOW)
                    throw;

                if (!guaranteed.rows) {
                    if (!prospective.rows || pressure == ByteError::WOULD_BLOCK)
                        throw;

                    // A later row cannot blame an already admissible head for its own byte refusal.
                    insufficientWork();
                }

                break;
            } catch (mux::QueueError work) {
                if (work != mux::QueueError::WORK_LIMIT)
                    throw;

                if (!guaranteed.rows)
                    insufficientWork();

                break;
            }
        }

        // All pricing scratch has retired. Only retained construction work is spent, once, before its allocations.
        if (!loan.trimTo(guaranteed.peak))
            throw ByteError::INVALID_RANGE;

        turn.visits -= guaranteed.build.visits;
        turn.textUnits -= guaranteed.build.textUnits;
        turn.bytes -= guaranteed.build.bytes;

        return guaranteed;
    }

    template <class Event>
    std::size_t build(const client::detail::ReceiverPlan &plan, const mux::detail::QueuePreOfferSelection &selection,
                      mux::QueueWork &turn) {
        auto &p = *pending_;
        auto &loan = p.lease.packetBytes;
        const auto invocationBytes = p.executor ? sizeof(Invocation<Event>) : 0;
        auto prefix = price(plan, selection, sizeof(Event), invocationBytes, turn, loan);
        std::vector<Event> *out;

        if (p.executor) {
            auto packet = std::make_unique<Invocation<Event>>(port_, p.listeners, p.executor, prefix.outputs, p.history,
                                                              p.replay);
            p.completion = &packet->completion;
            out = &packet->events;
            p.invocation = std::move(packet);
        } else {
            p.synchronous.state = port_->statistics;
            p.synchronous.events = prefix.outputs;
            p.completion = &p.synchronous;
            out = &p.vectors.template emplace<std::vector<Event>>();
        }

        out->reserve(prefix.outputs);

        if (out->capacity() != prefix.outputs)
            throw Diagnostic{ErrorCode::UNSUPPORTED_PROFILE, "callback-vector-layout"};

        for (const auto &row : selection.records().first(prefix.rows)) {
            events::detail::CandlePacketCredit credit{loan, 0};
            auto group =
                client::detail::projectFundedReceiverRecord(plan, row, prefix.build, {child_, fixed_, &credit});

            if (!group)
                projectionFailure(group.error(), false); // The selected row's construction is already prepaid.

            appendGroup(*out, *group);
        }

        const auto detached = prefix.peak - loan.size();
        const auto final = core::detail::recordByteSum(
            core::detail::recordByteSum(invocationBytes, vectorBytes(prefix.outputs, sizeof(Event))), prefix.fields);

        if (detached > final || !loan.trimTo(final - detached))
            throw ByteError::INVALID_RANGE;

        return prefix.rows;
    }

    public:
    FundedTypedConsumer(const std::shared_ptr<SubscriptionPort> &port, Work work, core::SubscriptionFamily family,
                        const std::shared_ptr<core::detail::RecordByteState> &child, std::size_t fixed,
                        mux::detail::QueuePreOfferWork queueQuantum)
        : TypedConsumer(port, work, family), child_(child), fixed_(fixed), queueQuantum_(queueQuantum) {
    }

    std::expected<bool, mux::QueueFailure> prepare(const client::detail::ReceiverPlan &plan,
                                                   const mux::detail::QueuePreOfferSelection &selection,
                                                   mux::QueueWork &turn) override {
        auto answer = preparePrefix(plan, selection, turn);

        if (!answer)
            return std::unexpected(answer.error());

        if (*answer == selection.size())
            return true;

        abort();

        return false;
    }

    std::expected<std::size_t, mux::QueueFailure> preparePrefix(const client::detail::ReceiverPlan &plan,
                                                                const mux::detail::QueuePreOfferSelection &selection,
                                                                mux::QueueWork &turn) override {
        auto &p = pending_.emplace();
        p.endpoint = port_->endpoint.lock();

        if (!p.endpoint)
            return 0;

        try {
            {
                std::lock_guard endpoint(p.endpoint->mutex);
                std::lock_guard subscription(port_->mutex);
                std::lock_guard cutoff(p.endpoint->credentialCloseMutex);
                p.history =
                    family_ == core::SubscriptionFamily::HISTORY ? selection.appliedDesiredRevision() : std::nullopt;
                p.cut = observe(*p.endpoint, p.history);

                if (port_->closeRequested.load() || p.cut.abort || !p.cut.idle)
                    return 0;

                if (p.cut.retirement == UINT64_MAX)
                    throw Diagnostic{ErrorCode::RESOURCE_LIMIT, "callback-retirement-revision"};

                p.listeners = port_->listeners;
                p.executor = port_->eventExecutor ? port_->eventExecutor : p.endpoint->eventExecutor;
                p.replay = p.cut.onDemand ? std::optional{p.cut.source} : std::nullopt;
                p.discard = !sourceEligible(p.cut) || p.cut.historyStale || !p.listeners || p.listeners->empty();
            }

            if (!selection.size() || selection.records().size() != selection.size())
                throw Diagnostic{ErrorCode::PROTOCOL_FAILURE, "subscription-pre-offer-records"};

            if (p.discard) {
                p.synchronous.state = port_->statistics;

                for (const auto &row : selection.records()) {
                    if (!turn.visits)
                        throw mux::QueueError::WORK_LIMIT;

                    --turn.visits;
                    p.synchronous.events = core::detail::recordByteSum(p.synchronous.events, row.projections.count());
                }

                p.completion = &p.synchronous;

                return selection.size();
            }

            p.lease = {port_->changes, &p.endpoint->callbackFence, port_->control, Loan::adopt(child_, 0)};

            return withEventType(port_->eventDelivery, [&]<class Event> {
                return build<Event>(plan, selection, turn);
            });
        } catch (ByteError error) {
            if (error == ByteError::CAPACITY_EXCEEDED || error == ByteError::SIZE_OVERFLOW)
                requestSubscriptionFailure(port_, {ErrorCode::RESOURCE_LIMIT, "receiving-byte-callback-packet", 0, 0,
                                                   ReceivingResourceRefusal{ReceivingResourceDomain::CALLBACK_DELIVERY,
                                                                            ReceivingResourceCause::OVERSIZED}});
            else if (error == ByteError::ALLOCATION_FAILURE)
                requestSubscriptionFailure(port_, {ErrorCode::ALLOCATION_FAILURE, "subscription-projection"});
            else if (error != ByteError::WOULD_BLOCK)
                requestSubscriptionFailure(port_, {ErrorCode::PROTOCOL_FAILURE, "subscription-pre-offer-credit"});
        } catch (mux::QueueError work) {
            return std::unexpected(mux::QueueFailure{work, {}});
        } catch (const Diagnostic &diagnostic) {
            requestSubscriptionFailure(port_, diagnostic);
        } catch (const Error &error) {
            requestSubscriptionFailure(port_, error.diagnostic());
        } catch (const std::bad_alloc &) {
            requestSubscriptionFailure(port_, {ErrorCode::ALLOCATION_FAILURE, "subscription-projection"});
        }

        return 0;
    }

    Diagnostic commitCandidate(mux::detail::QueuePreOfferCommit &token) noexcept {
        auto &p = *pending_;
        std::lock_guard endpoint(p.endpoint->mutex);
        std::lock_guard subscription(port_->mutex);
        std::lock_guard cutoff(p.endpoint->credentialCloseMutex);

        if (port_->closeRequested.load() || p.cut != observe(*p.endpoint, p.history))
            return {};

        if (p.executor && !p.discard) {
            const auto result = port_->callbackPool->beginPreOffer(port_->callbackSlot, p.lease, token);

            if (result == CallbackSlotCommitResult::EXHAUSTED)
                return {ErrorCode::RESOURCE_LIMIT, "callback-retirement-revision"};

            if (result == CallbackSlotCommitResult::INVALID_LEASE)
                return {ErrorCode::INVALID_ARGUMENT, "callback-pre-offer-lease"};

            if (result != CallbackSlotCommitResult::ARMED)
                return {};

            if (p.endpoint->options.contract == DeliveryContract::MIXED)
                port_->statistics->sharedCallbackInFlight.store(true, std::memory_order_release);

            port_->callbackHistoryRevision = p.history;
        } else {
            if (!token.consume())
                return {};

            port_->callbackSynchronousExecuting = true;
            p.synchronous.synchronousPort = port_;

            if (!sourceEligible(p.cut))
                p.endpoint->terminal.hadGap = true;

            if (p.cut.historyStale && p.listeners && !p.listeners->empty())
                requireHistoryReplay(*port_);
        }

        p.completion->active = true;

        return {};
    }

    void commit(mux::detail::QueuePreOfferCommit &token) noexcept override {
        const auto diagnostic = commitCandidate(token);

        if (diagnostic.code != ErrorCode::NONE)
            requestSubscriptionFailure(port_, diagnostic);
    }

    void abort() noexcept override {
        // No completion was armed. In particular, abort must not dispatch deferred observer callbacks.
        pending_.reset();
    }

    mux::BatchAction onBatch(const client::SubscriptionBatch &) override {
        auto &p = *pending_;

        if (p.invocation) {
            auto packet = std::move(p.invocation);
            pending_.reset();
            port_->callbackPool->submitPrepared(port_->callbackSlot, std::move(packet));

            return mux::BatchAction::PAUSE;
        }

        auto result = mux::BatchAction::CONTINUE;
        // Capture destruction and completion retirement remain inside the synchronous delivery barrier.
        SubscriptionDataCallbackScope scope(port_->changes);

        if (!p.discard) {
            if (claimReplayBegin(*port_, p.replay) && claimHistoryBegin(*port_, p.history) == HistoryBegin::CURRENT)
                result = withEventType(port_->eventDelivery, [&]<class Event> {
                    return invoke<Event>(port_, std::get<std::vector<Event>>(p.vectors), p.listeners, p.synchronous);
                });
        }

        pending_.reset();

        return result;
    }
};

/** Destroy physical backing before returning its detached credit. Legacy objects use ordinary deletion.
 * @tparam T SDK worker object whose complete storage is charged to account.
 */
template <class T> struct NativeByteDelete {
    std::shared_ptr<core::detail::RecordByteState> account;

    void operator()(T *value) const noexcept {
        if (!value)
            return;

        if (!account) {
            delete value;

            return;
        }

        std::destroy_at(value);
        core::detail::RecordBlockAllocator<T>{account}.deallocate(value, 1);
    }
};

/** @tparam T SDK worker object with a detached byte-accounting deleter. */
template <class T> using NativeByteOwner = std::unique_ptr<T, NativeByteDelete<T>>;

/** Construct after admission and refund a failed allocation or constructor exactly once.
 * @tparam T Worker object constructed in one allocator request.
 * @tparam Args Constructor argument types.
 * @param account Paying detached domain, or null for a legacy uncharged object.
 * @param prepaid The fixed registration escrow has already transferred this exact allocation's credit.
 * @param args Forwarded constructor values.
 * @return Object whose deleter frees physical backing before refunding its account.
 */
template <class T, class... Args>
NativeByteOwner<T> makeNativeByteOwner(std::shared_ptr<core::detail::RecordByteState> account, bool prepaid,
                                       Args &&...args) {
    if (!account)
        return {new T(std::forward<Args>(args)...), NativeByteDelete<T>{}};

    core::detail::RecordBlockAllocator<T> allocator{account, false, prepaid};
    auto *storage = allocator.allocate(1);

    try {
        std::construct_at(storage, std::forward<Args>(args)...);
    } catch (...) {
        allocator.deallocate(storage, 1);
        throw;
    }

    return {storage, NativeByteDelete<T>{std::move(account)}};
}

struct NativeSubscription;
using NativeSubscriptionOwner = NativeByteOwner<NativeSubscription>;

/** Actual logical registration; created, mutated and destroyed only on the SDK worker. */
struct NativeSubscription {
    std::shared_ptr<SubscriptionPort> port; ///< Detached producer state kept alive through callback return.
    std::shared_ptr<client::SubscriptionConsumer> consumer;        ///< Original complete receiver callable.
    const client::detail::ReceiverPlan *observationPlan = nullptr; ///< Borrowed while this exact handle stays live.
    mux::MuxHandle handle;               ///< Existing registration, not an ad hoc filtering callback.
    mux::MuxCommandTicket ticket;        ///< At most one pending real desired replacement.
    std::uint64_t submittedRevision = 0; ///< Frontend revision associated with the actual ticket.
    bool hasSubmitted = false;           ///< Distinguishes initial empty desire from an unsubmitted registration.
    bool stopping = false;               ///< A reserved registration cutoff was already forwarded.
    bool openingMixed = false;           ///< Native slots held without submitting desired or exposing ACTIVE.
    std::array<NativeSubscriptionOwner, 3> lanes;       ///< Mixed-only family registrations.
    mux::detail::NativeConsumerBytes::Owner queueBytes; ///< One logical quota shared by all participating families.
    EventSelection selection{};

    ~NativeSubscription() {
        observationPlan = nullptr;
    }
};

/** One real local source, without a recovery factory or wire subscription composer. */
struct NativeTape {
    std::optional<TapeFileSource> source;       ///< Worker-local parser/file, empty across a source reset.
    mux::MuxQueue queue;                        ///< Ordinary typed subscription/collector owner.
    std::optional<protocol::LiveEvent> pending; ///< Complete event retained until actual queue acceptance.
    bool inputEnded = false;                    ///< EOF or input failure; admitted callback work is still drained.
    bool deadlineExpired = false;               ///< Actual drain timeout requested abort.
    bool restartResetRequested = false;         ///< This restart has published exactly one queue reset.
    bool aborting = false;                      ///< An explicit or expired terminal abort was forwarded.

    NativeTape(const TapeSourceRequest &request, const ReceivingProfile &profile, mux::MuxQueue value,
               protocol::LiveWork &work, std::optional<std::size_t> decodedFrameBytes = {},
               TapeSourceInput *input = nullptr)
        : source(std::in_place, request.path, request.options, profile.schema,
                 profile.endpoint.settings().budgets.session, profile.family, work, decodedFrameBytes, input),
          queue(std::move(value)) {
    }
};

/** Use the selected paid aggregate Quote provenance for the local HTTP source. */
OnDemandSource prepareOnDemandSource(const OnDemandRequest &request, const ReceivingProfile &profile,
                                     const EndpointOptions &options, const transport::detail::BootstrapLease &bootstrap,
                                     protocol::LiveWork &work) {
    if (!profile.byteOwner) {
        return OnDemandSource(request, profile.schema, options, profile.endpoint.settings(), bootstrap, work);
    }

    const auto *domains = profile.byteOwner->profile->networkDomains();
    const auto bindings = profile.bindingView();

    for (std::size_t index = 0; index < bindings.size(); ++index) {
        const auto &binding = bindings[index];

        if (binding.kind != client::PreparedEventKind::QUOTE || binding.projection != events::EventProjection::NATIVE ||
            profile.bindingExchange(index) != 0) {
            continue;
        }

        if (!domains) {
            reject(ErrorCode::INVALID_STATE, "ondemand-source-domains");
        }

        auto pressure = core::detail::RecordBlockError::INVALID_RECORD;
        auto source = OnDemandSource::createForSource(
            request, profile.schema.recordContext(binding.localId), receivingSchemaOrigin(profile.byteCatalog->source),
            *domains, profile.byteOwner->profile->permanentInputBytes(), profile.byteOwner->policy.decodedFrameBytes,
            options, profile.endpoint.settings(), bootstrap, work, &pressure);

        if (!source) {
            throw Error(source.error());
        }

        return std::move(*source);
    }

    reject(ErrorCode::UNSUPPORTED_PROFILE, "ondemand-quote-binding");
}

/** One historical HTTP owner and the ordinary collector for its isolated endpoint epoch. */
struct NativeOnDemand {
    OnDemandSource source;
    mux::MuxQueue queue;
    std::optional<protocol::LiveEvent> pending;
    bool inputEnded = false;
    bool deadlineExpired = false;
    bool epochPublished = false;
    bool transitionRetirement = false;
    std::chrono::steady_clock::time_point nextPlaybackObservation{};

    NativeOnDemand(const OnDemandRequest &request, const ReceivingProfile &profile, const EndpointOptions &options,
                   const transport::detail::BootstrapLease &bootstrap, mux::MuxQueue value, protocol::LiveWork &work)
        : source(prepareOnDemandSource(request, profile, options, bootstrap, work)), queue(std::move(value)) {
    }
};

/** Worker-local native endpoint. Member order keeps preparation alive beyond its recovery owners. */
struct NativeEndpoint {
    std::shared_ptr<EndpointPort> port; ///< Detached producer state, independent of public facade destruction.
    ReceivingProfile profile;           ///< Complete immutable configuration and fixed work seeds.
    std::optional<ReceivingProfile> tickerProfile;
    std::optional<ReceivingProfile> streamProfile;
    std::uint64_t appliedRevision = 0;         ///< Worker-only source identity; outlives any borrowing TLS attempt.
    std::optional<transport::TcpRecovery> tcp; ///< Owns the core for a plain source.
#if defined(ORG_TTLDTOR_QDCXX_FEED_HAS_TLS)
    std::optional<transport::TlsRecovery> tls; ///< Owns the core for a verified TLS source.
    transport::TlsWork tlsTurn;                ///< Fixed maximum of one qualified operation per recovery poll.
#endif
    transport::detail::RecoveryCore *recovery = nullptr; ///< Borrowed from the selected stable worker owner.
    std::optional<NativeOnDemand> onDemand;              ///< Sole historical HTTP owner on this worker.
    std::optional<NativeTape> tape; ///< Sole alternative local file/protocol/queue owner on this worker.
    using SubscriptionSlot = NativeSubscriptionOwner;
    std::vector<SubscriptionSlot, core::detail::RecordBlockAllocator<SubscriptionSlot>> subscriptions;
    ///< Runtime registration directory, charged to INPUT when byte receiving is selected.
    bool draining = false;                        ///< Actual admitted-prefix drain requested once.
    std::uint64_t appliedAggregationRevision = 0; ///< Latest intent copied into the fixed recovery slot.
    bool aggregationConfigured = false;           ///< Initial default/reset is also an actual protocol property.
    std::uint64_t appliedClearRevision = 0;       ///< Sticky clear included in that physical control.
    std::uint64_t publicEpochBase = 0;            ///< Stable offset only for TCP selected after local replay.
    std::uint32_t actualAttempts = 0; ///< Last actual factory-entry count, never inferred from desired state.

    /** Adopt nonnative immutable preparation on the worker.
     * @param port Detached endpoint route/policy.
     * @param profile Complete receiving preparation.
     */
    NativeEndpoint(std::shared_ptr<EndpointPort> port, ReceivingProfile profile)
        : port(std::move(port)), profile(std::move(profile)),
          subscriptions(
              this->port->limits.maximumSubscriptionsPerEndpoint,
              core::detail::RecordBlockAllocator<SubscriptionSlot>{
                  this->port->receivingBytes ? this->port->receivingBytes->profile->inputBudget().state() : nullptr}) {
    }

    /** Advance the selected network owner, preserving the TLS wrapper's scoped work and operation lease. */
    std::expected<transport::RecoveryStatus, transport::RecoveryDiagnostic> poll(transport::RecoveryTurnWork &work) {
#if defined(ORG_TTLDTOR_QDCXX_FEED_HAS_TLS)

        if (tls) {
            auto tlsWork = tlsTurn;
            auto result = tls->poll(work, tlsWork);

            if (!result)
                return std::unexpected(result.error());

            return result->recovery;
        }

#endif

        return tcp->poll(work);
    }
};

using NativeEndpointOwner = NativeByteOwner<NativeEndpoint>;

std::size_t receivingFixedInputBytes(const NativeEndpoint &endpoint) noexcept;

/** The directory is constructed at its exact size in both qualified standard-library profiles. */
std::size_t nativeReceivingInputBytes(const RuntimeOptions &options) {
    const auto count = options.maximumSubscriptionsPerEndpoint;

    if (count >
        (std::numeric_limits<std::size_t>::max() - sizeof(NativeEndpoint)) / sizeof(NativeEndpoint::SubscriptionSlot))
        reject(ErrorCode::RESOURCE_LIMIT, "receiving-byte-endpoint-directory");

    return sizeof(NativeEndpoint) + count * sizeof(NativeEndpoint::SubscriptionSlot);
}

NativeEndpointOwner makeNativeEndpoint(const std::shared_ptr<EndpointPort> &port, ReceivingProfile profile) {
    return makeNativeByteOwner<NativeEndpoint>(
        port->receivingBytes ? port->receivingBytes->profile->inputBudget().state() : nullptr, false, port,
        std::move(profile));
}

NativeSubscriptionOwner makeNativeSubscription(const NativeEndpoint &endpoint,
                                               const std::shared_ptr<SubscriptionPort> &port,
                                               client::detail::ReceiverFixedReservation *fixed) {
    try {
        if (!endpoint.port->receivingBytes)
            return makeNativeByteOwner<NativeSubscription>(nullptr, false);

        if (!fixed)
            reject(ErrorCode::INVALID_STATE, "receiving-byte-registration-control");

        auto credit = fixed->takePlan(sizeof(NativeSubscription));
        (void)credit.transferToAllocator(sizeof(NativeSubscription));

        return makeNativeByteOwner<NativeSubscription>(port->receivingGrants.callback, true);
    } catch (core::detail::RecordBlockError error) {
        refuseRegistrationBytes(ReceivingResourceDomain::CALLBACK_DELIVERY, error);
    }
}

[[noreturn]] void refuseByteCatalog(ByteCatalogFailure failure, std::string_view stage) {
    if (failure.cause == ByteCatalogError::OCCUPIED)
        throw Error({ErrorCode::RESOURCE_LIMIT, stage, 0, 0,
                     ReceivingResourceRefusal{failure.domain, ReceivingResourceCause::OCCUPIED}});

    if (failure.cause == ByteCatalogError::OVERSIZED)
        throw Error({ErrorCode::RESOURCE_LIMIT, stage, 0, 0,
                     ReceivingResourceRefusal{failure.domain, ReceivingResourceCause::OVERSIZED}});

    if (failure.cause == ByteCatalogError::ALLOCATION_FAILURE)
        reject(ErrorCode::ALLOCATION_FAILURE, stage);

    reject(ErrorCode::UNSUPPORTED_PROFILE, stage);
}

#if defined(ORG_TTLDTOR_QDCXX_FEED_HAS_TLS)
/** Order the allocation-free TLS authorization commit with actual producer control admission. */
bool admitCredentialAction(void *owner, std::uint64_t revision, void *context,
                           transport::detail::TlsCredentialAttempt::Action action) noexcept {
    auto &port = *static_cast<EndpointPort *>(owner);
    std::lock_guard state(port.mutex);
    std::lock_guard close(port.credentialCloseMutex);

    if (revision == 0 || revision != port.connectionRevision || !port.connectionIntent ||
        port.closeRequested.load(std::memory_order_acquire))
        return false;

    if (action)
        action(context);

    return true;
}
#endif

mux::MuxQueue *localSourceQueue(NativeEndpoint &endpoint) noexcept {
    if (endpoint.tape)
        return &endpoint.tape->queue;

    return endpoint.onDemand ? &endpoint.onDemand->queue : nullptr;
}

std::size_t receivingFixedInputBytes(const NativeEndpoint &endpoint) noexcept {
    if (!endpoint.port->receivingBytes)
        return 0;

    auto fixed = endpoint.profile.byteNetwork ? endpoint.profile.byteNetwork->permanentInputBytes
                                              : endpoint.port->receivingBytes->profile->permanentInputBytes();

    if (endpoint.recovery)
        fixed = std::max(fixed, endpoint.recovery->receivingFixedInputBytes());

    if (endpoint.tape && endpoint.tape->source)
        fixed = std::max(fixed, endpoint.tape->source->fixedInputBytes());

    if (endpoint.onDemand) {
        fixed = std::max(fixed, endpoint.onDemand->source.fixedInputBytes());
    }

    return fixed;
}

/** Fixed duration for one external caller waiting on an existing runtime owner. */
constexpr auto LATEST_EVENT_READ_TIMEOUT = std::chrono::seconds{1};
constexpr unsigned LASTING_EVENT_TYPES =
    static_cast<unsigned>(EventSelection::QUOTE) | static_cast<unsigned>(EventSelection::PROFILE) |
    static_cast<unsigned>(EventSelection::TRADE) | static_cast<unsigned>(EventSelection::TRADE_ETH) |
    static_cast<unsigned>(EventSelection::SUMMARY) | static_cast<unsigned>(EventSelection::TEXT_CONFIGURATION) |
    static_cast<unsigned>(EventSelection::CONFIGURATION) | static_cast<unsigned>(EventSelection::GREEKS) |
    static_cast<unsigned>(EventSelection::UNDERLYING) | static_cast<unsigned>(EventSelection::THEO_PRICE) |
    static_cast<unsigned>(EventSelection::CANDLE) | static_cast<unsigned>(EventSelection::NUAM_TRADE);

/** Check the native selector text before owning it or consulting the source. */
void validateLatestSymbol(std::u16string_view symbol, std::size_t limit) {
    if (symbol.empty() || symbol.size() > limit || symbol.front() == u'*' ||
        !std::ranges::all_of(symbol, [](char16_t unit) {
            return unit >= FIRST_PRINTABLE_ASCII && unit <= LAST_PRINTABLE_ASCII;
        }))
        reject(ErrorCode::INVALID_ARGUMENT, "latest-event-symbol");
}

/** Borrow this runtime's immutable native slot inventory for same-worker reads. */
struct LatestEventOwner {
    const RuntimeControl *control = nullptr;
    const std::vector<NativeEndpointOwner> *endpoints = nullptr;
};

thread_local LatestEventOwner latestEventOwner;

struct LatestEventOwnerScope {
    LatestEventOwnerScope(const RuntimeControl &control, const std::vector<NativeEndpointOwner> &endpoints) {
        latestEventOwner = {&control, &endpoints};
    }

    ~LatestEventOwnerScope() {
        latestEventOwner = {};
    }
};

/** Test one logical selector under its subscription mutex. */
bool hasLatestDemand(const SubscriptionPort &port, EventType type, std::u16string_view symbol, bool ifSubscribed) {
    if (!selectsEvent(port.eventSelection, type) || port.closeRequested.load(std::memory_order_acquire) ||
        port.retired.load(std::memory_order_acquire) || port.state == SubscriptionState::FAILED) {
        return false;
    }

    return std::ranges::any_of(port.symbols, [&](const auto &selector) {
        if (selector.eventSymbol() != symbol)
            return false;

        if (selector.kind() == SubscriptionSymbolKind::PLAIN)
            return true;

        return selector.kind() == SubscriptionSymbolKind::INDEXED &&
               (!ifSubscribed ||
                ((type == EventType::CANDLE || isOptionTimeSeriesEvent(type)) && selector.sourceId().value_or(0) <= 0));
    });
}

/** Check for exact local demand while the endpoint owns the current registration slots. */
bool hasLatestDemand(const EndpointPort &port, EventType type, std::u16string_view symbol, bool ifSubscribed) {
    if (port.closeRequested.load(std::memory_order_acquire) || port.retired.load(std::memory_order_acquire))
        return false;

    for (const auto &subscription : port.subscriptions) {
        if (!subscription)
            continue;

        std::lock_guard lock(subscription->mutex);

        if (hasLatestDemand(*subscription, type, symbol, ifSubscribed))
            return true;
    }

    return false;
}

/** Check the detached source or quiescent pause fence under the endpoint mutex. */
bool hasEligibleLatestSource(const EndpointPort &port) noexcept {
    if (port.clearedRevision != port.clearRevision || port.closeRequested.load(std::memory_order_acquire))
        return false;

    if (port.connectionIntent)
        return port.state == EndpointState::CONNECTED && port.activeDeliveryRevision == port.connectionRevision;

    return port.state == EndpointState::NOT_CONNECTED && port.pausedReplayFence != 0 &&
           port.pausedReplayFence == port.connectionRevision;
}

/** Translate exact projection refusals without failing the source for an observation. */
Diagnostic latestProjectionDiagnostic(const client::ReceiverProjectionFailure &failure) noexcept {
    if (const auto *receiver = std::get_if<client::ReceiverError>(&failure)) {
        const auto code = *receiver == client::ReceiverError::ALLOCATION_FAILURE ? ErrorCode::ALLOCATION_FAILURE
                          : *receiver == client::ReceiverError::RESOURCE_LIMIT   ? ErrorCode::RESOURCE_LIMIT
                          : *receiver == client::ReceiverError::WORK_LIMIT       ? ErrorCode::WORK_LIMIT
                                                                                 : ErrorCode::INVALID_STATE;

        return {code, "latest-event-projection", 0, static_cast<std::uint32_t>(*receiver)};
    }

    const auto mapping = std::get<events::MappingError>(failure);
    const auto code = mapping == events::MappingError::ALLOCATION_FAILURE ? ErrorCode::ALLOCATION_FAILURE
                      : mapping == events::MappingError::RESOURCE_LIMIT   ? ErrorCode::RESOURCE_LIMIT
                                                                          : ErrorCode::PROTOCOL_FAILURE;

    return {code, "latest-event-projection", 0, static_cast<std::uint32_t>(mapping)};
}

/** Project one active TICKER value. Never retain a collector record or run user code. */
std::optional<RegisteredEvent> captureLatest(NativeEndpoint &endpoint, EventType type, std::u16string_view symbol,
                                             bool ifSubscribed) {
    std::uint64_t connectionRevision;
    {
        std::lock_guard lock(endpoint.port->mutex);

        if (!hasEligibleLatestSource(*endpoint.port))
            return std::nullopt;

        connectionRevision = endpoint.port->connectionRevision;
    }

    const auto selection = static_cast<EventSelection>(1U << static_cast<unsigned>(type));
    const auto &profile = endpoint.tickerProfile ? *endpoint.tickerProfile : endpoint.profile;

    if (!(profile.boundKinds & static_cast<unsigned>(selection)))
        return std::nullopt;

    const auto &plan = receivingEventPlan(profile, selection);
    ReceivingSymbol key{std::u16string(symbol), {}, 0, {}, core::SubscriptionSelectorKind::EXACT, {}, {}, {}};
    prepareReceivingSymbols(profile, plan, std::span(&key, 1));

    auto work = profile.queueWork;
    std::array<bool, MAXIMUM_RECEIVING_BINDINGS> knownAbsent{};

    for (const auto &logical : endpoint.subscriptions) {
        if (!logical || logical->stopping || !logical->hasSubmitted)
            continue;

        const auto *subscription = endpoint.tickerProfile ? logical->lanes[0].get() : logical.get();

        if (!subscription || !subscription->observationPlan)
            continue;

        std::uint64_t revision;
        {
            std::lock_guard lock(subscription->port->mutex);

            if (!hasLatestDemand(*subscription->port, type, symbol, ifSubscribed) ||
                logical->submittedRevision != subscription->port->revision)
                continue;

            revision = subscription->port->revision;
        }

        for (const auto index : plan.indices()) {
            if ((!profile.byteCatalog && knownAbsent[index]) || !receivingSymbolMatches(profile, index, key))
                continue;

            auto observationWork = plan.projectionWork;

            if (profile.byteCatalog) {
                // Passive latest also copies field descriptors; callback projection does not pay for this scratch.
                ReceivingWorkArithmetic arithmetic;
                const auto id = profile.bindingView()[index].localId;
                const auto fields = profile.schema.records()[static_cast<std::size_t>(id)].fields.size();
                observationWork.visits = arithmetic.add(observationWork.visits, fields);
                observationWork.bytes =
                    arithmetic.add(observationWork.bytes, arithmetic.multiply(fields, sizeof(core::FieldValueView)));

                if (arithmetic.overflow)
                    reject(ErrorCode::RESOURCE_LIMIT, "latest-event-projection");
            }

            struct Observation {
                const client::detail::ReceiverPlan &plan;
                client::ReceiverProjectionWork work;
                std::optional<std::expected<client::SubscriptionProjection, client::ReceiverProjectionFailure>> result;
            } observation{*subscription->observationPlan, observationWork, {}};

            const auto visitor = [](void *context, const collectors::TickerValue &value) noexcept {
                auto &selected = *static_cast<Observation *>(context);
                selected.result.emplace(client::detail::projectTickerLatest(selected.plan, value, selected.work));
            };
            const auto id = profile.bindingView()[index].localId;
            const auto &physical = receivingPhysicalSymbol(profile, index, key);
            const core::SubscriptionKey cacheKey{profile.schema.recordContext(id), physical};
            mux::TickerLatestObservation observed;

            if (auto *local = localSourceQueue(endpoint)) {
                const auto visited =
                    local->visitTickerLatest(subscription->handle, cacheKey, work, &observation, visitor);

                if (!visited) {
                    const auto failure = visited.error().error;

                    if (failure == mux::QueueError::INVALID_STATE || failure == mux::QueueError::INVALID_CLIENT)
                        continue;

                    throw Error(
                        queueDiagnostic(failure, endpoint.tape ? "tape-latest-event" : "ondemand-latest-event"));
                }

                observed = *visited;
            } else {
                const auto visited =
                    endpoint.recovery->visitTickerLatest(subscription->handle, cacheKey, work, &observation, visitor);

                if (!visited) {
                    const auto &failure = visited.error();

                    if (failure.error == transport::RecoveryError::INVALID_STATE &&
                        (!failure.queue || failure.queue->error == mux::QueueError::INVALID_STATE ||
                         failure.queue->error == mux::QueueError::INVALID_CLIENT))
                        continue;

                    throw Error(recoveryDiagnostic(failure));
                }

                observed = *visited;
            }

            if (observed == mux::TickerLatestObservation::UNMAPPED)
                continue;

            if (observed == mux::TickerLatestObservation::ABSENT) {
                // Every mapped registration reads the same committed cache for this key.
                if (!profile.byteCatalog)
                    knownAbsent[index] = true;

                continue;
            }

            if (!observation.result)
                reject(ErrorCode::INVALID_STATE, "latest-event-observation");

            auto &result = *observation.result;

            if (!result)
                throw Error(latestProjectionDiagnostic(result.error()));

            // Producer changes may overlap the detached copy. Do not expose a copy
            // invalidated by accepted removal, close, clear or explicit reconnect.
            {
                std::lock_guard endpointLock(endpoint.port->mutex);
                std::lock_guard subscriptionLock(subscription->port->mutex);

                if (!hasEligibleLatestSource(*endpoint.port) || endpoint.port->connectionRevision != connectionRevision)
                    return std::nullopt;

                if (subscription->port->revision != revision ||
                    !hasLatestDemand(*subscription->port, type, symbol, ifSubscribed))
                    continue;
            }

            return std::visit(
                [](auto &&value) -> std::optional<RegisteredEvent> {
                    if constexpr (std::is_same_v<std::remove_cvref_t<decltype(value)>, std::monostate>)
                        return std::nullopt;
                    else
                        return RegisteredEvent{std::move(value)};
                },
                std::move(result->value));
        }
    }

    return std::nullopt;
}

/** Service one bounded request outside all user callbacks and producer locks. */
void completeLatestRead(EndpointPort &port, NativeEndpoint *endpoint,
                        const std::shared_ptr<LatestEventRead> &request) noexcept {
    bool cancelled;
    {
        std::lock_guard lock(request->mutex);
        cancelled = request->cancelled || request->completed;
    }

    Diagnostic failure;
    std::optional<RegisteredEvent> result;

    if (!cancelled && endpoint) {
        try {
            result = producerAction([&] {
                return captureLatest(*endpoint, request->type, request->symbol, request->ifSubscribed);
            });
        } catch (const Error &error) {
            failure = error.diagnostic();
        } catch (...) {
            failure = {ErrorCode::INVALID_STATE, "latest-event-observation"};
        }
    }

    {
        std::lock_guard endpointLock(port.mutex);
        std::lock_guard requestLock(request->mutex);

        if (request->completed)
            return;

        if (!request->cancelled && request->sourceRevision == port.connectionRevision &&
            hasEligibleLatestSource(port)) {
            request->result = std::move(result);
            request->failure = failure;
        }

        request->completed = true;

        if (port.latestRead == request)
            port.latestRead.reset();
    }
    request->condition.notify_one();
}

/** Advance the accepted source fence and settle already terminal conditions under both locks. */
void checkLatestRequestFence(const EndpointPort &port, LatestEventRequestState &request) noexcept {
    if (request.done || expireLatestRequest(request))
        return;

    if (port.tape)
        finishLatestRequest(request, TAPE_LATEST_REQUEST_REFUSAL);
    else if (!advanceLatestRequestEpoch(port, request))
        finishLatestRequest(request, {ErrorCode::REQUEST_CANCELLED, "latest-event-request-source-change"});
    else if (port.state == EndpointState::FAILED && port.diagnostic.code != ErrorCode::NONE)
        finishLatestRequest(request, port.diagnostic);
    else if (port.closeRequested.load(std::memory_order_acquire))
        finishLatestRequest(request, {ErrorCode::CLOSED, "latest-event-request-closed"});
}

/** Confirm a selected result against producer lifecycle and request outcome before publication. */
void publishLatestRequest(EndpointPort &port, LatestEventRequestState &request, Diagnostic failure,
                          std::optional<RegisteredEvent> value) noexcept {
    std::lock_guard endpointLock(port.mutex);
    std::lock_guard requestLock(request.mutex);
    checkLatestRequestFence(port, request);

    if (failure.code != ErrorCode::NONE || value)
        finishLatestRequest(request, failure, std::move(value));
}

/** Retain the group charge until its one temporary registration has retired. */
std::chrono::steady_clock::time_point
retireCompletedLatestRequestBatch(EndpointPort &port, const std::shared_ptr<LatestEventRequestBatch> &batch) noexcept {
    if (batch->demand && !batch->demand->retired.load(std::memory_order_acquire)) {
        publishSubscriptionCutoff(batch->demand);

        return std::chrono::steady_clock::now() + port.options.pollInterval;
    }

    batch->demand.reset();
    std::lock_guard lock(port.mutex);

    if (port.latestEventRequest == batch)
        port.latestEventRequest.reset();

    return std::chrono::steady_clock::time_point::max();
}

/** Settle or observe one child without changing a sibling's outcome. */
bool serviceLatestRequest(EndpointPort &port, NativeEndpoint *endpoint, LatestEventRequestState &request,
                          Diagnostic demandFailure) noexcept {
    {
        std::lock_guard endpointLock(port.mutex);
        std::lock_guard requestLock(request.mutex);
        checkLatestRequestFence(port, request);

        if (request.done)
            return false;
    }

    if (endpoint) {
        std::optional<RegisteredEvent> value;

        if (demandFailure.code == ErrorCode::NONE) {
            try {
                value = producerAction([&] {
                    return captureLatest(*endpoint, request.type, request.symbol, false);
                });
            } catch (const Error &error) {
                demandFailure = error.diagnostic();
            } catch (...) {
                demandFailure = {ErrorCode::INVALID_STATE, "latest-event-request-observation"};
            }
        }

        publishLatestRequest(port, request, demandFailure, std::move(value));
    }

    std::lock_guard lock(request.mutex);

    return !request.done;
}

/** Prefer an observed source loss over a subordinate desired-ticket refusal. */
Diagnostic latestBatchDemandFailure(EndpointPort &port, const LatestEventRequestBatch &batch,
                                    const transport::RecoveryStatus &source) noexcept {
    Diagnostic failure;

    if (batch.demand) {
        std::lock_guard lock(batch.demand->mutex);
        failure = batch.demand->diagnostic;
    }

    if (failure.code != ErrorCode::NONE && source.phase != transport::RecoveryPhase::ACTIVE &&
        source.first.error != transport::RecoveryError::NONE) {
        std::lock_guard lock(port.mutex);
        failure = port.diagnostic.code == ErrorCode::NONE ? recoveryDiagnostic(source.first) : port.diagnostic;
    }

    return failure;
}

/** Keep one exact shared demand set for the still-pending unique identities. */
template <class ReplaceDemand>
std::chrono::steady_clock::time_point serviceLatestRequestBatch(EndpointPort &port, NativeEndpoint *endpoint,
                                                                const std::shared_ptr<LatestEventRequestBatch> &batch,
                                                                ReplaceDemand replaceDemand) noexcept {
    auto *tcpEndpoint = endpoint && endpoint->recovery ? endpoint : nullptr;
    const auto source = tcpEndpoint ? tcpEndpoint->recovery->status() : transport::RecoveryStatus{};
    const auto demandFailure = latestBatchDemandFailure(port, *batch, source);
    batch->pending.clear();
    std::ranges::fill(batch->wanted, 0);

    for (std::size_t index = 0; index < batch->requests.size(); ++index) {
        if (serviceLatestRequest(port, tcpEndpoint, *batch->requests[index], demandFailure))
            batch->wanted[batch->exactIdentity[index]] = 1;
    }

    for (std::size_t identity = 0; identity < batch->wanted.size(); ++identity) {
        if (batch->wanted[identity])
            batch->pending.push_back(identity);
    }

    if (batch->pending.empty())
        return retireCompletedLatestRequestBatch(port, batch);

    const auto deadline = batch->requests.front()->deadline;
    bool online;
    {
        std::lock_guard lock(port.mutex);
        online = port.connectionIntent;
    }

    if (!batch->demand && (!online || source.phase != transport::RecoveryPhase::ACTIVE))
        return deadline;

    if (!tcpEndpoint || batch->pending == batch->submitted)
        return deadline;

    Diagnostic failure;
    try {
        producerAction([&] {
            replaceDemand();
        });
        batch->pending.swap(batch->submitted);

        return deadline;
    } catch (const Error &error) {
        failure = error.diagnostic();
    } catch (...) {
        failure = {ErrorCode::INVALID_STATE, "latest-event-request-demand"};
    }

    for (const auto &request : batch->requests)
        publishLatestRequest(port, *request, failure, {});

    return retireCompletedLatestRequestBatch(port, batch);
}

constexpr auto HISTORY_SNAPSHOT_READ_TIMEOUT = std::chrono::seconds{1};
constexpr auto INDEXED_SNAPSHOT_FROM = std::int64_t{0};
constexpr auto INDEXED_SNAPSHOT_TO = std::numeric_limits<std::int64_t>::max();

void validateIndexedSnapshot(const EndpointPort &port, EventType type, std::u16string_view symbol,
                             std::int32_t sourceId, HistorySnapshotOptions options) {
    const bool order = isOrderSourceEvent(type);
    const bool singleSource = isTimeSeriesEventType(type) || type == EventType::MARKET_MAKER ||
                              type == EventType::SERIES || type == EventType::OPTION_SALE;

    if ((port.options.contract != DeliveryContract::HISTORY && port.options.contract != DeliveryContract::MIXED) ||
        (!order && !singleSource) || sourceId < 0 || (!order && sourceId != 0))
        reject(ErrorCode::UNSUPPORTED_PROFILE, "indexed-snapshot-type-source");

    if (!options.maximumResults || symbol.empty() || symbol.size() > port.limits.maximumSymbolUnits ||
        symbol.front() == u'*' || !std::ranges::all_of(symbol, [](char16_t unit) {
            return unit >= FIRST_PRINTABLE_ASCII && unit <= LAST_PRINTABLE_ASCII;
        }))
        reject(ErrorCode::INVALID_ARGUMENT, "indexed-snapshot-options");
}

/** A passive read sees application demand only. The native mapping is checked independently. */
bool hasIndexedSnapshotDemand(const SubscriptionPort &port, EventType type, std::u16string_view symbol,
                              std::int32_t sourceId, bool passive, bool timeSeries = false) {
    if ((passive && port.snapshotDemand) || !selectsEvent(port.eventSelection, type) ||
        port.closeRequested.load(std::memory_order_acquire) || port.retired.load(std::memory_order_acquire) ||
        port.state == SubscriptionState::FAILED)
        return false;

    return std::ranges::any_of(port.symbols, [&](const SubscriptionSelector &selector) {
        if (selector.eventSymbol() != symbol)
            return false;

        switch (selector.kind()) {
        case SubscriptionSymbolKind::PLAIN:
            return true;
        case SubscriptionSymbolKind::INDEXED:
            return selector.sourceId() == sourceId || selector.sourceId().value_or(0) < 0;
        case SubscriptionSymbolKind::TIME_SERIES:
            return sourceId == 0 &&
                   (timeSeries || selector.qdTime().value_or(INDEXED_SNAPSHOT_TO) <= INDEXED_SNAPSHOT_FROM);
        case SubscriptionSymbolKind::ALL:
            return false;
        }

        return false;
    });
}

bool hasIndexedSnapshotDemand(const EndpointPort &port, EventType type, std::u16string_view symbol,
                              std::int32_t sourceId, bool timeSeries = false) {
    return std::ranges::any_of(port.subscriptions, [&](const auto &registration) {
        if (!registration)
            return false;

        std::lock_guard lock(registration->mutex);

        return hasIndexedSnapshotDemand(*registration, type, symbol, sourceId, true, timeSeries);
    });
}

struct CapturedHistorySnapshot {
    HistorySnapshot<RegisteredEvent> result;
    std::shared_ptr<SubscriptionPort> registration;
    std::uint64_t revision = 0;
};

/** Resolve one exact native binding and copy a single source cut on the runtime owner. */
CapturedHistorySnapshot captureIndexedSnapshot(NativeEndpoint &endpoint, const HistorySnapshotOperation &operation,
                                               std::uint64_t sourceEpoch) {
    const auto selection = static_cast<EventSelection>(1U << static_cast<unsigned>(operation.type));

    if (!(endpoint.profile.boundKinds & static_cast<unsigned>(selection)))
        reject(ErrorCode::UNSUPPORTED_PROFILE, "indexed-snapshot-event-route");

    const auto &plan = receivingEventPlan(endpoint.profile, selection);
    ReceivingSymbol key;
    key.logical = operation.symbol;
    key.sourceId = operation.sourceId;
    prepareReceivingSymbols(endpoint.profile, plan, std::span(&key, 1));
    std::optional<std::size_t> binding;

    for (const auto index : plan.indices()) {
        if (endpoint.profile.bindingView()[index].projection != events::EventProjection::NATIVE ||
            !receivingSymbolMatches(endpoint.profile, index, key))
            continue;

        if (binding)
            reject(ErrorCode::UNSUPPORTED_PROFILE, "indexed-snapshot-ambiguous-route");

        binding = index;
    }

    if (!binding)
        reject(ErrorCode::UNSUPPORTED_PROFILE, "indexed-snapshot-event-route");

    const auto context = endpoint.profile.schema.recordContext(endpoint.profile.bindingView()[*binding].localId);
    const collectors::HistoryRetainedQuery query{
        {context, receivingPhysicalSymbol(endpoint.profile, *binding, key)},
        operation.timeSeriesRange ? operation.timeSeriesRange->fromIndex : INDEXED_SNAPSHOT_FROM,
        operation.timeSeriesRange ? operation.timeSeriesRange->toIndex : INDEXED_SNAPSHOT_TO,
        operation.timeSeriesRange ? endpoint.port->options.history.maximumPoints : operation.options.maximumResults};
    auto work = endpoint.profile.historyObservationWork;

    for (const auto &logical : endpoint.subscriptions) {
        if (!logical || logical->stopping || !logical->hasSubmitted)
            continue;

        const auto *registration = endpoint.tickerProfile ? logical->lanes[2].get() : logical.get();

        if (!registration || !registration->observationPlan ||
            (registration->port->snapshotDemand && registration->port != operation.demand))
            continue;

        std::uint64_t revision;
        {
            std::lock_guard lock(registration->port->mutex);

            if (!hasIndexedSnapshotDemand(*registration->port, operation.type, operation.symbol, operation.sourceId,
                                          operation.passive, operation.timeSeriesRange.has_value()) ||
                logical->submittedRevision != registration->port->revision)
                continue;

            revision = registration->port->revision;
        }

        auto retained = endpoint.recovery->retainedHistoryRange(registration->handle, query, work);

        if (!retained) {
            const auto &failure = retained.error();

            if (failure.error == transport::RecoveryError::INVALID_STATE ||
                (failure.queue && (failure.queue->error == mux::QueueError::INVALID_CLIENT ||
                                   failure.queue->error == mux::QueueError::INVALID_CONTEXT)))
                continue;

            throw Error(recoveryDiagnostic(failure));
        }

        if (retained->state == collectors::HistoryRetainedState::INCOMPLETE)
            continue;

        CapturedHistorySnapshot captured;
        captured.registration = registration->port;
        captured.revision = revision;
        captured.result.state = retained->state == collectors::HistoryRetainedState::COMPLETE
                                    ? HistorySnapshotState::COMPLETE
                                    : HistorySnapshotState::TRUNCATED;
        captured.result.sourceEpoch = sourceEpoch;
        auto projectionWork = plan.projectionWork;
        std::size_t selected = 0;

        for (const auto &row : retained->rows) {
            if (!operation.timeSeriesRange || operation.timeSeriesRange->contains(row.rawTime))
                ++selected;
        }

        if (selected > operation.options.maximumResults)
            reject(ErrorCode::RESOURCE_LIMIT, "time-series-result-limit");

        captured.result.events.reserve(selected);
        std::size_t projected = 0;

        for (const auto &row : retained->rows) {
            if (operation.timeSeriesRange && !operation.timeSeriesRange->contains(row.rawTime))
                continue;

            // Byte plans fund one indivisible row; legacy time-series plans retain their callback-sized seed.
            if (endpoint.profile.byteCatalog ||
                (operation.timeSeriesRange && projected++ % CallbackSlotPool::PHYSICAL_RECORDS == 0))
                projectionWork = plan.projectionWork;

            auto value = client::detail::projectHistoryRetained(*registration->observationPlan, row, projectionWork);

            if (!value) {
                auto diagnostic = latestProjectionDiagnostic(value.error());
                diagnostic.stage = "history-snapshot-projection";
                throw Error(diagnostic);
            }

            std::visit(
                [&](auto &&event) {
                    using Event = std::remove_cvref_t<decltype(event)>;

                    if constexpr (IndexedModelEvent<Event>) {
                        if (indexedModelSource(event) == operation.sourceId) {
                            indexedModelFlags(event) = 0;
                            captured.result.events.emplace_back(std::move(event));

                            return;
                        }
                    }

                    reject(ErrorCode::PROTOCOL_FAILURE, "indexed-snapshot-projection-source");
                },
                std::move(value->value));
        }

        const auto signedIndex = [](const RegisteredEvent &event) {
            return std::visit(
                [](const auto &value) -> std::int64_t {
                    if constexpr (IndexedModelEvent<std::remove_cvref_t<decltype(value)>>)
                        return value.getIndex();

                    return 0;
                },
                event);
        };

        if (operation.timeSeriesRange) {
            const auto count = captured.result.events.size();

            if (count && count > std::numeric_limits<std::size_t>::max() / count)
                reject(ErrorCode::WORK_LIMIT, "time-series-sort-budget");

            TimeSeriesQueryWork sortWork{count, count * count};
            auto ordered = selectTimeSeriesSnapshot(
                std::move(captured.result.events), *operation.timeSeriesRange, operation.options.maximumResults,
                sortWork, signedIndex,
                [&](const RegisteredEvent &event) {
                    return events::getTimeFromTimeSequence(signedIndex(event));
                },
                [](RegisteredEvent &) {
                });

            if (!ordered)
                reject(ErrorCode::WORK_LIMIT, "time-series-sort-budget");

            captured.result.events = std::move(*ordered);
        } else {
            std::ranges::sort(captured.result.events, {}, signedIndex);
        }

        return captured;
    }

    return {};
}

/** Hold admission through the temporary logical and native retirement barrier. */
std::chrono::steady_clock::time_point
retireHistorySnapshot(EndpointPort &port, const std::shared_ptr<HistorySnapshotOperation> &operation) {
    if (operation->demand && !operation->demand->retired.load(std::memory_order_acquire)) {
        publishSubscriptionCutoff(operation->demand);

        return std::chrono::steady_clock::now() + port.options.pollInterval;
    }

    operation->demand.reset();
    std::lock_guard lock(port.mutex);

    if (operation->passive) {
        if (port.historySnapshotRead == operation)
            port.historySnapshotRead.reset();
    } else {
        const auto slot = std::ranges::find(port.historySnapshotRequests, operation);

        if (slot != port.historySnapshotRequests.end())
            slot->reset();
    }

    return std::chrono::steady_clock::time_point::max();
}

/** Service one request without invoking any subscription's live delivery handler. */
template <class OpenDemand>
std::chrono::steady_clock::time_point serviceHistorySnapshot(EndpointPort &port, NativeEndpoint *endpoint,
                                                             const std::shared_ptr<HistorySnapshotOperation> &operation,
                                                             OpenDemand openDemand) noexcept {
    std::optional<std::uint64_t> sourceEpoch;
    bool sourceGap = false;

    if (endpoint && endpoint->recovery) {
        const auto status = endpoint->recovery->status();
        using transport::RecoveryPhase;
        sourceGap = status.sourceResetPending || status.phase == RecoveryPhase::RETIRING ||
                    status.phase == RecoveryPhase::RESETTING || status.phase == RecoveryPhase::BACKOFF;

        if (!sourceGap && status.phase == RecoveryPhase::ACTIVE) {
            const auto connection = endpoint->recovery->statistics();

            if (connection.activeConnections)
                sourceEpoch = connection.sourceEpoch;
        }
    }

    bool done;
    {
        std::lock_guard endpointLock(port.mutex);
        std::lock_guard operationLock(operation->mutex);
        checkHistorySnapshotFence(port, *operation);

        if (!operation->done && operation->sourceEpoch && sourceGap)
            finishHistorySnapshot(*operation, {ErrorCode::REQUEST_CANCELLED, "history-snapshot-source-gap"});

        if (!operation->done && sourceEpoch && port.connectionIntent &&
            port.activeDeliveryRevision == port.connectionRevision && port.clearRevision == port.clearedRevision) {
            if (operation->sourceEpoch && *operation->sourceEpoch != *sourceEpoch)
                finishHistorySnapshot(*operation, {ErrorCode::REQUEST_CANCELLED, "history-snapshot-epoch-change"});
            else
                operation->sourceEpoch = sourceEpoch;
        } else {
            sourceEpoch.reset();
        }

        done = operation->done;
    }

    if (done)
        return retireHistorySnapshot(port, operation);

    CapturedHistorySnapshot captured;
    Diagnostic failure;

    try {
        producerAction([&] {
            if (operation->demand) {
                std::lock_guard lock(operation->demand->mutex);
                failure = operation->demand->diagnostic;
            }

            if (!sourceEpoch || failure.code != ErrorCode::NONE)
                return;

            captured = captureIndexedSnapshot(*endpoint, *operation, *sourceEpoch);

            if (!operation->passive && !captured.registration && !operation->demand)
                openDemand();
        });
    } catch (const Error &error) {
        failure = error.diagnostic();
    } catch (const std::bad_alloc &) {
        failure = {ErrorCode::ALLOCATION_FAILURE, "history-snapshot-copy"};
    } catch (...) {
        failure = {ErrorCode::INVALID_STATE, "history-snapshot-observation"};
    }

    {
        std::lock_guard endpointLock(port.mutex);
        std::unique_lock<std::mutex> witness;

        if (captured.registration) {
            witness = std::unique_lock(captured.registration->mutex);

            if (captured.registration->revision != captured.revision ||
                !hasIndexedSnapshotDemand(*captured.registration, operation->type, operation->symbol,
                                          operation->sourceId, operation->passive,
                                          operation->timeSeriesRange.has_value())) {
                witness.unlock();
                captured.result = {};
            }
        }

        if (operation->passive && !witness.owns_lock() &&
            !hasIndexedSnapshotDemand(port, operation->type, operation->symbol, operation->sourceId,
                                      operation->timeSeriesRange.has_value()))
            captured.result = {HistorySnapshotState::NOT_SUBSCRIBED, std::nullopt, {}};

        std::lock_guard operationLock(operation->mutex);
        checkHistorySnapshotFence(port, *operation);

        if (failure.code != ErrorCode::NONE || operation->passive ||
            captured.result.state != HistorySnapshotState::INCOMPLETE)
            finishHistorySnapshot(*operation, failure, std::move(captured.result));

        done = operation->done;
    }

    return done ? retireHistorySnapshot(port, operation) : operation->deadline;
}

/** Create one ordinary default event with independent symbol storage. */
template <class Event> RegisteredEvent defaultLatest(std::u16string_view symbol) {
    Event event{};

    if constexpr (std::is_same_v<Event, events::Candle>)
        event.eventSymbol = events::CandleSymbol::valueOf(symbol);
    else
        event.symbol = symbol;

    return RegisteredEvent{std::move(event)};
}

/** Create the default for an eligible LastingEvent, or reject another registered type. */
RegisteredEvent defaultLatest(EventType type, std::u16string_view symbol) {
    switch (type) {
    case EventType::QUOTE:
        return defaultLatest<events::Quote>(symbol);
    case EventType::PROFILE:
        return defaultLatest<events::Profile>(symbol);
    case EventType::TRADE:
        return defaultLatest<events::Trade>(symbol);
    case EventType::TRADE_ETH:
        return defaultLatest<events::TradeETH>(symbol);
    case EventType::SUMMARY:
        return defaultLatest<events::Summary>(symbol);
    case EventType::TEXT_CONFIGURATION:
        return defaultLatest<events::TextConfiguration>(symbol);
    case EventType::CONFIGURATION:
        return defaultLatest<events::Configuration>(symbol);
    case EventType::GREEKS:
        return defaultLatest<events::Greeks>(symbol);
    case EventType::UNDERLYING:
        return defaultLatest<events::Underlying>(symbol);
    case EventType::THEO_PRICE:
        return defaultLatest<events::TheoPrice>(symbol);
    case EventType::CANDLE:
        return defaultLatest<events::Candle>(symbol);
    case EventType::NUAM_TRADE:
        return defaultLatest<events::NuamTrade>(symbol);
    default:
        reject(ErrorCode::UNSUPPORTED_PROFILE, "latest-event-type");
    }
}

/** Create all low-level owners on the actual execution thread, then request explicit start.
 * @param bootstrap Main-owned lifetime, borrowed through all worker-native retirement.
 * @param port Detached route and immutable public settings.
 * @return Complete native endpoint or detached Error; no native object escapes the worker.
 */
NativeEndpointOwner activate(const transport::detail::BootstrapLease &bootstrap,
                             const std::shared_ptr<EndpointPort> &port) {
    const auto mixed = port->options.contract == DeliveryContract::MIXED;
    auto native = [&] {
        if (port->receivingBytes) {
            const auto &bytes = port->receivingBytes;
            std::shared_ptr<const ReceivingByteNetwork> network;
            const bool local = port->tape.has_value() || port->onDemand.has_value();

            if (!local) {
                auto prepared =
                    prepareReceivingByteNetwork(bytes->profile, port->limits, port->options, port->host, port->port);

                if (!prepared) {
                    const auto domain = prepared.error().domain == ReceivingSettingsDomain::OUTPUT
                                            ? ReceivingResourceDomain::OUTPUT
                                            : ReceivingResourceDomain::INPUT;
                    const auto cause = prepared.error().cause;

                    if (cause == protocol::detail::SourceLayoutError::OVERSIZED ||
                        cause == protocol::detail::SourceLayoutError::OCCUPIED)
                        throw Error(
                            {ErrorCode::RESOURCE_LIMIT, "receiving-byte-network", 0, 0,
                             ReceivingResourceRefusal{domain, cause == protocol::detail::SourceLayoutError::OCCUPIED
                                                                  ? ReceivingResourceCause::OCCUPIED
                                                                  : ReceivingResourceCause::OVERSIZED}});

                    reject(cause == protocol::detail::SourceLayoutError::ALLOCATION_FAILURE
                               ? ErrorCode::ALLOCATION_FAILURE
                               : ErrorCode::UNSUPPORTED_PROFILE,
                           "receiving-byte-network");
                }

                network = std::move(*prepared);
            }

            const auto lane = [&](DeliveryContract family) {
                if (network)
                    return prepareByteReceivingLane(bytes, ReceivingSettings(network->endpoint), family, port->options,
                                                    network);

                auto settings = prepareReceivingByteLocalSettings(*bytes->profile, port->limits, port->options);

                if (!settings)
                    refuseByteCatalog(settings.error(), "receiving-byte-local-settings");

                return prepareByteReceivingLane(bytes, ReceivingSettings(std::move(*settings)), family, port->options);
            };
            auto owner = makeNativeEndpoint(port, lane(mixed ? DeliveryContract::HISTORY : port->options.contract));

            if (mixed) {
                owner->tickerProfile.emplace(lane(DeliveryContract::TICKER));
                owner->streamProfile.emplace(lane(DeliveryContract::STREAM));
            }

            return owner;
        }

        if (!mixed) {
            auto profile = prepareReceivingProfile(port->limits, port->options, port->host, port->port,
                                                   port->tape.has_value() || port->onDemand.has_value());

            return makeNativeEndpoint(port, std::move(profile));
        }

        const auto registries = defaultCombinedReceivingRegistries();

        if (!registries)
            reject(ErrorCode::UNSUPPORTED_PROFILE, "endpoint-mixed-catalog");

        auto profiles =
            prepareCombinedReceivingProfiles(port->limits, port->options, port->host, port->port, *registries);
        auto owner = makeNativeEndpoint(port, std::move(profiles.history));
        owner->tickerProfile.emplace(std::move(profiles.ticker));
        owner->streamProfile.emplace(std::move(profiles.stream));

        return owner;
    }();
    native->publicEpochBase = port->resumedLiveEpochBase;
    auto queueWork = native->profile.queueWork;
    auto queue = createReceivingQueue(native->profile, queueWork);

    if (!queue) {
        throw Error(queueDiagnostic(queue.error().error, "endpoint-queue"));
    }

    if (port->tape) {
        auto work = native->profile.turnWork.session;

        if (const auto &bytes = port->receivingBytes) {
            const auto origin = receivingSchemaOrigin(native->profile.byteCatalog->source);
            auto copied = core::detail::copyFundedSchema(
                origin.schema, native->profile.endpoint.settings().budgets.session.context.schema,
                bytes->profile->inputBudget().state(), bytes->profile->permanentInputBytes());

            if (!copied)
                reject(ErrorCode::RESOURCE_LIMIT, "receiving-byte-tape-schema");

            TapeSourceInput input{bytes->profile->inputBudget(), *copied, bytes->profile->permanentInputBytes()};
            native->tape.emplace(*port->tape, native->profile, std::move(*queue), work, bytes->policy.decodedFrameBytes,
                                 &input);
        } else {
            native->tape.emplace(*port->tape, native->profile, std::move(*queue), work);
        }

        std::lock_guard lock(port->mutex);
        native->appliedRevision = port->connectionRevision;
        port->activeDeliveryRevision = native->appliedRevision;
        port->clearedRevision = port->clearRevision;

        return native;
    }

    if (port->onDemand) {
        auto work = native->profile.turnWork.session;
        native->onDemand.emplace(*port->onDemand, native->profile, port->options, bootstrap, std::move(*queue), work);
        std::lock_guard lock(port->mutex);
        native->appliedRevision = port->connectionRevision;

        return native;
    }

    transport::RecoveryQueues queues;

    if (native->profile.family == core::SubscriptionFamily::TICKER) {
        queues.ticker.emplace(std::move(*queue));
    } else if (native->profile.family == core::SubscriptionFamily::HISTORY) {
        queues.history.emplace(std::move(*queue));
    } else {
        queues.stream.emplace(std::move(*queue));
    }

    if (mixed) {
        auto openQueue = [](const ReceivingProfile &profile) {
            auto work = profile.queueWork;
            auto value = createReceivingQueue(profile, work);

            if (!value)
                throw Error(queueDiagnostic(value.error().error, "endpoint-queue"));

            return std::move(*value);
        };
        queues.ticker.emplace(openQueue(*native->tickerProfile));
        queues.stream.emplace(openQueue(*native->streamProfile));
    }

    if (native->profile.byteNetwork) {
        std::array<mux::QueueWork, 3> lanes{};

        if (mixed) {
            lanes = {native->tickerProfile->queueWork, native->streamProfile->queueWork, native->profile.queueWork};
        } else {
            const auto family = port->options.contract;
            const auto index = family == DeliveryContract::TICKER ? 0 : family == DeliveryContract::STREAM ? 1 : 2;
            lanes[index] = native->profile.queueWork;
        }

        const auto seeded =
            transport::detail::sourceRecoveryWork(receivingSourceRecoveryProfile(native->profile.byteNetwork), lanes);
        native->profile.preparationWork = seeded.preparation;
        native->profile.turnWork = seeded.turn;
    }

    auto work = native->profile.preparationWork;
#if defined(ORG_TTLDTOR_QDCXX_FEED_HAS_TLS)

    if (const auto &tls = port->options.tls) {
        const auto requirements = transport::tlsRequirements(tls->limits, tls->host);

        if (!requirements)
            reject(ErrorCode::UNSUPPORTED_PROFILE, requirements.error().stage);

        native->tlsTurn = {requirements->shape, requirements->factoryAdmission};

        for (const auto *candidate : {&requirements->initialStart, &requirements->entry, &requirements->close}) {
            for (std::size_t index = 0; index < candidate->units.size(); ++index)
                native->tlsTurn.remaining.units[index] =
                    std::max(native->tlsTurn.remaining.units[index], candidate->units[index]);
        }

        const transport::TlsOptions options{tls->limits,           tls->host,           {},
                                            tls->sdkInstanceBytes, tls->sdkSharedBytes, tls->residentBytes};
        const auto credentialGate =
            tls->credentials
                ? transport::detail::TlsCredentialGate{port.get(), &admitCredentialAction, &native->appliedRevision}
                : transport::detail::TlsCredentialGate{};
        auto recovery =
            native->profile.byteNetwork
                ? transport::detail::TlsRecoveryFactory::createForSource(
                      bootstrap, receivingSourceRecoveryProfile(native->profile.byteNetwork), std::move(queues),
                      native->profile.recoveryOptions, options, work, nullptr, credentialGate)
                : transport::detail::TlsRecoveryFactory::create(
                      bootstrap, *native->profile.endpoint.network(), std::move(native->profile.blueprint),
                      std::move(queues), native->profile.recoveryOptions, options, work, credentialGate);

        if (!recovery)
            throw Error(recoveryDiagnostic(recovery.error()));

        native->tls.emplace(std::move(*recovery));
        native->recovery = &transport::detail::TlsRecoveryFactory::core(*native->tls);
    } else
#endif
    {
        auto recovery = native->profile.byteNetwork
                            ? transport::detail::TcpRecoveryFactory::createForSource(
                                  bootstrap, receivingSourceRecoveryProfile(native->profile.byteNetwork),
                                  std::move(queues), native->profile.recoveryOptions, work)
                            : transport::detail::TcpRecoveryFactory::create(
                                  bootstrap, *native->profile.endpoint.network(), std::move(native->profile.blueprint),
                                  std::move(queues), native->profile.recoveryOptions, work);

        if (!recovery)
            throw Error(recoveryDiagnostic(recovery.error()));

        native->tcp.emplace(std::move(*recovery));
        native->recovery = &transport::detail::TcpRecoveryFactory::core(*native->tcp);
    }

    native->recovery->setCallbackRetirementFence(&port->callbackFence);
    const auto started = native->recovery->start();

    if (!started) {
        throw Error(recoveryDiagnostic(started.error()));
    }

    return native;
}

/** Sum the two native controls and actual arrays of every selected binding before opening this lane. */
std::size_t typedLaneBytes(const ReceivingProfile &profile, EventSelection selection) {
    const auto &plan = receivingEventPlan(profile, selection);
    auto bytes = typedReceiverBytes(selection, false, false);

    if (profile.byteCatalog)
        bytes = core::detail::recordByteSum(bytes, sizeof(NativeSubscription));

    for (std::size_t i = 0; i < plan.bindingCount; ++i) {
        const auto &binding = profile.bindingView()[plan.bindingIndex(i)];
        bytes = core::detail::recordByteSum(bytes, client::detail::registrationRouteBytes(profile.schema, binding));
    }

    return bytes;
}

/** Register one actual independent existing receiver on the adopted family queue.
 * @param endpoint Sole worker-owned native endpoint.
 * @param port Detached logical producer state.
 * @return Actual registration, empty during a continuing source reset, or detached Error for permanent refusal.
 */
std::array<mux::detail::NativeOpenSlice, 3>
prepareNativeReceiverOpens(NativeEndpoint &endpoint, NativeSubscription &subscription,
                           const std::array<const ReceivingProfile *, 3> &profiles) {
    std::array<mux::detail::NativeQueueOpen, 3> opens{};
    std::array<std::size_t, 3> positions{};
    std::size_t count = 0;

    for (std::size_t family = 0; family < profiles.size(); ++family) {
        const auto *profile = profiles[family];

        if (!profile)
            continue;

        auto *queue = localSourceQueue(endpoint);

        if (!queue)
            queue = endpoint.recovery->receiverQueue(profile->family);

        if (!queue)
            throw Error({ErrorCode::INVALID_STATE, "receiving-byte-registration-queue"});

        const auto &lane = *endpoint.port->receivingBytes->lanes[family];
        opens[count] = {queue, lane.queue, profile->clientLimits};
        positions[count++] = family;
    }

    if (!count)
        return {};

    if (!subscription.queueBytes) {
        const auto &limits = endpoint.port->receivingBytes->policy.consumer;
        auto logical = mux::detail::NativeConsumerBytes::create(opens[0].lane, limits.metadataBytes, limits.recordBytes,
                                                                limits.batchBytes);

        if (!logical)
            refuseRegistrationBytes(ReceivingResourceDomain::CONSUMER_QUEUE, logical.error());

        subscription.queueBytes = std::move(*logical);
    }

    auto prepared =
        mux::detail::QueueReplaceAccess::prepareOpen(std::span(opens).first(count), subscription.queueBytes);

    if (!prepared) {
        if (prepared.error().error == mux::QueueError::BUSY ||
            prepared.error().error == mux::QueueError::RESOURCE_LIMIT)
            refuseRegistrationBytes(ReceivingResourceDomain::CONSUMER_QUEUE,
                                    prepared.error().error == mux::QueueError::BUSY
                                        ? core::detail::RecordBlockError::WOULD_BLOCK
                                        : core::detail::RecordBlockError::CAPACITY_EXCEEDED);

        throw Error(queueDiagnostic(prepared.error().error, "receiving-byte-registration-open"));
    }

    std::array<mux::detail::NativeOpenSlice, 3> result;

    for (std::size_t index = 0; index < count; ++index)
        result[positions[index]] = std::move((*prepared)[index]);

    return result;
}

NativeSubscriptionOwner registerSubscription(NativeEndpoint &endpoint, const std::shared_ptr<SubscriptionPort> &port,
                                             const ReceivingProfile &profile, EventSelection selection,
                                             client::detail::ReceiverFixedReservation *fixed = nullptr,
                                             std::size_t fixedBytes = 0,
                                             mux::detail::NativeOpenSlice *nativeSlice = nullptr) {
    const auto &plan = receivingEventPlan(profile, selection);

    if (plan.bindingCount == 0) {
        throw Error({ErrorCode::UNSUPPORTED_PROFILE, "subscription-unregistered-event"});
    }

    const auto &grants = port->receivingGrants;
    std::optional<client::detail::ReceiverFixedReservation> single;

    if (grants.callback && !fixed) {
        try {
            fixedBytes = typedLaneBytes(profile, selection);
            single.emplace(grants.callback, fixedBytes);
            fixed = &*single;
        } catch (core::detail::RecordBlockError error) {
            refuseRegistrationBytes(ReceivingResourceDomain::CALLBACK_DELIVERY, error);
        }
    }

    auto result = makeNativeSubscription(endpoint, port, fixed);
    result->port = port;
    result->selection = selection;
    client::detail::ReceiverGrantOpen admission{grants, {}, fixed};
    std::array<mux::detail::NativeOpenSlice, 3> singleOpen;

    if (profile.byteCatalog && !nativeSlice) {
        const auto family = profile.byteCatalog->family;
        const auto index = family == DeliveryContract::TICKER ? 0 : family == DeliveryContract::STREAM ? 1 : 2;
        std::array<const ReceivingProfile *, 3> profiles{};
        profiles[index] = &profile;
        singleOpen = prepareNativeReceiverOpens(endpoint, *result, profiles);
        nativeSlice = &singleOpen[index];
    }

    admission.nativeSlice = nativeSlice;
    result->consumer = makeTypedRegistrationConsumer(port, plan.projectionWork, profile.family, fixed,
                                                     admission.preparation, fixedBytes, profile.queueWork);
    auto receiverWork = plan.work;
    auto queueWork = profile.queueWork;
    std::array<client::PreparedSubscriptionBinding, MAXIMUM_RECEIVING_BINDINGS> selectedBindings{};
    std::optional<SelectedReceivingBindings> dynamicBindings;
    std::span<const client::PreparedSubscriptionBinding> bindings;

    if (profile.byteCatalog) {
        auto selected = selectReceivingBytePlan(profile.byteCatalog, selection);

        if (!selected)
            refuseByteCatalog(selected.error(), "receiving-byte-binding-plan");

        const auto permanent = receivingFixedInputBytes(endpoint);
        const auto outside = permanent - profile.byteCatalog->ownBytes - profile.byteCatalog->source->ownerBytes;
        auto copied = selectReceivingByteBindings(*selected, outside);

        if (!copied)
            refuseByteCatalog(copied.error(), "receiving-byte-binding-selection");

        dynamicBindings.emplace(std::move(*copied));
        bindings = dynamicBindings->bindings();
    } else {
        if (!copyReceivingBindings(profile, plan, selectedBindings, receiverWork))
            throw Error({ErrorCode::RESOURCE_LIMIT, "subscription-binding-copy"});

        bindings = std::span(selectedBindings).first(plan.bindingCount);
    }

    auto handle = [&]() -> std::expected<mux::MuxHandle, transport::RecoveryReceiverFailure> {
        auto *local = localSourceQueue(endpoint);

        if (!local) {
            return endpoint.recovery->openSubscriptionReceiver(
                profile.family, bindings, result->consumer, plan.limits, profile.clientLimits, receiverWork, queueWork,
                &result->observationPlan, grants.callback ? &admission : nullptr);
        }

        auto opened = client::detail::openObservedSubscriptionReceiver(
            *local, profile.schema, profile.family, profile.recoveryOptions.selectors, bindings, result->consumer,
            plan.limits, profile.clientLimits, receiverWork, queueWork, &result->observationPlan, admission.preparation,
            grants.callback ? &admission : nullptr);

        if (!opened) {
            return std::unexpected(transport::RecoveryReceiverFailure(std::move(opened.error())));
        }

        return std::move(*opened);
    }();

    if (!handle) {
        if (admission.failure)
            refuseRegistrationBytes(ReceivingResourceDomain::CALLBACK_DELIVERY, *admission.failure);

        if (const auto *failure = std::get_if<transport::RecoveryDiagnostic>(&handle.error())) {
            throw Error(recoveryDiagnostic(*failure));
        }

        const auto &failure = std::get<client::ReceiverFailure>(handle.error());

        if (const auto *queue = std::get_if<mux::QueueFailure>(&failure.cause)) {
            if (queue->error == mux::QueueError::BUSY ||
                (queue->error == mux::QueueError::CLOSING && endpoint.recovery &&
                 endpoint.recovery->status().phase == transport::RecoveryPhase::RESETTING)) {
                // A real reset temporarily fences registration; retry once on a later bounded owner turn.
                return {};
            }

            throw Error(queueDiagnostic(queue->error, "subscription-registration"));
        }

        if (const auto *mapping = std::get_if<events::MappingError>(&failure.cause)) {
            throw Error(
                {ErrorCode::UNSUPPORTED_PROFILE, "subscription-mapping", 0, static_cast<std::uint32_t>(*mapping)});
        }

        const auto receiver = std::get<client::ReceiverError>(failure.cause);
        const auto code = receiver == client::ReceiverError::WORK_LIMIT           ? ErrorCode::WORK_LIMIT
                          : receiver == client::ReceiverError::ALLOCATION_FAILURE ? ErrorCode::ALLOCATION_FAILURE
                                                                                  : ErrorCode::RESOURCE_LIMIT;
        throw Error({code, "subscription-plan", 0, static_cast<std::uint32_t>(receiver)});
    }

    result->handle = std::move(*handle);

    if (!endpoint.tickerProfile) {
        port->statistics->update([&](auto &s) {
            if (endpoint.tape || (endpoint.onDemand && endpoint.onDemand->epochPublished))
                s.sourceEpoch = endpoint.appliedRevision;

            const auto capacity = profile.clientLimits.dataItems +
                                  (profile.family == core::SubscriptionFamily::TICKER ? profile.tickerLimits.cacheKeys
                                   : profile.family == core::SubscriptionFamily::HISTORY
                                       ? profile.historyLimits.points + profile.historyLimits.pendingItems
                                       : 0);
            s.queueCapacityEvents = capacity;
        });
        observeState(port, SubscriptionState::ACTIVE);
    }

    return result;
}

/** Continue a single logical registration without reopening already owned native slots. */
void registerMixedSubscription(NativeEndpoint &endpoint, const std::shared_ptr<SubscriptionPort> &port,
                               NativeSubscriptionOwner &result) {
    const auto split = splitMixedEventSelection(port->eventSelection, port->timeSeries || port->snapshotDemand);
    const std::array selections{split.ticker, split.stream, split.history};
    const std::array profiles{&*endpoint.tickerProfile, &*endpoint.streamProfile, &endpoint.profile};
    std::optional<client::detail::ReceiverFixedReservation> fixed;

    if (result && std::ranges::any_of(result->lanes, [](const auto &lane) {
            return lane && lane->handle.state() == mux::QueueClientState::TERMINAL;
        }))
        return; // The ordinary terminal path below observes its cause before any logical activation.

    std::size_t fixedBytes = 0;

    if (port->receivingGrants.callback) {
        try {
            fixedBytes = client::detail::reserveMissingReceiverLanes(
                fixed, port->receivingGrants.callback, selections,
                [&](std::size_t family) {
                    return result && result->lanes[family];
                },
                [&](std::size_t family) {
                    return typedLaneBytes(*profiles[family], selections[family]);
                },
                endpoint.port->receivingBytes ? sizeof(NativeSubscription) : 0,
                endpoint.port->receivingBytes && !result ? sizeof(NativeSubscription) : 0);
        } catch (core::detail::RecordBlockError error) {
            refuseRegistrationBytes(ReceivingResourceDomain::CALLBACK_DELIVERY, error);
        }
    }

    if (!result) {
        result = makeNativeSubscription(endpoint, port, fixed ? &*fixed : nullptr);
        result->port = port;
        result->openingMixed = true;
    }

    std::array<mux::detail::NativeOpenSlice, 3> byteOpens;

    if (endpoint.port->receivingBytes) {
        std::array<const ReceivingProfile *, 3> missing{};

        for (std::size_t family = 0; family < missing.size(); ++family)
            if (static_cast<bool>(selections[family]) && !result->lanes[family])
                missing[family] = profiles[family];

        byteOpens = prepareNativeReceiverOpens(endpoint, *result, missing);
    }

    const auto ready = client::detail::continueReceiverLaneOpens(selections, result->lanes, [&](std::size_t family) {
        return registerSubscription(endpoint, port, *profiles[family], selections[family], fixed ? &*fixed : nullptr,
                                    fixedBytes, endpoint.port->receivingBytes ? &byteOpens[family] : nullptr);
    });

    if (!ready)
        return;

    std::size_t capacity = 0;

    for (std::size_t family = 0; family < selections.size(); ++family) {
        if (static_cast<bool>(selections[family]))
            capacity += profiles[family]->clientLimits.dataItems;
    }

    if (result->lanes[0])
        capacity += endpoint.tickerProfile->tickerLimits.cacheKeys;

    if (result->lanes[2])
        capacity += endpoint.profile.historyLimits.points + endpoint.profile.historyLimits.pendingItems;

    port->statistics->update([&](auto &s) {
        s.queueCapacityEvents = capacity;
    });
    result->openingMixed = false;
    observeState(port, SubscriptionState::ACTIVE);
}

/** Observe actual replacement completion before admitting the next coalesced desired snapshot.
 * @param endpoint Worker-owned immutable profile and exact schema origin.
 * @param subscription Existing independent receiver registration.
 * @param work Remaining desired submission coordinates for this whole bounded endpoint turn.
 */
std::vector<core::SubscriptionRequest> desiredRequests(const ReceivingProfile &profile, EventSelection selection,
                                                       std::vector<ReceivingSymbol> &symbols) {
    std::vector<core::SubscriptionRequest> requests;
    const auto physicalRecords = profile.physicalRouteCount;

    if (!physicalRecords || symbols.size() > profile.clientLimits.commandEntries / physicalRecords)
        throw Error({ErrorCode::RESOURCE_LIMIT, "subscription-route-entries"});

    requests.reserve(symbols.size() * physicalRecords);
    const auto &plan = receivingEventPlan(profile, selection);
    prepareReceivingSymbols(profile, plan, symbols);

    for (std::size_t offset = 0; offset < plan.bindingCount; ++offset) {
        const auto index = plan.bindingIndex(offset);
        const auto &binding = profile.bindingView()[index];
        const auto context = profile.schema.recordContext(binding.localId);

        for (const auto &symbol : symbols) {
            const auto projections = receivingProjectionMask(profile, index, symbol);

            if (projections) {
                const auto &physical = receivingPhysicalSymbol(profile, index, symbol);
                appendReceivingDesiredRequest(requests, context, physical, symbol.selector, profile.family,
                                              symbol.fromTime, profile.bindingTimeEncoding(index), projections);
            }
        }
    }

    return requests;
}

void applyByteDesired(NativeEndpoint &endpoint, NativeSubscription &subscription, mux::QueueSubmitWork &work,
                      transport::RecoveryTurnWork *turn) {
    DesiredSelectors desired;
    std::uint64_t revision;
    {
        std::lock_guard lock(subscription.port->mutex);
        revision = subscription.port->revision;

        if (subscription.hasSubmitted && revision == subscription.submittedRevision)
            return;

        desired = subscription.port->symbols;
    }

    --work.operations;
    const bool mixed = endpoint.tickerProfile.has_value();
    const std::array<const ReceivingProfile *, 3> profiles{
        mixed ? &*endpoint.tickerProfile : nullptr, mixed ? &*endpoint.streamProfile : nullptr, &endpoint.profile};
    std::array<std::optional<OwnedReceivingRequests>, 3> requests;
    std::array<transport::detail::RecoveryDesiredLane, 3> lanes{};
    std::size_t previousBytes = 0;

    for (std::size_t family = 0; family < profiles.size(); ++family) {
        const auto *profile = profiles[family];
        auto *lane = mixed ? subscription.lanes[family].get() : family == 2 ? &subscription : nullptr;

        if (!lane)
            continue;

        auto selected = selectReceivingBytePlan(profile->byteCatalog, lane->selection);

        if (!selected)
            refuseByteCatalog(selected.error(), "receiving-byte-desired-plan");

        if (!prepayReceivingByteDesired(*selected, desired, work))
            return;

        const auto fixed = receivingFixedInputBytes(endpoint);
        const auto outside = fixed - profile->byteCatalog->source->ownerBytes - profile->byteCatalog->ownBytes;
        auto prepared =
            prepareReceivingByteDesired(*selected, desired, core::detail::recordByteSum(outside, previousBytes),
                                        profile->unitaryOrderSources, &work);

        if (!prepared) {
            if (prepared.error().cause == ByteCatalogError::OCCUPIED ||
                prepared.error().cause == ByteCatalogError::WORK_LIMIT)
                return;

            refuseByteCatalog(prepared.error(), "receiving-byte-desired-routing");
        }

        previousBytes = core::detail::recordByteSum(previousBytes, prepared->ownedBytes);
        requests[family].emplace(std::move(*prepared));
        lanes[family] = {&lane->handle, requests[family]->requests};
    }

    if (mixed) {
        if (!turn)
            reject(ErrorCode::INVALID_STATE, "receiving-byte-mixed-turn");

        const auto applied = endpoint.recovery->replaceDesired(lanes, desired.size(), revision, *turn);

        if (!applied) {
            if (applied.error().error != mux::QueueError::BUSY && applied.error().error != mux::QueueError::WORK_LIMIT)
                failSubscription(subscription.port, queueDiagnostic(applied.error().error, "receiving-byte-desired"));

            return;
        }
    } else {
        auto accepted = subscription.handle.replace(requests[2]->requests, work);

        if (!accepted) {
            if (accepted.error() != mux::QueueError::BUSY && accepted.error() != mux::QueueError::WORK_LIMIT)
                failSubscription(subscription.port, queueDiagnostic(accepted.error(), "receiving-byte-desired"));

            return;
        }

        subscription.ticket = std::move(*accepted);
    }

    subscription.submittedRevision = revision;
    subscription.hasSubmitted = true;
    {
        std::lock_guard lock(subscription.port->statistics->mutex);
        subscription.port->statistics->submittedSelectors = desired.size();
        subscription.port->statistics->submittedDesiredRevision = revision;
    }
}

void applyDesired(NativeEndpoint &endpoint, NativeSubscription &subscription, mux::QueueSubmitWork &work,
                  transport::RecoveryTurnWork *turn = nullptr) {
    const auto mixed = endpoint.tickerProfile.has_value();

    if ((mixed ? subscription.lanes[2] != nullptr : endpoint.profile.family == core::SubscriptionFamily::HISTORY) &&
        !historyCallbackRetirement(*subscription.port).quiescent)
        return;

    if (subscription.ticket.id()) {
        const auto completed = subscription.ticket.result();

        if (!completed) {
            return;
        }

        subscription.ticket = {};

        if (completed->status != mux::CommandStatus::APPLIED) {
            if (!subscription.port->closeRequested.load(std::memory_order_acquire) &&
                !endpoint.port->closeRequested.load(std::memory_order_acquire)) {
                failSubscription(subscription.port,
                                 {ErrorCode::RESOURCE_LIMIT, "subscription-desired-result", 0,
                                  completed->error ? static_cast<std::uint32_t>(*completed->error) : 0});
            }

            return;
        }
    }

    if (work.operations == 0) {
        return;
    }

    if (endpoint.port->receivingBytes) {
        applyByteDesired(endpoint, subscription, work, turn);

        return;
    }

    std::vector<ReceivingSymbol> symbols;
    std::uint64_t revision = 0;
    {
        std::lock_guard lock(subscription.port->mutex);
        revision = subscription.port->revision;

        if (subscription.hasSubmitted && revision == subscription.submittedRevision) {
            return;
        }

        if (!mixed) {
            if (!prepayReceivingRouting(endpoint.profile, work))
                return;
        } else {
            const std::array profiles{&*endpoint.tickerProfile, &*endpoint.streamProfile, &endpoint.profile};
            --work.operations;

            for (std::size_t family = 0; family < profiles.size(); ++family) {
                if (subscription.lanes[family]) {
                    if (!prepayReceivingRouting(*profiles[family], work))
                        return;
                }
            }
        }

        if (subscription.port->symbols.size() > endpoint.profile.routing.symbols) {
            throw Error({ErrorCode::RESOURCE_LIMIT, "subscription-routing-symbols"});
        }

        symbols.reserve(subscription.port->symbols.size());

        for (const auto &symbol : subscription.port->symbols) {
            symbols.push_back({std::u16string(symbol.eventSymbol()),
                               {},
                               0,
                               {},
                               symbol.kind() == SubscriptionSymbolKind::ALL ? core::SubscriptionSelectorKind::ALL
                                                                            : core::SubscriptionSelectorKind::EXACT,
                               symbol.sourceId(),
                               symbol.fromTime(),
                               {}});
        }
    }

    const auto selectors = symbols.size();

    if (mixed) {
        const std::array profiles{&*endpoint.tickerProfile, &*endpoint.streamProfile, &endpoint.profile};
        std::array<std::vector<ReceivingSymbol>, 3> laneSymbols;
        std::array<std::vector<core::SubscriptionRequest>, 3> requests;
        std::array<transport::detail::RecoveryDesiredLane, 3> lanes{};

        for (std::size_t family = 0; family < lanes.size(); ++family) {
            if (const auto &lane = subscription.lanes[family]) {
                laneSymbols[family] = symbols;
                requests[family] = desiredRequests(*profiles[family], lane->selection, laneSymbols[family]);
                lanes[family] = {&lane->handle, requests[family]};
            }
        }

        const auto applied = endpoint.recovery->replaceDesired(lanes, selectors, revision, *turn);

        if (!applied) {
            if (applied.error().error != mux::QueueError::BUSY && applied.error().error != mux::QueueError::WORK_LIMIT)
                failSubscription(subscription.port,
                                 queueDiagnostic(applied.error().error, "subscription-mixed-desired"));

            return;
        }

        subscription.submittedRevision = revision;
        subscription.hasSubmitted = true;

        return;
    }

    auto requests = desiredRequests(endpoint.profile, subscription.selection, symbols);
    {
        std::lock_guard lock(subscription.port->statistics->mutex);
        subscription.port->statistics->submittedSelectors = selectors;
        subscription.port->statistics->submittedDesiredRevision = revision;
    }
    auto accepted = subscription.handle.replace(requests, work);

    if (!accepted) {
        failSubscription(subscription.port, queueDiagnostic(accepted.error(), "subscription-desired-submit"));

        return;
    }

    subscription.ticket = std::move(*accepted);
    subscription.submittedRevision = revision;
    subscription.hasSubmitted = true;
}

/** Process each finite logical slot once, outside any application callback.
 * @param endpoint Sole worker-owned native endpoint.
 * @param submitWork Remaining submission coordinates, never refilled inside the bounded owner turn.
 */
void progressSubscriptions(NativeEndpoint &endpoint, mux::QueueSubmitWork &submitWork,
                           transport::RecoveryTurnWork *turn = nullptr) {
    for (std::size_t index = 0; index < endpoint.subscriptions.size(); ++index) {
        std::shared_ptr<SubscriptionPort> port;
        {
            std::lock_guard lock(endpoint.port->mutex);
            port = endpoint.port->subscriptions[index];
        }

        auto &native = endpoint.subscriptions[index];

        if (!port || port->retired.load(std::memory_order_acquire)) {
            continue;
        }

        publishRequestedSubscriptionFailure(port);
        std::shared_ptr<CallbackSlotPool> callbackPool;
        std::size_t callbackSlot;
        bool obsoleteHistory = false;
        {
            std::lock_guard lock(port->mutex);
            callbackPool = port->callbackPool;
            callbackSlot = port->callbackSlot;
            obsoleteHistory = endpoint.profile.family == core::SubscriptionFamily::HISTORY &&
                              port->callbackHistoryRevision && *port->callbackHistoryRevision != port->revision;
        }

        if (callbackPool) {
            if (port->closeRequested.load(std::memory_order_acquire) ||
                (endpoint.port->closeRequested.load(std::memory_order_acquire) &&
                 (!endpoint.tape || !endpoint.tape->inputEnded) &&
                 (!endpoint.onDemand || !endpoint.onDemand->inputEnded)))
                callbackPool->cancel(callbackSlot, {ErrorCode::CALLBACK_CANCELLED, "callback-close"});
            else if (obsoleteHistory)
                // This worker is the sole packet publisher for the fixed slot: no newer packet can intervene.
                callbackPool->cancel(callbackSlot, {ErrorCode::CALLBACK_CANCELLED, "callback-history-revision"});

            const auto quiescent = callbackPool->snapshot(callbackSlot).quiescent;

            if (quiescent && endpoint.tickerProfile)
                port->statistics->sharedCallbackInFlight.store(false, std::memory_order_release);

            if (native && !native->openingMixed && quiescent) {
                if (endpoint.tickerProfile) {
                    for (const auto &lane : native->lanes)
                        if (lane)
                            static_cast<void>(lane->handle.requestResume());
                } else {
                    static_cast<void>(native->handle.requestResume());
                }
            }
        }

        if ((!native || native->openingMixed) && !port->closeRequested.load(std::memory_order_acquire) &&
            !endpoint.port->closeRequested.load(std::memory_order_acquire)) {
            try {
                if (endpoint.tickerProfile)
                    registerMixedSubscription(endpoint, port, native);
                else
                    native = registerSubscription(endpoint, port, endpoint.profile, port->eventSelection);
            } catch (const Error &failure) {
                const auto &diagnostic = failure.diagnostic();

                // An earlier native generation may still own this grant while its queue is retiring.
                // Retry on the next bounded owner turn, just as for a temporarily busy queue.
                if (!diagnostic.receivingResource ||
                    diagnostic.receivingResource->cause != ReceivingResourceCause::OCCUPIED)
                    failSubscription(port, diagnostic);
            } catch (const std::bad_alloc &) {
                failSubscription(port, {ErrorCode::ALLOCATION_FAILURE, "subscription-registration"});
            } catch (...) {
                failSubscription(port, {ErrorCode::RESOURCE_LIMIT, "subscription-registration"});
            }
        }

        if (!native) {
            if (port->closeRequested.load(std::memory_order_acquire) ||
                endpoint.port->closeRequested.load(std::memory_order_acquire)) {
                retireSubscription(port);
            }

            continue;
        }

        if (endpoint.tickerProfile) {
            bool allTerminal = true;

            for (std::size_t family = 0; family < native->lanes.size(); ++family) {
                const auto &lane = native->lanes[family];

                if (!lane)
                    continue;

                const auto state = lane->handle.state();

                if (state != mux::QueueClientState::TERMINAL) {
                    allTerminal = false;
                    continue;
                }

                const auto result = lane->handle.terminal();

                if (result && result->primary) {
                    constexpr std::array stages{"subscription-mixed-ticker", "subscription-mixed-stream",
                                                "subscription-mixed-history"};
                    failSubscription(port, queueDiagnostic(result->primary->error, stages[family]));
                } else if (native->openingMixed && !port->closeRequested.load(std::memory_order_acquire) &&
                           !endpoint.port->closeRequested.load(std::memory_order_acquire)) {
                    failSubscription(port,
                                     queueDiagnostic(mux::QueueError::CLOSING, "subscription-mixed-registration"));
                }
            }

            if (port->closeRequested.load(std::memory_order_acquire) ||
                (native->openingMixed && endpoint.port->closeRequested.load(std::memory_order_acquire))) {
                if (allTerminal) {
                    native.reset();
                    retireSubscription(port);
                } else if (!native->stopping) {
                    for (const auto &lane : native->lanes)
                        if (lane)
                            lane->handle.requestStop(mux::StopMode::ABORT);

                    native->stopping = true;
                }

                continue;
            }

            for (const auto &lane : native->lanes) {
                if (!lane)
                    continue;

                if (const auto notice = lane->handle.resetNotice()) {
                    {
                        std::lock_guard lock(endpoint.port->mutex);
                        endpoint.port->terminal.hadGap = true;
                    }
                    lane->handle.acknowledgeReset(notice->sequence);
                }
            }

            if (native->openingMixed || endpoint.port->closeRequested.load(std::memory_order_acquire))
                continue;

            try {
                applyDesired(endpoint, *native, submitWork, turn);
            } catch (const Error &failure) {
                failSubscription(port, failure.diagnostic());
            } catch (const std::bad_alloc &) {
                failSubscription(port, {ErrorCode::ALLOCATION_FAILURE, "subscription-desired-copy"});
            } catch (...) {
                failSubscription(port, {ErrorCode::RESOURCE_LIMIT, "subscription-desired-copy"});
            }
            continue;
        }

        const auto terminal =
            native->handle.state() == mux::QueueClientState::TERMINAL ? native->handle.terminal() : std::nullopt;

        if (terminal && terminal->primary && terminal->primary->error == mux::QueueError::RESOURCE_LIMIT) {
            failSubscription(port, queueDiagnostic(terminal->primary->error, "subscription-delivery-capacity"));
        }

        if (port->closeRequested.load(std::memory_order_acquire)) {
            if (terminal) {
                native.reset();
                retireSubscription(port);
            } else if (!native->stopping) {
                native->handle.requestStop(mux::StopMode::ABORT);
                native->stopping = true;
            }

            continue;
        }

        if (const auto notice = native->handle.resetNotice()) {
            {
                std::lock_guard lock(endpoint.port->mutex);
                endpoint.port->terminal.hadGap = true;
            }

            native->handle.acknowledgeReset(notice->sequence);
        }

        if (!endpoint.port->closeRequested.load(std::memory_order_acquire)) {
            try {
                applyDesired(endpoint, *native, submitWork);
            } catch (const Error &failure) {
                failSubscription(port, failure.diagnostic());
            } catch (const std::bad_alloc &) {
                failSubscription(port, {ErrorCode::ALLOCATION_FAILURE, "subscription-desired-copy"});
            } catch (...) {
                failSubscription(port, {ErrorCode::RESOURCE_LIMIT, "subscription-desired-copy"});
            }
        }
    }
}

/** Reduce actual terminal evidence without erasing earlier reset/gap observations.
 * @param endpoint Detached producer endpoint.
 * @param status Last actual recovery observation.
 * @return Actual local admitted-prefix result, never peer acknowledgement.
 */
CloseResult closeResult(const std::shared_ptr<EndpointPort> &endpoint, const transport::RecoveryStatus &status) {
    CloseResult result;
    {
        std::lock_guard lock(endpoint->mutex);
        result.hadGap = endpoint->terminal.hadGap;
    }

    if (status.terminal) {
        result.deadlineExpired = status.terminal->deadlineExpired;
        result.hadGap = result.hadGap || status.terminal->heldDataDiscarded;

        for (const auto &queue : status.terminal->queues) {
            if (queue) {
                result.hadGap =
                    result.hadGap || queue->hadGap || queue->unknownUpstreamLoss || queue->unknownEligibility;
            }
        }

        result.drained =
            status.terminal->outcome == mux::TerminalOutcome::DRAINED && !result.deadlineExpired && !result.hadGap;
    }

    return result;
}

/** Actual endpoint result after one poll from its finite shared-work burst. */
/** Cancel not-started selected work without requiring executor progress. */
void cancelEndpointCallbacks(const std::shared_ptr<EndpointPort> &endpoint, std::string_view stage) noexcept {
    for (std::size_t index = 0; index < endpoint->subscriptions.size(); ++index) {
        std::shared_ptr<SubscriptionPort> port;
        {
            std::lock_guard lock(endpoint->mutex);
            port = endpoint->subscriptions[index];
        }

        if (!port)
            continue;

        std::shared_ptr<CallbackSlotPool> pool;
        std::size_t slot;
        {
            std::lock_guard lock(port->mutex);
            pool = port->callbackPool;
            slot = port->callbackSlot;
        }

        if (pool)
            pool->cancel(slot, {ErrorCode::CALLBACK_CANCELLED, stage});
    }
}

enum class EndpointProgress {
    PENDING,       ///< More lower-level work may remain; no idle acknowledgement is inferred.
    RETIRED,       ///< Native retirement completed or a visible fixed-profile refusal requires fallback disposal.
    HANDOVER,      ///< Old replay retired. Preserve detached Feed/subscriptions for the accepted transition.
    TURN_EXHAUSTED ///< Ready local work needs a fresh turn, including spent credits or queued state notifications.
};

/** Complete published desired commands before local intake can pass its first records. */
bool localDemandReady(const NativeEndpoint &endpoint) {
    return std::ranges::all_of(endpoint.subscriptions, [](const auto &subscription) {
        if (!subscription || subscription->stopping ||
            subscription->port->closeRequested.load(std::memory_order_acquire)) {
            return true;
        }

        const auto state = subscription->handle.state();

        if (state != mux::QueueClientState::ACTIVE && state != mux::QueueClientState::PAUSED) {
            return state == mux::QueueClientState::TERMINAL;
        }

        std::lock_guard lock(subscription->port->mutex);

        return subscription->hasSubmitted && !subscription->ticket.id() &&
               subscription->submittedRevision == subscription->port->revision;
    });
}

/** Preserve the typed input failure while the already admitted prefix drains. */
void failTapeInput(NativeEndpoint &endpoint, std::uint64_t revision, Diagnostic failure) {
    std::lock_guard lock(endpoint.port->mutex);

    if (endpoint.port->connectionRevision != revision ||
        endpoint.port->closeRequested.load(std::memory_order_acquire)) {
        return;
    }

    if (endpoint.port->diagnostic.code == ErrorCode::NONE) {
        endpoint.port->diagnostic = failure;
    }

    endpoint.port->terminal.hadGap = true;
    endpoint.tape->inputEnded = true;
    requestEndpointClose(endpoint.port);
}

/** Fence and retire queued tape work once; already executing application code retains its normal fence. */
void abortTapeDrain(NativeEndpoint &endpoint, std::string_view stage) noexcept {
    auto &tape = *endpoint.tape;

    if (!tape.aborting) {
        tape.aborting = true;
        tape.queue.requestStop(mux::StopMode::ABORT);
        cancelEndpointCallbacks(endpoint.port, stage);
    }
}

/** Publish actual local source ownership to currently registered subscriptions. */
void publishLocalEpoch(NativeEndpoint &endpoint, std::optional<std::uint64_t> epoch) {
    for (const auto &subscription : endpoint.subscriptions) {
        if (subscription && !subscription->port->closeRequested.load(std::memory_order_acquire)) {
            subscription->port->statistics->update([epoch](auto &statistics) {
                statistics.sourceEpoch = epoch;
            });
        }
    }
}

/** End a failed restart without reusing the old source or opening another epoch. */
EndpointProgress failTapeRestart(NativeEndpoint &endpoint, Diagnostic diagnostic) {
    {
        std::lock_guard lock(endpoint.port->mutex);

        if (endpoint.port->closeRequested.load(std::memory_order_acquire)) {
            return EndpointProgress::PENDING;
        }

        requestEndpointClose(endpoint.port);
    }

    auto &tape = *endpoint.tape;
    tape.pending.reset();
    tape.source.reset();
    publishLocalEpoch(endpoint, std::nullopt);
    endpoint.draining = true;
    tape.deadlineExpired = diagnostic.code == ErrorCode::TAPE_RESTART_TIMEOUT;
    abortTapeDrain(endpoint, "callback-tape-restart-failed");
    failEndpoint(endpoint.port, diagnostic);

    return EndpointProgress::PENDING;
}

/** Retire one active file generation, complete the existing mux reset, then reopen from byte zero. */
EndpointProgress progressTapeRestart(NativeEndpoint &endpoint, transport::RecoveryTurnWork &work,
                                     std::uint64_t revision, std::chrono::steady_clock::time_point deadline,
                                     bool firstPoll) {
    auto &tape = *endpoint.tape;
    auto &queueWork = work.queues.front();

    if (std::chrono::steady_clock::now() >= deadline) {
        return failTapeRestart(endpoint, {ErrorCode::TAPE_RESTART_TIMEOUT, "tape-restart-deadline"});
    }

    if (tape.source) {
        if (endpoint.subscriptions.size() > work.recovery.visits) {
            return firstPoll ? failTapeRestart(endpoint, {ErrorCode::WORK_LIMIT, "tape-restart-subscriptions"})
                             : EndpointProgress::TURN_EXHAUSTED;
        }

        work.recovery.visits -= endpoint.subscriptions.size();
        tape.pending.reset();
        tape.source.reset();
        publishLocalEpoch(endpoint, std::nullopt);
        cancelEndpointCallbacks(endpoint.port, "callback-tape-restart");
    }

    if (endpoint.port->callbackFence.outstanding.load(std::memory_order_acquire) != 0) {
        return EndpointProgress::PENDING;
    }

    if (!tape.restartResetRequested) {
        const auto accepted = tape.queue.resetSource(queueWork);

        if (!accepted) {
            if (!firstPoll && accepted.error().error == mux::QueueError::WORK_LIMIT) {
                return EndpointProgress::TURN_EXHAUSTED;
            }

            return failTapeRestart(endpoint, queueDiagnostic(accepted.error().error, "tape-restart-reset"));
        }

        tape.restartResetRequested = true;
    }

    const auto reset = tape.queue.resetStatus();

    if (reset.failure) {
        return failTapeRestart(endpoint, queueDiagnostic(reset.failure->error, "tape-restart-reset"));
    }

    if (reset.phase != mux::ResetPhase::NONE || !reset.globalAcknowledged) {
        const auto polled = tape.queue.progress(queueWork);

        if (!polled) {
            if (!firstPoll && polled.error().error == mux::QueueError::WORK_LIMIT) {
                return EndpointProgress::TURN_EXHAUSTED;
            }

            return failTapeRestart(endpoint, queueDiagnostic(polled.error().error, "tape-restart-progress"));
        }

        return EndpointProgress::PENDING;
    }

    // Reopening receives a fresh turn allowance, independently of the discarded generation.
    if (!firstPoll) {
        return EndpointProgress::TURN_EXHAUSTED;
    }

    if (endpoint.subscriptions.size() > work.recovery.visits) {
        return failTapeRestart(endpoint, {ErrorCode::WORK_LIMIT, "tape-restart-subscriptions"});
    }

    if (endpoint.port->closeRequested.load(std::memory_order_acquire)) {
        return EndpointProgress::PENDING;
    }

    const auto &request = *endpoint.port->tape;
    const auto &profile = endpoint.profile;

    try {
        if (const auto &bytes = endpoint.port->receivingBytes) {
            // Each reopened epoch receives fresh funded schema backing in the same endpoint INPUT domain.
            const auto origin = receivingSchemaOrigin(profile.byteCatalog->source);
            auto copied = core::detail::copyFundedSchema(
                origin.schema, profile.endpoint.settings().budgets.session.context.schema,
                bytes->profile->inputBudget().state(), bytes->profile->permanentInputBytes());

            if (!copied)
                reject(ErrorCode::RESOURCE_LIMIT, "receiving-byte-tape-schema");

            TapeSourceInput input{bytes->profile->inputBudget(), *copied, bytes->profile->permanentInputBytes()};
            tape.source.emplace(request.path, request.options, profile.schema,
                                profile.endpoint.settings().budgets.session, profile.family, work.session,
                                bytes->policy.decodedFrameBytes, &input);
        } else {
            tape.source.emplace(request.path, request.options, profile.schema,
                                profile.endpoint.settings().budgets.session, profile.family, work.session);
        }
    } catch (const Error &error) {
        return failTapeRestart(endpoint, error.diagnostic());
    } catch (const std::bad_alloc &) {
        return failTapeRestart(endpoint, {ErrorCode::ALLOCATION_FAILURE, "tape-restart-open"});
    }

    if (std::chrono::steady_clock::now() >= deadline) {
        tape.source.reset();

        return failTapeRestart(endpoint, {ErrorCode::TAPE_RESTART_TIMEOUT, "tape-restart-deadline"});
    }

    {
        std::lock_guard lock(endpoint.port->mutex);

        if (endpoint.port->closeRequested.load(std::memory_order_acquire)) {
            return EndpointProgress::PENDING;
        }

        endpoint.appliedRevision = revision;
        endpoint.port->activeDeliveryRevision = revision;
        endpoint.port->clearedRevision = endpoint.port->clearRevision;
    }

    work.recovery.visits -= endpoint.subscriptions.size();
    publishLocalEpoch(endpoint, revision);
    tape.restartResetRequested = false;

    return EndpointProgress::PENDING;
}

/** Give lifecycle deadlines precedence over the normal worker cadence and the tape's playback clock. */
std::chrono::steady_clock::time_point tapeWakeAt(const NativeEndpoint &endpoint,
                                                 std::chrono::steady_clock::time_point now,
                                                 std::chrono::steady_clock::time_point regularWake) {
    using Clock = std::chrono::steady_clock;
    const auto &tape = *endpoint.tape;

    if (endpoint.port->closeRequested.load(std::memory_order_acquire)) {
        const auto close = endpoint.port->closeDeadline.load(std::memory_order_acquire);

        return close && !tape.deadlineExpired ? std::min(regularWake, Clock::time_point{Clock::duration{close}})
                                              : regularWake;
    }

    {
        std::lock_guard lock(endpoint.port->mutex);

        if (endpoint.appliedRevision != endpoint.port->connectionRevision) {
            return endpoint.port->callbackFence.outstanding.load(std::memory_order_acquire) == 0
                       ? now
                       : std::min(regularWake, endpoint.port->tapeRestartDeadline);
        }
    }

    if (tape.source) {
        if (const auto due = tape.source->deadline(); due && *due > now) {
            return std::min(regularWake, *due);
        }
    }

    return regularWake;
}

/** Give a local reader and its existing queue one bounded owner turn, without wire or recovery steps. */
EndpointProgress progressTape(NativeEndpoint &endpoint, transport::RecoveryTurnWork &work,
                              mux::QueueSubmitWork &submitWork, std::uint64_t revision, bool firstPoll) {
    auto &tape = *endpoint.tape;
    auto &queueWork = work.queues.front();

    if (endpoint.port->closeRequested.load(std::memory_order_acquire)) {
        bool abort;
        {
            std::lock_guard lock(endpoint.port->mutex);
            abort = endpoint.port->tapeAbortRequested;
        }

        if (!endpoint.draining) {
            tape.pending.reset();

            if (tape.source) {
                tape.source->stop();
            }

            if (!abort) {
                tape.queue.requestStop(mux::StopMode::GRACEFUL);
            }

            endpoint.draining = true;
            observeState(endpoint.port, EndpointState::CLOSING);
        }

        if (abort) {
            abortTapeDrain(endpoint, "callback-tape-abort");
        }
    } else if (endpoint.appliedRevision != revision) {
        std::chrono::steady_clock::time_point deadline;
        {
            std::lock_guard lock(endpoint.port->mutex);
            deadline = endpoint.port->tapeRestartDeadline;
        }

        return progressTapeRestart(endpoint, work, revision, deadline, firstPoll);
    }

    progressSubscriptions(endpoint, submitWork);

    if (endpoint.draining && !tape.deadlineExpired) {
        const auto deadline = endpoint.port->closeDeadline.load(std::memory_order_acquire);

        if (deadline && std::chrono::steady_clock::now().time_since_epoch().count() >= deadline &&
            (!tape.queue.terminal() || endpoint.port->callbackFence.outstanding.load(std::memory_order_acquire) != 0)) {
            tape.deadlineExpired = true;
            abortTapeDrain(endpoint, "callback-tape-drain-deadline");
        }
    }

    const auto polled = tape.queue.progress(queueWork);

    if (!polled) {
        if (!firstPoll && polled.error().error == mux::QueueError::WORK_LIMIT) {
            return EndpointProgress::TURN_EXHAUSTED;
        }

        failEndpoint(endpoint.port, queueDiagnostic(polled.error().error, "tape-queue-progress"));

        return EndpointProgress::RETIRED;
    }

    if (const auto terminal = tape.queue.terminal()) {
        if (terminal->primary) {
            requestEndpointClose(endpoint.port);
            failEndpoint(endpoint.port, queueDiagnostic(terminal->primary->error, "tape-queue-terminal"));
        }

        return endpoint.port->callbackFence.outstanding.load(std::memory_order_acquire) == 0
                   ? EndpointProgress::RETIRED
                   : EndpointProgress::PENDING;
    }

    if (endpoint.draining || endpoint.port->closeRequested.load(std::memory_order_acquire)) {
        return EndpointProgress::PENDING;
    }

    observeState(endpoint.port, EndpointState::CONNECTED, revision);

    if (polled->kind != mux::QueueProgressKind::IDLE ||
        endpoint.port->callbackFence.outstanding.load(std::memory_order_acquire) != 0 ||
        endpoint.port->closeRequested.load(std::memory_order_acquire)) {
        return EndpointProgress::PENDING;
    }

    const auto now = std::chrono::steady_clock::now();
    bool paused;
    {
        std::lock_guard lock(endpoint.port->mutex);
        paused = endpoint.port->tapePaused;
    }

    if (!tape.source->setPaused(paused, now)) {
        failTapeInput(endpoint, revision, {ErrorCode::TAPE_TIMING_RANGE, "tape-playback-resume"});

        return EndpointProgress::PENDING;
    }

    if (!tape.source->ready(now)) {
        return EndpointProgress::PENDING;
    }

    if (endpoint.subscriptions.size() > work.recovery.visits) {
        return EndpointProgress::TURN_EXHAUSTED;
    }

    work.recovery.visits -= endpoint.subscriptions.size();

    if (!localDemandReady(endpoint)) {
        return EndpointProgress::PENDING;
    }

    if (!tape.pending) {
        auto next = tape.source->next(work.session, now);

        if (!next) {
            if (next.error().receivingResource &&
                next.error().receivingResource->cause == ReceivingResourceCause::OCCUPIED)
                return EndpointProgress::PENDING;

            if (!firstPoll && next.error().code == ErrorCode::WORK_LIMIT) {
                return EndpointProgress::TURN_EXHAUSTED;
            }

            failTapeInput(endpoint, revision, next.error());

            return EndpointProgress::PENDING;
        }

        if (tape.source->finished()) {
            std::lock_guard lock(endpoint.port->mutex);

            if (endpoint.port->connectionRevision == revision &&
                !endpoint.port->closeRequested.load(std::memory_order_acquire)) {
                tape.inputEnded = true;
                requestEndpointClose(endpoint.port);
            }

            return EndpointProgress::PENDING;
        }

        if (!*next) {
            return EndpointProgress::PENDING;
        }

        tape.pending.emplace(std::move(**next));
    }

    std::unique_lock lock(endpoint.port->mutex);

    if (endpoint.port->connectionRevision != revision ||
        endpoint.port->closeRequested.load(std::memory_order_acquire)) {
        return EndpointProgress::PENDING;
    }

    const auto admitted = tape.queue.admit(std::move(*tape.pending), queueWork);
    lock.unlock();

    if (admitted) {
        tape.pending.reset();
    } else if (admitted.error().error == mux::QueueError::WORK_LIMIT && !firstPoll) {
        return EndpointProgress::TURN_EXHAUSTED;
    } else if (admitted.error().error != mux::QueueError::BUSY) {
        failEndpoint(endpoint.port, queueDiagnostic(admitted.error().error, "tape-queue-admission"));

        return EndpointProgress::RETIRED;
    }

    return EndpointProgress::PENDING;
}

/** Retire the old source without closing the detached endpoint or its subscriptions. */
EndpointProgress progressOnDemandTransition(NativeEndpoint &endpoint, transport::RecoveryTurnWork &work,
                                            std::chrono::steady_clock::time_point deadline) {
    auto &replay = *endpoint.onDemand;
    const auto now = std::chrono::steady_clock::now();

    if (!replay.transitionRetirement) {
        replay.transitionRetirement = true;
        replay.pending.reset();
        replay.queue.requestStop(mux::StopMode::ABORT);
        cancelEndpointCallbacks(endpoint.port, "callback-ondemand-transition");
        auto terminal = replay.source.playback(0, now);
        terminal.active = false;
        publishOnDemandPlayback(endpoint.port, terminal);
    }

    replay.source.close(work.runtime, work.session);

    if (endpoint.port->closeRequested.load(std::memory_order_acquire))
        return EndpointProgress::PENDING;

    if (std::chrono::steady_clock::now() >= deadline) {
        replay.deadlineExpired = true;
        requestEndpointClose(endpoint.port);
        failEndpoint(endpoint.port, {ErrorCode::ON_DEMAND_TRANSITION_TIMEOUT, "ondemand-transition-deadline"});

        return EndpointProgress::PENDING;
    }

    if (replay.source.retired() && endpoint.port->callbackFence.outstanding.load(std::memory_order_acquire) == 0)
        return EndpointProgress::HANDOVER;

    return EndpointProgress::PENDING;
}

/** Settle one transition after any historical native owner has retired. */
void completeOnDemandTransition(const std::shared_ptr<EndpointPort> &port) noexcept {
    finishOnDemandPlayback(port);
    std::unique_lock lock(port->mutex);

    if (!port->onDemandTransition || port->closeRequested.load(std::memory_order_acquire))
        return;

    if (std::chrono::steady_clock::now() >= port->onDemandTransition->deadline) {
        port->terminal.deadlineExpired = true;
        lock.unlock();
        requestEndpointClose(port);
        failEndpoint(port, {ErrorCode::ON_DEMAND_TRANSITION_TIMEOUT, "ondemand-transition-deadline"});

        return;
    }

    auto &route = port->onDemandTransition->live;
    port->onDemand.reset();
    port->statistics.connection.sourceEpoch.reset();

    if (route)
        port->statistics.connection = {};

    port->statistics.observedAt = std::chrono::steady_clock::now();
    port->clearedRevision = port->clearRevision;
    port->activeDeliveryRevision = 0;

    if (route) {
        port->address = std::move(route->spelling);
        port->host = std::move(route->host);
        port->port = route->port;
        port->resumedLiveEpochBase = port->connectionRevision;
        port->connectionIntent = true;
    }

    port->onDemandTransition.reset();
    const auto next = port->connectionIntent ? EndpointState::CONNECTING : EndpointState::NOT_CONNECTED;

    if (port->state != next)
        queueStateChange(*port, next);
}

/** Advance the finite local OnDemand window under the ordinary receiver and callback fences. */
EndpointProgress progressOnDemand(NativeEndpoint &endpoint, transport::RecoveryTurnWork &work,
                                  mux::QueueSubmitWork &submitWork, std::uint64_t revision, bool firstPoll) {
    auto &replay = *endpoint.onDemand;
    auto &queueWork = work.queues.front();
    const auto now = std::chrono::steady_clock::now();

    if (endpoint.port->closeRequested.load(std::memory_order_acquire)) {
        replay.source.close(work.runtime, work.session);

        if (!endpoint.draining) {
            auto terminal = replay.source.playback(0, now);
            terminal.active = false;
            publishOnDemandPlayback(endpoint.port, terminal);
            replay.pending.reset();
            replay.queue.requestStop(mux::StopMode::GRACEFUL);
            endpoint.draining = true;

            observeState(endpoint.port, EndpointState::CLOSING);
        }
    }

    if (!endpoint.draining) {
        const auto network = replay.source.progressNetwork(work.runtime, work.session, now);

        if (!network) {
            if (!firstPoll && network.error().code == ErrorCode::WORK_LIMIT)
                return EndpointProgress::TURN_EXHAUSTED;

            requestEndpointClose(endpoint.port);
            failEndpoint(endpoint.port, network.error());

            return EndpointProgress::PENDING;
        }
    }

    double desired = 0;

    if (!endpoint.draining && !endpoint.port->closeRequested.load(std::memory_order_acquire)) {
        double observed;
        {
            std::lock_guard lock(endpoint.port->mutex);
            desired = endpoint.port->onDemandSpeed;
            observed = endpoint.port->onDemandPlayback->speed;
        }
        const auto playback = replay.source.playback(desired, now);
        constexpr auto OBSERVATION_CADENCE = std::chrono::milliseconds{20};

        if (observed != playback.speed || now >= replay.nextPlaybackObservation) {
            publishOnDemandPlayback(endpoint.port, playback);
            replay.nextPlaybackObservation = now + OBSERVATION_CADENCE;
        }
    }

    progressSubscriptions(endpoint, submitWork);

    if (endpoint.draining && !replay.deadlineExpired) {
        const auto deadline = endpoint.port->closeDeadline.load(std::memory_order_acquire);

        if (deadline && now.time_since_epoch().count() >= deadline &&
            (!replay.queue.terminal() || !replay.source.retired() ||
             endpoint.port->callbackFence.outstanding.load(std::memory_order_acquire) != 0)) {
            replay.deadlineExpired = true;
            replay.queue.requestStop(mux::StopMode::ABORT);
            cancelEndpointCallbacks(endpoint.port, "callback-ondemand-drain-deadline");
        }
    }

    const auto polled = replay.queue.progress(queueWork);

    if (!polled) {
        if (!firstPoll && polled.error().error == mux::QueueError::WORK_LIMIT)
            return EndpointProgress::TURN_EXHAUSTED;

        requestEndpointClose(endpoint.port);
        failEndpoint(endpoint.port, queueDiagnostic(polled.error().error, "ondemand-queue-progress"));
        replay.queue.requestStop(mux::StopMode::ABORT);

        return EndpointProgress::PENDING;
    }

    if (const auto terminal = replay.queue.terminal()) {
        if (terminal->primary) {
            requestEndpointClose(endpoint.port);
            failEndpoint(endpoint.port, queueDiagnostic(terminal->primary->error, "ondemand-queue-terminal"));
        }

        return replay.source.retired() && endpoint.port->callbackFence.outstanding.load(std::memory_order_acquire) == 0
                   ? EndpointProgress::RETIRED
                   : EndpointProgress::PENDING;
    }

    if (endpoint.draining || endpoint.port->closeRequested.load(std::memory_order_acquire))
        return EndpointProgress::PENDING;

    if (!replay.source.covered())
        return EndpointProgress::PENDING;

    if (endpoint.subscriptions.size() > work.recovery.visits)
        return EndpointProgress::TURN_EXHAUSTED;

    work.recovery.visits -= endpoint.subscriptions.size();

    if (!localDemandReady(endpoint))
        return EndpointProgress::PENDING;

    if (!replay.epochPublished) {
        {
            std::lock_guard lock(endpoint.port->mutex);

            if (endpoint.port->connectionRevision != revision || endpoint.port->onDemandTransition ||
                endpoint.port->closeRequested.load(std::memory_order_acquire))
                return EndpointProgress::PENDING;

            endpoint.port->activeDeliveryRevision = revision;
            endpoint.port->clearedRevision = endpoint.port->clearRevision;
            endpoint.port->statistics.connection.sourceEpoch = revision;
        }
        publishLocalEpoch(endpoint, revision);
        replay.epochPublished = true;
        replay.source.beginPlayback(now);
        publishOnDemandPlayback(endpoint.port, replay.source.playback(desired, now));
    }

    if (endpoint.port->closeRequested.load(std::memory_order_acquire))
        return EndpointProgress::PENDING;

    observeState(endpoint.port, EndpointState::CONNECTED, revision);

    if (endpoint.port->closeRequested.load(std::memory_order_acquire))
        return EndpointProgress::PENDING;

    if (polled->kind != mux::QueueProgressKind::IDLE ||
        endpoint.port->callbackFence.outstanding.load(std::memory_order_acquire) != 0)
        return EndpointProgress::PENDING;

    if (!replay.pending) {
        if (replay.source.finished()) {
            std::lock_guard lock(endpoint.port->mutex);

            if (!endpoint.port->onDemandTransition && !endpoint.port->closeRequested.load(std::memory_order_acquire)) {
                replay.inputEnded = true;
                requestEndpointClose(endpoint.port);
            }

            return EndpointProgress::PENDING;
        }

        auto pressure = core::detail::RecordBlockError::INVALID_RECORD;
        auto next = replay.source.next(work.session, &pressure);

        if (!next) {
            if (pressure == core::detail::RecordBlockError::WOULD_BLOCK) {
                return EndpointProgress::PENDING;
            }

            if (!firstPoll && next.error().code == ErrorCode::WORK_LIMIT)
                return EndpointProgress::TURN_EXHAUSTED;

            requestEndpointClose(endpoint.port);
            failEndpoint(endpoint.port, next.error());

            return EndpointProgress::PENDING;
        }

        if (!*next)
            return EndpointProgress::PENDING;

        replay.pending.emplace(std::move(**next));
    }

    std::unique_lock lock(endpoint.port->mutex);

    if (endpoint.port->connectionRevision != revision || endpoint.port->onDemandTransition ||
        endpoint.port->closeRequested.load(std::memory_order_acquire))
        return EndpointProgress::PENDING;

    const auto admitted = replay.queue.admit(std::move(*replay.pending), queueWork);
    lock.unlock();

    if (admitted) {
        replay.pending.reset();
    } else if (admitted.error().error == mux::QueueError::WORK_LIMIT && !firstPoll) {
        return EndpointProgress::TURN_EXHAUSTED;
    } else if (admitted.error().error != mux::QueueError::BUSY) {
        requestEndpointClose(endpoint.port);
        failEndpoint(endpoint.port, queueDiagnostic(admitted.error().error, "ondemand-queue-admission"));
    }

    return EndpointProgress::PENDING;
}

/** Translate a resumed TCP epoch without modifying native accounting. */
bool translateLiveEpoch(transport::ConnectionStatistics &statistics, std::uint64_t base) noexcept {
    if (!statistics.sourceEpoch || base == 0)
        return true;

    if (*statistics.sourceEpoch > std::numeric_limits<std::uint64_t>::max() - base) {
        statistics.sourceEpoch.reset();

        return false;
    }

    *statistics.sourceEpoch += base;

    return true;
}

/** Give one endpoint one native/queue/control poll from an unchanged finite owner-turn allowance.
 * @param endpoint Sole worker-owned endpoint.
 * @param work Remaining actual recovery/native/queue coordinates, shared across this whole burst.
 * @param submitWork Remaining desired submission coordinates, shared across this whole burst.
 * @param firstPoll True only before the fresh seed has admitted any preceding poll in this turn.
 * @return Actual retirement, ordinary shared-turn exhaustion, or continuing progress requirement.
 */
EndpointProgress progressEndpoint(NativeEndpoint &endpoint, transport::RecoveryTurnWork &work,
                                  mux::QueueSubmitWork &submitWork, bool firstPoll) {
    std::uint64_t revision;
    std::uint64_t clearRevision;
    bool online;
    std::optional<std::chrono::steady_clock::time_point> onDemandTransition;
    {
        std::lock_guard lock(endpoint.port->mutex);

        if (endpoint.port->stateChangeCount != 0) {
            return EndpointProgress::TURN_EXHAUSTED;
        }

        revision = endpoint.port->connectionRevision;
        clearRevision = endpoint.port->clearRevision;
        online = endpoint.port->connectionIntent;

        if (endpoint.port->onDemandTransition)
            onDemandTransition = endpoint.port->onDemandTransition->deadline;
    }

    if (endpoint.tape)
        return progressTape(endpoint, work, submitWork, revision, firstPoll);

    if (endpoint.onDemand) {
        if (onDemandTransition && !endpoint.port->closeRequested.load(std::memory_order_acquire))
            return progressOnDemandTransition(endpoint, work, *onDemandTransition);

        return progressOnDemand(endpoint, work, submitWork, revision, firstPoll);
    }

    if (!endpoint.port->closeRequested.load(std::memory_order_acquire) && endpoint.appliedRevision != revision) {
        cancelEndpointCallbacks(endpoint.port, "callback-source-change");
        const bool clear = clearRevision > endpoint.appliedClearRevision;
        const auto disconnected = endpoint.recovery->requestDisconnect(clear);

        if (!disconnected) {
            failEndpoint(endpoint.port, recoveryDiagnostic(disconnected.error()));

            return EndpointProgress::RETIRED;
        }

        if (online) {
            const auto restarted = endpoint.recovery->requestReconnect();

            if (!restarted) {
                failEndpoint(endpoint.port, recoveryDiagnostic(restarted.error()));

                return EndpointProgress::RETIRED;
            }
        }

        endpoint.appliedRevision = revision;

        if (clear) {
            endpoint.appliedClearRevision = clearRevision;
        }
    }

    std::optional<std::chrono::milliseconds> aggregationPeriod;
    std::uint64_t aggregationRevision = 0;
    {
        std::lock_guard lock(endpoint.port->mutex);
        aggregationPeriod = endpoint.port->requestedAggregationPeriod;
        aggregationRevision = endpoint.port->requestedAggregationRevision;
    }

    if (!endpoint.port->closeRequested.load(std::memory_order_acquire) &&
        (!endpoint.aggregationConfigured || endpoint.appliedAggregationRevision != aggregationRevision)) {
        const auto accepted = endpoint.recovery->requestAggregationPeriod(aggregationPeriod);

        if (!accepted) {
            failEndpoint(endpoint.port, recoveryDiagnostic(accepted.error()));

            return EndpointProgress::RETIRED;
        }

        endpoint.appliedAggregationRevision = aggregationRevision;
        endpoint.aggregationConfigured = true;
    }

    progressSubscriptions(endpoint, submitWork, &work);

    if (endpoint.port->closeRequested.load(std::memory_order_acquire) && !endpoint.draining) {
        const auto ticks = endpoint.port->closeDeadline.load(std::memory_order_acquire);
        const auto deadline = ticks == 0
                                  ? std::chrono::steady_clock::now() + endpoint.port->options.drainTimeout
                                  : std::chrono::steady_clock::time_point{std::chrono::steady_clock::duration{ticks}};
        const auto requested = endpoint.recovery->requestDrain(deadline);
        endpoint.draining = true;

        if (!requested) {
            failEndpoint(endpoint.port, recoveryDiagnostic(requested.error()));
            static_cast<void>(endpoint.recovery->requestStop());
        }

        observeState(endpoint.port, EndpointState::CLOSING);
    }

    const auto polled = endpoint.poll(work);

    if (endpoint.port->callbackFence.cancelQueuedRequested.exchange(false, std::memory_order_acq_rel))
        cancelEndpointCallbacks(endpoint.port, "callback-source-reset");

    auto statistics = endpoint.recovery->statistics();

    if (endpoint.port->options.tls)
        markTlsProtocolCounters(statistics);

    if (!translateLiveEpoch(statistics, endpoint.publicEpochBase) && !endpoint.draining) {
        requestEndpointClose(endpoint.port);
        failEndpoint(endpoint.port, {ErrorCode::RESOURCE_LIMIT, "ondemand-live-epoch"});
    }

    for (const auto &subscription : endpoint.subscriptions) {
        if (subscription && !subscription->openingMixed)
            subscription->port->statistics->update([&](auto &s) {
                s.sourceEpoch = statistics.sourceEpoch;
            });
    }

    const auto aggregationInfo = endpoint.recovery->aggregationPeriodInfo();
    {
        std::lock_guard lock(endpoint.port->mutex);
        endpoint.port->statistics.connection = statistics;

        if (endpoint.appliedRevision == endpoint.port->connectionRevision && endpoint.port->connectionIntent &&
            !endpoint.port->closeRequested.load(std::memory_order_acquire)) {
            endpoint.port->aggregationInfo = aggregationInfo;
            endpoint.port->aggregationSourceRevision = endpoint.appliedRevision;
        }

        endpoint.port->statistics.observedAt = std::chrono::steady_clock::now();
    }

    if (!polled) {
        if (!firstPoll && polled.error().error == transport::RecoveryError::WORK_LIMIT) {
            return EndpointProgress::TURN_EXHAUSTED;
        }

        failEndpoint(endpoint.port, recoveryDiagnostic(polled.error()));

        return EndpointProgress::RETIRED;
    }

    const auto &status = *polled;
    const bool enteredFactory = status.attempts != endpoint.actualAttempts;
    endpoint.actualAttempts = status.attempts;
    {
        std::lock_guard lock(endpoint.port->mutex);

        if (!status.sourceResetPending && endpoint.appliedClearRevision > endpoint.port->clearedRevision) {
            endpoint.port->clearedRevision = endpoint.appliedClearRevision;
        }

        // A paused cache belongs to its original stable queue epoch, never to a fabricated new transport attempt.
        if (status.phase == transport::RecoveryPhase::SUSPENDED && !status.terminal &&
            endpoint.appliedRevision == endpoint.port->connectionRevision && !endpoint.port->connectionIntent &&
            endpoint.port->clearRevision <= endpoint.port->clearedRevision && !endpoint.draining) {
            endpoint.port->pausedReplayFence = endpoint.appliedRevision;
        }

        // Factory entry is after the real source reset and before START/POLL/DELIVER; never retag an old offer.
        if (enteredFactory && !status.terminal && endpoint.appliedRevision == endpoint.port->connectionRevision &&
            endpoint.port->connectionIntent && !endpoint.draining) {
            endpoint.port->activeDeliveryRevision = endpoint.appliedRevision;
        }

        if (status.first.error != transport::RecoveryError::NONE && endpoint.port->diagnostic.code == ErrorCode::NONE) {
            endpoint.port->diagnostic = recoveryDiagnostic(status.first);
        }
    }

    if (!endpoint.draining && !endpoint.port->closeRequested.load(std::memory_order_acquire) && !status.terminal &&
        online && endpoint.appliedRevision == revision) {
        observeState(endpoint.port,
                     status.phase == transport::RecoveryPhase::ACTIVE ? EndpointState::CONNECTED
                                                                      : EndpointState::CONNECTING,
                     revision);
    }

    return status.terminal ? EndpointProgress::RETIRED : EndpointProgress::PENDING;
}

/** Destroy native owners and callable leases before publishing detached endpoint quiescence.
 * @param endpoint Worker-local native slot, made empty.
 */
void retireNative(NativeEndpointOwner &endpoint) noexcept {
    const auto port = endpoint->port;
    requestEndpointClose(port);

    if (const auto *local = localSourceQueue(*endpoint)) {
        CloseResult result;
        const auto terminal = local->terminal();
        {
            std::lock_guard lock(port->mutex);
            result = port->terminal;
            port->statistics.observedAt = std::chrono::steady_clock::now();
        }
        result.deadlineExpired = endpoint->tape ? endpoint->tape->deadlineExpired : endpoint->onDemand->deadlineExpired;

        if (terminal) {
            result.hadGap =
                result.hadGap || terminal->hadGap || terminal->unknownEligibility || terminal->unknownUpstreamLoss;
            result.drained =
                terminal->outcome == mux::TerminalOutcome::DRAINED && !result.deadlineExpired && !result.hadGap;
        }

        endpoint.reset();
        retireEndpoint(port, result);

        return;
    }

    const auto status = endpoint->recovery->status();
    std::optional<Diagnostic> latestSourceFailure;

    if (status.first.error != transport::RecoveryError::NONE &&
        (status.phase == transport::RecoveryPhase::FAILED || status.phase == transport::RecoveryPhase::EXHAUSTED ||
         (status.terminal && status.terminal->outcome == mux::TerminalOutcome::FAILED)))
        latestSourceFailure = recoveryDiagnostic(status.first);

    auto result = closeResult(port, status);
    auto statistics = endpoint->recovery->retireStatistics();
    static_cast<void>(translateLiveEpoch(statistics, endpoint->publicEpochBase));

    if (port->options.tls)
        markTlsProtocolCounters(statistics);

    {
        std::lock_guard lock(port->mutex);
        port->statistics.connection = statistics;
        port->statistics.observedAt = std::chrono::steady_clock::now();
    }
    endpoint.reset();
    retireEndpoint(port, result, latestSourceFailure);
}
} // namespace

LatestEventRequestBatch::LatestEventRequestBatch(const std::vector<std::shared_ptr<LatestEventRequestState>> &requests)
    : requests(requests), exactIdentity(requests.size()), wanted(requests.size()) {
    pending.reserve(requests.size());
    submitted.reserve(requests.size());

    for (std::size_t index = 0; index < requests.size(); ++index)
        pending.push_back(index);

    std::ranges::sort(pending, [&](std::size_t left, std::size_t right) {
        const auto &leftSymbol = requests[left]->symbol;
        const auto &rightSymbol = requests[right]->symbol;

        return leftSymbol == rightSymbol ? left < right : leftSymbol < rightSymbol;
    });

    if (!pending.empty()) {
        auto first = pending.front();

        for (const auto index : pending) {
            if (requests[index]->symbol != requests[first]->symbol)
                first = index;

            exactIdentity[index] = first;
        }
    }

    pending.clear();
}

std::shared_ptr<client::SubscriptionConsumer>
makeTypedRegistrationConsumer(const std::shared_ptr<SubscriptionPort> &port, client::ReceiverProjectionWork work,
                              core::SubscriptionFamily family, client::detail::ReceiverFixedReservation *fixed,
                              std::shared_ptr<client::detail::ReceiverPreOffer> &preparation, std::size_t fixedBytes,
                              const mux::QueueWork &queueQuantum) {
    if (!port->receivingGrants.callback)
        return std::make_shared<TypedConsumer>(port, work, family);

    try {
        client::detail::ReceiverGrantOpen admission{port->receivingGrants, {}, fixed};

        auto consumer = admission.allocate<FundedTypedConsumer>(
            port, work, family, port->receivingGrants.callback, fixedBytes,
            mux::detail::QueuePreOfferWork{queueQuantum.visits, queueQuantum.textUnits, queueQuantum.bytes});
        preparation = consumer;

        return consumer;
    } catch (core::detail::RecordBlockError error) {
        refuseRegistrationBytes(ReceivingResourceDomain::CALLBACK_DELIVERY, error);
    }
}

std::size_t typedReceiverBytes(EventSelection selection, bool mixed, bool timeSeries) {
    const auto nativeBytes = client::detail::registrationAdapterBytes(false);
    const auto consumerBytes = core::detail::recordControlBytes<FundedTypedConsumer>(
        std::shared_ptr<SubscriptionPort>{}, client::ReceiverProjectionWork{}, core::SubscriptionFamily::STREAM,
        std::shared_ptr<core::detail::RecordByteState>{}, std::size_t{}, mux::detail::QueuePreOfferWork{});
    const auto one = core::detail::recordByteSum(nativeBytes, consumerBytes);

    if (!mixed)
        return one;

    const auto lanes = splitMixedEventSelection(selection, timeSeries);
    std::size_t result = 0;

    for (const auto lane : {lanes.ticker, lanes.stream, lanes.history})
        if (static_cast<unsigned>(lane))
            result = core::detail::recordByteSum(result, one);

    return result;
}

std::size_t typedRegistrationBytes(EventSelection selection, bool mixed, bool timeSeries) {
    auto bytes = typedReceiverBytes(selection, mixed, timeSeries);
    std::size_t holders = 1;

    if (mixed) {
        const auto lanes = splitMixedEventSelection(selection, timeSeries);

        for (const auto lane : {lanes.ticker, lanes.stream, lanes.history})
            if (static_cast<bool>(lane))
                ++holders;
    }

    return core::detail::recordByteSum(bytes, holders * sizeof(NativeSubscription));
}

client::detail::ReceiverGrants grantTypedRegistration(const RuntimeControl &control,
                                                      const ReceivingConsumerBytes &limits, EventSelection selection,
                                                      bool mixed, bool timeSeries) {
    if (typedRegistrationBytes(selection, mixed, timeSeries) > limits.callbackBytes)
        refuseRegistrationBytes(ReceivingResourceDomain::CALLBACK_DELIVERY,
                                core::detail::RecordBlockError::CAPACITY_EXCEEDED);

    return grantReceiverGeneration(control.callbackBytes, control.retainedBytes, limits, false,
                                   control.callbackBytes->fixedBytes.load(std::memory_order_relaxed));
}

RuntimeImpl::RuntimeImpl(transport::RuntimeBootstrap owner, RuntimeOptions options)
    : RuntimeImpl(acquireOwnedBootstrap(owner), std::move(options)) {
    // The parameter owns SDK state until all fallible delegated storage has succeeded.
    ownedBootstrap.emplace(std::move(owner));
}

RuntimeImpl::RuntimeImpl(transport::detail::BootstrapLease bootstrap, RuntimeOptions options)
    : bootstrap(std::move(bootstrap)), options(std::move(options)), control(std::make_shared<RuntimeControl>()) {
    control->callbackBytes = std::make_shared<RuntimeCallbackBytes>(this->options.maximumCallbackBytes,
                                                                    this->options.maximumEndpoints *
                                                                        this->options.maximumSubscriptionsPerEndpoint,
                                                                    this->options.maximumCustomCallbackSubscriptions);

    control->retainedBytes = core::detail::RecordByteBudget(
                                 this->options.maximumRetainedBytes.value_or(DEFAULT_RECEIVING_RUNTIME_RETAINED_BYTES))
                                 .state();

    control->owner = std::this_thread::get_id();
    control->endpoints.resize(this->options.maximumEndpoints);
    control->changes = std::make_shared<SubscriptionChangeDomain>();
    control->changes->ports.resize(this->options.maximumEndpoints * this->options.maximumSubscriptionsPerEndpoint);
    control->changes->continuations.resize(this->options.maximumSubscriptionChangesPerTurn);
    control->changes->maximumWork = this->options.maximumSubscriptionChangesPerTurn;
    control->changes->remainingWork = control->changes->maximumWork;
    control->runtime = this;
}

RuntimeImpl::~RuntimeImpl() {
    if (std::this_thread::get_id() != control->owner) {
        std::terminate();
    }

    shutdown();
}

void RuntimeImpl::startWorker() {
    if (!worker.joinable()) {
        try {
            worker = std::thread([this] {
                run();
            });
        } catch (const std::system_error &) {
            reject(ErrorCode::RESOURCE_LIMIT, "runtime-thread-start");
        }
    }
}

bool RuntimeImpl::retireInactive(const std::shared_ptr<EndpointPort> &endpoint) {
    requestEndpointClose(endpoint);

    if (std::this_thread::get_id() == control->owner) {
        endpoint->retirementOnMain.store(true, std::memory_order_release);
        endpoint->retirementClaimed.store(true, std::memory_order_release);
        finishInactiveRetirement(endpoint);

        return true;
    }

    return retireEndpoint(endpoint, CloseResult{true});
}

void RuntimeImpl::shutdown() {
    if (std::this_thread::get_id() != control->owner) {
        reject(ErrorCode::WRONG_THREAD, "runtime-await-thread");
    }

    if (shutdownInProgress || retirementFrame || subscriptionObserverCallbackActive()) {
        reject(ErrorCode::INVALID_STATE, "runtime-retirement-reentry");
    }

    shutdownInProgress = true;

    struct ShutdownGuard {
        bool &active;

        ~ShutdownGuard() {
            active = false;
        }
    } shutdownGuard{shutdownInProgress};

    {
        std::lock_guard gate(control->mutex);
        control->stopping = true;

        for (const auto &endpoint : control->endpoints) {
            if (endpoint) {
                requestEndpointClose(endpoint);
            }
        }

        ++control->wakeSequence;
    }

    control->condition.notify_one();

    if (worker.joinable()) {
        worker.join();
    } else {
        for (const auto &endpoint : control->endpoints) {
            if (endpoint && !endpoint->retired.load(std::memory_order_acquire)) {
                retireInactive(endpoint);
            }
        }
    }

    {
        std::lock_guard gate(control->mutex);
        control->runtime = nullptr;
    }
}

void RuntimeImpl::run() noexcept {
    std::vector<NativeEndpointOwner> native;
    LatestEventOwnerScope latestOwner(*control, native);

    try {
        native.resize(options.maximumEndpoints);
        std::vector<std::shared_ptr<EndpointPort>> endpoints(options.maximumEndpoints);

        while (true) {
            std::uint64_t observedWake = 0;
            bool stopping = false;
            {
                std::lock_guard gate(control->mutex);
                observedWake = control->wakeSequence;
                stopping = control->stopping;
                std::ranges::copy(control->endpoints, endpoints.begin());
            }

            auto nextWake = std::chrono::steady_clock::time_point::max();

            for (std::size_t index = 0; index < endpoints.size(); ++index) {
                const auto &port = endpoints[index];

                if (!port || port->retired.load(std::memory_order_acquire)) {
                    continue;
                }

                if (port->retirementClaimed.load(std::memory_order_acquire) &&
                    port->retirementOnMain.load(std::memory_order_acquire)) {
                    continue;
                }

                if (stopping) {
                    requestEndpointClose(port);
                }

                bool connectRequested = false;
                std::shared_ptr<LatestEventRead> latestRead;
                std::shared_ptr<LatestEventRequestBatch> latestRequest;
                std::shared_ptr<HistorySnapshotOperation> historyRead;
                std::size_t historyRequestSlots;
                {
                    std::lock_guard lock(port->mutex);
                    connectRequested = port->connectRequested && port->connectionIntent;
                    latestRead = port->latestRead;
                    latestRequest = port->latestEventRequest;
                    historyRead = port->historySnapshotRead;
                    historyRequestSlots = port->historySnapshotRequests.size();
                }

                if (latestRead)
                    completeLatestRead(*port, native[index].get(), latestRead);

                if (latestRequest) {
                    const auto requestWake = serviceLatestRequestBatch(*port, native[index].get(), latestRequest, [&] {
                        std::vector<SubscriptionSelector> selectors;
                        selectors.reserve(latestRequest->pending.size());

                        for (const auto index : latestRequest->pending)
                            selectors.push_back(SubscriptionSelector::plain(latestRequest->requests[index]->symbol));

                        if (!latestRequest->demand) {
                            Feed feed(port);
                            latestRequest->demand = feed.createSubscriptionPort(latestRequest->requests.front()->type);
                        }

                        mutateSelectors(latestRequest->demand, selectors, SymbolMutation::REPLACE);
                    });
                    nextWake = std::min(nextWake, requestWake);
                }

                if (historyRead) {
                    nextWake = std::min(nextWake, serviceHistorySnapshot(*port, native[index].get(), historyRead, [] {
                                        }));
                }

                for (std::size_t slot = 0; slot < historyRequestSlots; ++slot) {
                    std::shared_ptr<HistorySnapshotOperation> historyRequest;
                    {
                        std::lock_guard lock(port->mutex);
                        historyRequest = port->historySnapshotRequests[slot];
                    }

                    if (!historyRequest)
                        continue;

                    const auto historyWake = serviceHistorySnapshot(*port, native[index].get(), historyRequest, [&] {
                        const auto &request = *historyRequest;
                        const events::IndexedEventSource source(request.sourceId, std::nullopt);
                        auto selector = request.timeSeriesRange
                                            ? SubscriptionSelector::timeSeries(
                                                  request.symbol, request.timeSeriesRange->subscriptionFromTime)
                                            : SubscriptionSelector::indexed(request.symbol, source);
                        Feed feed(port);
                        auto &demand = historyRequest->demand;
                        demand = feed.createSubscriptionPort(std::span(&request.type, 1), false, false, true);
                        validateSelector(*demand, selector.kind(), selector.sourceId().value_or(0),
                                         selector.eventSymbol(), SymbolMutation::REPLACE);
                        std::vector<SubscriptionSelector> desired;
                        desired.push_back(std::move(selector));
                        SubscriptionObserverAdmission admission(demand->changes);
                        std::lock_guard lock(demand->mutex);
                        requireOpen(*demand);
                        // No application observer is attached to this private registration.
                        commitSubscriptionDesiredLocked(*demand, std::move(desired), std::nullopt);
                    });
                    nextWake = std::min(nextWake, historyWake);
                }

                // Capture admission before draining its notification: a concurrent later connect must wait
                // for the next turn instead of activating ahead of its deferred CONNECTING selection.
                if (!notifyConnecting(port)) {
                    // A producer refill yields to other endpoints, but finite remaining debt still needs owner work.
                    nextWake = std::min(nextWake, std::chrono::steady_clock::now() + port->options.pollInterval);

                    continue;
                }

                bool failedThisTurn = false;

                try {
                    if (!native[index]) {
                        if (port->closeRequested.load(std::memory_order_acquire)) {
                            if (!retireInactive(port)) {
                                nextWake =
                                    std::min(nextWake, std::chrono::steady_clock::now() + port->options.pollInterval);
                            }

                            continue;
                        }

                        bool hasDormantTransition;
                        {
                            std::lock_guard lock(port->mutex);
                            hasDormantTransition = port->onDemandTransition.has_value();
                        }

                        if (hasDormantTransition) {
                            completeOnDemandTransition(port);
                            port->stateCondition.notify_all();
                            nextWake = std::min(nextWake, std::chrono::steady_clock::now());

                            continue;
                        }

                        if (!connectRequested) {
                            // Close individual never-activated subscriptions without opening a queue.
                            for (std::size_t slot = 0; slot < port->subscriptions.size(); ++slot) {
                                std::shared_ptr<SubscriptionPort> subscription;
                                {
                                    std::lock_guard lock(port->mutex);
                                    subscription = port->subscriptions[slot];
                                }

                                if (subscription && subscription->closeRequested.load(std::memory_order_acquire) &&
                                    !subscription->retired.load(std::memory_order_acquire)) {
                                    retireSubscription(subscription);
                                }
                            }

                            continue;
                        }

                        native[index] = activate(bootstrap, port);
                        std::lock_guard lock(port->mutex);
                        port->receivingPolicyApplied = true;
                    }

                    auto work = native[index]->profile.turnWork;
                    auto submitWork = native[index]->profile.submitWork;

                    if (native[index]->tickerProfile) {
                        for (const auto *profile : {&*native[index]->tickerProfile, &*native[index]->streamProfile}) {
                            const auto lane = profile->submitWork;
                            const auto addWork = [](std::size_t a, std::size_t b) {
                                return a + std::min(b, std::numeric_limits<std::size_t>::max() - a);
                            };
                            submitWork.visits = addWork(submitWork.visits, lane.visits);
                            submitWork.textUnits = addWork(submitWork.textUnits, lane.textUnits);
                            submitWork.bytes = addWork(submitWork.bytes, lane.bytes);
                        }
                    }

                    auto observationWork = native[index]->profile.historyObservationWork;
                    bool retired = false;

                    for (std::size_t poll = 0; poll < MAXIMUM_RECOVERY_POLLS_PER_TURN; ++poll) {
                        const auto progress = progressEndpoint(*native[index], work, submitWork, poll == 0);

                        if (progress == EndpointProgress::RETIRED) {
                            retireNative(native[index]);
                            retired = true;

                            break;
                        }

                        if (progress == EndpointProgress::HANDOVER) {
                            for (const auto &subscription : native[index]->subscriptions) {
                                if (subscription)
                                    subscription->port->statistics->update([](auto &value) {
                                        value.sourceEpoch.reset();
                                    });
                            }

                            native[index].reset();
                            completeOnDemandTransition(port);
                            port->stateCondition.notify_all();
                            nextWake = std::min(nextWake, std::chrono::steady_clock::now());
                            retired = true;

                            break;
                        }

                        if (progress == EndpointProgress::TURN_EXHAUSTED) {
                            // Ready local work resumes in a fresh fair turn without a timer-cadence delay.
                            nextWake = std::min(nextWake, std::chrono::steady_clock::now());
                            break;
                        }
                    }

                    if (retired) {
                        continue;
                    }

                    if (native[index]->profile.family == core::SubscriptionFamily::HISTORY) {
                        for (const auto &logical : native[index]->subscriptions) {
                            if (!logical || logical->openingMixed || logical->stopping)
                                continue;

                            const auto *subscription =
                                native[index]->tickerProfile ? logical->lanes[2].get() : logical.get();

                            if (!subscription)
                                continue;

                            if (native[index]->tape) {
                                if (native[index]->tape->source) {
                                    publishTapeHistorySnapshot(native[index]->tape->queue,
                                                               native[index]->appliedRevision, subscription->handle,
                                                               subscription->port, observationWork);
                                }
                            } else {
                                publishHistorySnapshot(*native[index]->recovery, subscription->handle,
                                                       subscription->port, observationWork);
                            }
                        }
                    }

                    const auto now = std::chrono::steady_clock::now();
                    auto wakeAt = now + port->options.pollInterval;

                    if (native[index]->recovery) {
                        if (const auto hint = native[index]->recovery->nextWake()) {
                            wakeAt = std::min(wakeAt, *hint);
                        }
                    } else if (native[index]->tape) {
                        wakeAt = tapeWakeAt(*native[index], now, wakeAt);
                    } else {
                        const auto &replay = *native[index]->onDemand;
                        wakeAt = std::min(wakeAt, replay.source.nextWake(now));
                        {
                            std::lock_guard lock(port->mutex);

                            if (port->onDemandTransition && !port->closeRequested.load(std::memory_order_acquire))
                                wakeAt = std::min(wakeAt, port->onDemandTransition->deadline);
                        }
                        const auto deadline = port->closeDeadline.load(std::memory_order_acquire);

                        if (deadline && !replay.deadlineExpired)
                            wakeAt = std::min(wakeAt, std::chrono::steady_clock::time_point{
                                                          std::chrono::steady_clock::duration{deadline}});
                    }

                    nextWake = std::min(nextWake, wakeAt);
                } catch (const Error &failure) {
                    const auto &diagnostic = failure.diagnostic();

                    // An unpublished attempt can release its partial owners and retry the same connection intent.
                    if (!native[index] && diagnostic.receivingResource &&
                        diagnostic.receivingResource->cause == ReceivingResourceCause::OCCUPIED) {
                        nextWake = std::min(nextWake, std::chrono::steady_clock::now() + port->options.pollInterval);

                        continue;
                    }

                    failEndpoint(port, failure.diagnostic());
                    failedThisTurn = true;
                } catch (const std::bad_alloc &) {
                    failEndpoint(port, {ErrorCode::ALLOCATION_FAILURE, "endpoint-worker"});
                    failedThisTurn = true;
                } catch (...) {
                    failEndpoint(port, {ErrorCode::RESOURCE_LIMIT, "endpoint-worker"});
                    failedThisTurn = true;
                }

                if (failedThisTurn) {
                    if (native[index]) {
                        retireNative(native[index]);
                    } else {
                        retireEndpoint(port, {});
                    }
                }
            }

            const auto allRetired = std::ranges::all_of(endpoints, [](const auto &port) {
                return !port || port->retired.load(std::memory_order_acquire);
            });

            if (stopping && allRetired) {
                break;
            }

            std::unique_lock gate(control->mutex);
            const auto changed = [&] {
                return control->wakeSequence != observedWake || (control->stopping && !stopping);
            };

            if (nextWake == std::chrono::steady_clock::time_point::max()) {
                control->condition.wait(gate, changed);
            } else {
                control->condition.wait_until(gate, nextWake, changed);
            }
        }
    } catch (...) {
        {
            std::lock_guard gate(control->mutex);
            control->stopping = true;
        }

        // Even worker infrastructure allocation failure cannot move native destruction to a producer.
        for (auto &endpoint : native) {
            if (endpoint) {
                failEndpoint(endpoint->port, {ErrorCode::ALLOCATION_FAILURE, "runtime-worker"});
                retireNative(endpoint);
            }
        }

        while (true) {
            std::uint64_t observedWake = 0;
            {
                std::lock_guard gate(control->mutex);
                observedWake = control->wakeSequence;
            }

            bool complete = true;

            // Sweep every worker-owned port before waiting: an A capture destructor may legitimately
            // await distinct endpoint B. Waiting on A first would prevent B from ever retiring.
            for (const auto &endpoint : control->endpoints) {
                if (endpoint && !endpoint->retired.load(std::memory_order_acquire) &&
                    !endpoint->retirementOnMain.load(std::memory_order_acquire)) {
                    failEndpoint(endpoint, {ErrorCode::ALLOCATION_FAILURE, "runtime-worker"});
                    complete = retireEndpoint(endpoint, {}) && complete;
                }
            }

            if (complete) {
                break;
            }

            std::unique_lock gate(control->mutex);
            control->condition.wait(gate, [&] {
                return control->wakeSequence != observedWake;
            });
        }
    }
}

bool historySnapshotDone(const std::shared_ptr<HistorySnapshotOperation> &operation) noexcept {
    if (!operation)
        return true;

    bool done;
    bool expired;
    {
        std::lock_guard lock(operation->mutex);
        expired = expireHistorySnapshot(*operation);
        done = operation->done;
    }

    if (expired)
        wake(operation->control);

    return done;
}

bool cancelHistorySnapshot(const std::shared_ptr<HistorySnapshotOperation> &operation) noexcept {
    if (!operation)
        return false;

    bool expired;
    bool cancelled;
    {
        std::lock_guard lock(operation->mutex);
        expired = expireHistorySnapshot(*operation);
        cancelled = finishHistorySnapshot(*operation, {ErrorCode::REQUEST_CANCELLED, "history-snapshot-cancelled"});
    }

    if (expired || cancelled)
        wake(operation->control);

    return cancelled;
}

HistorySnapshot<RegisteredEvent> awaitHistorySnapshot(const std::shared_ptr<HistorySnapshotOperation> &operation) {
    return producerAction([&] {
        if (!operation)
            reject(ErrorCode::INVALID_STATE, "history-snapshot-handle");

        std::unique_lock lock(operation->mutex);
        bool expired = expireHistorySnapshot(*operation);

        if (!operation->done) {
            const auto control = operation->control.lock();

            if (control && latestEventOwner.control == control.get())
                reject(ErrorCode::WRONG_THREAD, "history-snapshot-owner-wait");

            if (!operation->condition.wait_until(lock, operation->deadline, [&] {
                    return operation->done;
                }))
                expired = expireHistorySnapshot(*operation);
        }

        const auto failure = operation->failure;
        lock.unlock();

        if (expired)
            wake(operation->control);

        if (failure.code != ErrorCode::NONE)
            throw Error(failure);

        return operation->result;
    });
}

std::u16string_view latestEventRequestSymbol(const std::shared_ptr<LatestEventRequestState> &request) noexcept {
    return request ? std::u16string_view(request->symbol) : std::u16string_view{};
}

bool latestEventRequestDone(const std::shared_ptr<LatestEventRequestState> &request) noexcept {
    if (!request)
        return true;

    bool expired;
    bool done;
    {
        std::lock_guard lock(request->mutex);
        expired = expireLatestRequest(*request);
        done = request->done;
    }

    if (expired)
        wake(request->control);

    return done;
}

bool cancelLatestEventRequest(const std::shared_ptr<LatestEventRequestState> &request) noexcept {
    if (!request)
        return false;

    bool expired;
    bool cancelled;
    {
        std::lock_guard lock(request->mutex);
        expired = expireLatestRequest(*request);
        cancelled = finishLatestRequest(*request, {ErrorCode::REQUEST_CANCELLED, "latest-event-request-cancelled"});
    }

    if (expired || cancelled)
        wake(request->control);

    return cancelled;
}

RegisteredEvent awaitLatestEventRequest(const std::shared_ptr<LatestEventRequestState> &request) {
    return producerAction([&] {
        if (!request)
            reject(ErrorCode::INVALID_STATE, "latest-event-request-handle");

        std::unique_lock lock(request->mutex);
        bool expired = expireLatestRequest(*request);

        if (!request->done) {
            const auto control = request->control.lock();

            if (control && latestEventOwner.control == control.get())
                reject(ErrorCode::WRONG_THREAD, "latest-event-request-owner-wait");

            if (!request->condition.wait_until(lock, request->deadline, [&] {
                    return request->done;
                }))
                expired = expireLatestRequest(*request);
        }

        const auto failure = request->failure;
        lock.unlock();

        if (expired)
            wake(request->control);

        if (failure.code != ErrorCode::NONE)
            throw Error(failure);

        return *request->result;
    });
}
} // namespace detail

HistorySnapshot<RegisteredEvent>
Feed::readIndexedSnapshot(EventType type, std::u16string_view symbol, std::int32_t sourceId,
                          HistorySnapshotOptions options,
                          std::optional<std::pair<std::int64_t, std::int64_t>> range) const {
    return producerAction([&]() -> HistorySnapshot<RegisteredEvent> {
        detail::validateIndexedSnapshot(*port_, type, symbol, sourceId, options);

        if (range && (!isTimeSeriesEventType(type) || range->first > range->second))
            reject(ErrorCode::INVALID_ARGUMENT, "time-series-range");

        const auto policy =
            range ? std::optional(detail::makeTimeSeriesQueryRange(range->first, range->second)) : std::nullopt;
        const auto control = port_->control.lock();
        std::shared_ptr<detail::HistorySnapshotOperation> operation;
        {
            std::lock_guard lock(port_->mutex);

            if (port_->tape)
                throw Error(TAPE_HISTORY_SNAPSHOT_REFUSAL);

            if (!detail::hasIndexedSnapshotDemand(*port_, type, symbol, sourceId, range.has_value()))
                return {HistorySnapshotState::NOT_SUBSCRIBED, std::nullopt, {}};

            if (!control || detail::latestEventOwner.control == control.get() ||
                port_->state != EndpointState::CONNECTED || !port_->connectionIntent ||
                port_->connectionRevision != port_->activeDeliveryRevision ||
                port_->clearRevision != port_->clearedRevision)
                return {};

            if (policy && policy->empty)
                return {}; // No native witness was captured for a passive mathematical empty range.

            if (port_->historySnapshotRead)
                reject(ErrorCode::RESOURCE_LIMIT, "history-snapshot-read-busy");

            operation = std::make_shared<detail::HistorySnapshotOperation>(
                type, symbol, sourceId, options, true,
                std::chrono::steady_clock::now() + detail::HISTORY_SNAPSHOT_READ_TIMEOUT, control, policy);
            operation->connectionRevision = port_->connectionRevision;
            operation->clearRevision = port_->clearRevision;
            port_->historySnapshotRead = operation;
        }

        wake(port_->control);

        return detail::awaitHistorySnapshot(operation);
    });
}

std::shared_ptr<detail::HistorySnapshotOperation>
Feed::startIndexedSnapshot(EventType type, std::u16string_view symbol, std::int32_t sourceId,
                           std::chrono::steady_clock::time_point deadline, HistorySnapshotOptions options,
                           std::optional<std::pair<std::int64_t, std::int64_t>> range) const {
    return producerAction([&] {
        detail::validateIndexedSnapshot(*port_, type, symbol, sourceId, options);

        if (range && (!isTimeSeriesEventType(type) || range->first > range->second))
            reject(ErrorCode::INVALID_ARGUMENT, "time-series-range");

        const auto policy =
            range ? std::optional(detail::makeTimeSeriesQueryRange(range->first, range->second)) : std::nullopt;
        const auto control = port_->control.lock();

        if (!control)
            reject(ErrorCode::CLOSED, "history-snapshot-closed");

        std::shared_ptr<detail::HistorySnapshotOperation> operation;
        {
            std::lock_guard controlLock(control->mutex);
            std::lock_guard endpointLock(port_->mutex);

            if (port_->tape)
                throw Error(TAPE_HISTORY_SNAPSHOT_REFUSAL);

            if (!control->runtime || control->stopping || port_->closeRequested.load(std::memory_order_acquire) ||
                port_->retired.load(std::memory_order_acquire))
                reject(ErrorCode::CLOSED, "history-snapshot-closed");

            if (port_->state == EndpointState::FAILED && port_->diagnostic.code != ErrorCode::NONE)
                throw Error(port_->diagnostic);

            const auto slot = std::ranges::find_if(port_->historySnapshotRequests, [](const auto &request) {
                return !request;
            });

            if (slot == port_->historySnapshotRequests.end())
                reject(ErrorCode::RESOURCE_LIMIT, "history-snapshot-request-busy");

            operation = std::make_shared<detail::HistorySnapshotOperation>(type, symbol, sourceId, options, false,
                                                                           deadline, control, policy);

            if (expireHistorySnapshot(*operation))
                return operation;

            if (policy && policy->empty) {
                finishHistorySnapshot(*operation, {}, {HistorySnapshotState::COMPLETE, std::nullopt, {}});

                return operation;
            }

            operation->connectionRevision = port_->connectionRevision;
            operation->clearRevision = port_->clearRevision;
            operation->boundToConnection = port_->connectionIntent;
            control->runtime->startWorker();
            *slot = operation;
            ++control->wakeSequence;
        }

        control->condition.notify_one();

        return operation;
    });
}

std::optional<RegisteredEvent> Feed::readLastEvent(EventType type, std::u16string_view symbol,
                                                   bool ifSubscribed) const {
    return producerAction([&]() -> std::optional<RegisteredEvent> {
        const auto kind = static_cast<unsigned>(type);

        if (!(detail::LASTING_EVENT_TYPES & (1U << kind)))
            reject(ErrorCode::UNSUPPORTED_PROFILE, "latest-event-type");

        if ((port_->options.contract != DeliveryContract::TICKER &&
             port_->options.contract != DeliveryContract::MIXED) ||
            symbol.empty())
            return std::nullopt;

        detail::validateLatestSymbol(symbol, port_->limits.maximumSymbolUnits);

        std::shared_ptr<detail::LatestEventRead> request;
        const auto control = port_->control.lock();
        const bool onOwner = control && detail::latestEventOwner.control == control.get();
        {
            std::lock_guard lock(port_->mutex);

            if (!detail::hasLatestDemand(*port_, type, symbol, ifSubscribed))
                return std::nullopt;

            if (!control || !detail::hasEligibleLatestSource(*port_)) {
                if (ifSubscribed)
                    return detail::defaultLatest(type, symbol);

                return std::nullopt;
            }

            if (!onOwner) {
                if (port_->latestRead)
                    reject(ErrorCode::RESOURCE_LIMIT, "latest-event-read-busy");

                request =
                    std::make_shared<detail::LatestEventRead>(type, symbol, ifSubscribed, port_->connectionRevision);
                port_->latestRead = request;
            }
        }

        if (onOwner) {
            for (const auto &endpoint : *detail::latestEventOwner.endpoints) {
                if (endpoint && endpoint->port.get() == port_.get()) {
                    if (auto result = detail::captureLatest(*endpoint, type, symbol, ifSubscribed))
                        return result;

                    break;
                }
            }
        } else {
            wake(port_->control);
            std::unique_lock lock(request->mutex);

            if (!request->condition.wait_for(lock, detail::LATEST_EVENT_READ_TIMEOUT, [&] {
                    return request->completed;
                })) {
                request->cancelled = true;
                reject(ErrorCode::WORK_LIMIT, "latest-event-read-timeout");
            }

            if (request->failure.code != ErrorCode::NONE)
                throw Error(request->failure);

            if (request->result)
                return std::move(request->result);
        }

        if (ifSubscribed) {
            std::lock_guard lock(port_->mutex);

            if (detail::hasLatestDemand(*port_, type, symbol, true))
                return detail::defaultLatest(type, symbol);
        }

        return std::nullopt;
    });
}

std::optional<RegisteredEvent> Feed::readLastEvent(EventType type, std::string_view symbol) const {
    return producerAction([&] {
        if (symbol.empty())
            return readLastEvent(type, std::u16string_view{}, true);

        return readLastEvent(type, exactSymbol(symbol, port_->limits.maximumSymbolUnits), true);
    });
}

std::shared_ptr<detail::LatestEventRequestState>
Feed::startLatestEventRequest(EventType type, std::u16string_view symbol,
                              std::chrono::steady_clock::time_point deadline) const {
    return producerAction([&] {
        const auto kind = static_cast<unsigned>(type);

        if ((port_->options.contract != DeliveryContract::TICKER &&
             port_->options.contract != DeliveryContract::MIXED) ||
            !(detail::LASTING_EVENT_TYPES & (1U << kind)))
            reject(ErrorCode::UNSUPPORTED_PROFILE, "latest-event-request-type");

        detail::validateLatestSymbol(symbol, port_->limits.maximumSymbolUnits);
        const auto control = port_->control.lock();

        if (!control)
            reject(ErrorCode::CLOSED, "latest-event-request-closed");

        auto request = std::make_shared<detail::LatestEventRequestState>(type, symbol, deadline, control);
        admitLatestEventRequests({request});

        return request;
    });
}

std::shared_ptr<detail::LatestEventRequestState>
Feed::startLatestEventRequest(EventType type, std::string_view symbol,
                              std::chrono::steady_clock::time_point deadline) const {
    return producerAction([&] {
        return startLatestEventRequest(type, exactSymbol(symbol, port_->limits.maximumSymbolUnits), deadline);
    });
}

namespace {
/** Validate and own every raw argument before any group slot or worker admission. */
template <class Symbol, class Convert>
std::vector<std::shared_ptr<detail::LatestEventRequestState>>
prepareLatestRequestGroup(const detail::EndpointPort &port, EventType type, std::span<const Symbol> symbols,
                          std::chrono::steady_clock::time_point deadline, Convert convert) {
    return producerAction([&] {
        std::vector<std::shared_ptr<detail::LatestEventRequestState>> requests;

        if (symbols.empty())
            return requests;

        if (symbols.size() > port.limits.maximumSymbolsPerSubscription)
            reject(ErrorCode::RESOURCE_LIMIT, "latest-event-request-symbol-count");

        const auto kind = static_cast<unsigned>(type);
        const auto selection = static_cast<detail::EventSelection>(1U << kind);

        if ((port.options.contract != DeliveryContract::TICKER && port.options.contract != DeliveryContract::MIXED) ||
            !(detail::LASTING_EVENT_TYPES & (1U << kind)))
            reject(ErrorCode::UNSUPPORTED_PROFILE, "latest-event-request-type");

        const auto control = port.control.lock();

        if (!control)
            reject(ErrorCode::CLOSED, "latest-event-request-closed");

        const auto catalog = port.receivingBytes ? port.receivingBytes->profile->catalog(DeliveryContract::TICKER)
                                                 : detail::ReceivingCatalogOwner{};

        if (port.receivingBytes && !catalog)
            reject(ErrorCode::UNSUPPORTED_PROFILE, "latest-event-request-type");

        const auto *registry = catalog                      ? &catalog->source->registry
                               : port.options.eventRegistry ? &*port.options.eventRegistry
                                                            : nullptr;

        if (registry && std::ranges::none_of(registry->registrations(), [&](const auto &registration) {
                return registration.type == type && registration.projection == events::EventProjection::NATIVE;
            }))
            reject(ErrorCode::UNSUPPORTED_PROFILE, "latest-event-request-type");

        std::optional<events::PreparedCandleRoutes> ownedCandleRoutes;
        const events::PreparedCandleRoutes *candleRoutes = nullptr;

        if (type == EventType::CANDLE) {
            if (catalog) {
                candleRoutes = catalog->candle ? &*catalog->candle : nullptr;
            } else {
                auto options = port.options;

                if (options.contract == DeliveryContract::MIXED)
                    options.contract = DeliveryContract::TICKER;

                ownedCandleRoutes = detail::prepareReceivingCandleRoutes(options, port.limits.maximumSymbolUnits);
                candleRoutes = ownedCandleRoutes ? &*ownedCandleRoutes : nullptr;
            }

            if (!candleRoutes)
                reject(ErrorCode::UNSUPPORTED_PROFILE, "latest-event-request-type");
        }

        requests.reserve(symbols.size());

        for (const auto &input : symbols) {
            const auto symbol = convert(input);
            detail::validateLatestSymbol(symbol, port.limits.maximumSymbolUnits);

            if (catalog) {
                if (!detail::receivingByteSymbolRepresentable(*catalog, selection, symbol))
                    reject(ErrorCode::INVALID_ARGUMENT, "subscription-symbol-representation");
            } else {
                detail::validateReceivingSymbol(registry, selection, symbol);
            }

            if (candleRoutes)
                static_cast<void>(detail::resolveReceivingCandle(*candleRoutes, symbol));

            requests.push_back(std::make_shared<detail::LatestEventRequestState>(type, symbol, deadline, control));
        }

        return requests;
    });
}
} // namespace

std::vector<std::shared_ptr<detail::LatestEventRequestState>>
Feed::prepareLatestEventRequests(EventType type, std::span<const std::u16string_view> symbols,
                                 std::chrono::steady_clock::time_point deadline) const {
    return prepareLatestRequestGroup(*port_, type, symbols, deadline, [](auto symbol) {
        return symbol;
    });
}

std::vector<std::shared_ptr<detail::LatestEventRequestState>>
Feed::prepareLatestEventRequests(EventType type, std::span<const std::string_view> symbols,
                                 std::chrono::steady_clock::time_point deadline) const {
    return prepareLatestRequestGroup(*port_, type, symbols, deadline, [&](auto symbol) {
        return exactSymbol(symbol, port_->limits.maximumSymbolUnits);
    });
}

std::vector<std::shared_ptr<detail::LatestEventRequestState>>
Feed::prepareLatestEventRequests(EventType type, std::span<const events::CandleSymbol> symbols,
                                 std::chrono::steady_clock::time_point deadline) const {
    return prepareLatestRequestGroup(*port_, type, symbols, deadline, [](const auto &symbol) {
        return symbol.getSymbol().value_or(std::u16string_view{});
    });
}

void Feed::admitLatestEventRequests(
    const std::vector<std::shared_ptr<detail::LatestEventRequestState>> &requests) const {
    if (requests.empty())
        return;

    producerAction([&] {
        const auto control = port_->control.lock();

        if (!control)
            reject(ErrorCode::CLOSED, "latest-event-request-closed");

        auto batch = std::make_shared<detail::LatestEventRequestBatch>(requests);
        {
            std::lock_guard gate(control->mutex);
            std::lock_guard lock(port_->mutex);

            if (port_->tape)
                throw Error(TAPE_LATEST_REQUEST_REFUSAL);

            if (port_->onDemand || port_->onDemandTransition || (port_->onDemandPlayback && port_->address.empty()))
                reject(ErrorCode::UNSUPPORTED_PROFILE, "ondemand-latest-request");

            if (!control->runtime || control->stopping || port_->retired.load(std::memory_order_acquire) ||
                port_->closeRequested.load(std::memory_order_acquire))
                reject(ErrorCode::CLOSED, "latest-event-request-closed");

            if (port_->state == EndpointState::FAILED && port_->diagnostic.code != ErrorCode::NONE)
                throw Error(port_->diagnostic);

            if (port_->latestEventRequest)
                reject(ErrorCode::RESOURCE_LIMIT, "latest-event-request-busy");

            if (std::chrono::steady_clock::now() >= requests.front()->deadline) {
                for (const auto &request : requests)
                    expireLatestRequest(*request);

                return;
            }

            for (const auto &request : requests) {
                request->connectionRevision = port_->connectionRevision;
                request->clearRevision = port_->clearRevision;
                request->boundToSource = port_->connectionIntent;
            }

            control->runtime->startWorker();
            port_->latestEventRequest = std::move(batch);
            ++control->wakeSequence;
        }
        control->condition.notify_one();
    });
}

namespace {
/** Validate and snapshot caller settings before publishing any runtime.
 * @param options Explicit finite settings, including optional DNS server input.
 * @return Validated owning settings with a bounded resolver snapshot; throws Error on refusal.
 */
RuntimeOptions prepareRuntimeOptions(RuntimeOptions options) {
    if (options.maximumRetainedBytes && !*options.maximumRetainedBytes)
        reject(ErrorCode::INVALID_ARGUMENT, "runtime-retained-bytes");

    if (!options.maximumEndpoints || !options.maximumSubscriptionsPerEndpoint ||
        !options.maximumSymbolsPerSubscription || !options.maximumListenersPerSubscription ||
        !options.maximumStateListenersPerEndpoint || !options.maximumStateListenersPerSubscription ||
        !options.maximumSymbolUnits || options.maximumSymbolUnits > 128 ||
        !options.maximumEventTypeArgumentsPerSubscription || !options.maximumPendingStateChangesPerEndpoint ||
        !options.maximumChangeListenersPerSubscription || !options.maximumPendingSubscriptionChanges ||
        !options.maximumSubscriptionChangesPerTurn || options.dnsServers.size() > 4 || options.dnsPort == 0) {
        reject(ErrorCode::INVALID_ARGUMENT, "runtime-options");
    }

    if (options.maximumEndpoints > std::numeric_limits<std::size_t>::max() / options.maximumSubscriptionsPerEndpoint /
                                       sizeof(std::weak_ptr<detail::SubscriptionPort>) ||
        options.maximumSubscriptionChangesPerTurn >
            std::numeric_limits<std::size_t>::max() / sizeof(detail::SubscriptionContinuation) ||
        options.maximumPendingSubscriptionChanges >
            std::numeric_limits<std::size_t>::max() / sizeof(detail::SubscriptionChangePhase) ||
        options.maximumChangeListenersPerSubscription >
            std::numeric_limits<std::size_t>::max() / sizeof(detail::SubscriptionClosedSelection)) {
        reject(ErrorCode::RESOURCE_LIMIT, "runtime-change-storage");
    }

    const auto observerPorts = options.maximumEndpoints * options.maximumSubscriptionsPerEndpoint;

    if (options.maximumChangeListenersPerSubscription >
        (std::numeric_limits<std::size_t>::max() - options.maximumSubscriptionChangesPerTurn) / observerPorts) {
        reject(ErrorCode::RESOURCE_LIMIT, "runtime-change-leases");
    }

    constexpr std::size_t FRONTEND_SELECTOR_BANKS = 4; // Old, parsed, candidate and one conversion/retirement bank.
    const auto selectorBytes = sizeof(SubscriptionSelector) + (options.maximumSymbolUnits + 1) * sizeof(char16_t);

    constexpr std::size_t SELECTOR_BANKS_PER_CHANGE_FRAME = 3; // Snapshot, removed and added identities.
    constexpr std::size_t PREPARING_CHANGE_FRAMES = 2;         // Current retained snapshot and one complete candidate.
    const auto maximum = std::numeric_limits<std::size_t>::max();

    if (options.maximumPendingSubscriptionChanges >
        maximum - PREPARING_CHANGE_FRAMES - options.maximumChangeListenersPerSubscription) {
        reject(ErrorCode::RESOURCE_LIMIT, "runtime-change-snapshots");
    }

    const auto frames = options.maximumPendingSubscriptionChanges + options.maximumChangeListenersPerSubscription +
                        PREPARING_CHANGE_FRAMES;

    if (frames > (maximum - FRONTEND_SELECTOR_BANKS) / SELECTOR_BANKS_PER_CHANGE_FRAME) {
        reject(ErrorCode::RESOURCE_LIMIT, "runtime-change-snapshots");
    }

    const auto selectorBanks = FRONTEND_SELECTOR_BANKS + frames * SELECTOR_BANKS_PER_CHANGE_FRAME;

    if (options.maximumSymbolsPerSubscription > maximum / selectorBytes / selectorBanks) {
        reject(ErrorCode::RESOURCE_LIMIT, "runtime-selector-storage");
    }

    if (options.dnsServers.empty()) {
        auto discovered = detail::discoverSystemDnsServers();

        if (!discovered) {
            throw Error(discovered.error());
        }

        options.dnsServers = std::move(*discovered);
    }

    for (const auto &server : options.dnsServers) {
        if (std::ranges::all_of(server.address, [](auto value) {
                return value == 0;
            })) {
            reject(ErrorCode::DNS_CONFIGURATION, "runtime-dns");
        }
    }

    return options;
}
} // namespace

ApiRuntime::ApiRuntime(RuntimeOptions options) {
    producerAction([&] {
        options = prepareRuntimeOptions(std::move(options));

        auto bootstrap = transport::RuntimeBootstrap::create();

        if (!bootstrap) {
            throw Error({ErrorCode::BOOTSTRAP_FAILURE, bootstrap.error().stage, bootstrap.error().nativeCode,
                         static_cast<std::uint32_t>(bootstrap.error().error)});
        }

        impl_ = std::make_unique<detail::RuntimeImpl>(std::move(*bootstrap), std::move(options));
    });
}

ApiRuntime::ApiRuntime(transport::RuntimeBootstrap &bootstrap, RuntimeOptions options) {
    producerAction([&] {
        auto lease = transport::detail::BootstrapLease::acquireForRuntime(bootstrap);

        if (!lease) {
            const auto code = lease.error().error == transport::TcpError::WRONG_THREAD ? ErrorCode::WRONG_THREAD
                              : lease.error().error == transport::TcpError::RESOURCE_LIMIT
                                  ? ErrorCode::RESOURCE_LIMIT
                                  : ErrorCode::INVALID_ARGUMENT;
            throw Error(
                {code, lease.error().stage, lease.error().nativeCode, static_cast<std::uint32_t>(lease.error().error)});
        }

        options = prepareRuntimeOptions(std::move(options));
        impl_ = std::make_unique<detail::RuntimeImpl>(std::move(*lease), std::move(options));
    });
}

ApiRuntime::~ApiRuntime() = default;

std::shared_ptr<Endpoint> ApiRuntime::createEndpoint(EndpointOptions options) {
    return createEndpoint(EndpointConfiguration::create(options));
}

std::shared_ptr<Endpoint> ApiRuntime::createEndpoint(const EndpointConfiguration &configuration) {
    return producerAction([&] {
        auto options = configuration.options();
        const auto resolved = detail::resolveReceivingPolicy(impl_->options, options);

        if (!resolved) {
            throw Error(resolved.error());
        }

        options.receivingResourcePolicy = resolved->policy;
        const auto *bytePolicy = options.receivingResourcePolicy
                                     ? std::get_if<ReceivingByteResourcePolicy>(&*options.receivingResourcePolicy)
                                     : nullptr;

        if (bytePolicy) {
            const auto &runtime = impl_->options;

            if (bytePolicy->consumer.retainedBytes > impl_->control->retainedBytes->capacity)
                reject(ErrorCode::RESOURCE_LIMIT, "receiving-byte-retained-grant");

            if (bytePolicy->consumer.callbackBytes > runtime.maximumCallbackBytes)
                reject(ErrorCode::RESOURCE_LIMIT, "receiving-byte-callback-grant");

            // Retained and callback grants are validated before source activation.
        }

        const auto control = impl_->control;
        auto port = std::make_shared<detail::EndpointPort>();
        port->statistics.ownerIdentity = std::make_shared<const std::byte>();
        port->statistics.observedAt = std::chrono::steady_clock::now();
        port->control = control;
        port->owner = control->owner;
        port->limits = impl_->options;
        port->options = options;
        port->receivingPolicyDefault = resolved->defaultSelected;

        if (bytePolicy) {
            auto bytes = detail::prepareEndpointReceivingBytes(impl_->options, options,
                                                               detail::nativeReceivingInputBytes(impl_->options));

            if (!bytes)
                detail::refuseByteCatalog(bytes.error(), "receiving-byte-endpoint");

            port->receivingBytes = std::move(*bytes);
        }

        if (bytePolicy)
            port->desiredBytes = core::detail::RecordByteBudget(bytePolicy->desiredSubscriptionBytes).state();

        if (options.tls)
            markTlsProtocolCounters(port->statistics.connection);

        port->configuration = configuration;
        port->requestedAggregationPeriod = options.requestedAggregationPeriod;
        port->stateListeners = makeStateListeners(port, impl_->options.maximumStateListenersPerEndpoint);
        port->subscriptions.resize(impl_->options.maximumSubscriptionsPerEndpoint);

        if (options.contract == DeliveryContract::HISTORY || options.contract == DeliveryContract::MIXED)
            port->historySnapshotRequests.resize(impl_->options.maximumSubscriptionsPerEndpoint);

        port->stateChanges.resize(impl_->options.maximumPendingStateChangesPerEndpoint);
        auto endpoint = std::shared_ptr<Endpoint>(new Endpoint(port));
        {
            std::lock_guard gate(control->mutex);

            if (control->stopping || !control->runtime) {
                reject(ErrorCode::CLOSED, "runtime-closed");
            }

            const auto free = std::ranges::find_if(control->endpoints, [](const auto &item) {
                return !item || item->retired.load(std::memory_order_acquire);
            });

            if (free == control->endpoints.end()) {
                reject(ErrorCode::RESOURCE_LIMIT, "runtime-endpoint-count");
            }

            *free = std::move(port);
            ++control->wakeSequence;
        }

        control->condition.notify_one();

        return endpoint;
    });
}

void ApiRuntime::closeAndAwaitTermination() {
    impl_->shutdown();
}

namespace {
// This flag may be read by callback captures destroyed during static runtime teardown.
constinit std::atomic<bool> defaultEndpointRuntimeStopping{false};

/** Main-thread owner of the process-default endpoint runtime. */
struct DefaultEndpointRuntime {
    const std::thread::id owner = std::this_thread::get_id();
    ApiRuntime runtime;

    ~DefaultEndpointRuntime() {
        defaultEndpointRuntimeStopping.store(true, std::memory_order_release);
    }
};
} // namespace

std::shared_ptr<Endpoint> Endpoint::create(EndpointOptions options) {
    return producerAction([&] {
        if (defaultEndpointRuntimeStopping.load(std::memory_order_acquire)) {
            reject(ErrorCode::CLOSED, "default-endpoint-runtime-stopping");
        }

        static DefaultEndpointRuntime context;

        if (context.owner != std::this_thread::get_id()) {
            reject(ErrorCode::WRONG_THREAD, "default-endpoint-create-thread");
        }

        return context.runtime.createEndpoint(std::move(options));
    });
}
} // namespace org::ttldtor::qdcxx::api
