// Copyright (c) 2026 ttldtor.
// SPDX-License-Identifier: BSL-1.0
// Standalone process keeps the current-thread allocation witness separate from other Feed tests.
#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include "../../src/client/subscription_receiver_observation.hpp"
#include "../../src/core/delivery_statistics.hpp"
#include "../../src/events/owned_event_fields.hpp"
#include "../../src/protocol/local_event_owner.hpp"
#include "../../src/transport/recovery_core.hpp"
#include "../../src/transport/tcp_recovery_factory.hpp"
#include "connect_peer.hpp"
#include "feed_internal.hpp"
#include "receiving_profile.hpp"
#include "subscription_observer.hpp"

#include <algorithm>
#include <array>
#include <cstdlib>
#include <doctest/doctest.h>
#include <functional>
#include <new>
#include <stdexcept>
#include <thread>
#include <type_traits>

namespace qd = org::ttldtor::qdcxx;
namespace api = qd::api;
namespace detail = api::detail;
using namespace std::chrono_literals;

namespace {
struct AllocationProbe {
    struct Block {
        void *pointer = nullptr;
        std::size_t bytes = 0;
    };

    std::size_t fail, calls = 0, releases = 0, live = 0;
    bool fullyPaid = true;
    const qd::core::detail::RecordByteState *child = nullptr;
    std::size_t fixed = 0;
    std::array<Block, 48> blocks{};
};

thread_local AllocationProbe *probing = nullptr, *accounting = nullptr;

struct ProbeLifetime {
    explicit ProbeLifetime(AllocationProbe *probe) {
        accounting = probe;
    }

    ~ProbeLifetime() {
        accounting = nullptr;
    }
};

void release(void *pointer) noexcept {
    if (accounting && pointer)
        for (auto &block : accounting->blocks)
            if (block.pointer == pointer) {
                accounting->fullyPaid &= accounting->child->used.load() >= accounting->live;
                accounting->live -= block.bytes;
                ++accounting->releases;
                block = {};
                break;
            }

    std::free(pointer);
}
} // namespace

void *operator new(std::size_t bytes) {
    if (probing) {
        // These fixtures stay below the qualified MSVC large-allocation threshold; raw and requested bytes coincide.
        probing->fullyPaid &= bytes < 4096 && probing->child->used.load() >= probing->fixed + probing->live + bytes;

        if (++probing->calls == probing->fail)
            throw std::bad_alloc{};
    }

    auto *result = std::malloc(bytes ? bytes : 1);

    if (!result)
        throw std::bad_alloc{};

    if (probing) {
        auto slot = std::ranges::find(probing->blocks, nullptr, &AllocationProbe::Block::pointer);

        if (slot == probing->blocks.end())
            std::abort();

        *slot = {result, bytes};
        probing->live += bytes;
    }

    return result;
}

void operator delete(void *address) noexcept {
    release(address);
}

void operator delete(void *address, std::size_t) noexcept {
    release(address);
}

void *operator new[](std::size_t bytes) {
    return ::operator new(bytes);
}

void operator delete[](void *address) noexcept {
    release(address);
}

void operator delete[](void *address, std::size_t) noexcept {
    release(address);
}

namespace {
class Policy final : public api::CallbackExecutor {
    public:
    std::function<api::CallbackPostResult(api::CallbackTask)> action;

    api::CallbackPostResult post(api::CallbackTask task) override {
        return action(std::move(task));
    }
};

/** Runs the production preparer and exposes the boundary before the queue creates its commit token. */
struct ObserveTypedPreparation final : qd::client::detail::ReceiverPreOffer {
    std::shared_ptr<qd::client::detail::ReceiverPreOffer> real;
    std::function<void(const qd::client::detail::ReceiverPlan &, const qd::mux::detail::QueuePreOfferSelection &,
                       qd::mux::QueueWork &)>
        before;
    std::function<void(std::size_t)> after;
    AllocationProbe *allocations = nullptr;
    std::size_t calls = 0, aborts = 0, commits = 0;
    std::vector<std::size_t> offers, accepted;

    std::expected<bool, qd::mux::QueueFailure> prepare(const qd::client::detail::ReceiverPlan &plan,
                                                       const qd::mux::detail::QueuePreOfferSelection &selection,
                                                       qd::mux::QueueWork &work) override {
        return real->prepare(plan, selection, work);
    }

    std::expected<std::size_t, qd::mux::QueueFailure>
    preparePrefix(const qd::client::detail::ReceiverPlan &plan,
                  const qd::mux::detail::QueuePreOfferSelection &selection, qd::mux::QueueWork &work) override {
        ++calls;
        offers.push_back(selection.size());

        if (before)
            before(plan, selection, work);

        struct ResetProbe {
            ~ResetProbe() {
                probing = nullptr;
            }
        };

        const auto response = [&] {
            ResetProbe reset;
            probing = allocations;

            return real->preparePrefix(plan, selection, work);
        }();

        if (response) {
            accepted.push_back(*response);

            if (after)
                after(*response);
        }

        return response;
    }

    void commit(qd::mux::detail::QueuePreOfferCommit &token) noexcept override {
        ++commits;
        real->commit(token);
    }

    void abort() noexcept override {
        ++aborts;
        real->abort();
    }
};
} // namespace

enum class Mode {
    PREFIX,
    WORK_PREFIX,
    FULL_ONLY,
    UNSEALED_OCCUPIED,
    UNSEALED_HARD,
    INVALID_TAIL,
    CLEAR_CUT,
    RECONNECT_CUT,
    ENDPOINT_EXECUTOR_CUT,
    SUB_EXECUTOR_CUT,
    FIRST_WORK,
    DRAIN,
    EXPIRED,
    ABORT,
    CLOSE_SUB,
    ASYNC_REJECT,
    ASYNC_DROP,
    ASYNC_THROW,
    THROW_LISTENER,
    REGISTERED,
    OVERSIZED,
    STALE,
    ASYNC_RUN,
    ASYNC_CANCEL,
    EMPTY,
    FAULT_SYNC,
    FAULT_ASYNC
};

