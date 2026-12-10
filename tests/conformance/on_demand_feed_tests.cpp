// Copyright (c) 2026 ttldtor.
// SPDX-License-Identifier: BSL-1.0
#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include "../../src/api/on_demand_playback_clock.hpp"
#include "../../src/api/on_demand_source.hpp"
#include "../../src/api/receiving_byte_catalog.hpp"
#include "../../src/protocol/shared_record_access.hpp"
#include "../../src/transport/bootstrap_lease.hpp"
#include "../fixtures/ondemand/fixture.hpp"
#include "connect_peer.hpp"
#include "qd/api/feed.hpp"
#include "qd/protocol/subscription_writer.hpp"
#include "receiving_byte_endpoint_fixture.hpp"
#include "recovery_test_peer.hpp"
#include "source_allocation_fault.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <doctest/doctest.h>
#include <limits>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace {
namespace q = org::ttldtor::qdcxx;
namespace api = q::api;
namespace fixture = q::test::ondemand;
using namespace std::chrono_literals;

constexpr std::string_view START_HEADER = "X-OnDemand-StartTime: 2024-02-12T14:30:05.000Z";
constexpr auto START = std::chrono::sys_time{std::chrono::milliseconds{1707748205000}};
constexpr auto WAIT = 8s;

std::vector<std::byte> unhex(std::string_view text) {
    std::vector<std::byte> bytes;
    const auto digit = [](char value) {
        return value <= '9' ? value - '0' : value - 'a' + 10;
    };

    for (std::size_t i = 0; i < text.size(); i += 2)
        bytes.push_back(static_cast<std::byte>(16 * digit(text[i]) + digit(text[i + 1])));

    return bytes;
}

void append(std::vector<std::byte> &bytes, std::string_view text) {
    const auto input = std::as_bytes(std::span(text));
    bytes.insert(bytes.end(), input.begin(), input.end());
}

std::vector<std::byte> response(std::string_view headers, std::vector<std::byte> body = {}) {
    std::vector<std::byte> bytes;
    append(bytes, headers);
    bytes.insert(bytes.end(), body.begin(), body.end());

    return bytes;
}

std::vector<std::byte> binaryResponse(std::string_view hex) {
    auto body = unhex(hex);
    const auto headers = std::string("HTTP/1.1 200 OK\r\nContent-Type: application/octet-stream\r\nContent-Length: ") +
                         std::to_string(body.size()) + "\r\n\r\n";

    return response(headers, std::move(body));
}

std::size_t requestLength() {
    constexpr std::string_view HEADER =
        "POST /MarketDataReplay HTTP/1.1\r\nHost: 127.0.0.1:0\r\n"
        "Content-Type: application/octet-stream\r\nAccept: application/octet-stream\r\n"
        "X-OnDemand-StartTime: 2024-02-12T14:30:05.000Z\r\nContent-Length: 131\r\nConnection: close\r\n\r\n";

    return HEADER.size() + fixture::REQUEST.size() / 2;
}

q::test::TcpPeerConfig peerConfig(std::vector<std::byte> reply, bool hold = false) {
    q::test::TcpPeerConfig config;
    config.sessions.resize(1);
    auto &session = config.sessions.front();
    // Allow one through five port digits. The peer retains the remaining bytes through client EOF.
    session.clientBytesToRead = requestLength();
    session.replyBytes = std::move(reply);
    session.waitForControllerReply = hold;
    session.waitForClientClose = !hold;

    return config;
}

q::test::TcpPeerConfig livePeerConfig() {
    constexpr q::core::SchemaLimits LIMITS{16, 128, 256, 128, 16384};
    const auto schema = q::events::defaultQuoteSchema(LIMITS);
    REQUIRE(schema);
    constexpr auto FAMILY = q::core::SubscriptionFamily::TICKER;
    q::test::TcpPeerConfig result;
    result.lifetime = 20s;
    result.sessions.resize(2);

    for (std::size_t i = 0; i < result.sessions.size(); ++i) {
        std::vector<q::core::FieldValue> values;

        for (const auto &field : schema->records().front().fields) {
            const auto type = static_cast<q::core::SerialFieldType>(field.serialTypeId);
            std::int64_t raw = 0;

            if (type == q::core::SerialFieldType::TIME_SECONDS)
                raw = 42 + static_cast<std::int64_t>(i);

            if (type == q::core::SerialFieldType::UTF_CHAR)
                raw = u'Q';

            values.push_back({type, raw});
        }

        auto &session = result.sessions[i];
        session.initialBytes = q::connect_tests::fixturePeerPrefix(*schema, FAMILY);
        const std::array<q::connect_tests::Record, 1> records{{{u"MOCK", std::move(values)}}};
        session.replyBytes = q::connect_tests::fixturePeerData(records, FAMILY, true);
        session.readThroughMessage = std::to_underlying(q::protocol::SubscriptionMessage::TICKER_ADD);
        session.waitForClientClose = true;
    }

    return result;
}

class ManualExecutor final : public api::CallbackExecutor {
    std::mutex mutex_;
    std::optional<api::CallbackTask> task_;

    public:
    api::CallbackPostResult post(api::CallbackTask next) override {
        std::lock_guard lock(mutex_);
        task_.emplace(std::move(next));

        return api::CallbackPostResult::ACCEPTED;
    }

    bool ready() {
        std::lock_guard lock(mutex_);

        return task_.has_value();
    }

    api::CallbackTask take() {
        std::lock_guard lock(mutex_);
        auto result = std::move(*task_);
        task_.reset();

        return result;
    }
};

api::RuntimeOptions runtimeOptions() {
    api::RuntimeOptions options;
    options.dnsServers.push_back({{127, 0, 0, 1}});

    return options;
}

template <class Predicate> bool eventually(Predicate predicate) {
    const auto deadline = std::chrono::steady_clock::now() + WAIT;

    while (std::chrono::steady_clock::now() < deadline) {
        if (predicate())
            return true;

        std::this_thread::sleep_for(1ms);
    }

    return false;
}
} // namespace

TEST_CASE("OnDemand fetches the exact Java request and delivers two historical Quotes at 1x") {
    struct Arrival {
        q::events::Quote quote;
        std::chrono::steady_clock::time_point time;
    };

    q::test::OwnedTcpPeer peer(peerConfig(binaryResponse(fixture::RESPONSE_750MS)));
    REQUIRE(peer.port() != 0);
    std::vector<Arrival> arrivals;
    api::ApiRuntime runtime(runtimeOptions());
    api::EndpointOptions options;
    options.pollInterval = 30s;
    const auto endpoint = runtime.createEndpoint(options);
    const auto subscription = endpoint->getFeed()->createSubscription<q::events::Quote>();
    subscription->addSymbols("MOCK");
    subscription->addEventListener([&](std::span<const q::events::Quote> quotes) {
        for (const auto &quote : quotes)
            arrivals.push_back({quote, std::chrono::steady_clock::now()});
    });
    endpoint->connectOnDemand(peer.port(), u"MOCK", START);
    const auto completed = endpoint->awaitState(api::EndpointState::CLOSED, std::chrono::steady_clock::now() + WAIT);
    INFO(completed.diagnostic.stage);
    REQUIRE(completed.status == api::WaitStatus::REACHED);
    const auto closed = endpoint->closeAndAwaitTermination();
    CHECK(closed.drained);
    CHECK(closed.diagnostic.code == api::ErrorCode::NONE);
    REQUIRE(arrivals.size() == 2);
    const auto &first = arrivals.front();
    const auto &last = arrivals.back();
    CHECK(first.quote.symbol == u"MOCK");
    CHECK(first.quote.eventTime == START.time_since_epoch().count());
    CHECK(first.quote.getBidPrice() == 12.25);
    CHECK(first.quote.getAskPrice() == 12.50);
    CHECK(first.quote.getBidSizeAsDouble() == 10);
    CHECK(first.quote.getAskSizeAsDouble() == 20);
    CHECK(first.quote.bidExchangeCode == u'Q');
    CHECK(last.quote.eventTime == first.quote.eventTime + 750);
    CHECK(last.quote.getBidPrice() == 13.25);
    CHECK(last.quote.getAskPrice() == 13.50);
    CHECK(last.time - first.time >= 500ms);
    CHECK(endpoint->getStatistics().connection.sourceEpoch.has_value());

    REQUIRE(eventually([&] {
        return peer.snapshot().finished;
    }));
    const auto wire = peer.snapshot();
    CHECK(wire.error == q::test::TcpPeerError::NONE);
    REQUIRE(wire.sessions.size() == 1);
    const auto &received = wire.sessions.front().received;
    const std::string_view text(reinterpret_cast<const char *>(received.data()), received.size());
    REQUIRE(text.starts_with("POST /MarketDataReplay HTTP/1.1\r\n"));
    CHECK(text.contains(START_HEADER));
    const auto separator = text.find("\r\n\r\n");
    REQUIRE(separator != std::string_view::npos);
    const auto expected = unhex(fixture::REQUEST);
    const auto body = std::span(received).subspan(separator + 4);
    CHECK(text.contains("Content-Length: 131\r\n"));
    const auto mismatch = std::ranges::mismatch(body, expected);
    CAPTURE(body.size());
    CAPTURE(expected.size());
    CAPTURE(mismatch.in1 - body.begin());

    if (mismatch.in1 != body.end() && mismatch.in2 != expected.end()) {
        CAPTURE(std::to_integer<unsigned>(*mismatch.in1));
        CAPTURE(std::to_integer<unsigned>(*mismatch.in2));
        CHECK(*mismatch.in1 == *mismatch.in2);
    }

    CHECK(std::ranges::equal(body, expected));
}

