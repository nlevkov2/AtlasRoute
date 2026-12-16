# AtlasRoute engine demo — durable status

Purpose: the lead integrator's single durable record for the small real trading-engine
demo. It lists scope, the exact integration revision, task ownership, worker branches,
source-bound validation results, decisions, blockers and the next executable commands.
Authority: `/Users/natelevkov/AtlasRoute/overnight-engine/CONTROLLER.txt` (standing
authorization) and `CONTEXT.txt` (handoff snapshot). Re-read both after any compaction.

Last updated: 2026-12-16 (lead session; main consolidation branch `integration/main-consolidation`, see `docs/demo/MAIN_CONSOLIDATION.md`).

## Demo scope (agreed, engine side)

1. Runnable host wiring real receiver, ticker, planner, ledger financial port, gateway,
   OMS/core; config, start, commands/timers/events, evidence, clean stop; CLI.
2. Real orders through two independent simulated market-segment gateways (second-segment
   direct-instrument coverage in the ticker).
3. One legal deeper local implied construction finding executable liquidity absent from
   the displayed implied book, from public received data and catalog recipes.
4. Existing TWAP and static-VWAP grants drive real child submissions/fills/remaining/reservations.
5. Small enumeration of legal contract-denomination alternatives in consistent economic units.
6. Engine observability export (exact events, causal IDs, timing, clock scope) for Miguel.
7. Minimal projections (books, decisions, orders, fills, positions, fees), repeatable
   startup/scenario commands and saved run artifacts.

Excluded this delivery: fractional ETF/broker, adaptive VWAP, broad options/FX, multi-currency,
dynamic UDS, production certification, exhaustive products, comprehensive reconnect/
account-snapshot recovery. Unsupported operations must be refused safely.

## Integration revision

