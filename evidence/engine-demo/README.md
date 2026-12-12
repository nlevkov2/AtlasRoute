# Engine demo acceptance evidence

Source-bound results of `scenarios/engine-demo/run_acceptance.py`. Each run used the
actual `atlas-engine` against the actual `atlas-marketlab` on container loopback
sockets. The engine side is the receiver, ticker plant, core, real
`LedgerFinancialPort`, gateway client and planner worker. Nothing was mocked.

Expected economics come from `scenarios/engine-demo/expectations.py`. They are
hand-computed from the bundle prices and quantities and the catalog terms, and
`tests/acceptance/test_demo_bundles.py` cross-checks those terms against the catalog
files. Commands and the artifact layout are in `docs/demo/RUNBOOK.md`.

## Environment

- Image: `atlasroute-task1a:local`, run with `--platform linux/amd64 --network=none`
  (Rosetta on an arm64 Mac host shared with other builds). Container:
  `atlas-verify-t6`.
- Branch: `engine/demo-acceptance`. It is based on `32078de` and merges receiver fix
  `311ac10` (FROM_PACKET_ONE startup buffering) as `22e1f0c`.
- Build: `cmake --preset linux-release && ninja -C build/linux-release -j2
  atlas-engine atlas-marketlab`.
- Binaries: `atlas-engine` sha256 `2f3775d1…1265f` and `atlas-marketlab` `502fec03…3f59`,
  recorded in each `summary.json`. Rebuilding after the experiment below was reverted
  reproduced the same engine hash.
- Linux-debug under the same emulated, loaded host starved the core thread. One planner
  job result arrived 41 s after dispatch, which gave `DEADLINE_REACHED`, so a debug
  first-trade could not fill. Acceptance therefore uses Release builds. Native x86-64
  is preferred.

## `release-d43774d/`: revision `d43774d` (C++ identical to `22e1f0c`)

Command:

```sh
python3.12 scenarios/engine-demo/run_acceptance.py --build build/linux-release \
  --runs build/demo-runs/acc1 --evidence evidence/engine-demo/release-d43774d \
  --revision d43774d6698643d530e7e38c5455921ec42bd8ee --scenario ... (12 scenarios)
```

| Scenario | Result | What the run shows |
|---|---|---|
| `first-trade` (delayed bundle) | 25/27 | Real order, acknowledgement (OrderReport, type 9) and fill (ExecutionFragment, type 10) on endpoint 1. Ledger matches the hand values exactly: position +1 M03, fees 1.00 USD (coefficient 100000000), cash 999,999.00, held margin 5,000, reference gross 70,000; broker wallet untouched; no live reservation. **Fails:** the parent never becomes FILLED, and stop ends with the core FAILED (`SHUTDOWN_DRAIN_TIMEOUT`). Cause: receiver blocker B1 below |
| `first-trade-t0` (publisher bundle, offer at t=0) | 25/27 | Same as above. With `311ac10` the t=0 book is built from packet one, so the original bound scenario now trades. It fails on B1 in the same way |
| `refusal` | **30/30 PASS** | Pre-ready submit refused `RUN_NOT_RUNNING`. Guard 69.99 against a published M03 BUY candidate at 70.00 gives no planning job. Halted M02 publishes no candidate and gets no job. Overall: no order, execution, position, fee or margin, cash 1,000,000, and both parents end terminal |
| `equity-route` | **11/11 PASS** | Both sessions READY_NEW and core-ready. The ES parent is admitted on the endpoint-2 route; with no liquidity it creates no order and ends terminal |
| `two-segment` | 23/36 | The CL leg trades as in first-trade (and hits B1). The ES leg gets no candidate (pending P1) and is cancelled with residual |
| `denomination` | 14/33 | `submit ... LAB:SP500:NANO 127` is refused `UNKNOWN_INSTRUMENT` (pending P2). No order |
| `twap-cl` | 18/28 | The first 1-lot TWAP release fills, then B1 quarantines M03 |
| `vwap-cl`, `vwap-nes` | 12/24 each | Submission refused `VOLUME_PROFILE`: the host names profile `static4` but loads none (pending P3) |
| `twap-nes` | 14/26 | No NES candidate (pending P1) |
| `deep-depth2` | 17/27 | Basic depth-1 selection only (pending P4): the engine takes the direct M01 1 @ 70.40, not the depth-2 2 @ 70.00. Then B1 |
| `deep-depth1` | 25/26 | The control's economics match exactly (M01 +1 @ 70.40, fees 1.00). Only the stop seal fails (B1) |

