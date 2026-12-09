# Ticker plant evidence index (ticker-plant spec §§13, 15.3)

This index records only results actually obtained. No row below is a pass that was not
observed; everything not run is listed as **not run**, not as passed.

## Identity

| Item | Value |
|---|---|
| Base commit | `28851d76a8f7f675be217d8d5a0a397785c086b6` (branch `engine/ticker`, uncommitted working tree) |
| Container image | `atlasroute-task1a:local` (`sha256:c07458bab7c9db4ae78346b…`), linux/amd64 under Docker/Rosetta on macOS, `--network=none` |
| Vector file | `scenarios/ticker-plant/vectors/basic.json` sha256 `22ba64586af2264f013d49698c80566aa8619e1bf736df14552276a879794fcd` |
| Shared bundle | `scenarios/catalog-contract-v2/bundle.json` sha256 `2233040115cefd3babf9f1b3ffd784510e05f6aa00961467d6494d5645c9c1f9` |

## Commands

```
cmake --preset linux-debug            && cmake --build build/linux-debug -j2 --target <implied tests + header-implied-*>
cmake --preset linux-asan-ubsan       && cmake --build build/linux-asan-ubsan -j2 --target <same>
cd build/<preset> && python3 tools/ctest_emulated.py -R '^(implied-|ticker-)' --output-on-failure -j1
python3 tools/format_check.py /opt/atlas/llvm/bin/clang-format
```

`tools/ctest_emulated.py` is required because plain `ctest` hung under Rosetta (libuv
SIGCHLD issue); it is local diagnostic tooling, not native-host qualification.

## Results (pre-review implementation only)

These results were obtained on the implementation *before* the review round below. They
do not cover the review fixes.

| Configuration | CTest entries | Result |
|---|---|---|
| linux-debug | implied-reference-compiler (7 cases), implied-basic (14), ticker-state (17), ticker-holds (8), ticker-planner-contract (8), ticker-replay (4), ticker-consumer (1), ticker-python-reference (8 vectors + self-test) | 8/8 passed |
| linux-asan-ubsan | same 8 entries | 8/8 passed, no sanitizer report |
| header standalone compile | 9 `header-implied-*` object targets | built (debug, asan) |
| clang-format gate | whole tree incl. `implied/` | passed |

## Review round (memory ledger, hold revisions, refresh budgets): validated locally, 2026-12-08

Changes in this round:
* an itemized memory ledger, with `TickerPlant::account`/`reserved_bytes` and one shared
  local-row table;
* hold overlays under the same revision must match exactly (`HOLD_REVISION_CONFLICT`);
* refresh work is resumable and admitted per unit;
* the planner's choice-limit clamp;
* a digest-buffer overrun guard.

New test cases (each confirmed registered with `--list_content` and run):
* `implied-reference-compiler`: `ledger_equals_reservation_under_small_retention_cap`,
  `admission_at_the_byte_limit`
* `ticker-holds`: `same_revision_overlay_must_match_completely`
* `ticker-state`: `small_budgets_never_overrun_and_resume_deterministically`,
  `fairness_caps_every_default_call`

### Tested source identity

* Base commit `28851d76a8f7f675be217d8d5a0a397785c086b6` plus the uncommitted working tree.
* Manifest digest `dd910cf9c114c84cbef68064ca4244254f6c7fb9866c433a81433f04ffcc77b4`,
  computed after clang-format was applied and checked again after the last run:

```
find implied tests/implied tests/contracts/ticker_consumer.cpp tests/reference/test_ticker_plant.py \
     scenarios/ticker-plant CMakeLists.txt -type f | LC_ALL=C sort | xargs shasum -a 256 | shasum -a 256
```

### Commands

All commands ran in `atlasroute-task1a:local` (`--platform linux/amd64 --network=none`, under
Rosetta), building one target at a time with `-j2` and a `timeout` on each step:

