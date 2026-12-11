# AtlasRoute engine host (`atlas-engine`)

The engine host composes the real engine components into one runnable process and
drives them from a single core thread. It links no simulator code: the LAB simulator
(`atlas-marketlab`) is a separate process reached only through its published market feed
and its order-gateway sockets.

| Component | Source | Role in the host |
|---|---|---|
| Receiver | `market_data/` (`OwnerRuntime`, `NativeReceiverIo`) via `MarketFeed` | native feed -> validated book generations, receiver journal |
| Ticker plant | `implied/` via `TickerService` | committed books -> direct/implied opportunity rows |
| Candidates | `CandidatePublisher` + `implied::project_for_parent` | per-parent trusted `CandidateView`s into the core |
| Core | `execution/` `CoreRuntime` | OMS, grants, waves, acceptance gate, fences |
| Finance | `core/src/execution/ledger_financial_port.cpp` | the REAL `LedgerFinancialPort` (never `FakeFinance`) |
| Gateway | `execution/order_gateway` `Client` + `CorePortAdapter` over `engine_io` | one session per configured endpoint |
| Planner | `PlannerWorker` (thread) + `PlannerPort` factory | default `DirectActionPlanner`; pluggable |
| Bridge | `execution/bridge` `market_update_from` | receiver public cuts and withdrawals into the core |

## Running

```
atlas-engine --identity                      # binary/build hashes for the receiver binding
atlas-engine --config engine.json --run-dir runs/x [--commands file]
atlas-engine --replay --config RUN/engine.json --journal RUN/engine/core.atjr
python3 scenarios/engine-demo/run_demo.py --build build/linux-debug --run-dir runs/demo-1 \
    [--scenario first-trade|refusal|equity-route]
```

`run_demo.py` binds a private copy of the v2 publisher companion to the engine binary
(the receiver refuses a binding naming another binary/build), selects the engine-side
startup policy `FROM_PACKET_ONE`, starts the engine (market sockets bound) and only then
the simulator, and drives the CLI commands below.

Commands (one per line, one JSON reply line each): `connect`, `wait-ready S`,
`submit INSTR BUY|SELL INSTRUMENT QTY [immediate|twap|vwap] [DURATION_S] [GUARD]`,
`cancel INSTR`, `wait-terminal INSTR S`, `status`, `sleep S`, `stop [DRAIN_S]`.
`INSTRUMENT` is a 32-hex id or a catalog alias such as `LAB:CL:M01`, or an exposure
basis label such as `LAB:SP500:NANO`; `QTY` is exact (`n` or `n/d`) in the resolved
basis. A named instrument parents in its own exposure basis with itself as the only
allowed instrument. A basis label parents in that basis (LAB:SP500:NANO is basis 201)
with the allowed denominations of the catalog's single substitution profile over it
(`LAB:SP500_DENOMINATIONS`: ES, MES, NES delivering 100/10/1 atoms per contract); the
publisher projects such a parent as one TARGET_EXPOSURE mandate per plant, and with
`"planner": "denomination"` the planner chooses the mix (`submit nano-127 BUY
LAB:SP500:NANO 127 immediate 4`). A price guard needs a named instrument. Resolution is
`resolve_target` (engine/include/atlas/engine/commands.hpp). A single-member substitution
profile, or any single target in a basis other than its own, is also projected as an
exposure mandate (never as `floor(basis units)` lots).

Every line is parsed fail closed (`parse_submit`, `parse_seconds`): a wrong argument
count or trailing token (`ARGUMENTS`), an unparseable or out-of-range number of seconds
(`INVALID_SECONDS`, for `wait-ready`, `wait-terminal`, `sleep`, `stop`), a side other than
`BUY`/`SELL` (`INVALID_SIDE`), an algorithm word other than `immediate`/`twap`/`vwap`
(`INVALID_ALGORITHM`) and a malformed or non-positive duration (`INVALID_DURATION`) are
refused with `ok: false`; an unparseable guard is refused `INVALID_PRICE_GUARD` by the
spec builder. Nothing falls back to a default once an argument was given.

## Journal replay (`--replay`)