`receiver-rptseq-finding.json` holds the decoded packets behind blocker B1.

## `experiment-rptseq-d43774d/`: same revision plus an UNCOMMITTED receiver experiment

This set is diagnostic only and is not acceptance of committed code. The tree carried
`receiver-experiment.diff`, which adds trade-row report numbers to the book store's
continuity set. That edit belongs to the receiver owner and has been reverted here.
Engine hash `3f24f36a…6ba6`.

| Scenario | Result | Notes |
|---|---|---|
| `first-trade` | **27/27 PASS** | FILLED; stop seals the core; all economics as above |
| `first-trade-t0` | **27/27 PASS** | The original t=0 publisher scenario, end to end |
| `refusal` | **30/30 PASS** | |
| `deep-depth1` | **26/26 PASS** | Depth-1 control, M01 +1 @ 70.40 |
| `twap-cl` | 45/46 | The parent filled 10 through ten real 1-lot children: fees 10.00, margin 50,000, gross 700,000, all exact. Grants came 0.80 s apart, which is 6 of the host's 60 TWAP bins over 8 s. That equals the nonzero entries of `twap_releases(10, 60)`. Only the 4-bin expectation [2,3,2,3] fails (pending P3) |
| `two-segment` | 25/36 | CL leg passes; ES pending P1 |
| `deep-depth2` | 18/27 | Pending P4 |

## Blockers and pending wiring (owners)

- **B1, receiver (market_data/ owner).** `BookStore::stage` (`market_data/src/book_store.cpp`)
  checks r+1..r+n report contiguity over book operations only. A trade event's
  TradeSummary row consumes the instrument's next RptSeq before its book row (packet 4:
  trade RptSeq 2, book RptSeq 3 after baseline 1), so every public trade event is refused
  with `REPORT_CONTINUITY`. Then: instrument GAP, V1 recovery exhausted, no public cut
  covering the PublicationFence, wave never reconciled, parent never terminal, stop
  `SHUTDOWN_DRAIN_TIMEOUT`.
  - Proposed fix: carry each trade row's `(instrument, RptSeq)` from
    `ReceiverReducer::close_event` in `StagedEvent` and include it in the contiguity set.
  - Proposed test: in one event, trade r+1 followed by book r+2 commits with baseline r+2.
    The existing `report_set_normalization` case only has the trade carrying the highest
    number. Trade-only events and recovery installations need the same treatment.
  - The experiment above shows this unblocks the full first-trade chain.
- **P1, runtime/implied (engine/ host).** Equity (owner 102) ticker plant and candidates,
  using the merged `LAB_EQUITY_DIRECT_V1`. Needed by `two-segment`, `twap-nes`,
  `vwap-nes` and `denomination`.
- **P2, runtime (engine/ CLI).** A basis-target submission, for example
  `submit ID BUY LAB:SP500:NANO 127 ...`. It should resolve basis 201 and the allowed set
  {ES, MES, NES} from the catalog substitution `LAB:SP500_DENOMINATIONS`, with planner
  `denomination`. Expected choice: 1 ES + 2 MES + 7 NES at 26.75 USD friction including
  fees, against 37.00 for 1 + 1 + 17.