TEST_CASE("OnDemand refuses invalid HTTP and response framing before a historical epoch") {
    constexpr std::string_view COMPRESSED_RESPONSE =
        "34020109626c6f636b732e677a272600044d4f434b0051f065ca2b6880419388ff058051c04c9b0a05805187da1482ee22864080a0";
    const std::array cases{
        std::pair{response("HTTP/1.1 401 Unauthorized\r\nContent-Length: 0\r\n\r\n"), "ondemand-access-refused"},
        std::pair{response("HTTP/1.1 200 OK\r\nContent-Type: application/octet-stream\r\nContent-Length: 1\r\n"
                           "content-length: 1\r\n\r\nX"),
                  "ondemand-http-framing"},
        std::pair{binaryResponse(COMPRESSED_RESPONSE), "ondemand-compression"}};

    for (const auto &[bytes, stage] : cases) {
        q::test::OwnedTcpPeer peer(peerConfig(bytes));
        REQUIRE(peer.port() != 0);
        std::atomic<unsigned> callbacks{0};
        api::ApiRuntime runtime(runtimeOptions());
        const auto endpoint = runtime.createEndpoint();
        const auto subscription = endpoint->getFeed()->createSubscription<q::events::Quote>();
        subscription->addSymbols("MOCK");
        subscription->addEventListener([&](auto) {
            ++callbacks;
        });
        CHECK_THROWS_AS(endpoint->connectOnDemand(peer.port(), u"*", START), api::Error);
        CHECK(endpoint->getState() == api::EndpointState::NOT_CONNECTED);
        endpoint->connectOnDemand(peer.port(), u"MOCK", START);
        REQUIRE(endpoint->awaitState(api::EndpointState::FAILED, std::chrono::steady_clock::now() + WAIT).status ==
                api::WaitStatus::REACHED);
        const auto closed = endpoint->closeAndAwaitTermination();
        CHECK(closed.diagnostic.stage == stage);
        CHECK_FALSE(endpoint->getStatistics().connection.sourceEpoch);
        CHECK(callbacks.load() == 0);
    }
}

TEST_CASE("OnDemand completes HTTP framing across three peer-gated socket reads") {
    const auto bytes = binaryResponse(fixture::RESPONSE_750MS);
    const auto middle = bytes.size() - 25;
    constexpr std::size_t HEADER_PREFIX = 22;
    auto config = peerConfig({});
    auto &wire = config.sessions.front();
    wire.replyBytes.assign(bytes.begin(), bytes.begin() + HEADER_PREFIX);
    wire.stagedBytes.emplace_back(bytes.begin() + HEADER_PREFIX, bytes.begin() + middle);
    wire.stagedBytes.emplace_back(bytes.begin() + middle, bytes.end());
    q::test::OwnedTcpPeer peer(std::move(config));
    REQUIRE(peer.port() != 0);
    std::atomic<unsigned> quotes{0};
    api::ApiRuntime runtime(runtimeOptions());
    const auto endpoint = runtime.createEndpoint();
    const auto subscription = endpoint->getFeed()->createSubscription<q::events::Quote>();
    subscription->addSymbols("MOCK");
    subscription->addEventListener([&](auto batch) {
        quotes.fetch_add(static_cast<unsigned>(batch.size()));
    });
    endpoint->connectOnDemand(peer.port(), u"MOCK", START);
    REQUIRE(eventually([&] {
        return peer.snapshot().sessions.front().replyBytesWritten == HEADER_PREFIX;
    }));
    CHECK(endpoint->getState() == api::EndpointState::CONNECTING);
    std::this_thread::sleep_for(125ms);
    peer.allowStages(0, 1);
    REQUIRE(eventually([&] {
        return peer.snapshot().sessions.front().stagedBytesWritten == middle - HEADER_PREFIX;
    }));
    CHECK_FALSE(endpoint->getStatistics().connection.sourceEpoch);
    std::this_thread::sleep_for(125ms);
    peer.allowStages(0, 2);
    const auto result = endpoint->awaitState(api::EndpointState::CLOSED, std::chrono::steady_clock::now() + WAIT);
    INFO(result.diagnostic.stage);
    REQUIRE(result.status == api::WaitStatus::REACHED);
    CHECK(endpoint->closeAndAwaitTermination().drained);
    CHECK(quotes.load() == 2);
}

TEST_CASE("OnDemand refuses an EOF one byte before the declared HTTP body boundary") {
    auto bytes = binaryResponse(fixture::RESPONSE_750MS);
    bytes.pop_back();
    auto config = peerConfig(std::move(bytes));
    config.sessions.front().finishWrites = true;
    q::test::OwnedTcpPeer peer(std::move(config));
    REQUIRE(peer.port() != 0);
    std::atomic<unsigned> callbacks{0};
    api::ApiRuntime runtime(runtimeOptions());
    const auto endpoint = runtime.createEndpoint();
    const auto subscription = endpoint->getFeed()->createSubscription<q::events::Quote>();
    subscription->addSymbols("MOCK");
    subscription->addEventListener([&](auto) {
        ++callbacks;
    });
    endpoint->connectOnDemand(peer.port(), u"MOCK", START);
    const auto result = endpoint->awaitState(api::EndpointState::FAILED, std::chrono::steady_clock::now() + WAIT);
    INFO(result.diagnostic.stage);
    REQUIRE(result.status == api::WaitStatus::REACHED);
    CHECK(result.diagnostic.code == api::ErrorCode::PROTOCOL_FAILURE);
    CHECK(result.diagnostic.stage == "ondemand-response-truncated");
    CHECK_FALSE(endpoint->getStatistics().connection.sourceEpoch);
    static_cast<void>(endpoint->closeAndAwaitTermination());
    CHECK(callbacks.load() == 0);
}

