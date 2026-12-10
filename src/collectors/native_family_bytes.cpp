// Copyright (c) 2026 ttldtor.
// SPDX-License-Identifier: BSL-1.0
#include "native_family_bytes.hpp"

#include "../core/funded_record_array.hpp"
#include "../core/qualified_record_control.hpp"
#include "../protocol/shared_record_access.hpp"

#include <functional>
#include <mutex>

namespace org::ttldtor::qdcxx::collectors::detail {
namespace {
using Backing = protocol::detail::RetainedBacking;
using Credit = core::detail::RecordByteReservation;
using Error = core::detail::RecordBlockError;

void debit(std::size_t &remaining, std::size_t amount) {
    if (amount > remaining) {
        throw NativeFrameWorkLimit{};
    }

    remaining -= amount;
}

bool payloadPart(const Backing &edge) noexcept {
    return edge.kind == Backing::Kind::EVENT || edge.kind == Backing::Kind::BATCH;
}

bool before(const Backing &a, const Backing &b) noexcept {
    return a.kind == b.kind ? std::less<const void *>{}(a.identity, b.identity) : a.kind < b.kind;
}

/** Walk distinct physical identities without constructing a speculative table. Repeated frame rows reuse the same
 * passes; work scales with the number of distinct owners times the input edge count. */
template <class Visit>
void distinctEdges(const protocol::LiveEvent *event, const protocol::LiveIdentity *epoch,
                   const NativeFamilyCatalog *catalog, std::size_t &visits, Visit &&visit) {
    struct Selection {
        Backing edge;
        bool frame = false;
        bool epoch = false;
    };

    std::optional<Backing> previous;

    for (;;) {
        std::optional<Selection> next;
        bool readingEpoch = false;
        auto consider = [&](const Backing &part) {
            debit(visits, 1);

            if (!part.identity) {
                throw Error::INVALID_RECORD;
            }

            if (previous && !before(*previous, part)) {
                return;
            }

            if (!next || before(part, next->edge)) {
                next = Selection{part};
            }

            if (!before(next->edge, part)) {
                if (next->edge.bytes != part.bytes) {
                    throw Error::INVALID_RECORD;
                }

                (readingEpoch ? next->epoch : next->frame) = true;
            }
        };
        const auto callback = [](void *ctx, const Backing &part) {
            (*static_cast<decltype(consider) *>(ctx))(part);
        };

        if (event) {
            protocol::detail::SharedRecordAccess::visitRetainedBacking(*event, &consider, callback);
        }

        if (epoch) {
            readingEpoch = true;
            protocol::detail::SharedRecordAccess::visitRetainedBacking(*epoch, &consider, callback);
        }

        if (catalog) {
            readingEpoch = true;
            protocol::detail::SharedRecordAccess::visitRetainedBacking(catalog->origin, catalog->input.get(), &consider,
                                                                       callback);
        }

        if (!next) {
            return;
        }

        visit(next->edge, next->frame, next->epoch);
        previous = next->edge;
    }
}

/** One billed physical owner; only borrowed identity and detached reservations live here. */
struct Part {
    Backing backing{};
    std::size_t pins = 0;
    bool local = false; ///< Scratch under the book mutex for the current generation minimum.
    Part *next = nullptr;
    Part **link = nullptr;
    Credit resident;
    Credit payload;
};

/** Destroy physical bookkeeping before refunding the node and its last source edge. */
void dispose(Part *node) noexcept {
    auto resident = std::move(node->resident);
    auto payload = std::move(node->payload);
    delete node;
}
} // namespace

struct NativeFramePin::State {
    std::shared_ptr<NativeFrameBook> book;
    Credit metadata;
    std::unique_ptr<Part *[]> edges;
    std::size_t count = 0;
    const void *generation = nullptr;
    State *next = nullptr;
    State **link = nullptr;
};

/** Serializes only pure billing metadata. No frame destruction or application callback runs under this mutex. */
class NativeFrameBook {
    friend class NativeFramePin;
    using Pin = NativeFramePin::State;
    const std::shared_ptr<core::detail::RecordByteState> index_, resident_, payload_;
    std::mutex mutex_;
    Part *parts_ = nullptr;
    Pin *pins_ = nullptr;

    Part *find(const Backing &edge, std::size_t &visits) const {
        for (auto *part = parts_; part; part = part->next) {
            debit(visits, 1);

            if (part->backing.kind == edge.kind && part->backing.identity == edge.identity) {
                if (part->backing.bytes != edge.bytes) {
                    throw Error::INVALID_RECORD;
                }

                return part;
            }
        }

        return nullptr;
    }