- **P3, runtime (engine/ host policy).** `RuntimePolicyV1.volume_profiles` is empty while
  the host names `static4`, and `twap_bins` stays at the default 60.
  - Load the foundation `VOLUME_PROFILES` artifact (`LAB:STATIC_VWAP`, bins 0.1/0.2/0.4/0.3,
    integer weights 1:2:4:3) under the name the host requests.
  - Make the TWAP bin count configurable; the demo uses 4.
  - Expected releases: CL E=10 TWAP [2,3,2,3] and VWAP [1,2,4,3]; NES E=27 [6,7,7,7] and
    [2,6,10,9].
- **P4, runtime/implied (engine/ host).** Compile `demo_selection(catalog, depth)` with
  the run's matcher depth, instead of `basic_cl_selection()`. That gives the `deep-depth2`
  expectation: one child BUY 2 M01 limit 70.00 filled 2 @ 70.00, fees 2.00, margin 10,000,
  gross 140,000, and the direct 70.40 untouched. `deep-depth1` must keep passing as the
  control.
- **Export note (runtime, for Miguel's capture).** `gateway.event` report frames carry a
  zero `child` id. Child attribution is only recoverable through the core's
  `child.report` / `child.fill` events. Exporting the resolved child id would make the
  causal chain direct.

## release-f85a6c6 (lead, 2026-12-09)

Clean-tree Release acceptance pass on `engine/runtime-demo` @ `f85a6c6` (runtime P1–P4,
OwnerBinding, acceptance bundles, receiver gap fix `311ac10` and B1 fix `39d43eb`), run by
the runtime worker with `run_demo.py` per scenario; copied unchanged from its
`build/rt-acc4/`. All 12 scenarios passed, 363/363 checks: first-trade 27, first-trade-t0 27,
refusal 30, equity-route 11, two-segment 38, denomination 41, twap-cl 34, vwap-cl 34,
twap-nes 34, vwap-nes 34, deep-depth2 27, deep-depth1 26. No diagnostic patch applied.
Binaries: atlas-engine `b3b2676f…9779`, atlas-marketlab `502fec03…3f59` (`summary.json`).
`credential_reference` values are lab reference labels, not credentials.
Supersedes `release-d43774d` (pre-fix) and `experiment-rptseq-d43774d` (diagnostic only).

## release-e60307c (lead, 2026-12-09)

Clean-tree Release acceptance on `engine/runtime-wiring` @ `e60307c` (runtime review fixes
T3c/T3d, core fixes T10 `e9370ca` and T10b `cac9fa9`: source-dependent invalidation,
catalog-reference friction, per-child wave fences, journal v4). Copied unchanged from the
runtime worker's `build/wf-acc2/`. 12/12 scenarios, 367/367 checks (denomination 45 incl.
exact planner friction 26.75 vs 37.00 USD). atlas-engine `e678e559…bfa5`, atlas-marketlab
`502fec03…3f59`. No `wave.late_fence` in any scenario; the denomination 3-child wave now
reconciles only after child 3's PublicationFence (export seq 108-110; previously seq 99,
before child 3's frames). Supersedes `release-f85a6c6`, whose core journals are ATJR v3 and
are refused by the v4 replayer.

## release-74f9f12 (lead, 2026-12-09)

Clean-tree Release acceptance on `engine/runtime-followups` @ `74f9f12` (runtime T3e
`9e854b6`: gateway.event `child` from the core decision for the frame, plus per-input
`decisions`; core T10c `9e311f0`: wave-lifetime BLOCKED backstop, exact report-fence credit,
late group fail-closed, state digest layout 3, journal ATJR v5). Copied unchanged from the
runtime worker's `build/fu-acc2/`. 12/12 scenarios, 367/367 checks. atlas-engine
`60a020e2…f255`, atlas-marketlab `502fec03…3f59`. No `wave.blocked`, `wave.late_execution`,
`wave.late_fence`, `execution.quarantined`, `account.fenced` or `candidate.quarantine` in
any scenario; waves reconcile 0.6–10.2 ms after private resolution (5 s wave lifetime).
Every report frame (types 9, 10, 14) now carries `child`; `request` stays empty on type-10/14
frames (no request id in the gateway payload). Supersedes `release-e60307c`, whose core
journals are ATJR v4 and are refused by the v5 replayer.

