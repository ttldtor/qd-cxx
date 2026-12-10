// Copyright (c) 2026 ttldtor.
// SPDX-License-Identifier: BSL-1.0
#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include "../../src/protocol/shared_record_access.hpp"
#include "qd/api/endpoint_configuration.hpp"
#include "qd/api/feed.hpp"
#include "qd/encoding/compact.hpp"
#include "qd/events/indexed_event_source.hpp"
#include "qd/events/message.hpp"
#include "qd/events/text_events.hpp"
#include "receiving_profile.hpp"
#include "source_allocation_fault.hpp"
#include "source_provenance.hpp"
#include "tape_file_source.hpp"
#include "tape_playback_clock.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <doctest/doctest.h>
#include <filesystem>
#include <fstream>
#include <future>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

namespace {
namespace q = org::ttldtor::qdcxx;
namespace api = q::api;
using namespace std::chrono_literals;

const std::filesystem::path FIXTURES{ORG_TTLDTOR_QDCXX_TAPE_FEED_FIXTURES};
const auto RAW_QUOTE = FIXTURES / "protocol/raw-tape/expected/raw-quote.qtp";
const auto HISTORY_SALE = FIXTURES / "time-and-sale/wide/history.qtp";
const auto JAVA_QUOTE_TAPES = FIXTURES / "protocol/real-tape/producer/current/expected";

/** Retain one host task so the test controls execution across a source cut. */
class HeldTapeCallbacks final : public api::CallbackExecutor {
    std::mutex mutex_;
    std::condition_variable posted_;
    std::optional<api::CallbackTask> task_;

    public:
    api::CallbackPostResult post(api::CallbackTask task) override {
        {
            std::lock_guard lock(mutex_);

            if (task_) {
                return api::CallbackPostResult::REJECTED;
            }

            task_.emplace(std::move(task));
        }

        posted_.notify_one();

        return api::CallbackPostResult::ACCEPTED;
    }

    std::optional<api::CallbackTask> take() {
        std::unique_lock lock(mutex_);

        if (!posted_.wait_for(lock, 5s, [&] {
                return task_.has_value();
            })) {
            return std::nullopt;
        }

        return std::exchange(task_, std::nullopt);
    }
};

/** Exclusive temporary fixture owner for replay and whole-frame boundary tests. */
class TemporaryTape {
    std::filesystem::path directory_;

    public:
    TemporaryTape() {
        static std::atomic<unsigned> sequence = 0;

        for (unsigned attempt = 0; attempt < 32; ++attempt) {
            auto candidate =
                std::filesystem::temp_directory_path() / ("qdcxx-history-restart-" + std::to_string(sequence++));
            std::error_code error;

            if (std::filesystem::create_directory(candidate, error)) {
                directory_ = std::move(candidate);

                return;
            }
        }

        FAIL("Could not exclusively reserve a tape fixture directory");
    }

    ~TemporaryTape() {
        std::error_code error;
        std::filesystem::remove(directory_ / "history.qtp", error);
        std::filesystem::remove(directory_, error);
    }

    std::filesystem::path write() const {
        const auto path = directory_ / "history.qtp";
        REQUIRE(std::filesystem::copy_file(HISTORY_SALE, path));
        std::ofstream output(path, std::ios::binary | std::ios::app);
        constexpr std::array<char, 256> emptyEnvelopes{};
        output.write(emptyEnvelopes.data(), static_cast<std::streamsize>(emptyEnvelopes.size()));
        output.close();
        REQUIRE(output);

        return path;
    }

    /** Copy one real headerless DESCRIBE_RECORDS envelope without its preceding file header. */
    std::filesystem::path writeQuoteDescription() const {
        std::ifstream input(RAW_QUOTE, std::ios::binary);
        const std::vector<char> source{std::istreambuf_iterator<char>{input}, std::istreambuf_iterator<char>{}};
        const auto bytes = std::as_bytes(std::span(source));
        q::protocol::FrameReader reader({65536, 65545});
        std::size_t cursor = 0;

        while (cursor < bytes.size()) {
            auto result = reader.feed(bytes.subspan(cursor));
            REQUIRE(result.accepted > 0);
            cursor += result.accepted;

            if (result.frame && result.frame->type == 2) {
                const auto path = directory_ / "history.qtp";
                std::ofstream output(path, std::ios::binary);
                const auto start = result.frame->startOffset;
                output.write(source.data() + start, static_cast<std::streamsize>(cursor - start));
                output.close();
                REQUIRE(output);

                return path;
            }
        }

        FAIL("No DESCRIBE_RECORDS in source fixture");

        return {};
    }