```
/opt/atlas/llvm/bin/clang-format -i implied/include/atlas/implied/*.hpp implied/src/*.cpp \
    tests/implied/*.cpp tests/implied/*.hpp tests/contracts/ticker_consumer.cpp
python3 tools/format_check.py /opt/atlas/llvm/bin/clang-format
for P in linux-debug linux-asan-ubsan linux-release; do
  cmake --preset $P
  for t in ticker-holds-tests ticker-state-tests implied-reference-compiler-tests implied-basic-tests \
           ticker-planner-contract-tests ticker-replay-tests ticker-consumer-tests; do
    timeout 1200 cmake --build build/$P -j2 --target $t
  done
  (cd build/$P && timeout 1500 python3 /workspace/tools/ctest_emulated.py -R '^(implied-|ticker-)' --output-on-failure -j1)
done
cmake --build build/linux-debug -j2 --target header-implied-{types,canonical,reference_compiler,resource_model,receiver_adapter,basic_valuation,ticker_plant,planner_projection,trace_adapter}
```

### Results

| Check | Result |
|---|---|
| clang-format gate (whole tree) | exit 0, no violations (after `-i` on ticker files only) |
| linux-debug targets + 9 header standalone targets | all built, no errors |
| linux-debug direct runs | reference-compiler 9/9 (150 assertions); basic 14/14 (220); state 19/19 (3564); holds 9/9 (186); planner-contract 8/8 (118); replay 4/4 (346); consumer 1/1 (22) |
| linux-debug CTest (`ctest_emulated`) | 8/8 passed (7 suites + `ticker-python-reference`) |
| linux-asan-ubsan CTest | 8/8 passed, no sanitizer report; runtime confirmed active (`ASAN_OPTIONS=help=1` prints AddressSanitizer flags; 97 `__asan_report`/`__ubsan_handle` symbols in `ticker-holds-tests`) |
| linux-release CTest | 8/8 passed |

### Historical note

The first post-fix attempt ran one long unattended build of all targets. It stalled under
Rosetta for about 6 h with no output and was stopped; it produced no result. Building
one target at a time with a timeout on each step, as above, completed.

## Engine demo T4: DEEP_CL_DEPTH2_V1 and LAB_EQUITY_DIRECT_V1 (validated locally, 2026-12-08)

Changes in this round:
* **Depth two.** The one composition, recipe 7 fed by recipe 47, flattened and re-proved
  on explicit leaves. It is executable only at matcher depth two and gated on the M02
  intermediate.
* **Equity direct targets.** LAB:ES/MES/NES:DEC26 on channel 2, with a native tick
  guard.
* **Exposure conversion.** The exact LAB:SP500:NANO conversion and TARGET_EXPOSURE
  projection.
* **Basis refusal.** A named-target parent in an unmappable basis is refused with
  `UNIT_MISMATCH`. The existing planner and consumer tests now pass the target's own
  catalog basis; they previously passed basis 1 for SP and BF.
* **New helpers.** `best_per_target`, `best_per_construction` and `withdrawn_actions`.

### Tested source identity

* Base `679253b` plus commit `01c8d37` on `engine/ticker-demo`. The follow-up commit
  adds only this README, the deep-demo README and the migrated scenario copies under
  `scenarios/ticker-plant/deep-demo/v2/`. It contains no code or test change.
* Migrated scenarios (sha256):
  * `v2/depth2.scenario.json` `8ebce7cc2dd0d6186be8f74382dfd4fa5839e8f51654130f7886cce5b3068af2`
  * `v2/depth1.scenario.json` `a42625e42d6db87b951e4a0785aad217b10b387313aaf6064f45f663789ced41`
* Vector files (sha256):
  * `basic.json` `22ba6458…94fcd` (unchanged)
  * `deep.json` `0e6b59d85ed0c1e19cafc837ae16d5989542d0dbe9fb4dc9f8b49c6d852ac7eb`
* Demo scenarios (sha256):
  * `deep-demo/depth2.json` `32b94f7f55a56f82281ce1c2f5b95cfdb2b8f65bd364281bf6be9bda6de671a3`
  * `deep-demo/depth1.json` `7d273dbbf09bf6c7ea08afaa02530a0ed5b5aa8d9ccd41a9e38e0a22d5d3d2c0`
* Shared bundle sha256: `2233040115cefd3babf9f1b3ffd784510e05f6aa00961467d6494d5645c9c1f9`.

### Commands

The commands are the same as in the review round: image `atlasroute-task1a:local`,
`--network=none`, one target at a time with `-j2` and a timeout. They add the
`ticker-deep-equity-tests` target and `python3.12 tools/ctest_emulated.py -R
'^(implied-|ticker-)'` in each of `build/linux-debug`, `build/linux-release` and
`build/linux-asan-ubsan`. The format gate ran after `clang-format -i` on the ticker
files.

