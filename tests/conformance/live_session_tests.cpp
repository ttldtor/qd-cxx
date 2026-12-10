// Copyright (c) 2026 ttldtor.
// SPDX-License-Identifier: BSL-1.0
#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include "../../src/core/source_byte_domains.hpp"
#include "../../src/protocol/shared_record_access.hpp"
#include "../../src/protocol/source_frame_storage.hpp"
#include "../../src/protocol/source_session.hpp"
#include "../../src/protocol/source_writer.hpp"
#include "../../src/protocol/stripe_event_access.hpp"
#include "../../src/protocol/tape_event_bridge.hpp"
#include "qd/encoding/compact.hpp"
#include "qd/encoding/utf_char.hpp"
#include "qd/encoding/utf_string.hpp"
#include "qd/events/quote.hpp"
#include "qd/protocol/live_session.hpp"
#include "source_provenance.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstdlib>
#include <doctest/doctest.h>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iterator>
#include <limits>
#include <new>
#include <sstream>
#include <thread>
#include <type_traits>
#include <utility>

namespace {
namespace p = org::ttldtor::qdcxx::protocol;
namespace c = org::ttldtor::qdcxx::core;
namespace e = org::ttldtor::qdcxx::encoding;
namespace q = org::ttldtor::qdcxx::events;
using Error = p::LiveError;

struct DeleteObservation {
    const void *owner = nullptr;
    const c::detail::RecordByteState *domain = nullptr;
    std::size_t bytes = 0;
    std::size_t outstanding = 0;
};

DeleteObservation deleting;
bool failAllocations = false;         ///< Narrow production-call allocation fault switch.
std::size_t allocationsRemaining = 0; ///< Successful allocation requests before fault injection.
bool trackAllocations = false;        ///< Track only explicit production calls, excluding test-framework storage.
std::size_t trackedBytes = 0;         ///< Outstanding request bytes allocated under tracking.
std::size_t trackedPeak = 0;          ///< Highest simultaneous tracked backing.
std::size_t trackedRequests = 0;      ///< Successful ordinary allocation requests in the current observation.

/** Ordinary allocation request header, excluding allocator bookkeeping from reported request bytes. */
struct alignas(std::max_align_t) AllocationHeader {
    std::size_t bytes; ///< Original requested backing bytes.
    bool tracked;      ///< Whether this request belongs to the active production observation.
};

/** Enable narrowly scoped production allocation failure without affecting assertions. */
struct AllocationFault {
    /** Arm one production operation.
     * @param count Successful requests permitted first.
     */
    explicit AllocationFault(std::size_t count) {
        allocationsRemaining = count;
        failAllocations = true;
    }

    /** Restore ordinary allocation before assertions execute. */
    ~AllocationFault() {
        failAllocations = false;
    }
};

/** Track request backing across operation-returned owners without tracking framework allocations. */
struct AllocationTracking {
    /** Begin one production-only observation, including earlier tracked owners still retained. */
    AllocationTracking() {
        trackedPeak = trackedBytes;
        trackedRequests = 0;
        trackAllocations = true;
    }

    /** Stop adding new tracked requests; existing tracked owners remain observable until destruction. */
    ~AllocationTracking() {
        trackAllocations = false;
    }
};

/** Check unsupported control geometry before source-domain tests dereference qualified sizes.
 * @return True for the qualified positive path; otherwise verify refusal without allocating a counter.
 */
bool sourceDomainsQualified() {
    if (c::detail::qualifiedRecordControlBytes<c::detail::RecordByteState>())
        return true;

    auto refused = [] {
        AllocationTracking tracking;

        return c::detail::SourceByteDomains::create(std::numeric_limits<std::size_t>::max(),
                                                    std::numeric_limits<std::size_t>::max());
    }();
    REQUIRE_FALSE(refused);
    CHECK(refused.error() == c::detail::RecordBlockError::WRONG_CONTEXT);
    CHECK(trackedRequests == 0);

    return false;
}

/** Supply finite independent caller-turn credits.
 * @return Explicit generous test credits, never production defaults.
 */
p::LiveWork turn() {
    return {100000, 10000000, 10000000, 10000000};
}

/** Build a small complete ordinary/indexed schema with independent provenance.
 * @return Validated owned configuration.
 */
c::LocalSchema schema() {
    const c::LocalRecord records[] = {
        {0, u"Alpha", false, {{8}}, {{u"x", 0}}},
        {1, u"Beta", false, {{8}, {8}}, {{u"x", 0}, {u"y", 1}}},
        {2, u"Indexed", true, {{8}, {8}, {8}}, {{u"hi", 0}, {u"lo", 1}, {u"x", 2}}, c::IndexedTimePairInt32{0, 1}}};
    auto result = c::LocalSchema::create(records, {3, 6, 6, 16, 128}, c::LocalProfile::BINARY_FIELDS_V1);
    REQUIRE(result);

    return std::move(*result);
}

/** Explicit sparse outgoing IDs and requested field order.
 * @return Complete owned local-to-wire declarations.
 */
std::vector<p::OutgoingRecord> layouts() {
    return {{41, 0, u"Alpha", {{u"x", 8, 0}}},
            {3, 1, u"Beta", {{u"y", 8, 1}, {u"x", 8, 0}}},
            {7, 2, u"Indexed", {{u"hi", 8, 0}, {u"lo", 8, 1}, {u"x", 8, 2}}}};
}

/** Configure finite backing capacities for a test epoch.
 * @return Explicit per-frame, arena, owner and profile limits.
 */
p::LiveLimits limits() {
    p::LiveLimits result{};
    result.frame = {8192, 8201};
    result.protocol = {128, 64, {8192, 1024}, 16384};
    result.descriptions = {8192, 32, 32, 256, {8192, 1024}, 8192};
    result.context = {{16, 128, 256, 128, 16384}, 32, {512, 1024, 16384}};
    result.data = {8192, 64,   512,   64,    512,   8192, {8192, 128, 128}, {8192, 1024}, 8192, 8192, 8192,
                   8192, 8192, 16384, 16384, 16384, 64};
    result.residentBytes = 4 * 1024 * 1024;
    result.owners = 128;
    result.snapshotBytes = 65536;
    result.scratchBytes = 65536;
    result.eventBytes = 65536;
    result.outputBytes = 8192;
    result.credentials = p::LiveCredentialPolicy::CREDENTIAL_FREE_PLAIN;
    result.fieldTime = p::FieldTimePolicy::DISABLED;
    result.events = p::DataEventPolicy::BINARY_CATALOG_V1;
    result.historySnapshot = true;

    return result;
}

/** Construct the existing exact composer before transferring it into a session.
 * @param source Validated immutable schema.
 * @param declarations Complete outgoing declarations.
 * @return Owned usable composer without outstanding outputs.
 */
p::SubscriptionWriter composer(const c::LocalSchema &source, std::span<const p::OutgoingRecord> declarations) {
    p::SubscriptionWriterWork work{10000, 1000000, 1000000, 1000000};
    auto result = p::SubscriptionWriter::create(source, declarations, {{16, 128, 256, 128, 16384}, 16, 128, 128, 16384},
                                                {8192, 8201, 512, 1024, {8192, 1024}, 65536, 65536, 128}, work);
    REQUIRE(result);

    return std::move(*result);
}

/** Complete test epoch with separately retained local provenance for requests. */
struct Fixture {
    std::array<c::RecordContext, 3> context; ///< Immutable identity retained before successful configuration transfer.
    p::LiveSession session;                  ///< Owning pure live driver.
};

/** Prepare a fresh epoch with all potentially failing factory work observable.
 * @param bounds Explicit finite limits.
 * @return Fresh driver and local provenance, without borrowed configuration.
 */
Fixture fixture(p::LiveLimits bounds = limits()) {
    auto local = schema();
    auto writer = composer(local, layouts());
    std::array<c::RecordContext, 3> contexts{local.recordContext(0), local.recordContext(1), local.recordContext(2)};
    auto work = turn();
    auto result = p::LiveSession::create(std::move(local), std::move(writer), bounds, work);
    REQUIRE(result);

    return {std::move(contexts), std::move(*result)};
}

/** Append one shared canonical compact-long primitive.
 * @param bytes Test-owned buffer.
 * @param value Signed raw value.
 */
void number(std::vector<std::byte> &bytes, std::int64_t value) {
    std::array<std::byte, 9> buffer{};
    const auto result = e::writeCompactLong(value, buffer);
    bytes.insert(bytes.end(), buffer.begin(), buffer.begin() + static_cast<std::ptrdiff_t>(result.written));
}

/** Append an exact UTFString using the existing canonical codec.
 * @param bytes Test-owned buffer.
 * @param value Borrowed exact nullable text.
 */
void text(std::vector<std::byte> &bytes, std::optional<std::u16string_view> value) {
    std::array<std::byte, 8192> buffer{};
    const auto result = e::writeUtfString(value, buffer, {8192, 1024});
    REQUIRE(result.status == e::Status::OK);
    bytes.insert(bytes.end(), buffer.begin(), buffer.begin() + static_cast<std::ptrdiff_t>(result.written));
}

/** Wrap an exact test payload in canonical length/type framing.
 * @param type Exact message identity.
 * @param payload Borrowed complete payload.
 * @return Owned whole envelope.
 */
std::vector<std::byte> frame(std::int32_t type, std::span<const std::byte> payload) {
    std::vector<std::byte> body;
    number(body, type);
    body.insert(body.end(), payload.begin(), payload.end());
    std::vector<std::byte> result;
    number(result, static_cast<std::int64_t>(body.size()));
    result.insert(result.end(), body.begin(), body.end());

    return result;
}

/** Compose independent source-backed descriptor grammar for peer-input tests.
 * @param properties Exact top-level delta properties.
 * @param send Exact peer send declarations.
 * @param receive Exact peer receive declarations.
 * @return Whole type1 envelope, including raw DXP3 magic.
 */
std::vector<std::byte> protocol(std::span<const p::LivePropertyView> properties = {},
                                std::span<const p::LiveMessageView> send = {},
                                std::span<const p::LiveMessageView> receive = {}) {
    std::vector<std::byte> payload{std::byte{'D'}, std::byte{'X'}, std::byte{'P'}, std::byte{'3'}};
    const auto pairs = [&](std::span<const p::LivePropertyView> entries) {
        number(payload, static_cast<std::int64_t>(entries.size()));

        for (const auto &entry : entries) {
            text(payload, entry.key);
            text(payload, entry.value);
        }
    };
    const auto messages = [&](std::span<const p::LiveMessageView> entries) {
        number(payload, static_cast<std::int64_t>(entries.size()));

        for (const auto &entry : entries) {
            number(payload, entry.id);
            text(payload, entry.name);
            pairs(entry.properties);
        }
    };
    pairs(properties);
    messages(send);
    messages(receive);

    return frame(1, payload);
}

/** Supply a complete ordinary peer readiness/data descriptor.
 * @return Whole modern type1 envelope, including optional informational PART advertisement.
 */
std::vector<std::byte> ready() {
    const p::LivePropertyView properties[]{{u"type", u"qtp"}, {u"opt", u"hs,unknown"}};
    const p::LiveMessageView send[]{
        {10, u"TICKER_DATA", {}}, {15, u"STREAM_DATA", {}}, {20, u"HISTORY_DATA", {}}, {4, u"PART", {}}};
    const p::LiveMessageView receive[]{{11, u"TICKER_ADD_SUBSCRIPTION", {}},  {12, u"TICKER_REMOVE_SUBSCRIPTION", {}},
                                       {16, u"STREAM_ADD_SUBSCRIPTION", {}},  {17, u"STREAM_REMOVE_SUBSCRIPTION", {}},
                                       {21, u"HISTORY_ADD_SUBSCRIPTION", {}}, {22, u"HISTORY_REMOVE_SUBSCRIPTION", {}}};

    return protocol(properties, send, receive);
}

/** Compose one exact source description without inferring a local record ID.
 * @param id Peer sender ID.
 * @param name Exact peer record name.
 * @param fields Exact ordered name/full-type pairs.
 * @return Whole type2 envelope.
 */
std::vector<std::byte> description(std::int32_t id, std::u16string_view name,
                                   std::span<const std::pair<std::u16string_view, std::int32_t>> fields) {
    std::vector<std::byte> payload;
    number(payload, id);
    text(payload, name);
    number(payload, static_cast<std::int64_t>(fields.size()));

    for (const auto &[key, type] : fields) {
        text(payload, key);
        number(payload, type);
    }

    return frame(2, payload);
}

/** Append an FD exact-symbol tuple followed by its sender ID and raw compact fields.
 * @param payload Test-owned complete data payload.
 * @param id Directional peer sender ID.
 * @param symbol Exact non-null UTF-16 units.
 * @param values Complete raw compact-long field sequence.
 */
void record(std::vector<std::byte> &payload, std::int32_t id, std::u16string_view symbol,
            std::span<const std::int64_t> values) {
    payload.push_back(std::byte{0xfd});
    number(payload, static_cast<std::int64_t>(symbol.size()));

    for (const auto unit : symbol) {
        std::array<std::byte, 4> encoded{};
        const auto count = e::writeUtfChar(unit, encoded).written;
        payload.insert(payload.end(), encoded.begin(), encoded.begin() + static_cast<std::ptrdiff_t>(count));
    }

    number(payload, id);

    for (const auto value : values) {
        number(payload, value);
    }
}

/** Feed a complete expected-success test envelope.
 * @param session Pure driver.
 * @param bytes Whole input frame.
 * @return Independent immutable admitted event.
 */
p::LiveEvent admit(p::LiveSession &session, std::span<const std::byte> bytes) {
    auto work = turn();
    auto result = session.feed(bytes, work);
    INFO("error=", static_cast<int>(session.diagnostic().error), " stage=", session.diagnostic().stage,
         " detail=", session.diagnostic().detail, " examined=", session.diagnostic().consumed);
    REQUIRE(result.status == p::LiveStatus::EVENT);
    REQUIRE(result.accepted == bytes.size());
    REQUIRE(result.event);

    return std::move(*result.event);
}

/** Read reviewed immutable Java-produced fixture bytes without normalization.
 * @param relative Source-root-relative fixture path.
 * @return Exact owned binary bytes.
 */
std::vector<std::byte> read(std::string_view relative) {
    std::ifstream input(std::filesystem::path(ORG_TTLDTOR_QDCXX_LIVE_SOURCE_ROOT) / relative, std::ios::binary);
    REQUIRE(input.good());
    const std::vector<char> chars((std::istreambuf_iterator<char>(input)), {});
    const auto bytes = std::as_bytes(std::span(chars));

    return {bytes.begin(), bytes.end()};
}

/** Find an effective property in a borrowed exact list.
 * @param entries Exact property list.
 * @param key Non-null lookup key.
 * @return Nullable value of the first matching key, or disengaged when absent/null.
 */
std::optional<std::u16string_view> property(std::span<const p::LivePropertyView> entries, std::u16string_view key) {
    for (const auto &entry : entries) {
        if (entry.key && *entry.key == key) {
            return entry.value;
        }
    }

    return {};
}
} // namespace

/** Allocate ordinary backing with production-only fault and requested-byte observation.
 * @param count Exact ordinary allocation request, excluding this test's bookkeeping header.
 * @return Suitably aligned backing; an armed fault or allocation failure throws bad_alloc.
 */
void *operator new(std::size_t count) {
    if (failAllocations) {
        if (allocationsRemaining == 0) {
            throw std::bad_alloc{};
        }

        --allocationsRemaining;
    }

    if (count > std::numeric_limits<std::size_t>::max() - sizeof(AllocationHeader)) {
        throw std::bad_alloc{};
    }

    auto *header = static_cast<AllocationHeader *>(std::malloc(sizeof(AllocationHeader) + count));

    if (!header) {
        throw std::bad_alloc{};
    }

    header->bytes = count;
    header->tracked = trackAllocations;

    if (header->tracked) {
        ++trackedRequests;
        trackedBytes += count;
        trackedPeak = std::max(trackedPeak, trackedBytes);
    }

    return header + 1;
}

/** Release tracked or untracked ordinary backing through its test-only header.
 * @param pointer Prior allocation or null.
 */
void operator delete(void *pointer) noexcept {
    if (!pointer) {
        return;
    }

    auto *header = static_cast<AllocationHeader *>(pointer) - 1;

    if (deleting.owner == pointer) {
        deleting.bytes = header->bytes;
        deleting.outstanding = deleting.domain->used.load();
        deleting.owner = nullptr;
    }

    if (header->tracked) {
        trackedBytes -= header->bytes;
    }

    std::free(header);
}

/** Route sized deallocation through the same request observation.
 * @param pointer Prior allocation or null.
 * @param count Compiler-supplied request size, redundant with the preserved header.
 */
void operator delete(void *pointer, std::size_t count) noexcept {
    static_cast<void>(count);
    ::operator delete(pointer);
}

/** Observe byte-array backing through the same ordinary allocation path.
 * @param count Exact array allocation request.
 * @return Suitably aligned backing or a thrown bad_alloc.
 */
void *operator new[](std::size_t count) {
    return ::operator new(count);
}

/** Release observed array backing.
 * @param pointer Prior array allocation or null.
 */
void operator delete[](void *pointer) noexcept {
    ::operator delete(pointer);
}

/** Release observed sized-array backing.
 * @param pointer Prior array allocation or null.
 * @param count Compiler-supplied size, redundant with the header.
 */
void operator delete[](void *pointer, std::size_t count) noexcept {
    static_cast<void>(count);
    ::operator delete(pointer);
}