void runGraph(Mode mode, AllocationProbe *probe = nullptr) {
    ProbeLifetime accountingScope(probe);
    api::RuntimeOptions options;
    options.dnsServers.push_back({{127, 0, 0, 1}});
    api::EndpointOptions epOptions;
    epOptions.contract = api::DeliveryContract::STREAM;
    epOptions.maximumAttempts = 1;
    epOptions.readTimeout = 10s;
    const auto profile = detail::prepareReceivingProfile(options, epOptions, "127.0.0.1", 12345, true);
    const auto selection = detail::EventSelection::QUOTE;
    const auto &plan = detail::receivingEventPlan(profile, selection);
    auto endpoint = std::make_shared<detail::EndpointPort>();
    endpoint->options = epOptions;
    endpoint->connectionIntent = true;
    endpoint->activeDeliveryRevision = endpoint->connectionRevision = 1;
    auto port = std::make_shared<detail::SubscriptionPort>();
    port->endpoint = endpoint;
    port->statistics = std::make_shared<qd::core::detail::DeliveryStatisticsState>();
    port->changes = std::make_shared<detail::SubscriptionChangeDomain>();
    port->changes->continuations.resize(4);
    port->changes->maximumWork = port->changes->remainingWork = 4;
    port->listenerLedger = std::make_shared<detail::ListenerLedger>();
    auto control = std::make_shared<detail::RuntimeControl>();
    control->callbackBytes = std::make_shared<detail::RuntimeCallbackBytes>(2 * 1024 * 1024, 1, 1);
    port->control = control;
    const bool postFailure = mode == Mode::ASYNC_REJECT || mode == Mode::ASYNC_THROW || mode == Mode::ASYNC_DROP;
    const bool executorCut = mode == Mode::ENDPOINT_EXECUTOR_CUT || mode == Mode::SUB_EXECUTOR_CUT;
    const bool async = executorCut || postFailure || mode == Mode::ASYNC_RUN || mode == Mode::ASYNC_CANCEL ||
                       mode == Mode::FAULT_ASYNC;
    std::optional<api::CallbackTask> task;

    if (async) {
        auto policy = std::make_shared<Policy>();
        policy->action = [&](api::CallbackTask incoming) {
            CHECK(endpoint->callbackFence.outstanding.load() == 1);

            if (mode == Mode::ASYNC_REJECT)
                return api::CallbackPostResult::REJECTED;

            if (mode == Mode::ASYNC_THROW)
                throw std::runtime_error("host post");

            if (mode == Mode::ASYNC_DROP)
                return api::CallbackPostResult::ACCEPTED;

            task.emplace(std::move(incoming));

            return api::CallbackPostResult::ACCEPTED;
        };

        if (mode == Mode::ENDPOINT_EXECUTOR_CUT)
            endpoint->eventExecutor = std::move(policy);
        else
            port->eventExecutor = std::move(policy);
    }

    const std::u16string symbol(64, u'Z');
    const bool registered = mode == Mode::REGISTERED;
    port->eventDelivery = registered ? detail::EventDelivery::REGISTERED : detail::EventDelivery::QUOTE;
    const std::u16string firstSymbol = (mode == Mode::WORK_PREFIX || mode == Mode::INVALID_TAIL) ? u"A" : symbol;
    const auto one =
        (registered ? sizeof(api::RegisteredEvent) : sizeof(qd::events::Quote)) +
        *qd::events::detail::owned_fields::textRequest(qd::events::detail::owned_fields::buildProfile(), symbol.size());
    auto receiverWork = plan.work;
    std::array<qd::client::PreparedSubscriptionBinding, detail::MAXIMUM_RECEIVING_BINDINGS> bindings{};
    REQUIRE(detail::copyReceivingBindings(profile, plan, bindings, receiverWork));

    if (mode == Mode::INVALID_TAIL)
        bindings.front().valueLimits.symbolUnits = firstSymbol.size();

    auto fixed = detail::typedRegistrationBytes(selection, false, false);

    for (const auto &binding : std::span(bindings).first(plan.bindingCount))
        fixed += qd::client::detail::registrationRouteBytes(profile.schema, binding);

    const bool ample = async || mode == Mode::FAULT_SYNC || mode == Mode::WORK_PREFIX || mode == Mode::FULL_ONLY ||
                       mode == Mode::INVALID_TAIL;
    const auto payload = ample ? 64 * 1024 : mode == Mode::UNSEALED_OCCUPIED ? 2 * one : one;
    const auto capacity = fixed + payload - (mode == Mode::OVERSIZED ? 1 : 0);
    auto childGrant = detail::grantCallbackBytes(control->callbackBytes, capacity);
    REQUIRE(childGrant);
    const auto child = *childGrant;
    port->receivingGrants.callback = child;

    if (probe) {
        probe->child = child.get();
        probe->fixed = fixed;
    }

    if (async) {
        detail::SubscriptionPort *targets[]{port.get()};
        detail::applyCallbackPolicies(*control, targets, true, true);
        REQUIRE(port->callbackPool->reserved(port->callbackSlot));
    }

    std::size_t calls = 0, values = 0;
    const auto observe = [&](const auto &events) {
        ++calls;
        values += events.size();
        CHECK(port->statistics->snapshot().inFlightEvents == events.size());
        CHECK(child->used.load() >= fixed + (mode == Mode::WORK_PREFIX ? sizeof(qd::events::Quote) : one));
        REQUIRE(endpoint->mutex.try_lock());
        endpoint->mutex.unlock();
        REQUIRE(port->mutex.try_lock());
        port->mutex.unlock();
        REQUIRE(endpoint->credentialCloseMutex.try_lock());
        endpoint->credentialCloseMutex.unlock();

        if (mode == Mode::THROW_LISTENER)
            throw std::runtime_error("listener");

        for (const auto &event : events) {
            using Value = std::remove_cvref_t<decltype(event)>;

            if constexpr (std::is_same_v<Value, api::RegisteredEvent>) {
                REQUIRE(std::holds_alternative<qd::events::Quote>(event));
                CHECK(std::get<qd::events::Quote>(event).symbol == symbol);
            } else {
                CHECK(event.symbol == (calls == 1 ? firstSymbol : symbol));
            }
        }
    };
    auto listeners = std::make_shared<detail::ListenerSnapshot>();

    if (mode != Mode::EMPTY) {
        ++port->listenerLedger->count;
        auto box = registered ? std::make_shared<detail::ListenerBox>(
                                    port->listenerLedger, api::Subscription<api::RegisteredEvent>::Listener(observe))
                              : std::make_shared<detail::ListenerBox>(
                                    port->listenerLedger, api::Subscription<qd::events::Quote>::Listener(observe));
        listeners->push_back({1, std::move(box)});
    }

    port->listeners = listeners;
    auto work = profile.queueWork;
    auto queue = detail::createReceivingQueue(profile, work);
    REQUIRE(queue);
    auto observer = std::make_shared<ObserveTypedPreparation>();
    observer->allocations = probe;
    auto projection = plan.projectionWork;

    if (mode == Mode::FIRST_WORK)
        projection.visits = 1;

    auto consumer = detail::makeTypedRegistrationConsumer(port, projection, profile.family, nullptr, observer->real,
                                                          fixed, profile.queueWork);
    REQUIRE(observer->real);
    CHECK_FALSE(observer->real.owner_before(consumer));
    CHECK_FALSE(consumer.owner_before(observer->real));
    qd::client::detail::ReceiverGrantOpen admission{port->receivingGrants};
    work = profile.queueWork;
    auto handle = qd::client::detail::openObservedSubscriptionReceiver(
        *queue, profile.schema, profile.family, profile.recoveryOptions.selectors,
        std::span(bindings).first(plan.bindingCount), consumer, plan.limits, profile.clientLimits, receiverWork, work,
        nullptr, observer, &admission);
    REQUIRE(handle);
    REQUIRE(child->used.load() == fixed);
    const auto index = bindings.front().localId;
    const auto ctx = profile.schema.recordContext(index);
    std::vector<qd::core::SubscriptionRequest> keys{{{ctx, symbol}, {}}};

    if (firstSymbol != symbol)
        keys.push_back({{ctx, firstSymbol}, {}});

    auto submission = profile.submitWork;
    auto ticket = handle->replace(keys, submission);
    REQUIRE(ticket);
    const auto pump = [&](bool callbacks, const std::function<bool()> &done) {
        for (unsigned attempt = 0; !done() && attempt < 2000; ++attempt) {
            work = profile.queueWork;
            auto step = callbacks ? queue->progress(work) : queue->progressWithoutCallbacks(work);
            INFO("queue failure ", step ? -1 : static_cast<int>(step.error().error));
            REQUIRE(step);
        }

        REQUIRE(done());
    };
    pump(false, [&] {
        return ticket->result() && handle->state() == qd::mux::QueueClientState::ACTIVE;
    });
    auto liveWork = profile.endpoint.settings().budgets.protocolTurn;
    auto source = qd::protocol::detail::LocalEventOwner::create(profile.endpoint.settings().budgets.session, liveWork);
    REQUIRE(source);
    std::vector<qd::core::FieldValueView> fields;

    for (const auto &field : profile.schema.records()[index].fields)
        fields.push_back({static_cast<qd::core::SerialFieldType>(field.serialTypeId), 0, {}, {}});

    const qd::protocol::detail::LocalStreamRow row{index, ctx, symbol, fields};
    const std::array rows{qd::protocol::detail::LocalStreamRow{index, ctx, firstSymbol, fields}, row};
    liveWork = profile.endpoint.settings().budgets.protocolTurn;
    auto event = source->stream(rows, liveWork);
    REQUIRE(event);
    bool admitted = false;
    pump(false, [&] {
        if (!admitted) {
            work = profile.queueWork;
            auto result = queue->admit(std::move(*event), work);
            REQUIRE((result || result.error().error == qd::mux::QueueError::BUSY));
            admitted = result.has_value();
        }

        return admitted && queue->resources(*handle)->queuedRecords == 2;
    });
    CHECK(port->statistics->snapshot().pendingEvents == 2);

    if (mode == Mode::PREFIX || registered) {
        qd::core::detail::RecordByteReservation occupied(child, 1);
        pump(true, [&] {
            return observer->calls == 1;
        });
        CHECK(observer->aborts == 1);
        CHECK(observer->accepted.back() == 0);
        CHECK(queue->resources(*handle)->queuedRecords == 2);
        CHECK(child->used == fixed + 1);
        CHECK(port->statistics->snapshot().inFlightEvents == 0);
    }

    const bool closing = mode == Mode::DRAIN || mode == Mode::EXPIRED || mode == Mode::ABORT || mode == Mode::CLOSE_SUB;

    if (closing) {
        observer->after = [&](std::size_t accepted) {
            REQUIRE(accepted > 0);

            if (mode == Mode::CLOSE_SUB)
                detail::publishSubscriptionCutoff(port);
            else {
                endpoint->options.drainTimeout = mode == Mode::EXPIRED ? 0ms : 10s;
                detail::publishEndpointCutoff(endpoint, mode != Mode::ABORT);
            }
        };
        pump(true, [&] {
            return observer->aborts == 1;
        });
        CHECK(queue->resources(*handle)->queuedRecords == 2);
        CHECK(calls == 0);
        CHECK(port->statistics->snapshot().inFlightEvents == 0);
        CHECK(child->used == fixed);
        observer->after = {};

        if (mode != Mode::DRAIN) {
            pump(true, [&] {
                return observer->aborts == 2;
            });
            CHECK(observer->accepted.back() == 0);
            CHECK(queue->resources(*handle)->queuedRecords == 2);
            CHECK(calls == 0);

            return;
        }
    }

    if (mode == Mode::THROW_LISTENER) {
        pump(true, [&] {
            return observer->commits == 1;
        });
        CHECK(port->diagnostic.code == api::ErrorCode::CALLBACK_FAILURE);
        CHECK(calls == 1);
        CHECK(port->statistics->snapshot().callbackFailedEvents.value == 1);
        CHECK(queue->resources(*handle)->queuedRecords == 1);
        CHECK(port->statistics->snapshot().inFlightEvents == 0);
        CHECK(child->used == fixed);

        return;
    }

    if (postFailure) {
        pump(true, [&] {
            return observer->commits == 1;
        });
        const auto expected = mode == Mode::ASYNC_REJECT ? api::ErrorCode::EXECUTOR_REJECTED
                              : mode == Mode::ASYNC_DROP ? api::ErrorCode::EXECUTOR_DROPPED
                                                         : api::ErrorCode::EXECUTOR_FAILURE;
        CHECK(port->diagnostic.code == expected);
        CHECK(port->callbackPool->snapshot(port->callbackSlot).quiescent);
        CHECK(endpoint->callbackFence.outstanding == 0);
        CHECK(calls == 0);
        CHECK(queue->resources(*handle)->queuedRecords == 0);
        CHECK(port->statistics->snapshot().discardedEvents.value == 2);
        CHECK(child->used == fixed);

        return;
    }

    if (mode == Mode::FIRST_WORK) {
        pump(true, [&] {
            return observer->calls == 1;
        });
        REQUIRE(observer->aborts == 1);
        CHECK(port->diagnostic.code == api::ErrorCode::WORK_LIMIT);
        CHECK(port->diagnostic.stage == std::string_view("subscription-projection-group"));
        CHECK(endpoint->diagnostic.code == api::ErrorCode::NONE);
        CHECK(queue->resources(*handle)->queuedRecords == 2);
        CHECK(child->used == fixed);
        CHECK(calls == 0);

        return;
    }

    if (mode == Mode::INVALID_TAIL) {
        pump(true, [&] {
            return observer->calls == 1;
        });
        REQUIRE(port->diagnostic.code == api::ErrorCode::RESOURCE_LIMIT);
        CHECK(port->diagnostic.stage == std::string_view("subscription-projection"));
        CHECK_FALSE(port->diagnostic.receivingResource);
        CHECK(observer->commits == 0);
        CHECK(observer->aborts == 1);
        CHECK(calls == 0);
        CHECK(queue->resources(*handle)->queuedRecords == 2);
        CHECK(port->statistics->snapshot().inFlightEvents == 0);
        CHECK(child->used == fixed);

        return;
    }

    if (mode == Mode::FULL_ONLY || mode == Mode::UNSEALED_OCCUPIED || mode == Mode::UNSEALED_HARD) {
        observer->before = [&](const auto &native, const auto &offered, auto &turn) {
            REQUIRE(offered.size() == 2);
            const auto guard = offered.resealWork(1);
            REQUIRE(guard);
            auto calibration = projection;
            auto empty = qd::core::detail::RecordByteReservation::adopt(child, 0);
            qd::events::detail::CandlePacketCredit credit{empty, 0};
            REQUIRE(qd::client::detail::priceReceiverRecord(native, offered.records().front(), calibration,
                                                            {child, fixed, &credit}));
            const auto rowBytes = projection.bytes - calibration.bytes;
            const auto bothPassesBothRows = 4 * rowBytes;
            REQUIRE(bothPassesBothRows < guard->bytes);
            turn.bytes = bothPassesBothRows;
        };

        if (mode != Mode::FULL_ONLY) {
            const auto busy = mode == Mode::UNSEALED_OCCUPIED;
            auto foreign = qd::core::detail::RecordByteReservation::adopt(child, 0);

            if (busy)
                REQUIRE(foreign.tryGrowTo(1));

            pump(true, [&] {
                return observer->calls == 1;
            });
            CHECK(observer->accepted == std::vector<std::size_t>{0});
            CHECK(observer->aborts == 1);
            CHECK(observer->commits == 0);
            CHECK(calls == 0);
            CHECK(queue->resources(*handle)->queuedRecords == 2);
            CHECK(port->statistics->snapshot().inFlightEvents == 0);
            CHECK(child->used == fixed + (busy ? 1 : 0));
            CHECK_FALSE(port->diagnostic.receivingResource);

            if (!busy) {
                CHECK(port->diagnostic.code == api::ErrorCode::WORK_LIMIT);
                CHECK(port->diagnostic.stage == std::string_view("subscription-pre-offer-reseal-work"));

                return;
            }

            REQUIRE(port->diagnostic.code == api::ErrorCode::NONE);
        }

        pump(true, [&] {
            return calls == 1;
        });
        REQUIRE(observer->accepted.back() == 2);
        CHECK(observer->commits == 1);
        CHECK(observer->aborts == (mode == Mode::UNSEALED_OCCUPIED ? 1 : 0));
        CHECK(calls == 1);
        CHECK(queue->resources(*handle)->queuedRecords == 0);
        CHECK(port->diagnostic.code == api::ErrorCode::NONE);
        observer->before = {};
    }

    if (mode == Mode::WORK_PREFIX) {
        observer->before = [&](const auto &native, const auto &offered, auto &turn) {
            REQUIRE(offered.size() == 2);
            const auto before = turn;
            const auto full = offered.resealWork(offered.size());
            REQUIRE(full);
            CHECK(full->visits == 0);
            CHECK(full->bytes == 0);
            CHECK_FALSE(offered.resealWork(offered.size() + 1));
            const auto guard = offered.resealWork(1);
            REQUIRE(guard);
            CHECK(turn.visits == before.visits);
            CHECK(turn.bytes == before.bytes);

            auto calibration = projection;
            auto empty = qd::core::detail::RecordByteReservation::adopt(child, 0);
            qd::events::detail::CandlePacketCredit credit{empty, 0};
            const auto price = qd::client::detail::priceReceiverRecord(native, offered.records().front(), calibration,
                                                                       {child, fixed, &credit});
            REQUIRE(price);
            CHECK(price->bytes == 0);
            // Exactly two traversals of the cheap first row, the rebuild, and one visit on the long second row.
            turn.visits = 2 * (projection.visits - calibration.visits) + guard->visits + 1;
        };
        pump(true, [&] {
            return calls == 1;
        });
        CHECK(observer->commits == 1);
        CHECK(observer->aborts == 0);
        CHECK(observer->accepted == std::vector<std::size_t>{1});
        CHECK(queue->resources(*handle)->queuedRecords == 1);
        CHECK(port->statistics->snapshot().pendingEvents == 1);
        CHECK(port->statistics->snapshot().inFlightEvents == 0);
        CHECK(child->used == fixed);
        observer->before = {};
    }

    if (mode == Mode::CLEAR_CUT || mode == Mode::RECONNECT_CUT || executorCut) {
        std::size_t replacementPosts = 0;
        auto replacement = std::make_shared<Policy>();
        replacement->action = [&](api::CallbackTask incoming) {
            ++replacementPosts;
            task.emplace(std::move(incoming));

            return api::CallbackPostResult::ACCEPTED;
        };
        observer->after = [&](std::size_t accepted) {
            REQUIRE(accepted == (executorCut ? 2 : 1));
            std::lock_guard endpointLock(endpoint->mutex);
            std::lock_guard portLock(port->mutex);

            if (mode == Mode::CLEAR_CUT)
                ++endpoint->clearRevision;
            else if (mode == Mode::RECONNECT_CUT)
                ++endpoint->connectionRevision;
            else if (mode == Mode::ENDPOINT_EXECUTOR_CUT)
                endpoint->eventExecutor = replacement;
            else
                port->eventExecutor = replacement;
        };
        pump(true, [&] {
            return observer->aborts == 1;
        });
        // The adapter saw its first token and refused it. The FIFO and arm counters below prove no consume.
        REQUIRE(observer->commits == 1);
        CHECK(calls == 0);
        CHECK_FALSE(task);
        CHECK(replacementPosts == 0);
        CHECK(queue->resources(*handle)->queuedRecords == 2);
        CHECK(port->statistics->snapshot().inFlightEvents == 0);
        CHECK(endpoint->callbackFence.outstanding == 0);
        CHECK(child->used == fixed);
        observer->after = {};
        pump(true, [&] {
            return observer->commits == 2;
        });
        CHECK(queue->resources(*handle)->queuedRecords == 0);

        if (executorCut) {
            REQUIRE(task);
            REQUIRE(replacementPosts == 1);
            CHECK(task->run() == api::CallbackTaskRunResult::COMPLETED);
            CHECK(values == 2);
        } else {
            CHECK(replacementPosts == 0);
            CHECK(calls == 0);
            CHECK(port->statistics->snapshot().discardedEvents.value == 2);
        }

        CHECK(port->statistics->snapshot().inFlightEvents == 0);
        CHECK(endpoint->callbackFence.outstanding == 0);
        CHECK(child->used == fixed);

        return;
    }

    if (mode == Mode::STALE) {
        observer->after = [&](std::size_t accepted) {
            REQUIRE(accepted == 1);
            std::lock_guard lock(port->mutex);
            port->listeners = std::make_shared<detail::ListenerSnapshot>();
        };
        pump(true, [&] {
            return observer->aborts == 1;
        });
        CHECK(calls == 0);
        CHECK(child->used == fixed);
        CHECK(queue->resources(*handle)->queuedRecords == 2);
        CHECK(port->statistics->snapshot().inFlightEvents == 0);
        port->listeners = listeners;
        observer->after = {};
    }

    if (probe && probe->fail) {
        const auto previous = detail::callbackRetirementSnapshot(*port).retirementRevision;
        pump(true, [&] {
            return observer->calls == 1;
        });
        REQUIRE(probe->calls == probe->fail);
        CHECK(port->diagnostic.code == api::ErrorCode::ALLOCATION_FAILURE);
        CHECK(endpoint->diagnostic.code == api::ErrorCode::NONE);
        CHECK(observer->aborts == 1);
        CHECK(observer->commits == 0);
        CHECK(calls == 0);
        CHECK(queue->resources(*handle)->queuedRecords == 2);
        CHECK(port->statistics->snapshot().pendingEvents == 2);
        CHECK(port->statistics->snapshot().inFlightEvents == 0);
        CHECK(detail::callbackRetirementSnapshot(*port).retirementRevision == previous);
        CHECK(endpoint->callbackFence.outstanding.load() == 0);
        CHECK(child->used == fixed);

        return;
    }

    if (mode == Mode::OVERSIZED) {
        pump(true, [&] {
            return observer->calls == 1;
        });
        REQUIRE(port->diagnostic.receivingResource);
        CHECK(port->diagnostic.receivingResource->domain == api::ReceivingResourceDomain::CALLBACK_DELIVERY);
        CHECK(port->diagnostic.receivingResource->cause == api::ReceivingResourceCause::OVERSIZED);
        CHECK(queue->resources(*handle)->queuedRecords == 2);
        CHECK(observer->commits == 0);
        CHECK(calls == 0);
        CHECK(child->used == fixed);
        CHECK(endpoint->diagnostic.code == api::ErrorCode::NONE);

        return;
    }

    pump(true, [&] {
        return async ? task.has_value() : !queue->resources(*handle)->queuedRecords;
    });

    if (async) {
        CHECK(calls == 0);
        CHECK(port->statistics->snapshot().inFlightEvents == 2);
        CHECK(child->used > fixed + 2 * one);

        if (mode == Mode::ASYNC_CANCEL)
            port->callbackPool->cancel(port->callbackSlot, {api::ErrorCode::CALLBACK_CANCELLED, "test-cancel"});

        const auto result = task->run();
        CHECK(result == (mode == Mode::ASYNC_CANCEL ? api::CallbackTaskRunResult::CANCELLED
                                                    : api::CallbackTaskRunResult::COMPLETED));
        CHECK(endpoint->callbackFence.outstanding.load() == 0);
        CHECK(port->callbackPool->snapshot(port->callbackSlot).quiescent);
    }

    const bool delivered = mode != Mode::EMPTY && mode != Mode::ASYNC_CANCEL;
    const auto cut = port->statistics->snapshot();
    CHECK(values == (delivered ? 2 : 0));
    CHECK(cut.deliveredEvents.value == values);
    CHECK(cut.discardedEvents.value == (delivered ? 0 : 2));
    CHECK(cut.inFlightEvents == 0);
    CHECK(cut.pendingEvents == 0);
    CHECK(child->used == fixed);

    if (mode == Mode::PREFIX || registered) {
        CHECK(calls == 2);
        CHECK(observer->accepted == std::vector<std::size_t>{0, 1, 1});
        CHECK(observer->offers == std::vector<std::size_t>{2, 2, 1});
        CHECK(child->peak == capacity);
    }
}