## release-a9d0ab8 (lead, 2026-12-09)

Clean-tree Release acceptance on `engine/int-stage` @ `a9d0ab8` (= local engine/integration
checkpoint): core T10d (state digest layout 4, journal ATJR v6, no re-cancel of rejected
cancels, refresh before wave expiry), runtime T3f (receiver unrecovered-gap reasons on
market.commit/gates/books) and T3g (`atlas-engine --replay`, with the T7i strictness fix),
verification T6b (independent journal reader, new `fence-uncovered` scenario), and
`run_demo.py` now replaying every scenario's core journal through the real reducers with the
recording binary. Copied unchanged from the lead's `build/final2-acc/` (container
atlas-stage). 13/13 scenarios, 521/521 checks. atlas-engine `8d0d5860…41bb`, atlas-marketlab
`502fec03…3f59`. Every scenario's `journal.replay` is VERIFIED (exit 0, ATJR v6, 0
mismatches, digest_match true), including `fence-uncovered`, whose core stop ends FAILED
(SHUTDOWN_DRAIN_TIMEOUT) after exactly one `wave.blocked` FENCE_NOT_COVERED with holds kept.
Binary journals (`core.atjr`, `receiver.atjr`) stay in the run directories and are not
committed; each row records the journal SHA-256 and final state digest. Supersedes
`release-74f9f12`, whose ATJR v5 journals are refused by the v6 reader.

## release-43e8a25 (lead, 2026-12-10)

Clean-tree Release acceptance on `engine/int-stage2` @ `43e8a25` (C++ identical to
`cd8842b`; the commits after it change only Python checks and docs). The run used the
binaries built at `cd8842b`: atlas-engine `3758f213…f2e0`, atlas-marketlab `502fec03…3f59`.
The round adds:

- receiver §6.4 handling (T9c/T9d/T9e: CATEGORY_AFTER_FINAL; status messages carrying a
  category-final bit refused);
- the descriptor-pool read-race fix (T10h/T10k: copies outside the pool lock, bounded
  contention retry, every residual unreadable payload reported, SLOT_LEAKED);
- live readiness export (T10f/T10i/T10j: live `trading_ready`, `reached_running`,
  `failed_gates`, per-owner `withdrawal`/`cause`/`worst_synchronization_state`,
  post-RUNNING `readiness.gates` lines and the stop flush);
- core cancel-reject handling (T10e/T10g: CANCEL_REJECTED, lifetime cancel ceiling);
- two new scenarios, `gap-unrecovered` and `gap-post-running` (T6c/T6d/T6e).

Result: 15/15 scenarios, 755/755 checks. Every scenario's `journal.replay` is VERIFIED
(ATJR v6, digest_match true), and the journal mutation self-test passes 15/15. New checks in
every scenario:

- Readiness truthfulness: self-consistent lines, the final live `trading_ready`, the
  degradation line and the owner's cause/withdrawal/worst, and the stop flush.
- Receiver integrity: no unreadable payload, unreleased handle or ingress loss; the only
  I/O faults allowed are CONNECT_FAILED recovery-transport faults on the recovering
  owner's channel, and only in the two gap scenarios; the receiver seal and the core
  journal both succeed.

Further confirmed:

- No EVENT_INDICATOR or CATEGORY_AFTER_FINAL discard in any run.
- `unrecovered_gaps` is empty everywhere except `gap-unrecovered`. That scenario is
  owner 101's DEFINITION_STARTUP_BOUND gap and the first saved run with a non-empty list.