```
atlas-engine --replay --config RUN/engine.json --journal RUN/engine/core.atjr
```

replays a recorded run's core journal through the real core reducers and the real
`LedgerFinancialPort`, send-disabled (`execution::replay_journal`: `RuntimeMode::replay`,
`NullGatewayPort`, no socket, no worker). The core binding is built by `assemble_core`
(`engine/include/atlas/engine/assembly.hpp`), the same function `EngineHost::create()`
uses, so the replayed `RuntimePolicyV1` and `LedgerFinancialPort::initial` state are the
live run's by construction. Pass the run's own `engine.json` (it names the run's bound
companion under `RUN/publisher/`) and use the same `atlas-engine` binary that recorded the
run: like the live host, replay admits the receiver companion, which names that binary.

The journal is opened read-only and read once, before the assembly (an unreadable journal
is refused without it); no other run-directory file is opened (the
live path that creates `core.atjr`/`receiver.atjr` for writing is never called) and the
configuration, bundle and companion are only read. One JSON line (`atlas-engine-replay/1`)
is printed: `verified`, `verdict`, `detail`; `journal` (path, bytes, sha256, header
`file_version`/`file_kind` next to this binary's `reader_version`/`reader_kind`, reader
`status` and `reason`, `entries`, `recorded_decisions`, `last_verified_sequence`);
`binding` (run, host, boot, config/catalog hashes, routes, public channels); `replay`
(`applied`, `deterministic`, `mismatch_count`, first 16 `mismatches`);
`final_state_digest`; `last_recorded_decision` (admission, commit, kind, code, finance
revision, state digest); `digest_match`; `would_send` (activations, controls, fences the
replay would have sent) and `recorded_effects`.

Exit status 0 (`VERIFIED`) only when the journal is COMPLETE, every recorded input carries
its decision and every one replays, every replayed decision
equals the recorded one (CoreSeqs, classification, code, finance revision, effects, state
digest), at least one decision exists and the final replayed digest equals the last
recorded decision's digest. Exit 1 when the replay ran and failed: `JOURNAL_UNSUPPORTED`
(another file version/kind, e.g. a v5 journal under a v6 reader), `BINDING_MISMATCH`
(journal run/boot/config differs from the configuration), `DECISION_MISMATCH`,
`JOURNAL_INCOMPLETE` (truncated/corrupt tail, replayed only to the last verified record;
or an input without its decision before the end),
`NO_DECISIONS`, `DIGEST_MISMATCH`. Exit 2 when refused before replay: usage, `CONFIG`,
`ASSEMBLY` (any `assemble_core` refusal, e.g. a companion bound to another binary) or
`JOURNAL_UNREADABLE`.

COMPLETE is structural: the file ends on a verified decision record. A standalone replay
cannot tell that the writer stopped early (a latched writer failure right after a
decision); the demo checks that separately by comparing the journal's record count with
the run summary (`engine/run.json` `core_journal`, see `scenarios/engine-demo/journal_check.py`).

## Admission reference prices (Pref)

Predicted friction is `signed lots x multiplier x (price - Pref)` per bundle, plus the
catalog fee in the planner. Pref is the catalog admission reference of each instrument
(`FinancialAdmission.reference` -> its anchor value: LAB:ES/MES/NES 7000, LAB:CL 70), per
the master spec, never a live quote: the first projection's side or timing cannot bias
it, and an instrument with no rows at admission is still priced. At startup the host
builds the table for every instrument the plants compile (`admission_references`) and
refuses to start if one has no anchor. Each parent freezes the table at its first
projection; it is exported once as `parent.references` and kept in the projection
(`parent_references`, last 256 parents) after the parent goes terminal. For the demo
denomination parent (BUY 127 LAB:SP500:NANO at ES/MES 7000.25, NES 7000.50) the planner
states 26.75 USD for 1 ES + 2 MES + 7 NES against 37.00 USD for 1 + 1 + 17.

## Schedules (TWAP / static VWAP)