TEST_CASE("typed Feed pre-offer funds exact physical rows before sync or asynchronous callback") {
    auto mode = Mode::PREFIX;
    SUBCASE("temporary occupancy then two single concrete vectors") {
    }
    SUBCASE("both rows fit a complete selection without the work for a short-only reseal") {
        mode = Mode::FULL_ONLY;
    }
    SUBCASE("a speculative second row blocked by a foreign loan retries the original full batch") {
        mode = Mode::UNSEALED_OCCUPIED;
    }
    SUBCASE("unavailable short rebuild work does not blame the first row for later oversized data") {
        mode = Mode::UNSEALED_HARD;
    }
    SUBCASE("a real mapping failure on a later row aborts a materializable first row") {
        mode = Mode::INVALID_TAIL;
    }
    SUBCASE("source clear between prepare and consume discards both stale rows on retry") {
        mode = Mode::CLEAR_CUT;
    }
    SUBCASE("reconnection between prepare and consume discards stale rows on retry") {
        mode = Mode::RECONNECT_CUT;
    }
    SUBCASE("inherited executor replacement before consume posts only the retried packet") {
        mode = Mode::ENDPOINT_EXECUTOR_CUT;
    }
    SUBCASE("subscription executor replacement before consume posts only the retried packet") {
        mode = Mode::SUB_EXECUTOR_CUT;
    }
    SUBCASE("later work refusal preserves the real reseal and leaves the expensive row for the next turn") {
        mode = Mode::WORK_PREFIX;
    }
    SUBCASE("an indivisible first row exceeding its configured projection quantum fails only this listener") {
        mode = Mode::FIRST_WORK;
    }
    SUBCASE("a newly published graceful drain revalidates then delivers") {
        mode = Mode::DRAIN;
    }
    SUBCASE("an expired drain refuses consume") {
        mode = Mode::EXPIRED;
    }
    SUBCASE("endpoint abort wins before the FIFO token") {
        mode = Mode::ABORT;
    }
    SUBCASE("subscription close wins before the FIFO token") {
        mode = Mode::CLOSE_SUB;
    }
    SUBCASE("executor rejection retires the already committed packet") {
        mode = Mode::ASYNC_REJECT;
    }
    SUBCASE("executor exception retires the already committed packet") {
        mode = Mode::ASYNC_THROW;
    }
    SUBCASE("dropped task retires the already committed packet") {
        mode = Mode::ASYNC_DROP;
    }
    SUBCASE("throwing synchronous listener fails only this subscription") {
        mode = Mode::THROW_LISTENER;
    }
    SUBCASE("RegisteredEvent pays its larger element and preserves the concrete alternative") {
        mode = Mode::REGISTERED;
    }
    SUBCASE("first intrinsically oversized row only fails its logical subscription") {
        mode = Mode::OVERSIZED;
    }
    SUBCASE("listener replacement after materialization aborts the old unarmed packet") {
        mode = Mode::STALE;
    }
    SUBCASE("asynchronous prepared packet lives until the actual task returns") {
        mode = Mode::ASYNC_RUN;
    }
    SUBCASE("asynchronous cancellation retires the unexecuted packet") {
        mode = Mode::ASYNC_CANCEL;
    }
    SUBCASE("empty listener selection consumes and attributes a real discarded batch") {
        mode = Mode::EMPTY;
    }

    runGraph(mode);
}

