# Engine demo handoffs (Richard, Miguel, Aryan)

Purpose: ready-to-send handoff text from the engine integration lead to the simulator
owner (Richard), the observability/capture owner (Miguel) and the deployment/capture
lab owner (Aryan). The lead does not message
them directly (controller policy); Nate forwards or adapts these notes. Every claim
names the revision and evidence it rests on, so the recipient can verify it against the
repository instead of trusting the summary. Keep this file current with
`docs/demo/ENGINE_DEMO_STATUS.md`; stale items must be removed, not left as history.

Baseline for both notes: origin `engine/integration` @ `9c6e611` (promoted 2026-12-09):
runtime host, demo plants, planners, schedules, OwnerBinding, receiver fixes `311ac10`/
`39d43eb`, core source invalidation and per-child wave fences, catalog-referenced friction.
Acceptance evidence: `evidence/engine-demo/release-e60307c/` (identical source; 12/12
scenarios, 367/367 checks, Release, pinned `atlasroute-task1a:local`, live
`atlas-marketlab`). Hosted CI run 48285054155 on `9c6e611`: Debug, Release, ASan/UBSan and
TSan 76/76 each, format, contracts and fuzz smoke PASS.
Newer local checkpoint: `engine/integration` @ `43e8a25`+status (pushed as
`origin/engine/demo-baseline`). It adds:

- live readiness export: live `trading_ready`, `reached_running`, `failed_gates`, and
  per-owner `withdrawal`/`cause`;
- receiver §6.4 category handling;
- the receiver descriptor-pool read-race fix, with every unreadable payload reported;
- core cancel-reject handling;
- two new scenarios, `gap-unrecovered` and `gap-post-running`.

Validated locally only: Debug and Release full 80/80, targeted ASan 32/32, and acceptance
15/15 (755/755 checks), with every core journal replay VERIFIED in
`evidence/engine-demo/release-43e8a25/` and reviews T7k–T7q. Hosted CI is pending because
the Actions allowance is exhausted. The previous checkpoint was `a9d0ab8` (13 scenarios,
`evidence/engine-demo/release-a9d0ab8/`).

Newest local checkpoint: `release-f73fce9` (round 4; staging `f73fce9` plus its evidence
commit, pushed to origin `engine/demo-baseline`). It adds the `atlas-scenario/2` simulator
faults FENCE_DROP and LATE_GROUP (v3 vocabulary only, Proposed in ownership.md) and three
fail-closed scenarios (`fence-missing`, `late-group`, `late-group-within`), the ledger
quarantine reason and EXECUTION_QUARANTINED decision code, the `account:fenced` readiness
gate and the `gateway.event` `control`/`outcome` fields. Validated locally only: Debug and
Release full 83/83, ASan targeted, contracts, and acceptance 18/18 (1002 checks) with
every core journal replay VERIFIED in `evidence/engine-demo/release-f73fce9/` (reviews
T7y, T7z, T7aa, T7ab, T7ac). Hosted CI pending (Actions allowance exhausted).

Newer local checkpoint: `release-e36ab05` (staging merge `e36ab05` plus its evidence
commit, pushed to origin `engine/demo-baseline`). It implements Richard's 2026-12-11 V2
run-manifest change: a v3 shared bundle may carry the source run manifest as
`SOURCE_RUN_MANIFEST`. Details are in Richard's item 8. The export is unchanged.
Validated locally only:

- Debug and Release full ctest 84/84 and ASan targeted 59/59;
- contracts and the bundle-loader probe;
- acceptance 18/18 (1002 checks), with every core journal replay VERIFIED, in
  `evidence/engine-demo/release-e36ab05/`.

The change had an independent review (MERGE WITH FIXES, then MERGE after the fixes).
Hosted CI is still pending.

Newest local checkpoint: `release-cab2a78` (integration round 6, staging `cab2a78` plus
its evidence commit, pushed to origin `engine/demo-baseline`). It merges Richard's
`marketlab/v2-recovery` `55795b6`, PR #7 (`aryan/demo-stack` `8732627`) and PR #8
(`miguel/api-and-analytics` `0272c93`), the macOS `engine_replay.cpp` fix `310fe61`, and
independent-review fixes `cab2a78`. Validated locally only:

- Debug and Release full ctest 85/85 and ASan targeted 60/60; format, contracts, corpus,
  bundles and the bundle-loader probe; dashboard unit tests; `BUILD_TESTING=OFF` configure;
- acceptance 18/18 (1002 checks), with every core journal replay VERIFIED, in
  `evidence/engine-demo/release-cab2a78/`. Economics are identical to `release-e36ab05`.

The engine binary is unchanged and the export is unchanged. Hosted CI is still pending.