    struct Minimum {
        std::size_t resident;
        std::size_t payload = 0;
    };

    Minimum markGeneration(const void *generation, std::size_t &visits) {
        using core::detail::recordByteSum;
        constexpr auto control = core::detail::qualifiedRecordControlBytes<NativeFrameBook>();

        if (!control) {
            throw Error::INVALID_RANGE;
        }

        Minimum minimum{*control};

        if (!generation) {
            return minimum;
        }

        for (auto *part = parts_; part; part = part->next) {
            debit(visits, 1);
            part->local = false;
        }

        for (auto *pin = pins_; pin; pin = pin->next) {
            debit(visits, 1);

            if (pin->generation != generation) {
                continue;
            }

            minimum.resident = recordByteSum(minimum.resident, pin->metadata.size());
            debit(visits, pin->count);

            for (std::size_t i = 0; i < pin->count; ++i) {
                auto *part = pin->edges[i];

                if (!part->local) {
                    minimum.resident = recordByteSum(minimum.resident, part->resident.size());
                    minimum.payload = recordByteSum(minimum.payload, part->payload.size());
                    part->local = true;
                }
            }
        }

        return minimum;
    }

    public:
    NativeFrameBook(std::shared_ptr<core::detail::RecordByteState> index,
                    std::shared_ptr<core::detail::RecordByteState> resident,
                    std::shared_ptr<core::detail::RecordByteState> payload)
        : index_(std::move(index)), resident_(std::move(resident)), payload_(std::move(payload)) {
    }

    bool matches(const NativeCollectorDomains &domains) const noexcept {
        const auto same = [](const auto &a, const auto &b) {
            return a.get() == b.get() && !a.owner_before(b) && !b.owner_before(a);
        };

        return same(index_, domains.index) && same(resident_, domains.resident) && same(payload_, domains.payload);
    }

    std::size_t minimumResident(const void *generation, std::size_t &visits) {
        std::lock_guard guard(mutex_);

        return markGeneration(generation, visits).resident;
    }