TEST_CASE("OnDemand refuses a complete response that does not cover the requested start") {
    q::test::OwnedTcpPeer peer(peerConfig(binaryResponse(fixture::RESPONSE_750MS)));
    REQUIRE(peer.port() != 0);
    std::atomic<unsigned> callbacks{0};
    api::ApiRuntime runtime(runtimeOptions());
    const auto endpoint = runtime.createEndpoint();
    const auto subscription = endpoint->getFeed()->createSubscription<q::events::Quote>();
    subscription->addSymbols("MOCK");
    subscription->addEventListener([&](auto) {
        ++callbacks;
    });
    endpoint->connectOnDemand(peer.port(), u"MOCK", START + 60s);
    const auto result = endpoint->awaitState(api::EndpointState::FAILED, std::chrono::steady_clock::now() + WAIT);
    INFO(result.diagnostic.stage);
    REQUIRE(result.status == api::WaitStatus::REACHED);
    CHECK(result.diagnostic.code == api::ErrorCode::PROTOCOL_FAILURE);
    CHECK(result.diagnostic.stage == "ondemand-response");
    CHECK_FALSE(endpoint->getStatistics().connection.sourceEpoch);
    CHECK_FALSE(endpoint->getOnDemandPlayback()->covered);
    static_cast<void>(endpoint->closeAndAwaitTermination());
    CHECK(callbacks.load() == 0);
}

TEST_CASE("OnDemand catches up a pre-cut Quote and fences the next Quote on callback close") {
    q::test::OwnedTcpPeer peer(peerConfig(binaryResponse(fixture::RESPONSE_750MS)));
    REQUIRE(peer.port() != 0);
    std::vector<std::int64_t> times;
    api::ApiRuntime runtime(runtimeOptions());
    const auto endpoint = runtime.createEndpoint();
    const auto subscription = endpoint->getFeed()->createSubscription<q::events::Quote>();
    subscription->addSymbols("MOCK");
    subscription->addEventListener([&times, weakEndpoint = std::weak_ptr(endpoint)](auto quotes) {
        for (const auto &quote : quotes)
            times.push_back(quote.eventTime);

        if (const auto owner = weakEndpoint.lock())
            owner->close();
    });
    endpoint->connectOnDemand(peer.port(), u"MOCK", START + 250ms);
    const auto completed = endpoint->awaitState(api::EndpointState::CLOSED, std::chrono::steady_clock::now() + WAIT);
    INFO(completed.diagnostic.stage);
    REQUIRE(completed.status == api::WaitStatus::REACHED);
    const auto closed = endpoint->closeAndAwaitTermination();
    CHECK_FALSE(closed.deadlineExpired);
    CHECK(closed.diagnostic.code == api::ErrorCode::NONE);
    REQUIRE(times.size() == 1);
    CHECK(times.front() == START.time_since_epoch().count());
}

TEST_CASE("OnDemand close while the owned peer holds its response retires without a Quote") {
    q::test::OwnedTcpPeer peer(peerConfig({}, true));
    REQUIRE(peer.port() != 0);
    std::atomic<unsigned> callbacks{0};
    api::ApiRuntime runtime(runtimeOptions());
    api::EndpointOptions options;
    options.pollInterval = 30s;
    const auto endpoint = runtime.createEndpoint(options);
    const auto subscription = endpoint->getFeed()->createSubscription<q::events::Quote>();
    subscription->addSymbols("MOCK");
    subscription->addEventListener([&](auto) {
        ++callbacks;
    });
    endpoint->connectOnDemand(peer.port(), u"MOCK", START);
    REQUIRE(eventually([&] {
        const auto snapshot = peer.snapshot();

        return !snapshot.sessions.empty() && snapshot.sessions.front().matched;
    }));
    CHECK(endpoint->getState() == api::EndpointState::CONNECTING);
    const auto closed = endpoint->closeAndAwaitTermination();
    CHECK(closed.diagnostic.code == api::ErrorCode::NONE);
    CHECK_FALSE(closed.deadlineExpired);
    CHECK_FALSE(endpoint->getStatistics().connection.sourceEpoch);
    CHECK(callbacks.load() == 0);
}

TEST_CASE("OnDemand honors response deadline with a slow requested polling cadence") {
    q::test::OwnedTcpPeer peer(peerConfig({}, true));
    REQUIRE(peer.port() != 0);
    api::ApiRuntime runtime(runtimeOptions());
    api::EndpointOptions options;
    options.pollInterval = 30s;
    options.readTimeout = 20s;
    options.connectTimeout = 20s;
    options.writeTimeout = 20s;
    const auto endpoint = runtime.createEndpoint(options);
    const auto subscription = endpoint->getFeed()->createSubscription<q::events::Quote>();
    subscription->addSymbols("MOCK");
    const auto began = std::chrono::steady_clock::now();
    endpoint->connectOnDemand(peer.port(), u"MOCK", START);
    const auto result = endpoint->awaitState(api::EndpointState::FAILED, began + WAIT);
    INFO(result.diagnostic.stage);
    REQUIRE(result.status == api::WaitStatus::REACHED);
    CHECK(result.diagnostic.stage == "ondemand-response-deadline");
    CHECK(std::chrono::steady_clock::now() - began >= 4s);
    const auto closed = endpoint->closeAndAwaitTermination();
    CHECK_FALSE(closed.deadlineExpired);
    const auto snapshot = peer.snapshot();
    REQUIRE(snapshot.sessions.size() == 1);
    CHECK(snapshot.sessions.front().matched);
}

TEST_CASE("OnDemand clock preserves fractional progress and applies rates to elapsed intervals") {
    q::api::detail::OnDemandPlaybackClock clock;
    const auto origin = std::chrono::steady_clock::time_point{1s};
    constexpr auto LIMIT = 2000;

    clock.advance(0.5, origin, LIMIT);
    clock.advance(0.5, origin + 10s, LIMIT);
    CHECK(clock.position() == 0);
    clock.start(origin + 10s);
    clock.advance(0.5, origin + 10s + 1ms, LIMIT);
    CHECK(clock.position() == 0);
    clock.advance(0.5, origin + 10s + 2ms, LIMIT);
    CHECK(clock.position() == 1);
    clock.advance(0, origin + 10s + 200ms, LIMIT);
    CHECK(clock.position() == 100);
    clock.advance(2, origin + 11s, LIMIT);
    CHECK(clock.position() == 100);
    const auto wake = clock.wakeBefore(110, origin + 11s, origin + 11s + 10ms);
    CHECK(wake >= origin + 11s + 5ms);
    CHECK(wake <= origin + 11s + 5ms + 1us);
    clock.advance(2, origin + 11s + 500ms, LIMIT);
    CHECK(clock.position() == 1100);
    clock.advance(0, origin + 14s, LIMIT);
    CHECK(clock.position() == LIMIT);
}