TEST_CASE("fresh epochs transfer only at successful creation and keep opaque generation identity") {
    auto local = schema();
    auto writer = composer(local, layouts());
    auto foreign = schema();
    auto work = turn();
    auto rejected = p::LiveSession::create(std::move(foreign), std::move(writer), limits(), work);
    REQUIRE_FALSE(rejected);
    CHECK(rejected.error() == Error::INVALID_CONFIGURATION);
    CHECK(writer.matchesSchema(local));
    CHECK(foreign.records().size() == 3);
    p::SubscriptionWriterWork writerWork{10000, 1000000, 1000000, 1000000};
    const std::int32_t ids[]{41};
    auto pending = writer.describe(ids, writerWork);
    REQUIRE(pending);
    auto outstanding = p::LiveSession::create(std::move(local), std::move(writer), limits(), work);
    REQUIRE_FALSE(outstanding);
    CHECK(outstanding.error() == Error::INVALID_CONFIGURATION);
    CHECK(writer.matchesSchema(local));
    auto first = fixture();
    auto second = fixture();
    CHECK(first.session.peer().identity().generation() == 0);
    CHECK_FALSE(first.session.peer().identity().matches(second.session.peer().identity()));
    CHECK_FALSE(p::LiveIdentity{}.matches(p::LiveIdentity{}));
    CHECK_FALSE(first.session.peer().identity().sameEpoch(second.session.peer().identity()));
    CHECK_FALSE(p::LiveIdentity{}.sameEpoch(p::LiveIdentity{}));
    auto old = first.session.peer();
    auto event = admit(first.session, ready());
    CHECK(event.kind() == p::LiveEventKind::PROTOCOL);
    CHECK(event.records().empty());
    CHECK(event.messageType() == 1);
    CHECK(event.snapshot().identity().generation() == 1);
    CHECK_FALSE(old.identity().matches(event.snapshot().identity()));
    CHECK(old.identity().sameEpoch(event.snapshot().identity()));
    CHECK(first.session.peer().identity().sameEpoch(event.snapshot().identity()));
    CHECK(first.session.historySnapshotEnabled());
}

TEST_CASE("captured protocol full delta unchanged and fresh reset preserve exact effective properties") {
    auto f = fixture();
    const auto full = read("tests/fixtures/subscriptions/expected/session/wire/s01-full.bin");
    const auto delta = read("tests/fixtures/subscriptions/expected/session/wire/s01-delta.bin");
    const auto unchanged = read("tests/fixtures/subscriptions/expected/session/wire/s01-unchanged.bin");
    auto before = admit(f.session, full);
    auto after = admit(f.session, delta);
    CHECK(property(before.snapshot().protocol().properties, u"changed") == u"old");
    CHECK(property(after.snapshot().protocol().properties, u"changed") == u"new");
    CHECK(property(after.snapshot().protocol().properties, u"retained") == u"first");
    CHECK(property(after.snapshot().protocol().properties, u"reset") == u"");
    CHECK(after.snapshot().protocol().send.size() == 2);
    CHECK(after.snapshot().protocol().receive.size() == 1);
    auto retained = admit(f.session, unchanged);
    CHECK(property(retained.snapshot().protocol().properties, u"retained") == u"first");
    auto fresh = fixture();
    auto reset = admit(fresh.session, delta);
    CHECK_FALSE(property(reset.snapshot().protocol().properties, u"retained"));
    CHECK(reset.snapshot().protocol().receive.empty());
    CHECK_FALSE(reset.snapshot().identity().matches(after.snapshot().identity()));
}

TEST_CASE("whole-frame data admission preserves earlier completed frames and drops a failed current prefix") {
    auto f = fixture();
    (void)admit(f.session, ready());
    const std::pair<std::u16string_view, std::int32_t> fields[]{{u"x", 8}};
    (void)admit(f.session, description(90, u"Alpha", fields));
    std::vector<std::byte> body;
    const std::int64_t first[]{17};
    record(body, 90, u"PREFIX", first);
    const auto beforeEvent = f.session.residentBytes();
    auto earlier = admit(f.session, frame(15, body));
    CHECK(earlier.residentBytes() == f.session.residentBytes() - beforeEvent);
    CHECK(earlier.releaseBytes() == f.session.residentBytes());
    CHECK(earlier.releaseBytes() >= earlier.residentBytes());
    REQUIRE(earlier.records().size() == 1);
    CHECK(earlier.records()[0].typedValues[0].raw == 17);
    record(body, 90, u"LATE", {});
    auto work = turn();
    auto failed = f.session.feed(frame(15, body), work);
    CHECK(failed.status == p::LiveStatus::FAILED);
    CHECK_FALSE(failed.event);
    CHECK(f.session.diagnostic().error == Error::MALFORMED);
    CHECK(f.session.inputStatistics().messages.value == 4);
    CHECK(f.session.inputStatistics().dataRecords.value == 1);
    CHECK(earlier.records()[0].symbol == u"PREFIX");
    CHECK(earlier.records()[0].typedValues[0].raw == 17);
    const auto eventBytes = earlier.residentBytes();
    auto moved = std::move(earlier);
    CHECK(earlier.residentBytes() == 0);
    CHECK(earlier.releaseBytes() == 0);
    CHECK(moved.residentBytes() == eventBytes);
    CHECK(moved.releaseBytes() == f.session.residentBytes());
    CHECK(moved.records()[0].symbol == u"PREFIX");
}

TEST_CASE("framing statistics distinguish unknown payload rejection from malformed incomplete framing") {
    auto rejected = fixture();
    auto work = turn();
    const auto unknown = rejected.session.feed(frame(999, {}), work);
    CHECK(unknown.status == p::LiveStatus::FAILED);
    CHECK(rejected.session.inputStatistics().messages.value == 1);
    CHECK(rejected.session.inputStatistics().dataRecords.value == 0);

    auto truncated = fixture();
    auto bytes = frame(15, std::array{std::byte{0}});
    bytes.pop_back();
    work = turn();
    CHECK(truncated.session.feed(bytes, work).status == p::LiveStatus::NEED_INPUT);
    CHECK(truncated.session.finish() == p::LiveStatus::FAILED);
    CHECK(truncated.session.inputStatistics().messages.value == 0);

    c::StatisticCounter finite{std::numeric_limits<std::uint64_t>::max() - 1};
    finite.add(1);
    CHECK(finite.value == std::numeric_limits<std::uint64_t>::max());
    finite.add(1);
    CHECK(finite.availability == c::StatisticAvailability::SATURATED);
    finite.add(99);
    CHECK(finite.value == std::numeric_limits<std::uint64_t>::max());
    c::StatisticCounter retired;
    retired.merge(finite);
    CHECK(retired.availability == c::StatisticAvailability::SATURATED);
}

TEST_CASE("all captured heartbeat masks round trip canonical compact widths and remain controls") {
    auto f = fixture();

    for (unsigned mask = 0; mask < 16; ++mask) {
        std::ostringstream name;
        name << "tests/fixtures/subscriptions/expected/session/wire/s02-heartbeat-mask-" << std::setw(2)
             << std::setfill('0') << mask << ".bin";
        const auto captured = read(name.str());
        auto event = admit(f.session, captured);
        REQUIRE(event.heartbeat());
        const auto beat = *event.heartbeat();
        CHECK(beat.timeMillis.has_value() == ((mask & 1U) != 0));
        CHECK(beat.timeMark.has_value() == ((mask & 2U) != 0));
        CHECK(beat.deltaMark.has_value() == ((mask & 4U) != 0));
        CHECK(beat.lagMark.has_value() == ((mask & 8U) != 0));
        CHECK(event.kind() == p::LiveEventKind::HEARTBEAT);
        CHECK(event.records().empty());
        auto work = turn();
        auto output = f.session.composeHeartbeat(beat, work);
        REQUIRE(output);
        CHECK(std::ranges::equal(output->bytes(), captured));
    }

    auto empty = admit(f.session, std::array{std::byte{0}});
    CHECK(empty.kind() == p::LiveEventKind::EMPTY_HEARTBEAT);
    CHECK_FALSE(empty.messageType());
    CHECK_FALSE(empty.heartbeat());
    auto noPayload = admit(f.session, std::array{std::byte{1}, std::byte{0}});
    REQUIRE(noPayload.heartbeat());
    CHECK_FALSE(noPayload.heartbeat()->hasPayload);
    auto work = turn();
    auto output = f.session.composeHeartbeat({false, {}, {}, {}, {}}, work);
    REQUIRE(output);
    CHECK(std::ranges::equal(output->bytes(), std::array{std::byte{1}, std::byte{0}}));
    const p::LiveHeartbeat extrema{true, std::numeric_limits<std::int64_t>::min(),
                                   std::numeric_limits<std::int32_t>::min(), -1,
                                   std::numeric_limits<std::int32_t>::max()};
    auto wide = f.session.composeHeartbeat(extrema, work);
    REQUIRE(wide);
    auto decoded = admit(f.session, wide->bytes());
    CHECK(decoded.heartbeat()->timeMillis == extrema.timeMillis);
    CHECK(decoded.heartbeat()->timeMark == extrema.timeMark);
    CHECK(decoded.heartbeat()->deltaMark == extrema.deltaMark);
    CHECK(decoded.heartbeat()->lagMark == extrema.lagMark);
}

TEST_CASE("fragmentation at every byte boundary preserves controls records and exact UTF16") {
    const std::pair<std::u16string_view, std::int32_t> fields[]{{u"x", 8}};
    std::vector<std::byte> data;
    const char16_t symbol[]{u'A', 0, static_cast<char16_t>(0xd800)};
    const std::int64_t value[]{-91};
    record(data, 70, std::u16string_view(symbol, 3), value);
    std::vector<std::byte> trace = ready();

    for (const auto &bytes :
         {description(70, u"Alpha", fields), frame(15, data), std::vector{std::byte{2}, std::byte{0}, std::byte{0}}}) {
        trace.insert(trace.end(), bytes.begin(), bytes.end());
    }

    for (std::size_t split = 0; split <= trace.size(); ++split) {
        auto f = fixture();
        std::size_t offset = 0;
        std::vector<p::LiveEvent> events;

        while (offset < trace.size()) {
            auto work = turn();
            const auto count = offset < split ? split - offset : trace.size() - offset;
            auto result = f.session.feed(std::span(trace).subspan(offset, count), work);
            REQUIRE(result.status != p::LiveStatus::FAILED);
            REQUIRE(result.accepted != 0);
            offset += result.accepted;

            if (result.event) {
                events.push_back(std::move(*result.event));
            }
        }

        REQUIRE(events.size() == 4);
        CHECK(events[0].kind() == p::LiveEventKind::PROTOCOL);
        CHECK(events[1].kind() == p::LiveEventKind::DESCRIPTIONS);
        REQUIRE(events[2].records().size() == 1);
        CHECK(events[2].records()[0].symbol == std::u16string_view(symbol, 3));
        CHECK(events[2].records()[0].typedValues[0].raw == -91);
        CHECK(events[3].records().empty());
        CHECK(f.session.finish() == p::LiveStatus::CLOSED);
    }
}

TEST_CASE("captured receive-add readiness and explicit protocol authentication separately gate outputs") {
    for (unsigned mask = 0; mask < 4; ++mask) {
        auto f = fixture();
        const c::SubscriptionRequest request{{f.context[0], u"IBM"}, {}};
        auto work = turn();
        auto early = f.session.subscribe(p::SubscriptionMessage::TICKER_ADD, std::span(&request, 1), work);
        REQUIRE_FALSE(early);
        CHECK(early.error() == Error::NOT_READY);
        const auto file = "tests/fixtures/subscriptions/expected/session/wire/s11-subscription-readiness-" +
                          std::to_string(mask) + "-peer.bin";
        (void)admit(f.session, read(file));
        auto add = f.session.subscribe(p::SubscriptionMessage::TICKER_ADD, std::span(&request, 1), work);
        auto remove = f.session.subscribe(p::SubscriptionMessage::TICKER_REMOVE, std::span(&request, 1), work);
        CHECK(add.has_value() == ((mask & 1U) != 0));
        CHECK(remove.has_value() == (mask == 3));
    }

    auto bounds = limits();
    bounds.credentials = p::LiveCredentialPolicy::VERIFIED_TLS_BASIC;
    auto f = fixture(bounds);
    (void)admit(f.session, ready());
    const c::SubscriptionRequest request{{f.context[0], u"IBM"}, {}};
    const p::LivePropertyView challenge[]{{u"authentication", u"LOGIN synthetic-realm"}};
    (void)admit(f.session, protocol(challenge));
    CHECK(f.session.authentication() == p::LiveAuthentication::REQUIRED);
    auto work = turn();
    auto blocked = f.session.subscribe(p::SubscriptionMessage::TICKER_ADD, std::span(&request, 1), work);
    REQUIRE_FALSE(blocked);
    CHECK(blocked.error() == Error::AUTHENTICATION_REQUIRED);
    auto authorized = f.session.authorize(u"Basic c3ludGhldGljOnRva2Vu", work);
    REQUIRE(authorized);
    CHECK(f.session.authentication() == p::LiveAuthentication::AUTHORIZATION_EMITTED);
    CHECK_FALSE(f.session.subscribe(p::SubscriptionMessage::TICKER_ADD, std::span(&request, 1), work));
    const p::LivePropertyView complete[]{{u"authentication", u""}};
    (void)admit(f.session, protocol(complete));
    CHECK(f.session.authentication() == p::LiveAuthentication::ACKNOWLEDGED);
    CHECK(f.session.subscribe(p::SubscriptionMessage::TICKER_ADD, std::span(&request, 1), work));
    auto renewed = f.session.authorize(u"Basic c3ludGhldGljOnRva2Vu", work);
    REQUIRE(renewed);
    const std::pair<std::u16string_view, std::int32_t> field[]{{u"x", 8}};
    (void)admit(f.session, description(9, u"Alpha", field));
    CHECK(f.session.authentication() == p::LiveAuthentication::AUTHORIZATION_EMITTED);
    CHECK_FALSE(f.session.subscribe(p::SubscriptionMessage::TICKER_ADD, std::span(&request, 1), work));
    (void)admit(f.session, protocol(complete));
    CHECK(f.session.authentication() == p::LiveAuthentication::ACKNOWLEDGED);
    auto plain = fixture();
    auto forbidden = plain.session.authorize(u"Basic c3ludGhldGljOnRva2Vu", work);
    REQUIRE_FALSE(forbidden);
    CHECK(forbidden.error() == Error::CREDENTIALS_FORBIDDEN);
}

TEST_CASE("live DATA output follows the peer receive direction and outgoing layout") {
    auto f = fixture();
    auto work = turn();
    constexpr auto TICKER = p::LiveDataMessage::TICKER_DATA;
    constexpr auto STREAM = p::LiveDataMessage::STREAM_DATA;
    const p::LiveMessageView ticker[]{{10, u"TICKER_DATA", {}}};
    const p::LiveMessageView stream[]{{15, u"STREAM_DATA", {}}};
    const c::FieldValueView values[]{{c::SerialFieldType::COMPACT_INT, 17, {}, {}},
                                     {c::SerialFieldType::COMPACT_INT, 29, {}, {}}};
    const p::LiveDataRecordView record{3, u"A", values};
    const auto records = std::span(&record, 1);
    (void)admit(f.session, protocol({}, ticker, stream));
    auto blocked = f.session.publishData(TICKER, records, work);
    REQUIRE_FALSE(blocked);
    CHECK(blocked.error() == Error::NOT_READY);

    const p::LivePropertyView challenge[]{{u"authentication", u"LOGIN synthetic-realm"}};
    (void)admit(f.session, protocol(challenge));
    blocked = f.session.publishData(STREAM, records, work);
    REQUIRE_FALSE(blocked);
    CHECK(blocked.error() == Error::AUTHENTICATION_REQUIRED);

    const p::LivePropertyView accepted[]{{u"authentication", u""}, {u"opt", u"hs"}};
    (void)admit(f.session, protocol(accepted));
    const auto localProtocol = f.session.composeProtocol({{}, stream, {}}, work);
    REQUIRE(localProtocol);
    const auto before = f.session.residentBytes();
    auto output = f.session.publishData(STREAM, records, work);
    REQUIRE(output);
    CHECK(output->subscriptionRecords() == 0);
    CHECK(f.session.residentBytes() > before);
    auto outputFrame = p::FrameReader({8192, 8201}).feed(output->bytes());
    REQUIRE(outputFrame.frame);
    CHECK(outputFrame.frame->type == 15);
    const std::byte expected[]{std::byte{0}, std::byte{1}, std::byte{3}, std::byte{29}, std::byte{17}};
    CHECK(std::ranges::equal(outputFrame.frame->payload, expected));
    const auto retained = f.session.residentBytes();
    REQUIRE(output->consume(output->bytes().size()));
    CHECK(output->pendingBytes().empty());
    CHECK(f.session.residentBytes() == retained);
    output = std::unexpected(Error::NONE);
    CHECK(f.session.residentBytes() == before);
}

TEST_CASE("server session admits complete subscription batches using the peer description direction") {
    using enum p::LiveStatus;
    auto local = schema();
    const auto context = local.recordContext(0);
    auto writer = composer(local, layouts());
    auto work = turn();
    auto server = p::LiveSession::createServer(std::move(local), std::move(writer), limits(),
                                               {8192, 16, 32, 64, 1024, 4096}, work);
    REQUIRE(server);
    const p::LiveMessageView commands[]{{11, u"TICKER_ADD_SUBSCRIPTION", {}}, {12, u"TICKER_REMOVE_SUBSCRIPTION", {}}};
    CHECK(server->composeProtocol({{}, {}, commands}, work));
    CHECK_FALSE(server->composeProtocol({{}, commands, {}}, work));
    auto client = fixture();
    CHECK_FALSE(client.session.composeProtocol({{}, {}, commands}, work));
    (void)admit(*server, protocol({}, commands, commands));
    const auto outgoing = server->subscribe(p::SubscriptionMessage::TICKER_ADD, {}, work);
    REQUIRE_FALSE(outgoing);
    CHECK(outgoing.error() == Error::UNSUPPORTED);
    const std::pair<std::u16string_view, std::int32_t> differentRepresentation[]{{u"x", 56}};
    (void)admit(*server, description(90, u"Alpha", differentRepresentation));
    (void)admit(*server, description(93, u"Unknown", {}));

    std::vector<std::byte> payload;
    record(payload, 90, u"IBM", {});
    record(payload, 93, u"UNKNOWN", {});
    const auto bytes = frame(11, payload);
    const auto prefix = server->feedServer(std::span(bytes).first(bytes.size() - 1), work);
    CHECK(prefix.status == NEED_INPUT);
    REQUIRE_FALSE(prefix.subscription);
    const auto suffix = server->feedServer(std::span(bytes).last(1), work);
    CHECK(suffix.status == EVENT);
    CHECK_FALSE(suffix.event);
    REQUIRE(suffix.subscription);
    REQUIRE(suffix.subscription->entries.size() == 1);
    const auto &entry = suffix.subscription->entries.front();
    CHECK(entry.senderId == 90);
    CHECK(entry.context.matches(context));
    CHECK(entry.symbol == u"IBM");

    record(payload, 94, u"UNDECLARED", {});
    const auto rejected = server->feedServer(frame(12, payload), work);
    CHECK(rejected.status == FAILED);
    CHECK_FALSE(rejected.subscription);
    CHECK(server->diagnostic().detail == static_cast<std::size_t>(p::IncomingSubscriptionError::UNKNOWN_RECORD));
}

