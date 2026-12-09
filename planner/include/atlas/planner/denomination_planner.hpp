// DenominationPlanner: bounded exact contract-denomination planner (master spec §8.6).
//
// Purpose and responsibilities
//   * Implements atlas::execution::PlannerPort for one immutable PlanningJob released by
//     the core. It enumerates legal integer bundle counts x[a] over at most twelve frozen
//     CandidateViews (for example ES/MES/NES direct candidates that deliver 100/10/1
//     atoms of the LAB:SP500:NANO exposure basis) and returns the lexicographically best
//     plan: (1) maximum delivered progress not exceeding the grant's remaining authority,
//     (2) minimum comparable friction at equal progress, (3) fewer children, (4) larger
//     bundle counts on lower action ordinals. The order is total, so the answer does not
//     depend on enumeration order.
//   * Hard constraints, all checked exactly: candidate maximum_bundles; grant remainder
//     (amount - consumed - returned); AGGREGATE primitive-resource capacity summed over
//     every selected action (a shared source is never double counted, and duplicated
//     resource rows in the job never add capacity); quantity-domain consistency per
//     resource; opaque-origin component exclusion (mirrors the core proposal gate);
//     static catalog price guards; scenario risk rows carried in the job, evaluated with
//     the independent-fill interval envelope.
//   * Friction is exact Money: per-bundle predicted_friction (signed price deviation from
//     the admission reference times multiplier, produced by the candidate owner) times
//     bundles, plus the ledger's exact cumulative fee F(q) of each child's native quantity
//     q = bundles x target_quantum under the action's catalog fee policy. Fees use native
//     contracts, never bundle counts. No floating point is used anywhere.
//   * Work is counted in nodes (action screening, seeds and depth-first search nodes) and
//     limited by job.budget.nodes (the core copies RuntimePolicyV1::search_nodes there).
//     `cancelled` is read every 64 counted nodes. Status is honest: an exhausted search
//     over the stated universe is OPTIMAL/INFEASIBLE_IN_STATED_UNIVERSE; a node budget
//     cut or a choice-limit truncation returns FEASIBLE_BUDGET_LIMIT with a validated
//     incumbent or NO_FEASIBLE_FOUND_WITHIN_BUDGET without one; cancellation returns
//     STALE_INPUT with no selection.
//
// Ownership and boundaries
//   Planner workstream. The result is advisory: the core proposal gate recomputes every
//   quantity, capacity, guard and progress amount before finance reserves anything. The
//   planner owns no scheduler (grants come from the core's ReleaseScheduler), no ledger,
//   no reservation and no clock. Thread/role: choose() runs on the planning worker over a
//   copied job; the planner object is immutable after construction and may be shared.
//
// Units
//   Progress: exact Rational in the grant's basis. Friction/fees: Money (fixed 10^-8
//   coefficient) in one currency per job; actions in another currency are excluded.
//   Native quantities: integer steps in each instrument's own quantity domain.
//
// Explicit exclusions (fail closed / not modelled)
//   No fractional ETF or fund proxy (job.proxy_modes is ignored and never selected), no
//   options or FX economics, no adaptive VWAP, no depth-prefix multi-level costs beyond
//   what separate candidates express, and no cash/margin or single-factor stress check:
//   those require existing commitments the job does not carry and remain the financial
//   port's authoritative reservation decision.
#pragma once
#include <atlas/core/catalog.hpp>
#include <atlas/execution/planner_port.hpp>
#include <optional>
#include <string>
#include <vector>

namespace atlas::planner {
namespace c = atlas::contracts;

// Catalog economics the planner needs for one tradable instrument.
struct InstrumentEconomics {
  InstrumentId instrument;
  // The instrument's catalog fee policy; its id must equal CandidateView::fee_policy.
  FeePolicy fee;
  // Catalog QuantitySpec::step: contract units per native quantity step (fee basis).
  Rational quantity_step;
  // Static catalog admission guards as OrderLimit coefficients at the instrument's price
  // scale. A buy limit above buy_guard or a sell limit below sell_guard is excluded.
  std::optional<std::int64_t> buy_guard, sell_guard;
};

struct DenominationPlannerConfig {
  // Fee/guard bindings; an action whose target/fee policy has no binding is excluded.
  std::vector<InstrumentEconomics> instruments;
  // Exposure bases used to map CandidateView::delivered_exposure onto scenario risk row
  // factors. Only consulted when a job carries scenario_risk rows.
  std::vector<ExposureBasis> bases;
  // Node budget used when a job carries job.budget.nodes == 0 (spec initial budget).
  std::uint64_t default_node_budget = 10000;
  // Maximum native action choices searched (spec §8.6 and the core's wave_children).
  std::uint32_t max_actions = 12;
  // Number of best distinct plans retained for decision observability.
  std::uint32_t retained_alternatives = 8;
};

// Why an action took no part in the search (or what bound limited it).
struct ActionNote {
  std::uint32_t ordinal{};
  std::string code;
  std::int64_t upper_bundles{};
};

// One complete evaluated plan, for decision projections and audit.
struct PlanAlternative {
  std::vector<c::SelectedAction> selected;
  Rational progress;
  Money friction;
};

// The PlanningResult plus the planner's own explanation of the stated universe.
struct PlanDiagnostics {
  c::PlanningResult result;
  // One note per job action: "SEARCHED" or the exclusion reason.
  std::vector<ActionNote> actions;
  // Best distinct plans in objective order (the chosen plan first when one exists).
  std::vector<PlanAlternative> alternatives;
  // Job inputs deliberately not evaluated by this planner (finance stays authoritative).
  std::vector<std::string> deferred;
};

// Build InstrumentEconomics for `instrument` from immutable catalog definitions.
// Fails with a stable code when the instrument or its fee policy is absent or a guard is
// not representable at the instrument's price scale.
Result<InstrumentEconomics, std::string> economics_from_catalog(const CatalogData &catalog,
                                                                const InstrumentId &instrument);

class DenominationPlanner final : public execution::PlannerPort {
public:
  // Own an immutable configuration; no I/O, clock or randomness is captured.
  explicit DenominationPlanner(DenominationPlannerConfig config);
  // PlannerPort: bounded pure choice over one job; equals plan(job, cancelled).result.
  c::PlanningResult choose(const c::PlanningJob &job,
                           const std::atomic<bool> &cancelled) const override;
  // Same calculation, also returning per-action notes and retained alternatives.
  PlanDiagnostics plan(const c::PlanningJob &job, const std::atomic<bool> &cancelled) const;

private:
  DenominationPlannerConfig config_;
};
} // namespace atlas::planner
