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