TEST_CASE("OnDemand preserves its cursor through initial pause, rate changes and terminal EOF") {
    q::test::OwnedTcpPeer peer(peerConfig(binaryResponse(fixture::RESPONSE_2000MS)));
    REQUIRE(peer.port() != 0);
    std::vector<api::OnDemandPlaybackChange> observed;
    std::vector<std::int64_t> times;
    std::atomic<unsigned> delivered{0};
    api::ApiRuntime runtime(runtimeOptions());
    const auto endpoint = runtime.createEndpoint();
    const auto subscription = endpoint->getFeed()->createSubscription<q::events::Quote>();
    subscription->addSymbols("MOCK");
    subscription->addEventListener([&](auto quotes) {
        for (const auto &quote : quotes) {
            times.push_back(quote.eventTime);
            ++delivered;
        }
    });
    endpoint->addOnDemandPlaybackListener([&](const auto &change) {
        observed.push_back(change);
    });
    CHECK_FALSE(endpoint->getOnDemandPlayback());
    CHECK_THROWS_AS(endpoint->pauseOnDemand(), api::Error);
    CHECK_THROWS_AS(endpoint->connectOnDemand(peer.port(), u"MOCK", START, -1), api::Error);
    endpoint->connectOnDemand(peer.port(), u"MOCK", START, 0);
    REQUIRE(eventually([&] {
        return delivered.load() == 1;
    }));
    const auto initial = endpoint->getOnDemandPlayback();
    REQUIRE(initial);
    CHECK(initial->time == START);
    CHECK(initial->speed == 0);
    CHECK(initial->covered);
    const auto epoch = endpoint->getStatistics().connection.sourceEpoch;
    REQUIRE(epoch);

    endpoint->setOnDemandSpeed(0.5);
    REQUIRE(eventually([&] {
        return endpoint->getOnDemandPlayback()->time >= START + 100ms;
    }));
    endpoint->pauseOnDemand();
    REQUIRE(eventually([&] {
        return endpoint->getOnDemandPlayback()->speed == 0;
    }));
    const auto paused = *endpoint->getOnDemandPlayback();
    CHECK(paused.time < START + 2000ms);
    std::this_thread::sleep_for(125ms);
    CHECK(endpoint->getOnDemandPlayback() == paused);
    CHECK(delivered.load() == 1);

    for (double speed : {-1.0, std::numeric_limits<double>::quiet_NaN(), std::numeric_limits<double>::infinity(),
                         api::MAXIMUM_ON_DEMAND_SPEED + 1})
        CHECK_THROWS_AS(endpoint->setOnDemandSpeed(speed), api::Error);

    endpoint->pauseOnDemand();
    endpoint->setOnDemandSpeed(2);
    REQUIRE(endpoint->awaitState(api::EndpointState::CLOSED, std::chrono::steady_clock::now() + WAIT).status ==
            api::WaitStatus::REACHED);
    const auto closed = endpoint->closeAndAwaitTermination();
    CHECK(closed.drained);
    const std::vector<std::int64_t> expectedTimes{START.time_since_epoch().count(),
                                                  (START + 2000ms).time_since_epoch().count()};
    CHECK(times == expectedTimes);
    CHECK(endpoint->getStatistics().connection.sourceEpoch == epoch);
    CHECK(peer.snapshot().sessions.size() == 1);
    const auto terminal = endpoint->getOnDemandPlayback();
    REQUIRE(terminal);
    CHECK_FALSE(terminal->active);
    CHECK(terminal->speed == 0);
    CHECK(terminal->time == START + 2000ms);
    REQUIRE_FALSE(observed.empty());
    CHECK(observed.back().current == *terminal);
    std::vector<double> rates;

    for (const auto &change : observed) {
        CHECK(change.previous.time <= change.current.time);

        if (change.previous.speed != change.current.speed)
            rates.push_back(change.current.speed);
    }

    const std::vector<double> expectedRates{0.5, 0, 2, 0};
    CHECK(rates == expectedRates);
}

TEST_CASE("OnDemand pre-coverage speed callbacks can remove themselves and close the owned request") {
    q::test::OwnedTcpPeer peer(peerConfig({}, true));
    REQUIRE(peer.port() != 0);
    std::vector<api::OnDemandPlaybackChange> selected;
    std::atomic<unsigned> quotes{0};
    std::atomic<unsigned> retirementGuarded{0};
    api::Endpoint::OnDemandPlaybackListenerId self{};
    api::ApiRuntime runtime(runtimeOptions());
    const auto endpoint = runtime.createEndpoint();
    const auto subscription = endpoint->getFeed()->createSubscription<q::events::Quote>();
    subscription->addSymbols("MOCK");
    subscription->addEventListener([&](auto) {
        ++quotes;
    });
    self = endpoint->addOnDemandPlaybackListener(
        [&selected, &self, &retirementGuarded, weakEndpoint = std::weak_ptr(endpoint)](const auto &change) {
            selected.push_back(change);
            const auto owner = weakEndpoint.lock();

            if (!owner)
                return;

            owner->removeOnDemandPlaybackListener(self);
            try {
                static_cast<void>(owner->closeAndAwaitTermination());
            } catch (const api::Error &error) {
                if (error.diagnostic().code == api::ErrorCode::WRONG_THREAD)
                    ++retirementGuarded;
            }
            owner->close();
            throw std::runtime_error("advisory failure");
        });
    endpoint->connectOnDemand(peer.port(), u"MOCK", START, 0);
    REQUIRE(eventually([&] {
        const auto snapshot = peer.snapshot();

        return !snapshot.sessions.empty() && snapshot.sessions.front().matched;
    }));
    endpoint->setOnDemandSpeed(2);
    REQUIRE(endpoint->awaitState(api::EndpointState::CLOSED, std::chrono::steady_clock::now() + WAIT).status ==
            api::WaitStatus::REACHED);
    const auto closed = endpoint->closeAndAwaitTermination();
    CHECK(closed.diagnostic.code == api::ErrorCode::NONE);
    CHECK(endpoint->getOnDemandPlaybackDiagnostic().code == api::ErrorCode::CALLBACK_FAILURE);
    CHECK(retirementGuarded.load() == 1);
    CHECK(quotes.load() == 0);
    REQUIRE(selected.size() == 1);
    CHECK(selected.front().current.time == START);
    CHECK(selected.front().current.speed == 2);
    CHECK_FALSE(selected.front().current.covered);
    const auto terminal = endpoint->getOnDemandPlayback();
    REQUIRE(terminal);
    CHECK_FALSE(terminal->active);
    CHECK(terminal->time == START);
    CHECK(terminal->speed == 0);
}

TEST_CASE("OnDemand clear drops historical values and resumes ordinary QTP with the same subscription") {
    q::test::OwnedTcpPeer historical(peerConfig(binaryResponse(fixture::RESPONSE_750MS)));
    q::test::OwnedTcpPeer live(livePeerConfig());
    REQUIRE(historical.port() != 0);
    REQUIRE(live.port() != 0);
    const auto liveAddress = "127.0.0.1:" + std::to_string(live.port());
    std::atomic<std::int64_t> lastBidTime{0};
    api::ApiRuntime runtime(runtimeOptions());
    const auto endpoint = runtime.createEndpoint();
    const auto feed = endpoint->getFeed();
    const auto subscription = feed->createSubscription<q::events::Quote>();
    subscription->addSymbols("MOCK");
    subscription->addEventListener([&](auto quotes) {
        for (const auto &quote : quotes)
            lastBidTime.store(quote.bidTimeMs);
    });
    endpoint->connectOnDemand(historical.port(), u"MOCK", START, 0);
    REQUIRE(eventually([&] {
        return lastBidTime.load() != 0;
    }));
    const auto historyEpoch = endpoint->getStatistics().connection.sourceEpoch;
    REQUIRE(historyEpoch);
    const auto cached = feed->getLastEventIfSubscribed<q::events::Quote>("MOCK");
    REQUIRE(cached);
    CHECK(cached->getBidPrice() == 12.25);
    CHECK_THROWS_AS(endpoint->stopOnDemandAndResume("malformed"), api::Error);
    CHECK(endpoint->getOnDemandPlayback()->active);

    endpoint->stopOnDemandAndClear();
    const auto cleared = feed->getLastEventIfSubscribed<q::events::Quote>("MOCK");
    REQUIRE(cleared);
    CHECK(std::isnan(cleared->getBidPrice()));
    REQUIRE(endpoint->awaitState(api::EndpointState::NOT_CONNECTED, std::chrono::steady_clock::now() + WAIT).status ==
            api::WaitStatus::REACHED);
    CHECK_FALSE(live.snapshot().sessions.front().accepted);
    CHECK_FALSE(endpoint->getStatistics().connection.sourceEpoch);
    CHECK_FALSE(subscription->getStatistics().sourceEpoch);
    CHECK_FALSE(endpoint->getOnDemandPlayback()->active);
    CHECK(endpoint->getOnDemandPlayback()->time == START);
    CHECK(endpoint->getOnDemandPlayback()->speed == 0);
    CHECK(subscription->getState() == api::SubscriptionState::ACTIVE);

    endpoint->stopOnDemandAndResume(liveAddress);
    REQUIRE(eventually([&] {
        return lastBidTime.load() == 42000;
    }));
    const auto firstLive = endpoint->getStatistics().connection.sourceEpoch;
    REQUIRE(firstLive);
    CHECK(*firstLive > *historyEpoch);
    CHECK(subscription->getStatistics().sourceEpoch == firstLive);
    endpoint->stopOnDemandAndResume(liveAddress);
    CHECK_THROWS_AS(endpoint->stopOnDemandAndResume("127.0.0.1:1"), api::Error);
    endpoint->reconnect();
    REQUIRE(eventually([&] {
        return lastBidTime.load() == 43000;
    }));
    const auto secondLive = endpoint->getStatistics().connection.sourceEpoch;
    REQUIRE(secondLive);
    CHECK(*secondLive > *firstLive);
    CHECK(subscription->getStatistics().sourceEpoch == secondLive);
    const auto latest = feed->getLastEventIfSubscribed<q::events::Quote>("MOCK");
    REQUIRE(latest);
    CHECK(latest->bidTimeMs == 43000);
    const auto closed = endpoint->closeAndAwaitTermination();
    CHECK_FALSE(closed.deadlineExpired);
}