- In `gap-post-running`, owner 101 ends with `withdrawal` RECOVERY_EXHAUSTED, `cause`
  AUXILIARY_TAIL_EVIDENCE and worst FAILED. All three recovery attempts end
  RECOVERY_CONTRACT_UNAVAILABLE, with no CHUNK_CONFLICT.

A first attempt at `3d7a6c0` failed three of the new checks, none of them an engine fault.
The run is kept in the lead's `build/int2-acc-1/` and not committed. `first-trade-t0` stops
57 ms after RUNNING, so its healthy line coalesces into the stop flush through the
documented 250 ms spacing. The two gap scenarios each end one refused recovery attempt on
the ALRC transport deadline. `43e8a25` bounds both allowances, and nine injected faults are
still caught.

Copied from the lead's `build/int2-acc/` (container atlas-int2-build) without the
mutation-test logs. Binary journals stay in the run directories. Supersedes
`release-a9d0ab8`.

## release-1d1c032 (lead, 2026-12-10)

Clean-tree Release acceptance on `engine/int-stage2` @ `1d1c032`. Its product C++ is
identical to `4acba6f`, where validation part A ran: the commits after that change only
comments, Python checks, tests and docs. The rebuilt Release binaries hash the same as
at `4acba6f`: atlas-engine `290eb36f…7d99`, atlas-marketlab `502fec03…3f59`. The round adds:

- bounded receiver I/O faults with exact counts (T10l: 64 retained rows, exact total and
  per-IoError `io_fault_counts` in status and `receiver_seal`, book-row `cause`);
- deferred core releases (T10o: a contended release is queued and retried, never doubled;
  RELEASE_REFUSED; `releases_deferred`/`releases_pending`);
- sticky receiver FAILED per strict §8.5 (T9f/T9g: no in-run exit after exhaustion,
  install refused while FAILED, generated attempt ids for SBE results);
- core parent reason AWAITING_FILL_GROUP and refusal of history contradicting a native
  terminal cumulative (T10m/T10n);
- md-native-live bounds scaled by ATLAS_TEST_TIMEOUT_SCALE (T6f).

Result: 15/15 scenarios, 802/802 checks. Every scenario's `journal.replay` is VERIFIED
(ATJR v6, digest layout 4) and the journal mutation self-test passes 15/15. The new checks:

- In both the last status and the stop seal, `io_fault_count == sum(io_fault_counts) ==`
  the row count, and every count is zero except CONNECT_FAILED on the recovering owner's
  channel in the two gap scenarios.
- Status and projection book rows carry their owner's `withdrawal` and `cause`.
- No receiver recovery result is OK, and gap-scenario attempt results are matched by
  `(attempt_id, request_id)`.

Further confirmed:

- Every receiver seal succeeds. `releases_deferred` and `releases_pending` are 0
  everywhere, so the live deferral path was not exercised; T10o rests on its unit tests
  and mutation run.
- The only I/O fault in any run is one CONNECT_FAILED "ALRC read missed the transport
  deadline" on channel 101, in `gap-unrecovered` and `gap-post-running`. There is no
  SOCKET_FAILED, RELEASE_REFUSED or SLOT_LEAKED.
- No AWAITING_FILL_GROUP, CANCEL_REJECTED, NATIVE_TERMINAL_HISTORY_CONFLICT,
  LATE_GROUP_AFTER_NATIVE_TERMINAL or TERMINAL_HISTORY_EXCEEDED appears in any run.
- The projection (accounts, orders, fees, cash) matches `release-43e8a25` exactly in all
  15 scenarios, apart from timestamps and ids. The one difference is `core_seq` in
  `two-segment` and `vwap-nes`: the number of core inputs before stop, which has always
  varied between runs (two-segment 88–192 across checkpoints).

Copied from the lead's `build/int3-acc/` (container atlas-int2-build) without the
mutation-test logs. Binary journals stay in the run directories. Supersedes
`release-43e8a25`.

## release-f73fce9 (lead, 2026-12-10)

