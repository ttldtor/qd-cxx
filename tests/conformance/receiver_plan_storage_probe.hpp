// Copyright (c) 2026 ttldtor.
// SPDX-License-Identifier: BSL-1.0
#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <optional>

namespace allocation_probe {
/** Allocation-free live-request trace for a single producer call in this test executable. */
struct LiveRequests {
    struct Request {
        void *address{};
        std::size_t bytes{};
    };

    std::array<Request, 128> active{};
    std::size_t used = 0;
    std::size_t peak = 0;
    bool overflow = false;

    void allocated(void *address, std::size_t bytes) noexcept {
        for (auto &slot : active) {
            if (!slot.address) {
                slot = {address, bytes};
                used += bytes;
                peak = std::max(peak, used);

                return;
            }
        }

        overflow = true;
    }

    void freed(void *address) noexcept {
        for (auto &slot : active) {
            if (address && slot.address == address) {
                used -= slot.bytes;
                slot = {};

                return;
            }
        }
    }
};

inline thread_local LiveRequests *liveRequests = nullptr;

/** Allocation-free trace and ordinal fault for one synchronous native registration. */
struct PlanRequests {
    struct Request {
        std::size_t bytes;
        std::size_t liveBefore;
        void *address{};
    };

    std::array<Request, 128> calls{};
    LiveRequests live;
    std::size_t count = 0;
    std::optional<std::size_t> failAt;
    bool overflow = false;
};

inline thread_local PlanRequests *planRequests = nullptr;

struct PlanRequestScope {
    explicit PlanRequestScope(PlanRequests &trace) {
        planRequests = &trace;
        liveRequests = &trace.live;
    }

    ~PlanRequestScope() {
        liveRequests = nullptr;
        planRequests = nullptr;
    }
};

struct PlanReleaseProbe {
    const std::atomic<std::size_t> &used;
    void *routes;
    void *adapter;
    std::optional<std::size_t> atRouteDelete;
    std::optional<std::size_t> atAdapterDelete;
};

inline thread_local PlanReleaseProbe *planRelease = nullptr;

struct PlanReleaseScope {
    explicit PlanReleaseScope(PlanReleaseProbe &probe) {
        planRelease = &probe;
    }

    ~PlanReleaseScope() {
        planRelease = nullptr;
    }
};

} // namespace allocation_probe