TEST_CASE("typed Feed packet allocation failures precede dequeue arm and listener execution") {
    for (const auto mode : {Mode::FAULT_SYNC, Mode::FAULT_ASYNC}) {
        AllocationProbe success{};
        runGraph(mode, &success);
        CHECK(success.fullyPaid);
        CHECK(success.live == 0);
        CHECK(success.releases == success.calls);
        REQUIRE(success.calls == (mode == Mode::FAULT_SYNC ? 3 : 4)); // Vector, two long symbols, optional invocation.

        for (std::size_t ordinal = 1; ordinal <= success.calls; ++ordinal) {
            INFO("allocation ordinal=", ordinal);
            AllocationProbe failure{ordinal};
            runGraph(mode, &failure);
            CHECK(failure.fullyPaid);
            CHECK(failure.live == 0);
            CHECK(failure.releases + 1 == failure.calls);
        }
    }
}

namespace {
template <std::size_t Index = 0, class Listener>
std::shared_ptr<detail::ListenerBox>
nativeListener(api::EventType type, const std::shared_ptr<detail::ListenerLedger> &ledger, const Listener &listener) {
    using Event = std::variant_alternative_t<Index, api::RegisteredEvent>;

    if (std::to_underlying(type) == Index)
        return std::make_shared<detail::ListenerBox>(ledger, typename api::Subscription<Event>::Listener(listener));

    if constexpr (Index + 1 < std::variant_size_v<api::RegisteredEvent>)
        return nativeListener<Index + 1>(type, ledger, listener);

    throw std::logic_error("unrecognized test event");
}

enum class GroupBudget { DEFAULT, EXACT, SHORT };

void runFundedRow(api::EventType type, bool combined = false, bool stale = false,
                  GroupBudget budget = GroupBudget::DEFAULT, AllocationProbe *probe = nullptr) {
    ProbeLifetime accountingScope(probe);
    using E = detail::EventSelection;
    const bool candle = type == api::EventType::CANDLE;
    const bool derivedQuote = combined && type == api::EventType::QUOTE;
    const auto selection = static_cast<E>((1U << std::to_underlying(type)) | (combined ? unsigned(E::ORDER) : 0U));
    INFO("native event type ", std::to_underlying(type), " combined ", combined);
    std::optional<qd::events::CandleSymbol> application;
    std::shared_ptr<qd::core::detail::RecordByteState> child;
    const std::u16string physical = candle ? u"LONG-CANDLE&Q{dt=custom-market,pl=2.50,price=A}" : u"LONG-MARKET-MAKER";
    const bool pair = budget != GroupBudget::DEFAULT;
    auto second = physical;
    second.back() = u'2';
    std::vector<std::u16string> seen;
    {
        api::RuntimeOptions options;
        options.dnsServers.push_back({{127, 0, 0, 1}});
        api::EndpointOptions epOptions;
        const auto lane = detail::splitMixedEventSelection(selection, false);
        epOptions.contract = derivedQuote                         ? api::DeliveryContract::TICKER
                             : (candle || unsigned(lane.history)) ? api::DeliveryContract::HISTORY
                             : unsigned(lane.stream)              ? api::DeliveryContract::STREAM
                                                                  : api::DeliveryContract::TICKER;
        epOptions.maximumAttempts = 1;
        const auto profile = detail::prepareReceivingProfile(options, epOptions, "127.0.0.1", 12345, true);
        const auto &plan = detail::receivingEventPlan(profile, selection);
        auto endpoint = std::make_shared<detail::EndpointPort>();
        endpoint->options = epOptions;
        endpoint->connectionIntent = true;
        endpoint->activeDeliveryRevision = endpoint->connectionRevision = 1;
        auto port = std::make_shared<detail::SubscriptionPort>();
        port->endpoint = endpoint;
        port->statistics = std::make_shared<qd::core::detail::DeliveryStatisticsState>();
        port->changes = std::make_shared<detail::SubscriptionChangeDomain>();
        port->listenerLedger = std::make_shared<detail::ListenerLedger>();
        port->callbackPool = std::make_shared<detail::CallbackSlotPool>(1, 1);
        port->callbackSlot = port->callbackPool->assign();
        port->eventDelivery = combined ? detail::EventDelivery::REGISTERED : static_cast<detail::EventDelivery>(type);
        std::size_t calls = 0;
        auto listeners = std::make_shared<detail::ListenerSnapshot>();
        ++port->listenerLedger->count;
        const auto listener = [&](const auto &events) {
            ++calls;
            using Value = typename std::remove_cvref_t<decltype(events)>::value_type;
            REQUIRE(events.size() == (combined ? 5 : 1));
            CHECK(port->statistics->snapshot().inFlightEvents == events.size());

            if constexpr (std::is_same_v<Value, qd::events::Candle>) {
                REQUIRE(events[0].eventSymbol);
                application = events[0].eventSymbol;
                CHECK(application->getDataType() == qd::events::CandleDataType(u"custom-market"));
            } else if constexpr (std::is_same_v<Value, api::RegisteredEvent>) {
                if (derivedQuote)
                    REQUIRE(std::holds_alternative<qd::events::Quote>(events[0]));

                for (unsigned index = derivedQuote ? 1 : 0; index < (derivedQuote ? 5 : 4); ++index) {
                    REQUIRE(std::holds_alternative<qd::events::Order>(events[index]));
                    const auto &order = std::get<qd::events::Order>(events[index]);
                    CHECK((order.symbol == physical || (pair && order.symbol == second)));

                    if (!derivedQuote)
                        CHECK(order.marketMaker == u"ABCD");
                }

                if (!derivedQuote) {
                    REQUIRE(std::holds_alternative<qd::events::MarketMaker>(events[4]));
                    const auto &maker = std::get<qd::events::MarketMaker>(events[4]);
                    CHECK(maker.getMarketMaker() == u"ABCD");
                    seen.push_back(maker.symbol);

                    for (unsigned i = 0; i < 4; ++i)
                        CHECK(std::get<qd::events::Order>(events[i]).symbol == maker.symbol);
                }
            } else {
                CHECK(api::RegisteredEvent(std::in_place_type<Value>).index() == std::to_underlying(type));

                if constexpr (requires { events[0].symbol; })
                    CHECK(events[0].symbol == physical);
            }
        };
        auto box = combined ? std::make_shared<detail::ListenerBox>(
                                  port->listenerLedger, api::Subscription<api::RegisteredEvent>::Listener(listener))
                            : nativeListener(type, port->listenerLedger, listener);
        listeners->push_back({1, std::move(box)});
        port->listeners = listeners;
        auto receiverWork = plan.work;
        std::array<qd::client::PreparedSubscriptionBinding, detail::MAXIMUM_RECEIVING_BINDINGS> bindings{};
        REQUIRE(detail::copyReceivingBindings(profile, plan, bindings, receiverWork));
        const auto chosen = std::span(bindings).first(plan.bindingCount);
        auto fixed = detail::typedRegistrationBytes(selection, false, false);

        for (const auto &binding : chosen)
            fixed += qd::client::detail::registrationRouteBytes(profile.schema, binding);

        // Every one of the five final DTOs has an owning long symbol. Its four-unit MMID is inline.
        const auto symbolBytes = *qd::events::detail::owned_fields::textRequest(
            qd::events::detail::owned_fields::buildProfile(), physical.size());
        const auto oneRow = 5 * (sizeof(api::RegisteredEvent) + symbolBytes);
        const auto capacity = pair ? fixed + oneRow - (budget == GroupBudget::SHORT ? 1 : 0) : 2 * 1024 * 1024;
        child = std::make_shared<qd::core::detail::RecordByteState>(capacity);

        if (probe) {
            probe->child = child.get();
            probe->fixed = fixed;
        }

        port->receivingGrants.callback = child;
        auto work = profile.queueWork;
        auto queue = detail::createReceivingQueue(profile, work);
        REQUIRE(queue);
        auto observer = std::make_shared<ObserveTypedPreparation>();
        observer->allocations = probe;
        auto consumer = detail::makeTypedRegistrationConsumer(port, plan.projectionWork, profile.family, nullptr,
                                                              observer->real, fixed, profile.queueWork);
        qd::client::detail::ReceiverGrantOpen admission{port->receivingGrants};
        work = profile.queueWork;
        auto handle = qd::client::detail::openObservedSubscriptionReceiver(
            *queue, profile.schema, profile.family, profile.recoveryOptions.selectors, chosen, consumer, plan.limits,
            profile.clientLimits, receiverWork, work, nullptr, observer, &admission);
        REQUIRE(handle);
        REQUIRE(child->used == fixed);
        const auto first = std::ranges::find_if(chosen, [&](const auto &binding) {
            return binding.kind == static_cast<qd::client::PreparedEventKind>(type) &&
                   binding.projection == qd::events::EventProjection::NATIVE;
        });
        REQUIRE(first != chosen.end());
        const auto id = first->localId;
        const auto &record = profile.schema.records()[id];
        const auto ctx = profile.schema.recordContext(id);
        const auto mask = combined ? qd::core::ALL_DELIVERY_PROJECTIONS : qd::core::NATIVE_DELIVERY_PROJECTION;
        const auto bound =
            epOptions.contract == api::DeliveryContract::HISTORY ? std::optional<std::int64_t>(0) : std::nullopt;
        std::vector<qd::core::SubscriptionRequest> keys{{{ctx, physical}, bound, mask}};

        if (pair)
            keys.push_back({{ctx, second}, bound, mask});

        const auto pump = [&](bool callbacks, auto &&done) {
            for (int i = 0; i < 1024 && !done(); ++i) {
                work = profile.queueWork;
                const auto step = callbacks ? queue->progress(work) : queue->progressWithoutCallbacks(work);
                REQUIRE(step);
            }

            INFO("queue diagnostic=", static_cast<int>(port->diagnostic.code), " stage=", port->diagnostic.stage);
            REQUIRE(done());
        };
        const auto replace = [&] {
            port->statistics->submittedDesiredRevision = port->revision;
            auto submit = profile.submitWork;
            auto ticket = handle->replace(keys, submit);
            REQUIRE(ticket);
            pump(false, [&] {
                return ticket->result() && handle->state() == qd::mux::QueueClientState::ACTIVE;
            });
        };
        replace();
        std::vector<qd::core::FieldValueView> fields;

        for (const auto &field : record.fields)
            fields.push_back({static_cast<qd::core::SerialFieldType>(field.serialTypeId), 0, {}, {}});

        if (candle) {
            fields[0].raw = 7;
            fields[1].raw = 3;
        } else {
            for (const auto &lookup : record.lookups) {
                if (lookup.name == u"MMID")
                    fields[lookup.fieldId].raw = 0x41424344;

                if (lookup.name == u"MMExchange")
                    fields[lookup.fieldId].raw = u'Q';
            }
        }

        auto liveWork = profile.endpoint.settings().budgets.protocolTurn;
        auto source =
            qd::protocol::detail::LocalEventOwner::create(profile.endpoint.settings().budgets.session, liveWork);
        REQUIRE(source);
        const auto message =
            epOptions.contract == api::DeliveryContract::HISTORY  ? qd::protocol::LiveDataMessage::HISTORY_DATA
            : epOptions.contract == api::DeliveryContract::TICKER ? qd::protocol::LiveDataMessage::TICKER_DATA
                                                                  : qd::protocol::LiveDataMessage::STREAM_DATA;
        const qd::protocol::detail::LocalStreamRow row{id, ctx, physical, fields, {}, bound ? 12 : 0};
        liveWork = profile.endpoint.settings().budgets.protocolTurn;
        const std::array rows{row, qd::protocol::detail::LocalStreamRow{id, ctx, second, fields, {}, row.flags}};
        auto event = source->stream(std::span(rows).first(pair ? 2 : 1), liveWork, false, message);
        REQUIRE(event);
        bool admitted = false;
        pump(false, [&] {
            if (!admitted) {
                work = profile.queueWork;
                auto result = queue->admit(std::move(*event), work);
                REQUIRE((result || result.error().error == qd::mux::QueueError::BUSY));
                admitted = result.has_value();
            }

            return admitted && queue->resources(*handle)->queuedRecords == (pair ? 2 : 1);
        });

        if (probe && probe->fail) {
            pump(true, [&] {
                return observer->aborts == 1;
            });
            CHECK(port->diagnostic.code == api::ErrorCode::ALLOCATION_FAILURE);
            CHECK(endpoint->diagnostic.code == api::ErrorCode::NONE);
            CHECK(observer->commits == 0);
            CHECK(calls == 0);
            CHECK_FALSE(application);
            CHECK(queue->resources(*handle)->queuedRecords == 1);
            CHECK(port->statistics->snapshot().pendingEvents == 1);
            CHECK(port->statistics->snapshot().inFlightEvents == 0);
            CHECK(child->used == fixed);

            return;
        }

        if (pair) {
            {
                qd::core::detail::RecordByteReservation occupation(child, budget == GroupBudget::EXACT ? 1 : 0);
                pump(true, [&] {
                    return observer->aborts == 1;
                });
                CHECK(observer->commits == 0);
                CHECK(queue->resources(*handle)->queuedRecords == 2);
                CHECK(port->statistics->snapshot().pendingEvents == 10);
                CHECK(port->statistics->snapshot().inFlightEvents == 0);
                CHECK(calls == 0);

                if (budget == GroupBudget::SHORT) {
                    REQUIRE(port->diagnostic.receivingResource);
                    CHECK(port->diagnostic.receivingResource->cause == api::ReceivingResourceCause::OVERSIZED);
                    CHECK(child->used == fixed);

                    return;
                }

                CHECK(port->diagnostic.code == api::ErrorCode::NONE);
                CHECK(child->used == fixed + 1);
            }
            pump(true, [&] {
                return calls == 1;
            });
            CHECK(observer->accepted.back() == 1);
            CHECK(observer->offers.back() == 2);
            CHECK(queue->resources(*handle)->queuedRecords == 1);
            CHECK(port->statistics->snapshot().pendingEvents == 5);
            CHECK(port->statistics->snapshot().deliveredEvents.value == 5);
            CHECK(child->used == fixed);
        }

        if (stale) {
            ++port->revision;
            pump(true, [&] {
                return observer->commits == 1;
            });
            CHECK(calls == 0);
            CHECK(port->statistics->snapshot().discardedEvents.value == 5);
            CHECK(port->statistics->historyReplayRequired);
            CHECK(child->used == fixed);
            replace();
        }

        pump(true, [&] {
            return calls == (pair ? 2 : 1);
        });
        CHECK(observer->commits == ((stale || pair) ? 2 : 1));
        CHECK(observer->aborts == (pair ? 1 : 0));
        CHECK(port->statistics->snapshot().deliveredEvents.value == (pair ? 10 : combined ? 5 : 1));

        if (pair) {
            CHECK(child->peak == child->capacity);
            CHECK(seen.size() == 2);
            CHECK(std::ranges::count(seen, physical) == 1);
            CHECK(std::ranges::count(seen, second) == 1);
        }

        CHECK(port->statistics->snapshot().inFlightEvents == 0);
        CHECK(port->statistics->snapshot().pendingEvents == 0);
        CHECK((child->used > fixed) == candle);
    }

    if (candle) {
        REQUIRE(application);
        REQUIRE(application->getSymbol());
        CHECK(application->getSymbol()->starts_with(u"LONG-CANDLE"));
        CHECK(child->used > 0);
        application.reset();
    }

    CHECK(child->used == 0);
}

} // namespace