TEST_CASE("one live session negotiates and carries all three subscription families") {
    auto f = fixture();
    const p::LiveMessageView onlyTicker[]{{11, u"TICKER_ADD_SUBSCRIPTION", {}}};
    const auto epoch = admit(f.session, protocol({}, {}, onlyTicker)).snapshot().identity();
    const c::SubscriptionRequest request{{f.context[0], u"IBM"}, {}};
    auto earlyWork = turn();
    CHECK(f.session.subscribe(p::SubscriptionMessage::TICKER_ADD, std::span(&request, 1), earlyWork));
    const auto earlyStream = f.session.subscribe(p::SubscriptionMessage::STREAM_ADD, std::span(&request, 1), earlyWork);
    REQUIRE_FALSE(earlyStream);
    CHECK(earlyStream.error() == Error::NOT_READY);
    (void)admit(f.session, ready());

    const std::pair<std::u16string_view, std::int32_t> fields[]{{u"x", 8}};
    (void)admit(f.session, description(90, u"Alpha", fields));
    std::vector<std::byte> payload;
    const std::int64_t values[]{17};
    record(payload, 90, u"IBM", values);
    auto work = turn();

    struct Family {
        p::SubscriptionMessage add;
        p::SubscriptionMessage remove;
        std::int32_t dataId;
        std::int32_t addId;
        std::int32_t removeId;
        bool hasTime;
    };

    const Family families[]{
        {p::SubscriptionMessage::TICKER_ADD, p::SubscriptionMessage::TICKER_REMOVE, 10, 11, 12, false},
        {p::SubscriptionMessage::STREAM_ADD, p::SubscriptionMessage::STREAM_REMOVE, 15, 16, 17, false},
        {p::SubscriptionMessage::HISTORY_ADD, p::SubscriptionMessage::HISTORY_REMOVE, 20, 21, 22, true},
    };

    for (const auto &family : families) {
        const auto &context = f.context[family.hasTime ? 2 : 0];
        const c::SubscriptionRequest add{{context, u"IBM"},
                                         family.hasTime ? std::optional<std::int64_t>{42} : std::nullopt};
        const c::SubscriptionRequest remove{{context, u"IBM"}, {}};

        auto added = f.session.subscribe(family.add, std::span(&add, 1), work);
        REQUIRE(added);
        p::FrameReader addReader(limits().frame);
        const auto addedFrame = addReader.feed(added->bytes());
        REQUIRE(addedFrame.frame);
        CHECK(addedFrame.frame->type == family.addId);
        CHECK(added->subscriptionRecords() == 1);

        const auto event = admit(f.session, frame(family.dataId, payload));
        CHECK(event.kind() == p::LiveEventKind::DATA);
        CHECK(event.messageType() == family.dataId);
        CHECK(event.snapshot().identity().sameEpoch(epoch));
        REQUIRE(event.records().size() == 1);
        CHECK(event.records()[0].typedValues[0].raw == 17);

        auto removed = f.session.subscribe(family.remove, std::span(&remove, 1), work);
        REQUIRE(removed);
        p::FrameReader removeReader(limits().frame);
        const auto removedFrame = removeReader.feed(removed->bytes());
        REQUIRE(removedFrame.frame);
        CHECK(removedFrame.frame->type == family.removeId);
        CHECK(removed->subscriptionRecords() == 1);
    }
}

TEST_CASE("immutable replaced sender generations and returned records outlive the session") {
    std::optional<p::LiveEvent> retained;
    p::LiveSnapshot old;
    p::LiveIdentity identity;
    {
        auto f = fixture();
        (void)admit(f.session, ready());
        const std::pair<std::u16string_view, std::int32_t> x[]{{u"x", 8}};
        const std::pair<std::u16string_view, std::int32_t> y[]{{u"y", 8}, {u"x", 8}};
        (void)admit(f.session, description(4, u"Alpha", x));
        old = f.session.peer();
        identity = old.identity();
        std::vector<std::byte> data;
        const std::int64_t value[]{5};
        record(data, 4, u"", value);
        retained.emplace(admit(f.session, frame(15, data)));
        (void)admit(f.session, description(4, u"Beta", y));
        CHECK_FALSE(identity.matches(f.session.peer().identity()));
        REQUIRE(old.descriptions().size() == 1);
        CHECK(old.descriptions()[0].name == u"Alpha");
        CHECK(f.session.peer().descriptions()[0].name == u"Beta");
        std::vector<std::byte> current;
        const std::int64_t values[]{17, 23};
        record(current, 4, u"NEW", values);
        auto event = admit(f.session, frame(15, current));
        REQUIRE(event.records().size() == 1);
        CHECK(event.records()[0].localId == 1);
        CHECK(event.records()[0].typedValues[0].raw == 23);
        CHECK(event.records()[0].typedValues[1].raw == 17);
    }
    REQUIRE(retained);
    CHECK(retained->records()[0].symbol.empty());
    CHECK(retained->records()[0].typedValues[0].raw == 5);
    CHECK(old.descriptions()[0].name == u"Alpha");
    CHECK(identity.matches(old.identity()));
}

TEST_CASE("late malformed descriptions unsupported full types and actual wrappers never publish partial state") {
    const std::pair<std::u16string_view, std::int32_t> field[]{{u"x", 8}};

    for (unsigned mode = 0; mode < 3; ++mode) {
        auto f = fixture();
        (void)admit(f.session, ready());
        (void)admit(f.session, description(1, u"Alpha", field));
        auto old = f.session.peer();
        std::vector<std::byte> bad;

        if (mode == 0) {
            const auto valid = description(2, u"Beta", field);
            p::FrameReader reader(limits().frame);
            auto decoded = reader.feed(valid);
            REQUIRE(decoded.frame);
            auto payload = decoded.frame->payload;
            number(payload, 3);
            text(payload, u"Late");
            number(payload, 1);
            bad = frame(2, payload);
        } else if (mode == 1) {
            const std::pair<std::u16string_view, std::int32_t> unsupported[]{{u"x", 7}};
            bad = description(1, u"Alpha", unsupported);
        } else {
            bad = frame(4, {});
        }

        auto work = turn();
        auto result = f.session.feed(bad, work);
        CHECK(result.status == p::LiveStatus::FAILED);
        CHECK_FALSE(result.event);
        CHECK(f.session.peer().identity().matches(old.identity()));
        CHECK(f.session.peer().descriptions()[0].name == u"Alpha");
        CHECK(f.session.diagnostic().error == (mode == 0 ? Error::MALFORMED : Error::UNSUPPORTED));
    }
}

TEST_CASE("unknown described records skip exact fields without losing following known records") {
    auto f = fixture();
    (void)admit(f.session, ready());
    const std::pair<std::u16string_view, std::int32_t> field[]{{u"x", 8}};
    (void)admit(f.session, description(99, u"Unknown", field));
    (void)admit(f.session, description(7, u"Alpha", field));
    std::vector<std::byte> body;
    const std::int64_t value[]{11};
    record(body, 99, u"SKIP", value);
    record(body, 7, u"KEEP", value);
    auto event = admit(f.session, frame(15, body));
    REQUIRE(event.records().size() == 1);
    CHECK(event.records()[0].symbol == u"KEEP");
    CHECK(event.records()[0].senderId == 7);
    CHECK(f.session.inputStatistics().messages.value == 4);
    CHECK(f.session.inputStatistics().dataRecords.value == 2);
}

TEST_CASE("requested outgoing layouts history raw bounds and partial writes retain their full owners") {
    std::optional<p::LivePendingOutput> retained;
    {
        auto f = fixture();
        (void)admit(f.session, ready());
        auto work = turn();
        const std::int32_t ids[]{3};
        auto described = f.session.describe(ids, work);
        REQUIRE(described);
        p::FrameReader framer(limits().frame);
        auto frame = framer.feed(described->bytes());
        REQUIRE(frame.frame);
        const auto parsed = p::parseDescribeRecords(frame.frame->payload, limits().descriptions);
        REQUIRE(parsed.status == p::DescriptionStatus::OK);
        REQUIRE(parsed.descriptions.size() == 1);
        CHECK(parsed.descriptions[0].senderId == 3);
        CHECK(parsed.descriptions[0].fields[0].name == u"y");
        CHECK(parsed.descriptions[0].fields[1].name == u"x");
        const char16_t symbol[]{u'A', 0, static_cast<char16_t>(0xdc00)};
        const c::SubscriptionRequest request{{f.context[2], std::u16string_view(symbol, 3)},
                                             std::numeric_limits<std::int64_t>::min()};
        auto output = f.session.subscribe(p::SubscriptionMessage::HISTORY_ADD, std::span(&request, 1), work);
        REQUIRE(output);
        const auto bytes = output->bytes();
        CHECK(output->subscriptionRecords() == 1);
        const auto before = f.session.residentBytes();
        REQUIRE(output->consume(1));
        CHECK(output->pendingBytes().size() + 1 == bytes.size());
        CHECK(f.session.residentBytes() == before);
        auto rejected = output->consume(bytes.size());
        REQUIRE_FALSE(rejected);
        CHECK(rejected.error() == Error::INVALID_CONSUMPTION);
        REQUIRE(output->consume(output->pendingBytes().size()));
        CHECK(output->pendingBytes().empty());
        CHECK(output->bytes().size() == bytes.size());
        retained.emplace(std::move(*output));
    }
    REQUIRE(retained);
    CHECK_FALSE(retained->bytes().empty());
    CHECK(retained->pendingBytes().empty());
}

TEST_CASE("raw removal virtual FIELD metadata and empty data family identity remain exact") {
    auto bounds = limits();
    bounds.fieldTime = p::FieldTimePolicy::READ;
    auto f = fixture(bounds);
    (void)admit(f.session, ready());
    const std::pair<std::u16string_view, std::int32_t> fields[]{
        {u"EventTime", 56}, {u"EventSequence", 72}, {u"hi", 8}, {u"lo", 8}, {u"x", 8}};
    (void)admit(f.session, description(8, u"Indexed", fields));
    std::vector<std::byte> payload{std::byte{0xf9}};
    number(payload, 2);
    const std::int64_t values[]{-17, 0, std::numeric_limits<std::int64_t>::min()};
    record(payload, 8, u"INDEX", values);
    auto event = admit(f.session, frame(20, payload));
    REQUIRE(event.records().size() == 1);
    const auto &record = event.records()[0];
    CHECK(record.eventFlags == 2);
    CHECK(record.removalTime == std::numeric_limits<std::int64_t>::min());
    REQUIRE(record.fieldTime);
    CHECK(record.fieldTime->rawSeconds == -17);
    CHECK(record.fieldTime->rawSequence == 0);
    CHECK(record.typedValues[0].raw == std::numeric_limits<std::int32_t>::min());
    CHECK(record.typedValues[1].raw == 0);
    CHECK(record.typedValues[2].raw == 0);

    for (const auto type : {10, 15, 20}) {
        auto empty = admit(f.session, frame(type, {}));
        CHECK(empty.kind() == p::LiveEventKind::DATA);
        CHECK(empty.messageType() == type);
        CHECK(empty.records().empty());
    }
}

TEST_CASE("failed factory allocations preserve both caller owners and every admitted backing request is bounded") {
    bool completed = false;

    for (std::size_t allocation = 0; allocation < 24; ++allocation) {
        auto local = schema();
        auto writer = composer(local, layouts());
        const auto identity = local.recordContext(0);
        auto work = turn();
        auto result = [&] {
            AllocationFault fault(allocation);

            return p::LiveSession::create(std::move(local), std::move(writer), limits(), work);
        }();

        if (result) {
            completed = true;
            break;
        }

        CHECK(result.error() == Error::ALLOCATION_FAILURE);
        CHECK(local.recordContext(0).matches(identity));
        CHECK(writer.matchesSchema(local));
        CHECK(writer.retainedBytes() == 0);
        CHECK(work.operations < turn().operations);
    }

    CHECK(completed);
    CHECK(trackedBytes == 0);
    {
        auto local = schema();
        auto writer = composer(local, layouts());
        auto work = turn();
        auto result = [&] {
            AllocationTracking tracking;

            return p::LiveSession::create(std::move(local), std::move(writer), limits(), work);
        }();
        REQUIRE(result);
        CHECK(trackedBytes <= result->residentBytes());
        CHECK(trackedPeak <= result->peakBytes());
        const auto input = ready();
        auto event = [&] {
            AllocationTracking tracking;

            return result->feed(input, work);
        }();
        REQUIRE(event.event);
        CHECK(trackedBytes <= result->residentBytes());
        CHECK(trackedPeak <= result->peakBytes());
        auto output = [&] {
            AllocationTracking tracking;

            return result->composeHeartbeat({true, 7, 0, -1, {}}, work);
        }();
        REQUIRE(output);
        CHECK(trackedBytes <= result->residentBytes());
        CHECK(trackedPeak <= result->peakBytes());
    }
    CHECK(trackedBytes == 0);
}

TEST_CASE("candidate owner scratch and simultaneous peak limits fail visibly without state replacement") {
    for (const auto mode : {0, 1, 2}) {
        auto bounds = limits();

        if (mode == 0) {
            bounds.owners = 1;
        }

        if (mode == 1) {
            bounds.scratchBytes = 0;
        }

        if (mode == 2) {
            auto probe = fixture();
            auto old = probe.session.peer();
            (void)admit(probe.session, ready());
            bounds.residentBytes = probe.session.peakBytes() - 1;
        }

        auto f = fixture(bounds);
        auto old = f.session.peer();
        const auto before = f.session.residentBytes();
        auto work = turn();
        auto result = f.session.feed(ready(), work);
        CHECK(result.status == p::LiveStatus::FAILED);
        CHECK_FALSE(result.event);
        CHECK(f.session.diagnostic().error == Error::RESOURCE_LIMIT);
        CHECK(f.session.peer().identity().matches(old.identity()));
        CHECK(f.session.residentBytes() == before);
        CHECK(f.session.peakBytes() <= bounds.residentBytes);
    }
}

TEST_CASE("late work failure preserves published state and output rejection never refunds charged work") {
    auto probe = fixture();
    const auto input = ready();
    auto used = turn();
    const auto initial = used;
    auto successful = probe.session.feed(input, used);
    REQUIRE(successful.event);
    const auto visits = initial.visits - used.visits;
    REQUIRE(visits > 0);
    auto f = fixture();
    auto old = f.session.peer();
    auto scarce = turn();
    scarce.visits = visits - 1;
    const auto before = f.session.residentBytes();
    auto failed = f.session.feed(input, scarce);
    CHECK(failed.accepted == input.size());
    CHECK(failed.status == p::LiveStatus::FAILED);
    CHECK_FALSE(failed.event);
    CHECK(f.session.diagnostic().error == Error::WORK_LIMIT);
    CHECK(f.session.peer().identity().matches(old.identity()));
    CHECK(f.session.residentBytes() == before);
    CHECK(scarce.operations < turn().operations);
    CHECK(scarce.visits < visits - 1);
    auto outgoing = fixture();
    auto adequate = turn();
    auto result = outgoing.session.composeHeartbeat({true, 13, -1, {}, {}}, adequate);
    REQUIRE(result);
    const auto bytes = turn().bytes - adequate.bytes;
    result = std::unexpected(Error::INVALID_STATE);
    const auto resident = outgoing.session.residentBytes();
    auto limited = turn();
    limited.bytes = bytes - 1;
    auto rejected = outgoing.session.composeHeartbeat({true, 13, -1, {}, {}}, limited);
    REQUIRE_FALSE(rejected);
    CHECK(rejected.error() == Error::WORK_LIMIT);
    CHECK(outgoing.session.residentBytes() == resident);
    CHECK(limited.bytes < bytes - 1);
    auto retry = turn();
    CHECK(outgoing.session.composeHeartbeat({true, 13, -1, {}, {}}, retry));
}

TEST_CASE("sustained feed exceeds a per-frame byte quota without a finite-file lifetime cap") {
    auto f = fixture();
    (void)admit(f.session, ready());
    const auto resident = f.session.residentBytes();
    const std::array beat{std::byte{2}, std::byte{0}, std::byte{0}};
    constexpr std::size_t FRAMES = 10000;
    static_assert(FRAMES * beat.size() > 8192);

    for (std::size_t index = 0; index < FRAMES; ++index) {
        auto work = turn();
        auto result = f.session.feed(beat, work);
        REQUIRE(result.status == p::LiveStatus::EVENT);
        REQUIRE(result.event);
        CHECK(result.event->records().empty());
    }

    CHECK(f.session.residentBytes() == resident);
    CHECK(f.session.finish() == p::LiveStatus::CLOSED);
}