TEST_CASE("OnDemand handover cancels a host-held old task and runs only the fresh live callback") {
    q::test::OwnedTcpPeer historical(peerConfig(binaryResponse(fixture::RESPONSE_750MS)));
    q::test::OwnedTcpPeer live(livePeerConfig());
    REQUIRE(historical.port() != 0);
    REQUIRE(live.port() != 0);
    std::atomic<std::int64_t> lastBidTime{0};
    api::ApiRuntime runtime(runtimeOptions());
    const auto endpoint = runtime.createEndpoint();
    const auto subscription = endpoint->getFeed()->createSubscription<q::events::Quote>();
    const auto executor = std::make_shared<ManualExecutor>();
    subscription->setEventExecutor(executor);
    subscription->addSymbols("MOCK");
    subscription->addEventListener([&](auto quotes) {
        for (const auto &quote : quotes)
            lastBidTime.store(quote.bidTimeMs);
    });
    endpoint->connectOnDemand(historical.port(), u"MOCK", START, 0);
    REQUIRE(eventually([&] {
        return executor->ready();
    }));
    auto old = executor->take();

    endpoint->stopOnDemandAndResume("127.0.0.1:" + std::to_string(live.port()));
    REQUIRE(eventually([&] {
        return executor->ready();
    }));
    CHECK(old.run() == api::CallbackTaskRunResult::CANCELLED);
    CHECK(lastBidTime.load() == 0);
    auto fresh = executor->take();
    CHECK(fresh.run() == api::CallbackTaskRunResult::COMPLETED);
    CHECK(lastBidTime.load() == 42000);
    const auto closed = endpoint->closeAndAwaitTermination();
    CHECK_FALSE(closed.deadlineExpired);
}

TEST_CASE("OnDemand clear retires a held HTTP response before coverage") {
    q::test::OwnedTcpPeer historical(peerConfig({}, true));
    REQUIRE(historical.port() != 0);
    api::ApiRuntime runtime(runtimeOptions());
    const auto endpoint = runtime.createEndpoint();
    const auto subscription = endpoint->getFeed()->createSubscription<q::events::Quote>();
    subscription->addSymbols("MOCK");
    endpoint->connectOnDemand(historical.port(), u"MOCK", START, 0);
    REQUIRE(eventually([&] {
        const auto snapshot = historical.snapshot();

        return !snapshot.sessions.empty() && snapshot.sessions.front().matched;
    }));
    endpoint->stopOnDemandAndClear();
    REQUIRE(endpoint->awaitState(api::EndpointState::NOT_CONNECTED, std::chrono::steady_clock::now() + WAIT).status ==
            api::WaitStatus::REACHED);
    CHECK_FALSE(endpoint->getOnDemandPlayback()->covered);
    CHECK_FALSE(endpoint->getOnDemandPlayback()->active);
    CHECK_FALSE(endpoint->getStatistics().connection.sourceEpoch);
    const auto closed = endpoint->closeAndAwaitTermination();
    CHECK(closed.diagnostic.code == api::ErrorCode::NONE);
}

TEST_CASE("OnDemand handover keeps the executing callback fenced and never opens live after timeout") {
    q::test::OwnedTcpPeer historical(peerConfig(binaryResponse(fixture::RESPONSE_750MS)));
    q::test::OwnedTcpPeer live(livePeerConfig());
    REQUIRE(historical.port() != 0);
    REQUIRE(live.port() != 0);
    std::atomic<bool> started{false};
    std::atomic<bool> release{false};
    api::ApiRuntime runtime(runtimeOptions());
    api::EndpointOptions options;
    options.drainTimeout = 250ms;
    const auto endpoint = runtime.createEndpoint(options);
    const auto subscription = endpoint->getFeed()->createSubscription<q::events::Quote>();
    const auto executor = std::make_shared<ManualExecutor>();
    subscription->setEventExecutor(executor);
    subscription->addSymbols("MOCK");
    subscription->addEventListener([&](auto) {
        started.store(true);
        const auto deadline = std::chrono::steady_clock::now() + WAIT;

        while (!release.load() && std::chrono::steady_clock::now() < deadline)
            std::this_thread::sleep_for(1ms);
    });
    endpoint->connectOnDemand(historical.port(), u"MOCK", START, 0);
    REQUIRE(eventually([&] {
        return executor->ready();
    }));
    auto task = executor->take();
    std::jthread running([&](std::stop_token) {
        static_cast<void>(task.run());
    });

    const struct Release {
        std::atomic<bool> &value;

        ~Release() {
            value.store(true);
        }
    } onExit{release};

    REQUIRE(eventually([&] {
        return started.load();
    }));

    endpoint->stopOnDemandAndResume("127.0.0.1:" + std::to_string(live.port()));
    const auto failed = endpoint->awaitState(api::EndpointState::FAILED, std::chrono::steady_clock::now() + WAIT);
    REQUIRE(failed.status == api::WaitStatus::REACHED);
    CHECK(failed.diagnostic.code == api::ErrorCode::ON_DEMAND_TRANSITION_TIMEOUT);
    CHECK_FALSE(live.snapshot().sessions.front().accepted);
    CHECK_FALSE(endpoint->getStatistics().connection.sourceEpoch);
    release.store(true);
    running.join();
    const auto closed = endpoint->closeAndAwaitTermination();
    CHECK(closed.deadlineExpired);
    CHECK(closed.diagnostic.code == api::ErrorCode::ON_DEMAND_TRANSITION_TIMEOUT);
    CHECK_FALSE(live.snapshot().sessions.front().accepted);
}