TEST_CASE("funded graph constructs every concrete DTO through its actual family and one complete row") {
    static_assert(std::variant_size_v<api::RegisteredEvent> == 25);

    for (unsigned index = 0; index < std::variant_size_v<api::RegisteredEvent>; ++index)
        runFundedRow(static_cast<api::EventType>(index));
}

TEST_CASE("every real Candle allocation during packet pricing and construction precedes commit and stays paid") {
    AllocationProbe success{};
    runFundedRow(api::EventType::CANDLE, false, false, GroupBudget::DEFAULT, &success);
    REQUIRE(success.calls > 1);
    CHECK(success.fullyPaid);
    CHECK(success.releases == success.calls);
    CHECK(success.live == 0);

    for (std::size_t ordinal = 1; ordinal <= success.calls; ++ordinal) {
        INFO("Candle actual allocation=", ordinal, " of ", success.calls);
        AllocationProbe failure{ordinal};
        runFundedRow(api::EventType::CANDLE, false, false, GroupBudget::DEFAULT, &failure);
        CHECK(failure.calls == ordinal);
        CHECK(failure.fullyPaid);
        CHECK(failure.releases + 1 == ordinal);
        CHECK(failure.live == 0);
    }
}

TEST_CASE("funded registered rows preserve all derived outputs and HISTORY replay") {
    SUBCASE("MarketMaker and four derived Orders") {
        runFundedRow(api::EventType::MARKET_MAKER, true);
    }
    SUBCASE("stale revision discards then replays MarketMaker and four derived Orders") {
        runFundedRow(api::EventType::MARKET_MAKER, true, true);
    }
    SUBCASE("one byte short refuses all five outputs with both source rows pending") {
        runFundedRow(api::EventType::MARKET_MAKER, true, false, GroupBudget::SHORT);
    }
    SUBCASE("one eligible group at exact capacity survives another complete row without splitting its mask") {
        runFundedRow(api::EventType::MARKET_MAKER, true, false, GroupBudget::EXACT);
    }
    SUBCASE("Quote and four derived Orders") {
        runFundedRow(api::EventType::QUOTE, true);
    }
}

