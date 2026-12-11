# Engine demo runbook

How to build the engine demo, run each scenario against the real LAB simulator, and find
the saved artifacts. Every scenario runs the actual `atlas-engine` (receiver, ticker plant,
core, real `LedgerFinancialPort`, gateway client, planner worker) against the actual
`atlas-marketlab` over loopback UDP/TCP sockets. Nothing is mocked. Expected economics
are hand-computed in `scenarios/engine-demo/expectations.py`. They are never read from
engine output. Current results and pending items are listed in
`evidence/engine-demo/README.md`.

## 1. Environment

Use the pinned Linux image. Native x86-64 Linux with the same image is preferred. On an
arm64 Mac it runs under Rosetta. Give the container a unique name. Mount the worktree
at `/workspace` and the verified dependency archives read-only:

```sh
WT=/path/to/your/worktree            # a checkout of the commit under test
docker run -d --name atlas-demo-$USER --platform linux/amd64 --network=none \
  -v "$WT":/workspace \
  -v /Users/natelevkov/AtlasRoute/AtlasRoute/.cache/archives:/workspace/.cache/archives:ro \
  -w /workspace atlasroute-task1a:local sleep infinity
```

`--network=none` keeps the demo inside the container's own loopback. The bundle's fixed
ports (gateways 10001-10004, LAB channels 12003-12014, native feeds 15101-15307, API
14000-14002) therefore cannot collide with other containers. Inside one container, run
one scenario at a time.

## 2. Build

```sh
docker exec atlas-demo-$USER sh -c 'cmake --preset linux-release && \
  ninja -C build/linux-release -j2 atlas-engine atlas-marketlab'
```

Use Release for the live scenarios. Under Rosetta on a loaded host, linux-debug starved
the core thread: a planner job result arrived 41 s after dispatch, `DEADLINE_REACHED`.

Optional component tests: `ninja -C build/linux-release -j2 engine-host-tests`, then
`python3.12 tools/ctest_emulated.py --preset linux-release --timeout 900 -R engine`.

## 3. Fixture bundles

The scenarios use the bundles under `scenarios/engine-demo/bundles/<name>/`. Each one is
a byte copy of the v2 publisher bundle. Only the bound scenario changes, together with
the identities derived from it: the effective-configuration hash, the SCENARIO and
CONFIGURATION references, the bundle root, and the receiver-binding hashes. Every
scenario event is at t >= 1.5 s, after the first native definition loop, so the receiver
builds each book from packet one. The one deliberate exception is the `gap-unrecovered`
definition-loss fault at t = 0, which must precede the first definition loop.
The three tag-three bundles (`fence-missing`, `late-group`, `late-group-within`) also
move the owning artifacts to `atlas-contracts/3.0.0` and bind `atlas-scenario/2` and the
v3 schema copies. They are described in section 4.

```sh
python3.12 scenarios/engine-demo/make_bundles.py            # regenerate (deterministic)
python3.12 scenarios/engine-demo/make_bundles.py --check    # committed bytes reproducible
python3.12 tests/acceptance/test_demo_bundles.py            # independent static checks
```

The static checks report the core loader checks as NOT RUN. To also load every bundle
with the real core, build the probe and pass it, inside the container:

```sh
docker exec atlas-demo-$USER sh -c 'ninja -C build/linux-debug atlas-contract-probe && \
  python3.12 tests/acceptance/test_demo_bundles.py --probe build/linux-debug/atlas-contract-probe'
```

