// Copyright (c) 2026 ttldtor.
// SPDX-License-Identifier: BSL-1.0
#include "subscription_observer.hpp"

#include <algorithm>
#include <limits>
#include <utility>

namespace org::ttldtor::qdcxx::api::detail {
namespace {
constexpr std::size_t DATA_CHANNEL = 0;   ///< Existing complete data fanout lifetime.
constexpr std::size_t CHANGE_CHANNEL = 1; ///< Serialized advisory fanout and final capture lifetime.
thread_local std::shared_ptr<SubscriptionChangeDomain> driverRoot; ///< Iterative physical continuation dispatcher.
thread_local std::shared_ptr<SubscriptionChangeDomain> turnRoot;   ///< Finite causal admission root, across runtimes.
thread_local std::shared_ptr<SubscriptionChangeDomain> callbackOwner; ///< Actual currently selected callback owner.
thread_local std::shared_ptr<CallbackSlotPool> callbackPacketPool;
thread_local std::size_t callbackPacketIndex = 0;
thread_local std::uint64_t callbackPacketGeneration = 0;
thread_local std::size_t callbackChannel = CHANGE_CHANNEL; ///< Current source lifetime-fence channel.

/** @param code Static refusal category. @param stage Library-owned diagnostic checkpoint. */
[[noreturn]] void refuse(ErrorCode code, std::string_view stage) {
    throw Error({code, stage});
}

/** @param port Target whose atomic close fences are checked before observer admission. */
void requireObserverOpen(const SubscriptionPort &port) {
    const auto endpoint = port.endpoint.lock();

    if (port.closeRequested.load(std::memory_order_acquire) || port.retired.load(std::memory_order_acquire) ||
        !endpoint || endpoint->closeRequested.load(std::memory_order_acquire) ||
        endpoint->retired.load(std::memory_order_acquire) || port.observers.closing) {
        refuse(ErrorCode::CLOSED, "subscription-change-closed");
    }
}

/** @return Exact selected source callback dependency; no owner is borrowed beyond its lifetime. */
SubscriptionCallbackBarrier callbackBarrier() noexcept {
    if (!callbackOwner) {
        return {};
    }

    return {callbackOwner,       callbackOwner->fences[callbackChannel].epoch.load(std::memory_order_acquire),
            callbackChannel,     callbackPacketPool,
            callbackPacketIndex, callbackPacketGeneration};
}

/** @param barrier Exact source callback lifetime. @return True until that invocation and its captures return. */
bool blocked(const SubscriptionCallbackBarrier &barrier) noexcept {
    if (barrier.packetPool)
        return barrier.packetPool->outstanding(barrier.packetIndex, barrier.packetGeneration);

    const auto owner = barrier.owner.lock();

    return owner && owner->fences[barrier.channel].active.load(std::memory_order_acquire) &&
           owner->fences[barrier.channel].epoch.load(std::memory_order_acquire) == barrier.epoch;
}

/** @param target Locked target. @return Causal root protected by the admission guard. */
SubscriptionChangeDomain &workRoot(SubscriptionChangeDomain &target) noexcept {
    return turnRoot ? *turnRoot : target;
}

/** @param domain Locked domain whose old causal turn can be reset only after every lease has retired. */
void refreshWork(SubscriptionChangeDomain &domain) noexcept {
    if (!domain.dispatching && domain.dataCallbacks == 0 && domain.leases.load(std::memory_order_acquire) == 0) {
        domain.remainingWork = domain.maximumWork;
    }
}

/** @param target Locked target. @param required Complete registration/phase credit cost, never refunded after commit.
 */
void checkWork(SubscriptionChangeDomain &target, std::size_t required) {
    auto &root = workRoot(target);
    refreshWork(root);

    if (&root != &target) {
        refreshWork(target);
    }

    if (required > root.remainingWork || required > target.remainingWork ||
        (driverRoot && required > driverRoot->remainingWork)) {
        refuse(ErrorCode::WORK_LIMIT, "subscription-change-turn");
    }

    if (callbackOwner && callbackOwner->fences[callbackChannel].epoch.load(std::memory_order_acquire) ==
                             std::numeric_limits<std::uint64_t>::max()) {
        refuse(ErrorCode::RESOURCE_LIMIT, "subscription-change-callback-epoch");
    }
}

/** @param target Locked target. @param used Already preflighted complete admission cost. */
void spendWork(SubscriptionChangeDomain &target, std::size_t used) noexcept {
    auto &root = workRoot(target);
    root.remainingWork -= used;

    if (&root != &target) {
        target.remainingWork -= used;
    }

    if (driverRoot && driverRoot.get() != &root && driverRoot.get() != &target) {
        driverRoot->remainingWork -= used;
    }
}

/** @param target Locked target. @return Whether the current callback requires a cross-domain continuation. */
bool needsContinuation(const std::shared_ptr<SubscriptionChangeDomain> &target) noexcept {
    return callbackOwner && turnRoot && target != turnRoot;
}

/** @param root Locked driver. @param target Exact detached domain. @return Existing target reservation. */
auto findTarget(SubscriptionChangeDomain &root, const std::shared_ptr<SubscriptionChangeDomain> &target) {
    return std::ranges::find(root.continuations, target, &SubscriptionContinuation::target);
}

/** @param root Locked driver. @return One unoccupied target/task reservation. */
auto findFreeContinuation(SubscriptionChangeDomain &root) {
    return std::ranges::find_if(root.continuations, [](const auto &slot) {
        return !slot.target && !slot.callback.pool;
    });
}

/** @param target Locked target; the causal root is also held by the admission guard. */
void checkContinuation(const std::shared_ptr<SubscriptionChangeDomain> &target) {
    const auto check = [](SubscriptionChangeDomain &root, const std::shared_ptr<SubscriptionChangeDomain> &next) {
        if (findTarget(root, next) == root.continuations.end() &&
            findFreeContinuation(root) == root.continuations.end()) {
            refuse(ErrorCode::WORK_LIMIT, "subscription-change-continuations");
        }
    };

    if (needsContinuation(target)) {
        check(*turnRoot, target);
    }

    if (callbackOwner && driverRoot && turnRoot != driverRoot) {
        check(*driverRoot, turnRoot);
    }
}

/** @param target Preflighted target; publication cannot allocate or fail. */
void publishContinuation(const std::shared_ptr<SubscriptionChangeDomain> &target) noexcept {
    const auto publish = [](SubscriptionChangeDomain &root, const std::shared_ptr<SubscriptionChangeDomain> &next) {
        if (findTarget(root, next) == root.continuations.end()) {
            findFreeContinuation(root)->target = next;
        }
    };

    if (needsContinuation(target)) {
        publish(*turnRoot, target);
    }

    if (callbackOwner && driverRoot && turnRoot != driverRoot) {
        publish(*driverRoot, turnRoot);
    }
}

/** @param port Protected owner. @param symbols Complete candidate. @param revision Checked next accepted identity.
 * @return Fully owned immutable backing; no callback, native state or caller view is retained.
 */
std::shared_ptr<SubscriptionChangeFrame> frameFor(const SubscriptionPort &port, const DesiredSelectors &symbols,
                                                  std::uint64_t revision, std::optional<std::int64_t> fromTime,
                                                  std::size_t added, std::size_t removed, DesiredCredit &credit) {
    auto frame = credit.control<SubscriptionChangeFrame>();
    frame->ownBytes = desiredObserverBytes(symbols.size(), added, removed, port.eventTypes.size());
    frame->backing = credit.backing(frame->ownBytes - core::detail::recordControlBytes<SubscriptionChangeFrame>());
    frame->snapshot.revision = revision;
    frame->snapshot.fromTime = fromTime;
    frame->snapshot.eventTypes = port.eventTypes;
    frame->snapshot.symbols.reserve(symbols.size());
    frame->added.reserve(added);
    frame->removed.reserve(removed);

    for (const auto &value : symbols)
        frame->snapshot.symbols.push_back(SelectorStorageAccess::share(value));

    if (symbols.bank)
        frame->currentText = symbols.bank->text;

    if (removed && port.symbols.bank)
        frame->removedText = port.symbols.bank->text;

    frame->barrier = callbackBarrier();

    return frame;
}

/** @param port Protected owner. @param kind Phase kind. @param frame Complete immutable backing.
 * @param target Initial-only selection; ordinary fanout selects the current initialized registry.
 */
void appendPhase(SubscriptionPort &port, SubscriptionChangeKind kind,
                 const std::shared_ptr<const SubscriptionChangeFrame> &frame,
                 std::shared_ptr<const ListenerSnapshot> target = {}) noexcept {
    SubscriptionChangePhase phase;
    phase.kind = kind;
    phase.lease = SubscriptionChangeLease(turnRoot ? turnRoot : port.changes);
    phase.frame = frame;
    phase.target = std::move(target);
    auto &observers = port.observers;
    observers.phases[(observers.head + observers.count) % observers.phases.size()] = std::move(phase);
    ++observers.count;
}

/** @param port Protected owner. @param entry Charged observer. @param root Reserved causal root for this terminal
 * phase. */
void reserveTerminal(SubscriptionPort &port, const ListenerEntry &entry,
                     const std::shared_ptr<SubscriptionChangeDomain> &root) noexcept {
    auto &observers = port.observers;
    const auto available = std::ranges::find_if(observers.closed, [](const auto &slot) {
        return slot.listener.id == 0;
    });

    if (available == observers.closed.end()) {
        std::terminate(); // One terminal slot was allocated for each possible charged callable.
    }

    available->listener = entry;
    available->frame = observers.latest;
    available->barrier = callbackBarrier();
    available->lease = SubscriptionChangeLease(root);
}

/** Selected immutable callable/argument leases; all final application release occurs outside locks. */
struct SelectedChange {
    std::shared_ptr<SubscriptionPort> port;
    SubscriptionChangePhase phase;
    ListenerEntry closed{};
    std::shared_ptr<const ListenerSnapshot> listeners;
    bool ordinary = false;
};

/** @param domain Locked target. @param selected Empty output. @return True after selecting one runnable phase. */
bool selectChange(SubscriptionChangeDomain &domain, SelectedChange &selected) noexcept {
    for (const auto &weak : domain.ports) {
        const auto port = weak.lock();

        if (!port) {
            continue;
        }

        auto &observers = port->observers;
        const auto terminal = std::ranges::find_if(observers.closed, [](const auto &slot) {
            return slot.listener.id != 0 && !blocked(slot.barrier);
        });

        if (terminal != observers.closed.end()) {
            selected.port = port;
            selected.closed = std::move(terminal->listener);
            terminal->listener.id = 0;
            selected.phase.kind = SubscriptionChangeKind::CLOSED;
            selected.phase.frame = std::move(terminal->frame);
            selected.phase.lease = std::move(terminal->lease);
            terminal->barrier = {};

            return true;
        }

        if (observers.count == 0 || blocked(observers.phases[observers.head].frame->barrier)) {
            continue;
        }

        selected.port = port;
        selected.phase = std::move(observers.phases[observers.head]);
        selected.listeners = selected.phase.target ? selected.phase.target : observers.listeners;
        selected.ordinary = true;

        if (selected.phase.target) {
            const auto id = selected.phase.target->front().id;

            if (!observers.listeners ||
                std::ranges::find(*observers.listeners, id, &ListenerEntry::id) == observers.listeners->end()) {
                selected.listeners.reset();
            } else {
                selected.phase.target->front().callback->changeInitialized = true;
            }
        }

        return true;
    }

    return false;
}

/** @param domain Locked target. @return Whether any unretired phase remains, including blocked work. */
bool hasPending(const SubscriptionChangeDomain &domain) noexcept {
    return std::ranges::any_of(domain.continuations,
                               [](const auto &entry) {
                                   return bool(entry.callback.pool);
                               }) ||
           std::ranges::any_of(domain.ports, [](const auto &weak) {
               const auto port = weak.lock();

               return port &&
                      (port->observers.count != 0 || std::ranges::any_of(port->observers.closed, [](const auto &slot) {
                           return slot.listener.id != 0;
                       }));
           });
}

/** @param domain Exclusive claimed callback owner. @param channel Existing data or change channel. */
void beginCallback(SubscriptionChangeDomain &domain, std::size_t channel) noexcept {
    auto &fence = domain.fences[channel];

    if (fence.active.load(std::memory_order_relaxed)) {
        std::terminate(); // Data owner and change claimant each serialize their own channel.
    }

    const auto previous = fence.epoch.load(std::memory_order_relaxed);

    if (previous != std::numeric_limits<std::uint64_t>::max()) {
        fence.epoch.store(previous + 1, std::memory_order_relaxed);
    }

    // At saturation, new observer-producing reentry is refused rather than reusing a live dependency identity.
    fence.active.store(true, std::memory_order_release);
}

/** @param domain Claimed detached owner. Drain only prepaid runnable selections, never native/network work. */
void drainDomain(const std::shared_ptr<SubscriptionChangeDomain> &domain) noexcept {
    for (;;) {
        SelectedChange selected;
        {
            std::lock_guard lock(domain->mutex);

            if (domain->dataCallbacks != 0 || !selectChange(*domain, selected)) {
                return;
            }

            beginCallback(*domain, CHANGE_CHANNEL);
        }

        auto previousOwner = std::move(callbackOwner);
        auto previousRoot = std::move(turnRoot);
        const auto previousChannel = callbackChannel;
        callbackOwner = domain;
        callbackChannel = CHANGE_CHANNEL;
        turnRoot = selected.phase.lease.root;
        const auto &frame = *selected.phase.frame;
        const auto &symbols = selected.phase.kind == SubscriptionChangeKind::REMOVED ? frame.removed : frame.added;
        const SubscriptionChange change{selected.phase.kind, frame.snapshot,
                                        selected.phase.kind == SubscriptionChangeKind::CLOSED
                                            ? std::span<const SubscriptionSelector>{}
                                            : std::span<const SubscriptionSelector>(symbols)};
        const auto invoke = [&](const ListenerEntry &entry) {
            try {
                std::get<SubscriptionChangeListener>(entry.callback->function)(change);
            } catch (...) {
                std::lock_guard lock(domain->mutex);

                if (selected.port->observers.diagnostic.code == ErrorCode::NONE) {
                    selected.port->observers.diagnostic = {ErrorCode::CALLBACK_FAILURE, "subscription-change-listener"};
                }
            }
        };

        if (selected.closed.callback) {
            invoke(selected.closed);
        } else if (selected.listeners) {
            for (const auto &entry : *selected.listeners) {
                if (selected.phase.target || entry.callback->changeInitialized) {
                    invoke(entry);
                }
            }
        }

        // Callback context, root credits and barrier stay live through final user capture destruction.
        selected.listeners.reset();
        selected.closed.callback.reset();
        selected.phase.target.reset();
        selected.phase.frame.reset();
        domain->fences[CHANGE_CHANNEL].active.store(false, std::memory_order_release);
        callbackOwner = std::move(previousOwner);
        callbackChannel = previousChannel;
        turnRoot = std::move(previousRoot);
        auto completedRoot = selected.phase.lease.root;
        selected.phase.lease = {};

        if (selected.ordinary) {
            std::lock_guard lock(domain->mutex);
            auto &observers = selected.port->observers;
            observers.head = (observers.head + 1) % observers.phases.size();
            --observers.count;
        }

        if (completedRoot && completedRoot != domain)
            dispatchSubscriptionChanges(completedRoot);
    }
}
} // namespace

SubscriptionObserverAdmission::SubscriptionObserverAdmission(std::shared_ptr<SubscriptionChangeDomain> target)
    : target_(std::move(target)), root_(turnRoot ? turnRoot : target_), driver_(driverRoot ? driverRoot : root_),
      targetLock_(target_->mutex, std::defer_lock) {
    if (root_ != target_) {
        rootLock_ = std::unique_lock<std::mutex>(root_->mutex, std::defer_lock);
    }

    if (driver_ != target_ && driver_ != root_) {
        driverLock_ = std::unique_lock<std::mutex>(driver_->mutex, std::defer_lock);
    }

    if (rootLock_.mutex() && driverLock_.mutex()) {
        std::lock(targetLock_, rootLock_, driverLock_);
    } else if (rootLock_.mutex()) {
        std::lock(targetLock_, rootLock_);
    } else if (driverLock_.mutex()) {
        std::lock(targetLock_, driverLock_);
    } else {
        targetLock_.lock();
    }
}

SubscriptionChangeLease::SubscriptionChangeLease(std::shared_ptr<SubscriptionChangeDomain> root) noexcept
    : root(std::move(root)) {
    this->root->leases.fetch_add(1, std::memory_order_relaxed);
}

SubscriptionChangeLease::SubscriptionChangeLease(SubscriptionChangeLease &&other) noexcept
    : root(std::move(other.root)) {
}

SubscriptionChangeLease &SubscriptionChangeLease::operator=(SubscriptionChangeLease &&other) noexcept {
    if (this != &other) {
        if (root) {
            root->leases.fetch_sub(1, std::memory_order_release);
        }

        root = std::move(other.root);
    }

    return *this;
}

SubscriptionChangeLease::~SubscriptionChangeLease() {
    if (root) {
        root->leases.fetch_sub(1, std::memory_order_release);
    }
}

SubscriptionSnapshot subscriptionSnapshotLocked(const SubscriptionPort &port) {
    return {port.revision, {port.symbols.begin(), port.symbols.end()}, port.eventTypes, port.fromTime};
}

void initializeSubscriptionObservers(const std::shared_ptr<SubscriptionPort> &port, const RuntimeOptions &limits) {
    auto &observers = port->observers;
    observers.ledger = std::make_shared<ListenerLedger>();
    observers.ledger->maximum = limits.maximumChangeListenersPerSubscription;
    observers.ledger->control = port->control;
    observers.ledger->endpoint = port->endpoint;
    observers.listeners = std::make_shared<const ListenerSnapshot>();
    observers.phases.resize(limits.maximumPendingSubscriptionChanges);
    observers.closed.resize(limits.maximumChangeListenersPerSubscription);
    const auto control = port->control.lock();

    if (!control) {
        refuse(ErrorCode::CLOSED, "endpoint-closed");
    }

    port->changes = control->changes;
    std::lock_guard lock(port->changes->mutex);
    const auto slot = std::ranges::find_if(port->changes->ports, [](const auto &weak) {
        const auto old = weak.lock();

        return !old || (old->retired.load(std::memory_order_acquire) &&
                        old->observers.ledger->count.load(std::memory_order_acquire) == 0);
    });

    if (slot == port->changes->ports.end()) {
        refuse(ErrorCode::RESOURCE_LIMIT, "subscription-change-ports");
    }

    *slot = port;
}

std::size_t unavoidableDesiredBytes(const SubscriptionPort &port) {
    auto bytes = port.symbols.bytes();

    if (const auto &latest = port.observers.latest) {
        bytes = desiredSum(bytes, latest->ownBytes);
        const auto current = port.symbols.bank ? port.symbols.bank->text.get() : nullptr;

        if (latest->currentText && latest->currentText.get() != current)
            bytes = desiredSum(bytes, latest->currentText->bytes());

        if (latest->removedText && latest->removedText.get() != current && latest->removedText != latest->currentText)
            bytes = desiredSum(bytes, latest->removedText->bytes());
    }

    return bytes;
}

std::size_t desiredObserverBytes(std::size_t current, std::size_t added, std::size_t removed, std::size_t eventTypes) {
    const auto descriptors = desiredArrayBytes<SubscriptionSelector>(desiredSum(current, desiredSum(added, removed)));

    return desiredSum(core::detail::recordControlBytes<SubscriptionChangeFrame>(),
                      desiredSum(descriptors, desiredArrayBytes<EventType>(eventTypes)));
}

void prepareSubscriptionRangeChangeLocked(SubscriptionPort &port, const DesiredSelectors &symbols,
                                          std::uint64_t revision, std::optional<std::int64_t> fromTime,
                                          std::size_t added, std::size_t removed, DesiredCredit &credit) {
    auto &observers = port.observers;
    auto frame = frameFor(port, symbols, revision, fromTime, added, removed, credit);

    for (const auto &old : port.symbols) {
        if (!findDesired(symbols, DesiredInput::from(old)))
            frame->removed.push_back(SelectorStorageAccess::share(old));
    }

    for (const auto &current : symbols) {
        const auto *old = findDesired(port.symbols, DesiredInput::from(current));

        if (!old || !current.sameDemand(*old))
            frame->added.push_back(SelectorStorageAccess::share(current));
    }

    const auto phases = static_cast<std::size_t>(!frame->removed.empty()) + !frame->added.empty();

    if (phases > observers.phases.size() - observers.count) {
        refuse(ErrorCode::RESOURCE_LIMIT, "subscription-change-pending");
    }

    checkWork(*port.changes, phases);
    checkContinuation(port.changes);
    spendWork(*port.changes, phases);
    publishContinuation(port.changes);
    observers.latest = frame;

    if (!frame->removed.empty()) {
        appendPhase(port, SubscriptionChangeKind::REMOVED, frame);
    }

    if (!frame->added.empty()) {
        appendPhase(port, SubscriptionChangeKind::ADDED, frame);
    }
}

std::uint64_t addSubscriptionObserver(const std::shared_ptr<SubscriptionPort> &port,
                                      SubscriptionChangeListener listener) {
    if (!listener) {
        refuse(ErrorCode::INVALID_ARGUMENT, "subscription-change-listener");
    }

    const auto ledger = port->observers.ledger;
    std::shared_ptr<ListenerBox> callback;
    std::shared_ptr<const ListenerSnapshot> previous;
    std::uint64_t id;
    {
        SubscriptionObserverAdmission admission(port->changes);
        std::lock_guard portLock(port->mutex);
        requireObserverOpen(*port);
        auto &observers = port->observers;
        const auto work = std::size_t{1} + !port->symbols.empty();
        checkWork(*port->changes, work);

        if (ledger->count.load(std::memory_order_acquire) >= ledger->maximum ||
            observers.nextListener == std::numeric_limits<std::uint64_t>::max()) {
            refuse(ErrorCode::RESOURCE_LIMIT, "subscription-change-listeners");
        }

        if (!port->symbols.empty()) {
            if (observers.count == observers.phases.size()) {
                refuse(ErrorCode::RESOURCE_LIMIT, "subscription-change-pending");
            }

            checkContinuation(port->changes);
        }

        const auto bytes = desiredObserverBytes(port->symbols.size(), port->symbols.size(), 0, port->eventTypes.size());
        DesiredCredit credit(port->desiredBytes, unavoidableDesiredBytes(*port), bytes);
        auto frame = frameFor(*port, port->symbols, port->revision, port->fromTime, port->symbols.size(), 0, credit);

        for (const auto &value : port->symbols)
            frame->added.push_back(SelectorStorageAccess::share(value));

        auto candidate = std::make_shared<ListenerSnapshot>(*observers.listeners);
        auto target = std::make_shared<ListenerSnapshot>();
        candidate->reserve(ledger->maximum);
        target->reserve(1);
        callback = std::make_shared<ListenerBox>(ledger, std::move(listener));
        ledger->count.fetch_add(1, std::memory_order_relaxed);
        callback->changeInitialized = port->symbols.empty();
        id = observers.nextListener++;
        candidate->push_back({id, callback});
        target->push_back({id, callback});
        previous = std::move(observers.listeners);
        observers.listeners = std::move(candidate);
        observers.latest = frame;
        spendWork(*port->changes, work);

        if (!port->symbols.empty()) {
            publishContinuation(port->changes);
            appendPhase(*port, SubscriptionChangeKind::ADDED, frame, std::move(target));
        }
    }

    previous.reset();
    callback.reset();
    dispatchSubscriptionChanges(port->changes);

    return id;
}

void removeSubscriptionObserver(const std::shared_ptr<SubscriptionPort> &port, std::uint64_t id) {
    std::shared_ptr<const ListenerSnapshot> previous;
    {
        SubscriptionObserverAdmission admission(port->changes);
        auto &observers = port->observers;

        if (!observers.listeners) {
            return;
        }

        const auto found = std::ranges::find(*observers.listeners, id, &ListenerEntry::id);

        if (found == observers.listeners->end()) {
            return;
        }

        checkWork(*port->changes, 1);
        checkContinuation(port->changes);
        auto candidate = std::make_shared<ListenerSnapshot>();
        candidate->reserve(observers.listeners->size() - 1);

        for (const auto &entry : *observers.listeners) {
            if (entry.id != id) {
                candidate->push_back(entry);
            }
        }

        spendWork(*port->changes, 1);
        publishContinuation(port->changes);
        reserveTerminal(*port, *found, turnRoot ? turnRoot : port->changes);
        previous = std::move(observers.listeners);
        observers.listeners = std::move(candidate);
    }

    previous.reset();
    dispatchSubscriptionChanges(port->changes);
}

void closeSubscriptionObservers(const std::shared_ptr<SubscriptionPort> &port, bool dispatch) noexcept {
    std::shared_ptr<const ListenerSnapshot> previous;
    {
        std::lock_guard lock(port->changes->mutex);
        auto &observers = port->observers;

        if (!observers.closing) {
            observers.closing = true;

            if (observers.listeners) {
                for (const auto &entry : *observers.listeners) {
                    reserveTerminal(*port, entry, port->changes);
                }
            }

            previous = std::move(observers.listeners);
        }
    }

    previous.reset();

    if (dispatch) {
        dispatchSubscriptionChanges(port->changes);
    }
}

void dispatchSubscriptionChanges(const std::shared_ptr<SubscriptionChangeDomain> &domain) noexcept {
    if (!callbackOwner && driverRoot && driverRoot != domain) {
        // A nested packet retired on the existing iterative driver. Reuse its funded target slot;
        // starting a second driver here would reset causal credits and recursively invoke callbacks.
        std::lock_guard lock(driverRoot->mutex);

        if (findTarget(*driverRoot, domain) == driverRoot->continuations.end()) {
            const auto free = findFreeContinuation(*driverRoot);

            if (free == driverRoot->continuations.end())
                std::terminate();

            free->target = domain;
        }

        return;
    }

    if (callbackOwner) {
        return; // Admission already reserved the root's finite after-return continuation.
    }

    {
        std::lock_guard lock(domain->mutex);

        if (domain->dispatching || domain->dataCallbacks != 0) {
            return;
        }

        domain->dispatching = true;
    }

    auto previousRoot = std::move(turnRoot);
    auto previousDriver = std::move(driverRoot);
    driverRoot = domain;
    turnRoot = domain;
    auto current = domain;

    for (;;) {
        if (current) {
            drainDomain(current);

            if (current != domain) {
                // The root keeps this target reserved while an exact packet barrier is still blocked.
                std::scoped_lock lock(current->mutex, domain->mutex);
                current->dispatching = false;

                if (!hasPending(*current)) {
                    refreshWork(*current);
                    auto slot = findTarget(*domain, current);

                    if (slot != domain->continuations.end())
                        slot->target.reset();
                }
            }

            current.reset();
        }

        DeferredCallbackTask callback;
        {
            std::lock_guard lock(domain->mutex);
            const auto ready = std::ranges::find_if(domain->continuations, [](const auto &entry) {
                return entry.callback.pool && !blocked(entry.callback.barrier);
            });

            if (ready != domain->continuations.end())
                callback = std::move(ready->callback);
        }

        if (callback.pool) {
            static_cast<void>(callback.pool->resume(callback.index, callback.generation));
            callback = {};
            current = domain;
            continue;
        }

        std::shared_ptr<SubscriptionChangeDomain> next;
        {
            std::lock_guard lock(domain->mutex);

            if (domain->dataCallbacks != 0) {
                domain->dispatching = false;
                turnRoot = std::move(previousRoot);
                driverRoot = std::move(previousDriver);

                return; // Existing data callback exit retains and drains all reserved target continuations.
            }
        }

        for (std::size_t index = 0; index < domain->continuations.size(); ++index) {
            std::shared_ptr<SubscriptionChangeDomain> candidate;
            {
                std::lock_guard lock(domain->mutex);
                candidate = domain->continuations[index].target;
            }

            if (!candidate)
                continue;

            {
                std::scoped_lock lock(candidate->mutex, domain->mutex);

                if (!hasPending(*candidate)) {
                    if (domain->continuations[index].target == candidate)
                        domain->continuations[index].target.reset();

                    continue;
                }
            }
            bool ready;
            {
                std::lock_guard lock(candidate->mutex);
                ready = candidate->dataCallbacks == 0 && !candidate->dispatching &&
                        (!hasPending(*candidate) ||
                         std::ranges::any_of(candidate->continuations,
                                             [](const auto &entry) {
                                                 return entry.callback.pool && !blocked(entry.callback.barrier);
                                             }) ||
                         std::ranges::any_of(candidate->ports, [](const auto &weak) {
                             const auto port = weak.lock();

                             return port && ((port->observers.count &&
                                              !blocked(port->observers.phases[port->observers.head].frame->barrier)) ||
                                             std::ranges::any_of(port->observers.closed, [](const auto &entry) {
                                                 return entry.listener.id && !blocked(entry.barrier);
                                             }));
                         }));
            }

            if (ready) {
                std::lock_guard lock(domain->mutex);
                next = domain->continuations[index].target;
                break;
            }
        }

        {
            std::lock_guard lock(domain->mutex);

            if (!next) {
                // One final root pass catches reentry from the last foreign target without recursive dispatch.
                const bool rootPending = std::ranges::any_of(domain->ports, [](const auto &weak) {
                    const auto port = weak.lock();

                    return port && ((port->observers.count != 0 &&
                                     !blocked(port->observers.phases[port->observers.head].frame->barrier)) ||
                                    std::ranges::any_of(port->observers.closed, [](const auto &terminal) {
                                        return terminal.listener.id != 0 && !blocked(terminal.barrier);
                                    }));
                });

                if (rootPending) {
                    current = domain;
                    continue;
                }

                domain->dispatching = false;

                if (!hasPending(*domain)) {
                    refreshWork(*domain);
                }

                turnRoot = std::move(previousRoot);
                driverRoot = std::move(previousDriver);

                return;
            }
        }

        {
            std::lock_guard lock(next->mutex);

            if (!next->dispatching && next->dataCallbacks == 0) {
                next->dispatching = true;
                current = next;
            }
        }
        // A busy target already has a real callback owner; its causal leases preserve the original root budget.
        next.reset();
    }
}

bool subscriptionObserverCallbackActive() noexcept {
    return callbackOwner != nullptr;
}

void enterDataCallbackCohort(const std::shared_ptr<SubscriptionChangeDomain> &domain) noexcept {
    std::lock_guard lock(domain->mutex);

    if (domain->dataCallbacks++ == 0)
        beginCallback(*domain, DATA_CHANNEL);
}

SubscriptionCallbackBarrier currentSubscriptionCallbackBarrier() noexcept {
    return callbackBarrier();
}

void deferCallbackTask(std::shared_ptr<CallbackSlotPool> pool, std::size_t index, std::uint64_t generation,
                       const SubscriptionCallbackBarrier *source) {
    auto root = driverRoot ? driverRoot : callbackOwner;
    SubscriptionObserverAdmission admission(callbackOwner);
    checkWork(*callbackOwner, 1);
    auto slot = findFreeContinuation(*root);

    if (slot == root->continuations.end())
        refuse(ErrorCode::WORK_LIMIT, "callback-nested-continuations");

    spendWork(*callbackOwner, 1);
    slot->callback = DeferredCallbackTask{std::move(pool), index, generation, source ? *source : callbackBarrier(),
                                          SubscriptionChangeLease(root)};
}

SubscriptionDataCallbackScope::SubscriptionDataCallbackScope(std::shared_ptr<SubscriptionChangeDomain> domain,
                                                             std::shared_ptr<CallbackSlotPool> packetPool,
                                                             std::size_t packetIndex,
                                                             std::uint64_t packetGeneration) noexcept
    : domain_(std::move(domain)), previousDriver_(std::move(driverRoot)), previousRoot_(std::move(turnRoot)),
      previousOwner_(std::move(callbackOwner)), previousPacketPool_(callbackPacketPool),
      previousPacketIndex_(callbackPacketIndex), previousPacketGeneration_(callbackPacketGeneration),
      previousChannel_(callbackChannel) {
    driverRoot = previousDriver_ ? previousDriver_ : domain_;
    turnRoot = previousRoot_ ? previousRoot_ : domain_;
    callbackOwner = domain_;
    callbackChannel = DATA_CHANNEL;

    if (packetPool) {
        callbackPacketPool = std::move(packetPool);
        callbackPacketIndex = packetIndex;
        callbackPacketGeneration = packetGeneration;
    }

    enterDataCallbackCohort(domain_);
}

SubscriptionDataCallbackScope::~SubscriptionDataCallbackScope() {
    {
        std::lock_guard lock(domain_->mutex);

        if (--domain_->dataCallbacks == 0)
            domain_->fences[DATA_CHANNEL].active.store(false, std::memory_order_release);
    }

    callbackOwner = std::move(previousOwner_);
    callbackPacketPool = std::move(previousPacketPool_);
    callbackPacketIndex = previousPacketIndex_;
    callbackPacketGeneration = previousPacketGeneration_;
    callbackChannel = previousChannel_;
    turnRoot = std::move(previousRoot_);
    driverRoot = std::move(previousDriver_);
    dispatchSubscriptionChanges(domain_);
}
} // namespace org::ttldtor::qdcxx::api::detail