`submit INSTR SIDE INSTRUMENT QTY twap DURATION_S` and `... vwap DURATION_S` create a
parent whose schedule runs from now to now + DURATION_S (deadline max(2 x duration,
60 s)); the core releases grants over time from the schedule's cumulative entitlement and
each grant becomes its own child wave. The optional `schedule` config block sets what the
core uses:

```
"schedule": {"twap_bins": 4, "volume_profiles": {"front": [1, 3]}, "vwap_profile": "front"}
```

`twap_bins` (1..60, default 60) equal TWAP bins (the demo template uses 4);
`volume_profiles` named prior-bin weights (1..60 positive integers each). At startup the
bound catalog's VOLUME_PROFILES are added under their catalog id as exact integer
weights (`resolve_schedule`; LAB:STATIC_VWAP bins 0.1/0.2/0.4/0.3 become 1:2:4:3); a
configured profile with a catalog name refuses startup. `vwap_profile` names the profile
a `vwap` submission uses (configured or catalog); when it is unset, no profile is
configured and the catalog defines exactly one, that one is used; otherwise without it
`vwap` submissions are refused `NO_VOLUME_PROFILE`, and a name that exists nowhere refuses
startup. Expected 4-bin releases: 10 lots TWAP [2,3,2,3], VWAP [1,2,4,3]; 27 lots TWAP
[6,7,7,7], VWAP [2,6,10,9]. The settings are installed into the core policy before the
run starts (`apply_schedule`), and the
translation from a CLI submission to the exact ParentSpec is `build_parent_spec`
(engine/include/atlas/engine/commands.hpp), shared by the host and the tests.

## Ticker plants

Each `tickers[]` entry is one plant. Owners are given either as the single-owner fields
(`owner_channel`, optional `layout_channel` and `instruments`) or as an `owners` array of
those objects; one receiver owner may feed only one plant. `selection` names the support
selection: `basic_cl` (default, BASIC_CL_DEPTH1_V1), `deep_cl` (+ DEEP_CL_DEPTH2_V1),
`equity_direct` (LAB_EQUITY_DIRECT_V1) or `demo` (all three). The demo plant binds owners
101 and 102:

```
"tickers": [{"selection": "demo", "conflict_prefix": 77,
             "owners": [{"owner_channel": 101}, {"owner_channel": 102}]}]
```

Each owner is bound to the catalog layout channel it publishes through the plant's
explicit `implied::OwnerBinding`: `channel` is the receiver owner (101 CL, 102 equity; not
the CL definition channel 201), `layout_channel` is that owner's native binding `source`
channel in the bound bundle (1, 2; unset for a LAB_EXTENSION owner), and `allowlist` is
the sorted selected subset of its admitted native instruments. The plant compiles against
the original catalog. A configured `layout_channel` only cross-checks the bundle's value
(mismatch refuses startup). The owner epoch is not bound; it may advance on recovery.

The matcher depth passed to the selection is the bound scenario's `native_depth`, read
through the same contracts loader the simulator uses; an explicit `matching_depth` must
equal it or the engine refuses to start. Below depth two the composed rows stay
ANALYTICAL_ONLY and are never published; a scenario `native_depth` 0 (a matcher that
implies nothing) refuses startup for every selection with recipes (`basic_cl`,
`deep_cl`, `demo`). The publisher takes the ticker's own best row of each construction
(`best_per_construction`) and diffs it against what it last published:

* withdrawn by key (`MarketUpdate.withdrawn`, before any installation, so the core
  supersedes jobs that captured it) when the row is gone, when any instrument it depends
  on (target, consumed resource or source book) is quarantined, or when a
  decision-relevant field changed (`decision_signature`: identity, limit, quantum,
  conflict, actionability, opacity, delivered progress, consumed resource keys and lots,
  source book instruments and lineages);
* installed in place (no withdrawal, no supersession) when only capacity, friction or
  source book versions/cuts changed: the core gate revalidates the newer view exactly
  (same resources, limit not worse, enough capacity) when the plan returns.