TEST_CASE("real default Quote Java fields traverse a live generation into prepared event mapping") {
    const c::SchemaLimits schemaBounds{16, 128, 256, 128, 16384};
    auto defaultSchema = q::defaultQuoteSchema(schemaBounds);
    REQUIRE(defaultSchema);
    auto local = c::LocalSchema::create(defaultSchema->records(), schemaBounds, c::LocalProfile::BINARY_FIELDS_V1);
    REQUIRE(local);
    auto mapping = q::PreparedQuote::prepare(*local, 0, {128, 256, 32, 64, 128, 128, 16384, 1000000});
    REQUIRE(mapping);
    p::OutgoingRecord declaration{17, 0, u"Quote", {}};
    const auto &record = local->records()[0];

    for (std::size_t field = 0; field < record.fields.size(); ++field) {
        const auto lookup = std::ranges::find_if(record.lookups, [field](const auto &entry) {
            return entry.fieldId == field;
        });
        REQUIRE(lookup != record.lookups.end());
        declaration.fields.push_back(
            {lookup->name, record.fields[field].serialTypeId, static_cast<std::int32_t>(field)});
    }

    auto writer = composer(*local, std::span(&declaration, 1));
    auto work = turn();
    auto session = p::LiveSession::create(std::move(*local), std::move(writer), limits(), work);
    REQUIRE(session);
    (void)admit(*session, ready());
    auto clockMetadata = session->composeHeartbeat({true, 999999, {}, {}, {}}, work);
    REQUIRE(clockMetadata);
    (void)admit(*session, clockMetadata->bytes());
    const auto capture = read("tests/fixtures/protocol/quote/expected/time-1.qtp");
    p::FrameReader framer(limits().frame);
    std::size_t offset = 0;
    std::optional<q::Quote> quote;

    while (offset < capture.size()) {
        auto framed = framer.feed(std::span(capture).subspan(offset));
        REQUIRE(framed.frame);
        offset += framed.accepted;

        if (framed.frame->type != 2 && framed.frame->type != 15) {
            continue;
        }

        // Preserve exact original description/data envelopes; only the separate tape descriptor is excluded.
        const auto start = static_cast<std::size_t>(framed.frame->startOffset);
        const auto size = static_cast<std::size_t>(framed.frame->endOffset - framed.frame->startOffset);
        auto event = admit(*session, std::span(capture).subspan(start, size));

        for (const auto &generic : event.records()) {
            std::vector<c::FieldValue> values;

            for (const auto &field : generic.typedValues) {
                values.push_back({field.type, field.raw});
            }

            auto mapped = mapping->map(generic.symbol, {generic.context, values}, 128);
            REQUIRE(mapped);
            quote.emplace(std::move(*mapped));
        }
    }

    REQUIRE(quote);
    CHECK(quote->symbol == u"IBM");
    CHECK(quote->bidTimeMs == 1000);
    CHECK(quote->askTimeMs == 1000);
    CHECK(quote->timeMs == 1000);
    CHECK(quote->eventTime == 0);
    CHECK(session->finish() == p::LiveStatus::CLOSED);
}

TEST_CASE("nullable array object and UTFString values preserve exact payload ownership after session destruction") {
    std::optional<p::LiveEvent> retained;
    {
        const c::LocalRecord textRecord{0,
                                        u"Text",
                                        false,
                                        {{10}, {137}, {9}, {233}, {249}},
                                        {{u"array", 0}, {u"string", 1}, {u"bytes", 2}, {u"custom", 3}, {u"serial", 4}}};
        auto local =
            c::LocalSchema::create(std::span(&textRecord, 1), {1, 5, 5, 16, 128}, c::LocalProfile::BINARY_FIELDS_V1);
        REQUIRE(local);
        const p::OutgoingRecord declaration{
            14,
            0,
            u"Text",
            {{u"array", 10, 0}, {u"string", 137, 1}, {u"bytes", 9, 2}, {u"custom", 233, 3}, {u"serial", 249, 4}}};
        auto writer = composer(*local, std::span(&declaration, 1));
        auto work = turn();
        auto session = p::LiveSession::create(std::move(*local), std::move(writer), limits(), work);
        REQUIRE(session);
        (void)admit(*session, ready());
        const std::pair<std::u16string_view, std::int32_t> fields[]{
            {u"array", 10}, {u"string", 137}, {u"bytes", 9}, {u"custom", 233}, {u"serial", 249}};
        (void)admit(*session, description(32, u"Text", fields));
        std::vector<std::byte> data;
        record(data, 32, u"NULL", {});
        number(data, -1);
        text(data, u"");
        number(data, 0);
        number(data, -1);
        number(data, 3);
        data.insert(data.end(), {std::byte{0}, std::byte{0xff}, std::byte{0}});
        std::u16string exact(40, u'A');
        exact[0] = 0;
        exact[1] = static_cast<char16_t>(0xd800);
        exact[2] = static_cast<char16_t>(0xdc00);
        exact[3] = static_cast<char16_t>(0xdc00);
        record(data, 32, u"TEXT", {});
        std::array<std::byte, 512> encoded{};
        const auto array = e::writeCharArray(exact, encoded, {512, 128});
        REQUIRE(array.status == e::Status::OK);
        data.insert(data.end(), encoded.begin(), encoded.begin() + static_cast<std::ptrdiff_t>(array.written));
        text(data, exact);
        number(data, 2);
        data.insert(data.end(), {std::byte{0}, std::byte{0xff}});
        number(data, 0);
        number(data, -1);
        retained.emplace(admit(*session, frame(15, data)));
    }
    REQUIRE(retained);
    REQUIRE(retained->records().size() == 2);
    const auto fields = retained->records()[0].typedValues;
    REQUIRE(fields.size() == 5);
    CHECK_FALSE(fields[0].units);
    REQUIRE(fields[1].units);
    CHECK(fields[1].units->empty());
    REQUIRE(fields[2].bytes);
    CHECK(fields[2].bytes->empty());
    CHECK_FALSE(fields[3].bytes);
    REQUIRE(fields[4].bytes);
    CHECK(std::ranges::equal(*fields[4].bytes, std::array{std::byte{0}, std::byte{0xff}, std::byte{0}}));
    const auto nonempty = retained->records()[1].typedValues;
    REQUIRE(nonempty[0].units);
    REQUIRE(nonempty[1].units);
    CHECK(*nonempty[0].units == *nonempty[1].units);
    CHECK(nonempty[0].units->size() == 40);
    CHECK((*nonempty[0].units)[0] == 0);
    CHECK((*nonempty[0].units)[1] == static_cast<char16_t>(0xd800));
    CHECK((*nonempty[0].units)[3] == static_cast<char16_t>(0xdc00));
    REQUIRE(nonempty[3].bytes);
    CHECK(nonempty[3].bytes->empty());
    CHECK_FALSE(nonempty[4].bytes);
    auto owner = p::detail::SharedRecordAccess::retain(*retained, retained->records()[1]);
    REQUIRE(owner->schema());
    retained.reset();
    CHECK(owner->schema()->records()[0].fields.size() == 5);
    REQUIRE(owner->fields()[0].units);
    CHECK(owner->fields()[0].units->size() == 40);
    CHECK((*owner->fields()[0].units)[1] == static_cast<char16_t>(0xd800));
    REQUIRE(owner->fields()[2].bytes);
    CHECK(std::ranges::equal(*owner->fields()[2].bytes, std::array{std::byte{0}, std::byte{0xff}}));
    CHECK(owner->fields()[3].bytes->empty());
    CHECK_FALSE(owner->fields()[4].bytes);
}

TEST_CASE("receive owner-slot refusal precedes candidate allocation faults and preserves physical peak") {
    auto bounds = limits();
    bounds.owners = 4;
    auto f = fixture(bounds);
    (void)admit(f.session, ready());
    const std::pair<std::u16string_view, std::int32_t> fields[]{{u"x", 8}};
    (void)admit(f.session, description(90, u"Alpha", fields));
    std::vector<std::byte> body;
    const std::int64_t values[]{42};
    record(body, 90, u"A", values);
    const auto input = frame(15, body);
    std::vector<p::LiveEvent> owners;

    for (std::size_t i = 1; i < bounds.owners; ++i)
        owners.push_back(admit(f.session, input));

    const auto resident = f.session.residentBytes();
    const auto peak = f.session.peakBytes();
    const auto identity = f.session.peer().identity();
    auto work = turn();
    auto failed = [&] {
        // The framer owns one payload allocation before dispatch; fail the first DATA candidate request.
        constexpr std::size_t FRAME_PAYLOAD_REQUESTS = 1;
        AllocationFault injection(FRAME_PAYLOAD_REQUESTS);

        return f.session.feed(input, work);
    }();
    CHECK(failed.status == p::LiveStatus::FAILED);
    CHECK_FALSE(failed.event);
    CHECK(f.session.diagnostic().error == Error::RESOURCE_LIMIT);
    CHECK(f.session.residentBytes() == resident);
    CHECK(f.session.peakBytes() == peak);
    CHECK(f.session.peer().identity().matches(identity));
    CHECK(owners.front().records()[0].typedValues[0].raw == 42);
}

TEST_CASE("receive wrapper work refusal precedes its remaining descriptor growth allocations") {
    auto bounds = limits();
    constexpr std::size_t CONTROL_BYTES = 8192;
    constexpr std::size_t DATA_BYTES = 256 * 1024;
    bounds.eventBytes = bounds.snapshotBytes = bounds.scratchBytes = CONTROL_BYTES;
    bounds.dataEventBytes = DATA_BYTES;
    const std::pair<std::u16string_view, std::int32_t> fields[]{{u"x", 8}};
    // Discover the STL arena boundary within this fixture's finite record envelope.
    std::vector<std::pair<std::size_t, std::u16string_view>> shapes{{28, u"A"}, {32, u"AAAAAAAAAAAAAAAA"}};

    for (const auto symbol : {u"A", u"AAAAAAAAAAAAAAAA"})
        for (std::size_t count = 1; count <= bounds.data.emittedRecords; ++count)
            shapes.emplace_back(count, symbol);

    bool avoidedGrowth = false;

    for (const auto &[recordCount, symbol] : shapes) {
        std::vector<std::byte> body;
        const std::int64_t values[]{42};

        for (std::size_t i = 0; i < recordCount; ++i)
            record(body, 90, symbol, values);

        const auto input = frame(15, body);
        std::size_t fullRequests = 0, visits = 0, fullPeak = 0;

        {
            auto f = fixture(bounds);
            (void)admit(f.session, ready());
            (void)admit(f.session, description(90, u"Alpha", fields));
            auto work = turn();
            auto result = [&] {
                AllocationTracking tracking;

                return f.session.feed(input, work);
            }();
            REQUIRE(result.event);
            REQUIRE(result.event->records().size() == recordCount);
            fullRequests = trackedRequests;
            visits = turn().visits - work.visits;
            fullPeak = f.session.peakBytes();
        }

        auto f = fixture(bounds);
        (void)admit(f.session, ready());
        (void)admit(f.session, description(90, u"Alpha", fields));
        const auto resident = f.session.residentBytes();
        auto work = turn();
        REQUIRE(visits > 0);
        work.visits = visits - 1;
        auto failed = [&] {
            AllocationTracking tracking;

            return f.session.feed(input, work);
        }();
        CHECK(failed.status == p::LiveStatus::FAILED);
        CHECK_FALSE(failed.event);
        CHECK(f.session.diagnostic().error == Error::WORK_LIMIT);
        CHECK(f.session.residentBytes() == resident);
        const bool avoidedForShape = f.session.peakBytes() < fullPeak;
        avoidedGrowth = avoidedGrowth || avoidedForShape;
        MESSAGE("receive descriptor boundary records=", recordCount, " symbolUnits=", symbol.size(),
                " ordinary requests full=", fullRequests, " work-refused=", trackedRequests,
                " physical peaks full=", fullPeak, " work-refused=", f.session.peakBytes());

        if (avoidedGrowth)
            break;
    }

    // Reusing an existing chunk is valid; at least one shape must witness avoided backing growth.
    CHECK(avoidedGrowth);
}

TEST_CASE("receive frame capacity exact fit and one short include detached control and wrapper descriptors") {
    bool elastic = false;

    SUBCASE("fixed backing") {
    }
    SUBCASE("elastic backing") {
        elastic = true;
    }

    const auto accepts = [elastic](std::size_t capacity) {
        auto bounds = limits();

        if (elastic)
            bounds.dataEventBytes = capacity;
        else
            bounds.eventBytes = capacity;

        auto f = fixture(bounds);
        (void)admit(f.session, ready());
        const std::pair<std::u16string_view, std::int32_t> fields[]{{u"x", 8}};
        (void)admit(f.session, description(90, u"Alpha", fields));
        std::vector<std::byte> body;
        const std::int64_t values[]{42};

        for (std::size_t i = 0; i < 24; ++i)
            record(body, 90, u"A", values);

        const auto before = f.session.residentBytes();
        const auto identity = f.session.peer().identity();
        auto work = turn();
        auto result = f.session.feed(frame(15, body), work);

        if (result.event) {
            CHECK(result.event->records().size() == 24);
            CHECK(f.session.peakBytes() <= bounds.residentBytes);

            return true;
        }

        CHECK(result.status == p::LiveStatus::FAILED);
        CHECK(f.session.diagnostic().error == Error::RESOURCE_LIMIT);
        CHECK(f.session.residentBytes() == before);
        CHECK(f.session.peer().identity().matches(identity));

        return false;
    };
    std::size_t low = 1;
    auto high = limits().eventBytes;
    REQUIRE(accepts(high));

    while (low < high) {
        const auto middle = low + (high - low) / 2;

        if (accepts(middle))
            high = middle;
        else
            low = middle + 1;
    }

    INFO("exact frame capacity=", low, " elastic=", elastic);
    MESSAGE("receive minimum frame bytes=", low, " elastic=", elastic);
    CHECK(accepts(low));
    REQUIRE(low > 1);
    CHECK_FALSE(accepts(low - 1));
}

TEST_CASE("every session creation allocation fault preserves input ownership before the final noexcept move") {
    constexpr std::size_t MAX_CREATION_ALLOCATION_FAULTS = 64;
    bool created = false;

    for (std::size_t fault = 0; fault < MAX_CREATION_ALLOCATION_FAULTS; ++fault) {
        auto local = schema();
        const auto context = local.recordContext(0);
        auto writer = composer(local, layouts());
        auto work = turn();
        auto result = [&] {
            AllocationFault injection(fault);

            return p::LiveSession::create(std::move(local), std::move(writer), limits(), work);
        }();

        if (result) {
            created = true;
            CHECK(result->peer().identity().matches(result->peer().identity()));

            break;
        }

        CHECK(result.error() == Error::ALLOCATION_FAILURE);
        REQUIRE(local.records().size() == 3);
        CHECK(local.recordContext(0).matches(context));
        CHECK(writer.matchesSchema(local));
    }

    CHECK(created);
}

TEST_CASE("receive frame aliases retain frozen inline payloads committed schema and pure capacity") {
    using Payload = c::detail::SharedRecordPayload;
    std::shared_ptr<const Payload> first;
    std::shared_ptr<const Payload> last;
    std::weak_ptr<const Payload> weak;
    std::shared_ptr<c::detail::RecordByteState> physical;
    p::LiveIdentity retainedIdentity;
    std::uint64_t generation = 0;
    auto bounds = limits();

    SUBCASE("fixed frame backing") {
    }
    SUBCASE("elastic frame backing and decoded vector growth") {
        bounds.dataEventBytes = bounds.eventBytes;
    }

    {
        auto f = fixture(bounds);
        (void)admit(f.session, ready());
        const std::pair<std::u16string_view, std::int32_t> fields[]{{u"x", 8}};
        (void)admit(f.session, description(90, u"Alpha", fields));
        generation = f.session.peer().identity().generation();
        retainedIdentity = f.session.peer().identity();
        std::vector<std::byte> body;

        for (std::int64_t i = 0; i < 24; ++i) {
            const std::int64_t value[]{i};
            record(body, 90, i == 0 ? u"A" : u"LAST", value);
        }

        {
            auto event = admit(f.session, frame(15, body));
            REQUIRE(event.records().size() == 24);
            REQUIRE(p::detail::SharedRecordAccess::hasSharedRecords(event));
            first = p::detail::SharedRecordAccess::retain(event, event.records().front());
            last = p::detail::SharedRecordAccess::retain(event, event.records().back());
            physical = p::detail::SharedRecordAccess::physicalState(event);
            CHECK(first->symbol().data() == event.records().front().symbol.data());
            CHECK(first->fields().size() == event.records().front().typedValues.size());
            CHECK(first->batchIdentity() == last->batchIdentity());
            CHECK(first->sourceGeneration() == generation);
            CHECK(first->fixedOwnerIdentity() == nullptr);
            CHECK(first->fixedOwnerBytes() == 0);
            REQUIRE(first->schema());
            CHECK(first->schema()->recordContext(0).matches(f.context[0]));
            CHECK(first->schema()->records()[0].name == u"Alpha");
            CHECK(first->schema()->records()[0].lookups[0].name == u"x");
            CHECK(first->residentBytes() <= f.session.residentBytes());
            weak = first;
        }

        const auto before = f.session.residentBytes();
        const std::pair<std::u16string_view, std::int32_t> replacement[]{{u"x", 8}, {u"y", 8}};
        (void)admit(f.session, description(90, u"Beta", replacement));
        CHECK(f.session.peer().identity().generation() == generation + 1);
        CHECK(first->sourceGeneration() == generation);
        CHECK(first->fields()[0].raw == 0);
        CHECK(last->fields()[0].raw == 23);
        CHECK(first->symbol() == u"A");
        CHECK(last->symbol() == u"LAST");
        CHECK(f.session.residentBytes() >= first->residentBytes());
        CHECK(before >= first->residentBytes());
    }

    REQUIRE(first->schema());
    CHECK(first->schema()->records()[0].name == u"Alpha");
    CHECK(physical->used.load() == first->residentBytes() + c::detail::RecordByteBudget::metadataAllocationBytes() +
                                       retainedIdentity.releaseBytes());
    retainedIdentity = {};
    const auto retained = physical->used.load();
    CHECK(retained >= first->residentBytes());
    first.reset();
    std::thread release([owner = std::move(last)]() mutable {
        owner.reset();
    });
    release.join();
    CHECK(weak.expired());
    const auto weakCapacity = physical->used.load();
    CHECK(weakCapacity < retained);
    weak.reset();
    CHECK(physical->used.load() < weakCapacity);
    CHECK(physical->used.load() == c::detail::RecordByteBudget::metadataAllocationBytes());
}

