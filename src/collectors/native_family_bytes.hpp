// Copyright (c) 2026 ttldtor.
// SPDX-License-Identifier: BSL-1.0
#pragma once

#include "../core/funded_schema_copy.hpp"
#include "qd/protocol/live_session.hpp"

#include <memory>
#include <optional>

namespace org::ttldtor::qdcxx::collectors::detail {

class NativeFrameBook;
class NativeFramePin;

/** Complete prepaid immutable schema receipt and its creating input root. The aliases share actual backing. */
struct NativeFamilyCatalog {
    core::detail::FundedSchemaOrigin origin;
    std::shared_ptr<core::detail::RecordByteState> input;
};

/** The three distinct grants and the shared physical identity index for one receiving family. */
struct NativeCollectorDomains {
    std::shared_ptr<core::detail::RecordByteState> index;    ///< Mux and all local desired indexes.
    std::shared_ptr<core::detail::RecordByteState> resident; ///< Collector backing, including retained data.
    std::shared_ptr<core::detail::RecordByteState> payload;  ///< Nested retained data cap.
    std::shared_ptr<NativeFrameBook> frames; ///< Unique identity table shared across this lane's generations.
};

/** An internal turn exhausted its charged visits/bytes before publishing a frame pin. */
struct NativeFrameWorkLimit {};

/** One frame's unique roots in the family's retained graph. No entry owns a session or application callable. */
class NativeFramePin {
    struct State;
    std::unique_ptr<State> state_;
    friend class NativeFrameBook;
    void retire(void *owner, void (*reset)(void *) noexcept) noexcept;

    public:
    NativeFramePin() noexcept;
    NativeFramePin(NativeFramePin &&other) noexcept;
    NativeFramePin &operator=(NativeFramePin &&other) noexcept;
    ~NativeFramePin();

    /** Unregister physical identities, release this serialized event, then refund actual backing. */
    void release(std::optional<protocol::LiveEvent> *event) noexcept;

    /** Release the pure epoch token after unregistering identities and before refunding them. */
    void releaseIdentity(protocol::LiveIdentity &identity) noexcept;

    /** Replace the temporary factory identity while publishing its already paid control. */
    void adoptGeneration(const void *generation) noexcept;

    /** Release the immutable schema before refunding its metadata. */
    void releaseSchema(std::shared_ptr<const core::LocalSchema> &schema) noexcept;

    /** Number of distinct edges to visit when this frame retires. */
    [[nodiscard]] std::size_t edges() const noexcept;
};

/** Qualified immutable request for the retained backing table, available before allocating any lane controls. */
[[nodiscard]] std::optional<std::size_t> nativeFrameBookBytes() noexcept;

/** Create the detached identity table using the caller's existing domains. It has no independent byte cap. */
[[nodiscard]] NativeCollectorDomains makeNativeCollectorDomains(std::shared_ptr<core::detail::RecordByteState> index,
                                                                std::shared_ptr<core::detail::RecordByteState> resident,
                                                                std::shared_ptr<core::detail::RecordByteState> payload);

/** Inspect the mandatory book control and already pinned backing for the same generation. */
[[nodiscard]] std::size_t nativeSourceMinimum(const NativeCollectorDomains &domains, const void *generation,
                                              std::size_t &visits);

/** Sum the distinct metadata actually owned by an epoch lease, including its backing control. */
[[nodiscard]] std::size_t nativeEpochBackingBytes(const protocol::LiveIdentity &epoch, std::size_t &visits);

/** Sum the actual distinct nested payload of this event alone, without a reservation or a temporary container. */
[[nodiscard]] std::size_t nativeFramePayloadBytes(const protocol::LiveEvent &event, std::size_t &visits);

/** Validate the identity book against all three caller-owned funds. */
[[nodiscard]] bool validNativeCollectorDomains(const NativeCollectorDomains &domains) noexcept;

/** Frame and epoch pins prepared atomically from their distinct physical backing. */
struct NativeSourcePins {
    NativeFramePin frame;
    NativeFramePin epoch;
};

/** Admit the shared initial schema and all fixed factory bytes before constructing collector backing. */
[[nodiscard]] NativeFramePin pinNativeCatalog(const NativeCollectorDomains &domains, const void *temporaryGeneration,
                                              const NativeFamilyCatalog &catalog, std::size_t fixedBytes,
                                              core::detail::RecordByteReservation &fixed, std::size_t &visits,
                                              std::size_t &workBytes);

/** Admit a retained event and/or a first epoch. Both borrow inputs and leave the published state intact on failure. */
[[nodiscard]] NativeSourcePins pinNativeSource(const NativeCollectorDomains &domains, const void *generation,
                                               std::size_t fixed, std::size_t axisBytes,
                                               core::detail::RecordByteReservation &axes,
                                               const protocol::LiveEvent *event, const protocol::LiveIdentity *epoch,
                                               std::size_t &visits, std::size_t &workBytes);

/** Admit a STREAM frame against its cold minimum while existing FIFO backing remains retryable occupancy.
 * @param domains Persistent lane funds and shared physical identity book.
 * @param generation Permanent collector identity owning its catalog and epoch pins.
 * @param fixed Permanent collector object backing, excluding drainable FIFO arrays.
 * @param axisBytes Actual replacement-array allocation peak admitted alongside the existing arrays.
 * @param minimumAxisBytes Array backing needed by this incoming frame in an otherwise drained FIFO.
 * @param axes Receives the actual replacement-array grant, released after physical deletion.
 * @param event Complete borrowed incoming event; ownership is unchanged on failure.
 * @param epoch First selected source identity, or null when already pinned.
 * @param visits Remaining graph work.
 * @param workBytes Remaining metadata allocation work.
 * @return Pins; each frame uses its own stable heap control as its drainable generation identity.
 */
[[nodiscard]] NativeSourcePins
pinNativeStreamSource(const NativeCollectorDomains &domains, const void *generation, std::size_t fixed,
                      std::size_t axisBytes, std::size_t minimumAxisBytes, core::detail::RecordByteReservation &axes,
                      const protocol::LiveEvent &event, const protocol::LiveIdentity *epoch, std::size_t &visits,
                      std::size_t &workBytes);
} // namespace org::ttldtor::qdcxx::collectors::detail
