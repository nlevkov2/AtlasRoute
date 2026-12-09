# atlas_implied — ticker plant and basic implied computation

Implements `docs/specs/ticker-plant.md` chunks T1–T7 for the `BASIC_CL_DEPTH1_V1`
support set: exactly the 13 depth-one recipe records 1–7, 27, 28, 47–50 of profile 1
(`FUTURES_BASE`) over the 11 CL instruments of the committed v2 catalog. Everything
else (EA, strips, AI, mixed-tick, options, baskets, BF-from-calendars, depth two) is
named in the support manifest as an exclusion and is not executable.

Two additive, explicitly named profiles extend it. The manifest label is the
`+`-join of the profiles admitted, and a pure basic selection keeps exactly
`BASIC_CL_DEPTH1_V1` along with its previous universe digest.

* **`DEEP_CL_DEPTH2_V1`** (`deep_cl_selection(matching_depth)`). This is exactly one
  composition: recipe 7 whose BUY LAB:CL:M02 source is supplied by recipe 47. That
  gives BUY 2 M01 = BUY RATIO + BUY CAL:M02_M03 + BUY M03, with
  Q = (P_R + P_CAL + P_M03)/2, q = 2, and one lot of each source per bundle.
  * The flattened recipe keeps recipe 7's ID, version, quote and allocation policy. It
    carries `composition_depth = 2`, `composed = [7, 47]` and `intermediate = M02`.
  * Exposure, proportionality and the multiplicity limit (1 to 2 lots) are re-proved on
    the flattened leaves.
  * Recursion legality requires depth profile 2 (FUTURES_DEEP: native depth 2,
    recursive, display depth 1).
  * The row is executable (`LAB_NATIVE`) only when the run's declared matcher depth is
    2 or more. Otherwise it is `ANALYTICAL_ONLY` and never projected.
  * It is never disseminated, and its sources are only received explicit levels: no
    disseminated implied quote is ever re-used as capacity.
  * The intermediate M02 gate (OPEN with implication permission) is a declared
    dependency. This is conservative: the matcher never consumes M02.
  * Every other composition, including any SELL-side mirror, is refused, or named
    under `analytic_partial`.
  * Composition depth (how many recipes are chained) is independent of
    `searched_levels` (displayed levels examined per source) and of the publisher's
    display depth (always 1).
* **`LAB_EQUITY_DIRECT_V1`** (`equity_direct_selection(catalog)`). These are the
  recipe-free direct targets LAB:ES/MES/NES:DEC26 on channel 2, resolved by alias.
  * Each target uses its own catalog tick grid: 0.25, 0.25 and 0.50. An off-grid level
    becomes a `PRICE_DOMAIN` diagnostic without a limit.
  * Multipliers 50, 5 and 0.5, fee policy 1, endpoint 2 and segment 2 come from the
    definitions.
  * `exposure_bases = {201}` compiles the exact conversion LAB:SP500:NANO from the
    catalog substitution profile `LAB:SP500_DENOMINATIONS`:
    * exposure and progress per contract are 100, 10 and 1;
    * the checks are that progress equals the functional times the exposure, maturity
      and settlement equal the factor date, and exposure divided by multiplier is
      constant with one currency.
* **`demo_selection(catalog, matching_depth)`** is the union of the two profiles.

### Owner binding: receiver owner channel vs catalog layout channel

The receiver owner channel (the `on_receiver` owner, the `BookStore` channel) and the
catalog `InstrumentSpec::layout_channel` are different numbering spaces. In the native
DOCUMENTED_SUBSET streams, owner 101 publishes layout channel 1 (CL), 102 publishes
layout 2 (ES/MES/NES) and 103 publishes layout 3. `OwnerBinding::layout_channel`
(optional) states that mapping explicitly. Unset means the owner channel is the layout
channel, which is the LAB_EXTENSION case (channels 1 to 4) and is how every existing
caller behaves.

The compiler validates the binding:

* Each layout channel is bound to at most one owner.
* Owner and layout channels are nonzero.
* Every allowlisted instrument is on its owner's layout channel.
* Every recipe or direct target is on a bound layout channel. Otherwise the target is
  refused with `OWNER_MISMATCH` and the detail "layout channel N has no receiver owner
  binding".

The compiler never compares an owner channel with a layout channel.
`CompiledOwner::layout_channel` records the mapping. The universe digest includes it
only when it differs from the owner channel, so identity bindings keep their previous
digests.

The owner epoch is not bound at compile time. Every receiver application carries it
(`OwnerStamp`), and it may advance on receiver recovery.