TEST_CASE("detached receive release overlaps continued frame admission without operational owner slots") {
    auto f = fixture();
    (void)admit(f.session, ready());
    const std::pair<std::u16string_view, std::int32_t> fields[]{{u"x", 8}};
    (void)admit(f.session, description(90, u"Alpha", fields));
    std::vector<std::byte> body;
    const std::int64_t values[]{42};
    record(body, 90, u"A", values);
    const auto input = frame(15, body);
    const auto baseline = f.session.residentBytes();
    std::vector<std::shared_ptr<const c::detail::SharedRecordPayload>> owners;

    for (std::size_t i = 0; i < 24; ++i) {
        auto event = admit(f.session, input);
        owners.push_back(p::detail::SharedRecordAccess::retain(event, event.records().front()));
    }

    std::atomic<bool> start{false};
    std::atomic<bool> valid{true};
    std::thread release([records = std::move(owners), &start, &valid]() mutable {
        while (!start.load(std::memory_order_acquire))
            std::this_thread::yield();

        for (auto &owner : records) {
            if (owner->symbol() != u"A" || owner->fields()[0].raw != 42 || !owner->schema())
                valid.store(false);

            owner.reset();
            std::this_thread::yield();
        }
    });
    start.store(true, std::memory_order_release);

    for (std::size_t i = 0; i < 64; ++i) {
        auto event = admit(f.session, input);
        CHECK(event.records()[0].typedValues[0].raw == 42);
    }

    release.join();
    CHECK(valid.load());
    CHECK(f.session.residentBytes() == baseline);
}

TEST_CASE("receive malformed suffix publishes no decoded prefix and restores physical capacity") {
    auto f = fixture();
    (void)admit(f.session, ready());
    const std::pair<std::u16string_view, std::int32_t> fields[]{{u"x", 8}};
    (void)admit(f.session, description(90, u"Alpha", fields));
    const auto committed = f.session.peer().identity();
    std::vector<std::byte> body;
    const std::int64_t values[]{42};
    record(body, 90, u"A", values);
    auto earlier = admit(f.session, frame(15, body));
    const auto before = f.session.residentBytes();
    body.push_back(std::byte{0xfd});
    auto work = turn();
    const auto failed = f.session.feed(frame(15, body), work);
    CHECK(failed.status == p::LiveStatus::FAILED);
    CHECK_FALSE(failed.event);
    CHECK(f.session.peer().identity().matches(committed));
    CHECK(f.session.residentBytes() == before);
    CHECK(earlier.records()[0].typedValues[0].raw == 42);
}

TEST_CASE("data and output allocation faults preserve earlier owners and do not leak reservations") {
    const std::pair<std::u16string_view, std::int32_t> fields[]{{u"x", 8}};
    std::vector<std::byte> body;
    const std::int64_t value[]{19};
    record(body, 90, u"PRESERVED", value);
    const auto input = frame(15, body);
    bool decoded = false;

    constexpr std::size_t MAX_DATA_ALLOCATION_FAULTS = 32;

    for (std::size_t fault = 0; fault < MAX_DATA_ALLOCATION_FAULTS; ++fault) {
        auto f = fixture();
        (void)admit(f.session, ready());
        (void)admit(f.session, description(90, u"Alpha", fields));
        auto earlier = admit(f.session, input);
        auto old = f.session.peer();
        const auto before = f.session.residentBytes();
        auto work = turn();
        auto result = [&] {
            AllocationFault injection(fault);

            return f.session.feed(input, work);
        }();

        if (result.event) {
            decoded = true;
            break;
        }

        CHECK(result.status == p::LiveStatus::FAILED);
        CHECK(f.session.diagnostic().error == Error::ALLOCATION_FAILURE);
        CHECK(f.session.peer().identity().matches(old.identity()));
        CHECK(f.session.residentBytes() == before);
        CHECK(earlier.records()[0].typedValues[0].raw == 19);
        CHECK(earlier.records()[0].symbol == u"PRESERVED");
        CHECK(work.operations < turn().operations);
    }

    CHECK(decoded);
    bool composed = false;

    for (std::size_t fault = 0; fault < 8; ++fault) {
        auto f = fixture();
        auto work = turn();
        auto old = f.session.composeHeartbeat({true, 17, {}, {}, {}}, work);
        REQUIRE(old);
        const auto before = f.session.residentBytes();
        auto result = [&] {
            AllocationFault injection(fault);

            return f.session.composeHeartbeat({true, 18, {}, {}, {}}, work);
        }();

        if (result) {
            composed = true;
            break;
        }

        CHECK(result.error() == Error::ALLOCATION_FAILURE);
        CHECK(f.session.residentBytes() == before);
        CHECK_FALSE(old->bytes().empty());
        auto retry = turn();
        CHECK(f.session.composeHeartbeat({true, 18, {}, {}, {}}, retry));
    }

    CHECK(composed);
}

TEST_CASE("captured client challenge refusal and ready transitions retain reasons without implicit retry") {
    auto bounds = limits();
    bounds.credentials = p::LiveCredentialPolicy::VERIFIED_TLS_BASIC;
    auto f = fixture(bounds);
    (void)admit(f.session,
                read("tests/fixtures/subscriptions/expected/session/wire/S12-client-login-refused-required.bin"));
    CHECK(f.session.authentication() == p::LiveAuthentication::REQUIRED);
    CHECK(property(f.session.peer().protocol().properties, u"authentication") == u"LOGIN synthetic-realm");
    auto work = turn();
    REQUIRE(f.session.authorize(u"Basic c3ludGhldGljOnRva2Vu", work));
    (void)admit(f.session,
                read("tests/fixtures/subscriptions/expected/session/wire/S12-client-login-refused-refused.bin"));
    CHECK(f.session.authentication() == p::LiveAuthentication::REQUIRED);
    CHECK(property(f.session.peer().protocol().properties, u"authentication") == u"synthetic-refused");
    CHECK_FALSE(property(f.session.peer().protocol().properties, u"authorization"));
    REQUIRE(f.session.authorize(u"Basic c3ludGhldGljOnRva2Vu", work));
    (void)admit(f.session,
                read("tests/fixtures/subscriptions/expected/session/wire/S12-client-login-success-ready.bin"));
    CHECK(f.session.authentication() == p::LiveAuthentication::ACKNOWLEDGED);
}

TEST_CASE("native controls produce an independent literal Java callback ledger") {
    auto bounds = limits();
    bounds.credentials = p::LiveCredentialPolicy::VERIFIED_TLS_BASIC;
    auto f = fixture(bounds);
    auto work = turn();
    std::vector<std::byte> bytes{std::byte{0}};
    const auto append = [&](std::expected<p::LivePendingOutput, Error> output) {
        REQUIRE(output);
        bytes.insert(bytes.end(), output->bytes().begin(), output->bytes().end());
    };
    append(f.session.composeHeartbeat({false, {}, {}, {}, {}}, work));
    const p::LivePropertyView initialProperties[]{{u"type", u"qtp"}, {u"reset", u"old"}};
    const p::LivePropertyView initialOverrides[]{{u"label", u"own"}};
    const p::LiveMessageView initialSend[]{{11, u"TICKER_ADD_SUBSCRIPTION", initialOverrides}};
    const p::LiveMessageView initialReceive[]{{10, u"TICKER_DATA", {}}};
    append(f.session.composeProtocol({initialProperties, initialSend, initialReceive}, work));
    const p::LivePropertyView deltaProperties[]{{u"reset", u""}, {u"extra", u"new"}};
    const p::LivePropertyView deltaOverrides[]{{u"label", u""}};
    const p::LiveMessageView deltaSend[]{{11, u"TICKER_ADD_SUBSCRIPTION", deltaOverrides}};
    append(f.session.composeProtocol({deltaProperties, deltaSend, {}}, work));
    append(f.session.composeProtocol({}, work));
    append(f.session.authorize(u"Basic c3ludGhldGljOnRva2Vu", work));

    for (unsigned mask = 0; mask < 16; ++mask) {
        p::LiveHeartbeat beat;

        if ((mask & 1U) != 0) {
            beat.timeMillis = 17;
        }

        if ((mask & 2U) != 0) {
            beat.timeMark = std::numeric_limits<std::int32_t>::min();
        }

        if ((mask & 4U) != 0) {
            beat.deltaMark = std::numeric_limits<std::int32_t>::max();
        }

        if ((mask & 8U) != 0) {
            beat.lagMark = -7;
        }

        append(f.session.composeHeartbeat(beat, work));
    }

    // This literal oracle expectation is independent of native parse/composition results.
    std::string expected = R"(kind|index|section|message_id|key|value
protocol|0|property|-|U00720065007300650074|U006F006C0064
protocol|0|property|-|U0074007900700065|U007100740070
protocol|0|send|11|U005400490043004B00450052005F004100440044005F0053005500420053004300520049005000540049004F004E|-
protocol|0|send-property|11|U006C006100620065006C|U006F0077006E
protocol|0|send-property|11|U00720065007300650074|U006F006C0064
protocol|0|send-property|11|U0074007900700065|U007100740070
protocol|0|receive|10|U005400490043004B00450052005F0044004100540041|-
protocol|0|receive-property|10|U00720065007300650074|U006F006C0064
protocol|0|receive-property|10|U0074007900700065|U007100740070
protocol|1|property|-|U00650078007400720061|U006E00650077
protocol|1|property|-|U00720065007300650074|U
protocol|1|property|-|U0074007900700065|U007100740070
protocol|1|send|11|U005400490043004B00450052005F004100440044005F0053005500420053004300520049005000540049004F004E|-
protocol|1|send-property|11|U00650078007400720061|U006E00650077
protocol|1|send-property|11|U006C006100620065006C|U
protocol|1|send-property|11|U00720065007300650074|U
protocol|1|send-property|11|U0074007900700065|U007100740070
protocol|1|receive|10|U005400490043004B00450052005F0044004100540041|-
protocol|1|receive-property|10|U00650078007400720061|U006E00650077
protocol|1|receive-property|10|U00720065007300650074|U
protocol|1|receive-property|10|U0074007900700065|U007100740070
protocol|2|property|-|U00650078007400720061|U006E00650077
protocol|2|property|-|U00720065007300650074|U
protocol|2|property|-|U0074007900700065|U007100740070
protocol|2|send|11|U005400490043004B00450052005F004100440044005F0053005500420053004300520049005000540049004F004E|-
protocol|2|send-property|11|U00650078007400720061|U006E00650077
protocol|2|send-property|11|U006C006100620065006C|U
protocol|2|send-property|11|U00720065007300650074|U
protocol|2|send-property|11|U0074007900700065|U007100740070
protocol|2|receive|10|U005400490043004B00450052005F0044004100540041|-
protocol|2|receive-property|10|U00650078007400720061|U006E00650077
protocol|2|receive-property|10|U00720065007300650074|U
protocol|2|receive-property|10|U0074007900700065|U007100740070
protocol|3|property|-|U0061007500740068006F00720069007A006100740069006F006E|REDACTED
protocol|3|property|-|U00650078007400720061|U006E00650077
protocol|3|property|-|U00720065007300650074|U
protocol|3|property|-|U0074007900700065|U007100740070
protocol|3|send|11|U005400490043004B00450052005F004100440044005F0053005500420053004300520049005000540049004F004E|-
protocol|3|send-property|11|U0061007500740068006F00720069007A006100740069006F006E|REDACTED
protocol|3|send-property|11|U00650078007400720061|U006E00650077
protocol|3|send-property|11|U006C006100620065006C|U
protocol|3|send-property|11|U00720065007300650074|U
protocol|3|send-property|11|U0074007900700065|U007100740070
protocol|3|receive|10|U005400490043004B00450052005F0044004100540041|-
protocol|3|receive-property|10|U0061007500740068006F00720069007A006100740069006F006E|REDACTED
protocol|3|receive-property|10|U00650078007400720061|U006E00650077
protocol|3|receive-property|10|U00720065007300650074|U
protocol|3|receive-property|10|U0074007900700065|U007100740070
heartbeat|4|mask|-|-|0
heartbeat|5|mask|-|-|1
heartbeat|5|field|-|timeMillis|17
heartbeat|6|mask|-|-|2
heartbeat|6|field|-|timeMark|-2147483648
heartbeat|7|mask|-|-|3
heartbeat|7|field|-|timeMillis|17
heartbeat|7|field|-|timeMark|-2147483648
heartbeat|8|mask|-|-|4
heartbeat|8|field|-|deltaMark|2147483647
heartbeat|9|mask|-|-|5
heartbeat|9|field|-|timeMillis|17
heartbeat|9|field|-|deltaMark|2147483647
heartbeat|10|mask|-|-|6
heartbeat|10|field|-|timeMark|-2147483648
heartbeat|10|field|-|deltaMark|2147483647
heartbeat|11|mask|-|-|7
heartbeat|11|field|-|timeMillis|17
heartbeat|11|field|-|timeMark|-2147483648
heartbeat|11|field|-|deltaMark|2147483647
heartbeat|12|mask|-|-|8
heartbeat|12|field|-|lagMark|-7
heartbeat|13|mask|-|-|9
heartbeat|13|field|-|timeMillis|17
heartbeat|13|field|-|lagMark|-7
heartbeat|14|mask|-|-|10
heartbeat|14|field|-|timeMark|-2147483648
heartbeat|14|field|-|lagMark|-7
heartbeat|15|mask|-|-|11
heartbeat|15|field|-|timeMillis|17
heartbeat|15|field|-|timeMark|-2147483648
heartbeat|15|field|-|lagMark|-7
heartbeat|16|mask|-|-|12
heartbeat|16|field|-|deltaMark|2147483647
heartbeat|16|field|-|lagMark|-7
heartbeat|17|mask|-|-|13
heartbeat|17|field|-|timeMillis|17
heartbeat|17|field|-|deltaMark|2147483647
heartbeat|17|field|-|lagMark|-7
heartbeat|18|mask|-|-|14
heartbeat|18|field|-|timeMark|-2147483648
heartbeat|18|field|-|deltaMark|2147483647
heartbeat|18|field|-|lagMark|-7
heartbeat|19|mask|-|-|15
heartbeat|19|field|-|timeMillis|17
heartbeat|19|field|-|timeMark|-2147483648
heartbeat|19|field|-|deltaMark|2147483647
heartbeat|19|field|-|lagMark|-7
)";
    std::ranges::replace(expected, '|', '\t');
    const auto directory = std::filesystem::path(ORG_TTLDTOR_QDCXX_LIVE_CAPTURE_DIR);
    std::filesystem::create_directories(directory);
    std::ofstream wire(directory / "native-controls.qtp", std::ios::binary | std::ios::trunc);
    wire.write(reinterpret_cast<const char *>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    REQUIRE(wire.good());
    std::ofstream ledger(directory / "expected.tsv", std::ios::binary | std::ios::trunc);
    ledger.write(expected.data(), static_cast<std::streamsize>(expected.size()));
    REQUIRE(ledger.good());
}

TEST_CASE("opaque nullable UTF16 descriptor values and name-only identities survive exact merging") {
    auto f = fixture();
    const char16_t unusual[]{u'X', 0, static_cast<char16_t>(0xd800)};
    const p::LivePropertyView properties[]{{u"empty", u""}, {u"null", {}}, {u"raw", std::u16string_view(unusual, 3)}};
    const p::LiveMessageView receive[]{{-1, u"TICKER_ADD_SUBSCRIPTION", {}}};
    auto event = admit(f.session, protocol(properties, {}, receive));
    const auto snapshot = event.snapshot();
    REQUIRE(snapshot.protocol().properties.size() == 3);
    CHECK(snapshot.protocol().properties[0].value == u"");
    CHECK_FALSE(snapshot.protocol().properties[1].value);
    CHECK(snapshot.protocol().properties[2].value == std::u16string_view(unusual, 3));
    REQUIRE(snapshot.protocol().receive.size() == 1);
    CHECK(snapshot.protocol().receive[0].id == 11);
    const c::SubscriptionRequest request{{f.context[0], u""}, {}};
    auto work = turn();
    CHECK(f.session.subscribe(p::SubscriptionMessage::TICKER_ADD, std::span(&request, 1), work));
    auto wrong = fixture();
    const p::LiveMessageView mismatched[]{{11, u"STREAM_ADD_SUBSCRIPTION", {}}};
    (void)admit(wrong.session, protocol({}, {}, mismatched));
    CHECK_FALSE(wrong.session.subscribe(p::SubscriptionMessage::TICKER_ADD, {}, work));
    const p::LiveMessageView corrected[]{{11, u"TICKER_ADD_SUBSCRIPTION", {}}};
    (void)admit(wrong.session, protocol({}, {}, corrected));
    CHECK_FALSE(wrong.session.subscribe(p::SubscriptionMessage::TICKER_ADD, {}, work));
}