    NativeSourcePins prepare(const NativeCollectorDomains &domains, const void *generation, std::size_t fixed,
                             std::size_t axisBytes, Credit &axes, const protocol::LiveEvent *event,
                             const protocol::LiveIdentity *epoch, const NativeFamilyCatalog *catalog,
                             std::size_t &visits, std::size_t &workBytes,
                             std::optional<std::size_t> minimumAxisBytes = std::nullopt,
                             bool frameOwnGeneration = false) {
        using core::detail::recordByteSum;

        struct Candidate {
            std::size_t count = 0;
            std::size_t array = 0;
            std::size_t metadata = 0;
            std::unique_ptr<Pin> pin;
        };

        std::unique_lock guard(mutex_);
        Candidate frame, identity;
        std::size_t resident = axisBytes, payload = 0, newParts = 0;
        auto minimum = markGeneration(generation, visits);
        minimum.resident = recordByteSum(recordByteSum(minimum.resident, fixed), minimumAxisBytes.value_or(axisBytes));

        distinctEdges(event, epoch, catalog, visits, [&](const Backing &edge, bool inFrame, bool inEpoch) {
            auto *part = find(edge, visits);
            const auto full = recordByteSum(sizeof(Part), edge.bytes);
            const auto data = payloadPart(edge) ? edge.bytes : 0;

            if (inFrame) {
                frame.count = recordByteSum(frame.count, 1);
            }

            if (inEpoch) {
                identity.count = recordByteSum(identity.count, 1);
            }

            if (!part) {
                resident = recordByteSum(resident, full);
                payload = recordByteSum(payload, data);
                newParts = recordByteSum(newParts, sizeof(Part));
            }

            if (!part || !part->local) {
                minimum.resident = recordByteSum(minimum.resident, full);
                minimum.payload = recordByteSum(minimum.payload, data);
            }
        });

        for (auto *candidate : {&frame, &identity}) {
            if (candidate->count) {
                candidate->array = core::detail::recordArrayBytes<Part *>(candidate->count);
                candidate->metadata = recordByteSum(sizeof(Pin), candidate->array);
                minimum.resident = recordByteSum(minimum.resident, candidate->metadata);
                resident = recordByteSum(resident, candidate->metadata);
                debit(workBytes, candidate->metadata);
            }
        }

        if (minimum.resident > domains.resident->capacity || minimum.payload > domains.payload->capacity) {
            throw Error::CAPACITY_EXCEEDED;
        }

        debit(workBytes, newParts);
        Credit total(domains.resident, resident);
        Credit data(domains.payload, payload);

        for (auto *candidate : {&frame, &identity}) {
            if (candidate->count) {
                candidate->pin = std::make_unique<Pin>();
                candidate->pin->book = domains.frames;
                candidate->pin->generation =
                    frameOwnGeneration && candidate == &frame ? candidate->pin.get() : generation;
                candidate->pin->edges = core::detail::prepaidRecordArray<Part *>(candidate->count, candidate->array);
            }
        }

        Part *unpublished = nullptr;
        try {
            distinctEdges(event, epoch, catalog, visits, [&](const Backing &edge, bool inFrame, bool inEpoch) {
                auto *part = find(edge, visits);

                if (!part) {
                    part = new Part;
                    part->backing = edge;
                    part->next = unpublished;
                    unpublished = part;
                }

                if (inFrame) {
                    frame.pin->edges[frame.pin->count++] = part;
                }

                if (inEpoch) {
                    identity.pin->edges[identity.pin->count++] = part;
                }
            });
        } catch (...) {
            while (unpublished) {
                auto *next = unpublished->next;
                delete unpublished;
                unpublished = next;
            }

            throw;
        }

        // Commit both pins as one transaction. Each backing is paid once even if both owners keep it.
        while (unpublished) {
            auto *part = unpublished;
            unpublished = part->next;
            part->resident = std::move(*total.split(sizeof(Part) + part->backing.bytes));

            if (payloadPart(part->backing)) {
                part->payload = std::move(*data.split(part->backing.bytes));
            }

            part->next = parts_;
            part->link = &parts_;

            if (parts_) {
                parts_->link = &part->next;
            }

            parts_ = part;
        }

        for (auto *candidate : {&frame, &identity}) {
            if (!candidate->pin) {
                continue;
            }

            auto *pin = candidate->pin.get();
            pin->metadata = std::move(*total.split(candidate->metadata));

            for (std::size_t i = 0; i < pin->count; ++i) {
                ++pin->edges[i]->pins;
            }

            pin->link = &pins_;
            pin->next = pins_;

            if (pins_) {
                pins_->link = &pin->next;
            }

            pins_ = pin;
        }

        NativeSourcePins result;
        result.frame.state_ = std::move(frame.pin);
        result.epoch.state_ = std::move(identity.pin);
        axes = std::move(total);

        return result;
    }
};

std::size_t nativeEpochBackingBytes(const protocol::LiveIdentity &epoch, std::size_t &visits) {
    std::size_t bytes = 0;
    distinctEdges(nullptr, &epoch, nullptr, visits, [&](const Backing &edge, bool, bool) {
        bytes = core::detail::recordByteSum(bytes, edge.bytes);
    });

    return bytes;
}

std::size_t nativeFramePayloadBytes(const protocol::LiveEvent &event, std::size_t &visits) {
    std::size_t bytes = 0;
    distinctEdges(&event, nullptr, nullptr, visits, [&](const Backing &edge, bool, bool) {
        if (payloadPart(edge)) {
            bytes = core::detail::recordByteSum(bytes, edge.bytes);
        }
    });

    return bytes;
}

NativeFramePin::NativeFramePin() noexcept = default;
NativeFramePin::NativeFramePin(NativeFramePin &&other) noexcept = default;

NativeFramePin &NativeFramePin::operator=(NativeFramePin &&other) noexcept {
    if (this != &other) {
        release(nullptr);
        state_ = std::move(other.state_);
    }

    return *this;
}

NativeFramePin::~NativeFramePin() {
    release(nullptr);
}

std::size_t NativeFramePin::edges() const noexcept {
    return state_ ? state_->count : 0;
}

void NativeFramePin::release(std::optional<protocol::LiveEvent> *event) noexcept {
    retire(event, [](void *owner) noexcept {
        static_cast<std::optional<protocol::LiveEvent> *>(owner)->reset();
    });
}

void NativeFramePin::releaseSchema(std::shared_ptr<const core::LocalSchema> &schema) noexcept {
    retire(&schema, [](void *owner) noexcept {
        static_cast<std::shared_ptr<const core::LocalSchema> *>(owner)->reset();
    });
}

void NativeFramePin::adoptGeneration(const void *generation) noexcept {
    if (state_) {
        std::lock_guard guard(state_->book->mutex_);
        state_->generation = generation;
    }
}

void NativeFramePin::releaseIdentity(protocol::LiveIdentity &identity) noexcept {
    retire(&identity, [](void *owner) noexcept {
        *static_cast<protocol::LiveIdentity *>(owner) = {};
    });
}

void NativeFramePin::retire(void *owner, void (*reset)(void *) noexcept) noexcept {
    Part *retired = nullptr;

    if (state_) {
        std::lock_guard guard(state_->book->mutex_);
        *state_->link = state_->next;

        if (state_->next) {
            state_->next->link = state_->link;
        }

        for (std::size_t i = 0; i < state_->count; ++i) {
            auto *part = state_->edges[i];

            if (--part->pins == 0) {
                *part->link = part->next;

                if (part->next) {
                    part->next->link = part->link;
                }

                part->next = retired;
                retired = part;
            }
        }
    }

    if (owner) {
        reset(owner);
    }

    if (state_) {
        auto metadata = std::move(state_->metadata);
        state_.reset();
    }

    while (retired) {
        auto *next = retired->next;
        dispose(retired);
        retired = next;
    }
}

std::optional<std::size_t> nativeFrameBookBytes() noexcept {
    return core::detail::qualifiedRecordControlBytes<NativeFrameBook>();
}

NativeCollectorDomains makeNativeCollectorDomains(std::shared_ptr<core::detail::RecordByteState> index,
                                                  std::shared_ptr<core::detail::RecordByteState> resident,
                                                  std::shared_ptr<core::detail::RecordByteState> payload) {
    constexpr auto control = core::detail::qualifiedRecordControlBytes<NativeFrameBook>();

    if (!control || !index || !resident || !payload || index == resident || index == payload || resident == payload) {
        throw Error::INVALID_RANGE;
    }

    Credit grant(resident, *control);
    auto paid = grant.transferToAllocator(*control);
    auto book = std::allocate_shared<NativeFrameBook>(
        core::detail::RecordBlockAllocator<NativeFrameBook>{*paid, false, true}, index, resident, payload);

    return {std::move(index), std::move(resident), std::move(payload), std::move(book)};
}

bool validNativeCollectorDomains(const NativeCollectorDomains &domains) noexcept {
    return domains.frames && domains.frames->matches(domains);
}

std::size_t nativeSourceMinimum(const NativeCollectorDomains &domains, const void *generation, std::size_t &visits) {
    return domains.frames->minimumResident(generation, visits);
}

NativeFramePin pinNativeCatalog(const NativeCollectorDomains &domains, const void *temporaryGeneration,
                                const NativeFamilyCatalog &catalog, std::size_t fixedBytes, Credit &fixed,
                                std::size_t &visits, std::size_t &workBytes) {
    if (!validNativeCollectorDomains(domains) || !temporaryGeneration || !catalog.input || !catalog.origin.schema ||
        !catalog.origin.wrapperKey || !catalog.origin.wrapperBytes || !catalog.origin.registryBytes ||
        (catalog.origin.identityBytes != 0) != (catalog.origin.identityKey != nullptr)) {
        throw Error::INVALID_RANGE;
    }

    auto pins = domains.frames->prepare(domains, temporaryGeneration, 0, fixedBytes, fixed, nullptr, nullptr, &catalog,
                                        visits, workBytes);

    return std::move(pins.epoch);
}

NativeSourcePins pinNativeSource(const NativeCollectorDomains &domains, const void *generation, std::size_t fixed,
                                 std::size_t axisBytes, Credit &axes, const protocol::LiveEvent *event,
                                 const protocol::LiveIdentity *epoch, std::size_t &visits, std::size_t &workBytes) {
    if (!validNativeCollectorDomains(domains) || !generation) {
        throw Error::INVALID_RANGE;
    }

    return domains.frames->prepare(domains, generation, fixed, axisBytes, axes, event, epoch, nullptr, visits,
                                   workBytes);
}

NativeSourcePins pinNativeStreamSource(const NativeCollectorDomains &domains, const void *generation, std::size_t fixed,
                                       std::size_t axisBytes, std::size_t minimumAxisBytes, Credit &axes,
                                       const protocol::LiveEvent &event, const protocol::LiveIdentity *epoch,
                                       std::size_t &visits, std::size_t &workBytes) {
    if (!validNativeCollectorDomains(domains) || !generation) {
        throw Error::INVALID_RANGE;
    }

    return domains.frames->prepare(domains, generation, fixed, axisBytes, axes, &event, epoch, nullptr, visits,
                                   workBytes, minimumAxisBytes, true);
}

} // namespace org::ttldtor::qdcxx::collectors::detail
