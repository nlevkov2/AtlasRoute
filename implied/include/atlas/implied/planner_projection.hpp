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
//   * TARGET_EXPOSURE parents (LAB_EQUITY_DIRECT_V1): every member of an exact compiled
//     conversion is projected with progress/exposure per bundle = catalog amount per
//     contract times q in the parent basis (LAB:SP500:NANO: ES 100, MES 10, NES 1), and
//     ordered by side-adjusted cash value per unit of progress. A named-target parent
//     must use the target's own catalog basis or an exact conversion containing it;
//     any other basis is refused UNIT_MISMATCH rather than mislabelled.
//   * `best_per_target` / `best_per_construction`: ordinals selecting one best action per
//     (target, side) or per construction identity, for a core that keys one candidate per
//     target, or one per construction (direct, recipe 7 depth one, 7-with-47 depth two).
//   * `withdrawn_actions`: canonical identities that were executable in a previous
//     snapshot and are not in the current one, so a consumer that treats every current
//     view as evidence of capacity can retract rows explicitly.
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

// Construction identity of a projected action: a DEEP_CL_DEPTH2_V1 row shares its outer
// recipe ID with the depth-one recipe row but differs in depth and component chain.
struct ConstructionKey {
  InstrumentId target;
  Side side = Side::buy;
  contracts::OpportunityKind kind = contracts::OpportunityKind::direct;
  std::optional<RecipeId> recipe;
  std::uint32_t composition_depth = 1;
  ComposedRecipes composed;
  bool operator==(const ConstructionKey &other) const noexcept;
};
ConstructionKey construction_key(const OpportunityRecord &record);

// Ordinals into `inputs.actions` of the first (best, since projected actions are
// best-first) action for each distinct (target, side), in action order.
std::vector<std::uint32_t> best_per_target(const PlanningMarketInputs &inputs);
// Ordinals of the best action for each distinct construction key, in action order.
std::vector<std::uint32_t> best_per_construction(const PlanningMarketInputs &inputs);

// One action identity that stopped being offered between two snapshots.
struct WithdrawnAction {
  ContentHash key; // canonical_key of the withdrawn row
  ConstructionKey construction;
};
// Eligible executable rows of `previous` whose canonical identity has no eligible
// executable row in `current` (vanished, became ineligible, or changed economics). The
// caller keeps `previous` (an owned snapshot copy); off the hot path, O(n log n).
std::vector<WithdrawnAction> withdrawn_actions(const PlantSnapshot &previous,
                                               const PlantSnapshot &current);

} // namespace atlas::implied