## For Richard (simulator / publisher)

1. **Time-zero events before the first definition loop: no change needed.**
   `LiveExchange::start()` admits scenario events at t=0 before it posts the first native
   definition loop. Spec 02 §5 requires a FROM_PACKET_ONE receiver to buffer incrementals
   while definitions are unresolved, so this ordering is legal. The receiver now does
   that (`311ac10`), and the original publisher scenario (SELL 5 @ 70.00 on LAB:CL:M03 at
   t=0) builds the book and fills (`first-trade-t0`, 27/27). Limit: if the definition loop
   takes longer than the receiver's successor bound (256 packets / 1 MiB by default), the
   receiver records `DEFINITION_STARTUP_BOUND` and needs ALRC recovery; under fixture
   recovery mode V1 that recovery is refused (never-updated baselines, spec 02 §8.4) and
   V2 requires an admitted run manifest, so the owner would stay INVALID (fail closed).
   Please confirm the definition loop is always emitted well inside that bound.
2. **Report numbering confirmed.** The publisher uses one RptSeq counter per instrument
   across trade, explicit and implied rows (`marketlab/src/cme_publisher.cpp`), which is
   what spec 02 §6.4 says. The receiver previously checked continuity over book rows
   only and refused every trade event; fixed in `39d43eb`. No simulator change.
3. **Deep (depth-2) demo bundle.** The ticker's `DEEP_CL_DEPTH2_V1` scenarios need a v2
   bundle binding; the engine demo uses fixture bundles under
   `scenarios/engine-demo/bundles/` that are byte copies of the publisher bundle with only
   the scenario and its derived hashes rebound (`make_bundles.py --check`). If you want
   these as first-class publisher scenarios, they can be resealed from those files.
4. **V2 run-manifest hash: agreed 2026-12-11; engine side delivered** (see item 8).
   Richard approved the spec 02 proposal with his SOURCE_RUN_MANIFEST change and signed
   off the "Publisher V2 recovery mode" row of `docs/contracts/ownership.md` on behalf
   of the simulator owner. Spec 02 §5 was signed off on 2026-12-10. The stale pin is a hash *of*
   that file: `evidence/task1a-release.json` and `task1b-release.json` record
   `docs/contracts/ownership.md` as `658536ff…` (6228 bytes, 2026-11-30), but the 2026-12-08
   receiver work appended the receiver-boundary section, so it is now `8cd856c5…` (8222
   bytes). The engine side re-records those evidence hashes once the rows are settled.
5. **Delivered: FENCE_DROP and LATE_GROUP are now usable by engine demo bundles**
   (checkpoint `release-f73fce9`). Thank you for building them (`43afebb`). The engine side
   did the shared-contract part without touching any released bytes: a new scenario tag
   `atlas-scenario/2` with `contracts/scenario-v2.schema.json`, admitted only under the
   unreleased v3 owning contract (`atlas-contracts/3.0.0`); scenario-v1, shared-v2, all
   released evidence and the older bundles are byte-identical. Core loads both faults
   (`EndpointFault::Kind::fence_drop`/`late_group`; FENCE_DROP `count` ≤ the run's
   `report_fault_count`), and `marketlab/src/scenario.cpp` got only the two adapter map
   entries plus an explicit LATE_GROUP no-op branch (approved by you 2026-12-11). The
   ownership.md row "Scenario tag `atlas-scenario/2` …" is signed off by you (simulator)
   and Miguel (API/data); the shared-contract owner is still Proposed.
6. **Receiver gap recovery is unavailable with the current recovery mode** (from verification
   T6c, branch `engine/verify-t6c`; scenario `gap-unrecovered`). The publisher's recovery
   mode `LAB_ALRC_NATIVE_CUT_V1` is refused by the receiver (`RECOVERY_CONTRACT_UNAVAILABLE`,
   then `RECOVERY_EXHAUSTED`), and the snapshot loop can only recover an owner that already
   committed a cut. So a CL owner that crosses the startup bound (256 packets) before its
   definitions arrive stays gapped for the whole run — the engine correctly refuses to run
   (fail closed), but there is no covered-gap counterpart. An incremental hole after
   RUNNING is likewise unrecoverable: scenario `gap-post-running` (an existing FEED fault,
   INCREMENTAL A+B loss) now shows it end to end — UNREPAIRED_GAP, three recovery attempts
   refused, RECOVERY_EXHAUSTED, the owner FAILED and dispatch stopped (staging
   checkpoint `43e8a25`, `evidence/engine-demo/release-43e8a25/gap-post-running/`). Needed: the V2 recovery
   contract (`LAB_ALRC_NATIVE_CUT_V2` and its aggregate schema, with the admitted
   run-manifest hash of item 4), so a covered-gap counterpart of both scenarios becomes
   possible. A separate post-RUNNING gap fault is no longer required.