TEST_CASE("OnDemand pre-activation clear settles playback and an expired resume stays offline") {
    bool expire = false;
    SUBCASE("clear within deadline") {
    }
    SUBCASE("resume after deadline") {
        expire = true;
    }
    q::test::OwnedTcpPeer historical(peerConfig({}, true));
    q::test::OwnedTcpPeer live(livePeerConfig());
    REQUIRE(historical.port() != 0);
    REQUIRE(live.port() != 0);
    std::atomic<bool> workerEntered{false};
    std::atomic<bool> releaseWorker{false};
    std::vector<api::OnDemandPlaybackChange> playback;
    api::ApiRuntime runtime(runtimeOptions());
    const auto blocker = runtime.createEndpoint();
    blocker->addStateChangeListener([&](auto, auto next) {
        if (next != api::EndpointState::CONNECTING)
            return;

        workerEntered.store(true);
        const auto deadline = std::chrono::steady_clock::now() + WAIT;

        while (!releaseWorker.load() && std::chrono::steady_clock::now() < deadline)
            std::this_thread::sleep_for(1ms);
    });

    const struct ReleaseWorker {
        std::atomic<bool> &value;

        ~ReleaseWorker() {
            value.store(true);
        }
    } onExit{releaseWorker};

    blocker->connect("127.0.0.1:1");
    REQUIRE(eventually([&] {
        return workerEntered.load();
    }));

    api::EndpointOptions options;
    options.drainTimeout = expire ? 100ms : 3s;
    const auto endpoint = runtime.createEndpoint(options);
    const auto subscription = endpoint->getFeed()->createSubscription<q::events::Quote>();
    subscription->addSymbols("MOCK");
    endpoint->addOnDemandPlaybackListener([&](const auto &change) {
        playback.push_back(change);
    });
    endpoint->connectOnDemand(historical.port(), u"MOCK", START, 1);

    if (expire) {
        endpoint->stopOnDemandAndResume("127.0.0.1:" + std::to_string(live.port()));
        std::this_thread::sleep_for(250ms);
    } else {
        endpoint->stopOnDemandAndClear();
    }

    releaseWorker.store(true);

    const auto target = expire ? api::EndpointState::FAILED : api::EndpointState::NOT_CONNECTED;
    const auto settled = endpoint->awaitState(target, std::chrono::steady_clock::now() + WAIT);
    REQUIRE(settled.status == api::WaitStatus::REACHED);
    CHECK_FALSE(historical.snapshot().sessions.front().accepted);
    CHECK_FALSE(live.snapshot().sessions.front().accepted);
    const auto snapshot = endpoint->getOnDemandPlayback();
    REQUIRE(snapshot);
    CHECK_FALSE(snapshot->active);
    CHECK_FALSE(snapshot->covered);
    CHECK(snapshot->speed == 0);
    CHECK(snapshot->time == START);
    const auto closed = endpoint->closeAndAwaitTermination();
    CHECK(closed.diagnostic.code == (expire ? api::ErrorCode::ON_DEMAND_TRANSITION_TIMEOUT : api::ErrorCode::NONE));
    CHECK(closed.deadlineExpired == expire);
    REQUIRE(playback.size() == 1);
    CHECK(playback.front().previous.active);
    CHECK(playback.front().current == *snapshot);
}

namespace {
namespace pd = q::protocol::detail;
namespace cd = q::core::detail;
using Physical = cd::RecordBlockError;
constexpr std::size_t SOURCE_CAPACITY = 4U * 1024 * 1024;
constexpr std::size_t SOURCE_FRAME = 64U * 1024;

q::protocol::LiveWork sourceWork() {
    return {10000, 100000000, 100000000, 100000000};
}

q::transport::TcpWork nativeWork() {
    return {1000, 10000, 10000000, 10000, 10000, 10000000, 10000000};
}

struct SourceFixture {
    cd::SourceByteDomains domains;
    std::shared_ptr<const q::core::LocalSchema> schema;
    q::client::EndpointSettings settings;
    api::EndpointOptions options;

    SourceFixture(std::size_t input = SOURCE_CAPACITY, std::size_t output = SOURCE_CAPACITY)
        : domains(std::move(*cd::SourceByteDomains::create(input, output))), schema([] {
              auto value = q::events::defaultQuoteSchema({16, 128, 256, 128, 16384});
              REQUIRE(value);

              return std::make_shared<const q::core::LocalSchema>(std::move(*value));
          }()),
          settings([] {
              auto value = q::client::controlledStreamSettings();
              REQUIRE(value);

              return std::move(*value);
          }()) {
        options.contract = api::DeliveryContract::TICKER;
        options.pollInterval = 1ms;
        options.readTimeout = options.writeTimeout = 5s;
    }

    std::expected<api::detail::OnDemandSource, api::Diagnostic>
    prepare(const q::transport::detail::BootstrapLease &bootstrap, const api::detail::OnDemandRequest &request,
            Physical &pressure, bool exposePressure = true) {
        auto work = sourceWork();

        return api::detail::OnDemandSource::createForSource(request, schema->recordContext(0), {schema}, domains,
                                                            *cd::qualifiedRecordControlBytes<cd::RecordByteState>(),
                                                            SOURCE_FRAME, options, settings, bootstrap, work,
                                                            exposePressure ? &pressure : nullptr);
    }
};
} // namespace

TEST_CASE("funded OnDemand cold preflight separates exact windows from foreign input and output") {
    if (!cd::qualifiedRecordControlBytes<cd::RecordByteState>())
        return;

    auto bootstrap = q::transport::RuntimeBootstrap::create();
    REQUIRE(bootstrap);
    auto lease = q::transport::detail::BootstrapLease::acquire(*bootstrap);
    REQUIRE(lease);
    const api::detail::OnDemandRequest request(u"MOCK", START, 1);
    std::size_t input = 0, output = 0;
    {
        SourceFixture baseline;
        auto pressure = Physical::INVALID_RANGE;
        auto source = baseline.prepare(*lease, request, pressure);
        REQUIRE(source);
        input = baseline.domains.inputBudget().usedBytes();
        output = baseline.domains.outputBudget().usedBytes();
        CHECK(input == source->fixedInputBytes());
        CHECK(output ==
              *cd::qualifiedRecordControlBytes<cd::RecordByteState>() + api::detail::ON_DEMAND_MAXIMUM_REQUEST);
    }

    for (bool shortInput : {true, false}) {
        SourceFixture fixture(input - (shortInput ? 1 : 0), output - (shortInput ? 0 : 1));
        const auto initialInput = fixture.domains.inputBudget().usedBytes();
        cd::RecordByteReservation occupiedInput(fixture.domains.input(), 1);
        auto pressure = Physical::INVALID_RANGE;
        auto refused = [&] {
            source_allocation_test::Fault beforeAnyOwner(0);

            return fixture.prepare(*lease, request, pressure);
        }();
        REQUIRE_FALSE(refused);
        CHECK(refused.error().code == api::ErrorCode::RESOURCE_LIMIT);
        CHECK(pressure == Physical::CAPACITY_EXCEEDED);
        REQUIRE(refused.error().receivingResource);
        CHECK(refused.error().receivingResource->domain ==
              (shortInput ? api::ReceivingResourceDomain::INPUT : api::ReceivingResourceDomain::OUTPUT));
        CHECK(refused.error().receivingResource->cause == api::ReceivingResourceCause::OVERSIZED);
        CHECK(fixture.domains.inputBudget().usedBytes() == initialInput + 1);
    }

    for (bool occupyInput : {true, false}) {
        SourceFixture exact(input, output);
        const auto initialInput = exact.domains.inputBudget().usedBytes();
        const auto initialOutput = exact.domains.outputBudget().usedBytes();
        {
            cd::RecordByteReservation foreign(occupyInput ? exact.domains.input() : exact.domains.output(), 1);
            auto pressure = Physical::INVALID_RANGE;
            auto refused = exact.prepare(*lease, request, pressure);
            REQUIRE_FALSE(refused);
            CHECK(refused.error().code == api::ErrorCode::RESOURCE_LIMIT);
            CHECK(pressure == Physical::WOULD_BLOCK);
            REQUIRE(refused.error().receivingResource);
            CHECK(refused.error().receivingResource->domain ==
                  (occupyInput ? api::ReceivingResourceDomain::INPUT : api::ReceivingResourceDomain::OUTPUT));
            CHECK(refused.error().receivingResource->cause == api::ReceivingResourceCause::OCCUPIED);
            auto detached = exact.prepare(*lease, request, pressure, false);
            REQUIRE_FALSE(detached);
            REQUIRE(detached.error().receivingResource);
            CHECK(detached.error().receivingResource->domain == refused.error().receivingResource->domain);
            CHECK(detached.error().receivingResource->cause == api::ReceivingResourceCause::OCCUPIED);
            CHECK(exact.domains.inputBudget().usedBytes() == initialInput + (occupyInput ? 1 : 0));
            CHECK(exact.domains.outputBudget().usedBytes() == initialOutput + (occupyInput ? 0 : 1));
        }
        auto pressure = Physical::INVALID_RANGE;
        auto accepted = exact.prepare(*lease, request, pressure);
        REQUIRE(accepted);
        CHECK(exact.domains.inputBudget().usedBytes() == input);
        CHECK(exact.domains.outputBudget().usedBytes() == output);
    }
}