Rows are keyed exactly as the core keys them (`candidate_key(view)`): target, side,
kind, recipe, composition depth and the composition chain (`composed_recipes`, outer
recipe first; empty at depth one or less, one recipe per level from depth two). A
depth-two row and the depth-one row of its outer recipe therefore coexist, and a
retraction names the chained key the core stored. When a receiver invalidation reaches
the core it erases every view naming an invalidated instrument as target, consumed
resource or source book; the publisher forgets the same rows by the core's own predicate
(`view_references_any`), so an unchanged row is installed again at the next publication
(after the owner's recovery when it was also quarantined).

Market-driven changes are published in the same turn, right after the receiver input and
plant refresh and before any gateway event or planner result of that turn is applied.

## Readiness (fail closed)

The host moves the core to READY then RUNNING only when, simultaneously: every receiver
owner publishes an available (VALID/LIVE) generation; every ticker plant has published;
every configured gateway session is READY in the core (reconciled, no gap, not frozen)
and READY_NEW in the gateway; the core's account is not fenced; and no durable writer has
failed. Submissions before that
are refused by the core (`RUN_NOT_RUNNING`). The final owner rows are also saved as
`markets` in `projection.json`.

After RUNNING the core stays RUNNING whatever the gates show: other owners and segments
keep trading, a lost owner's candidates are withdrawn by the bridge and the publisher,
and nothing is revoked or stopped by the readiness report. The report tells the truth,
though. The gates snapshot (`status.gates`, the `wait-ready` reply and `readiness.gates`
lines) carries:

| Field | Meaning |
|---|---|
| `reached_running` | latched: the host moved the core to RUNNING through every gate at some point; never cleared |
| `trading_ready` | live: `reached_running` and `failed_gates` is empty, i.e. the core lifecycle is still `RUNNING` (not stopping, draining, sealed or failed) and every startup gate above holds now. After RUNNING it goes false when a required owner withdraws or fails, a session freezes, gaps, leaves READY in the core or READY_NEW in the gateway, the account is fenced, a writer fails, or the core leaves RUNNING; it is true again once the gate recovers (the account fence latches for the rest of the run: this delivery has no account recovery path, account-snapshot recovery being excluded scope, so it stays false to the end). `wait-ready` waits on this value |
| `failed_required_owners` | owner ids whose market gate does not hold (`available` false), in owner order. Every configured receiver owner is required, the same rule as startup readiness; `[]` when every owner holds |
| `failed_gates` | every gate failing now, in this order: `owner:<id>`, `plant:<index>` (unpublished; only before the first publication, since a plant's publication revision never returns to 0), `session:<slot>:missing` (no core row), `session:<slot>:not_ready`, `session:<slot>:frozen`, `session:<slot>:gap`, `session:<slot>:gateway` (not READY_NEW), `account:fenced` (the core's latched account fence: `admit_parent` refuses every submission 503 `ACCOUNT_FENCED`; reasons in `projection.account_fence_reasons`), `writer:journal` (core journal), `writer:events` (export), `lifecycle` (core not RUNNING, including before RUNNING). `trading_ready` is false exactly when RUNNING was never reached or this list is non-empty, so a false value always names its reason |

Session rows carry the core's `frozen` and `gap` flags beside `core_ready`, so a
broken session gate is visible in the row too.

`trading_ready: true` does not mean every instrument is tradable. The gates are
owner-, session-, account- and writer-wide: an instrument quarantined after a receiver gap
(`status.quarantined`), a source held by an unreconciled wave (plant holds) or a row
withdrawn by the plant is not in them, and those are refused per candidate.

`readiness.gates` lines are emitted when the gate signature changes, before and after
RUNNING; the gates are checked every 20 ms. Before RUNNING the signature is the whole
snapshot, with each plant's publication revision reduced to "has published" (unchanged
rule). After RUNNING it also ignores the fields that move with steady market and order
flow: owner `cut`, the `applied_ns` of `withdrawal` and `cause`, plant `direct_rows`,
and session `applied`/`acked`. A line therefore records a state change, never a packet.
State changes are availability, synchronization, gap list, withdrawal or cause reason and
state, worst state, session state including `frozen`/`gap`, writers, lifecycle, readiness
and failed gates. A same-reason withdrawal re-record while an owner is already down (for
example repeated `AUX_FRESHNESS` while FAILED) only moves `applied_ns`, so it emits
nothing. A different-reason re-record emits one line. After RUNNING lines are also
spaced at least 250 ms apart. A change inside that window is deferred to the next check
after the window, not dropped, so a flapping owner yields a few lines per second at most.
A change that reverts within the window is not reported as a readiness line, but its
withdrawal stays in its `market.commit` line. At stop, once the core drain ends, the
current gates are exported once more if they differ from the last line, ignoring the
spacing, so a change deferred when the run ends is not lost. That line shows the
lifecycle the drain reached (`DRAINING`, or `STOPPING`/`FAILED` when it did not
complete), `trading_ready: false` and `lifecycle` in `failed_gates`. Lines during the
drain show `STOPPING` the same way.