Times in this table, in the bundle descriptions and in the scenario sections below are
absolute scenario time (t = 0 is the simulator's start). The `make_bundles.py` helpers
and constants such as `HOLD_NS` and `WITHIN_CANCEL_NS` are relative to `OFFSET_NS`
(1.5 s), so absolute = 1.5 s + value.

| Bundle | Scenario content (absolute scenario time; all from t = 1.5 s) |
|---|---|
| `first-trade` | LAB:CL:M03 SELL 5 @ 70.00 |
| `refusal` | M03 SELL 5 @ 70.00; M02 SELL 5 @ 70.00, M02 HALTED at 2.0 s |
| `two-segment` | M03 SELL 5 @ 70.00 + the ES/MES/NES books below |
| `denomination` | ES SELL 7000.25 x2 / 7000.50 x3, MES SELL 7000.25 x5, NES SELL 7000.50 x20 |
| `schedule-cl` | M03 SELL 12 @ 70.00 |
| `schedule-nes` | NES SELL 60 @ 7000.50 |
| `deep-depth2` | migrated deep demo (`scenarios/ticker-plant/deep-demo`), native_depth 2, +1.5 s |
| `deep-depth1` | the same events at native_depth 1 (paired control), +1.5 s |
| `gap-unrecovered` | FEED fault at t = 0: CL definition channel 201 lost on both paths for the whole run; 300 x M03 SELL 1 @ 70.00, 2 ms apart from 1.5 s |
| `gap-post-running` | M03 SELL 12 @ 70.00 at 1.5 s; FEED fault at 3.0 s: CL incremental channel 101 lost on both paths to the end of the run; M01 SELL 1 @ 80.00 at 3.2 s (lost: the channel's last packet) |
| `fence-missing` | tag three, `atlas-scenario/2`: FENCE_DROP endpoint 1 count 1 at 1.5 s, then M03 SELL 5 @ 70.00 |
| `late-group` | tag three, `atlas-scenario/2`: M03 SELL 5 @ 70.00 at 1.5 s; LATE_GROUP endpoint 1 at 11.5 s |
| `late-group-within` | tag three, `atlas-scenario/2`: FORWARDING_HOLD endpoint 1 delay 1.5 s at 1.5 s; M03 SELL 2 and SELL 3 @ 70.00 at 1.5 s; CANCEL of the 3-lot offer at 2.9 s; FORWARDING_HOLD delay 0 at 4.5 s; LATE_GROUP endpoint 1 at 11.5 s |

## 4. Run one scenario

```sh
docker exec atlas-demo-$USER python3.12 scenarios/engine-demo/run_demo.py \
  --build build/linux-release --run-dir build/demo-runs/first-trade --scenario first-trade
```

The script does the following:

1. Binds a private copy of the scenario's bundle to the measured engine binary, with
   receiver startup policy `FROM_PACKET_ONE`.
2. Starts `atlas-engine`, then `atlas-marketlab --bundle bundles/<name>/bundle.json`.
3. Sends `connect` and `wait-ready`, then the scenario steps. An `await` step polls the
   engine's own `status`. One example is waiting for the M03 offer to appear in the
   receiver book. `wait-terminal INSTR S` waits up to `S` seconds (default 30) for the
   parent of instruction `INSTR` to become terminal and replies `ok` false on timeout
   (`engine/README.md`, `engine/src/main.cpp`).
4. Sends `status` and `stop`, then writes `checks.json`.

Each line prints `PASS`/`FAIL`. The exit status is 0 only when every check passed.
To re-evaluate a finished run directory from its saved artifacts, without starting any
process, add `--recheck`:
`run_demo.py --recheck --run-dir build/demo-runs/first-trade --scenario first-trade`.

| Scenario | Bundle | Steps after RUNNING | Expected (expectations.py) |
|---|---|---|---|
| `first-trade` | first-trade | BUY 1 M03 immediate | 1 child, endpoint 1, limit 70.00, filled 1; position +1 M03; fees 1.00 USD; cash 999,999.00; margin 5,000; reference gross 70,000; no live reservation |
| `first-trade-t0` | publisher | BUY 1 M03 immediate | the same as first-trade, against the committed publisher bundle whose offer rests at t=0. Needs receiver startup buffering (`311ac10`) |
| `refusal` | refusal | pre-ready BUY; BUY M03 guard 69.99 (ask 70.00 visible); BUY M02 after HALTED | pre-ready refused `RUN_NOT_RUNNING`; no child order, execution, position, fee or margin; cash unchanged; parents terminal after cancel |
| `equity-route` | publisher | BUY 1 ES (no liquidity) | both sessions READY_NEW and core-ready; no order; terminal after cancel |
| `two-segment` | two-segment | BUY 1 M03; BUY 1 ES | M03 1 @ 70.00 on endpoint 1; ES 1 @ 7000.25 on endpoint 2; fees 2.00; margin 15,000; gross 420,000 |
| `denomination` | denomination | BUY 127 LAB:SP500:NANO (planner `denomination`) | 1 ES + 2 MES + 7 NES (26.75 USD friction incl. fees vs 37.00 for 1+1+17); fees 10.00; margin 12,700; gross 444,500 |
| `twap-cl` / `vwap-cl` | schedule-cl | BUY 10 M03 twap/vwap 8 s | 4-bin releases [2,3,2,3] / [1,2,4,3]; 10 filled; fees 10.00 |
| `twap-nes` / `vwap-nes` | schedule-nes | BUY 27 NES twap/vwap 8 s | releases [6,7,7,7] / [2,6,10,9]; 27 filled @ 7000.50; fees 27.00 |
| `deep-depth2` | deep-depth2 | BUY 2 M01 immediate | one bundle 2 @ 70.00 via recipe 7 over 47 (RATIO 70.10 + CAL 0.20 + M03 69.70); direct 70.40 untouched; fees 2.00 |
| `deep-depth1` | deep-depth1 | BUY 2 M01 immediate | control: only direct 1 @ 70.40 fills; position +1 M01; fees 1.00 |
| `fence-uncovered` | fence-uncovered | await M03 offer and M01 marker; BUY 1 M03 immediate; sleep 9; `stop 3` | fill economics of first-trade; PublicationFence received; one `wave.blocked` FENCE_NOT_COVERED; no `wave.reconciled`/`parent.terminal`; source holds kept; core stop FAILED (`SHUTDOWN_DRAIN_TIMEOUT`), never SEALED |
| `gap-unrecovered` | gap-unrecovered | `wait-ready 20` must FAIL; await the owner-101 gap in the engine's gate; BUY 1 M03 immediate; sleep 5 | receiver gap `[{instrument: null, packet: 1, reason: DEFINITION_STARTUP_BOUND}]` exported on `market.commit` (withdrawal on packet 257) and `readiness.gates`, never cleared; owner 102 gap-free; all 38 owner-101 book rows carry `unrecovered_gap`, no level; 3 recovery attempts FAILED `RECOVERY_CONTRACT_UNAVAILABLE`, then `RECOVERY_EXHAUSTED`; never RUNNING; BUY refused `RUN_NOT_RUNNING`; no parent, job, candidate, order, fill, fee or margin; core SEALED |
| `gap-post-running` | gap-post-running | await M03 12 @ 70.00; BUY 10 M03 twap 20 (4 bins of 5 s); sleep 18 | first release 2 fills @ 70.00 and reconciles while live; owner 101 withdrawals exactly `AUXILIARY_TAIL_EVIDENCE` (snapshot channel 301), `UNREPAIRED_GAP`, `RECOVERY_EXHAUSTED`, `ENGINE_STOP`, never available again; last committed cut = simulator's last packet - 1; 3 recovery requests (`UNREPAIRED_GAP`, `RETRY`, `RETRY`) anchored at that cut, all FAILED `RECOVERY_CONTRACT_UNAVAILABLE`; final gate INVALID (3) / FAILED (6); owner 102 available; M03 candidates published while live, none after the withdrawal, first market decision after it invalidates M03; no job, child authorization or gateway send/unsent/progress after the withdrawal (one transport outcome in the run) while grants keep being re-created and returned unused; simulator journal: exactly one NewOrder, before the loss fault; position +2 M03, fees 2.00, cash 999,998.00, margin 10,000, gross 140,000; parent ACTIVE, 2 of 10, 8 never executed; core SEALED |
| `fence-missing` | fence-missing | await M03 offer; BUY 1 M03 immediate; sleep 9; wait-terminal fm-1 1 (must not see a terminal parent); `stop 3` | fill economics of first-trade; no PublicationFence; one `wave.blocked` FENCE_MISSING; owner 101 still committing; holds kept; no account fence; core stop FAILED (`SHUTDOWN_DRAIN_TIMEOUT`); truth log FENCE_DROP |
| `late-group` | late-group | await M03 offer; BUY 1 M03 immediate; wait-terminal; sleep 14; BUY 1 M03 | parent FILLED before the late group; one `execution.quarantined` EXECUTION_HISTORY_GAP + `account.fenced` FINANCE_ACCOUNT_FENCE in one decision COMMITTED EXECUTION_QUARANTINED, finance revision unchanged; economics of first-trade, one fill; no LATE_GROUP_* code; final readiness false, failed gates exactly `account:fenced`; follow-up BUY refused 503 `ACCOUNT_FENCED`, no second parent or order; core SEALED; truth log LATE_GROUP |
| `late-group-within` | late-group-within | await M03 SELL 5; BUY 5 M03 immediate; sleep 5; cancel; wait-terminal; sleep 9; BUY 1 M03 | TIMING PRECONDITION (child authorized before the cancel's commit, margins printed); child original 5 fills 2, IOC_REMAINDER_CANCELLED; one benign `wave.late_fence` DUPLICATE per status request sent before the child ended (at least one, count from the export); parent CANCELLED_WITH_RESIDUAL before the late group; late group posted: `wave.late_execution` AFTER_RECONCILED, `account.fenced` TERMINAL_HISTORY_EXCEEDED, decision FAULT LATE_GROUP_AFTER_TERMINAL, finance revision advances, second `child.fill` 2; no `execution.quarantined` or outcome correction; confirmed 4, position +4 M03, fees 4.00, cash 999,996.00, margin 20,000, gross 280,000; readiness fails `session:0:frozen` and `account:fenced`; follow-up BUY refused 503 `ACCOUNT_FENCED`; core SEALED; truth log FORWARDING_HOLD x2, LATE_GROUP |

### Fail-closed wave reconciliation (`fence-uncovered`)

The bundle adds two shared `FEED` faults (`contracts/scenario-v1.schema.json`): from
t = 2.501 s every packet of the CL native incremental channel 101 and its snapshot
channel 301 is dropped on both paths. That is 1 ms after a marker offer (M01 SELL 1 @
80.00) is published. The engine submits only after its own receiver shows the marker,
so the public depletion that the venue's PublicationFence names never reaches the
receiver. Expected behavior:

1. The child fills privately and the fence frame (type 14) arrives.
2. After one wave lifetime (5 s), the core emits `wave.blocked` FENCE_NOT_COVERED.
3. The source holds stay published (`ticker.holds` never returns to 0) and the parent
   never becomes terminal.
4. Because of that, `stop` cannot drain, and the core times out to FAILED instead of
   claiming a sealed run.

Two side effects are expected. About 2.4 s after the snapshot loop goes silent, the
receiver invalidates owner 101 (`market.commit` channel 301, `AUX_FRESHNESS`). The
simulator still seals its run, because modeled drops are not publication failures.

The missing-fence and late-execution paths need the simulator faults `FENCE_DROP` and
`LATE_GROUP`, which only the proposed `atlas-scenario/2` format admits. See the two
tag-three scenarios below.

### Missing publication fence (`fence-missing`, tag three)

The `fence-missing` bundle binds the proposed tag-three contract (`atlas-contracts/3.0.0`,
`atlas-scenario/2`, `contracts/scenario-v2.schema.json`; Proposed, not approved, see
`docs/contracts/ownership.md`), with native recovery kept at V1. Its scenario applies
`FENCE_DROP` endpoint 1 count 1 at t = 1.5 s, before any engine order, then rests M03
SELL 5 @ 70.00. The engine's BUY 1 child trades and is reported, and its economic group
is posted: position +1 M03, fees 1.00, cash 999,999.00, margin 5,000, gross 70,000, the
same as first-trade. No type-14 PublicationFence ever arrives, while the receiver keeps
committing owner 101, so market data stays healthy. After one wave lifetime (5 s) the
core emits one `wave.blocked` FENCE_MISSING: `expire_wave` sees an executed child whose
history no fence covers. The core then keeps the source holds, adds no order and raises
no account fence. The parent stays ACTIVE with 1 confirmed and never ends, so `stop 3`
times out to FAILED (`SHUTDOWN_DRAIN_TIMEOUT`). The simulator's truth log
(`marketlab.truth.jsonl`, written with `--truth` and read only after the run) must show
the FENCE_DROP dispatched at script index 0. The simulator writes that row when it
dispatches the event, before applying the fault, so it proves dispatch only; the engine
checks above prove the effect. The acceptance pass keeps the truth log as evidence.

### Late execution group (`late-group`, tag three)

The `late-group` bundle uses the same tag-three binding. M03 SELL 5 @ 70.00 rests from
t = 1.5 s, and `LATE_GROUP` endpoint 1 fires at t = 11.5 s, about 10 s after the engine's
BUY 1 child filled, was fenced and covered, and its parent ended FILLED. The simulator
repeats that execution under a new ID with cumulative 2 for an original order of 1 (one
ExecutionFragment, no fence). The core posts every group through finance first. The real
ledger refuses a posted history above the original order (`observe_posted`:
EXECUTION_HISTORY_GAP) and rolls the fact back. The core therefore emits one
`execution.quarantined` for the child, whose detail is the ledger's reason
EXECUTION_HISTORY_GAP, and one `account.fenced` FINANCE_ACCOUNT_FENCE in the same
decision. That decision commits with its own code EXECUTION_QUARANTINED (never OK), and
its finance revision does not move.

Position, fees, cash, margin, gross, confirmed quantity and the single fill all stay
exactly as first-trade. The parent stays TERMINAL FILLED and the run still SEALs.
The OMS codes LATE_GROUP_AFTER_TERMINAL and LATE_GROUP_AFTER_NATIVE_TERMINAL, and
`wave.late_execution`, do not appear here. The real ledger quarantines only a late group
whose cumulative exceeds the child's original quantity, as this one does, before the OMS
terminal-history rule runs. A late group within the original quantity is posted by the
real ledger and reaches that rule; `late-group-within` below shows it. The account fence
latches, so readiness fails gate `account:fenced` to the end (the final `trading_ready`
is false with exactly that gate) and a follow-up BUY 1 M03 is refused with 503
`ACCOUNT_FENCED` and creates no
parent, order or exposure. The truth log must show the LATE_GROUP dispatched at script
index 1.

### Late execution group within the original order (`late-group-within`, tag three)

The engine sizes an immediate child to the visible capacity, so a child fills partly only
if the book shrinks while the child is in flight. Two LAB offers, M03 SELL 2 and SELL 3
@ 70.00, rest from t = 1.5 s; the engine sees SELL 5 and sends a BUY 5 IOC child. From
t = 1.5 s, `FORWARDING_HOLD` applies every endpoint-1 client frame 1.5 s after the
simulator observed it (below the gateway's 3 s client-silence limit). The 3-lot offer is
cancelled at t = 2.9 s, 1.4 s after the offers, so any child sent after the offers is
applied after the cancel (recorded runs sent the child about 0.13-0.16 s after the
offers and traded at 1.63-1.67 s). The child fills 2 and the venue cancels its IOC
remainder 3 (child terminal IOC_REMAINDER_CANCELLED). The hold ends at t = 4.5 s.

The engine must authorize its child before its receiver commits the cancel; otherwise it
would size the child to the 2 lots left. That is a timing precondition, not a source
fact (1.26 s of margin measured in a development run). run_demo's `TIMING PRECONDITION`
check verifies it and prints the authorize-to-cancel-commit margin, the venue trade time
after the cancel, the child's send-to-terminal latency and the number of status requests.

Two side effects follow from the hold. The core's status timer fires `status_after_ns`
(1 s) after the NewOrder's `frame_submitted` transport outcome, before the held child's
first report can arrive, so the core sends at least one status request, and one more
every 1 s (`status_interval_ns`, at most 3) while the child is not terminal; none is sent
once it is terminal. The check counts the status controls actually written for the
child (`gateway.event` `control` 2, `outcome` 4), wherever they fall in the export. Each is held
too, and its reply repeats the already covered fence after the wave reconciled, which
the core classifies as a benign `wave.late_fence` DUPLICATE. Recorded runs saw the
reports about 1.5 s after the send, so one request; a host where they take more than
about 2 s sends a second. That bound is a timing assumption, so the check reads the
number of status requests from the export and requires as many DUPLICATEs. And an
immediate parent's deadline is at least 60 s (`engine/src/commands.cpp`), so the scenario
cancels the parent after the child ended: CANCELLED_WITH_RESIDUAL with 2 confirmed.

`LATE_GROUP` at t = 11.5 s repeats the 2-lot group as cumulative 4, within the original 5.
The real ledger posts it (4 = 2 + 2; posted 4 <= original 5), so position, fees and cash
are credited and the finance revision advances. The core then sees execution beyond a
TERMINAL child's known history in that same decision: `wave.late_execution`
AFTER_RECONCILED, a parent deficit, `account.fenced` TERMINAL_HISTORY_EXCEEDED, the
session frozen with decision code LATE_GROUP_AFTER_TERMINAL (exported decision FAULT),
then the second `child.fill` 2. There is no `execution.quarantined` and no
FINANCE_ACCOUNT_FENCE. The parent stays CANCELLED_WITH_RESIDUAL with 4 confirmed: only a
FILLED outcome is ever corrected. Final economics: position +4 M03, fees 4.00, cash
999,996.00, margin 20,000, gross 280,000. The frozen session and the latched account
fence fail readiness gates `session:0:frozen` and `account:fenced` to the end, so the
final `trading_ready` is false. A follow-up BUY 1
M03 is refused 503 `ACCOUNT_FENCED`. No child is live, so the stop drains and the core
SEALs. The truth log must show FORWARDING_HOLD (script indexes 0 and 4) and LATE_GROUP
(index 5) dispatched.

### Unrecovered receiver gap (`gap-unrecovered`)

This scenario makes the receiver record a gap that no recovery covers, and checks that
the engine stays closed. It uses only one shared `FEED` fault: from t = 0, before the
simulator posts its first definition loop, every packet of the CL native definition
channel 201 is dropped on both paths, for the whole run. From t = 1.5 s, 300 one-lot M03
offers (2 ms apart) each change the displayed top level, so more than 256 CL incremental
packets are published.

Expected behavior, derived in `expectations.GAP` from the bundle and the receiver
contract:

1. With `FROM_PACKET_ONE`, the receiver holds incremental packets 1..256 while the CL
   definitions are unresolved. That is the binding's startup successor bound
   (`limits.json` `successor_packets` = 256).
2. Packet 257 cannot be held. The receiver withdraws owner 101 and records one
   channel-wide gap: `{instrument: null, packet: 1, reason: DEFINITION_STARTUP_BOUND}`.
3. Nothing can cover it. The definitions never verify. An owner that has never committed
   cannot anchor a snapshot loop (`UNANCHORED`). The publisher's recovery mode is
   `LAB_ALRC_NATIVE_CUT_V1`, whose aggregate the receiver refuses. All three recovery
   attempts fail with `RECOVERY_CONTRACT_UNAVAILABLE`, and the episode ends in
   `RECOVERY_EXHAUSTED`. Exhaustion is terminal: there is no automatic retry.
4. The engine requires every receiver owner to be available, so it never reaches
   RUNNING. The submission is refused with `RUN_NOT_RUNNING`. No parent, planning job,
   candidate, order, fill, fee or margin exists. Owner 102 (segment 2) stays gap-free.

Where to see the gap:

- `engine/events.jsonl`: the `market.commit` line of owner 101 with
  `withdrawal_reason` `DEFINITION_STARTUP_BOUND`, `packet_sequence` 257 and the gap list
  in `unrecovered_gaps`; the later `RECOVERY_EXHAUSTED` and `ENGINE_STOP` lines keep the
  same list; `readiness.gates` lines export it under `markets`.
- `status.json` and `engine/projection.json` `books`: one row per owner-101 instrument
  (38), each with `unrecovered_gap` and no level.
- `engine/receiver.atjr`: the three `RECOVERY_REQUEST` records and the three FAILED
  `RECOVERY_RESULT` records. `run_demo.py` reads them with a byte scan of the JSON
  payloads, not a verified ATJR read, and requires exact counts.

A recovered control (the same gap, then a covering recovery) cannot be produced with the
current components. A trial that restored the definition loop at t = 2.5 s still ended
in `RECOVERY_EXHAUSTED`, also with recovery backoff raised to 4 s / 8 s. Late definitions
alone are handled correctly: the same loss without crossing the bound reaches RUNNING
and trades. Covering this gap needs a V2 ALRC recovery contract
(`LAB_ALRC_NATIVE_CUT_V2` with its aggregate schema) from the simulator and receiver
owners. The native-cut recovery mode `LAB_ALRC_NATIVE_CUT_V1` is refused
(`RECOVERY_CONTRACT_UNAVAILABLE`). An anchored snapshot loop (advertised position equal to
the committed cut) can restore a committed owner, but it cannot supply a packet that was
genuinely lost, so only the V2 ALRC contract can repair such a gap. No existing fault can
create a post-RUNNING `UnrecoveredGap` entry: verified definitions are never removed,
and a sequence hole is handled as a recovery episode instead.

A post-RUNNING FEED INCREMENTAL loss (a loss window that opens after RUNNING) also fails
closed: the receiver records `UNREPAIRED_GAP`, recovery ends in `RECOVERY_EXHAUSTED` and
the affected owner goes FAILED. `unrecovered_gaps` stays `[]` for that case (no
`UnrecoveredGap` entry is created), so read the owner's market row instead: each row
carries `synchronization_state`, `withdrawal` (the latest withdrawal), `cause` (the first
withdrawal since the owner was last available) and `worst_synchronization_state`. The
engine-wide `trading_ready` is live: it drops to false with `failed_gates` naming the
owner (e.g. `["owner:101"]`), `reached_running` stays true, and the change is exported as
a `readiness.gates` line after RUNNING. Every scenario's `run_demo.py` checks assert these
readiness invariants (`readiness:` checks), and `gap-post-running` below exercises this
path end to end. The `receiver:` checks hold every scenario to a clean ingest: no
unreadable payload, refused release or ingress loss, and in both the last status and the
stop seal (`run.json` `receiver_seal`) every `io_fault_counts` entry is zero, except
CONNECT_FAILED on the recovering owner's channel in the two gap scenarios (a refused
recovery attempt ending on its transport deadline). Book rows must carry their owner's
`withdrawal` and `cause`, and no receiver `RECOVERY_RESULT` may be OK. Releases deferred
under pool contention are allowed but must be exported consistently: status
`releases_pending` ≤ `releases_deferred` ≤ the stop seal's `releases_deferred`.

```sh
docker exec atlas-demo-$USER python3.12 scenarios/engine-demo/run_demo.py \
  --build build/linux-release --run-dir build/demo-runs/gap-unrecovered --scenario gap-unrecovered
```

### Market-data loss after RUNNING (`gap-post-running`)

This scenario loses CL market data after the engine is RUNNING and has traded, and checks
that the engine stops dispatching on that market. It uses one shared `FEED` fault: from
t = 3.0 s to the end of the run, every packet of the CL native incremental channel 101 is
dropped on both paths, so A/B arbitration cannot repair anything. The snapshot loop (301)
and the definition loop (201) are still delivered. Exactly one packet is lost, an M01 offer
published at t = 3.2 s. It is the channel's last packet, and nothing else is published on
101 afterwards.

Steps: wait until the engine's receiver shows M03 SELL 12 @ 70.00 (t = 1.5 s). Then submit
BUY 10 M03 as a 20 s TWAP. With the engine's four bins the releases are [2, 3, 2, 3], one
every 5 s. Finally `sleep 18` so the stop comes after the last bin.

Expected behavior, derived in `expectations.GAP_POST_RUNNING` from the bundle, the TWAP
arithmetic and the receiver contract:

1. The first release (2 lots) fills at 70.00, and its wave reconciles while owner 101 is
   live.
2. The next CL snapshot loop advertises the lost packet as the last processed incremental
   packet, which the receiver cannot reach. The receiver withdraws owner 101
   (`AUXILIARY_TAIL_EVIDENCE`, on channel 301) and arms the 2 ms A/B repair deadline. That
   happens once, because later loops never advertise a higher position.
3. When the deadline expires, the owner is invalidated with `UNREPAIRED_GAP`. Three
   recovery requests follow (`UNREPAIRED_GAP`, then two `RETRY`), each anchored after the
   last committed cut. Each is refused with `RECOVERY_CONTRACT_UNAVAILABLE` (ALRC V1), and
   the episode ends `RECOVERY_EXHAUSTED` with synchronization FAILED (6). Exhaustion is
   terminal for the run: new hole evidence is recorded with the owner held at FAILED, and
   only an explicit restart of the synchronization episode (receiver spec §8.5; not
   implemented) could restore it. The safety check (every attempt FAILED, the owner never
   available again) and the reason check (every attempt `RECOVERY_CONTRACT_UNAVAILABLE`) are
   separate checks; both are required.
4. The core withdraws the market. M03 BUY candidates at 70.00 appear in its market
   decisions while the owner is live, and none from the withdrawal on. Its first market
   decision after the withdrawal lists M03 (with every other owner-101 instrument) as
   `invalidated`. The schedule keeps running: after the first grant is consumed, the next
   grant is created when the second bin opens. From then on a grant is re-created after
   every expiry until the stop, and each is returned `EXPIRED`, the last `SHUTDOWN`. The
   export has no grant amount or bin index, so individual bins are not proven. There is
   no planning job and no child authorization after the withdrawal. There is also no
   gateway transport outcome, unsent or progress event: the whole run has exactly one
   transport outcome, the first child's, on endpoint 1. The simulator's own
   `marketlab.journal` holds exactly one NewOrder frame (endpoint 1), applied before the
   loss fault in simulator order and in simulator time.
5. The wallet holds only the pre-loss fill: +2 M03, fees 2.00 USD, cash 999,998.00, held
   margin 10,000, reference gross 140,000. The parent stays ACTIVE, with 2 of 10 confirmed
   and 8 lots never executed. The stop drains normally and the core is SEALED.

Measured in this container (Release, Rosetta), relative to RUNNING on the engine clock,
over six runs: submit 0.9-1.6 s, first fill 1.1-2.0 s, withdrawal 3.6-4.1 s, recovery
exhausted 4.2-5.1 s, second bin 5.9-6.5 s.

Where to see it:

- `engine/events.jsonl`: owner-101 `market.commit` lines with `withdrawal_reason`, and a
  post-RUNNING `readiness.gates` line with `trading_ready: false`, `reached_running: true`
  and `failed_gates: ["owner:101"]`. The final `status` market row for owner 101 shows
  `synchronization_state` FAILED, `withdrawal` RECOVERY_EXHAUSTED, `cause`
  AUXILIARY_TAIL_EVIDENCE and `worst_synchronization_state` FAILED (all checked).
- `engine/receiver.atjr`: the `RECOVERY_REQUEST` and `RECOVERY_RESULT` records, found with
  the same byte scan as `gap-unrecovered`.
- `marketlab.journal`: kind-2 lines with LAB frame type 3 are NewOrder; the kind-6 line
  whose source is the fault's scenario index is the loss.

The core lifecycle stays RUNNING after the owner fails (segment 2 keeps trading); the live
`trading_ready` drops to false and `reached_running` stays true. An earlier ~1-in-4
`CHUNK_CONFLICT` on the first recovery attempt was a dropped recovery frame (a pool read
race in the receiver I/O, fixed in T10h); the reason check stays exact, and
`status.receiver` (`unreadable`, `io_faults`) now shows any residual unreadable payload.

A lifted loss window followed by a delivered packet was tried and rejected. The first
snapshot loop after that packet re-arms the repair deadline once more. Depending on
timing, this happens before or after `RECOVERY_EXHAUSTED`. (Before T9f the receiver then
moved the owner's synchronization back from FAILED to GAP_DETECTED; FAILED is now sticky,
so only the latest withdrawal reason would change.)

```sh
docker exec atlas-demo-$USER python3.12 scenarios/engine-demo/run_demo.py \
  --build build/linux-release --run-dir build/demo-runs/gap-post-running --scenario gap-post-running
```

### Core journal verification

Every scenario also runs `scenarios/engine-demo/journal_check.py` on
`engine/core.atjr`. It is an independent ATJR v6 reader. It checks:

- the header identity;
- the CRC32C of every record, and the fragment groups;
- input/decision pairing;
- the record count against `engine/run.json`;
- that every exported `core.decision` matches the journal: input, producer, owner
  sequence, commit, classification, code, finance revision, state digest and effect
  count.

Its facts (journal SHA-256, final state digest) go into `checks.json` and the
acceptance `summary.json`. The reader is not a replay. After it, `run_demo.py` replays
the same journal through the real core reducers with the binary that recorded the run
(its receiver companion names that binary, so another build is refused):
`atlas-engine --replay --config RUN/engine.json --journal RUN/engine/core.atjr`. The check
passes only on exit 0 with `verified` and `digest_match` true; the full JSON report is kept
as `journal.replay`. Exit 1 means the replay ran and failed (unsupported version, binding
or decision mismatch, incomplete journal, digest mismatch); exit 2 means it was refused
before replay (config, assembly, unreadable journal). `--recheck` has no binary: it re-judges
the original run's saved replay report (labelled not rerun), or records NOT_RUN. To verify one run by hand:

```sh
docker exec atlas-demo-$USER build/linux-release/engine/atlas-engine --replay --config build/demo-runs/first-trade/engine.json --journal build/demo-runs/first-trade/engine/core.atjr
docker exec atlas-demo-$USER python3.12 scenarios/engine-demo/journal_check.py build/demo-runs/first-trade
docker exec atlas-demo-$USER python3.12 tests/acceptance/test_journal_check.py build/demo-runs/first-trade
```

The second command proves that the verifier rejects defects in a copy of that real
journal: a flipped byte, truncation, a missing decision, a wrong version, an altered
exported digest, and a wrong record count.

## 5. Run the acceptance pass and save evidence

```sh
REV=$(git -C "$WT" rev-parse HEAD)            # on the host (the image has no git)
docker exec atlas-demo-$USER python3.12 scenarios/engine-demo/run_acceptance.py \
  --build build/linux-release --runs build/demo-runs \
  --evidence evidence/engine-demo/<label> --revision "$REV" [--scenario NAME ...]
```

With no `--scenario`, the pass runs all 18 scenarios in the table above. The
twap/vwap rows count as two scenarios each.

After each scenario, the pass also runs the journal verifier's mutation self-test
(`tests/acceptance/test_journal_check.py`) over that scenario's run directory. Its output
is saved as `journal_mutation_test.log` in the scenario's evidence directory. Its result
is recorded per scenario (`journal_mutation_test`) and for the whole pass
(`journal_mutation_self_test` in `summary.json`). A failing self-test makes the pass
exit 1, even if every scenario passed.

The pass runs the scenarios one after another and writes
`evidence/engine-demo/<label>/summary.json`. It records the revision, the binary
hashes, the command line, the check counts and the failed checks for each scenario.
Each scenario's text artifacts are copied to `evidence/engine-demo/<label>/<scenario>/`.

## 6. Artifacts

These are in the run directory (`build/demo-runs/<scenario>/`). Evidence copies flatten
`engine/x` to `engine__x`.

| File | Content |
|---|---|
| `checks.json` | every check with PASS/FAIL, stop summary, diagnostics (receiver books, plant copies/gates, quarantine, candidates) |
| `scenario.json` | scenario, bundle path and bundle root, planner |
| `engine.json` | the engine configuration used |
| `publisher/` | the bound bundle copy (measured binary/build identity, `FROM_PACKET_ONE`) |
| `engine/events.jsonl` | engine export `atlas-engine-export/1` (decisions, gateway report frames, fills, market commits; see `engine/README.md`) |
| `engine/projection.json` | final parents, orders, fills, wallets (positions, fees, cash, margin), reservations, candidates |
| `engine/run.json` | stop summary (drain, gateway shutdown, receiver/core seal, journals) |
| `engine/core.atjr`, `engine/receiver.atjr` | binary core and receiver journals (run directory only) |
| `status.json` | final engine status (gates, books, ticker inputs, receiver counters) |
| `marketlab.result.json`, `marketlab.journal` | the simulator's run result (`lifecycle` SEALED) and binary journal |
| `engine.stdout.jsonl`, `*.stderr.log`, `marketlab.stdout.log` | process output |

## 7. Cleanup

Remove only your own container: `docker rm -f atlas-demo-$USER`. Restore any tracked
evidence that a full `ctest` run rewrote (`git checkout -- evidence/catalog-contract-v2/`)
before you commit.
