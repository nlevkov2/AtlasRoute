# Engine demo handoffs (Richard, Miguel)

Purpose: ready-to-send handoff text from the engine integration lead to the simulator
owner (Richard) and the observability/capture owner (Miguel). The lead does not message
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
4. **Still open on your side:** V2 run-manifest hash (the engine must not stamp the config
   hash as the run-manifest hash, so V2 recovery stays unavailable until a manifest is
   admitted; the format is already proposed in spec 02 — SHA-256 of the exact admitted
   RunManifest bytes under `atlas-contracts/3.0.0`, `recovery_mode`/`recovery_schema_sha256`
   and the `NATIVE_RECOVERY_SCHEMA` artifact — and awaits the simulator owner's review);
   spec 02 §5 sign-off (given by Richard 2026-12-10); the "Publisher V2 recovery mode" row
   of `docs/contracts/ownership.md`, which is still Proposed. The stale pin is a hash *of*
   that file: `evidence/task1a-release.json` and `task1b-release.json` record
   `docs/contracts/ownership.md` as `658536ff…` (6228 bytes, 2026-11-30), but the 2026-12-08
   receiver work appended the receiver-boundary section, so it is now `8cd856c5…` (8222
   bytes). The engine side re-records those evidence hashes once the rows are settled.
5. **Request: two marketlab faults for fail-closed engine evidence** (from verification
   T6b, integrated in the local checkpoint above). The engine's wave-lifetime
   backstop and late-group quarantine are unit-tested only, because no existing fault can
   drive them end to end. `FEED` loss already gives a real FENCE_NOT_COVERED run
   (scenario `fence-uncovered`), but:
   - **Missing fence:** `REPORT_DROP` drops whole report writes and the gateway recovers
     them by replay (probes with count 1 and 2 both reconciled normally). Needed: a fault
     that suppresses the type-14 PublicationFence of the next N executions on an
     endpoint, including in status replies and replays → expected engine result
     `wave.blocked` FENCE_MISSING.
   - **Late execution group:** `CORRECT` changes price, not cumulative quantity. Needed: a
     fault that sends one extra execution group for a client child after its terminal
     report → expected `wave.late_execution` + session quarantine. The code depends on
     timing: LATE_GROUP_AFTER_TERMINAL (event detail AFTER_RECONCILED or AFTER_TERMINAL)
     once the child is TERMINAL, or LATE_GROUP_AFTER_NATIVE_TERMINAL (AFTER_NATIVE_TERMINAL)
     when the group lands after the venue's terminal report but before the wave reconciles
     (`execution/src/oms.cpp` apply_group). Both fail closed: deficit, account fence
     TERMINAL_HISTORY_EXCEEDED.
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
4. **Known gaps:** `request` is empty on type-10 and type-14 report frames (the gateway
   payload carries no request id for them); a frame first buffered and applied later never
   gets a gateway.event under its own child; `wave.blocked` is exercised end to end only as
   FENCE_NOT_COVERED (`fence-uncovered`), FENCE_MISSING and late groups only in unit tests
   (they need simulator faults); `evidence/engine-demo/release-43e8a25/gap-unrecovered/` is the first saved run with a non-empty
   `unrecovered_gaps`. Friction is now measured against the catalog admission
   reference (spec §538; ES/MES/NES 7000.00, CL 70.00): the demo denomination choice
   reports 26.75 USD vs 37.00 for the runner-up, checked exactly by `run_demo.py`.
5. **Sample runs to capture from:** `evidence/engine-demo/release-43e8a25/<scenario>/`
   (`engine__events.jsonl`, `engine__projection.json`, `engine__run.json`). Commands to
   reproduce: `docs/demo/RUNBOOK.md`.