TEST_CASE("fresh sender tables do not infer old IDs and truncated or unsupported controls fail explicitly") {
    const std::pair<std::u16string_view, std::int32_t> fields[]{{u"x", 8}};
    auto first = fixture();
    (void)admit(first.session, ready());
    (void)admit(first.session, description(4, u"Alpha", fields));
    std::vector<std::byte> payload;
    const std::int64_t value[]{1};
    record(payload, 4, u"IBM", value);
    const auto data = frame(15, payload);
    auto earlier = admit(first.session, data);
    auto fresh = fixture();
    (void)admit(fresh.session, ready());
    auto work = turn();
    auto missing = fresh.session.feed(data, work);
    CHECK(missing.status == p::LiveStatus::FAILED);
    CHECK_FALSE(missing.event);
    CHECK(fresh.session.diagnostic().error == Error::MALFORMED);
    CHECK(earlier.records()[0].symbol == u"IBM");
    auto truncated = fixture();
    auto partial = truncated.session.feed(std::array{std::byte{4}, std::byte{0}}, work);
    CHECK(partial.status == p::LiveStatus::NEED_INPUT);
    CHECK(truncated.session.finish() == p::LiveStatus::FAILED);
    CHECK(truncated.session.diagnostic().error == Error::MALFORMED);
    CHECK(truncated.session.feed(data, work).accepted == 0);
    auto unsupported = fixture();
    auto unknownMask = unsupported.session.feed(std::array{std::byte{2}, std::byte{0}, std::byte{16}}, work);
    CHECK(unknownMask.status == p::LiveStatus::FAILED);
    CHECK(unsupported.session.diagnostic().error == Error::UNSUPPORTED);
    auto extension = fixture();
    auto extended = protocol();
    p::FrameReader reader(limits().frame);
    auto envelope = reader.feed(extended);
    REQUIRE(envelope.frame);
    number(envelope.frame->payload, -1);
    envelope.frame->payload.push_back(std::byte{0});
    auto refused = extension.session.feed(frame(1, envelope.frame->payload), work);
    CHECK(refused.status == p::LiveStatus::FAILED);
    CHECK(extension.session.diagnostic().error == Error::UNSUPPORTED);
    CHECK(extension.session.diagnostic().stage == "descriptor-extension");
}

TEST_CASE("creation charges configuration work before resource rejection with zero scan credits") {
    c::LocalRecord record{0, u"Alpha", false, {{8}}, {{u"x", 0}}};

    for (unsigned index = 0; index < 127; ++index) {
        const auto ascii = "alias" + std::to_string(index);
        record.lookups.push_back({std::u16string(ascii.begin(), ascii.end()), 0});
    }

    auto source =
        c::LocalSchema::create(std::span(&record, 1), {1, 1, 128, 32, 4096}, c::LocalProfile::BINARY_FIELDS_V1);
    REQUIRE(source);
    const p::OutgoingRecord declaration{9, 0, u"Alpha", {{u"x", 8, 0}}};
    auto writer = composer(*source, std::span(&declaration, 1));
    auto bounds = limits();
    bounds.residentBytes = 0;
    p::LiveWork work{1, 0, 0, 0};
    auto result = [&] {
        AllocationFault noAllocations(0);

        return p::LiveSession::create(std::move(*source), std::move(writer), bounds, work);
    }();
    REQUIRE_FALSE(result);
    CHECK(result.error() == Error::WORK_LIMIT);
    CHECK(work.operations == 0);
    CHECK(work.visits == 0);
    CHECK(writer.matchesSchema(*source));
    CHECK(source->records()[0].lookups.size() == 128);
}

TEST_CASE("cached capacity metrics follow actual schema copies assignments and noexcept ownership moves") {
    auto original = schema();
    const auto context = original.recordContext(0);
    const auto originalBytes = original.storageBytes();
    auto copied = original.boundedCopy(limits().context.schema);
    REQUIRE(copied);
    CHECK(copied->sharesIdentityWith(original));
    CHECK(copied->storageBytes() >= sizeof(c::LocalSchema));
    auto independent = schema();
    const auto independentIdentity = independent.recordContext(0);
    const auto independentBytes = independent.storageBytes();
    bool allocationFailed = false;
    try {
        AllocationFault failure(0);
        independent = original;
    } catch (const std::bad_alloc &) {
        allocationFailed = true;
    }
    CHECK(allocationFailed);
    CHECK(independent.recordContext(0).matches(independentIdentity));
    CHECK(independent.storageBytes() == independentBytes);
    independent = original;
    CHECK(independent.recordContext(0).matches(context));
    const auto copyBytes = independent.storageBytes();
    auto moved = std::move(independent);
    CHECK(moved.storageBytes() == copyBytes);
    CHECK(independent.storageBytes() == sizeof(c::LocalSchema));
    CHECK_FALSE(independent.sharesIdentityWith(original));
    CHECK(original.storageBytes() == originalBytes);
    auto writer = composer(original, layouts());
    const auto writerBytes = writer.storageBytes();
    auto transferred = std::move(writer);
    CHECK(transferred.storageBytes() == writerBytes);
    CHECK(writer.storageBytes() == 0);
    CHECK(transferred.matchesSchema(original));
    static_assert(std::is_nothrow_move_constructible_v<c::LocalSchema>);
    static_assert(std::is_nothrow_move_assignable_v<c::LocalSchema>);
    static_assert(std::is_nothrow_move_constructible_v<p::SubscriptionWriter>);
}

TEST_CASE("fixed schema identity retains exact empty provenance without declaration copies") {
    c::SchemaIdentity retained;
    c::SchemaIdentity copied;
    const c::SchemaIdentity invalid;
    CHECK_FALSE(invalid.valid());
    CHECK_FALSE(invalid.matches(invalid));

    {
        auto empty = c::LocalSchema::create({}, limits().context.schema);
        auto other = c::LocalSchema::create({}, limits().context.schema);
        REQUIRE(empty);
        REQUIRE(other);
        CHECK_FALSE(empty->recordContext(0).valid());

        {
            AllocationFault noAllocation(0);
            retained = empty->identity();
            copied = retained;
        }

        CHECK(retained.valid());
        CHECK(retained.matches(copied));
        CHECK_FALSE(retained.matches(other->identity()));
        CHECK_FALSE(retained.matches(invalid));
        auto moved = std::move(*empty);
        CHECK_FALSE(empty->identity().valid());
        CHECK(retained.matches(moved.identity()));
    }

    CHECK(retained.valid());
    CHECK(retained.matches(copied));
    auto moved = std::move(copied);
    CHECK_FALSE(copied.valid());
    CHECK(moved.matches(retained));
}

namespace {
/** Read a deterministic official-Java EndpointId envelope, never live endpoint metadata. */
std::vector<std::byte> endpointWitness(std::string_view name) {
    return read(std::string("tests/fixtures/subscriptions/endpoint-identity-v1/wire/") + std::string(name) + ".bin");
}

/** Check failed descriptor admission against an actually retained previous peer snapshot. */
p::LiveDiagnostic endpointRefusal(std::string_view name, Error expected, p::LiveLimits bounds = limits(),
                                  std::optional<p::LiveWork> supplied = std::nullopt) {
    INFO("witness=", name);
    auto f = fixture(bounds);
    const p::LivePropertyView previous[]{{u"retained", u"stable"}};
    auto retained = admit(f.session, protocol(previous));
    const auto identity = retained.snapshot().identity();
    auto credits = supplied.value_or(turn());
    const auto result = f.session.feed(endpointWitness(name), credits);
    CHECK(result.status == p::LiveStatus::FAILED);
    CHECK_FALSE(result.event);
    CHECK(f.session.diagnostic().error == expected);
    CHECK(f.session.peer().identity().matches(identity));
    CHECK(property(f.session.peer().protocol().properties, u"retained") == u"stable");
    CHECK_FALSE(property(f.session.peer().protocol().properties, u"witness"));
    CHECK(property(retained.snapshot().protocol().properties, u"retained") == u"stable");
    CHECK_FALSE(property(retained.snapshot().protocol().properties, u"witness"));

    return f.session.diagnostic();
}
} // namespace

TEST_CASE("EndpointId accepts official absent null empty and full signed synthetic witnesses") {
    constexpr std::array names{"absent",        "null",       "present",  "empty-uid-name-min",
                               "null-name-max", "utf16-name", "long-uid", "long-name"};

    for (const auto name : names) {
        INFO("witness=", name);
        auto f = fixture();
        const p::LivePropertyView previous[]{{u"retained", u"stable"}};
        auto retained = admit(f.session, protocol(previous));
        auto event = admit(f.session, endpointWitness(name));
        CHECK(event.kind() == p::LiveEventKind::PROTOCOL);
        CHECK(event.messageType() == 1);
        CHECK(property(event.snapshot().protocol().properties, u"witness") == u"synthetic-endpoint");
        CHECK(property(event.snapshot().protocol().properties, u"retained") == u"stable");
        CHECK(event.snapshot().protocol().properties.size() == 2);
        CHECK(event.snapshot().protocol().send.empty());
        CHECK(event.snapshot().protocol().receive.empty());
        CHECK_FALSE(property(retained.snapshot().protocol().properties, u"witness"));
        CHECK(property(retained.snapshot().protocol().properties, u"retained") == u"stable");
    }
}

TEST_CASE("EndpointId incremental framing publishes only one complete descriptor") {
    for (const auto name : {"null", "present", "empty-uid-name-min", "utf16-name"}) {
        const auto bytes = endpointWitness(name);

        for (std::size_t split = 0; split <= bytes.size(); ++split) {
            INFO("witness=", name, " split=", split);
            auto f = fixture();
            auto credits = turn();
            auto first = f.session.feed(std::span(bytes).first(split), credits);
            CHECK(first.accepted == split);

            if (split < bytes.size()) {
                CHECK(first.status == p::LiveStatus::NEED_INPUT);
                CHECK_FALSE(first.event);
                CHECK(f.session.peer().protocol().properties.empty());
                credits = turn();
                auto last = f.session.feed(std::span(bytes).subspan(split), credits);
                CHECK(last.accepted == bytes.size() - split);
                REQUIRE(last.status == p::LiveStatus::EVENT);
                REQUIRE(last.event);
                CHECK(last.event->kind() == p::LiveEventKind::PROTOCOL);
            } else {
                REQUIRE(first.status == p::LiveStatus::EVENT);
                REQUIRE(first.event);
            }

            CHECK(property(f.session.peer().protocol().properties, u"witness") == u"synthetic-endpoint");
        }

        auto f = fixture();
        std::size_t published = 0;

        for (std::size_t index = 0; index < bytes.size(); ++index) {
            auto credits = turn();
            auto step = f.session.feed(std::span(bytes).subspan(index, 1), credits);
            CHECK(step.accepted == 1);

            if (step.event) {
                ++published;
                CHECK(index + 1 == bytes.size());
            }

            CHECK(step.status == (index + 1 == bytes.size() ? p::LiveStatus::EVENT : p::LiveStatus::NEED_INPUT));
        }

        CHECK(published == 1);
    }
}

TEST_CASE("EndpointId malformed fields and unknown suffixes preserve previous descriptor") {
    for (const auto name : {"invalid-uid-negative", "invalid-uid-overflow", "truncated-uid-length", "truncated-uid",
                            "truncated-empty-uid", "truncated-name", "truncated-counter"}) {
        endpointRefusal(name, Error::MALFORMED);
    }

    for (const auto name : {"extra-after-present", "extra-after-null"}) {
        endpointRefusal(name, Error::UNSUPPORTED);
    }
}

TEST_CASE("EndpointId reuses frame text and aggregate bounds without a UID text ceiling") {
    auto smallTextBytes = limits();
    smallTextBytes.protocol.text.bodyBytes = 32;
    auto accepted = fixture(smallTextBytes);
    auto event = admit(accepted.session, endpointWitness("long-uid"));
    CHECK(event.kind() == p::LiveEventKind::PROTOCOL);
    endpointRefusal("frame-excess", Error::RESOURCE_LIMIT);

    auto nameBound = limits();
    nameBound.protocol.text.codeUnits = 32;
    endpointRefusal("long-name", Error::RESOURCE_LIMIT, nameBound);
    auto aggregate = limits();
    aggregate.protocol.textUnits =
        std::u16string_view(u"witness").size() + std::u16string_view(u"synthetic-endpoint").size();
    endpointRefusal("present", Error::RESOURCE_LIMIT, aggregate);
}

TEST_CASE("EndpointId visit and whole payload work shortage never publishes a partial delta") {
    auto visits = turn();
    visits.visits = 3; // One property consumes one visit, leaving less than the three-primitive endpoint allowance.
    const auto fixedShort = endpointRefusal("present", Error::WORK_LIMIT, limits(), visits);
    CHECK(fixedShort.stage == "descriptor-endpoint");
    CHECK(fixedShort.consumed == 34);
    constexpr std::size_t UID_BYTES = 256;
    constexpr std::size_t PROPERTY_VISITS = 1;
    constexpr std::size_t ENDPOINT_PRIMITIVE_VISITS = 3;
    auto uidVisits = turn();
    uidVisits.visits = PROPERTY_VISITS + ENDPOINT_PRIMITIVE_VISITS + UID_BYTES - 1;
    const auto uidShort = endpointRefusal("long-uid", Error::WORK_LIMIT, limits(), uidVisits);
    CHECK(uidShort.stage == "descriptor-endpoint");
    CHECK(uidShort.consumed == 36); // Base34 plus the two-byte compact UID length; no raw UID advancement.
    const auto bytes = endpointWitness("long-uid");
    p::FrameReader reader(limits().frame);
    const auto envelope = reader.feed(bytes);
    REQUIRE(envelope.frame);
    auto byteWork = turn();
    byteWork.bytes = bytes.size() + envelope.frame->payload.size() - 1;
    const auto payloadShort = endpointRefusal("long-uid", Error::WORK_LIMIT, limits(), byteWork);
    CHECK(payloadShort.stage == "protocol");
    CHECK(payloadShort.consumed == 0);
}

TEST_CASE("stripe network slices retain one pure receive backing and original generation without a parent event") {
    std::optional<p::LiveEvent> slice;
    std::shared_ptr<const c::detail::SharedRecordPayload> retained;
    std::shared_ptr<c::detail::RecordByteState> physical;
    std::uint64_t generation = 0;

    {
        auto f = fixture();
        (void)admit(f.session, ready());
        const std::pair<std::u16string_view, std::int32_t> fields[]{{u"x", 8}};
        (void)admit(f.session, description(90, u"Alpha", fields));
        generation = f.session.peer().identity().generation();
        std::vector<std::byte> body;

        for (std::int64_t index = 0; index < 24; ++index) {
            const std::int64_t value[]{index};
            record(body, 90, index == 0 ? u"A" : u"LAST", value);
        }

        {
            auto source = admit(f.session, frame(15, body));
            const std::array selected{std::size_t{0}, std::size_t{7}, std::size_t{23}};
            const p::detail::StripeEventLimits bounds{65536, 65536, 1024 * 1024};
            auto work = turn();
            auto measured = p::detail::StripeEventAccess::measure(source, selected, bounds, work);
            REQUIRE(measured);
            const auto first = p::detail::SharedRecordAccess::retain(source, source.records().front());
            CHECK(measured->retainedPayloadBytes == first->residentBytes());
            work = turn();
            auto result = p::detail::StripeEventAccess::select(source, selected, bounds, work);
            REQUIRE(result);
            REQUIRE(result->records().size() == 3);
            CHECK(result->snapshot().identity().sameEpoch(source.snapshot().identity()));
            CHECK(result->records()[0].symbol.data() == source.records()[0].symbol.data());
            CHECK(result->records()[2].typedValues[0].raw == 23);
            CHECK(result->records()[2].senderId == 90);
            CHECK(result->residentBytes() ==
                  measured->metadataBytes + measured->copiedPayloadBytes + measured->retainedPayloadBytes);
            physical = p::detail::SharedRecordAccess::physicalState(source);
            slice.emplace(std::move(*result));
        }

        const std::pair<std::u16string_view, std::int32_t> replacement[]{{u"x", 8}, {u"y", 8}};
        (void)admit(f.session, description(90, u"Beta", replacement));
        CHECK(f.session.peer().identity().generation() == generation + 1);
        CHECK(slice->snapshot().identity().generation() == generation);
    }

    REQUIRE(slice);
    CHECK(slice->records()[1].typedValues[0].raw == 7);
    retained = p::detail::SharedRecordAccess::retain(*slice, slice->records()[2]);
    REQUIRE(retained);
    CHECK(retained->sourceGeneration() == generation);
    slice.reset();
    CHECK(retained->schema()->records()[0].name == u"Alpha");
    CHECK(physical->used.load() == retained->residentBytes() + c::detail::RecordByteBudget::metadataAllocationBytes());
    std::thread release([payload = std::move(retained)]() mutable {
        payload.reset();
    });
    release.join();
    CHECK(physical->used.load() == c::detail::RecordByteBudget::metadataAllocationBytes());
}

TEST_CASE("source byte domains prepay both controls and share charges across tape epochs") {
    if (!sourceDomainsQualified())
        return;

    using Domains = c::detail::SourceByteDomains;
    using BlockError = c::detail::RecordBlockError;

    const auto fee = c::detail::RecordByteBudget::metadataAllocationBytes();
    REQUIRE(fee != 0);
    {
        AllocationTracking tracking;
        auto invalid = Domains::create(fee, fee - 1);

        CHECK_FALSE(invalid);
        CHECK(invalid.error() == BlockError::CAPACITY_EXCEEDED);
        CHECK(trackedRequests == 0);
    }

    auto domains = Domains::create(fee + 1000000, fee + 1);
    REQUIRE(domains);
    const auto &input = domains->input();
    const auto &output = domains->output();
    CHECK(input != output);
    CHECK(input->used.load() == fee);
    CHECK(output->used.load() == fee);
    {
        c::detail::RecordByteReservation one(output, 1);
        CHECK_FALSE(output->tryReserve(1));
        auto work = p::LiveWork{};
        work.operations = work.bytes = 10000000;
        p::LiveLimits limits{};
        limits.owners = 2;
        auto first = p::detail::TapeEventBridge::create(limits, work, domains->inputBudget());
        REQUIRE(first);
        const auto epochBytes = input->used.load() - fee;
        REQUIRE(epochBytes > 0);
        {
            auto second = p::detail::TapeEventBridge::create(limits, work, domains->inputBudget());
            REQUIRE(second);
            CHECK(input->used.load() == fee + 2 * epochBytes);
        }
        CHECK(input->used.load() == fee + epochBytes);
    }
    CHECK(input->used.load() == fee);
    CHECK(output->used.load() == fee);
}