### Richard's responses (2026-12-10, branch `marketlab/fail-closed-faults`)

- **Item 1, startup bound:** spec 02 §5 says "At startup buffer incrementals within successor
  bounds while definitions are unresolved", so the receiver's reading is signed off. The
  bound holds in every saved run: in `evidence/engine-demo/release-1d1c032/`, only
  `gap-unrecovered` (on purpose) records `DEFINITION_STARTUP_BOUND`. It is not guaranteed
  by construction: `LiveExchange::start()` posts the first definition loop after OPEN, so
  the opening book and t=0 events always come first, and their packet count grows with the
  background's `initial_levels` × `orders_per_level` × instruments per channel. Keep large
  opening books off a single channel, or ask for the loop to be emitted before the opening
  book.
- **Item 5, faults:** built in marketlab as `FENCE_DROP` (`endpoint`, `count`: the next
  `count` children that trade and end are never fenced; no type-14 is sent, retained for
  replay or set in status replies) and `LATE_GROUP` (`endpoint`: repeats the endpoint's
  latest client execution under a new execution ID after its terminal report, cumulative
  raised by its quantity, posted to the account, never fenced). Both act in
  `Exchange::scripted`, so journal replay repeats them (`marketlab/tests/faults_test.cpp`,
  replay digests equal). They are available only in `marketlab-scenario/1` for now. The
  engine demo bundles use shared `atlas-scenario/1`, whose fault list is fixed in the
  scenario-v1/shared-v2 schemas that every bundle pins by hash. Adding them there changes
  those hashes, so it needs Nate's go-ahead (core `EndpointFault::Kind`,
  `core/src/config.cpp`, `core/src/contracts/scenario.cpp`, the schemas and
  `make_bundles.py` reseal).
- **Item 4, V2 recovery:** not started. Before building, agree with Nate on the run-manifest
  format, the hash inputs and who admits the manifest. **`ownership.md` pin:** which pin is
  stale? `docs/contracts/ownership.md` has no revision pin.

- **Lead replies (2026-12-10):**
  - *Who changes the core parser and schema hashes:* done on the engine side (see item 5);
    `marketlab-scenario/1` keeps your faults as they are.
  - *V2 run-manifest format and hash inputs:* already proposed in spec 02 (item 4): the
    SHA-256 of the exact admitted RunManifest bytes under `atlas-contracts/3.0.0`, with
    `recovery_mode`/`recovery_schema_sha256` and the `NATIVE_RECOVERY_SCHEMA` artifact.
    The simulator owner admits/emits the manifest; the engine never substitutes the
    configuration hash. Please review that section and say what you would change.
  - *Which ownership.md pin is stale:* not a pin inside the file — the evidence files
    `evidence/task1a-release.json`/`task1b-release.json` pin the hash of
    `docs/contracts/ownership.md` (`658536ff…`), which no longer matches the file
    (`8cd856c5…` at `43afebb`; it changes again with every new Proposed row). The engine
    side re-records those hashes once the rows are settled; nothing for you to edit.

7. **How the engine demo uses FENCE_DROP, LATE_GROUP and FORWARDING_HOLD** (checkpoint
   `release-f73fce9`; bundles under `scenarios/engine-demo/bundles/`; absolute scenario
   times, every event at or after OFFSET 1.5 s):
   - `fence-missing`: FENCE_DROP endpoint 1 count 1 at 1.5 s, before the M03 SELL 5 @ 70.00
     offer. The engine's BUY 1 child fills and ends, no type-14 ever arrives, and after the
     5 s wave lifetime the core emits `wave.blocked` FENCE_MISSING and keeps its holds; the
     parent never ends, so `stop 3` ends FAILED SHUTDOWN_DRAIN_TIMEOUT. Constraint: the
     FENCE_DROP must be dispatched before the child's first trade.
   - `late-group`: LATE_GROUP endpoint 1 at 11.5 s (≥ 5 s after the offer; enforced by
     `tests/acceptance/test_demo_bundles.py`), after the BUY 1 child ended FILLED and its
     wave reconciled. The repeat states cumulative 2 of original 1; the real ledger refuses
     it (EXECUTION_HISTORY_GAP): no economic change, the account is fenced.
   - `late-group-within`: FORWARDING_HOLD endpoint 1 delay 1.5 s at 1.5 s; SELL 2 and
     SELL 3 @ 70.00 at 1.5 s; CANCEL of the 3-lot at 2.9 s; FORWARDING_HOLD 0 at 4.5 s;
     LATE_GROUP at 11.5 s → cumulative 4 of original 5, posted by the ledger, after which
     the core fails closed (terminal-history rule, session frozen, account fenced).
   - Timing this relies on (measured at this checkpoint): the engine authorizes its BUY 5
     ~0.13 s after the offers, so the held child always applies after the cancel (margin
     ~1.2 s); the hold stays below the gateway silence limit (one 1 s heartbeat gap + 1.5 s
     < 3 s); LATE_GROUP repeats the endpoint's latest client execution, so no other
     endpoint-1 execution may occur before it. A miss fails the run closed, never a false
     pass.
   - Requests (none blocks the demo): (a) a race-free partial-fill mechanism, e.g. a
     CANCEL triggered by admission of a held NewOrder, or "cap the next fill on endpoint E
     at N lots"; (b) truth rows recording the effect, not only dispatch (the child whose
     fence FENCE_DROP suppressed; LATE_GROUP's original/new execution ids and cumulative);
     (c) define LATE_GROUP with no earlier client execution on the endpoint (today
     `Gateway::late_group` throws and the simulator run aborts).

