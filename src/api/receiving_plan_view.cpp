// Copyright (c) 2026 ttldtor.
// SPDX-License-Identifier: BSL-1.0
#include "receiving_plan_view.hpp"

#include "receiving_byte_catalog.hpp"

#include <algorithm>
#include <cassert>
#include <exception>

namespace org::ttldtor::qdcxx::api::detail {
ReceivingPlanView::ReceivingPlanView(const ReceivingEventPlan &plan) noexcept
    : bindingIndices(std::span(plan.bindingIndices).first(std::min(plan.bindingCount, plan.bindingIndices.size()))),
      bindingCount(plan.bindingCount), limits(plan.limits), work(plan.work), projectionWork(plan.projectionWork) {
}

ReceivingPlanView::ReceivingPlanView(const SelectedReceivingPlan &plan) noexcept
    : catalog_(plan.catalog), selection_(plan.selection), bindingCount(plan.count), limits(plan.limits),
      work(plan.openWork), projectionWork(plan.rowWork) {
}

std::size_t ReceivingPlanView::resolveIndex(std::span<const std::size_t> legacy, const ByteReceivingCatalog *catalog,
                                            EventSelection selection, std::size_t position) noexcept {
    if (!catalog) {
        assert(position < legacy.size());

        return legacy[position];
    }

    for (std::size_t kind = 0; kind < catalog->ranges.size(); ++kind) {
        if (!(static_cast<unsigned>(selection) & (1U << kind)))
            continue;

        const auto range = catalog->ranges[kind];

        if (position < range.count)
            return range.begin + position;

        position -= range.count;
    }

    // A validated selection cannot expose a position outside its complete ranges.
    std::terminate();
}
} // namespace org::ttldtor::qdcxx::api::detail