TEST_CASE("elastic physical framing retries the precise suffix and diagnoses intrinsic overlap") {
    if (!sourceDomainsQualified())
        return;

    using Domains = c::detail::SourceByteDomains;
    using Fault = c::detail::RecordBlockError;
    constexpr std::size_t BODY = 100;
    constexpr std::size_t PREFIX = 2;
    constexpr std::size_t PAYLOAD = BODY - 1;
    const auto controls = c::detail::RecordByteBudget::metadataAllocationBytes();
    const auto exact = controls + 9 + PREFIX + BODY + PAYLOAD;
    std::array<std::byte, PREFIX + BODY> wire{};
    wire[0] = std::byte{0x80};
    wire[1] = std::byte{BODY};
    wire[2] = std::byte{10};

    for (const bool fits : {false, true}) {
        auto domains = Domains::create(fits ? exact : exact - 1, controls);
        REQUIRE(domains);
        p::detail::SourceFrameStorage storage(domains->input(), controls);
        auto reader = storage.reader({1000000, 1000009});
        auto prefix = storage.read(reader, std::span(wire).first(1));
        REQUIRE(prefix.feed.accepted == 1);
        REQUIRE_FALSE(prefix.pressure);
        REQUIRE(reader.storageBytes() == 9);

        auto debt = c::detail::RecordByteReservation(domains->input(), PAYLOAD + 1);
        auto busy = storage.read(reader, std::span(wire).subspan(1));
        REQUIRE(busy.feed.accepted == 1);
        REQUIRE(busy.pressure == Fault::WOULD_BLOCK);
        CHECK(reader.totalAccepted() == PREFIX);
        debt = {};

        auto next = storage.read(reader, std::span(wire).subspan(PREFIX));
        CHECK(next.feed.accepted == BODY);

        if (fits) {
            REQUIRE_FALSE(next.pressure);
            REQUIRE(next.feed.frame);
            CHECK(next.feed.frame->payload.size() == PAYLOAD);
            CHECK(next.feed.frame->startOffset == 0);
            CHECK(next.feed.frame->endOffset == wire.size());
            CHECK(reader.storageBytes() == 9);
            CHECK(domains->input()->used == controls + 9 + PAYLOAD);
            CHECK(domains->input()->peak == exact);
        } else {
            CHECK(next.pressure == Fault::CAPACITY_EXCEEDED);
            CHECK_FALSE(next.feed.frame);
            CHECK(reader.totalAccepted() == wire.size());
        }
    }
}

TEST_CASE("funded composer reserves actual output until last retained envelope even with input full") {
    if (!sourceDomainsQualified())
        return;

    using Credit = c::detail::RecordByteReservation;
    const auto metadata = c::detail::RecordByteBudget::metadataAllocationBytes();
    auto domains = c::detail::SourceByteDomains::create(metadata + 1, metadata + 10000);
    REQUIRE(domains);
    Credit fullInput(domains->input(), 1);
    auto empty = c::LocalSchema::create({}, {}, c::LocalProfile::BINARY_FIELDS_V1);
    REQUIRE(empty);
    auto origin = std::make_shared<const c::LocalSchema>(std::move(*empty));
    auto copy = origin->boundedCopy({});
    REQUIRE(copy);
    const auto &output = domains->output();
    p::detail::SourceWriterInputs inputs{{origin}, Credit(output, 0), Credit(output, 0), std::move(*copy), {}, output};
    p::SubscriptionWriterWork work{10000, 100000, 100000, 100000};
    p::SubscriptionWriterLimits limits{8192, 8201, 512, 1024, {8192, 1024}, 65536, 65536, 128};
    std::optional<p::PendingSubscriptionOutput> held;
    auto created = p::detail::SourceWriter::create(inputs, {}, limits, work, c::SubscriptionSelectorPolicy::EXACT_ONLY);
    REQUIRE(created);
    const auto fixed = output->used.load();
    REQUIRE(fixed > metadata);
    auto written = created->composer.describe({}, work);
    REQUIRE(written);
    const auto bytes = written->bytes().size();
    CHECK(bytes > 0);
    CHECK(output->used == fixed + bytes);
    CHECK(written->consume(bytes));
    CHECK(output->used == fixed + bytes);
    held.emplace(std::move(*written));
    {
        Credit rest(output, output->capacity - output->used);
        auto busy = created->composer.describe({}, work);
        REQUIRE_FALSE(busy);
        CHECK(busy.error() == p::SubscriptionWriterError::RESOURCE_LIMIT);
        CHECK(domains->input()->used == domains->input()->capacity);
    }
    created = std::unexpected(p::SubscriptionWriterError::RESOURCE_LIMIT);
    CHECK(output->used == fixed + bytes);
    held.reset();
    CHECK(output->used == metadata);
}

TEST_CASE("input-only tape bridge checks the actual control profile before work or allocation") {
    using Bridge = p::detail::TapeEventBridge;
    using State = c::detail::RecordByteState;
    const auto fee = c::detail::qualifiedRecordControlBytes<State>();
    c::detail::RecordByteBudget input(2 * 1024 * 1024);
    const auto bounds = limits();
    p::LiveWork empty{};
    auto emptyResult = Bridge::create(bounds, empty, input);
    REQUIRE_FALSE(emptyResult);
    CHECK(emptyResult.error() == (fee ? p::LiveError::WORK_LIMIT : p::LiveError::INVALID_CONFIGURATION));

    auto work = turn();

    if (fee) {
        input.state()->reserve(*fee);
        {
            auto live = Bridge::create(bounds, work, input);
            REQUIRE(live);
            CHECK(input.usedBytes() == *fee + Bridge::sourceEpochBytes());
        }
        CHECK(input.usedBytes() == *fee);
    } else {
        const auto before = work;
        auto actual = [&] {
            AllocationFault failFirstRequest(0);

            return Bridge::create(bounds, work, input);
        }();
        REQUIRE_FALSE(actual);
        CHECK(actual.error() == p::LiveError::INVALID_CONFIGURATION);
        CHECK(work.operations == before.operations);
        CHECK(work.bytes == before.bytes);
        CHECK(input.usedBytes() == 0);
    }

    auto legacyWork = turn();
    REQUIRE(Bridge::create(bounds, legacyWork));
}

TEST_CASE("funded OUTPUT distinguishes intrinsic, foreign and logical refusal at writer and pending allocations") {
    if (!sourceDomainsQualified())
        return;

    using Quota = p::detail::SourceWriter;
    using Failure = c::detail::RecordBlockError;
    using Credit = c::detail::RecordByteReservation;
    enum class Stage { BUDGET, BARE_DESCRIPTION, CONTROL, SESSION_DESCRIPTION };
    auto origin = std::make_shared<const c::LocalSchema>(schema());
    auto bounds = limits();
    const auto root = *c::detail::qualifiedRecordControlBytes<c::detail::RecordByteState>();
    constexpr std::size_t maximum = 2 * 1024 * 1024;
    std::size_t measuredPayload = 0;
    auto check = [&](Stage stage, std::size_t cap, bool fits, bool foreign, bool denyWrapper) {
        auto domains = c::detail::SourceByteDomains::create(maximum, cap);
        REQUIRE(domains);
        auto output = domains->output();
        auto work = turn();
        p::SubscriptionWriterWork composerWork{10000, 100000, 100000, 100000};
        auto original = p::detail::SourceWriterLayouts::fromSchema(*origin, output, root, composerWork);
        REQUIRE(original);
        auto copy = c::detail::copyFundedSchema(origin, bounds.context.schema, output, root + original->backing.size());
        REQUIRE(copy);
        p::detail::SourceWriterInputs inputs{
            {origin}, std::move(copy->backing), Credit(output, 0), std::move(copy->schema), {}, output};
        const p::SubscriptionWriterLimits writerLimits{8192, 8201, 512, 1024, {8192, 1024}, 65536, 65536, 128};
        const p::LayoutLimits layout{bounds.context.schema, 0, 0, 0, 0};
        auto cause = Failure::WRONG_CONTEXT;
        auto create = [&](const auto &layoutLimit) {
            return Quota::create(inputs, layoutLimit, writerLimits, composerWork,
                                 c::SubscriptionSelectorPolicy::EXACT_ONLY, original->backing.size(), &cause);
        };
        auto invalid = layout;
        invalid.schema.records = 0;
        REQUIRE_FALSE(create(invalid));
        CHECK(cause == Failure::WRONG_CONTEXT);
        Credit occupied(output, stage == Stage::BUDGET && foreign ? 1 : 0);
        auto writer = create(layout);

        if (stage == Stage::BUDGET && (!fits || foreign)) {
            REQUIRE_FALSE(writer);
            CHECK(cause == (foreign ? Failure::WOULD_BLOCK : Failure::CAPACITY_EXCEEDED));

            if (!foreign)
                return output->peak.load();

            occupied = {};
            cause = Failure::WRONG_CONTEXT;
            auto retried = create(layout);
            REQUIRE(retried);
            CHECK(cause == Failure::WRONG_CONTEXT);

            return output->peak.load();
        }

        REQUIRE(writer);

        if (stage == Stage::BUDGET)
            return output->peak.load();

        auto exercise = [&](auto &quota, auto operation, auto invalidOperation) {
            if (foreign) {
                occupied = Credit(output, denyWrapper ? measuredPayload : 1);
            }

            const auto before = output->used.load();

            cause = Failure::WRONG_CONTEXT;
            auto logical = quota.observe(cause, invalidOperation);
            REQUIRE_FALSE(logical);
            CHECK(cause == Failure::WRONG_CONTEXT);
            {
                auto pending = [&] {
                    if (fits && !foreign)
                        return quota.observe(cause, operation);

                    AllocationFault failFirstRequest(0);

                    return quota.observe(cause, operation);
                }();
                REQUIRE(pending.has_value() == (fits && !foreign));

                if (!pending)
                    CHECK(cause == (fits ? Failure::WOULD_BLOCK : Failure::CAPACITY_EXCEEDED));
                else {
                    CHECK(cause == Failure::WRONG_CONTEXT);

                    if (cap == maximum)
                        measuredPayload = pending->bytes().size();
                }
            }

            CHECK(output->used.load() == before);

            if (foreign) {
                occupied = {};
                cause = Failure::WRONG_CONTEXT;
                auto retried = quota.observe(cause, operation);
                CHECK(retried.has_value() == fits);
                CHECK(cause == (fits ? Failure::WRONG_CONTEXT : Failure::CAPACITY_EXCEEDED));
            }
        };

        if (stage == Stage::BARE_DESCRIPTION) {
            auto *quota = Quota::outputQuota(writer->composer);
            REQUIRE(quota);
            exercise(
                *quota,
                [&] {
                    return writer->composer.describe({}, composerWork);
                },
                [&] {
                    auto empty = p::SubscriptionWriterWork{};

                    return writer->composer.describe({}, empty);
                });
        } else {
            p::detail::SourceSession source{*domains, *writer, maximum, 8192, root, original->backing.size()};
            auto live = source.create(bounds, work);
            REQUIRE(live);
            auto *quota = p::detail::SourceSession::outputQuota(*live);
            REQUIRE(quota);
            auto compose = [&](p::LiveWork &credits) {
                return stage == Stage::CONTROL ? live->composeHeartbeat({.hasPayload = false}, credits)
                                               : live->describe({}, credits);
            };

            if (cap == maximum) {
                const auto baseline = output->used.load();

                for (std::size_t ordinal : {0U, 1U}) {
                    auto failed = [&] {
                        AllocationFault fail(ordinal);

                        return quota->observe(cause, [&] {
                            return compose(work);
                        });
                    }();
                    REQUIRE_FALSE(failed);
                    CHECK(failed.error() == p::LiveError::ALLOCATION_FAILURE);
                    CHECK(cause == Failure::WRONG_CONTEXT);
                    CHECK(output->used.load() == baseline);
                }

                auto measured = turn();
                const auto initialBytes = measured.bytes;
                REQUIRE(compose(measured));
                const auto consumed = initialBytes - measured.bytes;
                REQUIRE(consumed > 0);
                auto late = turn();
                late.bytes = consumed - 1;
                auto failed = quota->observe(cause, [&] {
                    return compose(late);
                });
                REQUIRE_FALSE(failed);
                CHECK(failed.error() == p::LiveError::WORK_LIMIT);
                CHECK(cause == Failure::WRONG_CONTEXT);
                CHECK(output->used.load() == baseline);
            }

            exercise(
                *quota,
                [&] {
                    return compose(work);
                },
                [&] {
                    auto empty = turn();
                    empty.bytes = 0;

                    return compose(empty);
                });
        }

        return output->peak.load();
    };

    for (auto stage : {Stage::BUDGET, Stage::BARE_DESCRIPTION, Stage::CONTROL, Stage::SESSION_DESCRIPTION}) {
        const auto exact = check(stage, maximum, true, false, false);
        CHECK(check(stage, exact, true, false, false) == exact);
        (void)check(stage, exact - 1, false, false, false);
        (void)check(stage, exact, true, true, false);

        if (stage == Stage::CONTROL || stage == Stage::SESSION_DESCRIPTION) {
            REQUIRE(measuredPayload > 0);
            (void)check(stage, exact, true, true, true);
            (void)check(stage, exact - 1, false, true, true);
        }
    }
}