**How the host builds it** (this replaces `owner_mapped_catalog`):

1. Take the receiver's admitted owner, a `configuration.channels[]` entry with format
   `DOCUMENTED_SUBSET`. Use its `id` (for example 101) as `OwnerBinding::channel`.
2. Use its `native.source_channel_id` (for example 1) as `OwnerBinding::layout_channel`.
3. Use the selected subset of its `native.instrument_ids` as `OwnerBinding::allowlist`,
   sorted. These must all have that `layout_channel` in the catalog.
4. Push one binding per receiver owner the plant should read: 101 to 1 for CL, 102 to 2
   for the equity denominations.
5. Pass the original catalog to `compile` unchanged.
6. For a LAB_EXTENSION owner, leave `layout_channel` unset.

`tests/implied/deep_equity.cpp` covers the native binding. Its cases are
`native_owner_binding_maps_layout_channels` (owners 101/102: the same depth-two row
with 70.00 and 3 bundles, equity rows on owner 102, segment independence) and
`mismatched_owner_bindings_are_refused`.

### API additions (all additive)

* `SupportSelection` gains `compositions`, `matching_depth`, `depth_profile`,
  `direct_instruments` and `exposure_bases`.
* `CompiledBasicRecipe` gains `composition_depth`, `composed`, `intermediate` and
  `intermediate_slot`.
* `CompiledInstrument::own_basis_progress` and
  `CompiledUniverse::conversions`/`conversion(basis)` are new, as are
  `SupportManifest::notes`.
* `OpportunityRecord::composed`, `RecipeCoverage::composition_depth` and
  `TickerPlant::recipe_state/coverage(RecipeId, composition_depth)` are new. The
  composed row shares recipe ID 7, and the single-argument lookups return depth one.
* `ParentContext` gains `mandate` (`target_instrument` or `target_exposure`),
  `allowed_instruments` and `remaining_progress`. A TARGET_EXPOSURE parent receives
  every conversion member:
  * progress per bundle is catalog progress times q;
  * exposure per bundle is signed catalog exposure times q;
  * whole bundles never exceed the remaining progress;
  * actions are ordered by side-adjusted cash per unit of progress.
* A named-target parent must name either the target's own catalog basis (progress
  `own_basis_progress · q`) or an exact conversion containing the target. Anything else
  is refused with `UNIT_MISMATCH`.
* `ActionConstraints` gains `composition_depth`, `composed_recipes`, `target` and
  `progress_per_bundle`. `canonical_key` adds the depth and chain for composed rows.
* `construction_key`, `best_per_target`, `best_per_construction` and
  `withdrawn_actions(previous, current)` are new. They serve a core that keys one
  candidate per target, or that needs explicit retractions.

## Ownership and boundaries

* **Receiver** (`atlas::market_data`) remains the only MBP reconstruction owner. The
  plant reads committed `MarketGeneration`s, `BookStore::available()/fenced()`,
  `ReducerOutput` invalidations/faults/definitions/trades and `RecoveryResult`
  installation evidence. It never mutates receiver state and links no marketlab target.
* **Core thread** owns the plant: every mutator (`on_receiver`, `on_holds`,
  `on_lifecycle_time`, `invalidate`, `refresh`) runs where receiver effects are applied.
  Gate changes and synchronous withdrawal always precede publication.
* **Risk/core** own reservations. The plant only reads committed `HoldOverlay`
  revisions (holds, component locks, old-lineage bridges); it never releases or
  mutates a reservation. `check_release_proof` is a pure decision helper for risk.
* **Planner workers** receive owned `PlanningMarketInputs` from `project_for_parent`;
  selections come back through core-side `revalidate`. Neither authorizes anything.
* **Gateway/session** availability is not modelled here; it belongs to the gateway
  workstream and enters only through core.

## Files

| File | Responsibility |
|---|---|
| `types.hpp` | Bounded records, reasons, stamps, overlays, planner inputs (§4.3). |
| `canonical.{hpp,cpp}` | `ATLAS_TICKER_CANONICAL_V1` sorted-key JSON + SHA-256 digests. |
| `reference_compiler.{hpp,cpp}` | Cold, atomic universe compilation and every static proof (§5). |
| `resource_model.{hpp,cpp}` | Primitive keys, normalization, holds, capacity, portfolio and release proofs (§§7, 9). |
| `receiver_adapter.{hpp,cpp}` | Owner stamps and per-instrument copies from receiver applications (§4.2). |
| `basic_valuation.{hpp,cpp}` | Labels, tuple evaluation, direct/disseminated rows, gates (§§6, 7.3, 8.1). |
| `ticker_plant.{hpp,cpp}` | Dirty reducer, bounded refresh, crossed policy, publications, snapshot broker (§§8, 11). |
| `planner_projection.{hpp,cpp}` | Parent projection, exact friction, revalidation (§10). |
| `trace_adapter.{hpp,cpp}` | Bounded stage records, counters, stable symbolic names (§13). |