### Results

| Check | Result |
|---|---|
| clang-format gate (whole tree) | exit 0 |
| linux-debug, 9 `header-implied-*` standalone targets | built, no errors |
| linux-debug direct runs | All suites passed. Each pre-existing suite has the same case and assertion count as the review round, so the BASIC_CL_DEPTH1_V1 regressions ran unchanged. See the per-suite table below. |
| linux-debug CTest | 9/9 passed (8 C++ suites plus `ticker-python-reference`: basic V01 to V07 and deep D01 to D03) |
| linux-release CTest | 9/9 passed |
| linux-asan-ubsan CTest | 9/9 passed, no sanitizer report |

Per-suite linux-debug direct runs:

| Suite | Cases | Assertions | Note |
|---|---|---|---|
| reference-compiler | 9/9 | 150 | unchanged count |
| basic | 14/14 | 220 | unchanged count |
| state | 19/19 | 3564 | unchanged count |
| holds | 9/9 | 186 | unchanged count |
| planner-contract | 8/8 | 118 | unchanged count |
| consumer | 1/1 | 22 | unchanged count |
| replay | 4/4 | 438 | was 346; the increase is the deep vectors |
| deep-equity | 9/9 | 297 | new |

### Not covered by this round

* **Simulator loading.** The simulator refused to load both demo scenarios, so they have
  not run. The exact refusals and the binding step that remains are in
  `scenarios/ticker-plant/deep-demo/README.md`.
* No engine run against a live simulator. The demo scenarios are inputs whose plant
  output is hand-computed in `scenarios/ticker-plant/deep-demo/README.md` and checked
  through the real plant with the same books. That a child order fills through the
  matcher's depth-two route is not demonstrated here.
* The basic universe digest was not compared byte for byte with a build of the base
  commit. Every new canonical key is written only for composed rows, conversions or
  direct-only selections, so a basic-only projection serializes the same keys.

## Engine demo T4b: explicit OwnerBinding layout channel (validated locally, 2026-12-09)

**Source:** branch `engine/ticker-owner`, base `32078de` plus commit `e355423`. The
change is in `implied/src/reference_compiler.cpp`, `reference_compiler.hpp`,
`tests/implied/deep_equity.cpp`, `ticker_harness.hpp` and `implied/README.md`.

**New test cases:**
- `native_owner_binding_maps_layout_channels`: receiver owners 101 and 102 are bound to
  layout channels 1 and 2. The depth-two row comes out at 70.00 with 3 bundles, as in
  the identity case. The equity row sits on owner 102, and halting owner 102 does not
  change owner 101's serial.
- `mismatched_owner_bindings_are_refused`: four cases are refused with `OWNER_MISMATCH`:
  - an unbound owner 101;
  - layout channel 1 bound twice;
  - a CL instrument on the equity owner;
  - layout channel 2 with no owner.

| Check | Result |
|---|---|
| clang-format gate | exit 0 |
| linux-debug CTest `^(implied-\|ticker-\|engine-host)` | 10/10 passed. ticker-deep-equity has 11 cases. `engine-host` still passes with its `owner_mapped_catalog` shim, because an identity binding over the relabelled catalog stays valid. |
| linux-release CTest (same set) | 10/10 passed |
| linux-asan-ubsan CTest (same set) | 10/10 passed, no sanitizer report |

## Not run / not qualified

* linux-tsan and linux-fuzz: **not run locally** (TSan needs native x86-64). Hosted CI
  (`.github/workflows/foundations.yml`) builds and runs every preset, including linux-tsan,
  and will run these entries natively once pushed.
* Local runs use `ctest_emulated.py` under Rosetta; they are not native-host results.
* Existing receiver (`market_data`) regression suites: not rerun in this round. No receiver
  source changed; the ticker consumes `BookStore` through its existing interface.
* Live/socket integration (`md-native-live` and shared-port tests): **not run** (reserved
  for coordinated validation).
* Performance, memory and work-bound measurements: **not measured**. The master latency
  targets are not claimed.
* Wire-level receiver reducer → plant: the tests drive the real `BookStore` with
  normalized `StagedEvent`s; the native decoder/reducer in front of it is not exercised.
* Core/OMS, ledger/risk and gateway behaviour: only agreed-interface doubles (hold
  overlays, parent contexts, wave proofs) are used; no integrated behaviour is claimed.