### Richard's responses (2026-12-11, reviewed at `98e3391`)

- **Adapter `marketlab/src/scenario.cpp`:** approved. `scenario_v3_test` and `faults_test`
  pass, and marketlab is 21/21 on macOS.
- **`ownership.md` row `atlas-scenario/2`:** signed off as simulator owner.
- **V2 run manifest / "Publisher V2 recovery mode":** approved, with one change.
  `OwnerContext` already gets every field except `run_manifest_sha256`, so the v3 bundle
  should carry the run manifest as an artifact with role SOURCE_RUN_MANIFEST. That
  introduces no cycle, because the manifest does not reference the bundle.
  - The spec should name the fields `recovery_mode`/`recovery_schema_sha256`.
  - The publisher should check that the cut is the last message in its packet before
    setting `cut_packet_message_count`.

8. **Delivered: SOURCE_RUN_MANIFEST in the v3 shared bundle** (checkpoint `release-e36ab05`;
   commits `aaf293d` and `f8b6228`; your simulator side of V2 is now unblocked).
   - **What the core loader enforces (`load_shared_bundle`):**
     - The artifact is required whenever any channel selects `LAB_ALRC_NATIVE_CUT_V2`
       (RECOVERY_CONTRACT_UNAVAILABLE without it). It is optional under V1, and refused
       in a tag-two bundle.
     - The carried manifest must be `atlas-contracts/3.0.0` and must admit on its own. Its
       own refusals keep their code, with the path prefixed `/SOURCE_RUN_MANIFEST`.
     - It must be **exactly equal to the bundle's CONFIGURATION document apart from
       `kind` and `artifacts`**: every channel, epoch, endpoint, selection, limit, the
       scenario binding and the free-form `annotations`. Generate both from the same
       source.
     - Every artifact it lists must be one the bundle admitted. CONFIGURATION may be the
       bundle's own or the foundation's.
     - The RunManifest artifact enum has no such role, so no cycle is possible.
   - **The receiver** refuses a companion whose `source_run_manifest` differs from the
     carried bytes.
   - **Schema changes (v3 only, unreleased):**
     - The SharedBundle artifact bound is 32 → 64, because the 31-artifact publisher
       baseline plus NATIVE_RECOVERY_SCHEMA plus SOURCE_RUN_MANIFEST is 33. The
       SharedArtifact role is free text, so no new enum value was needed.
     - The schema hashes changed: `shared-v3` `4807e8c1…` → `45d264fd…`, `foundations-v3`
       `2c536e7d…` → `002114d1…`, `scenario-v2` `027cf8b3…` → `ca0e0dc6…`. The engine-demo
       v3 bundles are resealed. marketlab's tests derive their bundles at run time, so
       nothing on your side pins the old hashes.
   - **Spec 02 §8.4.2 now states the delivery rule:**
     - the fields are named `recovery_mode` (in `CmePublisher::Options`) and
       `recovery_schema_sha256` (in `OwnerContext`);
     - your last-message check is added: before setting `cut_packet_message_count =
       message_ordinal+1`, the publisher verifies that the cut message is the last
       complete message of its packet, and refuses the response otherwise.
   - **For the simulator side:** in `marketlab/src/exchange.cpp` (about lines 213–219),
     replace the V2 refusal with `owner.run_manifest_sha256 = shared_artifact_hash(shared,
     "SOURCE_RUN_MANIFEST").bytes;`. Its comment ("the bundle does not carry those bytes")
     becomes stale. Also add the last-message check in `CmePublisher::recover`. Keep
     reading channels and epochs from the bundle CONFIGURATION, as today; the loader
     guarantees they equal the manifest's.
     - A V2 bundle needs NATIVE_RECOVERY_SCHEMA in both the manifest and the bundle, and
       `recovery_schema_sha256` on every V2 native channel.
     - The manifest file must sit inside the bundle directory, with its own artifacts
       reachable from it.
     - `tests/shared/scenario_v3_fixture.hpp` options `recovery_v2` and
       `source_run_manifest` build such bundles at run time.
       `tests/market_data/source_run_manifest.cpp` shows the admitted and refused cases.
   - **Ownership:** the API/data owner rows are signed off (Miguel, 2026-12-11). The
     shared-contract owner row (the v3 role and the bound) is still Proposed.