Clean-tree Release acceptance on `engine/int-stage2` @ `f73fce9` (round 4), with the
same validation at that revision: Debug and Release full ctest 83/83, ASan+UBSan targeted
58/58, format, check_contracts (build and catalog-contract-v2 corpus), make_bundles
--check and `test_demo_bundles.py --probe` (all 14 bundles admitted by the real core
loader). Binaries: atlas-engine `f0fdbc08…fa0d`, atlas-marketlab `7c98f420…698c`. The round
adds:

- the proposed scenario tag `atlas-scenario/2` (v3 vocabulary only; Proposed in
  `docs/contracts/ownership.md`) admitting the marketlab faults FENCE_DROP and LATE_GROUP
  (T11b), and three tag-three fail-closed bundles (T11c/T11d/T11e). No released contract
  byte, released evidence or older bundle changed;
- the ledger quarantine reason as `execution.quarantined` detail and decision code
  EXECUTION_QUARANTINED (T10q), the `account:fenced` readiness gate and decision-code
  precedence (T10r), and `gateway.event` `control`/`outcome` export fields (T11f).

Result: 18/18 scenarios, 1002 checks, 0 failed. Every `journal.replay` is VERIFIED (ATJR
v6, digest layout 4) and the journal mutation self-test passes 18/18. The fault scenarios:

- `fence-missing`: the BUY 1 child fills with no PublicationFence; `wave.blocked`
  FENCE_MISSING, holds kept, parent never terminal, stop FAILED SHUTDOWN_DRAIN_TIMEOUT;
  economics equal first-trade; no account fence.
- `late-group`: the late group (cumulative 2 of original 1) is refused by the real ledger:
  decision COMMITTED EXECUTION_QUARANTINED, `execution.quarantined` EXECUTION_HISTORY_GAP,
  `account.fenced` FINANCE_ACCOUNT_FENCE, finance revision unchanged, economics equal
  first-trade, `failed_gates` `["account:fenced"]`, follow-up submit 503 ACCOUNT_FENCED.
- `late-group-within`: child original 5 fills 2 under a client-frame hold, parent
  CANCELLED_WITH_RESIDUAL; the late group (2 → 4 ≤ 5) is posted by the ledger, then
  decision FAULT LATE_GROUP_AFTER_TERMINAL, `wave.late_execution` AFTER_RECONCILED,
  `account.fenced` TERMINAL_HISTORY_EXCEEDED, position +4 / fees 4.00 / cash 999,996.00,
  `failed_gates` `["session:0:frozen", "account:fenced"]`, follow-up submit refused.
  Timing precondition margin (authorize → cancel commit) is printed in `checks.json`.

Further confirmed: for the 15 scenarios shared with `release-1d1c032`, the projection's
orders, parents, fills, reservations, wallets, finance revision and account fences are
identical apart from ids and timestamps (`core_seq`, the number of core inputs before
stop, varies as before). EXECUTION_QUARANTINED, LATE_GROUP_AFTER_TERMINAL,
TERMINAL_HISTORY_EXCEEDED, FENCE_MISSING and `account:fenced` appear only in their fault
scenarios; no AWAITING_FILL_GROUP, CANCEL_REJECTED or *_NATIVE_TERMINAL code appears.