| Item | Value |
|---|---|
| Integration branch | `engine/integration` (worktree `/Users/natelevkov/AtlasRoute/worktrees/engine-integration`) |
| Published tip (origin `engine/integration`) | `9c6e611` — promoted 2026-12-09 after hosted run 48285054155 (all 5 jobs) + acceptance + review T7e |
| Local integration tip | staging `engine/int-stage2` @ `cab2a78` + status/evidence commit (round 6: Richard `marketlab/v2-recovery` 55795b6, PR #7, PR #8, macOS fix 310fe61, review fixes cab2a78; reviews T7ae/T7ae-2; acceptance `evidence/engine-demo/release-cab2a78` 18/18, 1002 checks). Previous: `e36ab05` + status/evidence commit (round 5: T11g v3 SOURCE_RUN_MANIFEST, reviews T7ad/T7ad-2; acceptance `evidence/engine-demo/release-e36ab05` 18/18, 1002 checks). Earlier: `f73fce9` + evidence `98e3391` (round 4, release-f73fce9). Earlier: staging `1d1c032` + status/evidence commit (round 3: T10l/T10o receiver I/O fault bounds and deferred releases, T9f/T9g sticky FAILED per strict §8.5, T10m/T10n core AWAITING_FILL_GROUP and native-terminal history refusal, T6f md-native-live scaling, lead integration commits; reviews T7r–T7w with no demo-path blocker; acceptance `evidence/engine-demo/release-1d1c032` 15/15, 802/802). Previous local tip: staging `43e8a25` + status/evidence commit (round 2: T6c/T6d/T6e scenarios, T9c/T9d/T9e receiver §6.4, T10e/T10g core cancel-reject, T10f/T10i/T10j live readiness export, T10h/T10k pool read race, lead integration commits; reviews T7k–T7q with no demo-path blocker). Previous local tip 99f8094 (staging a9d0ab8) |
| Main consolidation | branch `integration/main-consolidation` (worktree `/Users/natelevkov/AtlasRoute/worktrees/main-consolidation`) = `5c64022` + revision record + merge of PR #10 `7a32ea1` (includes PR #9 `64c9284`); differs from `5c64022` only in `deploy/` and `docs/demo/MAIN_CONSOLIDATION.md`. One PR into `main`; merge gate: local checks, independent review, hosted CI (blocked by the spending limit) or Nate's explicit decision |
| Checkpoint push | local tip pushed to `origin/engine/demo-baseline` (no push trigger → no hosted run). Origin `engine/integration` stays at 9c6e611 until hosted CI on the new revision is possible: **hosted validation PENDING** (Actions allowance exhausted; paid usage not authorized) |
| Composition | 28851d7 → merge receiver-simulator `1d462ca` → core-oms `1ca0f58` → ledger-risk `0086224` → ticker `59f0c6b` → gateway `c17bf4a` |

## Preflight (2026-12-08, lead)

- Prior worker sessions (Claude, in worktrees core-oms, gateway, ticker, ledger-risk and the
  main checkout) had all delivered final reports and were idle at their prompts; none were
  editing. Their uncommitted work was adopted and committed on the owning branches below.
  Codex daemons exist on the host but none had a cwd in a component worktree except the
  old draft checkout `/Users/natelevkov/Documents/ChatGPT/AtlasRoute` (never used as source).
- Containers `atlas-boundary-build` and `atlas-gateway-build` (sleeping, owned by the
  earlier gateway worker) were left untouched. `firerisk-mysql` and other unrelated
  containers untouched.
- No branch protection API (private repo, free plan): merges are governed by this policy.

### Commits made from adopted work

| Branch | Commit | Content | Recorded validation (source-matched by the worker) |
|---|---|---|---|
| integration/receiver-simulator | `82442c5` | Finished staged merge of options-fx `99c7469` + receiver fixes (epoch-stamped loss, shutdown ALRC bytes, per-connection recovery buffers, unclamped GBI) | 45/45 Debug/Release/ASan, format, contracts, fuzz smoke (Rosetta); TSan not run |
| integration/receiver-simulator | `1d462ca` | Merge of `7f624aa` (marketlab watch viewer + demo scenario), clean | not yet built — covered by integrated build |
| engine/ticker | `59f0c6b` | implied/ ticker plant BASIC_CL_DEPTH1_V1 + review fixes | Debug/Release/ASan 8/8; manifest digest `dd910cf9…77b4` re-verified equal at commit time |
| engine/gateway | `c17bf4a` | engine_io host, order_gateway client, core boundary suite | Debug 52/52 (with real core + FakeFinance), order_gateway label 9/9 Release/ASan |
| engine/core-oms | `1ca0f58` | Boundary: previous_report_seq coverage proof, outcome revisions, resume control (on top of PR #5 `33bf486`) | Core Debug 50/50, isolated 7/7 Release/ASan |
| engine/ledger-risk | `0086224` | (already committed, PR #6) ledger + LedgerFinancialPort adapter | focused Debug/Release/ASan |

## Tasks

| ID | Task | Owner | Base | Status |
|---|---|---|---|---|
| T0 | Preflight, adopt/commit worker output, compose baseline | lead | — | done (local) |
| T1 | CI collector ownership repair (PR #4) + propagate storage fix | engine-ci worker; worktree `worktrees/ci-repair`, branch `ci/collector-ownership` | `4deb60c` | done: `f124eb8` (chown step + `tools/ci-collect-logs.sh`; local ownership regression passes). integration/catalog-ci fast-forwarded and pushed (PR #4); merged into engine/integration as `d61d8f2`. Hosted run pending |
| T2 | Integrated Debug/Release/ASan build + ctest of composed baseline | lead, container `atlas-int-build` | `679253b` (sources; d61d8f2 adds only CI/evidence/docs) | Debug: build 705/705, ctest 72/72, format-check + check_contracts PASS. Release/ASan running |
| T3 | Engine host | engine-runtime worker; branch `engine/runtime-host` (pushed) | `679253b` | phase A/C done `dc841b4`: atlas-engine host + core fixes F1/F2(min)/F3/F6/F7/P1–P3 (`ae2b3bd`,`b4edd55`). Live: refusal 9/9, equity-route (2 sessions READY_NEW) 10/10, first-trade 6/10 — no liquidity (t=0 PLACE precedes definition loop). T3b (equity+depth-2 wiring, core rekey, alternatives export, TWAP/VWAP CLI) on `engine/runtime-demo` from `32078de`: running |
| T4 | ES/MES/NES direct + one depth-2 construction | engine-implied worker; branch `engine/ticker-demo` (pushed) | `679253b` | done `01c8d37`,`44f969c`: DEEP_CL_DEPTH2_V1 (recipe 7∘47, 70.00×3 hand-checked) + LAB_EQUITY_DIRECT_V1 (nano 100/10/1 from catalog profile); 9/9 Debug/Release/ASan. T4b OwnerBinding mapping on `engine/ticker-owner` from `32078de`: running |
| T5 | DenominationPlanner (PlannerPort) + TWAP/static-VWAP grant→child verification | engine-planning worker; branch `engine/planner-demo` | `679253b` | done: `610e7ee` (pushed). planner-denomination 25 cases + schedule-chain 4 cases pass Debug/Release/ASan; E=27 → 2 MES+7 NES $0.95 vs $1.35; E=127 → 1 ES+2 MES+7 NES $3.55 vs $3.95; TWAP [6,7,7,7], VWAP [2,6,10,9]. Core findings P1–P4 routed to runtime. Merge pending (after Release/ASan) |
| T6 | Demo fixture bundles (liquidity after definitions, equity depth, depth-2 native_depth 2, TWAP/VWAP) + acceptance + RUNBOOK | engine-verification worker; branch `engine/demo-acceptance`; owns `scenarios/engine-demo/` (bundles, run_demo.py), `tests/acceptance/`, `evidence/engine-demo/` | `32078de` | `dcdf413`,`d185ee1`,`22e1f0c` (merge 311ac10),`d43774d`,`55beecd`: 8 bundles (events ≥1.5 s; reproducible), hand expectations, run_acceptance.py, RUNBOOK, evidence/engine-demo/release-d43774d. Release: refusal 30/30, equity-route 11/11 PASS; first-trade & first-trade-t0 25/27 — real ack+fill, ledger exact (pos +1 M03, fee 1.00, margin 5,000, gross 70,000) but parent never FILLED / stop SHUTDOWN_DRAIN_TIMEOUT (B1). Others blocked on P1–P4. Uncommitted receiver diagnostic (B1 patch) → first-trade 27/27, twap-cl 45/46. |
| T9 | Receiver fail-open: material data dropped for DEFINITION_MISSING then instrument republished VALID/LIVE with empty book → must stay INVALID/GAP until recovery | receiver-fix worker; branch `engine/receiver-definition-gap` | `32078de` | `9009290` (all discarded material events hold an unrecovered gap; INVALID/GAP until covering recovery) + `311ac10` (spec §5 startup buffering → FROM_PACKET_ONE builds t=0 book). Debug md-* 31/31 @9009290; md-native-state 22/22 @311ac10; full matrix finishing; NEW B1: trade-summary rows consume report numbers but BookStore continuity counts only book ops → every trade event refused REPORT_CONTINUITY. Assigned to receiver worker (same branch). |
| T7 | Independent review of integrated baseline / feature commits | engine-review | per commit | T7a (d61d8f2) done — findings below; routed |
| T8 | Ledger lifetime debit = cumulative positive increments (100→200→110→180 ⇒ 270) + review F3/F4 adapter | ledger-fix worker; branch `engine/ledger-lifetime-debit` | `679253b` | done: `979ac5d` (T8), `7f9f26c` (F3 pending-replacement no longer account-fences; integrity quarantine does; F4 fenced_parents mapped). ledger/correction/adapter 4/4 Debug/Release/ASan. State digest tag → atlas-ledger-state/2 (in-process only). Pushed; merge pending |

## Review T7a findings (baseline d61d8f2) and routing

Verdicts: checkpoint accept (unvalidated beyond Debug); integrated demo NOT ready (no host; no CoreRuntime+LedgerFinancialPort test).
| ID | Finding | Owner |
|---|---|---|
| F1 | Publication fence carries LAB source + native channel cuts (marketlab exchange.cpp:431-437); core requires all watermarks (oms.cpp:1421-1429) but receives only native cuts → filled waves never reconcile, parent never FILLED, stop drain timeout. Fix: require only subscribed public channels. **Blocks first-trade completion.** | runtime (execution/) |
| F2 | Core candidates keyed by target only (oms.cpp:1291); side/identity collisions; invalidations applied after inserts. | runtime (min: one row per target/side; preferred rekey) |
| F3 | Adapter conflates pending-replacement with integrity quarantine (account_fence); core ignores account_fence in group/correction/native/transport paths. | ledger worker (adapter) + runtime (core) |
| F4 | Adapter never fills FinancialDelta.fenced_parents. | ledger worker |
| F5 | Stale views inflate shared capacity (max over views); host must emit withdrawals. | runtime + implied |
| F6 | Gate sums delivered_progress without basis check; ticker labels lots as parent basis. | runtime (gate), implied (NANO progress), planner (check) |
| F7 | Zero-fill IOC wave re-releases full authority without backoff. | runtime |
| Host | ack_applied after every commit; adapter clock == core txn clock domain. | runtime |
| Docs | Stale claims in execution/INTEGRATION.md and execution/README.md after merge. | runtime |

## Demo acceptance milestone (2026-12-09)

Runtime branch `engine/runtime-demo` @ `f85a6c6` (merges OwnerBinding 027346e, acceptance
55beecd, receiver 302e68d) — clean-tree Release acceptance: 12/12 scenarios, 363/363 checks
(evidence/engine-demo/release-f85a6c6). Merged into local engine/integration (merge commit
after b0a42de; tree differs from f85a6c6 only in CI/docs/evidence). Runtime also fixed a
silent bug: main.cpp always injected the direct planner (denomination ignored) — 1d1c5a2.
Known: denomination friction convention differs (planner 10.00 vs 19.00 fees-only vs
expectations 26.75 vs 37.00 vs 7000.00 reference) — choice identical; under review T7c.
Two late gateway frames (types 9, 14) map to no child. Still one parent per (target, side).
Local validation of merged tree (code == f85a6c6; later commits docs/evidence only):
Debug full ctest 76/76, format-check PASS, check_contracts PASS (2026-12-09).
T7c runtime review (32078de..f85a6c6): integration-safe for the 12 accepted scenarios, no
demo-path blocker on that path; should-fix before claiming fail-closed/economics beyond
static books:
  F1 implied row survives when a *source* (not target) instrument is withdrawn — core
     erases target views only (oms.cpp:1299/1323) and host republishes after worker
     results in the same turn; quarantine filters targets only → possible child on a GAP
     source within one turn.
  F2 Pref frozen from each instrument's own best quote → price term always 0; spec §538 +
     catalog FinancialAdmission.reference anchors (7000) give 26.75 vs 37.00 (expectations
     correct, planner 10.00 vs 19.00 misleading); counterexample picks MES costing 38.50 more.
  F3 Pref never exported; F4 every source packet withdraws rows/supersedes jobs (liveness);
  F5 job.dispatched lacks per-action detail; F6 CLI silently defaults (unknown algorithm
     → IMMEDIATE, bad guard dropped); F7 unresolved gateway frames export empty child,
     terminal OrderReport classified STALE_REPORT; F8 native_depth 0 still publishes
     depth-1 rows; F9 core CandidateKey omits composed chain; F10 single-member profile
     named path uses basis units.
Decision: fix F1–F10 locally before the one hosted checkpoint (budget: one run per stable
revision). T3c runtime worker (branch engine/runtime-fixes from 6cb958e): engine-side F1,
F2–F6, F8, F10, README. T10 core worker (branch engine/core-source-invalidation from
6cb958e): core F1, F9, F7 adapter child identity + STALE_REPORT check.
T3c DONE `34d79d8` (merged locally): F1 engine (rows withheld/forgotten when target, any
consumed instrument or source is quarantined/withdrawn; market-driven publication before
gateway/worker inputs in the same turn), F2 Pref from catalog admission references
(planner now 26.75 vs 37.00; counterexample test picks 10 NES 12.50 over 1 MES 51.00), F3
`parent.references` event + projection, F4 withdraw only on decision-relevant change
(TWAP/VWAP withdrawals 7→1 per run), F5 job.dispatched action_rows, F6 strict CLI, F8
native_depth 0 refused, F10 single-member profile via basis path. engine-host 24/24 Debug/
Release/ASan; format PASS; clean Release acceptance 12/12, 367/367 (denomination +4
exact friction checks). Observation: first planning job sometimes misses the ~10 ms
deadline under emulation and is re-dispatched once (all scenarios pass).
T10 DONE `e9370ca` (merged locally → `6dc8adc`): F1 core erases views whose target/
consumption/sources name an invalidated instrument, supersedes dependent jobs
(SOURCE_INVALIDATED), gate refuses dirty sources (SOURCE_UNAVAILABLE); F9 composed chain in
CandidateView/CandidateKey; F7 ClientEvent child_id/request_id filled for report and
duplicate frames; DEFECT FOUND: terminal OrderReport after a full fill was classified
STALE_REPORT and its publication fence dropped (wave could stay public-pending holding
locks) → now TERMINAL_REPORT_CONFIRMED. Debug core/gateway/engine-host/contracts 18/18,
ASan targeted 14/14, format + check_contracts PASS. Not run by T10: Release, TSan, full
ctest, live acceptance.
Next: T3d runtime (branch engine/runtime-wiring from 6dc8adc) fills composed chain on both
sides, forgets source-dependent signatures, verifies child linkage live, then full Debug/
Release ctest + ASan targeted + 12-scenario acceptance. T7d review of e9370ca: SAFE TO INTEGRATE (no regression), but:
  W1 [pre-existing, demo path, CONFIRMED by lead in release-f85a6c6/denomination] a
     multi-child wave reconciles before every executed child's fence (wave.reconciled
     seq 99; child 3's frames incl. fence at 101-105) → source holds/locks released before
     public depletion is covered (spec core-oms §5.3). Fix before checkpoint.
  W2 F9 inert end to end (ticker never fills composed_recipes) — in T3d.
  W3 journal/digest format changed without version bump; W4 TERMINAL_REPORT_CONFIRMED too
     broad (NOT_SENT child, repeated status events); W5 INTEGRATION.md overstates F7 demo
     impact; host `child` should stay core-resolved (T3d); depth-1 chain rule (empty).
T10b DONE `cac9fa9` (branch engine/core-wave-fences from 6dc8adc): W1 per-child
`fenced_through`, wave reconciles only when every executed child is fenced; late fence →
`wave.late_fence` (DUPLICATE or CONFLICT→quarantine); W3 journal v4 (v3 refused
UNSUPPORTED_VERSION), schema core input 13, digest layout tag 2 incl. candidate_generations;
W4 NOT_SENT_CHILD_REPORTED, DUPLICATE_TERMINAL_REPORT, TERMINAL_HISTORY_CONFLICT; chain
required at depth ≥2, empty ≤1. Debug full 74/76 — expected dependents: ticker-deep-equity
(depth-2 views lack chain until T3d) and engine-host fixture (BookViewRef default validity →
SOURCE_UNAVAILABLE, test from 34d79d8). ASan targeted 9/10 (same engine-host), format +
contracts PASS. Note: prior v3 core journals in evidence no longer replay (refused, not
misdecoded). Runtime worker merging cac9fa9 into engine/runtime-wiring and closing both.
T3d DONE `752b516`+`85fc1ad`(merge cac9fa9)+`e60307c`: chain filled at depth ≥2 (deep-depth2
exports composed [7,47]), source-dependent forget, core-resolved `child`, fixture fix,
README ATJR v4. Merged into engine/integration. Validation at e60307c: Debug full 76/76,
Release full 76/76, ASan/UBSan targeted 19/19, format + check_contracts PASS; Release
acceptance 12/12, 367/367 (evidence/engine-demo/release-e60307c); no wave.late_fence; the
3-child wave now reconciles after child 3's fence. Remaining empty: `request` on type-10/14
frames (no request id in payload); `child` on the wave-closing fence frame (core events name
the parent).
Promotion plan: push to origin engine/demo-baseline (no push trigger) + ONE workflow_dispatch
run; independent review T7e of cac9fa9/752b516/e60307c in parallel; on both green, push
origin engine/integration and cancel the duplicate push run of the identical SHA.
Hosted: run 48285054155 (workflow_dispatch, engine/demo-baseline @ 9c6e611) SUCCESS, all 5
parallel jobs on native x86-64: linux-debug 76/76 + format-check + check_contracts PASS;
linux-release 76/76; linux-asan-ubsan 76/76; linux-tsan 76/76 (first native TSan pass of the
full engine tree); linux-fuzz smoke PASS. Wall time 10:49→11:32 UTC (~43 min).
PROMOTED 2026-12-09: origin engine/integration 28851d7 → 9c6e611 (fast-forward; CI on this
exact SHA + 12/12 acceptance at identical source e60307c + reviews T7b/T7c/T7d/T7e with no
unresolved demo-path blocker). PRs #5 (core-oms) and #6 (ledger-risk) now MERGED.
The push-triggered duplicate run 48292463389 on 9c6e611 was NOT started by GitHub: "recent
account payments have failed or your spending limit needs to be increased" — Actions
allowance exhausted; no minutes consumed. From here hosted validation is BLOCKED/PENDING
for every new revision (never reported as passed); billing is not to be changed.
User instruction (2026-12-09, after exhaustion): cancel running/queued hosted runs and launch
no further hosted runs; keep implementing, testing and committing locally; checkpoint pushes
continue because paid usage is confirmed blocked (GitHub refuses to start jobs); hosted
validation recorded as pending; no check bypass. Lead verified 0 running/queued runs.
Earlier worker-branch runs 48235903321, 48237262931, 48240249936, 48242007150 (old single-job
workflow, before the no-push rule) all show Debug and Release 76/76 then ASan "No space left
on device" — infrastructure, superseded by the passing parallel run on 9c6e611.
T7e final review (cac9fa9, 752b516, 85fc1ad, e60307c; 9c6e611 source == e60307c): NO
unresolved demo-path blockers. W1 closed (gate oms.cpp:1564-1575; units match; marketlab
sends one type-14 per traded order after its terminal report; scripted check over all 12
scenarios: 25/25 filled children fenced before their wave reconciled, 0 late fences, 0
quarantines). Follow-ups (should-fix, not demo path): core_resolved_child wrong for
refused/no-op frames (T3e runtime); wave-lifetime BLOCKED backstop claimed but absent,
report-fence credit max(through, historical), digest incomplete, doc nits, untested paths
(T10c core). Both branch from 9c6e611 and go in the next checkpoint, not this promotion.
T10c DONE `9e311f0` (engine/core-followups from 9c6e611): wave-lifetime expiry on an
unfenced/uncovered privately resolved wave → `wave.blocked` FENCE_MISSING|FENCE_NOT_COVERED,
holds kept, parent WAVE_BLOCKED:<reason>, later fence+cut reconciles (spec snapshot/rebase
request not implemented — no receiver request path); exact report-fence credit; late group
after terminal → wave.late_execution + quarantine LATE_GROUP_AFTER_TERMINAL; digest layout
3; journal ATJR v5 (v3/v4 refused). Debug full 76/76, ASan targeted 10/10, format +
contracts PASS. Not verified: replay of a real Release demo journal (mirrored harness used).
Runtime T3e (engine/runtime-followups from 9c6e611) merges it before the next acceptance.
(Earlier note, done: T3d extended with chain rule + core-resolved child; merged, accepted.)
T3e DONE `9e854b6` (engine/runtime-followups from 9c6e611) + merge of T10c `d5aa58e` + docs
`74f9f12`: gateway.event `child` = the single child the core's own decision for the frame
resolves (committed or duplicate-applied, known on the frame's session); refused,
quarantined, no-op and buffered frames export none; new per-input `decisions` (kind, code).
Validation at 74f9f12: Debug full 76/76, Release full 76/76 (lead), engine-host
Debug/Release/ASan 29/29, format + contracts PASS; Release acceptance 12/12, 367/367
(evidence/engine-demo/release-74f9f12): zero wave.blocked / wave.late_* / quarantine /
account.fenced; waves reconcile 0.6–10.2 ms after private resolution; every report frame
(types 9/10/14) carries `child`.
T7f review (9c6e611..74f9f12): NO demo-path blocker; T7e (a) child attribution and (b)
wave-lifetime backstop both verified fixed; fence credit, late groups, journal v5 refusal,
digest determinism and purpose comments checked. Follow-ups (not demo path): digest still
omits CoreState.candidates and SessionRow.applied_hashes (claim "every decision table"
overstated); wave re-arm re-cancels children whose cancel was rejected every 5 s; expire_wave
does not refresh first (defensive); stale host.cpp:980 ReplayBatch comment; buffered-then-
drained frames never export their own child. No end-to-end evidence of BLOCKED/late groups.
MERGED locally: engine/integration `c2d0368` (merge of 74f9f12). Hosted CI PENDING (budget);
checkpoint pushed to origin engine/demo-baseline only; origin engine/integration unchanged.
Checkpoint push: origin engine/demo-baseline c220420 → 3370144 (status + evidence on c2d0368);
no hosted run created (push trigger limited to main/engine/integration).
Running from 3370144 (local only, no pushes; containers atlas-t10d / atlas-t3f / atlas-t6b):
- T10d core (`engine/core-t10d`, owns execution/, tests/execution/): T7f findings 1-3 —
  digest coverage of candidates/applied_hashes/effects, no re-cancel of rejected cancels on
  wave re-arm, refresh before expire_wave.
- T3f runtime (`engine/runtime-t3f`, owns engine/, tests/engine/): market.commit exports the
  receiver's unrecovered-gap reason (T7b); stale host.cpp:980 comment; 12/12 acceptance.
- T6b verification (`engine/verify-t6b`, owns scenarios/engine-demo/, tests/acceptance/):
  real Release journal replay check; end-to-end wave.blocked / late-group scenarios with
  real marketlab, or exact owner-routed gap if marketlab cannot produce them.
T6b DONE `71d5301`+`aa69680` (not merged): journal_check.py (independent ATJR v5 reader:
header, CRC32C, fragments, input/decision pairing, record count, exported core.decision vs
journal) on every scenario; new real-component scenario `fence-uncovered` (FEED loss on CL
101/301 after a marker): one `wave.blocked` FENCE_NOT_COVERED ≥5 s after authorization, no
reconcile, holds [1,1,1] kept, parent ACTIVE, core stop SHUTDOWN_DRAIN_TIMEOUT (no false
seal). Acceptance 13/13, 508/508 (binaries identical to release-74f9f12). `journal.replay`
marked NOT_RUN: atlas-engine has no replay entry point → T3g. FENCE_MISSING and late-group
end-to-end need two new marketlab faults → Richard (HANDOFFS item 5).
T3f DONE `0a03974` (not merged): market.commit `unrecovered_gaps` (always present, [] when
healthy), per-owner gaps in readiness.gates/status, `unrecovered_gap` on gapped book rows;
stale host.cpp comment fixed (closes T7b gap-reason item and T7f nit 4). Debug full 76/76,
engine-host Release/ASan pass, format + contracts PASS, acceptance 12/12 367/367.
T3g running (`engine/runtime-t3g` from 0a03974; owns engine/): `atlas-engine --replay` over
real run journals through the real reducers, fail closed. T7g review of T3f + T6b running.
T10d DONE `b01722a`: digest layout 4 (candidate views, applied report hashes, full effect
bodies, full idempotency outcomes and keys, armed timers), ATJR v6 (v3/v4/v5 refused);
lifetime timer no longer re-cancels a child whose cancel was rejected; expire_wave refreshes
first. Worker: Debug full 76/76, ASan/Release targeted 10/10, format + contracts PASS.
T3g DONE `5d8a863`,`e089b40`,`1243ed8`: `assemble_core` shared by live host and replay (run
dir and journals opened only after admission); `atlas-engine --replay --config --journal`
(exit 0 VERIFIED / 1 replay failed / 2 refused); ctest engine-replay. Worker: replayed all 12
real Release journals VERIFIED with run dirs unchanged.
Reviews: T7g (T3f, T6b) NO demo-path blocker — follow-ups: no live non-empty gap export
path; mutation test manual only; fragment path unexercised. T7h (T10d) NO demo-path blocker
— follow-ups: lifetime timer never re-cancels any rejected-cancel child (spec allows retry;
DAY children only, demo children are IOC); stuck rejected child surfaces only via generic
blocker; digest is O(state) per decision. T7i (T3g + lead commits) NO demo-path blocker —
should-fix applied: VERIFIED now requires every recorded input decided (`d3c157d`). T7j
(d3c157d) NO demo-path blocker — recheck fixes applied (`64c1bd9`).
Lead integration: staging branch `engine/int-stage` (worktree worktrees/int-stage), merges
plus ATJR v6 follow-through (journal_check, tests, RUNBOOK, engine docs), fence-uncovered
owner filter (T7g nit), run_demo replays every scenario with the recording binary.
Validation (container atlas-stage, pinned image, Rosetta):
- @98bd48e (all merges + replay wiring): Debug full ctest 77/77, Release full ctest 77/77,
  ASan/UBSan targeted (core-, ledger-, engine-, order-gateway-core-integration,
  md-native-state) 14/14, format-check + check_contracts PASS.
- @a9d0ab8 (98bd48e + engine replay/test/comment and run_demo recheck changes only):
  fresh Debug/Release/ASan builds, engine-host + engine-replay 2/2 in each, format +
  contracts PASS; Release acceptance 13/13, 521/521 checks, clean tree, every scenario's
  core journal replay VERIFIED (ATJR v6, 0 mismatches) — evidence/engine-demo/release-a9d0ab8.
  (A first acceptance at d3c157d is discarded: a test compile error stopped the build, so
  binaries were stale.) Recheck exercised: intact PASS, altered journal FAIL, timed-out
  prior FAIL. TSan not run locally (emulation). Hosted: PENDING (not run — budget).
Checkpoint push: origin engine/demo-baseline 3370144 → 8ffa61f; no hosted run created.
Running from 8ffa61f (local only, no pushes; containers atlas-t10e / atlas-t9c / atlas-t6c):
- T10e core (`engine/core-t10e`, owns execution/, tests/execution/): bounded lifetime
  re-cancel of rejected-cancel children; stuck rejected child made visible (child_status
  re-arm and/or explicit parent reason); T7h test nit.
- T9c receiver (`engine/receiver-t9c`, owns tests/market_data/ and, only for a real defect,
  market_data/): T7b coverage gaps (drain fails midway, holes while held, consume-triggered
  drain, mixed trade/book RptSeq, baseline-0 trade-only, remaining discard reasons,
  unrecovered_gaps contents) and receiver nits.
- T6c verification (`engine/verify-t6c`, owns scenarios/engine-demo/, tests/acceptance/):
  live scenario with a non-empty unrecovered receiver gap (fail closed), journal mutation
  self-test wired into run_acceptance.
Round status (staging `engine/int-stage2`, worktree `/Users/natelevkov/AtlasRoute/worktrees/int-stage2`,
from local engine/integration 99f8094; nothing pushed from it yet):
- T6c DONE `afe1fc6` (code 189d1f1): `gap-unrecovered` scenario + journal mutation self-test
  in run_acceptance; worker acceptance 14/14, 569/569. Review T7k: NO DEMO-PATH BLOCKER;
  nits applied in staging `8274787` (RUNBOOK: only ALRC V2 can cover a post-commit gap;
  post-RUNNING `unrecovered_gaps: []` observability gap documented; mutation-test command
  recorded relative to ROOT). Merged at e8ccac0.
- T10e DONE `0d85403`: lifetime timer re-cancels a REJECTED cancel of any origin, bounded
  by kLifetimeCancelCeiling = 3 requests per child (CANCEL_RETRY_CEILING past it; holds,
  locks and wave kept); cancel reject arms child_status escalation; new parent blocker
  CANCEL_REJECTED. Digest layout 4 / ATJR v6 unchanged (claimed; review checks it). Worker:
  Debug 77/77, Release + ASan targeted 13/13, format + contracts PASS. Merged at 34220c6.
  Review T7l: NO DEMO-PATH BLOCKER (ceiling exact, fail-closed, digest layout 4 / ATJR v6
  claim verified). Follow-ups assigned as T10g on the same branch: pre-existing unbounded
  re-cancel of a confirmed/native-terminal child with missing fills; record/replay test
  of the new timer arms; OrderReport-carried cancel reject parity; comment fixes; edge
  tests (explicit cancel/stop after ceiling, reject of terminal child).
  T10g DONE `c78b564`: lifetime never re-cancels a native-terminal/CONFIRMED child; ceiling
  applies to every other non-none state; OrderReport-carried cancel rejection now emits
  child.cancel_rejected and arms child_status (shared `note_cancel_rejected`); Reject for
  an already-terminal child is a no-op decision CANCEL_REJECT_AFTER_TERMINAL; record/
  replay test of the escalation; edge tests. Worker: Debug 77/77, ASan targeted 13/13,
  format + contracts PASS (logs saved in its build/). Release not rerun by the worker.
  Merged at 6225389. Delta review T7l-2: NO DEMO-PATH BLOCKER (logs tie to c78b564 by
  timestamps; native_terminal set only by venue-proven terminal facts; refresh_parent
  removal leaves event order unchanged). Optional nits, deferred: (1) a native-terminal
  child awaiting its fill group shows parent reason CANCEL_REJECTED during marketlab's
  normal "already terminal" race (cosmetic; condition stays WAITING_FOR_RECONCILIATION);
  (2) a report-carried REJECTED cancel isn't tied to a request id (marketlab never sends
  it); (3) journals from 8ffa61f/0d85403 diverge under this binary (same-binary replay
  unaffected; don't re-replay release-a9d0ab8 with it); (4) a terminal child's late cancel
  reject no longer sends a status query.
- T9c receiver DONE `78bd75b` (acfb665, 6bbb359, 18e01f6): new md-native-gaps suite (14
  cases incl. every reachable discard reason); real defect fixed — §6.4 category rows after
  that category's final marker now discarded (EVENT_INDICATOR / CATEGORY_AFTER_FINAL,
  channel gap + recovery); three spec-invalid recovery test vectors corrected; md-native-live
  asserts `unrecovered_gaps == []`. Worker: Debug/Release md-* 12/12, full Debug 78/78,
  format + contracts PASS; ASan md-* 12/12 on one build, but md-native-live then timed out
  3x at the 60 s `--admit` step under host load 7.4/8 (70 s measured, expected result) —
  rerun on a quiet host at integration. Merged at c8fb508. Review T7m: NO DEMO-PATH
  BLOCKER (§6.4 reading correct; cme_publisher sets each final bit only on the category's
  last chunk on every path incl. recovery replay). Follow-ups assigned as T9d on the same
  branch: positive publisher-shape commit test, CATEGORY_AFTER_FINAL install-replay and
  multi-packet tests, uniform cross-template final bits (or documented), native_gaps
  header wording (EVENT_TIMEOUT adds no gap entry), ASan md-* evidence. Integration
  acceptance must confirm commits, `unrecovered_gaps: []`, no CATEGORY_AFTER_FINAL.
  T9d DONE `34a4545` (8c3d40d, 8829f96): behaviour change — category-final bits are
  recorded from whichever book/trade message carries them; a category-final bit on a
  status message is refused (EVENT_INDICATOR). Tests: hand-mirrored publisher shape with
  exact commit, multi-packet and install-replay CATEGORY_AFTER_FINAL, EVENT_TIMEOUT floor;
  new md-native-publisher-bytes suite feeds real CmePublisher output to the reducer.
  Worker: Debug full 79/79; ASan md-* 12/13 then md-native-live retry PASS at load ~4
  (first try DRAIN_INCOMPLETE at load 9–11); format + contracts PASS. Merged at 51505e3.
  Delta review T7m-2: NO DEMO-PATH BLOCKER (status refusal is §6.4-correct; real
  publisher writes status indicator 0x00/0x80 only). Should-fix applied by the lead in
  staging: market_data/README.md documents the test-only in-process marketlab_core link.
  md-native-live has a second load-sensitive failure mode (DRAIN_INCOMPLETE at load 9–11,
  distinct from the `--admit` timeout); native CI ASan should confirm. T9e (same branch)
  DONE `39e6686`: real-publisher test now includes a status (template-30 indicator 0x00;
  status-only event 0x80) and still commits exactly; FATAL_ERROR guard if marketlab_core
  is missing; SHA-bound logs. Worker: Debug md-* 13/13, full 79/79, format + contracts
  exit 0. Merged at cd1b94a (test/CMake only; covered by the final integrated review).
- Integrated review T7q (99f8094..cd8842b): NO DEMO-PATH BLOCKER. Cross-merge paths
  compose (unreadable latch → INGRESS_LOSS_STREAM withdrawal → cause/failed_gates; no bundle
  can trip the §6.4 refusals; readiness expectations right for all 15 scenarios; merges
  clean; ATJR v6 / layout 4 / journal_check unchanged; controller invariants untouched).
  Applied in 329f995 (Python/docs only; no C++ change since cd8842b): receiver integrity
  checks in every scenario (unreadable / unreadable_recovery / unreleased / io_fault_count /
  ingress_faults == 0, receiver_seal.success, core_journal.ok); stale RUNBOOK
  gap-post-running text; V2 wording; HANDOFFS item 6; receiver README tests table.
  Deferred (next round, C++): host status copies the whole io fault list per poll and the
  list is unbounded (S3); runner latch-order comment (N1); host comment "seal carries the
  same list" (N2); dead EngineHost::gates_hold; book rows lack `cause`; watch
  kCoreUnreadableBound under load (N8).
- Integrated validation (container atlas-int2-build, pinned image, Rosetta):
  - @cd8842b, fresh incremental builds, fail-hard: Debug full ctest 80/80, Release full ctest
    80/80 (first Release since T10g), ASan/UBSan targeted (md-, engine-, core-, ledger-,
    order-gateway-core-integration, shared) 32/32 (kCoreUnreadableBound not tripped),
    format-check + check_contracts PASS. atlas-engine `3758f213…f2e0`.
  - First acceptance @3d7a6c0: 12/15. Three new checks failed, none an engine fault:
    first-trade-t0 stops 57 ms after RUNNING, so its healthy line coalesces into the stop
    flush (documented 250 ms spacing); gap-unrecovered and gap-post-running each end one
    refused recovery attempt on the ALRC transport deadline (CONNECT_FAILED, channel 101).
    43e8a25 bounds both allowances (flush within 500 ms and lifecycle-only; CONNECT_FAILED
    only on the spec's recovery channel); 9/9 injected faults are still caught.
  - Acceptance @43e8a25 (clean tree, C++ = cd8842b): 15/15, 755/755 checks, every core
    journal replay VERIFIED (digest_match), mutation self-test 15/15; no EVENT_INDICATOR or
    CATEGORY_AFTER_FINAL discard; unreadable 0 everywhere; `unrecovered_gaps` non-empty only
    in gap-unrecovered. Evidence: evidence/engine-demo/release-43e8a25.
  - Not run: TSan (emulation; native TSan of md-native-pool, shared contracts and gateway io
    is still REQUIRED before calling the pool race-free); full ASan; hosted CI (PENDING,
    budget).
- Checkpoint: local engine/integration fast-forwarded 99f8094 → 9721b24 (staging 43e8a25 +
  status/evidence). Pushed to origin engine/demo-baseline 8ffa61f → 9721b24: workflow
  pushes trigger only main/engine/integration, and no PR has demo-baseline as head, so no
  hosted run was created (checked). Origin engine/integration stays 9c6e611: hosted
  validation PENDING.
Round 3 (from local engine/integration 0ceb7ed; staging engine/int-stage2 reused; started
2026-12-10). Disk: with the user's approval the lead deleted only the gitignored build/ of
4 more finished, merged, clean worker worktrees (a3390…, a8406…, aec74…, a883f…; each HEAD
verified ancestor of 9721b24) → 62 GiB free. Workers (isolated worktrees, base 0ceb7ed):
- T10l runtime (`engine/runtime-t10l`; owns market_data io.cpp/io.hpp/main.cpp, engine/,
  pool/io tests): bounded receiver I/O fault list + bounded status accessor + per-error
  counts (T7q S3); receiver_seal faults exported at stop (N2); runner latch order (N1);
  dead EngineHost::gates_hold; book-row `cause`; gates() cost. RUNNING.
- T9f receiver (`engine/receiver-t9f`; owns receiver*/owner_runtime*, other md headers and
  tests, market_data/README.md): receiver FAILED stickiness (no regression to GAP_DETECTED
  after RECOVERY_EXHAUSTED; spec-allowed exits kept); T7b leftovers. RUNNING.
- T10m core (`engine/core-t10m`; owns execution/, tests/execution/): T7l-2 deferred nits
  (parent reason in the terminal race, report-carried reject request id, status query after
  terminal reject); no journal/digest change allowed without stopping. RUNNING.
- T6f verification (`engine/verify-t6f`; owns tools/test_receiver_live.py + md-native-live
  test properties): diagnose md-native-live `--admit` timeout and DRAIN_INCOMPLETE under
  load; robust, honest test (receiver defects reported, not patched). RUNNING.
- T6f DONE `3760591`/`cd90454`/`32892f6` (merged at 02ac3db): md-native-live diagnosed —
  (a) `--admit` timeout = every receiver start hashes its own executable with the
  unoptimized in-tree SHA-256 (ASan 76 MB: 21 s quiet, up to 94 s at load ~16); (b)
  DRAIN_INCOMPLETE = the publisher kept sending while the slow emulated core checked its
  deadline only between 64-datagram batches (ASan admitted 308–672 datagrams). Test-only
  fix: per-step bounds × ATLAS_TEST_TIMEOUT_SCALE (default 1, validated 1–20), feed stopped
  after the receive window once all 12 sockets are bound, drain budget scaled, ctest
  TIMEOUT 600 → 2400 as a hang backstop. After: Debug 5/5 quiet, 3/3 loaded (scale 4);
  ASan 2/2 quiet, 2/2 loaded; main run 20/20 loaded; full Debug 80/80. Proposed
  ctest_emulated.py default scale NOT applied: that file is hash-pinned in
  evidence/task1a-release.json and task1b-release.json; the lead sets
  ATLAS_TEST_TIMEOUT_SCALE=4 explicitly for emulated validation instead. Receiver defect
  found (inferred, 2/~54 loaded runs): a contended core-side release that exhausts its
  retry leaks the slot permanently (no fault, never retried), forcing DRAIN_INCOMPLETE —
  assigned as T10o (T10l worker, RUNNING). Noted for later: core/src/sha256.cpp is
  unoptimized in Debug/ASan (18–50× slower than sha256sum).
  Review T7u: NO DEMO-PATH BLOCKER (no assertion relaxed; /proc polling bounded and safe;
  drain scaling honest — at scale 1 the effective binding hash is unchanged; diagnoses
  supported by the logs; T10o mechanism confirmed in source, but only the Debug run is
  clean evidence — handles > inputs can also be a recovery frame queued at the deadline).
  Lead follow-ups (md-native-live passes at staging, scale 4): MAX_TIMEOUT_SCALE 20 → 6 so named step
  bounds fire before the 2400 s ctest backstop; drain message names the queued-recovery
  case; RECEIVE_NS comment; receiver always killed on any failure; fallback logged;
  CMake comment wrapped. Coverage note: on an emulated host the feed stop means the
  receiver no longer drains a multi-batch backlog in this test.
- T10m DONE `bfe58df` (merged at 3f9679d): T7l-2 deferred nits. (1) projection parent reason
  AWAITING_FILL_GROUP when every live rejected-cancel child is native_terminal without an
  integrity fault (venue "already terminal" race; condition stays BLOCKED_UNKNOWN_CHILD);
  CANCEL_REJECTED kept for a genuinely stuck reject; digested blocker set unchanged.
  (2) a report-carried REJECTED cancel naming a retired cancel request is superseded
  (current cancel untouched, child.report detail CANCEL_REJECT_SUPERSEDED); other untied
  reports apply to the current cancel (pinned limitation). (4) late reject of a TERMINAL
  child: no status query — decided and documented (core-oms §5.2/§8.2). No ATJR/digest
  format change; only (2) changes state for an input marketlab never sends. Worker: Debug
  full 80/80, ASan core-/engine-/gateway-core 10/10, format + contracts PASS, negative
  control. Review T7t: NO DEMO-PATH BLOCKER (reason not digested/journaled — the digested
  outcome builds its own projection; superseded inference sound under in-order venue
  semantics; marketlab never sends the input; no scenario reads the parent reason).
  Follow-ups assigned as T10n (same branch, RUNNING): tests (integrity_fault branch,
  CONFIRMED current cancel untouched, other facts applied), reason precedence with a
  working sibling's outstanding cancel, stale comments, TERMINAL child's cancel request
  listed in pending_requests (projection); assess native_terminal never clearing.
  T10n DONE `84027eb` + `ff5aec5` (merged at 4ec6351): T7t tests; reason precedence
  (CANCEL_REJECTED > control reason/BLOCKED while any other child is in flight >
  AWAITING_FILL_GROUP); stale comments; TERMINAL child lists no pending cancel
  (projection only). ff5aec5 (lead accepted, pending review): history contradicting a
  native-terminal cumulative fails closed — report refused + NATIVE_TERMINAL_HISTORY_CONFLICT
  quarantine; a group beyond it is posted then deficit/account fence TERMINAL_HISTORY_EXCEEDED,
  LATE_GROUP_AFTER_NATIVE_TERMINAL quarantine, wave.late_execution AFTER_NATIVE_TERMINAL;
  existing fields only, marketlab cannot produce the input. Worker: Debug full 80/80, ASan
  10/10, format + contracts PASS, negative controls. Delta review T7t-2: NO DEMO-PATH
  BLOCKER (precedence truthful, blocker set unchanged; project_child projection-only; no
  legitimate venue sequence — incl. marketlab's group-then-terminal order — trips the new
  checks; posted-then-fail-closed economically correct; replay deterministic). HANDOFFS
  already updated (3c4d790). Open nits: the group-path test doesn't assert the fence is
  uncredited or the wave state; first terminal report stating less than a known cumulative
  is still absorbed (documented, fail-safe); checkpoint acceptance must confirm.
- T10l DONE `e42cece` (merged at 854d997): receiver I/O faults capped at 64 retained rows
  with exact total + per-IoError counts (one State::add_fault path); `faults()` replaced by
  bounded `fault_summary(limit)`; status copies 16 rows; new `io_fault_counts`; run.json
  `receiver_seal` (and run.stop) export io_fault_count/io_fault_counts/io_faults; runner
  applies the latch immediately like MarketFeed; dead gates_hold removed; book rows carry
  `cause`; gates() cadence checked (no change). Worker: Debug full 80/80, ASan targeted
  4/4, format + contracts PASS, cap mutation caught. Review T7r: NO DEMO-PATH BLOCKER
  (single add_fault path under bookkeeping; no lock nesting; seal honest; runner reorder
  matches MarketFeed). F1 (seal faults unchecked) already covered by 524dab1; nits fixed in
  cbd90f8 (out-of-range IoError counted under NONE, comments, README). Noted: the stress
  helper recovery_frame_drops hard-fails above 64 faults (only under catastrophic
  contention) — watch with kCoreUnreadableBound. Lead 524dab1:
  run_demo applies the fault rule to status and the stop seal, and checks book rows'
  withdrawal/cause.
- T10p DONE `569bd47` (merged at 64989e0; test-only, tests/execution/oms_transitions.cpp):
  new case group_beyond_native_terminal_cumulative_credits_nothing closes the T7t-2 nit — the
  late group's fence is not recorded, no ApplyNativeState release, U = 1 and UNKNOWN, wave
  OPEN with locks and open_wave through a covering cut and a full lifetime; a control group
  within the cumulative records the fence, releases once, reconciles and regrants. Negative
  controls: fence credited → 2 failures; integrity_fault removed → 18; both → 20. Worker:
  core suites Debug/ASan 7/7, format + contracts PASS. Review T7x: NO DEMO-PATH BLOCKER, no
  defect; its findings applied by the lead (two never-failing holds checks dropped — WaveRow
  holds are fixed at creation; header says which checks detect a wave advance; const
  lambda). Lead: core suites Debug/Release/ASan 7/7 at 64989e0 (atlas-engine hash
  unchanged, 290eb36f…), core-oms-transitions Debug/ASan pass after the edits. Noted by T7x
  (deferred scope): after a late group, the wave can only be recovered by the snapshot/rebase
  path, which is not implemented (documented in INTEGRATION.md).
- Round 4 (2026-12-10, user go-ahead): Richard built `FENCE_DROP`/`LATE_GROUP` in marketlab
  (`43afebb`, branch marketlab/fail-closed-faults, on 0fb3daf; macOS only, not yet built in
  the pinned image) and signed off spec 02 §5. The engine side owns the shared scenario
  contract change (core parser, schemas, bundle reseal). Decision: released contract bytes
  (scenario-v1 / shared-v2, released evidence) are not edited in place; the new faults go
  into a new version. T11a RUNNING (engine-runtime worker, branch engine/scenario-faults,
  base 43afebb, read-only design study) DONE: the fault vocabulary is one $defs set copied
  into 7 v2 schemas plus v3; adding in place would rehash ~50 released/bundle pins. No v3
  bundle can load today (validate_native_artifacts hard-codes the v2 SHARED_SCHEMA while
  load_shared_bundle requires v3 for tag 3). Demo rejection point: atlas-engine's
  load_shared_bundle (SCHEMA_VARIANT) before the simulator starts. Engine/execution need no
  change (FENCE_MISSING and late-group quarantine already come from wire reports).
  Decision (lead): option B+C — new tag `atlas-scenario/2` only in the unreleased v3
  vocabulary with contracts/scenario-v2.schema.json; no released hash changes; `count`
  follows v1 (0 allowed); marketlab adapter mapping (~6 lines) included as a minimal
  compatibility fix, Richard informed. Prototype: v3+/2 with both faults loads, 9/9
  negatives refused, all existing bundles still load.
- T11b DONE (same worker, phase 1): commit `e3d28a8` on engine/scenario-faults (base
  43afebb; not merged yet). v3 generator + contracts/scenario-v2.schema.json (027cf8b3…),
  core loader (`V2RunConfiguration::scenario_format`, /2 refused under tag < 3, tag-aware
  validate_native_artifacts, `v3:ScenarioV2` for format 2, fence_drop count bounded by
  report_fault_count), marketlab adapter mapping, Proposed ownership.md row. Only v3 bytes
  rehash (shared-v3 4807e8c1…, foundations-v3 2c536e7d…); scenario-v1 26fc6db2… (now pinned
  by a test), shared-v2 2ead9f58…, evidence and the 11 bundles unchanged. Worker results
  (container atlas-t11b, logs build/t11b-*.log in its worktree): Debug full 82/82, Release
  focused 39/39, ASan focused 39/39 after a test-only use-after-free fix, check_contracts
  build + catalog-contract-v2 corpus PASS, make_bundles --check reproducible,
  test_demo_bundles 0 failures, format clean, 2 mutations caught.
- T7y DONE (engine-review, read-only): verdict MERGE, no blockers. Verified released bytes
  unchanged, generator reproducible byte-for-byte, v3 $defs structurally consistent (only
  ScenarioBinding.format_version widened; ScenarioEventV2 = v1 14 variants + 2), every
  tag/format selection path in config.cpp correct (no /2 under tag 2, no cross-format
  validation), only three EndpointFault::Kind consumers, count bounds safe. Should-fix:
  (1) worker logs predate the final tree → lead re-runs full validation at the merge SHA
  with identity recorded; (2) no test ties scenario-v2.schema.json to shared-v3. Nits:
  FENCE_DROP count *replaces* the remaining budget (comment says "no-op"), three missing
  symmetric negatives, two test purpose comments + README table row, explicit LATE_GROUP
  no-op branch. (2)–nits sent to the worker as one separate fix commit. Demo notes:
  LATE_GROUP before any execution aborts the simulator (author must time it after a fill).
- Merged e3d28a8 into engine/int-stage2 as `a8a7328` (tree d859dd5d…, HANDOFFS auto-merged
  with Richard's responses section). Validation part A RUNNING in container atlas-int4-build
  (build/int4-validate.sh: incremental Debug full ctest, format, check_contracts build +
  corpus, make_bundles --check + test_demo_bundles, Release full ctest, ASan targeted incl.
  shared/marketlab/catalog). Acceptance (17 scenarios) deferred to after the T11c merge.
  RESULT at a8a7328 (tree d859dd5d…, clean; build/int4-*.log): Debug full 82/82, format
  rc 0, check_contracts build PASS (14 artifacts, 48 negatives) + catalog-contract-v2 corpus
  PASS (98 instruments, 76 recipes, 15 negatives), make_bundles --check + test_demo_bundles
  0 failures, Release full 82/82, ASan+UBSan targeted 57/57. atlas-engine bb477517…
  (changed: config.cpp is linked in), atlas-marketlab 10332239…. Evidence restored.
- T11c DONE (same worker): `4eec388` (T7y fixes: scenario-v2 ↔ shared-v3 tie test with byte
  mutation caught, count-"replaces" semantics, 3 negatives → 13 Boost cases, purpose
  comments, README row, explicit LATE_GROUP no-op) and `62aa0e4` (tag-3 bundles via
  `promote_tag_three`, recovery mode V1 kept; fence-missing root f99887b1…, late-group
  root fc8286c9…; 11 old bundles unchanged; run_demo fence_missing/late_group/truth_fault
  checks; DEFAULT 17; test_demo_bundles `--probe`). Worker results at 62aa0e4 (clean tree):
  acceptance 17/17, 0 failed checks, journal mutation self-test 17/17; e2e fence-missing
  59/59, late-group 57/57; 17/17 check mutations caught; check_contracts, make_bundles
  --check, test_demo_bundles --probe 678 PASS; changed tests Debug/ASan pass. Not rerun by
  the worker after 4eec388: full Debug/ASan ctest and corpus (lead will at the merge SHA).
  Observed behaviour:
  - fence-missing: FILLED child with no PublicationFence → `wave.blocked` FENCE_MISSING,
    holds kept, parent ACTIVE, account = first-trade economics, core stop FAILED
    (SHUTDOWN_DRAIN_TIMEOUT: drain requires reconciled waves).
  - late-group: **differs from the brief.** With the real ledger, the late group
    (cumulative 2 > original 1) is refused by finance first (`observe_posted`
    EXECUTION_HISTORY_GAP → rollback) and the core emits `execution.quarantined` +
    `account.fenced` FINANCE_ACCOUNT_FENCE; decision COMMITTED code OK, finance revision
    unchanged; the OMS LATE_GROUP_AFTER_* branch (fake-finance T10c/T10p tests) is not
    reached. Parent stays FILLED, account = first-trade, core SEALED. HANDOFFS item 5 must
    be corrected after review.
- T7z DONE (engine-review, read-only): verdict MERGE, no blocker. Confirmed from source:
  FENCE_MISSING is the source code (oms.cpp:1791-1798), crediting the fill is required
  (core-oms §5.1), FAILED drain stop matches fence-uncovered. Late-group finance-first
  quarantine + account fence is designed (core-oms.md:690: an overfill fact is quarantined
  and account dispatch stopped); the OMS LATE_GROUP_AFTER_* rule stays reachable with the
  real ledger for late groups within the original quantity. Tag-3 bundles correct (no
  misplaced hash; shared-v2 pinned as LEGACY_MARKET_SCHEMA for V1 recovery rows). Host
  rechecks of saved runs pass (59/57/60). Findings: F1 quarantine reason dropped
  (`execution.quarantined` detail ''), F2 quarantining decision code OK, F3 truth log not
  kept in acceptance evidence, F4 docs overgeneralize where the OMS rule applies, F5
  account-fence refusal claimed but untested, F7 "fired" = dispatched, F8 RUNBOOK probe form,
  F9 some worker evidence from pre-commit trees, F10 probe prints "v2" for tag 3.
- Merged 62aa0e4 (with 4eec388) into engine/int-stage2 as `78cb993` (tree f2797b69…).
  Validation part B at 78cb993, clean (build/int4b-*.log): incremental Debug/ASan/Release
  builds; changed tests (shared-scenario-v2, marketlab-scenario_v3, python-reference,
  md-native-contracts, catalog-v2-contracts, contract-fixtures, marketlab-faults,
  marketlab-exchange) Debug 8/8 and ASan 8/8; format rc 0; check_contracts PASS;
  make_bundles --check + test_demo_bundles --probe 678 PASS, 0 failures (all 13 bundles
  admitted by the real core loader). Release acceptance (`--revision 78cb993`,
  dirty_tree false, build/int4-acc/summary.json): **17/17 scenarios, 933 checks, 0
  failed, journal replay digest match + mutation self-test 17/17**. atlas-engine
  d463f9ab…, atlas-marketlab 7c98f420…. Checkpoint: local engine/integration
  fast-forwarded to 78cb993 and pushed to origin engine/demo-baseline (no hosted run
  triggered; hosted CI remains PENDING, Actions allowance exhausted). Evidence for the
  17-scenario set is committed after T11d/T10q land, to avoid churn.
- T11d RUNNING (same worker): F3, F4 (+ new 18th scenario `late-group-within`: late group
  within original quantity → LATE_GROUP_AFTER_TERMINAL with the real ledger), F5, F7, F8.
  Then T10q (same worker, core): F1 carry the ledger quarantine code into the
  `execution.quarantined` detail; F2 distinct decision code for quarantining inputs.
  HANDOFFS item 5 (late-group codes for Richard/Miguel) is rewritten after T10q lands.
- T11d DONE `e5bf9ac` (on 62aa0e4): F3 truth log kept, F4 docs, F5 `fenced_refusal_checks`
  (follow-up submit → 503 ACCOUNT_FENCED, no new parent/order), F7, F8, and scenario 18
  `late-group-within` (root 0a6eebc4…): child original 5 fills 2 (client-frame hold +
  cancelled offer), parent cancelled → CANCELLED_WITH_RESIDUAL, LATE_GROUP 2→4 ≤ 5 posted by
  the real ledger → `wave.late_execution` AFTER_RECONCILED, `account.fenced`
  TERMINAL_HISTORY_EXCEEDED, decision FAULT LATE_GROUP_AFTER_TERMINAL, position +4, fees 4.
  Worker: acceptance 18/18 at clean e5bf9ac; 43 dev-run mutations caught. Timing note:
  ~0.87 s slack in the hold window on this host.
- T10q DONE `a8c454e` (core): `FinancialDelta.quarantine_code` (first quarantined
  operation's ledger code, else REPLACEMENT_BEFORE_ASSOCIATION, else empty) →
  `execution.quarantined` detail (EXECUTION_HISTORY_GAP in late-group); decision code
  EXECUTION_QUARANTINED (kind stays COMMITTED). New suite core-ledger-quarantine (real
  LedgerFinancialPort). Worker: Debug full 83/83, ASan targeted 19/19, format, contracts,
  4 source mutations caught, acceptance 18/18 at clean a8c454e (atlas-engine 2691429f…),
  45 demo mutations caught. Pre-T10q journals of quarantining inputs replay as a code
  mismatch under the new binary → late-group evidence must be re-recorded (none committed).
- T7aa DONE (engine-review): merge-with-fixes, no blocker. Verified: late fill crediting
  within quantity is spec-required (core-oms 251/424/478), parent/order counts not falsified,
  T10q code is deterministic/bounded/never empty from the real ledger, decision codes are
  free-form (no closed enum), ATJR v6 / digest layout 4 unchanged, no committed journal
  replays old quarantines. Host rechecks 61/61, 63/63. Findings: (1) late-group-within's
  exactly-one DUPLICATE check flakes when held reports take > 2 s (fails closed); (2) no
  timing-precondition diagnostic; (3) trading_ready ignores the account fence (pre-existing,
  host.cpp:1179-1221); (4) a later benign frame can overwrite a quarantine/fault decision
  code in multi-frame transactions; nits: timing comments, wait-terminal definition, test
  header wording, empty-code fallback. Deferred scope noted: core-oms 252 'request
  recovery' (account-snapshot recovery excluded); OMS EXTERNAL_OVERFILL unreachable with
  the real ledger. HANDOFFS text for Richard/Miguel drafted by T7aa (used after T10r).
- T11e + T10r RUNNING (same worker): T11e fixes (1),(2), nits, WITHIN_CANCEL_NS ≈ 1.4 s;
  T10r `account:fenced` readiness gate, decision-code precedence, empty-code fallback.
  Then lead merges a8c454e..T10r into staging, validates, records 18-scenario evidence.
- T11e DONE `5af746e`: duplicate count derived from exported status requests (≥ 1, after
  wave.reconciled), WITHIN_CANCEL_NS 1.4 s after offers (2.9 s absolute), TIMING
  PRECONDITION check with printed margins, timing comments, wait-terminal definition, test
  header wording. late-group-within root 5047e64c…, scenario 7bbc8435…; other 13 bundles
  byte-identical. Measured margin authorize→cancel commit +1.259 s (was ~0.86 s).
- T10r DONE `1b6bb58`: `account:fenced` gate (GateInputs.account_fenced from CoreState;
  also blocks startup) → late-group final not ready ['account:fenced'], late-group-within
  ['session:0:frozen','account:fenced'], other 16 unchanged; `keep_severest_outcome`
  (FAULT > EXECUTION_QUARANTINED > other) across in-order/drained/ReplayBatch frames;
  empty quarantine code → FINANCE_QUARANTINE. Also touched host.hpp, INTEGRATION.md
  T10r-2/3, RUNBOOK readiness text. Worker at clean 1b6bb58: Debug full 83/83, ASan
  targeted 20/20, format, check_contracts, make_bundles --check, probe 0 failures,
  acceptance 18/18 (atlas-engine 44688b3b…), demo mutations 0 missed, 3/3 C++ mutations.
- T7ab DONE (engine-review): verdict MERGE. Host rechecks of all 18 clean runs pass; bundle
  diff only late-group-within. Findings (none can cause a false PASS): F1 status-request
  count filter `seq < ended` can false-FAIL in a narrow race (drop it); F2 quarantined
  branch should also set kind COMMITTED (pre-existing label nit); F3 deferred: a later
  benign drained frame can relabel earlier real work DUPLICATE/NOOP (pre-existing, no demo
  path); F4 'latches until explicit recovery' wording (no recovery path exists); F5 status
  timer anchored at frame_submitted, not authorization; F6 timing anchor implicit; F7 no
  dedicated ReplayBatch precedence case. → T11f (same worker).
- Merged 1b6bb58 into engine/int-stage2 as `8beba53` (tree 81bec4a5…). Validation part C at
  8beba53, clean (build/int4c-*.log; acceptance after host restore of catalog evidence):
  Debug full 83/83, format rc 0, check_contracts PASS + corpus PASS, make_bundles --check +
  test_demo_bundles 0 failures, Release full 83/83, ASan targeted 58/58, probe 0 failures,
  **acceptance 18/18, 1002 checks, dirty_tree false, journal mutation self-test 18/18**.
  atlas-engine 44688b3b…, atlas-marketlab 7c98f420….
- T11f DONE `8634c08` (on 1b6bb58): F1 status-request count by exported `control` (2 =
  status) and `outcome` (4 = frame_submitted) on every gateway.event row (export addition,
  README documented), no seq filter; F2 quarantined branch sets kind COMMITTED (+ reverse-
  order test); F4/F5 wording; F6 explicit offers anchor; F7 ReplayBatch buffered-original
  precedence test; F3 recorded deferred in INTEGRATION.md. Worker at clean 8634c08: Debug
  83/83, ASan 20/20, format, contracts, probe, acceptance 18/18, C++ + demo mutations 0
  missed. atlas-engine f0fdbc08….
- T7ac DONE (engine-review): MERGE. Enum values verified (TransportOutcomeKind 4 =
  frame_submitted only when the whole frame is written; ControlKind 2 = status); host
  recheck of all 18 clean runs 0 FAIL; 6 mutations FAIL as expected. Notes: HANDOFFS must
  name the new export fields for Miguel; deferred: export outcome_revision/final and names
  for transport outcomes; core treats a complete ReplayBatch's missing numbers as a gap
  (gateway expands batches first, so no demo effect).
- Merged 8634c08 into engine/int-stage2 as `f73fce9` (tree 5bd79f73…). Validation part D at
  f73fce9, clean (build/int4d-*.log; incremental rebuild confirmed oms.cpp, host.cpp and the
  new test recompiled): Debug full 83/83, format rc 0, check_contracts + corpus PASS,
  make_bundles --check + test_demo_bundles 0 failures, Release full 83/83, ASan+UBSan
  targeted 58/58, probe 0 failures; **acceptance 18/18, 1002 checks, dirty_tree false,
  journal replay VERIFIED + mutation self-test 18/18** (atlas-engine f0fdbc08…, marketlab
  7c98f420…). Evidence committed as `evidence/engine-demo/release-f73fce9/` (README
  section); economics of the 15 scenarios shared with release-1d1c032 identical apart
  from ids/timestamps/core_seq. HANDOFFS rewritten: Richard item 5 delivered, lead replies
  to his three questions, new item 7 (engine use of the faults, timing, requests a–c);
  Miguel block for release-f73fce9 (control/outcome fields, EXECUTION_QUARANTINED,
  quarantine detail, account:fenced gate, per-scenario fault exports, replay note).
- **Round 4 state:** checkpoint release-f73fce9 pushed to origin engine/demo-baseline (no
  hosted run; hosted CI PENDING, Actions allowance exhausted). No local task open.
  External: Richard — sign off the Proposed ownership.md rows (atlas-scenario/2;
  Publisher V2 recovery mode), review the V2 run-manifest proposal in spec 02, review the
  marketlab adapter lines, optional requests a–c (HANDOFFS item 7). Miguel — capture from
  release-f73fce9, GCP. Hosted CI and native TSan when Actions are available. PR #7
  (aryan/demo-stack → engine/demo-baseline) is open and not the lead's; its hosted run
  failed (Actions). Deferred (recorded): F3 benign-frame relabel, outcome_revision export,
  account-snapshot recovery, partial-fill race-free simulator mechanism.
- **Round 5 (2026-12-11; user go-ahead after Richard's reply):**
  - **Richard's review at `98e3391`:**
    - approved the scenario.cpp adapter (marketlab 21/21 on macOS);
    - signed off ownership row `atlas-scenario/2` as simulator owner;
    - approved the V2 run-manifest row with one change: the v3 bundle carries the run
      manifest as SOURCE_RUN_MANIFEST so the publisher can stamp run_manifest_sha256.
  - **T11g (lead, branch `engine/source-run-manifest` from 98e3391), commits `aaf293d`
    and `f8b6228`:**
    - v3 SharedBundle artifact bound raised from 32 to 64 (31 baseline + recovery schema
      + manifest = 33);
    - `validate_source_run_manifest` in core/src/config.cpp: the artifact is required
      under V2, optional under V1, and refused below tag 3. The carried manifest must be
      tag 3, must admit on its own (refusal path prefixed /SOURCE_RUN_MANIFEST), must be
      re-hashed after load, and must equal CONFIGURATION exactly minus kind/artifacts.
      Its artifacts must have been admitted by the bundle; CONFIGURATION may be the
      bundle's own or the foundation's;
    - `admit_receiver` binds the companion's manifest to the carried one;
    - new test md-source-run-manifest (13 cases, mutation-checked);
    - spec 02 §8.4.2 and ownership.md updated; three v3 bundles resealed.
  - **Review T7ad (engine-review):** MERGE WITH FIXES.
    - F1: the field-wise comparison missed channel epochs and the like. Fixed with exact
      JSON equality.
    - F2: tests sharing a code and path. Fixed by asserting the detail.
    - F3: CONFIGURATION source. Fixed.
    - F5: path prefix. Fixed.
    - F4: re-read window. Accepted and documented.
  - **T7ad-2 re-review of `f8b6228`:** MERGE.
  - **Validation at `f8b6228`** (container atlas-int5-build, logs build/int5-*):
    - Debug and Release 84/84; ASan targeted 59/59;
    - format, contracts, corpus, make_bundles --check, test_demo_bundles; probe 0
      failures;
    - binaries atlas-engine 6be1777c… and atlas-marketlab faf0a78d….
  - **Merge `e36ab05`** into engine/int-stage2 (tree identical to f8b6228). Acceptance
    at e36ab05 (dirty_tree false): 18/18, 1002 checks, all replays VERIFIED, mutation
    self-test 18/18. Economics equal to release-f73fce9 in all 18; two-segment differs
    only in reservation/wave id order. Evidence is in
    `evidence/engine-demo/release-e36ab05/`.
  - **HANDOFFS:** Richard's responses recorded, item 4 updated, new item 8 (simulator
    side now unblocked: fill run_manifest_sha256 from the artifact, last-message check);
    Miguel's sample path updated (export unchanged).
- **Round 5 state:** checkpoint release-e36ab05 pushed to origin engine/demo-baseline (no
  hosted run expected; hosted CI PENDING). No local task open.
  - External, Richard: the simulator side of V2 (HANDOFFS item 8), the ATJR/receiver rows
    for the API/data owners, and the optional requests a–c from item 7.
  - External, shared-contract owner: the v3 role and bound row, which is still Proposed.
  - External, Miguel: capture and GCP.
  - Later, engine side: re-record the ownership.md hash in task1a/task1b-release.json
    once the rows settle.
- **Round 6 (lead, 2026-12-12): team branches integrated on 1a3f9d3.**
  - **Inputs, merged with normal merge commits into engine/int-stage2:**
    - `56f8a0c`: Richard's `marketlab/v2-recovery` `55795b6` (simulator side of V2: owner
      run_manifest_sha256 from SOURCE_RUN_MANIFEST; V2 aggregate refused unless the cut is
      the last complete message of its packet; scenario_v3_test V2 recovery case);
    - `061433c`: PR #7 `aryan/demo-stack` `8732627` (deploy/ only);
    - `cbc1186`: PR #8 `miguel/api-and-analytics` `0272c93` (atlas_api library and test,
      dashboard bridge, analytics pipeline, API/data owner sign-offs);
    - `310fe61`: macOS libc++ `std::to_string(__int128)` fix in engine_replay.cpp
      (Richard's report).
  - **Review T7ae (engine-review) of 1a3f9d3..310fe61:** two blockers, both from PR #8 and
    310fe61. Richard's change is correct and V1 is byte-identical.
    - B1: `BUILD_TESTING=OFF` configure failed (`Threads::Threads` only found inside the
      test block), which broke the deploy/demo image.
    - B2: format-check failures in the atlas_api sources, its test and the 310fe61 cast.
    - Should-fix: atlas_api event-slot race (F3), SSE replay past 1 MiB (F4), flaky and
      racy test (F5), the compose dashboard profile served statically (F6), missing
      headers and comments (F7), stale status docs (F8). Nits: Richard's check cannot
      fail with today's packer (F9); stale outcome double-free, session caps, CORS
      (F10); dashboard path traversal and delay_ms (F11); analysis reads the
      analytics-v1 files, not events.jsonl (F12).
  - **Fixes `cab2a78`:** B1, B2, F3, F5, F6, F7, F8 (ownership.md), F10 double-free, F11.
    Deferred to Miguel (HANDOFFS Miguel item 6): F4, session caps, CORS, F12. F9 noted to
    Richard (HANDOFFS item 9), no change.
  - **T7ae-2 re-review of `cab2a78`:** MERGE WITH FIXES, docs only (the HANDOFFS deferral
    entry and the stale API/data "Proposed" wording). Both are fixed in the evidence
    commit.
  - **Validation at `cab2a78`** (container atlas-int6-build, logs build/int6-*):
    - Debug and Release 85/85; ASan targeted 60/60 (now including api-adapter);
    - format, contracts, corpus, make_bundles --check, test_demo_bundles; probe 0
      failures; dashboard unit tests; `BUILD_TESTING=OFF` configure;
    - api-adapter-tests passed 3/3 consecutive runs after the test fix;
    - `analysis/test_pipeline.py` not run (duckdb is absent from the offline image);
    - binaries atlas-engine 6be1777c… (unchanged) and atlas-marketlab 2b936b28….
  - **Acceptance at `cab2a78`** (dirty_tree false): 18/18, 1002 checks, all replays
    VERIFIED, mutation self-test 18/18. Economics are equal to release-e36ab05 in all 18;
    two-segment differs only in id order and final core_seq (110 vs 106). Evidence is in
    `evidence/engine-demo/release-cab2a78/`.
  - **Disk:** 10 GiB free at the start. Deleting merged worker build trees (core-oms,
    ledger-risk) was refused by the permission classifier, so incremental builds were
    used; they fit.
- **Round 6 state:** checkpoint release-cab2a78 pushed to origin engine/demo-baseline. PRs
  #7 and #8 show as merged once their heads are in demo-baseline. Hosted CI PENDING.
  - External, shared-contract owner (unnamed; ownership.md puts shared build and
    versioning with the execution workstream): sign off the v3 row and the
    atlas-scenario/2 row. That is what lets the demo bind V2 and add a covered-gap V2
    recovery scenario.
  - External, Aryan: rerun the three-host lab and the dashboard profile on
    release-cab2a78; GCP credits.
  - External, Miguel: the deferred atlas_api items (HANDOFFS Miguel item 6); wiring
    atlas_api into the engine host is a separate, unscheduled task.
  - External, Richard: optional requests a–c (item 7); F9 comment wording (item 9).
- T11c RUNNING (same worker, phase 2, on e3d28a8, incremental builds in its own trees,
  container atlas-t11c): tag-3 demo bundles `fence-missing` (FENCE_DROP before the first
  buy → wave.blocked FENCE_MISSING, holds kept) and `late-group` (LATE_GROUP after the fill
  → quarantine, no economic change), run_demo/expectations checks with mutations,
  DEFAULT 15 → 17, real runs + full acceptance.
- Disk: 14 GiB free. Deleting the build/ dirs of six finished, merged, clean worker
  worktrees (~37 GiB) was refused by the permission classifier; not retried. Work proceeds
  with incremental builds in existing trees. Next lead steps: after T7y, merge e3d28a8 into
  engine/int-stage2 (trial merge clean), revalidate incrementally in int-stage2's existing
  build trees (Debug/Release/ASan focused + full Debug, check_contracts both modes,
  make_bundles --check), then merge T11c and run 17-scenario acceptance.
  HANDOFFS corrected: late-group code depends on timing (two codes); the stale "ownership.md
  pin" is the release-evidence hash of that file; V2 manifest format already proposed in
  spec 02.
- Release acceptance @1d1c032 (product C++ identical to 4acba6f; atlas-engine hash
  unchanged): 15/15 scenarios, 802/802 checks, journal replay VERIFIED and mutation
  self-test PASS in all 15; every receiver seal successful; only fault one CONNECT_FAILED on
  channel 101 in each gap scenario; releases_deferred 0 everywhere (deferral path not
  exercised live); no SOCKET_FAILED/RELEASE_REFUSED/SLOT_LEAKED; projection economics equal
  to release-43e8a25 in all 15 (only core_seq varies, as always). Evidence
  `evidence/engine-demo/release-1d1c032`.
- Validation part A @4acba6f (atlas-int2-build, ATLAS_TEST_TIMEOUT_SCALE=4): Debug full
  80/80, Release full 80/80, ASan targeted 32/32, format-check and check_contracts PASS.
  Release atlas-engine 290eb36f…, atlas-marketlab 502fec03….
- Integrated review T7w (0ceb7ed..4acba6f): NO DEMO-PATH BLOCKER. Follow-ups applied by the
  lead: docs (7f1ab0a: engine README cause rule, HANDOFFS NONE note, RUNBOOK receiver
  checks, receiver README evidence fields); run_demo receiver_recovery_records arity when
  the receiver journal is missing; md-native-live scale cap 5 inside the 2400 s backstop and
  exact io-fault assertions; stale FAILED-regression comments. Watch item: a starved
  reactor at stop records SOCKET_FAILED "did not acknowledge shutdown", which the stop-seal
  rule rejects; if it appears in acceptance it is attributed to the environment, not
  loosened. Open nits: no host-level test of releases_deferred/releases_pending (F4 of
  T7r-2).
- T10o DONE `1174b7a` (merged at abe76dd; conflicts in io.hpp/README resolved, c281dc4):
  a core-side release that exhausts its contention retry is queued inside NativeReceiverIo
  (bounded by pool slots; still core-owned and counted outstanding), retried at every
  try_pop and after the reactor join in seal(); still queued after the drain wait →
  SLOT_LEAKED (DRAIN_INCOMPLETE). New IoError RELEASE_REFUSED (repeat while queued, or
  refused by the pool). Fields: status receiver `releases_deferred`, `releases_pending`
  (`unreleased` = refused only); run.json receiver_seal `releases_deferred`; runner
  evidence gains unreleased_handles/releases_deferred/io fault fields. Test-only seam
  Settings::test_contended_releases. Worker: Debug full 80/80, ASan targeted 4/4, format +
  contracts PASS, mutation caught; T6f repro saw no leak before or after (24 runs each).
  Delta review T7r-2: NO DEMO-PATH BLOCKER (no double release possible — pool generations
  plus the duplicate check; lock order true; seal honest; seam unreachable from
  production; a healthy run never records RELEASE_REFUSED). Evidence caveat: the fix is
  validated by the test seam and mutation only — the live repro showed no leak before or
  after, and the deferral path was never taken live. Comment precision (F2) fixed by the
  lead.
- T9f DONE `044a17a` (merged at 9f3795a): FAILED is sticky (§7.3/§8.5) — new hole
  evidence after exhaustion is recorded with the owner held at FAILED; the only in-run
  exit is a validated anchored installation. Real defect found by its replay test: an SBE
  install/refusal with no ALRC attempt in flight carried attempt id 0 and the receiver
  journal refused its RECOVERY_RESULT; ids now from a deterministic runtime counter.
  Replay target W includes the last packet of an exhausted u32 cursor; redundant
  /install/discarded_material removed; drain-time stamping documented (§10.1). Closes
  T7n finding 3 and the T7b leftovers (successor_packets comment already fixed in 6bbb359).
  Worker: Debug full 79/80 (engine-host expected the old regression), ASan md-native 5/5,
  format + contracts PASS. Lead 5dd7491: engine-host test expects sticky FAILED; RUNBOOK
  wording. Review T7s: NO DEMO-PATH BLOCKER (no path regresses FAILED; attempt ids
  deterministic, derived, disjoint from ALRC ids; W fix correct; scenario evidence
  unaffected). Lead decision on finding 1: strict §8.5 — after exhaustion no automatic
  passive SBE exit; only an explicit restart (not implemented). Assigned as T9g (same
  branch, RUNNING): skip SBE install when exhausted + header/README; enforce stickiness in
  availability_gates_pass (finding 3 repro test); u32-max non-interior cut wrap (finding
  2); owner_runtime comment (finding 4); quarantine wording. Lead (run_demo): attempt
  results matched by (attempt_id, request_id), REJECTED candidate refusals excluded, plus a
  no-OK check over every result; RUNBOOK wording.
  T9g DONE `8fc75fe` (merged at d611efc): no SBE install after exhaustion (strict §8.5;
  freshness/tail evidence kept); an SBE install during backoff withdraws the stale backoff
  timer (new); availability_gates_pass false while FAILED and install refuses FAILED
  (/install/failed); u64 resume so a non-interior cut at u32 max keeps the cursor
  exhausted; comment and quarantine wording. Worker: Debug full 77/80 (engine-host
  expected — fixed in staging 5dd7491; correction-accounting and md-native-live timed out
  under load, both pass alone), ASan md-native 5/5, format + contracts PASS, negative check.
  Delta review T7s-2: NO DEMO-PATH BLOCKER (no install/restore path after exhaustion;
  backoff withdrawal removes only a no-op firing, not journaled; gap scenarios' journals
  unchanged; u32 handling correct). Wording nits fixed by the lead (RUNBOOK, engine-host
  comment, receiver README). correction-accounting stalled 1500 s once under load (0.87 s
  alone). Lead analysis 2026-12-10: the timed-out log (T9g worker build/t9g-ctest-full.log)
  shows Boost's "*** No errors detected" — all 9 cases completed, then the process did not
  exit. The test is single-threaded (no threads, subprocesses or waits; one static bundle
  loaded from a file), so this is a process-exit stall under Rosetta at load ~16, not an
  engine deadlock. It has not recurred: Debug/Release full suites at 4acba6f pass it. Closed
  as environmental; reopen if it ever reproduces on a native host.
- Disk: host hit 100% (3.9 GiB free). With the user's approval the lead deleted only the
  gitignored build/ dirs of 12 finished, merged, clean worker worktrees (now 62 GiB free).
- T10f DONE `cee5996`: gates markets rows carry `synchronization_state` (NONE/UNSYNCHRONIZED/
  LIVE/GAP_DETECTED/SNAPSHOT_PENDING/APPLYING_SUCCESSORS/FAILED) and `withdrawal` (null or
  {reason, applied_ns, clock LOCAL_MONOTONIC, synchronization_state}; one record per owner,
  cleared on availability); book rows carry both; projection.json gains `markets`. Read-only
  (no journal/digest/readiness-decision change). Worker: fresh Debug 76/77 (marketlab-tcp_server
  120 s emulation stall, direct run rc=0 — UNVERIFIED in suite), Release engine-* 2/2, format +
  contracts PASS. Merged at 1c3d0c4. Follow-up T10i (same branch) RUNNING: live
  `trading_ready` + latched `reached_running` + `failed_required_owners`, readiness.gates
  lines after RUNNING on change, status receiver counters unowned/unreadable/recovery_frames.
  T10i DONE `c221e16` (merged at 7483838): live `trading_ready` (= reached RUNNING &&
  lifecycle RUNNING && gates_hold()), latched `reached_running`, `failed_required_owners`,
  post-RUNNING readiness.gates lines on state change (flow fields excluded, ≥ 250 ms apart,
  deferred not dropped), status receiver unowned/unreadable/recovery_frames. Worker: Debug
  77/77, Release engine-* 2/2, Release two-segment 47/47.
  Review T7o (T10f+T10i): NO DEMO-PATH BLOCKER (no dispatch/startup gating change; single
  core thread; bounded; clock LOCAL_MONOTONIC). Follow-ups as T10j (same branch) RUNNING:
  keep root `cause` + worst sync state (AUX_FRESHNESS / FAILED→GAP_DETECTED re-records
  overwrite RECOVERY_EXHAUSTED); export session `frozen`/`gap` and a `failed_gates` list;
  test the real host glue; flush a deferred line at stop; README/comment fixes. Lead adds
  run_demo invariants (post-RUNNING readiness line, final trading_ready, projection
  `markets`) and RUNBOOK observability text at integration; full 15-scenario acceptance
  covers the reruns T7o asked for (gap-unrecovered, fence-uncovered).
  T10j DONE `8dcdfa9` (merged at ab850a8): owner rows add `cause` (first withdrawal since
  available) and `worst_synchronization_state`; session rows add `frozen`/`gap`; top-level
  `failed_gates` names every failing gate (trading_ready false ⇔ never RUNNING or
  failed_gates non-empty); ReadinessDriver owns order/latch/cadence/stop flush (tested);
  6 saved mutation runs caught. Worker: Debug 77/77, Release engine-* 2/2; Release
  two-segment 47/47, gap-unrecovered 48/48, fence-uncovered 46/46 (trading_ready false
  after RUNNING with failed_gates ["owner:101"]; status showed `unreadable: 1` — the T10h
  race, not in that base). Delta review T7o-2: NO DEMO-PATH BLOCKER (startup decision
  preserved exactly; failed_gates complete; flush bounded; mutation logs genuine). Open:
  run_demo invariants for the host wiring (lead, after T6e lands); `cause` timing-dependent
  for never-available owners (handoff note added); nits: dead EngineHost::gates_hold,
  book rows lack `cause`. Lead commit ec240db adds `readiness:` invariants to every
  scenario in run_demo.py (self-consistency, one RUNNING transition, healthy first
  post-RUNNING line, final trading_ready vs spec `final_ready`, exported degradation line
  and root cause for fence-uncovered / gap-post-running, stop flush, projection markets);
  dry-run on T10j's saved runs PASS, and 4 injected export faults are each caught.
  T6e DONE `ce9ae96` (merged at 1614115), verified from its saved logs: gap-post-running
  3/3 runs 62/62, twap-cl 43/43, --recheck 0 FAIL, test_demo_bundles 0 failures (its
  hand-back report could not be delivered). Lead commit 9e12a65 adds status
  receiver `unreadable_recovery`, `unreleased`, `io_fault_count`, bounded `io_faults`.
- T6d DONE `2707159`: `gap-post-running` (CL INCREMENTAL A+B loss from t=3.0 s, never
  lifted; TWAP 10 lots in 4 bins). Proven: owner 101 FAILED (RECOVERY_EXHAUSTED) and never
  available again; no dispatch/authorization/gateway send after the withdrawal; simulator
  journal has exactly one NewOrder, before the fault; one child BUY 2 @ 70.00, fees 2.00,
  cash 999,998.00, parent ACTIVE with 8 unexecuted; replay VERIFIED. Worker acceptance
  15/15, 627/627, mutation 15/15 (Release engine + marketlab targets only; Python/docs
  change). Merged at 47d1070. Review T7n: NO DEMO-PATH BLOCKER (dispatch stop proven by
  whole-run child.authorized = 1, simulator NewOrder = 1 before the fault, grants [2];
  expectations derived, not copied; a slow host can only fail, not pass wrongly). 5/7
  matching runs pass; 2/7 fail only the reason check (CHUNK_CONFLICT). Follow-ups as T6e
  on the same branch: assert core withdrew CL_M03 (candidates empty, `invalidated`);
  reword/prove bin advance; split recovery check into safety + reason; guard reference
  time; whole-run gateway counts; RUNBOOK "terminal unless new hole evidence". RUNNING.
  Findings:
  1. ~25% of runs: first recovery attempt CHUNK_CONFLICT — a received ALRC chunk is
     dropped. Lead root cause (to confirm): `OwnedPool::read` uses try_to_lock
     (core/include/atlas/queues/pool.hpp:62), `NativeReceiverIo::read` (io.cpp:1003) does
     not retry, market_feed.cpp drops the frame/datagram as `unreadable` (not exported).
     Can also drop live datagrams → spurious gaps on a healthy feed (fail-closed but false).
     → T10h DONE `bd5aa98`: confirmed and reproduced (base: 3/3 stress runs lose a 60 KB
     frame; 57/3979 datagrams unreadable). Pool mutex now guards metadata only (pin
     protocol; fill/copy outside the lock); every receiver io pool op retries contention
     ≥ 8 attempts and 10 ms; residual failures reported (INGRESS_HANDLE_UNREADABLE latch /
     recovery-frame fault) instead of silently dropped; new evidence unreadable_recovery,
     unreleased, io_faults. New md-native-pool suite. Worker: Debug 78/79 (tcp_server
     emulation timeout, passes alone), ASan md-|engine- 15/15, gap-post-running 12/12
     with no CHUNK_CONFLICT. TSan NOT run. Merged at 049a224. Review T7p: NO DEMO-PATH
     BLOCKER (happens-before through the mutex; pinned slots exclusive and not
     recyclable; refusals win over contention; gateway semantics unchanged, risk lower).
     TSan not a hard gate for the demo, but REQUIRED before calling the pool race-free:
     md-native-pool, shared contracts and gateway io tests on native x86-64 (tracked).
     Follow-ups as T10k (same branch) RUNNING: nothrow/RAII pin guard; deliver transport
     events without a span when bytes are unreadable; fault on hand_over release leak;
     stress-test robustness.
     T10k DONE `a81607e` (merged at 92342b1): nothrow static_assert on pool callbacks;
     `strip_unreadable_payload` delivers transport outcomes without a range; State::
     return_slot + SLOT_LEAKED keep the seal honest; accounting-based stress tests.
     Worker: Debug 79/79, ASan md-|engine-|shared 20/20. Delta review T7p-2: NO DEMO-PATH
     BLOCKER. Lead follow-ups 25860d3/cd8842b: stress tests bound core-side unreadables
     (≤ 2; catches a retry regression), count unreadable transport outcomes and SLOT_LEAKED;
     receiver runner delivers unreadable transport outcomes like MarketFeed; README no
     longer claims the seal exports io_faults; clang-format. Open (non-blocking): status
     copies the whole io fault list per poll; the list itself is unbounded (pre-existing).
     (Status receiver fields and the standalone runner's report_unreadable were added by
     the lead in 9e12a65 / fe77528 / 25860d3.)
  2. `status.gates.trading_ready` latches true after RUNNING even when a required owner
     FAILS; no readiness.gates lines after RUNNING. Dispatch is still gated per owner.
     Decision (lead, per T7n): keep core lifecycle RUNNING (other segments keep trading);
     add latched `reached_running`; make `trading_ready` live (`running_ && gates_hold()`)
     plus a failed/degraded required-owner list; keep emitting `readiness.gates` on change
     after RUNNING. Assigned to T10f follow-up (host.cpp owner); HANDOFFS update for Miguel.
  3. Receiver FAILED is not sticky: new hole evidence after RECOVERY_EXHAUSTED moves
     synchronization back to GAP_DETECTED (owner stays unavailable, no new requests).
T7b receiver review (32078de..302e68d): SAFE TO INTEGRATE, no demo-path blocker; reviewer
reran md-native-state ASan/UBSan 25/25 (919 assertions). Its "integrated evidence missing"
point is satisfied by release-f85a6c6 (includes 302e68d). Follow-ups (not blocking): tests
for drain-fails-midway, holes while held, consume-triggered drain, multi-instrument mixed
trade/book event, baseline-0 trade-only, remaining discard reasons, unrecovered_gaps key;
atlas-engine host exports only `available`, not the gap reason (host.cpp:681,706);
redundant /install/discarded_material check; stale Limits::successor_packets comment;
drained events stamped at drain time.

## Acceptance blockers (from T6, 2026-12-09) — all resolved at f85a6c6

| Id | Owner | Item |
|---|---|---|
| B1 | receiver worker | FIXED `39d43eb` (+README `302e68d`): spec §6.4 one RptSeq per instrument across trade+book rows; exact r+1..r+n; trade-only jumps and trade rows in recovery snapshots refused. Debug 76/76, Release md/market 31/31, ASan md 11/11, format clean. Pending: end-to-end rerun on runtime branch (merging 302e68d). |
| P1 | runtime worker | equity ticker/candidates (owner 102, LAB_EQUITY_DIRECT_V1) |
| P2 | runtime worker | CLI basis-target submit LAB:SP500:NANO → denomination planner (127 → 1 ES+2 MES+7 NES, 26.75 USD) |
| P3 | runtime worker | load LAB:STATIC_VWAP (1:2:4:3); configurable TWAP bins (4) |
| P4 | runtime worker | depth-2 selection from matcher depth (BUY 2 M01 @ 70.00) |
| X1 | runtime worker | export resolved child id in gateway.event report frames (Miguel) |

## Hosted CI budget policy (user, 2026-12-09)

Actions allowance ~90% used; paid usage NOT authorized. Rules: no duplicate push/PR runs;
cancel superseded runs; batch changes into coherent checkpoints; hosted checks only for
stable integration revisions; investigate failures locally first; parallel jobs cost the
sum of their minutes. Workflow now triggers on push only for main/engine/integration, on
pull_request, and workflow_dispatch, with a concurrency group cancelling superseded runs.
Feature/worker branches whose tip still has the old workflow trigger a run on every push:
do not push them individually — integrate locally and push integration checkpoints (or
cancel the run immediately). If the budget blocks workflows, hosted validation is marked
pending; never reported as passed.

## Build environment

- Host: macOS arm64, 8 CPU; Docker Desktop 8 CPU / 8 GB. Pinned image `atlasroute-task1a:local`
  (linux/amd64 under Rosetta). Archives mounted read-only from the main checkout.
- Integration container: `atlas-int-build` (worktree at /workspace). Build dirs `build/linux-*`.
- Logs: `/private/tmp/claude-501/s/809309123841/scratchpad/logs/` (session scratch; results are
  copied into this file).
- TSan cannot run under emulation: unverified locally, CI-native only.

## Results (source-bound)

- Candidate `32078de` (runtime host + ticker demo + planner + ledger fixes) integrated Debug (local, Rosetta): build clean, ctest 76/76, format-check + check_contracts PASS.
- Baseline d61d8f2-sources (679253b) Release: ctest 72/72 PASS. ASan/UBSan: 67/72 under host load avg ~14 (other workers building). Isolation analysis: marketlab-public_feeds and order-gateway-safety pass when rerun alone; marketlab-virtual_run (215 s) and marketlab-catalog_v2 (275 s) pass with no sanitizer report when run without ctest's 120 s TIMEOUT; md-native-live failed by a 60 s subprocess timeout on `atlas-md-receiver --admit` (load). No AddressSanitizer/UBSan report in any run. Status: ASan NOT clean-passed locally; rerun md-native-live under low load and rely on native CI ASan.
- Hosted run 48231528278 (engine/demo-baseline @ d61d8f2, full engine tree, native x86-64): Debug 72/72, Release 72/72, ASan/UBSan 72/72 PASS (88 min); TSan cancelled by the 120-min job timeout after 25 min; fuzz skipped. → T1b done `40c22fa`: one matrix job per preset on fresh runners (fail-fast off; timeouts Debug 75/Release 90/ASan 120/TSan 120/Fuzz 90 min; `.cache/` deleted after image build for ~1.4 GB headroom; commands unchanged). Merged into engine/integration (`0d3097c`); hosted run 48252125949 FAILED in all 5 jobs at configure (workflow removed .cache/, which configure re-verifies) — no suite ran. Lead correction: keep .cache/, free unused runner SDKs, push triggers limited + concurrency. Hosted re-run deferred to the next stable integration revision (budget). Trade-off: ~35 extra runner-minutes per run (5 provisionings); README pin still stale (pre-existing).
- Hosted: run 48231480560 (integration/catalog-ci push @ f124eb8) SUCCESS incl. chown + collector + upload — collector fix confirmed natively. Run 48231261544 (integration/receiver-simulator @ 1d462ca, older 3748628 workflow): Debug 45/45, Release 45/45, ASan build died 'No space left on device' (infrastructure; tree-retention). engine/demo-baseline @ d61d8f2 (new workflow) running: 48231528278; superseded 679253b run cancelled.
- Integrated Debug (local pinned image, Rosetta, sources = 679253b): build clean 705/705 (12 min, -j2); `tools/ctest_emulated.py --preset linux-debug` 72/72 passed; format-check (now incl. execution/, engine_io/) and `check_contracts` PASS. Evidence files rewritten by live tests restored.
- Run 48219176717 (PR #4 @ 4deb60c, hosted native): Debug/Release/ASan 31/31 each, native TSan 31/31, fuzz smoke pass; only the log collector failed (root-owned ci-logs). Fixed by f124eb8.
- Known stale pin (pre-existing, not from this work): `README.md` hash in `evidence/task1a-ci-storage.json` (`aa2ac896…`) differs from engine/integration README.
- Budget risk: CI disk/time figures were measured on the 31-test catalog tree; engine/integration is ~85k lines larger — check the first hosted run of `engine/demo-baseline` against the 120-min limit.

- Checkpoint `c2d0368` (source = `74f9f12`), local Rosetta: Debug full ctest 76/76 (runtime worker), Release full ctest 76/76 (lead, container atlas-lead-rel; atlas-engine sha256 `60a020e2…f255` identical to the acceptance binary), engine-host Debug/Release/ASan 29/29, format-check + check_contracts PASS; Release acceptance 12/12, 367/367 (`evidence/engine-demo/release-74f9f12`). ASan full and TSan not run locally (TSan cannot run under emulation). Hosted: PENDING (not run — budget).

## Decisions

- Demo second segment = equity (segment 2, endpoint 2: ES/MES/NES); denomination demo uses catalog basis 201 `LAB:SP500:NANO` (factor 201, NANO_EXPOSURE), present in the V2 catalog.
- Component branches pushed (normal pushes): engine/ticker, engine/gateway, integration/receiver-simulator (new); engine/core-oms updated.

- GBI depth follows the publisher's unclamped profile implied levels (user decision 2026-12-08).
- Root CMake order: execution → implied → engine_io → execution/order_gateway (gateway's
  real-core boundary suite requires `atlas::core_runtime` to exist first).
- Format gate extended to `execution/` and `engine_io/` (lead).

## Open PRs

| PR | Head → base | State |
|---|---|---|
| #1 | catalog-simulator-integration → main | draft |
| #2 | marketlab/review-fixes → catalog-simulator-integration | draft |
| #3 | marketlab/options-fx → marketlab/review-fixes | draft (7f624aa) |
| #4 | integration/catalog-ci → marketlab/review-fixes | head `f124eb8` (collector fix); hosted run 48231480560 SUCCESS |
| #5 | engine/core-oms → engine/integration | MERGED (promotion 9c6e611) |
| #6 | engine/ledger-risk → engine/integration | MERGED (promotion 9c6e611) |
| #7 | aryan/demo-stack → engine/demo-baseline | head `8732627` merged at round 6 (`061433c`), in checkpoint release-cab2a78 |
| #8 | miguel/api-and-analytics → engine/demo-baseline | head `0272c93` merged at round 6 (`cbc1186`) with review fixes `cab2a78`, in checkpoint release-cab2a78; its hosted check failed only on the Actions spending limit |
| #9 | aryan/demo-stack → engine/demo-baseline | head `64c9284` (demo image `!engine/` build-context fix, lab placeholders); open; included in `integration/main-consolidation` through #10 |
| #10 | aryan/gcp-run → engine/demo-baseline | head `7a32ea1` (GCP three-host run with scripts from `e8b9e01`, live dashboard launcher `7a32ea1` tested on the home lab); open; merged into `integration/main-consolidation`; hosted jobs not started (spending limit) |
| #11 | integration/main-consolidation → main | single consolidation PR (demo-baseline `5c64022` + PR #10 `7a32ea1` + docs); review: no blocker; hosted run 49930262609 jobs not started (spending limit, 0 steps) → hosted CI PENDING; do not merge until hosted CI passes or Nate decides |

## External handoffs

Maintained in `docs/demo/HANDOFFS.md` (text for Nate to forward; Richard and Miguel are not
messaged directly). Richard: simulator side of V2 recovery using the bundle's
SOURCE_RUN_MANIFEST (item 8), optional fault requests (item 7). Miguel: engine export
contract, new fields and known gaps; capture from release-e36ab05.

## Next commands

```
# integrated local validation (pinned image; one full build at a time)
docker exec atlas-int-build sh -c 'cmake --build --preset linux-release'
docker exec atlas-int-build python3.12 tools/ctest_emulated.py --preset linux-release --timeout 900
git checkout -- evidence/catalog-contract-v2/   # live tests rewrite these
python3.12 scenarios/engine-demo/run_acceptance.py build/linux-release ...   # see RUNBOOK
```

Next work (state 2026-12-12, lead).
- **Branch state:** local `engine/integration` = origin `engine/demo-baseline` =
  staging `cab2a78` + evidence commit (release-cab2a78). Each push is a fast-forward to
  demo-baseline only. PRs #7 and #8 had demo-baseline as base, so their heads are now
  contained in it. Origin `engine/integration` stays at 9c6e611. Hosted validation: PENDING.
- **No locally actionable engine task is open.** Deferred, recorded:
  - F3 benign-frame relabel (round 4);
  - outcome_revision export;
  - account-snapshot recovery (excluded scope);
  - a race-free simulator partial-fill mechanism (Richard request a);
  - T11g F4 manifest re-read window;
  - wiring atlas_api into the engine host (unscheduled; Miguel's deferred items first);
  - re-record the ownership.md hash in task1a/task1b-release.json once the rows settle.

Externally blocked (exact inputs needed):
- **Hosted CI on the exact revision:** the Actions allowance is exhausted and paid usage
  is not authorized. Hosted CI is needed before promoting origin engine/integration or
  merging to main. Native TSan runs only there.
- **Shared-contract owner:** the Proposed ownership.md rows (API/data signed off by
  Miguel 2026-12-11; simulator signed off by Richard 2026-12-11). Clearing them allows the
  demo bundles to bind V2 and a covered-gap V2 recovery scenario to be added.
- **Aryan:** the three-host lab and the dashboard profile on release-cab2a78; GCP credits.
- **Miguel:** the deferred atlas_api items (HANDOFFS Miguel item 6).
- **Richard:** optional requests a–c (HANDOFFS item 7); item 9's comment wording.

Restart:
- Read the controller packet, then this file.
- The staging worktree is /Users/natelevkov/AtlasRoute/worktrees/int-stage2
  (`engine/int-stage2`).
- Container atlas-int6-build is removed at the end of round 6. Rebuild in a fresh
  container from the pinned image and validate per "Next commands".