9. **Merged: your simulator side of V2** (`marketlab/v2-recovery` `55795b6`, checkpoint
   `release-cab2a78`). Reviewed independently: correct, and V1 output is byte-identical.
   - Your macOS report is fixed in `310fe61`: `engine_replay.cpp` narrows the file-clock
     count to `long long` before `std::to_string` (libc++ uses `__int128` there).
   - Review note, no change requested: in `CmePublisher::finish` the count and
     `message_ordinal` are taken in the same loop over the same packet, so the new check
     cannot fail with today's packer (every event ends at its packet's end). It is a guard
     for a future packer that cuts mid-packet. The comment "check it against the packet as
     sent" claims a little more than that; reword it when convenient. The
     `cut_packet_message_count` assertion in `scenario_v3_test` is correspondingly
     always true.
   - The committed demo bundles still bind V1 until the shared-contract row in
     `ownership.md` clears, so `marketlab-scenario_v3` is the only V2 run for now. After it
     clears, a V2 covered-gap recovery acceptance scenario is the next step.

## For Miguel (observability export / capture)

1. **Contract:** `engine/README.md` § "Export schema `atlas-engine-export/1`". One JSON
   object per line in `<run-dir>/events.jsonl`; `seq` is gap-free from 1; all engine
   times share one LOCAL_MONOTONIC clock (`clock` header); publisher SendingTime appears
   only as `source_sending_time` and is never mixed with engine time; quantities are exact
   integers or `"n/d"` rationals, money is `{coefficient, currency}`.
2. **Causal chain of a trade:** `command.submit` → `core.event grant.created` →
   `job.dispatched`/`job.result` → `core.decision` (AUTHORIZED, child) → `gateway.event`
   reports → `core.event child.fill` → `market.commit` covering the wave's publication
   fence → `core.event wave.reconciled` → parent terminal.