Each `markets` row (one per receiver owner) is
`{owner, available, validity, synchronization, synchronization_state, cut,
unrecovered_gaps, withdrawal, cause, worst_synchronization_state}`. `validity` and
`synchronization` keep their integer encoding (0 with no published generation).
`synchronization_state` is the stable name of the owner's published synchronization:
`UNSYNCHRONIZED`, `LIVE`, `GAP_DETECTED`, `SNAPSHOT_PENDING`, `APPLYING_SUCCESSORS` or
`FAILED` (`NONE` with no generation). `withdrawal` and `cause` say why the owner is
unavailable even when `unrecovered_gaps` is `[]`. For example, after a post-RUNNING
incremental loss whose recovery ended `RECOVERY_EXHAUSTED` and whose repair deadline then
re-recorded `UNREPAIRED_GAP`:

```json
{"owner": 101, "available": false, "validity": 3, "synchronization": 3,
 "synchronization_state": "GAP_DETECTED", "cut": {"channel": 101, "epoch": 1,
 "packet": 812, "message": 0, "event": 2240}, "unrecovered_gaps": [],
 "withdrawal": {"reason": "UNREPAIRED_GAP", "applied_ns": 91334567890,
                "clock": "LOCAL_MONOTONIC", "synchronization_state": "GAP_DETECTED"},
 "cause": {"reason": "GAP_DETECTED", "applied_ns": 90234567890,
           "clock": "LOCAL_MONOTONIC", "synchronization_state": "GAP_DETECTED"},
 "worst_synchronization_state": "FAILED"}
```

The host keeps one record per owner and no history:

- `withdrawal` is the owner's most recent receiver withdrawal: the `AvailabilityChange`
  reason, the `applied_ns` of that receiver application on the engine steady clock
  (also the `t_ns` of its `market.commit` line), and the synchronization state it left.
- `cause` has the same shape and is the first withdrawal since the owner was last
  available: the root cause. Later re-records never replace it, for example
  `AUX_FRESHNESS` or `UNREPAIRED_GAP` recorded while the owner is FAILED. (The receiver
  no longer regresses FAILED to GAP_DETECTED since T9f; the rule is defensive.)
- `worst_synchronization_state` is the most severe state any of those withdrawals left.
  The ranking, least to most severe, is LIVE, APPLYING_SUCCESSORS, SNAPSHOT_PENDING,
  GAP_DETECTED, UNSYNCHRONIZED, FAILED.

All three clear to `null` together when the owner becomes available again; the earlier
withdrawals remain in their `market.commit` lines. They are `null` for a healthy owner,
and for an owner that has never been available and was never withdrawn. Observability
only: none of them takes part in any readiness decision.

## Run directory artifacts

