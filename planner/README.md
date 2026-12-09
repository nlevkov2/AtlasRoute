# Denomination planner (`atlas::planner`)

`DenominationPlanner` is a pure, deterministic, node-bounded implementation of
`atlas::execution::PlannerPort` (`execution/include/atlas/execution/planner_port.hpp`).
It covers master spec §8.6 (exact denominations and the common planner) for the demo:
it picks legal contract-denomination alternatives, such as ES/MES/NES delivering
100/10/1 atoms of `LAB:SP500:NANO` (catalog basis 201, substitution profile
`LAB:SP500_DENOMINATIONS`), for one grant that the core has already released.

It is advisory. The core proposal gate (`execution/src/planning_coordinator.cpp`)
recomputes every quantity, capacity, guard and progress amount, and the financial port
makes the reservation. The planner owns no scheduler, ledger, reservation, clock or
core state.

## API

```cpp
#include <atlas/planner/denomination_planner.hpp>

atlas::planner::DenominationPlannerConfig config;
// One entry per tradable instrument: catalog fee policy, quantity step, static guards.
for (const auto &id : allowed_instruments)
  config.instruments.push_back(
      atlas::planner::economics_from_catalog(catalog->definitions(), id).value());
config.bases = catalog->definitions().bases;   // only used when jobs carry scenario_risk
atlas::planner::DenominationPlanner planner(std::move(config));

// Planning worker, per job:
atlas::contracts::PlanningResult result = planner.choose(job, cancelled);
// Or, for decision projections/evidence:
atlas::planner::PlanDiagnostics d = planner.plan(job, cancelled);
// d.result == planner.choose(job, cancelled); d.actions = per-ordinal note
// ("SEARCHED" or exclusion code); d.alternatives = best distinct plans (chosen first);
// d.deferred = job inputs left to finance (cash/margin, single-factor rows, proxies).
```

Link `atlas::planner`, which brings in `atlas::core_runtime`. The planner object is
immutable after construction and can be shared across jobs. `choose` only reads its
arguments.

## Objective and constraints

The variables are integer bundle counts `x[a]`, one per screened action, for at most
`max_actions` (12) actions. Plans are compared lexicographically:

1. maximum delivered progress `sum x[a] * delivered_progress[a]`, never above the grant
   remainder `amount - consumed - returned`;
2. minimum comparable friction at equal progress;
3. fewer children;
4. larger bundle counts on lower job ordinals.

This is a total order, so the chosen plan does not depend on enumeration order.

Friction is exact `Money`, using the fixed 10^-8 coefficient:
`sum x[a] * predicted_friction[a] + sum F_a(x[a] * target_quantum[a])`.
`predicted_friction` is the candidate owner's per-bundle signed price deviation times
the multiplier. `F_a` is the ledger's exact cumulative fee
(`ledger::cumulative_fee_money`) under the action's catalog fee policy, charged per
child on native contracts, never on bundle counts. A per-child minimum fee therefore
counts once per selected action. Every action in a job must use one currency, and
price friction and fees must share it. No floating point is used anywhere.

Hard constraints, all exact:
- candidate `maximum_bundles`;
- the grant remainder;
- **aggregate** primitive capacity: lots are summed over every selected action for
  each `PrimitiveResourceKey`. If the job repeats rows for one key (the core emits one
  row per consuming candidate), the **minimum** row is used, so repeated rows never
  add capacity. Repeated keys inside one action add their requirements;
- the resource quantity domain must match its row;
- static catalog price guards (buy limit <= guard, sell limit >= guard);
- opaque-origin exclusion, mirroring the core gate: an opaque action never shares its
  conflict component or any resource with another selected action;
- `job.scenario_risk` rows, using the independent-fill envelope:
  `current + sum max(0, c*x) <= positive_limit` and
  `-(current + sum min(0, c*x)) <= negative_limit`. Exposure is mapped to factors
  through the configured `ExposureBasis` definitions.

## Search, bounds and statuses

Counted nodes, in order:
1. one node per job action for screening;
2. one per single-action seed, plus one per greedy-seed step;
3. one per depth-first node.