Copied from the lead's `build/int4d-acc/` (container atlas-int4-build) without the
mutation-test logs; the three fault scenarios also keep `marketlab.truth.jsonl` (the
simulator's dispatch record of the fault). Binary journals stay in the run directories.
Supersedes `release-1d1c032`.

## release-e36ab05 (lead, 2026-12-11)

Clean-tree Release acceptance on `engine/int-stage2` @ `e36ab05`. That is the merge of
`engine/source-run-manifest` (T11g `aaf293d` and its review fixes `f8b6228`); its tree
equals `f8b6228`. Validation at that source: Debug and Release full ctest 84/84,
ASan+UBSan targeted 59/59, format, check_contracts (build and catalog-contract-v2 corpus),
make_bundles --check, and `test_demo_bundles.py --probe` (all 14 bundles admitted by the
real core loader). Binaries: atlas-engine `6be1777c…6833`, atlas-marketlab `faf0a78d…fabfc`.

The round implements the V2 run-manifest agreement with the simulator owner:

- a v3 shared bundle may carry the source run manifest as `SOURCE_RUN_MANIFEST`. It is
  required when any channel selects recovery mode V2, and must equal the bundle
  CONFIGURATION exactly apart from `kind` and `artifacts`;
- the receiver companion must bind the same bytes;
- the v3 SharedBundle artifact bound is raised to 64.

The demo bundles still use mode V1 and carry no manifest. Only the three tag-three bundles
were resealed, for the regenerated v3 schema bytes; their scenarios are unchanged.

Result: 18/18 scenarios, 1002 checks, 0 failed. Every `journal.replay` is VERIFIED, and
the journal mutation self-test passes 18/18.

Compared with `release-f73fce9`, wallets, fills, account fences and lifecycle are
identical in all 18 scenarios (ids and timestamps excluded). The only difference is in
`two-segment`, where the two concurrent parents received their reservation and wave ids
in the opposite order; amounts and statuses are equal.

Copied from the lead's `build/int5-acc/` (container atlas-int5-build), with the same file
set as `release-f73fce9`. Supersedes `release-f73fce9`.

## release-cab2a78 (lead, 2026-12-12)

Clean-tree Release acceptance on `engine/int-stage2` @ `cab2a78` (integration round 6), on
top of `release-e36ab05`. The round merges:

- Richard's `marketlab/v2-recovery` `55795b6`: the simulator side of recovery mode V2. The
  publisher takes `run_manifest_sha256` from the bundle's `SOURCE_RUN_MANIFEST` and refuses
  a V2 aggregate unless the cut is the last complete message of its packet;
- PR #7 `aryan/demo-stack` `8732627`: the demo compose stack, packet-capture audit and
  three-host lab (deploy/ only);
- PR #8 `miguel/api-and-analytics` `0272c93`: the `atlas_api` HTTP/SSE library (not yet
  wired into the engine), the dashboard bridge `dashboard/server.py`, the analytics
  pipeline, and the API/data owner sign-offs in `docs/contracts/ownership.md`;
- `310fe61` (macOS libc++ build fix in `engine_replay.cpp`) and `cab2a78` (independent-review
  fixes: the `BUILD_TESTING=OFF` configure, formatting, an `atlas_api` event-slot race,
  test synchronization, dashboard path containment, and the compose dashboard profile).

Validation at that source: Debug and Release full ctest 85/85, ASan+UBSan targeted 60/60,
format, check_contracts (build and catalog-contract-v2 corpus), make_bundles --check,
`test_demo_bundles.py --probe`, the dashboard unit tests, and a `BUILD_TESTING=OFF`
configure. `analysis/test_pipeline.py` needs duckdb, which is not in the pinned offline
image; its result is the API/data owner's own run. Binaries: atlas-engine `6be1777c…6833`
(unchanged from `release-e36ab05`), atlas-marketlab `2b936b28…7190be`.

The demo bundles still bind recovery mode V1 (the shared-contract row in ownership.md is
Proposed), so the simulator's V2 path is exercised by `marketlab-scenario_v3` only.

Result: 18/18 scenarios, 1002 checks, 0 failed. Every `journal.replay` is VERIFIED, and
the journal mutation self-test passes 18/18.

Compared with `release-e36ab05`, wallets, fills, account fences and lifecycle are
identical in all 18 scenarios (ids and timestamps excluded). The only difference is again
`two-segment`: the two concurrent parents received their reservation, wave and child ids
in the opposite order, and the final `core_seq` is 110 rather than 106. Amounts and
statuses are equal.

Copied from the lead's `build/int6-acc/` (container atlas-int6-build), with the same file
set as `release-e36ab05`. Supersedes `release-e36ab05`.
