// Parent-bound planner projection and core portfolio revalidation
// (ticker-plant spec §§4.4, 6.5, 7.2, 8.4, 10.1, 10.4).
//
// Purpose and responsibilities
//   * `project_for_parent`: from one immutable plant snapshot and an immutable core
//     parent context, build owned `PlanningMarketInputs`: only admitted, eligible,
//     non-analytical actions on the exact named target/side; per-bundle progress and
//     exposure in the parent basis; exact per-bundle price friction (ceiling-rounded into
//     `CandidateView.predicted_friction` with the exact value kept in the companion);
//     residual-after-holds resources at the stamped hold revision; at most `choice_limit`
//     actions with best-price-per-mode preservation and explicit PLANNER_CHOICE_LIMIT.
//   * `revalidate`: core-only check of an entire selected portfolio against current
//     gates, lineage, holds, component modes and raw quantities. An unchanged-version
//     fast path and exact newer-view re-evaluation give the same feasibility answer.
//
// Ownership and boundaries
//   The projection is a bounded owned copy; the worker never reads back into the plant
//   or receiver. Neither function authorizes, reserves, spends a grant or mutates any
//   reservation: core/risk remain the sole authorizers (§10.1, §10.2).
#pragma once
#include <atlas/implied/ticker_plant.hpp>

namespace atlas::implied {

// Build planner-facing market inputs for one parent (spec `project_for_parent`).
Result<PlanningMarketInputs, Reason>
project_for_parent(TickerPlant &plant, const PlantSnapshot &snapshot, const ParentContext &context);

// Revalidate one selected portfolio at the current core cut (spec `revalidate`).
RevalidationOutcome revalidate(TickerPlant &plant, const PlanningMarketInputs &submitted,
                               std::span<const contracts::SelectedAction> selected);

// Exact per-bundle price friction of one record against a reference vector (§6.5):
// sum_l signed_lots[l]*multiplier[l]*(price[l]-Pref[l]) over target leaves, or the proved
// proportional scalar sign*q*K*(Q-Qref) when no leaf vector exists. nullopt if a reference
// price is missing or arithmetic overflows.
std::optional<ExactSettlement> price_friction(const CompiledUniverse &universe,
                                              const OpportunityRecord &record,
                                              std::span<const AllocatedPrice> references);

// Build the shared BookViewRef for a dependency stamp (side-specific knowledge).
contracts::BookViewRef view_ref(const CompiledUniverse &universe, const SourceStamp &stamp);

// Canonical identity of a record's economics (excludes capacity and view versions).
ContentHash canonical_key(const OpportunityRecord &record);

} // namespace atlas::implied
