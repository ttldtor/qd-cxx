// Copyright (c) 2026 ttldtor.
// SPDX-License-Identifier: BSL-1.0
#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <vector>

namespace org::ttldtor::qdcxx::test {

/** Payload result for a complete frame of the selected type, interpreted by the test which owns the script. */
enum class TcpPeerPayloadMatch { KEEP_READING, MATCH, INVALID };

/** One finite TCP exchange, with exact bytes or an explicit frame-type read boundary, closed before the next. */
struct TcpPeerScript {
    std::vector<std::byte> initialBytes;        ///< Bytes written immediately after accept.
    std::vector<std::byte> expectedClientBytes; ///< Exact expected prefix; empty disables comparison.
    std::size_t clientBytesToRead{};   ///< Read count if no expected prefix was supplied; otherwise zero or its size.
    std::vector<std::byte> replyBytes; ///< Bytes written after the requested prefix was received.
    bool waitForControllerClose{};     ///< Hold the connection until allowClose(index), stop, or deadline.
    bool waitForControllerReply{};     ///< Gate reply bytes until allowReply(index), stop, or deadline.
    std::optional<std::int32_t> readThroughMessage; ///< Alternative bounded capture through one complete frame type.
    bool waitForClientClose = false; ///< Capture until client EOF/reset, without creating a server peer-end race.
    bool finishWrites = false;       ///< Send FIN after the response; pair with waitForClientClose to drain input.
    std::vector<std::vector<std::byte>> stagedBytes;
    ///< At most 16 complete owned segments, each held until its numbered controller permit.
    TcpPeerPayloadMatch (*matchPayload)(std::span<const std::byte>) = nullptr; ///< Optional complete-frame matcher.
};

/** Finite resource limits validated before a native listener is created. */
struct TcpPeerConfig {
    std::vector<TcpPeerScript> sessions;                 ///< One through three sequential connections sharing one port.
    std::size_t maximumBytesPerSession{4 * 1024 * 1024}; ///< Sum of supplied and captured bytes, at most 4 MiB.
    std::chrono::milliseconds lifetime{10000}; ///< Whole helper lifetime from startup, greater than zero, at most 60 s.
};

/** Terminal helper errors; nativeCode contains only the corresponding numeric socket error. */
enum class TcpPeerError { NONE, INVALID_CONFIG, STARTUP, SOCKET, TIMEOUT, PEER_CLOSED, MISMATCH, INTERNAL };

/** Thread-safe copied observations; optional framing stop does not interpret subscription/business payload. */
struct TcpPeerSessionSnapshot {
    std::vector<std::byte> received;   ///< Bounded received prefix retained for test-side comparisons.
    std::size_t initialBytesWritten{}; ///< Successfully sent initial byte count.
    std::size_t replyBytesWritten{};   ///< Successfully sent reply byte count.
    std::size_t stagedBytesWritten{};  ///< Aggregate bytes actually sent across controller-permitted segments.
    bool accepted{};                   ///< A connection was accepted for this script.
    bool matched{};                    ///< Exact expected prefix matched, or an unverified requested prefix was read.
    int clientCloseCode{}; ///< Actual reset code when explicitly waiting for client termination; zero for EOF.
    bool completed{};      ///< The whole script completed and its connection closed.
};

/** Copied numeric status and bounded fixture bytes. */
struct TcpPeerSnapshot {
    std::uint16_t port{};                         ///< Bound IPv4 loopback port; zero on failed startup.
    std::vector<TcpPeerSessionSnapshot> sessions; ///< Exactly the configured number after validation.
    TcpPeerError error{TcpPeerError::NONE};       ///< First terminal error, unaffected by later stop.
    int nativeCode{};                             ///< Native socket code, or zero for non-socket failures.
    bool finished{};                              ///< Worker exited, successfully, with error, or after stop.
};

/** Test-only native loopback listener with one owned worker and finite polling.
 * Construction binds synchronously; scripts never call production code. Configuration is owned.
 * Allocation failures may throw. Destruction stops and joins the worker before releasing Winsock.
 * Controller methods may overlap the worker; stop/destruction require a single controller thread.
 */
class OwnedTcpPeer {
    public:
    /** Start one listener and worker, or retain a typed startup error in snapshot().
     * @param config Owned byte scripts and finite budgets.
     */
    explicit OwnedTcpPeer(TcpPeerConfig config);
    /** Stop and join only this helper's worker, closing only its sockets. */
    ~OwnedTcpPeer();
    OwnedTcpPeer(const OwnedTcpPeer &) = delete;
    OwnedTcpPeer &operator=(const OwnedTcpPeer &) = delete;

    /** Read the stable listener port.
     * @return Ephemeral loopback port, or zero on failed startup.
     */
    [[nodiscard]] std::uint16_t port() const;
    /** Copy synchronized progress and bounded captured fixture bytes.
     * @return Snapshot independent of subsequent worker activity.
     */
    [[nodiscard]] TcpPeerSnapshot snapshot() const;
    /** Permit reply transmission after the application's exact readiness condition.
     * @param index Zero-based session index; out-of-range indices have no effect.
     */
    void allowReply(std::size_t index);
    /** Permit the first count staged segments. Earlier permits are never revoked.
     * @param index Zero-based session index; out-of-range indices have no effect.
     * @param count Number of sequential segments allowed to start, at most the configured count.
     */
    void allowStages(std::size_t index, std::size_t count);
    /** Permit the designated script to close after its writes and reads finish.
     * @param index Zero-based session index; out-of-range indices have no effect.
     */
    void allowClose(std::size_t index);
    /** Request cancellation and join; accept/read/write/gates use finite 10 ms polling intervals. */
    void stop();

    private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace org::ttldtor::qdcxx::test