3. **New since the last note:** `gateway.event.child` now carries the child the core
   resolved the frame to (raw gateway id kept as `gateway_child`); `planner.decision`
   exports the DenominationPlanner's choice, alternatives and exact friction;
   `run.start.planner` names the planner actually running; `job.dispatched.action_rows`
   gives each action's target, side, kind, recipe, depth, limit, quantum, capacity,
   progress and predicted friction (so `planner.decision` ordinals resolve from the export
   alone); `parent.references` exports each parent's frozen admission reference prices
   once (projection keeps them as `parent_references`, terminal parents included).
   Also new: a `composed` array (outer recipe first, empty below depth 2) on market
   candidates and withdrawn keys in `core.decision`, on `job.dispatched.action_rows` and in
   projection candidates; `core.event wave.late_fence` (a fence for an already reconciled
   wave; LATE_FENCE_DUPLICATE or LATE_FENCE_CONFLICT → session quarantine) and the core
   decision codes TERMINAL_REPORT_CONFIRMED, DUPLICATE_TERMINAL_REPORT,
   NOT_SENT_CHILD_REPORTED, TERMINAL_HISTORY_CONFLICT, DUPLICATE_FENCE,
   FENCE_UNKNOWN_CHILD. A wave now reconciles only when every executed child's fence has
   arrived; with the simulator that is normally the last child's type-14 PublicationFence
   frame (its core decision carries `wave.reconciled`), not a later `market.commit`.
   In the local checkpoint: `gateway.event.child` follows the core decision for that frame
   (refused, quarantined, buffered and no-op frames export none; the wave-closing fence
   frame exports the fenced child) and a new `decisions` array gives each input's core
   decision (`kind`, `code`); a wave whose lifetime expires after private resolution
   without a covering fence emits `wave.blocked` (FENCE_MISSING or FENCE_NOT_COVERED,
   holds kept, parent WAVE_BLOCKED:<reason>) and can still reconcile later; an execution
   group after a terminal report emits `wave.late_execution` and quarantines
   (LATE_GROUP_AFTER_TERMINAL). Core journals are ATJR v6 (state digest layout 4); v3–v5
   are refused. `market.commit` and `readiness.gates` carry `unrecovered_gaps` (always
   present; `[]` when healthy; `[{instrument|null, packet, reason}]`), and gapped book rows
   carry `unrecovered_gap`. `atlas-engine --replay --config RUN/engine.json --journal
   RUN/engine/core.atjr` replays a run's core journal through the real reducers and prints
   one `atlas-engine-replay/1` JSON line (exit 0 only when VERIFIED). Each scenario's
   `checks.json` keeps that report as `journal.replay`.
   **New in checkpoint `43e8a25` (validated locally; evidence
   `evidence/engine-demo/release-43e8a25/`):**
   - **Meaning change:** `trading_ready` (status gates, `readiness.gates`, `wait-ready`) is
     now *live*: true only while RUNNING and every required gate holds. It goes false if
     a required receiver owner fails after RUNNING (the core stays RUNNING and other
     segments keep trading). The old latched meaning is the new `reached_running`.
     New `failed_required_owners` (owner ids whose gate does not hold).
   - `readiness.gates` lines continue after RUNNING on a state change (flow fields such as
     `cut` excluded; lines at least 250 ms apart, a change inside the window is deferred,
     not dropped; a change that reverts inside 250 ms appears only in `market.commit`).
   - Each markets row (and book row) gains `synchronization_state` (name string; the
     integer `synchronization` is kept) and `withdrawal`: null, or `{reason, applied_ns,
     clock: "LOCAL_MONOTONIC", synchronization_state}` for the owner's most recent
     withdrawal. This shows why an owner is down when `unrecovered_gaps` is `[]` (e.g.
     post-RUNNING `RECOVERY_EXHAUSTED`). `projection.json` gains `markets`.
   - Each markets row also gains `cause` (the first withdrawal since the owner was last
     available, same shape as `withdrawal`) and `worst_synchronization_state`; they clear
     with `withdrawal` when the owner is available again. For an owner that was *never*
     available (startup), `cause` is simply the run's first withdrawal and its reason can
     vary with timing (e.g. AUX_FRESHNESS vs DEFINITION_STARTUP_BOUND): use
     `unrecovered_gaps` as the authoritative startup root cause. Session rows gain
     `frozen` and `gap`; a top-level `failed_gates` names every failing gate (e.g.
     `owner:101`, `session:0:frozen`, `writer:events`, `lifecycle`), so a false
     `trading_ready` always has a reason.
   - The last `readiness.gates` line of a run is a stop-time flush taken during the drain,
     before gateway shutdown and the receiver STOP; it is not the terminal state. The
     final lifecycle (SEALED/FAILED) and ENGINE_STOP withdrawals are in `run.stop` and
     `market.commit`.
   - Status `receiver` block gains `unowned`, `unreadable` (total payloads that could not
     be read back; each is reported as an ingress loss or fault, never dropped silently),
     `unreadable_recovery`, `unreleased`, `recovery_frames`, `io_fault_count` and the first
     16 `io_faults` (`{error, detail, channel|null, loss_generation}`).
   - Core: parent reason `CANCEL_REJECTED`; `child.cancel_rejected` may carry detail
     `CANCEL_RETRY_CEILING` and can now come from an OrderReport; new no-op decision code
     `CANCEL_REJECT_AFTER_TERMINAL`.
   - Two new scenarios: `gap-unrecovered` (non-empty `unrecovered_gaps`, fail closed before
     RUNNING) and `gap-post-running` (data loss after RUNNING; dispatch stops).
   **New in checkpoint `release-1d1c032`** (local `engine/integration` = staging
   `1d1c032` plus its evidence commit, pushed to origin `engine/demo-baseline`; validated
   locally: Debug/Release 80/80, ASan targeted 32/32, acceptance 15/15 with 802/802 checks;
   hosted CI pending):
   - Status `receiver` gains `io_fault_counts` (object: every IoError name except NONE → exact count; NONE appears
     only if nonzero;
     values sum to `io_fault_count`). `io_faults` stays the first 16 rows; count faults from
     `io_fault_count`/`io_fault_counts`, never from the row list.
   - run.json `receiver_seal` (and the `run.stop` line) gains `io_fault_count`,
     `io_fault_counts` and `io_faults` for the whole run, taken after the receiver sealed.
   - Book rows (status and projection.json `books`) gain `cause`, equal to their owner's
     market row.
   - Status `receiver` gains `releases_deferred` and `releases_pending` (pool releases
     retried later under contention; `unreleased` now counts only releases the pool
     refused), run.json `receiver_seal` gains `releases_deferred`, and the fault counts gain
     `RELEASE_REFUSED`.
   - Core: new parent reason `AWAITING_FILL_GROUP` (the venue's normal "already terminal"
     cancel race, where every live child is venue-proven terminal and awaits its fill
     group; condition BLOCKED_UNKNOWN_CHILD). While any other child is still in flight the
     parent shows its control reason (e.g. CANCEL) instead; `CANCEL_REJECTED` now means a
     genuinely stuck rejected cancel. New `child.report` detail `CANCEL_REJECT_SUPERSEDED`
     (a report about an earlier, retired cancel request; the current cancel is unchanged).
     New fail-closed codes for history contradicting a venue's terminal report (not
     produced by marketlab): quarantine `NATIVE_TERMINAL_HISTORY_CONFLICT` and
     `LATE_GROUP_AFTER_NATIVE_TERMINAL`, account fence `TERMINAL_HISTORY_EXCEEDED`, and
     `wave.late_execution` detail `AFTER_NATIVE_TERMINAL`.
   - Receiver FAILED is now sticky: after `RECOVERY_EXHAUSTED`, new evidence (e.g.
     `UNREPAIRED_GAP`) still updates `withdrawal`, but its `synchronization_state` is
     FAILED rather than GAP_DETECTED. There is no in-run exit after exhaustion (receiver
     spec §8.5: an explicit restart is required and not implemented), so the owner stays
     FAILED until the run stops.
   **New in checkpoint `release-f73fce9`** (validated locally; acceptance 18/18,
   1002 checks; hosted CI pending):
   - `gateway.event` rows gain `control` (order_gateway ControlKind of a control outcome:
     1 cancel, 2 status, 3 replay, 4 account snapshot; 0 otherwise) and `outcome`
     (TransportOutcomeKind of a frame write: 1 rejected before send, 2 zero bytes sent,
     3 partial/possibly sent, 4 frame submitted, 5 transport failed/unknown; 0 when none).
     Both are raw integers like `event`/`type`; a provisional and a final outcome of the
     same request are not yet distinguished (no `outcome_revision` exported).
   - Decision codes are free-form `core.decision.code` strings; join events to their
     decision by `input`. A quarantining input now commits with code
     `EXECUTION_QUARANTINED` (was OK) and kind COMMITTED; a later benign frame in the
     same input no longer downgrades a FAULT or EXECUTION_QUARANTINED decision.
   - `execution.quarantined` detail is now the ledger's reason (e.g.
     `EXECUTION_HISTORY_GAP`; `REPLACEMENT_BEFORE_ASSOCIATION` for a replacement waiting
     for its association, benign and without an account fence; `FINANCE_QUARANTINE` if a
     port gives none). It was empty.
   - Readiness: `failed_gates` gains `account:fenced` (after the session gates); a fenced
     account makes `trading_ready` false and also blocks startup. The fence latches for
     the rest of the run (no account recovery path in this delivery). Fence reasons are in
     `projection.account_fence_reasons`.
   - Fault scenarios, what the export shows:
     - `fence-missing`: ordinary fill path (`child.fill`, `child.terminal` FILLED,
       `wave.private_resolved`), no type-14 `gateway.event`; after the wave lifetime one
       `wave.blocked` FENCE_MISSING with `ticker.holds` ≥ 1; no `account.fenced`; parent
       never terminal; at stop `run.stopping` ENGINE_STOP_COMMAND then `run.failed`
       SHUTDOWN_DRAIN_TIMEOUT.
     - `late-group` (late cumulative above the original): one input with `core.decision`
       COMMITTED EXECUTION_QUARANTINED and unchanged finance revision, carrying
       `account.fenced` FINANCE_ACCOUNT_FENCE and `execution.quarantined` (parent, child,
       detail EXECUTION_HISTORY_GAP); no economic change, no second fill; session not
       frozen; `failed_gates` `["account:fenced"]`; a later submit is `core.decision`
       REFUSED ACCOUNT_FENCED (HTTP 503) and creates no parent.
     - `late-group-within` (late cumulative within the original): `child.fill` 2,
       `child.terminal` IOC_REMAINDER_CANCELLED; each held status reply gives
       DUPLICATE LATE_FENCE_DUPLICATE with `wave.late_fence` DUPLICATE after
       `wave.reconciled`; parent CANCELLED (CANCELLED_WITH_RESIDUAL); the late input is
       `core.decision` FAULT LATE_GROUP_AFTER_TERMINAL with finance revision +1,
       `wave.late_execution` AFTER_RECONCILED (other details: AFTER_TERMINAL,
       AFTER_NATIVE_TERMINAL), `account.fenced` TERMINAL_HISTORY_EXCEEDED and a second
       `child.fill` 2; that frame's `gateway.event` child is empty (session freeze); no
       `execution.quarantined`; `failed_gates` `["session:0:frozen", "account:fenced"]`.
       The projection's order row keeps `terminal_reason` IOC_REMAINDER_CANCELLED with
       historical 4; the contradiction is carried by the events, not the row.
   - Replay: journals recorded before this checkpoint that contain a finance quarantine
     replay with a decision-code mismatch under the new binary; always replay with the
     binary that recorded the run (as `run_demo.py` does).