TEST_CASE("funded live INPUT shares a physical root while detached origin follows its native session") {
    if (!sourceDomainsQualified())
        return;

    using Credit = c::detail::RecordByteReservation;
    auto bounds = limits();
    const auto control = c::detail::RecordByteBudget::metadataAllocationBytes();
    auto domains = c::detail::SourceByteDomains::create(4 * 1024 * 1024, 2 * 1024 * 1024);
    REQUIRE(domains);
    auto origin = std::make_shared<const c::LocalSchema>(schema());

    auto prepare = [&](std::size_t cap, std::optional<std::size_t> ordinal = {}, std::size_t outputBody = 8192) {
        auto copy = c::detail::copyFundedSchema(origin, bounds.context.schema, domains->output(), control);
        REQUIRE(copy);
        p::detail::SourceWriterInputs inputs{
            {origin}, std::move(copy->backing), Credit(domains->output(), 0), std::move(copy->schema),
            {},       domains->output()};
        p::SubscriptionWriterWork work{10000, 100000, 100000, 100000};
        auto writer = p::detail::SourceWriter::create(inputs, {bounds.context.schema, 0, 0, 0, 0},
                                                      {8192, 8201, 512, 1024, {8192, 1024}, 65536, 65536, 128}, work,
                                                      c::SubscriptionSelectorPolicy::EXACT_ONLY);
        REQUIRE(writer);
        auto liveWork = turn();
        p::detail::SourceSession funded{*domains, *writer, cap, outputBody, control};

        if (ordinal) {
            AllocationFault injection(*ordinal);

            return funded.create(bounds, liveWork);
        }

        return funded.create(bounds, liveWork);
    };
    auto build = [&](std::size_t cap = 1048576) {
        auto session = prepare(cap);
        REQUIRE(session);

        return std::move(*session);
    };

    const std::pair<std::u16string_view, std::int32_t> fields[]{{u"x", 8}};
    const auto declare = description(90, u"Alpha", fields);
    std::vector<std::byte> body;
    const std::int64_t values[]{42};

    for (int index = 0; index != 72; ++index)
        record(body, 90, u"A", values);

    const auto message = frame(15, body);
    enum class Focus { CREATION, CAP, DECODE_FAULTS, IDENTITY, OUTPUT_BODY, CONTROL_PROVENANCE };
    auto focus = Focus::IDENTITY;
    SUBCASE("strict creation has no outstanding source debt after each failed allocation ordinal") {
        focus = Focus::CREATION;
    }
    SUBCASE("exact marginal CONTROL and DATA budgets include all new owners") {
        focus = Focus::CAP;
    }
    SUBCASE("failed control or DATA allocation publishes no partial frame or changed snapshot") {
        focus = Focus::DECODE_FAULTS;
    }
    SUBCASE("a real detached batch keeps its native identity through replacement, restart, and final weak release") {
    }

    SUBCASE("output frameBytes counts message identity and payload, with the prefix paid separately") {
        focus = Focus::OUTPUT_BODY;
    }

    SUBCASE("a DESCRIPTIONS event and a heartbeat retain native provenance after source close") {
        focus = Focus::CONTROL_PROVENANCE;
    }

    if (focus == Focus::CONTROL_PROVENANCE) {
        using Factory = c::detail::FundedSchemaFactory;
        auto weak = Factory::weakIdentity(*origin);
        const auto key = Factory::identityKey(*origin);
        const auto bytes = Factory::identityBytes(*origin);
        std::array<std::optional<p::LiveEvent>, 2> retained;
        {
            auto native = build();
            (void)admit(native, ready());
            retained[0].emplace(admit(native, declare));
            retained[1].emplace(admit(native, frame(0, {})));
        }
        origin.reset();

        for (auto &event : retained) {
            REQUIRE_FALSE(weak.expired());
            source_provenance_test::check(retained, key, bytes);
            event.reset();
        }

        CHECK(weak.expired());

        return;
    }

    if (focus == Focus::OUTPUT_BODY) {
        auto source = prepare(1048576, {}, 1);
        REQUIRE(source);
        auto work = turn();
        auto beat = source->composeHeartbeat({.hasPayload = false}, work);
        REQUIRE(beat);
        CHECK(beat->pendingBytes().size() == 2);
        auto oversize = source->composeHeartbeat({}, work);
        REQUIRE_FALSE(oversize);
        CHECK(oversize.error() == Error::RESOURCE_LIMIT);
        auto description = source->describe({}, work);
        REQUIRE(description);
        CHECK(description->pendingBytes().size() == 2);

        return;
    }

    if (focus == Focus::CREATION) {
        const auto fixedInput = domains->input()->used.load();
        const auto fixedOutput = domains->output()->used.load();
        bool done = false;

        for (std::size_t ordinal = 0; ordinal < 128 && !done; ++ordinal) {
            auto candidate = prepare(1048576, ordinal);
            done = candidate.has_value();

            if (!done) {
                CHECK(candidate.error() == Error::ALLOCATION_FAILURE);
                CHECK(domains->input()->used == fixedInput);
                CHECK(domains->output()->used == fixedOutput);
            }
        }

        REQUIRE(done);

        return;
    }

    if (focus == Focus::CAP) {
        std::size_t controlBytes = 0, dataBytes = 0;
        {
            auto measured = build();
            auto old = measured.peer();
            const auto initial = domains->input()->used.load();
            {
                auto event = admit(measured, ready());
                controlBytes = domains->input()->used.load() - initial;
            }
            (void)admit(measured, declare);
            const auto peer = domains->input()->used.load();
            auto event = admit(measured, message);
            dataBytes = domains->input()->used.load() - peer;
        }
        REQUIRE(dataBytes > controlBytes);

        for (const bool data : {false, true}) {
            for (std::size_t missing : {0U, 1U}) {
                auto test = build((data ? dataBytes : controlBytes) - missing);

                if (data) {
                    (void)admit(test, ready());
                    (void)admit(test, declare);
                }

                auto work = turn();
                auto result = test.feed(data ? message : ready(), work);
                INFO("data=", data, " controlBytes=", controlBytes, " dataBytes=", dataBytes, " missing=", missing);
                CHECK(result.event.has_value() == (missing == 0));

                if (missing) {
                    CHECK(test.diagnostic().error == Error::RESOURCE_LIMIT);
                    CHECK_FALSE(p::detail::SourceSession::retryInput(test));
                }
            }
        }

        return;
    }

    if (focus == Focus::DECODE_FAULTS) {
        for (const bool data : {false, true}) {
            const auto wire = data ? message : ready();
            bool success = false;

            for (std::size_t ordinal = 0; ordinal < 512 && !success; ++ordinal) {
                auto test = build();

                if (data) {
                    (void)admit(test, ready());
                    (void)admit(test, declare);
                }

                auto old = test.peer().identity();
                auto work = turn();
                auto result = [&] {
                    AllocationFault injection(ordinal);

                    return test.feed(wire, work);
                }();
                success = result.event.has_value();

                if (!success) {
                    CHECK(test.diagnostic().error == Error::ALLOCATION_FAILURE);
                    CHECK(test.peer().identity().matches(old));
                    CHECK(test.inputStatistics().dataRecords.value == 0);
                }
            }

            REQUIRE(success);
            CHECK(domains->input()->used == control);
        }

        return;
    }

    auto eventFrom = [&](p::LiveSession &session) {
        auto event = admit(session, message);
        REQUIRE(event.records().size() == 72);
        CHECK(p::detail::SharedRecordAccess::physicalState(event) == domains->input());

        return p::detail::SharedRecordAccess::retain(event, event.records().front());
    };

    auto session = build();
    (void)admit(session, ready());
    (void)admit(session, declare);
    auto first = eventFrom(session);
    const auto firstOrigin = first->sourceOrigin();
    const auto firstGeneration = first->sourceGeneration();
    (void)admit(session, declare);
    auto refreshed = eventFrom(session);
    CHECK(refreshed->sourceOrigin() == firstOrigin);
    CHECK(refreshed->sourceGeneration() > firstGeneration);
    CHECK(first->sourceGeneration() == firstGeneration);

    auto another = build();
    (void)admit(another, ready());
    (void)admit(another, declare);
    auto second = eventFrom(another);
    CHECK(second->sourceOrigin() != firstOrigin);
    CHECK(second->sourceGeneration() == firstGeneration);
    CHECK(first->symbol() == u"A");
    CHECK(first->schema() == second->schema());
    {
        auto &bank = *domains->input();
        const auto baseline = bank.used.load();
        bank.peak.store(baseline);
        {
            auto measured = admit(another, message);
            REQUIRE(measured.records().size() == 72);
        }
        REQUIRE(bank.used.load() == baseline);
        const auto need = bank.peak.load() - baseline;
        std::size_t batchBytes = 0;
        p::detail::SharedRecordAccess::visitRetainedBacking(*second, &batchBytes, [](void *target, const auto &edge) {
            if (edge.kind == p::detail::RetainedBacking::Kind::BATCH)
                *static_cast<std::size_t *>(target) = edge.bytes;
        });
        REQUIRE(need > batchBytes);
        std::weak_ptr<const c::detail::SharedRecordPayload> weak(second);
        Credit blocked(domains->input(), bank.capacity - baseline - (need - batchBytes));
        const auto before = another.inputStatistics();
        std::size_t consumed = 0;
        auto attempt = [&] {
            auto credits = turn();
            auto result = another.feed(std::span(message).subspan(consumed), credits);
            consumed += result.accepted;

            return result;
        };
        REQUIRE_FALSE(attempt().event);
        REQUIRE(p::detail::SourceSession::retryInput(another));
        second.reset();
        REQUIRE(weak.expired());
        REQUIRE_FALSE(attempt().event);
        REQUIRE(p::detail::SourceSession::retryInput(another));
        weak.reset();
        auto completed = attempt();
        REQUIRE(completed.event);
        CHECK(consumed == message.size());
        CHECK(completed.event->records().size() == 72);
        CHECK(another.inputStatistics().messages.value == before.messages.value + 1);
        CHECK(another.inputStatistics().dataRecords.value == before.dataRecords.value + 72);
    }
    {
        Credit occupy(domains->input(), domains->input()->capacity - domains->input()->used);
        auto work = turn();
        const auto start = domains->output()->used.load();
        std::size_t exact = 0;
        {
            auto heartbeat = another.composeHeartbeat({false, {}, {}, {}, {}}, work);
            REQUIRE(heartbeat);
            CHECK(heartbeat->bytes().size() == 2);
            exact = domains->output()->used.load() - start;
            CHECK(exact < 8192);
        }

        for (std::size_t missing : {0U, 1U}) {
            Credit otherOutput(domains->output(), domains->output()->capacity - start - exact + missing);
            auto nextWork = turn();
            auto candidate = another.composeHeartbeat({false, {}, {}, {}, {}}, nextWork);
            CHECK(candidate.has_value() == (missing == 0));

            if (!candidate)
                CHECK(candidate.error() == Error::RESOURCE_LIMIT);
        }
    }
}

TEST_CASE("whole and detached retained backing graphs agree with physical live requests after source close") {
    using Edge = p::detail::RetainedBacking;

    struct Cut {
        std::array<Edge, 32> edges{};
        std::size_t count = 0;

        static void append(void *context, const Edge &edge) {
            auto &cut = *static_cast<Cut *>(context);

            for (std::size_t i = 0; i != cut.count; ++i) {
                if (cut.edges[i].kind == edge.kind && cut.edges[i].identity == edge.identity) {
                    if (cut.edges[i].bytes != edge.bytes)
                        throw std::logic_error("inconsistent ownership edge");

                    return;
                }
            }

            cut.edges.at(cut.count++) = edge;
        }

        std::size_t bytes() const {
            std::size_t total = 0;

            for (std::size_t i = 0; i != count; ++i)
                total += edges[i].bytes;

            return total;
        }

        bool has(Edge::Kind kind) const {
            return std::any_of(edges.begin(), edges.begin() + static_cast<std::ptrdiff_t>(count),
                               [kind](const Edge &edge) {
                                   return edge.kind == kind;
                               });
        }
    };

    bool empty = false;
    SUBCASE("nonempty receive also exposes the precise detached graph") {
    }
    SUBCASE("empty receive owns both a batch and a catalog without row aliases") {
        empty = true;
    }
    std::optional<p::LiveEvent> held;
    std::shared_ptr<const c::detail::SharedRecordPayload> alias;
    std::shared_ptr<c::detail::RecordByteState> physical;
    {
        auto f = fixture();
        (void)admit(f.session, ready());
        const std::pair<std::u16string_view, std::int32_t> fields[]{{u"x", 8}};
        (void)admit(f.session, description(90, u"Alpha", fields));
        std::vector<std::byte> body;

        if (!empty) {
            const std::int64_t value[]{7};
            record(body, 90, u"ABC", value);
        }

        auto event = admit(f.session, frame(15, body));
        physical = p::detail::SharedRecordAccess::physicalState(event);

        if (!empty)
            alias = p::detail::SharedRecordAccess::retain(event, event.records().front());

        held.emplace(std::move(event));
        Cut moved;
        p::detail::SharedRecordAccess::visitRetainedBacking(event, &moved, Cut::append);
        CHECK(moved.count == 0);
    }
    Cut whole;
    {
        AllocationFault failAny(0);
        p::detail::SharedRecordAccess::visitRetainedBacking(*held, &whole, Cut::append);
    }
    CHECK(whole.has(Edge::Kind::EVENT));
    CHECK(whole.has(Edge::Kind::BATCH));
    CHECK(whole.has(Edge::Kind::CATALOG));
    CHECK(whole.bytes() == physical->used.load());
    held.reset();

    if (alias) {
        Cut detached;
        {
            AllocationFault failAny(0);
            p::detail::SharedRecordAccess::visitRetainedBacking(*alias, &detached, Cut::append);
        }
        CHECK_FALSE(detached.has(Edge::Kind::EVENT));
        CHECK(detached.has(Edge::Kind::BATCH));
        CHECK(detached.has(Edge::Kind::CATALOG));
        CHECK(detached.bytes() == physical->used.load());
    }
}

TEST_CASE("the source cannot reuse event object bytes while its deallocator still owns the allocation") {
    auto f = fixture();
    std::optional<p::LiveEvent> held(admit(f.session, ready()));
    auto physical = p::detail::SharedRecordAccess::physicalState(*held);
    REQUIRE(physical);
    deleting = {};
    deleting.domain = physical.get();
    p::detail::SharedRecordAccess::visitRetainedBacking(*held, &deleting, [](void *ctx, const auto &part) {
        if (part.kind == p::detail::RetainedBacking::Kind::EVENT)
            static_cast<DeleteObservation *>(ctx)->owner = part.identity;
    });
    REQUIRE(deleting.owner != nullptr);
    held.reset();
    const auto observed = std::exchange(deleting, {});
    REQUIRE(observed.owner == nullptr);
    CHECK(observed.bytes > 0);
    CHECK(observed.outstanding == physical->used.load() + observed.bytes);
}

TEST_CASE("two WHOLE_RETAINED bindings expose their independent catalogs and one shared schema identity") {
    if (!sourceDomainsQualified())
        return;

    namespace d = c::detail;
    using Edge = p::detail::RetainedBacking;
    using Access = p::detail::SharedRecordAccess;
    d::RecordByteBudget physical(1024 * 1024);
    const auto domainBytes = *d::qualifiedRecordControlBytes<d::RecordByteState>();
    std::array<std::shared_ptr<const d::SharedRecordPayload>, 2> owners;
    std::weak_ptr<const void> identity;
    std::size_t identityBytes = 0;
    {
        const c::LocalRecord declaration{0, u"Test", false, {{8}}, {{u"value", 0}}};
        auto origin =
            c::LocalSchema::create(std::span(&declaration, 1), {1, 1, 1, 16, 32}, c::LocalProfile::BINARY_FIELDS_V1);
        REQUIRE(origin);
        identity = d::FundedSchemaFactory::weakIdentity(*origin);
        identityBytes = d::FundedSchemaFactory::identityBytes(*origin);
        const std::array fields{c::FieldValueView{c::SerialFieldType::COMPACT_INT, 17, {}, {}}};
        const std::array input{d::RecordBlockInput{origin->recordContext(0), u"ABC", fields, {}}};

        for (auto &owner : owners) {
            auto copy = *origin;
            auto binding = d::RecordBlockBinding::create(std::move(copy), {}, physical);
            REQUIRE(binding);
            auto batch = d::SharedRecordBlock::copy(*binding, input, physical);
            REQUIRE(batch);
            owner =
                d::SharedRecordPayload::row(std::static_pointer_cast<const d::SharedRecordPayload::Batch>(*batch), 0);
        }
    }
    auto retained = [&] {
        using Edges = std::array<Edge, 8>;
        Edges shared{};
        auto insert = [](void *ctx, const Edge &part) {
            auto &edges = *static_cast<Edges *>(ctx);

            for (auto &registered : edges) {
                if (!registered.identity) {
                    registered = part;

                    return;
                }

                if (registered.identity == part.identity && registered.kind == part.kind) {
                    if (registered.bytes != part.bytes)
                        throw std::logic_error("inconsistent shared backing size");

                    return;
                }
            }

            throw std::logic_error("unexpected backing count");
        };

        for (const auto &owner : owners)
            if (owner)
                Access::visitRetainedBacking(*owner, &shared, insert);

        std::size_t size = 0;

        for (const auto &part : shared)
            size += part.bytes;

        return size;
    };
    CHECK_FALSE(identity.expired());
    CHECK(retained() == domainBytes + physical.usedBytes() - identityBytes);
    owners[0].reset();
    CHECK_FALSE(identity.expired());
    CHECK(retained() == domainBytes + physical.usedBytes());
    owners[1].reset();
    CHECK(identity.expired());
    CHECK(retained() == 0);
    CHECK(physical.usedBytes() == 0);
}

TEST_CASE("source OUTPUT keeps both SDK blueprint and epoch copy with exact separate declaration fees") {
    if (!sourceDomainsQualified())
        return;

    using Layouts = p::detail::SourceWriterLayouts;
    using Failure = p::detail::SourceLayoutError;
    const c::LocalRecord row{0,
                             u"Long.Record.Name",
                             false,
                             {{8}, {8}},
                             {{u"Original.Field.Wire.Name", 0}, {u"Alias", 0}, {u"Second.Field.Wire.Name", 1}}};
    auto local = c::LocalSchema::create(std::span(&row, 1), {1, 2, 3, 64, 256}, c::LocalProfile::BINARY_FIELDS_V1);
    REQUIRE(local);
    const auto fee = *c::detail::qualifiedRecordControlBytes<c::detail::RecordByteState>();
    auto witness = c::detail::SourceByteDomains::create(fee, fee + 65536);
    REQUIRE(witness);
    auto credits = [] {
        return p::SubscriptionWriterWork{1024, 10000, 10000, 10000};
    };
    auto w = credits();
    auto first = [&] {
        AllocationTracking tracking;

        return Layouts::fromSchema(*local, witness->output(), fee, w);
    }();
    REQUIRE(first);
    const auto size = first->backing.size();
    REQUIRE(size > 0);
    CHECK(trackedBytes == size);
    auto pinned = std::make_shared<c::LocalSchema>(*local);
    auto pricing = credits();
    auto plan = [&] {
        AllocationTracking tracking;

        return Layouts::planFromSchema(pinned, pricing);
    }();
    REQUIRE(plan);
    CHECK(trackedRequests == 0);
    CHECK(plan->bytes() == size);
    const auto quoted = pricing;

    {
        auto approved = [&] {
            AllocationTracking tracking;

            return Layouts::fromSchema(*plan, witness->output(), fee, pricing);
        }();
        REQUIRE(approved);
        CHECK(approved->backing.size() == size);
        CHECK(approved->records.front().fields.front().wireName == row.lookups.front().name);
        CHECK(trackedBytes == 2 * size);
        CHECK(pricing.operations + 1 == w.operations);
        CHECK(pricing.visits == w.visits);
        CHECK(pricing.textUnits == w.textUnits);
        CHECK(quoted.visits > pricing.visits);
    }

    // A mutable alias replacing the object between quote and construction invalidates the plan.
    auto replacement = c::LocalSchema::create({}, {1, 2, 3, 64, 256}, c::LocalProfile::BINARY_FIELDS_V1);
    REQUIRE(replacement);
    *pinned = std::move(*replacement);
    const auto invalid = Layouts::fromSchema(*plan, witness->output(), fee, pricing);
    REQUIRE_FALSE(invalid);
    CHECK(invalid.error() == Failure::INVALID_LAYOUT);
    REQUIRE(first->records[0].fields.size() == 2);
    CHECK(first->records[0].fields[0].wireName == row.lookups[0].name);

    for (std::size_t missing : {0U, 1U}) {
        auto exact = c::detail::SourceByteDomains::create(fee, fee + 2 * size - missing);
        REQUIRE(exact);
        REQUIRE(exact->input()->used == exact->input()->capacity);
        auto work = credits();
        auto blueprint = Layouts::fromSchema(*local, exact->output(), fee, work);
        REQUIRE(blueprint);
        auto copied = Layouts::copy(blueprint->records, exact->output(), fee + size, work);
        REQUIRE(copied.has_value() == (missing == 0));

        if (copied) {
            CHECK(copied->records[0].fields[0].wireName == row.lookups[0].name);
            CHECK(exact->output()->used == exact->output()->capacity);
        } else {
            CHECK(copied.error() == Failure::OVERSIZED);
            CHECK(exact->output()->used == fee + size);
        }
    }

    for (const bool epoch : {false, true}) {
        bool accepted = false;

        for (std::size_t n = 0; n < 64 && !accepted; ++n) {
            auto work = credits();
            const auto retained = witness->output()->used.load();
            auto attempt = [&] {
                AllocationFault injected(n);

                return epoch ? Layouts::copy(first->records, witness->output(), fee + size, work)
                             : Layouts::fromSchema(*local, witness->output(), fee, work);
            }();
            accepted = attempt.has_value();

            if (!accepted) {
                CHECK(attempt.error() == Failure::ALLOCATION_FAILURE);
                CHECK(witness->output()->used.load() == retained);
            }
        }

        REQUIRE(accepted);
    }
}