Actions are searched in descending progress per bundle. The last variable is filled
analytically with its largest feasible count. This is exact: every constraint is
downward closed, and progress strictly increases with bundles. Pruning uses only an
optimistic progress bound (grant remainder and static per-action maxima); there is no
cost pruning, because signed friction can be negative. Before the chosen incumbent is
returned, it is checked again from scratch.

The budget is `job.budget.nodes`, which the core copies from
`RuntimePolicyV1::search_nodes` (10,000). If the job budget is 0, `default_node_budget`
is used. `cancelled` is read every 64 counted nodes.

| Outcome | `status` | `exhaustive` | selection |
|---|---|---|---|
| Full search, positive plan | `OPTIMAL_IN_STATED_UNIVERSE` | true | chosen plan |
| Full search, no positive plan | `INFEASIBLE_IN_STATED_UNIVERSE` | true | empty |
| Node budget or 12-action limit hit, incumbent found | `FEASIBLE_BUDGET_LIMIT` | false | best incumbent |
| Node budget or 12-action limit hit, no incumbent | `NO_FEASIBLE_FOUND_WITHIN_BUDGET` | false | empty |
| Cancellation observed | `STALE_INPUT` | false | empty |
| Negative risk limit, grant arithmetic failure, or grant rows in different bases | `INVALID_INPUT` | false | empty |

Coverage fields:
- `coverage.examined` and `work.nodes` both hold the counted nodes.
- `remaining_search_work` / `coverage.remaining` is 0 after an exhaustive search.
  Otherwise it is the naive tuple-space upper bound minus the nodes examined, and at
  least 1.
- When the search was cut short, `coverage.truncation_reasons` lists `NODE_BUDGET`
  and/or `PLANNER_CHOICE_LIMIT`.
- Partial upstream (candidate discovery) coverage is kept as-is.

Optimality only holds within the job's stated candidate universe.

Exclusion codes in `PlanDiagnostics::actions`:
`ANALYTICAL_ONLY`, `PROGRESS_BASIS` (non-positive progress, or a basis different from
the grant's, which is the parent's exposure basis; target lots are never assumed to
equal basis atoms), `QUANTUM`, `LIMIT_UNIT`, `FEE_POLICY_UNKNOWN`, `PRICE_GUARD`,
`FEE_CURRENCY_MISMATCH`, `CURRENCY_MISMATCH`, `FEE_ARITHMETIC`, `RESOURCE_INVALID`,
`RESOURCE_UNADVERTISED`, `RESOURCE_DOMAIN_MISMATCH`, `RESOURCE_ARITHMETIC`,
`RISK_MAPPING_UNKNOWN`, `PROGRESS_ARITHMETIC`, `RISK_ARITHMETIC`, `NO_CAPACITY`,
`PLANNER_CHOICE_LIMIT`, `SCENARIO_RISK_BREACHED`.

## Exclusions (deliberately not implemented here)

- No fractional ETF/fund proxy. `job.proxy_modes` is ignored and a proxy is never
  selected. The core gate also refuses proxies.
- No options or FX economics.
- No adaptive VWAP. Grants come only from the core's `ReleaseScheduler`
  (immediate/TWAP/static VWAP); this library contains no scheduler.
- No depth-prefix multi-level cost curves beyond what separate candidates express. The
  core keeps one candidate per target instrument.
- No cash/margin, single-factor stress (`job.risk`) or account-wide checks. These need
  the existing commitments, which the job does not carry, and remain the financial
  port's reservation decision. They are listed in `PlanDiagnostics::deferred`.
- No general solver or LP certificate.

## Tests

- `tests/planner/denomination_planner.cpp`:
  - the spec fixtures;
  - fee/friction composition and fee minimums;
  - depth limits, shared-capacity refusal, grant limits, guards and exclusions;
  - opaque exclusion and scenario-risk rows;
  - budget and cancellation statuses;
  - equivalence with `DirectActionPlanner` on single-action jobs;
  - the spec's enumeration for every E in 1..256;
  - a brute-force oracle on random shared-capacity universes.
- `tests/planner/schedule_chain.cpp`: the core's TWAP [6,7,7,7] and static-VWAP
  [2,6,10,9] releases, each planned within its grant, plus the API example
  (127 nano, TWAP, maximum wave 27).

Run with `ctest -L planner` or `-R planner`.