4. **Known gaps:** `request` is empty on type-10 and type-14 report frames (the gateway
   payload carries no request id for them); a frame first buffered and applied later never
   gets a gateway.event under its own child; `wave.blocked` FENCE_NOT_COVERED (`fence-uncovered`),
   FENCE_MISSING (`fence-missing`) and both late-group paths (`late-group`,
   `late-group-within`) are now exercised end to end; `evidence/engine-demo/release-43e8a25/gap-unrecovered/` is the first saved run with a non-empty
   `unrecovered_gaps`. Friction is now measured against the catalog admission
   reference (spec §538; ES/MES/NES 7000.00, CL 70.00): the demo denomination choice
   reports 26.75 USD vs 37.00 for the runner-up, checked exactly by `run_demo.py`.
5. **Sample runs to capture from:** `evidence/engine-demo/release-cab2a78/<scenario>/`
   (export unchanged from `release-f73fce9`)
   (`engine__events.jsonl`, `engine__projection.json`, `engine__run.json`). Commands to
   reproduce: `docs/demo/RUNBOOK.md`.
6. **Merged: PR #8** (`0272c93`, checkpoint `release-cab2a78`), with independent-review fixes
   in `cab2a78`. Please pull before your next change:
   - `CMakeLists.txt`: `find_package(Threads)` moved out of the test block. `atlas_api`
     links `Threads::Threads`, and the demo image configures with `BUILD_TESTING=OFF`, so
     that configure failed.
   - clang-format applied to `server.hpp`, `server.cpp` and `api_adapter_tests.cpp`. CI's
     format-check gate failed on lines over 100 columns and on include order. Purpose
     headers and function comments were added (repo rule).
   - `ApiBridge::core_publish_event` refuses unless two lane places are free. Before, with
     1023 events queued, the core could overwrite the slot the API thread was still
     copying. A stale or duplicate outcome no longer frees its slot twice.
   - `api_adapter_tests`: the core-thread fields are ordered by the atomic counter, and the
     fixed 10 ms sleep is a bounded retry on 410. A slow host previously hung for 30 s and
     then failed.
   - `dashboard/server.py`: scenario names must be one path component inside the
     evidence directory (`../..` previously reached any directory with an
     `events.jsonl`); a non-integer `delay_ms` answers 400.
   - `deploy/demo/compose.yaml`: the `--dashboard` profile now runs `server.py`. nginx
     served the page without its `/v1` API, so it rendered empty.
   - **Deferred to you (not blocking; `atlas_api` is not wired into the engine yet):**
     - `/v1/events` with no cursor replays the whole retained history synchronously. Past
       the 1 MiB subscriber bound, every new subscriber is force-closed without a gap
       event (about 10,000 frames of 105 bytes or more).
     - There is no cap on HTTP sessions or SSE subscribers.
     - CORS `*` on the mutating routes, with no auth validator configured, lets any
       browser page POST to the loopback API.
     - `analysis/pipeline.py` reads the analytics-v1 dataset files, not
       `events.jsonl`, so it cannot be pointed at an engine run directory as is. The
       README says so; the demo should not imply otherwise.
     - `analysis/test_pipeline.py` needs duckdb, which the pinned offline image lacks.
       The integration ran only the dashboard tests, so please keep running the pipeline
       tests yourself.

## For Aryan (deployment / capture lab)

1. **Merged: PR #7** (`8732627`, checkpoint `release-cab2a78`). Your three-host result on
   `e36ab05` (18/18, 1002 checks, 0 drops) matches the local acceptance.
2. **Changes to your files in `cab2a78`:**
   - the `dashboard` compose profile runs `dashboard/server.py` on `python:3.12-alpine`
     with the repository mounted read-only (`DASHBOARD_EVIDENCE` selects the evidence
     directory);
   - the demo image's `BUILD_TESTING=OFF` configure works again with PR #8 merged.
3. **Next:** rerun the three-host lab and `./demo.sh up --dashboard` on the new checkpoint,
   with the simulator, engine, dashboard and packet capture together, and share the
   results. Also, `deploy/lab/hosts.env.example` commits `root@10.0.0.x` targets; if those
   are real internal hosts, replace them with placeholders.