| File | Content |
|---|---|
| `events.jsonl` | engine export (schema below) |
| `core.atjr` | core journal, ATJR v6 kind 4 (`atlas-core-journal/1`; state digest layout tag 4; v3/v4/v5 files are refused), byte-identical to `MemoryJournal` |
| `receiver.atjr` | receiver journal, ATJR v2 (replayable with `atlas-md-receiver --replay` given the same binding) |
| `projection.json` | final projection: parents, orders, fills, wallets (positions, fees, cash, margin), reservations, candidates, books (a book under an unrecovered receiver gap carries `unrecovered_gap` = its reason and is listed even with no level; every book row carries its `synchronization_state` and its owner's `withdrawal` and `cause`, as on the owner's readiness row and null while the owner has no record, since a withdrawn owner keeps its last depth diagnostically), and `markets` = the final readiness owner rows (see Readiness), taken before the receiver's stop barrier |
| `run.json` | stop summary: drain, gateway shutdown, receiver seal (`receiver_seal`: `success`, `reason`, `packets`, `releases_deferred`, plus the whole run's `io_fault_count`, `io_fault_counts` and first 16 `io_faults`, the shape `status` uses), core seal, journal/export status; the `run.stop` export line carries the same summary except `export`, which is recorded after that line is written |

`run_demo.py` adds `engine.json`, `publisher/` (bound companion), `status.json`,
`checks.json`, engine stdout/stderr and the simulator's stdout/stderr, journal and result.

## Export schema `atlas-engine-export/1`

Every line is one JSON object with a common header:

| Field | Meaning |
|---|---|
| `schema` | `atlas-engine-export/1` |
| `seq` | export sequence, strictly increasing and gap-free from 1 |
| `kind` | event family (table below) |
| `clock` | `{id: 3, epoch: 1, domain: "LOCAL_MONOTONIC", host, boot}`: scope of `t_ns` |
| `t_ns` | engine steady-clock time the event was applied/observed |

All engine times (`t_ns`, `first_byte_ns`, `final_byte_ns`, core admission) share that
one clock. Publisher `SendingTime` is exported only as
`source_sending_time: {clock: "PUBLISHER_SENDING_TIME", value_ns}` and never mixed with
engine time. Quantities are exact integers or rationals written `"n/d"`; prices and limits
are integer coefficients at the instrument's catalog scale; money is
`{coefficient, currency}`.

| `kind` | Causal identities and fields |
|---|---|
| `run.start` | run, epoch, config/catalog hashes, receiver effective hash, startup policy, routes, the planner actually running (`direct`, `denomination` or `injected`), public channels, sessions, tickers, lifecycle clock label |
| `market.commit` | owner, channel/epoch/path, receive ordinal, receiver observation id, receiver input ordinal, packet sequence, first/final byte ns, committed cut `{channel, epoch, packet, message, event}`, lineage, availability, withdrawal reason, `unrecovered_gaps` (always present: the owner's receiver gaps after this application, `[{instrument: hex or null for the whole channel, packet, reason}]` in discard order, e.g. `DEFINITION_MISSING`, `REPORT_ZERO`, `DEFINITION_STARTUP_BOUND`; `[]` when healthy). Observability only: the receiver alone decides availability, and a gapped book stays INVALID/GAP until a covering recovery installs |
| `core.decision` | core input id, producer, owner sequence, first/final byte ns, admission/commit CoreSeq, decision, code, finance revision, state digest, effects; for market inputs the cuts, candidates (target, side, limit, quantum, bundles, progress, friction, conflict, kind, recipe, composition depth, `composed` chain), invalidated targets and withdrawn construction keys (with `composed`) |
| `core.event` | core public event sequence/cut, event name (`grant.created`, `child.fill`, `wave.reconciled`, `parent.terminal`, ...), parent, child, detail, causing input id |
| `planner.decision` | job id, lease generation, planner status, chosen selection (`ordinal`, `bundles`), exact predicted progress (rational string in the parent basis) and friction (Money: integer `coefficient` at the currency's scale, `currency`), every retained alternative in objective order (`rank`, selection, exact progress, exact friction), one note per job action (`ordinal`, `code` = `SEARCHED` or the exclusion reason, `upper_bundles`) and the inputs the planner deliberately deferred to finance. Emitted by the DenominationPlanner only, before the job's `job.result`; the projection keeps the last 64 as `planner_decisions` |
| `job.dispatched` / `job.result` / `job.superseded` | job id, parent, grant id and amount, action count, `action_rows` (per job ordinal: target, side, kind, recipe, composition depth, `composed` chain, limit, quantum, maximum bundles, exact progress, predicted friction Money) so `planner.decision` ordinals resolve, lease generation; result status, selected bundles |
| `parent.references` | parent, `source` = `CATALOG_ADMISSION_REFERENCE`, the frozen Pref table (`instrument`, exact `quote`); once per parent at its first projection |
| `gateway.connect` / `gateway.event` | session slot and endpoint, io owner sequence, event kind (numeric `ClientEventKind`), session state, original/previous report sequence, report type, replay flag, request id, `child` = the child the core accepted the event's input as, decided from the core decision for that input and never from the events it happened to cause: a report frame the core committed, or matched as a duplicate of history it already applied (a repeated report, fence or execution, `LATE_FENCE_DUPLICATE`), exports the child its payload names when the core knows that child on the frame's session (an execution fragment exports the child of the economic group it completes, nothing while the group is incomplete); a transport outcome exports the child of its activation. Refused, quarantined (`UNKNOWN_CHILD`, `GROUP_OWNER_MISMATCH`, `REPORT_IDENTITY_CONFLICT`, any session freeze), buffered (`BUFFERED`) and no-op (`FENCE_UNKNOWN_CHILD`, `SESSION_FROZEN`, non-material) inputs export an empty `child`, even when a freeze withdraws another undelivered child (`child.withdrawn`); the fence frame that closes a wave exports the fenced child; events with no core input (gateway duplicates, deadlines) export none. `decisions` = the core decision of each input (`kind`, `code`), `gateway_child` = the raw gateway payload child id, `control` = the control a `control_outcome` (5) concerns (order_gateway `ControlKind`: cancel 1, status 2, replay 3, account snapshot 4; 0 for other events), `outcome` = the transport outcome kind of a frame write (`TransportOutcomeKind`: 1 rejected before send, 2 zero bytes, 3 partial possibly sent, 4 frame submitted, 5 failed unknown; 0 when the event carries none, e.g. a control rejected before any write), reason. The line is written after the core applied the frame but keeps the observation time, so its `t_ns` precedes the core events it caused |
| `ticker.holds` | plant owners, hold overlay revision, hold count, plant reason |
| `candidate.quarantine` | owner, receiver withdrawal reason, instruments withheld until a recovery of that owner installs (no row whose target, consumed resource or source book is one of them is offered) |
| `readiness.gates` / `readiness.running` | every gate's state (receiver owners with availability, `synchronization_state`, `unrecovered_gaps` as on `market.commit`, `withdrawal`, `cause` and `worst_synchronization_state` (see Readiness), plants with owners, selection, matcher depth and publication, sessions with `frozen`/`gap`, writers, lifecycle, live `trading_ready`, latched `reached_running`, `failed_required_owners`, `failed_gates`), emitted on change before and after RUNNING and once more at stop (see Readiness); whether RUNNING was reached |
| `command.submit` | instruction, side, named instrument (empty for a basis target), basis, allowed instruments, exact quantity, algorithm, outcome code, detail (parent id, substitution profile of a basis target) |
| `run.stop` | the stop summary also written to `run.json` |

Causal chain of a trade: `command.submit` (parent) -> `core.event grant.created` ->
`job.dispatched`/`job.result` (job) -> `core.decision` (worker input, AUTHORIZED, child) ->
`gateway.event` reports (session, report sequence, request/child) -> `core.event
child.fill` -> `market.commit` whose cut covers the wave's publication fence ->
`core.event wave.reconciled` -> parent terminal.

`status` additionally reports, for diagnosis only: the receiver's books, every basic
ticker instrument's plant copy (presence, definition version, state, validity,
synchronization, level counts by side, current direct-row gate) next to the receiver's
own published row, and the quarantined instruments. Its `receiver` block counts
`datagrams`, `unowned` (datagrams no owner applied), `unreadable` (ingress datagrams or
recovery frames whose payload could not be read back from the descriptor pool after the
bounded contention retry; each is reported, never silently dropped: a datagram as an
INGRESS_HANDLE_UNREADABLE ingress loss, a recovery frame as a HANDLE_UNREADABLE fault),
`unreadable_recovery` (the recovery-lane part of `unreadable`), `unreleased` (core pool
releases the pool refused outright, each also a `RELEASE_REFUSED` fault),
`releases_deferred` (core releases that outlasted the bounded contention retry and were
deferred: the receiver I/O layer retries them every core turn and once more after its
reactor thread is joined, before the seal decides; one still unreleased then is a
`SLOT_LEAKED` fault and an outstanding handle), `releases_pending` (deferred releases not
completed yet), `recovery_frames` (recovery frames applied to an owner), `commits`,
`invalidations`, `recovery_requests`, `ingress_faults`, `bound_sockets`,
`io_fault_count` (the exact total of receiver I/O faults recorded so far),
`io_fault_counts` (the exact count per error name: every receiver `IoError` except `NONE`
is always present, e.g. `HANDLE_UNREADABLE`, `INGRESS_FULL`, `SLOT_LEAKED`,
`DRAIN_INCOMPLETE`, `RELEASE_REFUSED`, and the values sum to `io_fault_count`) and
`io_faults` (the first 16 faults in recording order as `{error, detail, channel|null,
loss_generation}`). The receiver I/O layer keeps only the first 64 fault rows verbatim
(`kRetainedIoFaults`) but counts every fault exactly, in total and per error, and a
status poll copies only the 16 rows it shows; count faults from
`io_fault_count`/`io_fault_counts`, never from the length of `io_faults`. `run.json`'s
`receiver_seal` carries the same three fault fields plus `releases_deferred` for the whole
run, taken after the receiver sealed (so a seal `DRAIN_INCOMPLETE` or a leaked deferred
release is counted too).

## Receiver-gap quarantine (fail closed)

An instrument-scoped receiver withdrawal (a book or trade row the receiver could not
apply, for example `DEFINITION_MISSING`) loses book state that only a recovery
installation restores. The host quarantines those instruments: no candidate that
depends on them (as target, consumed resource or source book, so recipe and composed rows
over a quarantined source too) is published until a successful recovery result of the
same owner, even if a later receiver commit shows them VALID/LIVE again. Since receiver `9009290` the receiver itself holds
such owners unavailable (an unrecovered gap) until a covering recovery, so the host
quarantine is defence in depth. The receiver's gap list and each gap's reason are exported
on every `market.commit` and `readiness.gates` line (`unrecovered_gaps`) and on the
affected `status`/projection book rows (`unrecovered_gap`), so a consumer can tell why an
owner or book is unavailable, not only that it is.

## Live findings (2026-12-09, pinned container, Release, v2 publisher bundle)

All 12 demo scenarios pass against a live `atlas-marketlab` with the real core, ledger
financial adapter, gateway and receiver (`evidence/engine-demo/release-f85a6c6`,
363/363 checks): first-trade and first-trade-t0 (real ack + fill, parent FILLED, exact
ledger), refusal, equity-route, two-segment, denomination, TWAP/VWAP on CL and NES,
deep-depth2 and its depth-1 control. The 2026-12-08 first-trade blocker (time-zero rows
before the first definition loop) was a receiver gap, not a simulator defect: spec 02 §5
requires startup buffering, implemented in receiver `311ac10`; trade-row report numbering
was fixed in `39d43eb`. Release builds are used for acceptance; Debug under emulation can
miss the planner deadline.

## Known limitations (current revision)

* **One parent per (target, side).** The core keys candidates by construction (target,
  side, kind, recipe, composition depth), and the host publishes the ticker's best row of
  each construction (`best_per_construction`) for the oldest live parent of each (target,
  side); a younger parent on the same target and side plans over the same views.
* **Second segment.** The host admits any configured endpoints in one Client (sessions
  are sequenced independently); candidates exist only where the plant's selection
  compiles coverage (`basic_cl` covers CL only; `demo`, used by the demo template, adds
  the equity denominations on owner 102 and the depth-two CL recipes).
* **Planner.** `"planner": "direct"` (core DirectActionPlanner, default) or
  `"denomination"` (planner/ DenominationPlanner bound to catalog fee/guard economics,
  whose diagnostics are exported as `planner.decision`).
* **Lifecycle clock.** The plant's cutoff gates use host CLOCK_REALTIME (labelled in
  `run.start`), not a journaled exchange calendar clock.
* **Single run.** No restart/recovery of a prior run: a fresh run barrier is required and
  finance recovery fails closed.