    /** Repeat the first RAW DATA payload in one envelope, preserving the fixture's real header and descriptions. */
    std::filesystem::path writeQuoteFrame(std::size_t repetitions, bool malformed) const {
        std::ifstream input(RAW_QUOTE, std::ios::binary);
        const std::vector<char> source{std::istreambuf_iterator<char>{input}, std::istreambuf_iterator<char>{}};
        REQUIRE(!source.empty());
        const auto bytes = std::as_bytes(std::span(source));
        q::protocol::FrameReader framer({65536, 65545});
        const auto path = directory_ / "history.qtp";
        std::ofstream output(path, std::ios::binary | std::ios::trunc);
        std::size_t cursor = 0;

        while (cursor < bytes.size()) {
            auto framed = framer.feed(bytes.subspan(cursor));
            REQUIRE(framed.accepted > 0);
            cursor += framed.accepted;

            if (!framed.frame || framed.frame->type != 5)
                continue;

            const auto &frame = *framed.frame;
            output.write(source.data(), static_cast<std::streamsize>(frame.startOffset));
            std::array<std::byte, 9> prefix{};
            const auto size = 1 + repetitions * frame.payload.size() + static_cast<std::size_t>(malformed);
            const auto encoded = q::encoding::writeCompactInt(static_cast<std::int32_t>(size), prefix);
            REQUIRE(encoded.status == q::encoding::Status::OK);
            output.write(reinterpret_cast<const char *>(prefix.data()), static_cast<std::streamsize>(encoded.written));
            output.put(5);

            for (std::size_t i = 0; i < repetitions; ++i)
                output.write(reinterpret_cast<const char *>(frame.payload.data()),
                             static_cast<std::streamsize>(frame.payload.size()));

            if (malformed)
                output.put(static_cast<char>(0xFF));

            output.close();
            REQUIRE(output);

            return path;
        }

        FAIL("No RAW DATA envelope in fixture");

        return {};
    }
};

api::RuntimeOptions runtimeOptions() {
    api::RuntimeOptions result;
    result.maximumSubscriptionsPerEndpoint = 2;
    result.dnsServers.push_back({{127, 0, 0, 1}});

    return result;
}

q::protocol::LiveWork tapeWork() {
    constexpr auto enough = std::numeric_limits<std::size_t>::max();

    return {enough, enough, enough, enough};
}

std::expected<std::optional<q::protocol::LiveEvent>, api::Diagnostic>
nextTapeData(api::detail::TapeFileSource &source) {
    while (!source.finished()) {
        auto work = tapeWork();
        auto event = source.next(work, std::chrono::steady_clock::now());

        if (!event || *event)
            return event;
    }

    return std::optional<q::protocol::LiveEvent>{};
}

void checkTapeRow(const q::protocol::LiveRecordView &actual, const q::protocol::LiveRecordView &reference) {
    CHECK(actual.localId == reference.localId);
    CHECK(actual.senderId == reference.senderId);
    CHECK(actual.context.matches(reference.context));
    CHECK(actual.symbol == reference.symbol);
    CHECK(actual.cipher == reference.cipher);
    CHECK(actual.eventFlags == reference.eventFlags);
    CHECK(actual.removalTime == reference.removalTime);
    CHECK(actual.tapeMessageTimeMs == reference.tapeMessageTimeMs);
    REQUIRE(actual.fieldTime.has_value() == reference.fieldTime.has_value());

    if (actual.fieldTime) {
        CHECK(actual.fieldTime->sourceOrdinal == reference.fieldTime->sourceOrdinal);
        CHECK(actual.fieldTime->rawSeconds == reference.fieldTime->rawSeconds);
        CHECK(actual.fieldTime->rawSequence == reference.fieldTime->rawSequence);
    }

    CHECK(std::ranges::equal(actual.values, reference.values));
    REQUIRE(actual.typedValues.size() == reference.typedValues.size());

    for (std::size_t i = 0; i < actual.typedValues.size(); ++i) {
        const auto &field = actual.typedValues[i];
        const auto &expected = reference.typedValues[i];
        CHECK(field.type == expected.type);
        CHECK(field.raw == expected.raw);
        CHECK(field.units == expected.units);
        REQUIRE(field.bytes.has_value() == expected.bytes.has_value());

        if (field.bytes)
            CHECK(std::ranges::equal(*field.bytes, *expected.bytes));
    }
}

TEST_CASE("fixed-schema byte decode preserves tape records and the unread suffix after a depleted framed turn") {
    api::EndpointOptions options;
    options.contract = api::DeliveryContract::STREAM;
    const auto profile = api::detail::prepareReceivingProfile(runtimeOptions(), options, {}, 0, true);
    const auto limits = profile.endpoint.settings().budgets.session;
    auto work = tapeWork();
    api::detail::TapeFileSource baseline(RAW_QUOTE, {}, profile.schema, limits, profile.family, work);
    api::detail::TapeFileSource candidate(RAW_QUOTE, {}, profile.schema, limits, profile.family, work, 128 * 1024);
    const auto now = std::chrono::steady_clock::now();
    std::size_t rows = 0;
    bool observedWork = false;

    while (!baseline.finished()) {
        work = tapeWork();
        auto expected = baseline.next(work, now);
        REQUIRE(expected);
        work = tapeWork();
        work.operations = 1;
        auto actual = candidate.next(work, now);

        if (!actual) {
            REQUIRE(actual.error().code == api::ErrorCode::WORK_LIMIT);
            observedWork = true;
            work = tapeWork();
            actual = candidate.next(work, now);
        }

        REQUIRE_MESSAGE(actual.has_value(), (actual ? "none" : actual.error().stage));
        REQUIRE(actual->has_value() == expected->has_value());

        if (*actual) {
            const auto reference = (*expected)->records();
            const auto decoded = (*actual)->records();
            REQUIRE(decoded.size() == reference.size());

            for (std::size_t i = 0; i < decoded.size(); ++i)
                checkTapeRow(decoded[i], reference[i]);

            rows += decoded.size();
        }
    }

    CHECK(candidate.finished());
    CHECK(rows > 0);
    CHECK(observedWork);
}

TEST_CASE("fixed tape DATA reports a permanent owner shortage and retries a releasable owner in FIFO order") {
    api::EndpointOptions options;
    options.contract = api::DeliveryContract::STREAM;
    const auto profile = api::detail::prepareReceivingProfile(runtimeOptions(), options, {}, 0, true);
    auto limits = profile.endpoint.settings().budgets.session;
    auto work = tapeWork();
    limits.owners = 1;
    api::detail::TapeFileSource permanent(RAW_QUOTE, {}, profile.schema, limits, profile.family, work, 128 * 1024);
    const auto refused = nextTapeData(permanent);
    REQUIRE_FALSE(refused.has_value());
    REQUIRE(refused.error().receivingResource);
    CHECK(refused.error().receivingResource->domain == api::ReceivingResourceDomain::INPUT);
    CHECK(refused.error().receivingResource->cause == api::ReceivingResourceCause::OVERSIZED);

    limits.owners = 2;
    work = tapeWork();
    api::detail::TapeFileSource constrained(RAW_QUOTE, {}, profile.schema, limits, profile.family, work, 128 * 1024);
    api::detail::TapeFileSource reference(RAW_QUOTE, {}, profile.schema, limits, profile.family, work);
    auto held = nextTapeData(constrained);
    auto expected = nextTapeData(reference);
    REQUIRE(held);
    REQUIRE(*held);
    REQUIRE(expected);
    REQUIRE(*expected);
    REQUIRE((*held)->records().size() == (*expected)->records().size());

    for (std::size_t i = 0; i < (*held)->records().size(); ++i)
        checkTapeRow((*held)->records()[i], (*expected)->records()[i]);

    REQUIRE((*held)->releaseBytes() + (*held)->residentBytes() <= limits.residentBytes);
    expected->reset();
    const auto blocked = nextTapeData(constrained);
    REQUIRE_FALSE(blocked.has_value());
    REQUIRE(blocked.error().receivingResource);
    CHECK(blocked.error().receivingResource->cause == api::ReceivingResourceCause::OCCUPIED);
    const auto deadline = constrained.deadline();
    work = tapeWork();
    const auto before = work;
    const auto repeated = constrained.next(work, std::chrono::steady_clock::now());
    REQUIRE_FALSE(repeated.has_value());
    REQUIRE(repeated.error().receivingResource);
    CHECK(repeated.error().receivingResource->cause == api::ReceivingResourceCause::OCCUPIED);
    CHECK(work.operations == before.operations);
    CHECK(work.visits == before.visits);
    CHECK(work.textUnits == before.textUnits);
    CHECK(work.bytes == before.bytes);
    CHECK(constrained.deadline() == deadline);
    held->reset();
    std::size_t resumedRows = 0;

    while (!reference.finished()) {
        auto actual = nextTapeData(constrained);
        expected = nextTapeData(reference);
        REQUIRE(actual);
        REQUIRE(expected);
        REQUIRE(actual->has_value() == expected->has_value());

        if (!*actual)
            continue;

        REQUIRE((*actual)->records().size() == (*expected)->records().size());

        for (std::size_t i = 0; i < (*actual)->records().size(); ++i)
            checkTapeRow((*actual)->records()[i], (*expected)->records()[i]);

        resumedRows += (*actual)->records().size();
        expected->reset();
    }

    CHECK(constrained.finished());
    CHECK(resumedRows > 0);
}

TEST_CASE("fixed byte tape uses accepted catalog field limits rather than network description limits") {
    api::EndpointOptions options;
    options.contract = api::DeliveryContract::STREAM;
    const auto profile = api::detail::prepareReceivingProfile(runtimeOptions(), options, {}, 0, true);
    auto limits = profile.endpoint.settings().budgets.session;
    REQUIRE(limits.context.bindings.fields > 0);
    limits.descriptions.fieldsPerDescription = 0;
    const auto partial = q::core::LocalSchema::create(
        std::vector<q::core::LocalRecord>{{0, u"Quote", false, {{120}}, {{u"Bid.Price", 0}}}}, limits.context.schema,
        q::core::LocalProfile::BINARY_FIELDS_V1);
    REQUIRE(partial);

    for (const auto *schema : {&profile.schema.get(), &*partial}) {
        CAPTURE(schema->records().size());
        auto work = tapeWork();
        api::detail::TapeFileSource baseline(RAW_QUOTE, {}, *schema, limits, profile.family, work);
        api::detail::TapeFileSource candidate(RAW_QUOTE, {}, *schema, limits, profile.family, work, 128 * 1024);
        std::size_t rows = 0;

        while (!baseline.finished()) {
            auto expected = nextTapeData(baseline);
            auto actual = nextTapeData(candidate);
            REQUIRE(expected);
            REQUIRE_MESSAGE(actual.has_value(), (actual ? "none" : actual.error().stage));
            REQUIRE(actual->has_value() == expected->has_value());

            if (!*actual)
                continue;

            REQUIRE((*actual)->records().size() == (*expected)->records().size());

            for (std::size_t i = 0; i < (*actual)->records().size(); ++i)
                checkTapeRow((*actual)->records()[i], (*expected)->records()[i]);

            rows += (*actual)->records().size();
        }

        CHECK(candidate.finished());
        CHECK(rows > 0);
    }
}

TEST_CASE("fixed tape DATA arena has an exact byte boundary and retries its framed suffix after final release") {
    api::EndpointOptions options;
    options.contract = api::DeliveryContract::STREAM;
    const auto profile = api::detail::prepareReceivingProfile(runtimeOptions(), options, {}, 0, true);
    const auto limits = profile.endpoint.settings().budgets.session;
    const auto first = [&](std::size_t frameBytes) {
        auto work = tapeWork();
        api::detail::TapeFileSource source(RAW_QUOTE, {}, profile.schema, limits, profile.family, work, frameBytes);

        return nextTapeData(source);
    };
    constexpr std::size_t complete = 128 * 1024;
    auto sample = first(complete);
    REQUIRE(sample);
    REQUIRE(*sample);
    REQUIRE((*sample)->residentBytes() == complete);
    const auto fixed = (*sample)->releaseBytes() - (*sample)->residentBytes();
    sample->reset();

    std::size_t low = 1;
    std::size_t high = complete;

    while (low < high) {
        const auto middle = low + (high - low) / 2;
        auto attempt = first(middle);

        if (attempt && *attempt) {
            high = middle;
        } else {
            REQUIRE_FALSE(attempt.has_value());
            REQUIRE(attempt.error().receivingResource);
            CHECK(attempt.error().receivingResource->cause == api::ReceivingResourceCause::OVERSIZED);
            low = middle + 1;
        }
    }

    CAPTURE(high);
    CAPTURE(fixed);
    auto exact = first(high);
    REQUIRE(exact);
    REQUIRE(*exact);
    CHECK((*exact)->residentBytes() == high);
    const auto below = first(high - 1);
    REQUIRE_FALSE(below.has_value());
    REQUIRE(below.error().receivingResource);
    CHECK(below.error().receivingResource->cause == api::ReceivingResourceCause::OVERSIZED);
    auto limited = limits;
    limited.residentBytes = fixed + complete;
    auto work = tapeWork();
    api::detail::TapeFileSource constrained(RAW_QUOTE, {}, profile.schema, limited, profile.family, work, complete);
    api::detail::TapeFileSource reference(RAW_QUOTE, {}, profile.schema, limits, profile.family, work);
    auto held = nextTapeData(constrained);
    REQUIRE(held);
    REQUIRE(*held);
    REQUIRE(nextTapeData(reference));
    const auto blocked = nextTapeData(constrained);
    REQUIRE_FALSE(blocked.has_value());
    REQUIRE(blocked.error().receivingResource);
    CHECK(blocked.error().receivingResource->domain == api::ReceivingResourceDomain::INPUT);
    CHECK(blocked.error().receivingResource->cause == api::ReceivingResourceCause::OCCUPIED);
    held->reset();
    auto resumed = nextTapeData(constrained);
    auto expected = nextTapeData(reference);
    REQUIRE(resumed);
    REQUIRE(*resumed);
    REQUIRE(expected);
    REQUIRE(*expected);
    REQUIRE((*resumed)->records().size() == (*expected)->records().size());

    for (std::size_t i = 0; i < (*resumed)->records().size(); ++i)
        checkTapeRow((*resumed)->records()[i], (*expected)->records()[i]);
}

TEST_CASE("byte tape decodes one whole frame past 64 and 128 rows and rejects a malformed final suffix atomically") {
    api::EndpointOptions options;
    options.contract = api::DeliveryContract::STREAM;
    const auto profile = api::detail::prepareReceivingProfile(runtimeOptions(), options, {}, 0, true);
    auto limits = profile.endpoint.settings().budgets.session;
    limits.residentBytes = 8 * 1024 * 1024;
    limits.frame = {65536, 65545};
    const auto read = [&](const std::filesystem::path &file) {
        auto work = tapeWork();
        api::detail::TapeFileSource source(file, {}, profile.schema, limits, profile.family, work, 2 * 1024 * 1024);

        return nextTapeData(source);
    };
    const auto original = read(RAW_QUOTE);
    REQUIRE(original);
    REQUIRE(*original);
    TemporaryTape fixture;
    constexpr std::size_t repetitions = 129;
    const auto large = read(fixture.writeQuoteFrame(repetitions, false));
    REQUIRE_MESSAGE(large.has_value(), (large ? "none" : large.error().stage));
    REQUIRE(*large);
    const auto reference = (*original)->records();
    const auto rows = (*large)->records();
    REQUIRE(rows.size() == repetitions * reference.size());

    for (std::size_t i = 0; i < rows.size(); ++i)
        checkTapeRow(rows[i], reference[i % reference.size()]);

    const auto rejected = read(fixture.writeQuoteFrame(repetitions, true));
    REQUIRE_FALSE(rejected.has_value());
    CHECK(rejected.error().code == api::ErrorCode::PROTOCOL_FAILURE);
}

TEST_CASE("byte tape preserves nullable text and opaque attachment storage across different bound schemas") {
    api::EndpointOptions options;
    options.contract = api::DeliveryContract::STREAM;
    const auto profile = api::detail::prepareReceivingProfile(runtimeOptions(), options, {}, 0, true);
    const auto limits = profile.endpoint.settings().budgets.session;
    constexpr q::core::SchemaLimits schemaLimits{16, 128, 256, 128, 16384};
    const auto compare = [&](const q::core::LocalSchema &schema, const std::filesystem::path &path) {
        CAPTURE(path.string());
        auto work = tapeWork();
        api::detail::TapeFileSource baseline(path, {}, schema, limits, profile.family, work);
        api::detail::TapeFileSource byteSource(path, {}, schema, limits, profile.family, work, 128 * 1024);
        auto reference = nextTapeData(baseline);
        auto actual = nextTapeData(byteSource);
        REQUIRE(reference);
        REQUIRE(*reference);
        REQUIRE(actual);
        REQUIRE(*actual);
        REQUIRE((*reference)->records().size() == (*actual)->records().size());

        for (std::size_t i = 0; i < (*reference)->records().size(); ++i)
            checkTapeRow((*actual)->records()[i], (*reference)->records()[i]);
    };
    const auto text = q::events::defaultTextMessageSchema(schemaLimits);
    const auto attachment = q::events::defaultMessageSchema(schemaLimits);
    REQUIRE(text);
    REQUIRE(attachment);

    for (auto name : {"TextMessage-null.qtp", "TextMessage-empty.qtp", "TextMessage-units.qtp"})
        compare(*text, FIXTURES / "text-events/capture-v1" / name);

    for (auto name : {"Message-null.qtp", "Message-bytes-empty.qtp", "Message-bytes-content.qtp"})
        compare(*attachment, FIXTURES / "attachments/capture-v1" / name);
}

void expectCleanEof(const std::shared_ptr<api::Endpoint> &endpoint) {
    const auto state = endpoint->awaitState(api::EndpointState::CLOSED, std::chrono::steady_clock::now() + 8s);
    const auto closed = endpoint->closeAndAwaitTermination();
    INFO("state=", static_cast<int>(state.state), ", diagnostic=", closed.diagnostic.stage,
         ", detail=", closed.diagnostic.detailCode);
    REQUIRE(state.status == api::WaitStatus::REACHED);
    CHECK(closed.drained);
    CHECK_FALSE(closed.hadGap);
    CHECK_FALSE(closed.deadlineExpired);
    CHECK(closed.diagnostic.code == api::ErrorCode::NONE);
    CHECK(endpoint->getStatistics().final);
}

TEST_CASE("real RAW tape routes IBM Quote through ordinary STREAM and TICKER subscriptions") {
    for (const auto contract : {api::DeliveryContract::STREAM, api::DeliveryContract::TICKER}) {
        CAPTURE(contract);
        std::vector<q::events::Quote> received;
        std::optional<q::events::Quote> latest;
        bool observedLatestWhileClosing = false;
        std::optional<std::uint64_t> observedSourceEpoch;
        api::ApiRuntime runtime(runtimeOptions());
        api::EndpointOptions options;
        options.contract = contract;
        const auto endpoint = runtime.createEndpoint(options);
        const auto feed = endpoint->getFeed();
        const auto subscription = feed->createSubscription<q::events::Quote>();
        subscription->addSymbols("IBM");
        subscription->addEventListener([&received, &latest, &observedLatestWhileClosing, &observedSourceEpoch,
                                        weak = std::weak_ptr(subscription), weakFeed = std::weak_ptr(feed),
                                        weakEndpoint = std::weak_ptr(endpoint)](auto batch) {
            received.insert(received.end(), batch.begin(), batch.end());

            const auto active = weakEndpoint.lock();
            const auto attachedFeed = weakFeed.lock();

            if (active && attachedFeed) {
                auto value = attachedFeed->getLastEventIfSubscribed<q::events::Quote>("IBM");

                if (active->getState() == api::EndpointState::CONNECTED) {
                    latest = std::move(value);
                } else {
                    observedLatestWhileClosing = observedLatestWhileClosing || value.has_value();
                }
            }

            if (const auto owner = weak.lock()) {
                observedSourceEpoch = owner->getStatistics().sourceEpoch;
            }
        });
        endpoint->connectTape(RAW_QUOTE);
        expectCleanEof(endpoint);

        REQUIRE_FALSE(received.empty());
        CHECK(std::ranges::all_of(received, [](const auto &value) {
            return value.symbol == u"IBM";
        }));
        CHECK(received.back().bidPrice.raw == 2617730);
        CHECK(received.back().eventTime == 1600000002123);

        if (contract == api::DeliveryContract::STREAM) {
            REQUIRE(received.size() == 2);
            CHECK(received.front().bidPrice.raw == 2566530);
            CHECK(received.front().eventTime == 1600000000123);
            CHECK_FALSE(latest);
        } else {
            REQUIRE(latest);
            CHECK(latest->symbol == u"IBM");
            CHECK(latest->bidPrice.raw == received.back().bidPrice.raw);
            CHECK(latest->eventTime == received.back().eventTime);
        }

        CHECK_FALSE(observedLatestWhileClosing);
        CHECK_FALSE(feed->getLastEventIfSubscribed<q::events::Quote>("IBM"));
        CHECK(subscription->getStatistics().final);
        CHECK(observedSourceEpoch == 1);
        CHECK_FALSE(subscription->getStatistics().sourceEpoch);
        CHECK_FALSE(endpoint->getEffectiveConfiguration().acceptedAddress);
        CHECK_FALSE(endpoint->getAggregationPeriodInfo());
        const auto connection = endpoint->getStatistics().connection;
        CHECK(connection.readBytes.availability == q::core::StatisticAvailability::UNSUPPORTED);
        CHECK(connection.writtenSubscriptionRecords.availability == q::core::StatisticAvailability::UNSUPPORTED);
        CHECK(connection.connectionAttempts.availability == q::core::StatisticAvailability::UNSUPPORTED);
        CHECK_FALSE(connection.sourceEpoch);
        CHECK(connection.activeConnections == 0);
    }
}

TEST_CASE("active latest requests refuse a selected tape while passive TICKER playback still reads the cache") {
    std::optional<q::events::Quote> passive;
    api::ApiRuntime runtime(runtimeOptions());
    const auto endpoint = runtime.createEndpoint();
    const auto feed = endpoint->getFeed();
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    const auto pending = feed->requestLastEvent<q::events::Quote>("IBM", deadline);
    CHECK_FALSE(pending.isDone());
    CHECK(endpoint->getStatistics().connection.connectionAttempts.value == 0);

    const auto subscription = feed->createSubscription<q::events::Quote>();
    subscription->addSymbols("IBM");
    subscription->addEventListener([&passive, weak = std::weak_ptr(feed)](std::span<const q::events::Quote>) {
        if (const auto owner = weak.lock()) {
            if (auto value = owner->getLastEventIfSubscribed<q::events::Quote>("IBM"))
                passive = std::move(value);
        }
    });
    const auto diagnostic = [](auto operation) {
        try {
            operation();
        } catch (const api::Error &error) {
            return error.diagnostic();
        }

        return api::Diagnostic{};
    };

    endpoint->connectTape(RAW_QUOTE);
    CHECK(pending.isDone());
    const auto selected = diagnostic([&] {
        static_cast<void>(pending.await());
    });
    const auto fixed = diagnostic([&] {
        static_cast<void>(feed->requestLastEvent<q::events::Quote>("IBM", deadline));
    });
    CHECK(selected.code == api::ErrorCode::UNSUPPORTED_PROFILE);
    CHECK(fixed.code == api::ErrorCode::UNSUPPORTED_PROFILE);
    CHECK(selected.stage == "latest-event-request-tape");
    CHECK(fixed.stage == selected.stage);
    CHECK_FALSE(pending.cancel());

    expectCleanEof(endpoint);
    REQUIRE(passive);
    CHECK(passive->symbol == u"IBM");
    CHECK(passive->bidPrice.raw > 0);
    CHECK(diagnostic([&] {
              static_cast<void>(pending.await());
          }).code == api::ErrorCode::UNSUPPORTED_PROFILE);
}

TEST_CASE("active latest request keeps the tape refusal after a stop before file activation") {
    std::atomic<bool> stopped{false};
    api::ApiRuntime runtime(runtimeOptions());
    const auto endpoint = runtime.createEndpoint();
    const auto feed = endpoint->getFeed();
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    const auto pending = feed->requestLastEvent<q::events::Quote>("IBM", deadline);

    endpoint->addStateChangeListener([&stopped, weak = std::weak_ptr(endpoint)](auto, auto state) {
        if (state == api::EndpointState::CONNECTING) {
            if (const auto owner = weak.lock()) {
                owner->stopTape(api::TapeStopMode::ABORT);
                stopped = true;
            }
        }
    });

    // The worker drains CONNECTING before opening a source. This path must never be opened.
    endpoint->connectTape(FIXTURES / "stopped-before-tape-activation.qtp");
    REQUIRE(endpoint->awaitState(api::EndpointState::CLOSED, deadline).status == api::WaitStatus::REACHED);
    REQUIRE(stopped.load());
    const auto closed = endpoint->closeAndAwaitTermination();
    CHECK(closed.diagnostic.code == api::ErrorCode::NONE);
    CHECK_FALSE(closed.deadlineExpired);
    CHECK(endpoint->getStateChangeDiagnostic().code == api::ErrorCode::NONE);

    api::Diagnostic failure;
    try {
        static_cast<void>(pending.await());
    } catch (const api::Error &error) {
        failure = error.diagnostic();
    }

    CHECK(pending.isDone());
    CHECK_FALSE(pending.cancel());
    CHECK(failure.code == api::ErrorCode::UNSUPPORTED_PROFILE);
    CHECK(failure.stage == "latest-event-request-tape");
}

TEST_CASE("indexed HISTORY snapshot requests refuse tape without affecting ordinary playback") {
    std::atomic<bool> stopped{false};
    std::atomic<std::size_t> received{0};
    auto options = runtimeOptions();
    options.maximumSubscriptionsPerEndpoint = 3;
    api::ApiRuntime runtime(options);
    const auto endpoint = runtime.createEndpoint({.contract = api::DeliveryContract::HISTORY});
    const auto feed = endpoint->getFeed();
    const auto &source = q::events::IndexedEventSource::DEFAULT;
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    constexpr std::int64_t EVENT_TIME = 2001;
    const auto indexed = feed->requestIndexedEvents<q::events::TimeAndSale>(u"AAPL", source, deadline);
    const auto series = feed->requestTimeSeries<q::events::TimeAndSale>(u"AAPL", EVENT_TIME, EVENT_TIME, deadline);
    const auto cancelled = feed->requestIndexedEvents<q::events::TimeAndSale>(u"IBM", source, deadline);
    REQUIRE_FALSE(indexed.isDone());
    REQUIRE_FALSE(series.isDone());
    REQUIRE(cancelled.cancel());

    const auto getDiagnostic = [](auto operation) {
        try {
            operation();
        } catch (const api::Error &error) {
            return error.diagnostic();
        }

        return api::Diagnostic{};
    };
    const auto checkTapeRefusal = [&getDiagnostic](auto operation) {
        const auto diagnostic = getDiagnostic(operation);
        CHECK(diagnostic.code == api::ErrorCode::UNSUPPORTED_PROFILE);
        CHECK(diagnostic.stage == "history-snapshot-tape");
    };

    SUBCASE("Selected real HISTORY source rejects both admissions") {
        const auto subscription = feed->createTimeSeriesSubscription<q::events::TimeAndSale>();
        subscription->setFromTime(0);
        subscription->addSymbols("AAPL");
        subscription->addEventListener([&received](auto batch) {
            received += batch.size();
        });

        endpoint->connectTape(HISTORY_SALE, {.initiallyPaused = true});
        REQUIRE(indexed.isDone());
        REQUIRE(series.isDone());
        checkTapeRefusal([&] {
            static_cast<void>(feed->getIndexedEventsIfSubscribed<q::events::TimeAndSale>(u"AAPL", source));
        });
        checkTapeRefusal([&] {
            static_cast<void>(feed->requestIndexedEvents<q::events::TimeAndSale>(u"AAPL", source, deadline));
        });
        constexpr auto OUTSIDE_EVENT_TIME = std::numeric_limits<std::int64_t>::max();

        for (const auto time : {EVENT_TIME, OUTSIDE_EVENT_TIME}) {
            checkTapeRefusal([&] {
                static_cast<void>(feed->getTimeSeriesIfSubscribed<q::events::TimeAndSale>(u"AAPL", time, time));
            });
            checkTapeRefusal([&] {
                static_cast<void>(feed->requestTimeSeries<q::events::TimeAndSale>(u"AAPL", time, time, deadline));
            });
        }

        CHECK(received.load() == 0);
        endpoint->setTapePaused(false);
        expectCleanEof(endpoint);
        CHECK(received.load() == 3);
    }

    SUBCASE("Stop before source activation preserves the admission outcome") {
        endpoint->addStateChangeListener([&stopped, weak = std::weak_ptr(endpoint)](auto, auto state) {
            if (state == api::EndpointState::CONNECTING) {
                if (const auto owner = weak.lock()) {
                    owner->stopTape(api::TapeStopMode::ABORT);
                    stopped = true;
                }
            }
        });

        endpoint->connectTape(FIXTURES / "stopped-before-tape-activation.qtp");
        REQUIRE(indexed.isDone());
        REQUIRE(series.isDone());
        REQUIRE(endpoint->awaitState(api::EndpointState::CLOSED, deadline).status == api::WaitStatus::REACHED);
        REQUIRE(stopped.load());
        const auto closed = endpoint->closeAndAwaitTermination();
        CHECK(closed.diagnostic.code == api::ErrorCode::NONE);
        CHECK_FALSE(closed.deadlineExpired);
    }

    for (const auto *pending : {&indexed, &series}) {
        CHECK_FALSE(pending->cancel());
        checkTapeRefusal([&] {
            static_cast<void>(pending->get());
        });
    }

    const auto failure = getDiagnostic([&] {
        static_cast<void>(cancelled.get());
    });
    CHECK(failure.code == api::ErrorCode::REQUEST_CANCELLED);
    CHECK(failure.stage == "history-snapshot-cancelled");
}

TEST_CASE("active latest request batch settles pending tape children and preserves duplicate cancellation") {
    api::ApiRuntime runtime(runtimeOptions());
    const auto endpoint = runtime.createEndpoint();
    const auto feed = endpoint->getFeed();
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    const auto requests = feed->requestLastEvents<q::events::Quote>({"IBM", "IBM", "MSFT"}, deadline);
    REQUIRE(requests.size() == 3);
    CHECK(requests[0].getSymbol() == u"IBM");
    CHECK(requests[1].getSymbol() == u"IBM");
    CHECK(requests[2].getSymbol() == u"MSFT");
    REQUIRE(requests[0].cancel());
    CHECK_FALSE(requests[1].isDone());
    CHECK_FALSE(requests[2].isDone());
    CHECK(endpoint->getStatistics().connection.connectionAttempts.value == 0);

    const auto diagnostic = [](auto operation) {
        try {
            operation();
        } catch (const api::Error &error) {
            return error.diagnostic();
        }

        return api::Diagnostic{};
    };

    endpoint->connectTape(RAW_QUOTE, {.initiallyPaused = true});
    CHECK(requests[1].isDone());
    CHECK(requests[2].isDone());

    const auto cancelled = diagnostic([&] {
        static_cast<void>(requests[0].await());
    });
    CHECK(cancelled.code == api::ErrorCode::REQUEST_CANCELLED);
    CHECK(cancelled.stage == "latest-event-request-cancelled");

    CHECK_FALSE(requests[0].cancel());

    for (std::size_t index = 1; index < requests.size(); ++index) {
        const auto &request = requests[index];
        CHECK_FALSE(request.cancel());
        const auto selected = diagnostic([&] {
            static_cast<void>(request.await());
        });
        CHECK(selected.code == api::ErrorCode::UNSUPPORTED_PROFILE);
        CHECK(selected.stage == "latest-event-request-tape");
    }

    const auto fixed = diagnostic([&] {
        static_cast<void>(feed->requestLastEvents<q::events::Quote>({"IBM", "MSFT"}, deadline));
    });
    CHECK(fixed.code == api::ErrorCode::UNSUPPORTED_PROFILE);
    CHECK(fixed.stage == "latest-event-request-tape");

    REQUIRE(endpoint->awaitState(api::EndpointState::CONNECTED, deadline).status == api::WaitStatus::REACHED);
    endpoint->setTapePaused(false);
    expectCleanEof(endpoint);
}

TEST_CASE("explicit HISTORY tape preserves typed trades and does not produce STREAM events") {
    for (const auto contract : {api::DeliveryContract::HISTORY, api::DeliveryContract::STREAM}) {
        CAPTURE(contract);
        std::vector<q::events::TimeAndSale> received;
        api::ApiRuntime runtime(runtimeOptions());
        api::EndpointOptions options;
        options.contract = contract;
        const auto endpoint = runtime.createEndpoint(options);
        const auto feed = endpoint->getFeed();
        const auto subscription = contract == api::DeliveryContract::HISTORY
                                      ? feed->createTimeSeriesSubscription<q::events::TimeAndSale>()
                                      : feed->createSubscription<q::events::TimeAndSale>();

        if (contract == api::DeliveryContract::HISTORY) {
            subscription->setFromTime(0);
        }

        subscription->addSymbols("AAPL");
        subscription->addEventListener([&received](auto batch) {
            received.insert(received.end(), batch.begin(), batch.end());
        });
        endpoint->connectTape(HISTORY_SALE);
        expectCleanEof(endpoint);

        if (contract == api::DeliveryContract::HISTORY) {
            REQUIRE(received.size() == 3);
            CHECK(std::ranges::any_of(received, [](const auto &sale) {
                return sale.symbol == u"AAPL" && sale.tradeId == 9007199254740993LL && sale.getTime() == 2001 &&
                       sale.eventTime == 7200;
            }));
        } else {
            CHECK(received.empty());
        }
    }
}

TEST_CASE("relative tape timeline scales from its first timestamp and freezes the pending deadline while paused") {
    using Clock = std::chrono::steady_clock;
    const auto start = Clock::time_point{} + 1s;
    const api::TapeSourceOptions options{.playback = api::TapePlaybackPolicy::SOURCE_TIME, .speedPercent = 200};
    api::detail::TapePlaybackClock clock(options);
    CHECK(clock.schedule(std::nullopt, start));
    CHECK_FALSE(clock.deadline());
    CHECK(clock.schedule(1000, start));
    CHECK(clock.ready(start));
    CHECK(clock.schedule(1001, start));
    CHECK(clock.deadline() == start + 1ms);
    CHECK(clock.schedule(2000, start));
    CHECK(clock.deadline() == start + 500ms);
    CHECK_FALSE(clock.ready(start + 499ms));
    CHECK(clock.setPaused(true, start + 100ms));
    CHECK_FALSE(clock.ready(start + 30s));
    CHECK_FALSE(clock.deadline());
    CHECK(clock.setPaused(false, start + 1100ms));
    CHECK(clock.deadline() == start + 1500ms);
    CHECK(clock.ready(start + 1500ms));
    clock.delivered();
    CHECK(clock.schedule(1500, start + 1500ms));
    CHECK(clock.deadline() == start + 1500ms);

    api::detail::TapePlaybackClock extreme(options);
    CHECK(extreme.schedule(std::numeric_limits<std::int64_t>::min(), start));
    CHECK_FALSE(extreme.schedule(std::numeric_limits<std::int64_t>::max(), start));
}

TEST_CASE("initially paused Feed resumes paced Quote delivery with the original Java event times") {
    using Clock = std::chrono::steady_clock;
    std::vector<q::events::Quote> received;
    std::atomic<std::size_t> callbacks = 0;
    Clock::time_point lastCallback;
    api::ApiRuntime runtime(runtimeOptions());
    const auto endpoint = runtime.createEndpoint();
    CHECK_THROWS_AS(endpoint->setTapePaused(true), api::Error);
    const auto subscription = endpoint->getFeed()->createSubscription<q::events::Quote>();
    subscription->addSymbols("IBM");
    subscription->addEventListener([&](auto batch) {
        received.insert(received.end(), batch.begin(), batch.end());
        lastCallback = Clock::now();
        ++callbacks;
    });

    const api::TapeSourceOptions options{
        .playback = api::TapePlaybackPolicy::SOURCE_TIME, .speedPercent = 1000, .initiallyPaused = true};
    endpoint->connectTape(RAW_QUOTE, options);
    REQUIRE(endpoint->awaitState(api::EndpointState::CONNECTED, Clock::now() + 5s).status == api::WaitStatus::REACHED);
    CHECK(callbacks.load() == 0);
    const auto resume = Clock::now();
    endpoint->setTapePaused(false);
    expectCleanEof(endpoint);
    REQUIRE(received.size() == 2);
    CHECK(received[0].eventTime == 1600000000123);
    CHECK(received[1].eventTime == 1600000002123);
    CHECK(lastCallback >= resume + 200ms);
    CHECK_THROWS_AS(endpoint->setTapePaused(true), api::Error);
}

TEST_CASE("tape EOF without times and a malformed timed suffix retain different outcomes") {
    for (const auto malformed : {false, true}) {
        CAPTURE(malformed);
        std::vector<q::events::Quote> received;
        api::ApiRuntime runtime(runtimeOptions());
        const auto endpoint = runtime.createEndpoint(api::EndpointOptions{.contract = api::DeliveryContract::STREAM});
        const auto subscription = endpoint->getFeed()->createSubscription<q::events::Quote>();
        subscription->addSymbols({"IBM", "MSFT"});
        subscription->addEventListener([&](auto batch) {
            received.insert(received.end(), batch.begin(), batch.end());
        });
        const auto name = malformed ? "quote-truncated.qtp" : "quote-none.qtp";
        const api::TapeSourceOptions options{.playback = api::TapePlaybackPolicy::SOURCE_TIME,
                                             .speedPercent = 10'000,
                                             .maximumSourceSpan = malformed ? 24h : 1ms};
        endpoint->connectTape(JAVA_QUOTE_TAPES / name, options);

        if (malformed) {
            const auto result = endpoint->awaitState(api::EndpointState::FAILED, std::chrono::steady_clock::now() + 5s);
            REQUIRE(result.status == api::WaitStatus::REACHED);
            const auto close = endpoint->closeAndAwaitTermination();
            CHECK(close.diagnostic.code == api::ErrorCode::PROTOCOL_FAILURE);
            CHECK(close.hadGap);
            REQUIRE(received.size() == 2);
            CHECK(received[0].eventTime == 1600000000123);
            CHECK(received[1].eventTime == 1600000001123);
        } else {
            expectCleanEof(endpoint);
            REQUIRE(received.size() == 3);
            CHECK(std::ranges::all_of(received, [](const auto &value) {
                return value.eventTime == 0;
            }));
        }
    }
}

TEST_CASE("closing a paced Feed does not wait for a future envelope") {
    std::promise<void> first;
    auto delivered = first.get_future();
    std::size_t callbacks = 0;
    api::ApiRuntime runtime(runtimeOptions());
    const auto endpoint = runtime.createEndpoint();
    const auto subscription = endpoint->getFeed()->createSubscription<q::events::Quote>();
    subscription->addSymbols("IBM");
    subscription->addEventListener([&](auto batch) {
        if (callbacks == 0) {
            first.set_value();
        }

        callbacks += batch.size();
    });
    endpoint->connectTape(RAW_QUOTE, {.playback = api::TapePlaybackPolicy::SOURCE_TIME, .speedPercent = 1});
    REQUIRE(delivered.wait_for(5s) == std::future_status::ready);
    const auto close = endpoint->closeAndAwaitTermination();
    CHECK(close.drained);
    CHECK_FALSE(close.deadlineExpired);
    CHECK(callbacks == 1);
}

TEST_CASE("relative tape source span refusal preserves the admitted prefix") {
    std::vector<q::events::Quote> received;
    api::ApiRuntime runtime(runtimeOptions());
    const auto endpoint = runtime.createEndpoint();
    const auto subscription = endpoint->getFeed()->createSubscription<q::events::Quote>();
    subscription->addSymbols("IBM");
    subscription->addEventListener([&](auto batch) {
        received.insert(received.end(), batch.begin(), batch.end());
    });
    CHECK_THROWS_AS(
        endpoint->connectTape(RAW_QUOTE, {.playback = api::TapePlaybackPolicy::SOURCE_TIME, .speedPercent = 0}),
        api::Error);
    endpoint->connectTape(RAW_QUOTE, {.playback = api::TapePlaybackPolicy::SOURCE_TIME, .maximumSourceSpan = 1ms});
    const auto failed = endpoint->awaitState(api::EndpointState::FAILED, std::chrono::steady_clock::now() + 5s);
    REQUIRE(failed.status == api::WaitStatus::REACHED);
    const auto close = endpoint->closeAndAwaitTermination();
    CHECK(close.diagnostic.code == api::ErrorCode::TAPE_TIMING_RANGE);
    CHECK(close.hadGap);
    REQUIRE(received.size() == 1);
    CHECK(received.front().eventTime == 1600000000123);
}

TEST_CASE("tape restart cancels a queued old callback and reopens from byte zero on the same subscription") {
    using Clock = std::chrono::steady_clock;
    std::vector<q::events::Quote> quotes;
    std::optional<std::uint64_t> observedEpoch;
    api::ApiRuntime runtime(runtimeOptions());
    const auto endpoint =
        runtime.createEndpoint({.contract = api::DeliveryContract::STREAM, .pollInterval = 2s, .drainTimeout = 1s});
    const auto policy = std::make_shared<HeldTapeCallbacks>();
    endpoint->setEventExecutor(policy);
    const auto subscription = endpoint->getFeed()->createSubscription<q::events::Quote>();
    subscription->addSymbols("IBM");
    subscription->addEventListener([&quotes, &observedEpoch, owner = std::weak_ptr(subscription)](auto batch) {
        quotes.insert(quotes.end(), batch.begin(), batch.end());

        if (const auto current = owner.lock()) {
            observedEpoch = current->getStatistics().sourceEpoch;
        }
    });
    CHECK_THROWS_AS(endpoint->restartTape(), api::Error);
    CHECK_THROWS_AS(endpoint->stopTape(), api::Error);
    endpoint->connectTape(RAW_QUOTE, {.playback = api::TapePlaybackPolicy::SOURCE_TIME, .speedPercent = 1});
    auto stale = policy->take();
    REQUIRE(stale);
    CHECK(subscription->getStatistics().sourceEpoch == 1);
    endpoint->restartTape();
    const auto restarted = endpoint->awaitState(api::EndpointState::CONNECTED, Clock::now() + 5s);
    INFO("restart status=", static_cast<unsigned>(restarted.status), ", state=", static_cast<unsigned>(restarted.state),
         ", code=", static_cast<unsigned>(restarted.diagnostic.code), ", stage=", restarted.diagnostic.stage,
         ", nativeCode=", restarted.diagnostic.nativeCode, ", detailCode=", restarted.diagnostic.detailCode);
    REQUIRE(restarted.status == api::WaitStatus::REACHED);
    auto first = policy->take();
    REQUIRE(first);
    CHECK(stale->run() == api::CallbackTaskRunResult::CANCELLED);
    CHECK(first->run() == api::CallbackTaskRunResult::COMPLETED);
    REQUIRE(quotes.size() == 1);
    CHECK(quotes.front().bidPrice.raw == 2566530);
    CHECK(observedEpoch == 2);

    endpoint->stopTape(api::TapeStopMode::ABORT);
    const auto closed = endpoint->closeAndAwaitTermination();
    CHECK_FALSE(closed.drained);
    CHECK_FALSE(closed.deadlineExpired);
    CHECK(closed.hadGap);
    CHECK(endpoint->getState() == api::EndpointState::CLOSED);
    CHECK(subscription->getStatistics().final);
    CHECK_THROWS_AS(endpoint->restartTape(), api::Error);
}

TEST_CASE("tape restart invalidates old HISTORY coverage and rebuilds it on a new epoch") {
    using Clock = std::chrono::steady_clock;
    const TemporaryTape tape;
    const auto path = tape.write();
    std::atomic<std::size_t> events = 0;
    api::ApiRuntime runtime(runtimeOptions());
    const auto endpoint = runtime.createEndpoint({.contract = api::DeliveryContract::HISTORY, .drainTimeout = 5s});
    const auto subscription = endpoint->getFeed()->createTimeSeriesSubscription<q::events::TimeAndSale>();
    subscription->setFromTime(0);
    subscription->addSymbols("AAPL");
    subscription->addEventListener([&events, owner = std::weak_ptr(endpoint)](auto batch) {
        if (const auto current = owner.lock()) {
            current->setTapePaused(true);
        }

        events += batch.size();
    });

    const auto complete = [](const api::HistorySubscriptionSnapshot &cut, std::uint64_t epoch) {
        return cut.state == api::HistoryObservationState::CURRENT && cut.sourceEpoch == epoch &&
               cut.ranges.size() == 1 && cut.ranges.front().status.completeDeliveredRange;
    };
    const auto awaitHistory = [&](std::uint64_t epoch) {
        const auto deadline = Clock::now() + 5s;

        do {
            const auto snapshot = subscription->getHistorySnapshot();

            if (complete(snapshot, epoch)) {
                return true;
            }

            std::this_thread::sleep_for(1ms);
        } while (Clock::now() < deadline);

        return false;
    };

    endpoint->connectTape(path);
    const auto firstComplete = awaitHistory(1);
    INFO("first cut state=", static_cast<unsigned>(subscription->getHistorySnapshot().state),
         ", endpoint=", static_cast<unsigned>(endpoint->getState()), ", events=", events.load());
    REQUIRE(firstComplete);
    CHECK(events.load() == 3);
    endpoint->restartTape();
    const auto restarted = endpoint->awaitState(api::EndpointState::CONNECTED, Clock::now() + 5s);
    INFO("restart status=", static_cast<unsigned>(restarted.status), ", state=", static_cast<unsigned>(restarted.state),
         ", code=", static_cast<unsigned>(restarted.diagnostic.code), ", stage=", restarted.diagnostic.stage,
         ", nativeCode=", restarted.diagnostic.nativeCode, ", detailCode=", restarted.diagnostic.detailCode);
    REQUIRE(restarted.status == api::WaitStatus::REACHED);
    const auto between = subscription->getHistorySnapshot();
    CHECK_FALSE(complete(between, 1));
    CHECK_FALSE(complete(between, 2));
    CHECK(events.load() == 3);
    endpoint->setTapePaused(false);
    REQUIRE(awaitHistory(2));
    CHECK(events.load() == 6);

    endpoint->stopTape();
    const auto closed = endpoint->closeAndAwaitTermination();
    CHECK_FALSE(closed.deadlineExpired);
    CHECK(endpoint->getState() == api::EndpointState::CLOSED);
    CHECK(subscription->getHistorySnapshot().final);
}

TEST_CASE("a terminal stop cancels a restart selected from the last delivered callback") {
    std::vector<std::uint64_t> epochs;
    api::ApiRuntime runtime(runtimeOptions());
    const auto endpoint = runtime.createEndpoint({.contract = api::DeliveryContract::STREAM});
    const auto subscription = endpoint->getFeed()->createSubscription<q::events::Quote>();
    subscription->addSymbols("IBM");
    subscription->addEventListener([&, owner = std::weak_ptr(endpoint), sub = std::weak_ptr(subscription)](auto) {
        if (const auto current = sub.lock()) {
            epochs.push_back(current->getStatistics().sourceEpoch.value_or(0));
        }

        if (const auto current = owner.lock()) {
            current->restartTape();
            current->stopTape();
        }
    });
    endpoint->connectTape(RAW_QUOTE);
    expectCleanEof(endpoint);
    CHECK(epochs == std::vector<std::uint64_t>{1});
}

TEST_CASE("tape restart times out without overlapping a running old callback") {
    using Clock = std::chrono::steady_clock;
    std::promise<void> entered;
    std::promise<void> release;
    auto started = entered.get_future();
    const auto proceed = release.get_future();
    api::ApiRuntime runtime(runtimeOptions());
    const auto endpoint =
        runtime.createEndpoint({.contract = api::DeliveryContract::STREAM, .pollInterval = 2s, .drainTimeout = 250ms});
    const auto policy = std::make_shared<HeldTapeCallbacks>();
    endpoint->setEventExecutor(policy);
    const auto subscription = endpoint->getFeed()->createSubscription<q::events::Quote>();
    subscription->addSymbols("IBM");
    subscription->addEventListener([&](auto) {
        entered.set_value();
        static_cast<void>(proceed.wait_for(5s));
    });
    endpoint->connectTape(RAW_QUOTE);
    auto task = policy->take();
    REQUIRE(task);
    std::jthread host([&] {
        static_cast<void>(task->run());
    });
    REQUIRE(started.wait_for(5s) == std::future_status::ready);
    endpoint->restartTape();
    const auto failed = endpoint->awaitState(api::EndpointState::FAILED, Clock::now() + 1500ms);
    CHECK(failed.status == api::WaitStatus::REACHED);
    CHECK_FALSE(subscription->getStatistics().sourceEpoch);
    CHECK_FALSE(endpoint->getStatistics().final);
    release.set_value();

    const auto closed = endpoint->closeAndAwaitTermination();
    CHECK(closed.diagnostic.code == api::ErrorCode::TAPE_RESTART_TIMEOUT);
    CHECK(closed.deadlineExpired);
    CHECK_FALSE(closed.drained);
}

TEST_CASE("local tape path and quotas reject cleanly and malformed input is not clean EOF") {
    struct Refusal {
        std::filesystem::path path;
        api::TapeSourceOptions options;
        api::ErrorCode expected;
    };

    const Refusal refusals[] = {
        {FIXTURES / "nonexistent-tape-feed-file.qtp", {}, api::ErrorCode::TAPE_IO_FAILURE},
        {FIXTURES, {}, api::ErrorCode::TAPE_IO_FAILURE},
        {RAW_QUOTE, {1, 65'536}, api::ErrorCode::RESOURCE_LIMIT},
        {RAW_QUOTE, {64 * 1024 * 1024, 1}, api::ErrorCode::RESOURCE_LIMIT},
        {FIXTURES / "protocol/raw-tape/expected/timestamp-truncated-1.qtp", {}, api::ErrorCode::PROTOCOL_FAILURE}};

    for (const auto &refusal : refusals) {
        api::ApiRuntime runtime(runtimeOptions());
        const auto endpoint = runtime.createEndpoint();
        const auto subscription = endpoint->getFeed()->createSubscription<q::events::Quote>();
        subscription->addSymbols("IBM");
        endpoint->connectTape(refusal.path, refusal.options);
        const auto state = endpoint->awaitState(api::EndpointState::FAILED, std::chrono::steady_clock::now() + 8s);
        const auto closed = endpoint->closeAndAwaitTermination();
        INFO("state=", static_cast<int>(state.state), ", stage=", closed.diagnostic.stage,
             ", code=", static_cast<int>(closed.diagnostic.code));
        REQUIRE(state.status == api::WaitStatus::REACHED);
        CHECK_FALSE(closed.drained);
        CHECK(closed.diagnostic.code == refusal.expected);
        CHECK(endpoint->getStatistics().final);
    }

    api::ApiRuntime runtime(runtimeOptions());
    const auto endpoint = runtime.createEndpoint();
    CHECK_THROWS_AS(endpoint->connectTape({}, {}), api::Error);
    CHECK_THROWS_AS(endpoint->connectTape(RAW_QUOTE, {0, 1}), api::Error);
    CHECK(endpoint->getState() == api::EndpointState::NOT_CONNECTED);
}
} // namespace

TEST_CASE("funded tape CONTROL admits its complete newly retained descriptor and binding allocations") {
    api::EndpointOptions options;
    options.contract = api::DeliveryContract::STREAM;
    auto profile = api::detail::prepareReceivingProfile(runtimeOptions(), options, {}, 0, true);
    auto origin = std::make_shared<const q::core::LocalSchema>(profile.schema.get());
    auto limits = profile.endpoint.settings().budgets.session;
    limits.snapshotBytes = 0;
    const auto fee = *q::core::detail::qualifiedRecordControlBytes<q::core::detail::RecordByteState>();
    TemporaryTape tape;
    const auto path = tape.writeQuoteDescription();
    auto legacyWork = tapeWork();
    CHECK_THROWS_AS(api::detail::TapeFileSource(path, {}, *origin, limits, profile.family, legacyWork),
                    std::invalid_argument);
    constexpr std::size_t maximum = 16 * 1024 * 1024;
    auto check = [&](std::size_t decodedCap, bool fits) {
        auto domains = q::core::detail::SourceByteDomains::create(maximum, fee);
        REQUIRE(domains);
        q::core::detail::RecordByteReservation enclosing(domains->input(), sizeof(api::detail::TapeFileSource));
        auto copy =
            q::core::detail::copyFundedSchema(origin, limits.context.schema, domains->input(), fee + enclosing.size());
        REQUIRE(copy);
        api::detail::TapeSourceInput funding{domains->inputBudget(), *copy, fee + enclosing.size()};
        auto work = tapeWork();
        api::detail::TapeFileSource source(path, {}, *origin, limits, profile.family, work, decodedCap, &funding);
        const auto before = domains->input()->used.load();
        auto outcome = source.next(work, std::chrono::steady_clock::now());

        if (!fits) {
            REQUIRE_FALSE(outcome);
            REQUIRE(outcome.error().receivingResource);
            CHECK(outcome.error().receivingResource->cause == api::ReceivingResourceCause::OVERSIZED);
            CHECK(outcome.error().stage == "tape-metadata");

            return std::size_t{};
        }

        REQUIRE(outcome);
        CHECK_FALSE(*outcome);
        const auto retained = domains->input()->used.load() - before;
        REQUIRE(retained > 0);
        REQUIRE(nextTapeData(source));
        CHECK(source.finished());

        return retained;
    };
    const auto exact = check(maximum, true);
    CHECK(check(exact, true) == exact);
    (void)check(exact - 1, false);
}

TEST_CASE("funded tape stops without EOF and charges every retained metadata retry") {
    using D = q::core::detail::RecordByteReservation;
    api::EndpointOptions options;
    options.contract = api::DeliveryContract::STREAM;
    auto profile = api::detail::prepareReceivingProfile(runtimeOptions(), options, {}, 0, true);
    auto origin = std::make_shared<const q::core::LocalSchema>(profile.schema.get());
    auto limits = profile.endpoint.settings().budgets.session;
    limits.snapshotBytes = 0;
    const auto fee = *q::core::detail::qualifiedRecordControlBytes<q::core::detail::RecordByteState>();
    constexpr std::size_t maximum = 16 * 1024 * 1024;
    TemporaryTape tape;
    auto description = tape.writeQuoteDescription();
    auto withSource = [&](const auto &path, auto inspect) {
        auto banks = q::core::detail::SourceByteDomains::create(maximum, fee);
        REQUIRE(banks);
        D enclosing(banks->input(), sizeof(api::detail::TapeFileSource));
        auto copy =
            q::core::detail::copyFundedSchema(origin, limits.context.schema, banks->input(), fee + enclosing.size());
        REQUIRE(copy);
        api::detail::TapeSourceInput inputs{banks->inputBudget(), *copy, fee + enclosing.size()};
        auto work = tapeWork();
        api::detail::TapeFileSource source(path, {}, *origin, limits, profile.family, work, maximum, &inputs);
        inspect(source, banks->input());
    };

    for (bool afterInput : {false, true}) {
        withSource(RAW_QUOTE, [&](auto &source, const auto &) {
            auto work = tapeWork();
            const auto now = std::chrono::steady_clock::now();

            if (afterInput)
                REQUIRE(source.next(work, now));

            source.stop();
            source.stop();
            REQUIRE_FALSE(source.ready(now));
            const auto previous = work;
            auto next = source.next(work, now);
            REQUIRE(next);
            CHECK_FALSE(*next);
            CHECK_FALSE(source.finished());
            CHECK(work.bytes == previous.bytes);
            CHECK(work.operations == previous.operations);
        });
    }

    std::size_t peak = 0;
    withSource(description, [&](auto &source, const auto &input) {
        auto work = tapeWork();
        REQUIRE(source.next(work, std::chrono::steady_clock::now()));
        peak = input->peak.load();
    });
    withSource(description, [&](auto &source, const auto &input) {
        const auto now = std::chrono::steady_clock::now();
        D foreign(input, input->capacity - peak + 1);
        const auto before = source.constructionUnits();
        auto work = tapeWork();
        auto rejected = source.next(work, now);
        REQUIRE_FALSE(rejected);
        REQUIRE(rejected.error().receivingResource);
        CHECK(rejected.error().stage == "tape-metadata");
        CHECK(rejected.error().receivingResource->cause == api::ReceivingResourceCause::OCCUPIED);
        const auto spent = source.constructionUnits() - before;
        REQUIRE(spent > std::filesystem::file_size(description));
        q::protocol::LiveWork empty{};
        auto exhausted = source.next(empty, now);
        REQUIRE_FALSE(exhausted);
        CHECK(exhausted.error().code == api::ErrorCode::WORK_LIMIT);
        CHECK(source.constructionUnits() == before + spent);
        foreign = {};
        work = tapeWork();
        auto accepted = source.next(work, now);
        REQUIRE(accepted);
        CHECK_FALSE(*accepted);
        CHECK(source.constructionUnits() >= before + spent * 2);
        CHECK(work.operations < tapeWork().operations);
        const auto committed = source.constructionUnits();
        REQUIRE(source.next(work, now));
        CHECK(source.finished());
        CHECK(source.constructionUnits() == committed);
    });
}

TEST_CASE("funded tape DATA retains the actual schema provenance after closing all source owners") {
    namespace d = q::core::detail;
    api::EndpointOptions options;
    options.contract = api::DeliveryContract::STREAM;
    std::array<std::optional<q::protocol::LiveEvent>, 2> retained;
    std::weak_ptr<const void> identity;
    const void *key = nullptr;
    std::size_t fee = 0;
    {
        auto profile = api::detail::prepareReceivingProfile(runtimeOptions(), options, {}, 0, true);
        auto limits = profile.endpoint.settings().budgets.session;
        auto distinct =
            q::core::LocalSchema::create(profile.schema.records(), limits.context.schema, profile.schema.profile());
        REQUIRE(distinct);
        auto origin = std::make_shared<const q::core::LocalSchema>(std::move(*distinct));
        key = d::FundedSchemaFactory::identityKey(*origin);
        fee = d::FundedSchemaFactory::identityBytes(*origin);
        identity = d::FundedSchemaFactory::weakIdentity(*origin);
        const auto root = *d::qualifiedRecordControlBytes<d::RecordByteState>();
        d::RecordByteBudget input(16 * 1024 * 1024);
        input.state()->reserve(root);
        d::RecordByteReservation enclosing(input.state(), sizeof(api::detail::TapeFileSource));
        auto copy = d::copyFundedSchema(origin, limits.context.schema, input.state(), root + enclosing.size());
        REQUIRE(copy);
        api::detail::TapeSourceInput inputs{input, *copy, root + enclosing.size()};
        auto work = tapeWork();
        api::detail::TapeFileSource source(RAW_QUOTE, {}, *origin, limits, profile.family, work, 8 * 1024 * 1024,
                                           &inputs);

        for (auto &destination : retained) {
            auto event = nextTapeData(source);
            REQUIRE(event);
            REQUIRE(*event);
            destination.emplace(std::move(**event));
        }
    }

    for (auto &event : retained) {
        CHECK_FALSE(identity.expired());
        source_provenance_test::check(retained, key, fee);
        event.reset();
    }

    CHECK(identity.expired());
}

TEST_CASE("funded binary file and frame share the endpoint root across two real tape sources") {
    api::EndpointOptions options;
    options.contract = api::DeliveryContract::STREAM;
    auto profile = api::detail::prepareReceivingProfile(runtimeOptions(), options, {}, 0, true);
    auto origin = std::make_shared<const q::core::LocalSchema>(profile.schema.get());
    auto limits = profile.endpoint.settings().budgets.session;
    limits.frame = {65536, 65545};
    constexpr std::size_t decodedBytes = 32 * 1024 * 1024;
    const auto fee = *q::core::detail::qualifiedRecordControlBytes<q::core::detail::RecordByteState>();
    auto created = q::core::detail::SourceByteDomains::create(16 * 1024 * 1024, fee);
    REQUIRE(created);
    auto &domains = *created;
    TemporaryTape tape;
    constexpr std::size_t rows = 257;
    const auto file = tape.writeQuoteFrame(rows, false);
    REQUIRE(std::filesystem::file_size(file) > 4096);
    std::optional<q::protocol::LiveEvent> retained;

    for (int generation = 0; generation != 2; ++generation) {
        q::core::detail::RecordByteReservation enclosing(domains.input(), sizeof(api::detail::TapeFileSource));
        auto copy =
            q::core::detail::copyFundedSchema(origin, limits.context.schema, domains.input(), fee + enclosing.size());
        REQUIRE(copy);
        api::detail::TapeSourceInput funding{domains.inputBudget(), *copy, fee + enclosing.size()};
        auto work = tapeWork();
        api::detail::TapeFileSource source(file, {}, *origin, limits, profile.family, work, decodedBytes, &funding);
        auto event = nextTapeData(source);
        REQUIRE_MESSAGE(event.has_value(), (event ? "none" : event.error().stage));
        REQUIRE(*event);
        REQUIRE((*event)->records().size() == rows);
        CHECK(q::protocol::detail::SharedRecordAccess::physicalState(**event) == domains.input());

        if (!retained)
            retained.emplace(std::move(**event));
        else {
            CHECK_FALSE(retained->snapshot().identity().matches((*event)->snapshot().identity()));
            checkTapeRow((*event)->records().front(), retained->records().front());
        }

        source.stop();
    }

    CHECK(domains.input()->used > fee);
    retained.reset();
    CHECK(domains.input()->used == fee);
    {
        const auto malformed = tape.writeQuoteFrame(rows, true);
        q::core::detail::RecordByteReservation enclosing(domains.input(), sizeof(api::detail::TapeFileSource));
        auto copy =
            q::core::detail::copyFundedSchema(origin, limits.context.schema, domains.input(), fee + enclosing.size());
        REQUIRE(copy);
        api::detail::TapeSourceInput funding{domains.inputBudget(), *copy, fee + enclosing.size()};
        auto work = tapeWork();
        api::detail::TapeFileSource source(malformed, {}, *origin, limits, profile.family, work, decodedBytes,
                                           &funding);
        auto failed = nextTapeData(source);
        REQUIRE_FALSE(failed);
        CHECK(failed.error().code == api::ErrorCode::PROTOCOL_FAILURE);
    }
    CHECK(domains.input()->used == fee);
}

TEST_CASE("funded tape retries one whole frame under occupied INPUT and rejects an intrinsic one-byte deficit") {
    api::EndpointOptions options;
    options.contract = api::DeliveryContract::STREAM;
    auto profile = api::detail::prepareReceivingProfile(runtimeOptions(), options, {}, 0, true);
    auto origin = std::make_shared<const q::core::LocalSchema>(profile.schema.get());
    auto limits = profile.endpoint.settings().budgets.session;
    limits.frame = {65536, 65545};
    constexpr std::size_t maximum = 16 * 1024 * 1024;
    const auto fee = *q::core::detail::qualifiedRecordControlBytes<q::core::detail::RecordByteState>();
    TemporaryTape tape;
    const auto path = tape.writeQuoteFrame(129, false);
    auto check = [&](std::size_t limit, bool occupy, bool fits) {
        auto created = q::core::detail::SourceByteDomains::create(limit, fee);
        REQUIRE(created);
        auto &domains = *created;
        {
            q::core::detail::RecordByteReservation enclosing(domains.input(), sizeof(api::detail::TapeFileSource));
            auto copy = q::core::detail::copyFundedSchema(origin, limits.context.schema, domains.input(),
                                                          fee + enclosing.size());
            REQUIRE(copy);
            api::detail::TapeSourceInput funding{domains.inputBudget(), *copy, fee + enclosing.size()};
            auto work = tapeWork();
            api::detail::TapeFileSource source(path, {}, *origin, limits, profile.family, work, maximum, &funding);
            q::core::detail::RecordByteReservation other(domains.input(), occupy ? 1 : 0);
            auto event = nextTapeData(source);

            if (occupy || !fits) {
                REQUIRE_FALSE(event);
                const auto cause = event.error().receivingResource;
                REQUIRE(cause);
                CHECK(cause->domain == api::ReceivingResourceDomain::INPUT);
                CHECK(cause->cause ==
                      (occupy ? api::ReceivingResourceCause::OCCUPIED : api::ReceivingResourceCause::OVERSIZED));

                if (occupy) {
                    other = {};
                    event = nextTapeData(source);
                }
            }

            if (fits) {
                REQUIRE(event);
                REQUIRE(*event);
                CHECK((*event)->records().size() == 129);
                auto end = nextTapeData(source);
                REQUIRE(end);
                CHECK_FALSE(*end);
                CHECK(source.finished());
            }
        }
        CHECK(domains.input()->used == fee);

        return domains.input()->peak.load();
    };
    {
        auto domains = q::core::detail::SourceByteDomains::create(maximum, fee);
        REQUIRE(domains);
        bool done = false;
        std::size_t ordinal = 0;

        for (; ordinal < 2048 && !done; ++ordinal) {
            {
                q::core::detail::RecordByteReservation enclosing(domains->input(), sizeof(api::detail::TapeFileSource));
                auto copy = q::core::detail::copyFundedSchema(origin, limits.context.schema, domains->input(),
                                                              fee + enclosing.size());
                REQUIRE(copy);
                api::detail::TapeSourceInput funding{domains->inputBudget(), *copy, fee + enclosing.size()};
                auto work = tapeWork();
                api::ErrorCode error = api::ErrorCode::NONE;
                try {
                    source_allocation_test::Fault fail(ordinal);
                    api::detail::TapeFileSource source(path, {}, *origin, limits, profile.family, work, maximum,
                                                       &funding);
                    auto result = nextTapeData(source);

                    if (!result)
                        error = result.error().code;
                    else
                        done = result->has_value();
                } catch (const std::bad_alloc &) {
                    error = api::ErrorCode::ALLOCATION_FAILURE;
                } catch (const api::Error &failure) {
                    error = failure.diagnostic().code;
                }

                if (copy->origin) {
                    CHECK(copy->backing.belongsTo(domains->input()));
                    CHECK_FALSE(copy->schema.records().empty());
                } else {
                    CHECK(copy->schema.records().empty());
                }

                if (!done)
                    REQUIRE(error == api::ErrorCode::ALLOCATION_FAILURE);
            }
            REQUIRE(domains->input()->used == fee);
        }

        REQUIRE(done);
        MESSAGE("native tape preparation and first DATA ordinary/aligned allocation ordinals=", ordinal - 1);
    }
    const auto peak = check(maximum, false, true);
    REQUIRE(peak < maximum);
    CHECK(check(peak, false, true) == peak);
    (void)check(peak - 1, false, false);
    (void)check(peak, true, true);
}
