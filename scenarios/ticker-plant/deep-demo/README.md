# Ticker-plant depth-two and equity demo fixture

Purpose: a reproducible pair of simulator scenarios (`marketlab-scenario/1`, run with
`atlas-marketlab --scenario FILE`) that create, live, the opportunity the ticker plant
finds under `DEEP_CL_DEPTH2_V1`, together with the second-segment
`LAB_EQUITY_DIRECT_V1` books. The plant-side expectations below are computed by hand.
`scenarios/ticker-plant/vectors/deep.json` (D01 to D03) and
`tests/implied/deep_equity.cpp` check them through the real plant. These files are
constructed LAB inputs. They are not market observations or run results, and nothing
here was observed against a live simulator.

## Files

| File | Matcher depth | Plant selection |
|---|---|---|
| `depth2.json` | `native_depth` `2` | `demo_selection(catalog, 2)` |
| `depth1.json` | `native_depth` `1` (paired control, identical events) | `demo_selection(catalog, 1)` |

The engine's ticker selection must declare the same matching depth as the scenario.
The plant cannot learn it from the feed: the publisher displays depth one in both
runs.

### Loading status (checked 2026-12-08 with a linux-debug `atlas-marketlab --virtual`)

- **Legacy form refused.** The legacy files load only against the default v1 bundle
  `scenarios/shared/bundle.json`. That bundle refuses them with
  `event 1 names unknown instrument LAB:CL:CAL:M02_M03`, because the CAL:M02_M03
  instrument exists only in catalog contract v2.
- **v2 bundle refused.** `scenarios/catalog-contract-v2/bundle.json` refuses a CLI
  scenario with `HASH_MISMATCH:/artifacts/SCENARIO`, because v2 runs accept only the
  exact scenario bytes their bundle binds.
- **Migrated copies.** `v2/depth2.scenario.json` and `v2/depth1.scenario.json` are the
  `atlas-scenario/1` forms produced by
  `python3.12 tools/shared/migrate_scenario.py --source deep-demo/depthN.json --catalog
  scenarios/catalog-contract-v2/foundation/catalog.json --manifest
  scenarios/catalog-contract-v2/run-manifest.json --output DIR`. They have canonical
  instrument IDs and `native_depth` preserved. The tool's reports are kept beside them.
- **Remaining step.** A live run still needs a fixture bundle that binds one of these
  files as its SCENARIO artifact, as `scenarios/catalog-contract-v2/publisher` does
  for its own scenario. That bundle belongs to the fixture/simulator owners and was not
  produced here, so no live run of this fixture has been made.

## Events and expected plant output (depth2.json)

At t = 0 the script places only resting offers, so nothing trades:

- LAB:RATIO:LAB SELL 70.10 x3
- LAB:CL:CAL:M02_M03 SELL 0.20 x4
- LAB:CL:M03 SELL 69.70 x5
- LAB:CL:M01 SELL 70.40 x1
- LAB:ES:DEC26 SELL 7000.25 x2 and 7000.50 x3
- LAB:MES:DEC26 SELL 7000.25 x5
- LAB:NES:DEC26 SELL 7000.50 x20

### Phase 1 (0 to 20 s): the composed opportunity

The plant publishes four rows:

- **BUY 2 LAB:CL:M01 at 70.00, depth two.** Recipe 7 with composed chain [7, 47]
  computes (70.10 + 0.20 + 69.70) / 2 = 70.00, with q = 2 and at most min(3, 4, 5) =
  3 bundles. Its provenance is exactly RATIO@70.10, CAL@0.20 and M03@69.70, resting
  SELL, one lot of each per bundle. It is `LAB_NATIVE` and eligible. Against Pref
  69.50 the friction is 2 x 1000 x 0.50 = 1000 USD per bundle.
- **BUY M02 at 69.90, depth one (recipe 47).**
- **Recipe 7 at depth one: no row.** There is no M02 offer for it to use.
- **Direct M01 at 70.40 x1.**

The publisher shows no M01 implied level: displayed recipes are depth one, and recipe
7 is not a displayed recipe. A named BUY LAB:CL:M01 parent therefore gets the depth-two
row first (70.00 < 70.40).

An engine child BUY 2 LAB:CL:M01 LIMIT 70.00 (one bundle) should fill against the
matcher's depth-two route. One lot each of RATIO, CAL and M03 is consumed. The target
allocation is 70.00, which is on grid, so the gateway accepts it.

A TARGET_EXPOSURE parent in basis 201 (LAB:SP500:NANO) BUY 127 gets four actions:

| Order | Action | Value per atom | Max bundles | Progress per bundle | Friction vs 7000 |
|---|---|---|---|---|---|
| 1 | ES@7000.25 | 3500.125 | 1 | 100 | 12.50 |
| 2 | MES@7000.25 | 3500.125 | 5 | 10 | 1.25 |
| 3 | ES@7000.50 | 3500.25 | 1 | 100 | 25 |
| 4 | NES@7000.50 | 3500.25 | 20 | 1 | 0.25 |

These actions use fee policy 1, endpoint 2 and segment 2.

### Phase 2 (20 to 25 s): CAL halted

The depth-two row is withdrawn. So are recipe 47 and the CAL direct row.
`withdrawn_actions(previous, current)` lists their canonical keys. The matcher also
stops: it gates the flattened sources.

### Phase 3 (25 to 40 s): CAL reopened

The same rows return, with the same canonical keys.

### Phase 4 (40 s and later): M03 cancelled

There is nothing to compose, and the depth-two and recipe-47 rows are withdrawn.

## Paired control (depth1.json)

The events are the same. With `demo_selection(catalog, 1)`, the plant computes the
same 70.00 row as `ANALYTICAL_ONLY` and the manifest notes this. `project_for_parent`
never offers it. The same child order should rest unfilled, because the matcher does
not compose at depth one. The equity rows are unchanged.

## Dependencies outside the ticker

- **Simulator depth flag.** The simulator takes depth two from the scenario
  `native_depth`, not from catalog profile FUTURES_DEEP. Nothing in the feed reveals
  the run's depth.
- **Catalog gap.** FUTURES_DEEP `native_recipes` omits recipe 47, and the CL
  instruments carry profile 1 (FUTURES_BASE, native depth 1). The compiler records
  this as a manifest note.
- **Allocation policy.** The simulator's allocation for a depth-two route is policy 0,
  which falls back to the target's implied allocation. The plant keeps recipe 7's
  allocation policy.