TEST_CASE("funded OnDemand releases real HTTP owners and retries an occupied Quote without cursor advance") {
    if (!cd::qualifiedRecordControlBytes<cd::RecordByteState>())
        return;

    auto body = unhex(fixture::RESPONSE_750MS);
    const std::array marker{std::byte{4}, std::byte{'M'}, std::byte{'O'}, std::byte{'C'}, std::byte{'K'}};
    const auto at = std::ranges::search(body, marker).begin();
    REQUIRE(at != body.end());
    const auto offset = static_cast<std::size_t>(at - body.begin());
    constexpr auto EXTRA = api::detail::ON_DEMAND_MAXIMUM_SYMBOL - 4;

    for (const auto index : {std::size_t{0}, offset - 3, offset - 2})
        body[index] = static_cast<std::byte>(std::to_integer<unsigned>(body[index]) + EXTRA);

    body[offset] = static_cast<std::byte>(api::detail::ON_DEMAND_MAXIMUM_SYMBOL);
    body.insert(body.begin() + static_cast<std::ptrdiff_t>(offset + marker.size()), EXTRA, std::byte{'K'});
    const auto header = std::string("HTTP/1.1 200 OK\r\nContent-Type: application/octet-stream\r\nContent-Length: ") +
                        std::to_string(body.size()) + "\r\n\r\n";
    auto reply = response(header, std::move(body));
    auto script = peerConfig({});
    auto &session = script.sessions.front();
    session.clientBytesToRead += EXTRA;
    session.replyBytes.assign(reply.begin(), reply.begin() + 32);
    session.stagedBytes.emplace_back(reply.begin() + 32, reply.begin() + static_cast<std::ptrdiff_t>(header.size()));
    session.stagedBytes.emplace_back(reply.begin() + static_cast<std::ptrdiff_t>(header.size()), reply.end());
    q::test::OwnedTcpPeer peer(std::move(script));
    REQUIRE(peer.port());
    auto bootstrap = q::transport::RuntimeBootstrap::create();
    REQUIRE(bootstrap);
    auto lease = q::transport::detail::BootstrapLease::acquire(*bootstrap);
    REQUIRE(lease);
    SourceFixture fixture;
    const api::detail::OnDemandRequest request(u"MOCKKKKKKKKKKKKK", START, peer.port());
    auto pressure = Physical::INVALID_RANGE;
    auto source = fixture.prepare(*lease, request, pressure);
    REQUIRE(source);
    const auto fixedBeforeCoverage = source->fixedInputBytes();
    const auto pump = [&] {
        auto native = nativeWork();
        auto work = sourceWork();
        REQUIRE(source->progressNetwork(native, work, std::chrono::steady_clock::now()));
        std::this_thread::sleep_for(1ms);
    };
    REQUIRE(eventually([&] {
        pump();

        return peer.snapshot().sessions[0].replyBytesWritten == 32;
    }));

    for (std::size_t turn = 0; turn != 16; ++turn)
        pump();

    CHECK_FALSE(source->covered());
    peer.allowStages(0, 1);

    for (std::size_t turn = 0; turn != 16; ++turn)
        pump();

    CHECK_FALSE(source->covered());
    peer.allowStages(0, 2);
    REQUIRE(eventually([&] {
        pump();

        return source->covered() && source->retired();
    }));
    CHECK(source->fixedInputBytes() < fixedBeforeCoverage);
    CHECK(fixture.domains.inputBudget().usedBytes() == source->fixedInputBytes());
    CHECK(fixture.domains.outputBudget().usedBytes() == *cd::qualifiedRecordControlBytes<cd::RecordByteState>());
    const auto now = std::chrono::steady_clock::now();
    source->beginPlayback(now);
    static_cast<void>(source->playback(1, now));
    static_cast<void>(source->playback(1, now + 2s));
    {
        cd::RecordByteReservation foreign(fixture.domains.input(), fixture.domains.input()->capacity -
                                                                       fixture.domains.inputBudget().usedBytes());
        auto work = sourceWork();
        pressure = Physical::INVALID_RANGE;
        auto refused = source->next(work, &pressure);
        REQUIRE_FALSE(refused);
        CHECK(refused.error().code == api::ErrorCode::RESOURCE_LIMIT);
        CHECK(pressure == Physical::WOULD_BLOCK);
        REQUIRE(refused.error().receivingResource);
        CHECK(refused.error().receivingResource->domain == api::ReceivingResourceDomain::INPUT);
        CHECK(refused.error().receivingResource->cause == api::ReceivingResourceCause::OCCUPIED);
        CHECK_FALSE(source->finished());
    }
    auto depleted = sourceWork();
    depleted.visits = 0;
    const auto exhausted = source->next(depleted);
    REQUIRE_FALSE(exhausted);
    CHECK(exhausted.error().code == api::ErrorCode::WORK_LIMIT);
    REQUIRE(exhausted.error().receivingResource);
    CHECK(exhausted.error().receivingResource->domain == api::ReceivingResourceDomain::INPUT);
    CHECK(exhausted.error().receivingResource->cause == api::ReceivingResourceCause::WORK_EXHAUSTED);
    auto work = sourceWork();
    auto first = source->next(work, &pressure);
    REQUIRE(first);
    REQUIRE(*first);
    CHECK((**first).records()[0].symbol == request.symbol());
    REQUIRE((**first).records()[0].fieldTime);
    CHECK((**first).records()[0].fieldTime->sourceOrdinal == 0);
    auto second = source->next(work, &pressure);
    REQUIRE(second);
    REQUIRE(*second);
    REQUIRE((**second).records()[0].fieldTime);
    CHECK((**second).records()[0].fieldTime->sourceOrdinal == 1);
    CHECK(source->finished());
    const auto encoded = api::detail::encodeOnDemandRequest(request);
    REQUIRE(encoded);
    REQUIRE(eventually([&] {
        return peer.snapshot().sessions[0].completed;
    }));
    const auto captured = peer.snapshot().sessions[0].received;
    CHECK(std::ranges::equal(captured, std::span(encoded->bytes).first(encoded->size)));
    source = std::unexpected(api::Diagnostic{});
    CHECK(fixture.domains.inputBudget().usedBytes() > *cd::qualifiedRecordControlBytes<cd::RecordByteState>());
    CHECK((**first).records()[0].symbol == request.symbol());
    first = std::unexpected(api::Diagnostic{});
    second = std::unexpected(api::Diagnostic{});
    CHECK(fixture.domains.inputBudget().usedBytes() == *cd::qualifiedRecordControlBytes<cd::RecordByteState>());
    peer.stop();
}

TEST_CASE("funded OnDemand factory rolls back every real allocation before publication") {
    if (!cd::qualifiedRecordControlBytes<cd::RecordByteState>())
        return;

    auto bootstrap = q::transport::RuntimeBootstrap::create();
    REQUIRE(bootstrap);
    auto lease = q::transport::detail::BootstrapLease::acquire(*bootstrap);
    REQUIRE(lease);
    const api::detail::OnDemandRequest request(u"MOCK", START, 1);
    SourceFixture fixture;
    const auto input = fixture.domains.inputBudget().usedBytes();
    const auto output = fixture.domains.outputBudget().usedBytes();
    std::size_t ordinal = 0;

    for (;; ++ordinal) {
        bool completed = false;
        {
            auto pressure = Physical::INVALID_RANGE;
            auto source = [&] {
                source_allocation_test::Fault failure(ordinal);

                return fixture.prepare(*lease, request, pressure);
            }();
            completed = source.has_value();

            if (!completed) {
                INFO("OnDemand allocation ordinal=", ordinal);
                REQUIRE(source.error().code == api::ErrorCode::ALLOCATION_FAILURE);
                CHECK_FALSE(source.error().receivingResource);
            }
        }
        CHECK(fixture.domains.inputBudget().usedBytes() == input);
        CHECK(fixture.domains.outputBudget().usedBytes() == output);

        if (completed)
            break;

        REQUIRE(ordinal < 64);
    }

    CHECK(ordinal > 6);
}