## Exact rules preserved

* `Q = (c + Σ w·Pbar)/D`; weights are quote coefficients, never lot counts. Recipe 7 is
  the compiled inverse `(P_R + P_B)/2` with q = 2, consuming one R and one B.
* Resource keys name the **resting** side; repeated keys are summed before capacity;
  capacity is `min floor((B−H)/c)` with an explicit depletion-deficit flag, child cap
  `floor(max/q)` and minimum `ceil(min/q)`.
* Display rounds BUY by ceiling and SELL by floor; a limit exists only when the theory
  is exact on the target grid and private scale. Off-grid recipe 7 is analytical with
  `OFF_GRID_OUT_ALLOCATION_UNSUPPORTED`; nothing is snapped.
* Friction = Σ signed leaf lots · multiplier · (price − Pref), exact in the companion
  and ceiling-rounded to 10⁻⁸ in `CandidateView.predicted_friction`. Fees use target
  contracts `q·x`.
* Crossed policy: an explicit-crossed source or a native envelope with bid ≥ ask blocks
  local use; a combined envelope crossed/locked across direct, disseminated and local
  rows withholds every new action on that target, keeping rows as diagnostics.
* Conflict scope is one component per owner (`ORIGIN_SCOPE_OWNER_FALLBACK`); an opaque
  disseminated row is exclusive with known-origin rows of the same component.

## Memory, work budgets and hold revisions

* **One ledger.** `compile` fixes row counts; `TickerPlant::account` prices every table
  `TickerPlant::create` reserves (publication slots, working rows, one shared local-row
  table capped at the candidate bound left after native rows, one recipe's staging,
  per-recipe records, hold/lock/bridge tables and their canonical copies, handles, trace
  queue, bitmaps, receiver-adapter tables, plant/adapter objects, digest buffer), plus the
  compiled universe tables and the admitted maximum of live planner job copies
  (`parents × native_choices`). Admission refuses `MEMORY_ADMISSION` when that total
  exceeds the byte budget; `create` refuses if its actual capacities exceed the plant
  subtotal, and the tests require equality. Job copies are accounted, not reserved:
  `project_for_parent` still allocates them (and a temporary candidate list) per call.
* **Work units.** Refresh is resumable at unit granularity: one check per residual
  level, one label per pushed label, one tuple per examination start, one check per
  gathered slice and per capacity key, one push per staged row. Each unit is admitted
  against the remaining per-call allowance (caller budget ∧ admitted slice ∧ core
  fairness) before it runs, so charged work never exceeds it, and any call with one unit
  of the needed kind progresses. Results and total charged work do not depend on slicing.
* **Hold revisions.** An overlay repeating the installed revision is an idempotent no-op
  only if its complete payload (holds, locks, bridges as canonical sets) is identical;
  otherwise `HOLD_REVISION_CONFLICT` (proposed internal code) and the installed overlay
  stays in force.

## Determinism

Publication order is target, side, side-adjusted exact quote, normalized resources,
recipe, rank, tuple ordinal. `PlantSnapshot.content_digest` covers rows and coverage
only (no revisions, serials or bounds), so incremental state, a fresh full recompute and
plants with different refresh budgets compare equal; `digest` adds core order, owner
stamps, revisions and the universe digest.

## Tests

`implied-reference-compiler`, `implied-basic`, `ticker-state`, `ticker-holds`,
`ticker-planner-contract`, `ticker-replay`, `ticker-consumer`, `ticker-deep-equity`
(two receiver channels: depth two, shared-source joint capacity, withdrawal, matcher
depth gate, equity exposure candidates, tick guard, segment independence),
`ticker-python-reference`, plus one standalone compile target per public header
(`header-implied-*`). The shared known-answer vectors live in
`scenarios/ticker-plant/vectors/` (`basic.json`, `deep.json`) and are checked both by
the Python `Fraction` oracle and by the C++ replay test through the real plant. Results
actually obtained are recorded in `evidence/ticker-plant/README.md`.