TEST_CASE("adopted TCP RecoveryCore installs the paid typed preparer and delivers two exact wire rows") {
    namespace tr = qd::transport;
    auto bootstrap = tr::RuntimeBootstrap::create();
    REQUIRE(bootstrap);
    const auto source = qd::events::defaultQuoteSchema({16, 256, 256, 128, 8192});
    REQUIRE(source);
    const std::u16string symbol = u"PROVED-WIRE-SYMBOL";
    std::vector<qd::core::FieldValue> values;

    for (const auto &field : source->records()[0].fields)
        values.push_back({static_cast<qd::core::SerialFieldType>(field.serialTypeId), 0});

    const std::array rows{qd::connect_tests::Record{symbol, values}, qd::connect_tests::Record{symbol, values}};
    const std::array wanted{symbol};
    qd::connect_tests::Peer peer(*source, rows, wanted);
    api::RuntimeOptions options;
    options.dnsServers.push_back({{127, 0, 0, 1}});
    api::EndpointOptions epOptions;
    epOptions.contract = api::DeliveryContract::STREAM;
    epOptions.maximumAttempts = 1;
    auto profile = detail::prepareReceivingProfile(options, epOptions, "127.0.0.1", peer.port());
    const auto &plan = detail::receivingEventPlan(profile, detail::EventSelection::QUOTE);
    auto endpoint = std::make_shared<detail::EndpointPort>();
    endpoint->connectionIntent = true;
    endpoint->activeDeliveryRevision = endpoint->connectionRevision = 1;
    auto port = std::make_shared<detail::SubscriptionPort>();
    port->endpoint = endpoint;
    port->statistics = std::make_shared<qd::core::detail::DeliveryStatisticsState>();
    port->changes = std::make_shared<detail::SubscriptionChangeDomain>();
    port->eventDelivery = detail::EventDelivery::QUOTE;
    port->listenerLedger = std::make_shared<detail::ListenerLedger>();
    std::size_t calls = 0;
    auto listeners = std::make_shared<detail::ListenerSnapshot>();
    ++port->listenerLedger->count;
    listeners->push_back({1, std::make_shared<detail::ListenerBox>(
                                 port->listenerLedger, api::Subscription<qd::events::Quote>::Listener([&](auto batch) {
                                     ++calls;
                                     REQUIRE(batch.size() == 1);
                                     CHECK(batch[0].symbol == symbol);
                                     CHECK(port->statistics->snapshot().inFlightEvents == 1);
                                 }))});
    port->listeners = listeners;
    std::array<qd::client::PreparedSubscriptionBinding, detail::MAXIMUM_RECEIVING_BINDINGS> bindings{};
    auto rw = plan.work;
    REQUIRE(detail::copyReceivingBindings(profile, plan, bindings, rw));
    const auto selected = std::span(bindings).first(plan.bindingCount);
    auto fixed = detail::typedRegistrationBytes(detail::EventSelection::QUOTE, false, false);

    for (const auto &route : selected)
        fixed += qd::client::detail::registrationRouteBytes(profile.schema, route);

    const auto capacity =
        fixed + sizeof(qd::events::Quote) +
        *qd::events::detail::owned_fields::textRequest(qd::events::detail::owned_fields::buildProfile(), symbol.size());
    port->receivingGrants.callback = std::make_shared<qd::core::detail::RecordByteState>(capacity);
    auto work = profile.queueWork;
    auto queue = detail::createReceivingQueue(profile, work);
    REQUIRE(queue);
    tr::RecoveryQueues queues;
    queues.stream.emplace(std::move(*queue));
    auto preparation = profile.preparationWork;
    auto tcp = tr::TcpRecovery::create(*bootstrap, *profile.endpoint.network(), std::move(profile.blueprint),
                                       std::move(queues), profile.recoveryOptions, preparation);
    REQUIRE(tcp);
    auto &core = tr::detail::TcpRecoveryFactory::core(*tcp);
    auto observer = std::make_shared<ObserveTypedPreparation>();
    auto consumer = detail::makeTypedRegistrationConsumer(port, plan.projectionWork, profile.family, nullptr,
                                                          observer->real, fixed, profile.queueWork);
    qd::client::detail::ReceiverGrantOpen admission{port->receivingGrants};
    admission.preparation = observer;
    work = profile.queueWork;
    auto handle = core.openSubscriptionReceiver(profile.family, selected, consumer, plan.limits, profile.clientLimits,
                                                rw, work, nullptr, &admission);
    REQUIRE(handle);
    REQUIRE(port->receivingGrants.callback->used == fixed);
    const std::array request{
        qd::core::SubscriptionRequest{{profile.schema.recordContext(selected[0].localId), symbol}, {}}};
    auto submit = profile.submitWork;
    auto ticket = handle->replace(request, submit);
    REQUIRE(ticket);
    REQUIRE(tcp->start());
    const auto pump = [&](auto &&done) {
        const auto deadline = std::chrono::steady_clock::now() + 10s;

        while (!done() && !peer.failed() && std::chrono::steady_clock::now() < deadline) {
            auto turn = profile.turnWork;
            const auto step = tcp->poll(turn);
            REQUIRE(step);

            if (!done())
                std::this_thread::sleep_for(1ms);
        }

        INFO("recovery=", core.status().first.stage, " subscription=", port->diagnostic.stage);
        REQUIRE_FALSE(peer.failed());
        REQUIRE(done());
    };
    pump([&] {
        return calls == 2;
    });
    CHECK(observer->commits == 2);
    CHECK(observer->aborts == 0);
    CHECK(peer.adds() == 1);
    CHECK(port->statistics->snapshot().deliveredEvents.value == 2);
    CHECK(port->statistics->snapshot().inFlightEvents == 0);
    CHECK(port->receivingGrants.callback->used == fixed);
    REQUIRE(tcp->requestStop());
    pump([&] {
        return core.status().terminal.has_value();
    });
}
