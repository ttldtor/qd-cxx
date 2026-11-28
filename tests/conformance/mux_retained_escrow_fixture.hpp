// Copyright (c) 2026 ttldtor.
// SPDX-License-Identifier: BSL-1.0
#pragma once
#include "../../src/mux/publisher_stream_batch.hpp"
#include <atomic>
#include <functional>

namespace org::ttldtor::qdcxx::test {
struct EscrowDeleteGate {
    std::atomic<void *> &pointer;
    std::atomic<bool> &entered;
    std::atomic<bool> &resume;
};

struct EscrowSource {
    mux::MuxQueue &queue;
    core::LocalSchema &schema;
    mux::ClientLimits limits;
    mux::QueueWork (*turn)();
    mux::QueueSubmitWork (*submitTurn)();
    void *context;
    void (*submit)(void *);
    bool &fault;
    std::size_t &allowance;
    std::size_t &requests;
    EscrowDeleteGate deleting;
};

protocol::LiveLimits escrowLiveLimits();
protocol::LiveWork escrowLiveWork();
protocol::LiveEvent receiveEscrowRow(protocol::LiveSession &session, std::int32_t value);

void withEscrowSource(const std::function<void(EscrowSource &)> &run, bool shared = true);

/** Real queue and existing per-thread allocation interceptor for one synchronous test callback. */
struct EscrowFixture {
    mux::MuxQueue &queue;
    mux::MuxHandle &handle;
    mux::QueueWork (*turn)();
    std::function<void()> submitPair;
    bool &fault;
    std::size_t &allowance;
    std::size_t &requests;
    EscrowDeleteGate deleting;

    const core::LocalSchema &schema;
    void until(const std::function<bool()> &ready) const;
};

void withEscrowFixture(bool compact, const std::shared_ptr<mux::detail::PublisherStreamConsumer> &consumer,
                       const std::function<void(const EscrowFixture &)> &run, bool shared = true);
} // namespace org::ttldtor::qdcxx::test
