// Copyright (c) 2026 ttldtor.
// SPDX-License-Identifier: BSL-1.0
#pragma once

#include "event_selection.hpp"
#include "qd/client/subscription_receiver.hpp"

#include <memory>
#include <ranges>
#include <span>

namespace org::ttldtor::qdcxx::api::detail {
struct ReceivingEventPlan;
struct ByteReceivingCatalog;
class SelectedReceivingPlan;

/** Selection metadata for one synchronous worker operation. Byte selections retain their catalog;
 * legacy indices borrow the caller's immutable ReceivingProfile through that operation.
 */
class ReceivingPlanView {
    std::shared_ptr<const ByteReceivingCatalog> catalog_;
    EventSelection selection_{};

    /** Resolve one selected position without allocating an index array.
     * @param legacy Borrowed legacy indices, used only when catalog is absent.
     * @param catalog Immutable dynamic catalog, or null for a legacy selection.
     * @param selection Selected business kinds within the dynamic catalog.
     * @param position Position strictly below the selected binding count.
     * @return Global catalog binding index at the selected position.
     */
    static std::size_t resolveIndex(std::span<const std::size_t> legacy, const ByteReceivingCatalog *catalog,
                                    EventSelection selection, std::size_t position) noexcept;

    public:
    std::span<const std::size_t> bindingIndices;   ///< Legacy-only contiguous indices; dynamic plans use indices().
    std::size_t bindingCount;                      ///< Complete selected binding count.
    client::ReceiverLimits limits;                 ///< Existing receiver plan storage limits.
    client::ReceiverWork work;                     ///< Preparation work for this selection.
    client::ReceiverProjectionWork projectionWork; ///< Projection work for one indivisible row group.

    /** Borrow a validated legacy plan while its containing profile remains alive.
     * @param plan Immutable legacy selection and its fixed index backing.
     */
    ReceivingPlanView(const ReceivingEventPlan &plan) noexcept;

    ReceivingPlanView(const ReceivingEventPlan &&) = delete;

    ReceivingPlanView(const ReceivingPlanView &) noexcept = default;
    ReceivingPlanView &operator=(const ReceivingPlanView &) noexcept = default;

    /** Retain an existing paid dynamic catalog without copying its bindings or schema.
     * @param plan Complete selection over that catalog.
     */
    explicit ReceivingPlanView(const SelectedReceivingPlan &plan) noexcept;

    /** @param position Position strictly below bindingCount.
     * @return Global binding index in the retained or borrowed catalog.
     */
    [[nodiscard]] std::size_t bindingIndex(std::size_t position) const noexcept {
        return resolveIndex(bindingIndices, catalog_.get(), selection_, position);
    }

    /** @return Lazy selected indices; byte ranges retain the catalog through iteration.
     * Legacy ranges continue to borrow their containing profile.
     */
    [[nodiscard]] auto indices() const {
        return std::views::iota(std::size_t{}, bindingCount) |
               std::views::transform(
                   [legacy = bindingIndices, catalog = catalog_, selection = selection_](auto position) {
                       return resolveIndex(legacy, catalog.get(), selection, position);
                   });
    }
};
} // namespace org::ttldtor::qdcxx::api::detail