TEST_CASE("a local source Quote pins the paid external registry until its final held row release") {
    if (!cd::qualifiedRecordControlBytes<cd::RecordByteState>())
        return;

    auto domains = cd::SourceByteDomains::create(SOURCE_CAPACITY, SOURCE_CAPACITY);
    REQUIRE(domains);
    const auto counter = *cd::qualifiedRecordControlBytes<cd::RecordByteState>();
    std::weak_ptr<const api::detail::FundedReceivingRegistry> wrapper;
    std::optional<q::protocol::LiveEvent> held;
    std::size_t registryBytes = 0;

    struct Graph {
        const void *wrapper{};
        const void *registry{};
        bool wrapperSeen = false;
        bool registrySeen = false;
    } graph;

    {
        auto schema = q::events::defaultQuoteSchema({16, 128, 256, 128, 16384});
        REQUIRE(schema);
        api::EventRegistryWork registryWork;
        auto registry = api::EventRegistry::create(*schema, {}, {}, registryWork);
        REQUIRE(registry);
        auto paid = api::detail::retainReceivingRegistry(*registry, domains->input(), counter);
        REQUIRE(paid);
        wrapper = *paid;
        registryBytes = (*paid)->ownerBytes;
        auto origin = api::detail::receivingSchemaOrigin(*paid);
        graph.wrapper = origin.wrapperKey;
        graph.registry = origin.schema.get();
        auto work = sourceWork();
        q::protocol::LiveLimits limits{};
        limits.owners = 1024;
        limits.eventBytes = SOURCE_FRAME;
        limits.residentBytes = SOURCE_CAPACITY;
        auto owner = pd::LocalEventOwner::createForSource(
            origin, domains->inputBudget(), domains->inputBudget().usedBytes(), SOURCE_FRAME, limits, work);
        REQUIRE(owner);
        std::array<q::core::FieldValueView, 8> fields{};
        const auto &declarations = origin.schema->records().front().fields;
        REQUIRE(declarations.size() == fields.size());

        for (std::size_t i = 0; i != fields.size(); ++i)
            fields[i].type = {static_cast<q::core::SerialFieldType>(declarations[i].serialTypeId)};

        auto event = owner->quoteForSource(0, origin.schema->recordContext(0), u"MOCK", fields, {}, work);
        REQUIRE(event);
        held = std::move(*event);
    }
    CHECK_FALSE(wrapper.expired());
    CHECK(domains->inputBudget().usedBytes() >= counter + registryBytes);
    CHECK(held->records()[0].symbol == u"MOCK");
    pd::SharedRecordAccess::visitRetainedBacking(*held, &graph, [](void *opaque, const pd::RetainedBacking &edge) {
        auto &observed = *static_cast<Graph *>(opaque);
        observed.wrapperSeen = observed.wrapperSeen || edge.identity == observed.wrapper;
        observed.registrySeen = observed.registrySeen || edge.identity == observed.registry;
    });
    CHECK(graph.wrapperSeen);
    CHECK(graph.registrySeen);
    held.reset();
    CHECK(wrapper.expired());
    // The test's weak observer itself retains the shared control allocation until it is reset.
    wrapper.reset();
    CHECK(domains->inputBudget().usedBytes() == counter);
}

TEST_CASE("explicit receiving bytes deliver public OnDemand Quotes only after complete HTTP coverage") {
    const auto bytes = binaryResponse(fixture::RESPONSE_750MS);
    constexpr std::size_t HEADER_PREFIX = 22;
    const auto incompleteBody = bytes.size() - 1;
    auto config = peerConfig({});
    auto &wire = config.sessions.front();
    wire.replyBytes.assign(bytes.begin(), bytes.begin() + HEADER_PREFIX);
    wire.stagedBytes.emplace_back(bytes.begin() + HEADER_PREFIX, bytes.begin() + incompleteBody);
    wire.stagedBytes.emplace_back(bytes.begin() + incompleteBody, bytes.end());
    q::test::OwnedTcpPeer peer(std::move(config));
    REQUIRE(peer.port() != 0);
    std::vector<q::events::Quote> arrivals;
    std::atomic<unsigned> callbacks{0};
    api::ApiRuntime runtime(receiving_byte_endpoint_test::runtimeOptions());
    auto options = receiving_byte_endpoint_test::byteEndpointOptions(api::DeliveryContract::TICKER);
    options.dnsTimeout = 1s;
    options.connectTimeout = 1s;
    options.readTimeout = 3s;
    options.writeTimeout = 2s;
    options.pollInterval = 1ms;
    const auto endpoint = runtime.createEndpoint(options);
    const auto subscription = endpoint->getFeed()->createSubscription<q::events::Quote>();
    subscription->addSymbols("MOCK");
    subscription->addEventListener([&](std::span<const q::events::Quote> batch) {
        arrivals.insert(arrivals.end(), batch.begin(), batch.end());
        callbacks.fetch_add(1);
    });
    endpoint->connectOnDemand(peer.port(), u"MOCK", START, 1);
    REQUIRE(eventually([&] {
        return peer.snapshot().sessions.front().replyBytesWritten == HEADER_PREFIX;
    }));
    CHECK(endpoint->getState() == api::EndpointState::CONNECTING);
    CHECK(callbacks.load() == 0);
    CHECK_FALSE(endpoint->getStatistics().connection.sourceEpoch);
    peer.allowStages(0, 1);
    REQUIRE(eventually([&] {
        return peer.snapshot().sessions.front().stagedBytesWritten == incompleteBody - HEADER_PREFIX;
    }));
    CHECK(callbacks.load() == 0);
    CHECK_FALSE(endpoint->getStatistics().connection.sourceEpoch);
    REQUIRE(endpoint->getOnDemandPlayback());
    CHECK_FALSE(endpoint->getOnDemandPlayback()->covered);
    peer.allowStages(0, 2);
    const auto completed = endpoint->awaitState(api::EndpointState::CLOSED, std::chrono::steady_clock::now() + WAIT);
    INFO(completed.diagnostic.stage);
    REQUIRE(completed.status == api::WaitStatus::REACHED);
    const auto closed = endpoint->closeAndAwaitTermination();
    CHECK(closed.drained);
    CHECK(closed.diagnostic.code == api::ErrorCode::NONE);
    REQUIRE(arrivals.size() == 2);
    CHECK(arrivals[0].symbol == u"MOCK");
    CHECK(arrivals[1].symbol == u"MOCK");
    CHECK(arrivals[0].eventTime == START.time_since_epoch().count());
    CHECK(arrivals[1].eventTime == START.time_since_epoch().count() + 750);
    CHECK(arrivals[0].getBidPrice() == 12.25);
    CHECK(arrivals[0].getAskPrice() == 12.50);
    CHECK(arrivals[0].getBidSizeAsDouble() == 10);
    CHECK(arrivals[0].getAskSizeAsDouble() == 20);
    CHECK(arrivals[0].bidExchangeCode == u'Q');
    CHECK(arrivals[1].getBidPrice() == 13.25);
    CHECK(arrivals[1].getAskPrice() == 13.50);
    CHECK(endpoint->getStatistics().connection.sourceEpoch);
    REQUIRE(eventually([&] {
        return peer.snapshot().finished;
    }));
    const auto observed = peer.snapshot();
    CHECK(observed.error == q::test::TcpPeerError::NONE);
    REQUIRE(observed.sessions.size() == 1);
    const api::detail::OnDemandRequest request(u"MOCK", START, peer.port());
    const auto encoded = api::detail::encodeOnDemandRequest(request);
    REQUIRE(encoded);
    CHECK(std::ranges::equal(observed.sessions.front().received, std::span(encoded->bytes).first(encoded->size)));
}
