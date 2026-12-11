#!/usr/bin/env python3
"""AtlasRoute engine demo: one real run of atlas-engine against atlas-marketlab.

Purpose
    Drive the actual engine (receiver, ticker plant, core, ledger adapter, gateway client,
    planner worker) against the actual LAB simulator on loopback sockets, save every
    artifact in one run directory, and reconcile the run's own evidence against the
    independently hand-computed expectations in `expectations.py`.

    1. Select the scenario's fixture bundle (`bundles/<name>`, written by
       `make_bundles.py`; its scenario rests liquidity only after the first native
       definition loop) and bind a private copy of its receiver companion to the engine
       binary under test (measured `--identity`, the same rebinding
       tools/test_receiver_live.py performs) with startup policy FROM_PACKET_ONE, which
       anchors the receiver at packet 1 of each stream. The engine therefore binds its
       market sockets BEFORE the publisher starts; nothing about the simulator changes.
    2. Write the engine configuration from engine.template.json.
    3. Start atlas-engine (commands on stdin), then atlas-marketlab with the same bundle,
       then send: connect, wait-ready, the scenario's steps, status, stop. A scenario step
       is either one CLI command or an `await` on the engine's own `status` (for example
       "the receiver book shows the M03 offer"), which reads only what the engine itself
       received; it never inspects the simulator.
    4. Check the generic run invariants (RUNNING through the readiness gates, gap-free
       export with clock scope, no live reservation, core sealed) and the scenario's
       reconciliation: per-parent outcome and confirmed quantity; child orders (instrument,
       side, endpoint, limit, filled lots) with no order on any other instrument; wallet
       positions (no other exposure), fees, cash, held margin and reference gross in exact
       money coefficients; schedule releases where applicable; gateway report frames for
       every child; and the simulator's own run result.

    The simulator's hidden state is never read for a decision: only its stdout readiness
    banner; its run result and journal are saved beside the engine's artifacts and the
    result is compared after the run.

Usage
    run_demo.py --build build/linux-debug --run-dir runs/demo-1 --scenario NAME
                [--planner direct|denomination] [--bundle DIR]
    run_demo.py --recheck --run-dir DIR --scenario NAME   (re-evaluate saved artifacts)

Scenarios (see SCENARIOS below; expected economics in expectations.py)
    first-trade  : immediate BUY 1 LAB:CL:M03 against SELL 5 @ 70.00 (endpoint 1).
    first-trade-t0: the same against the publisher bundle (offer rests at t=0).
    refusal      : a pre-readiness BUY (RUN_NOT_RUNNING); a BUY whose price guard (69.99)
                   is below the visible 70.00 ask; a BUY on halted LAB:CL:M02. No order,
                   fill, position, fee or live reservation may result.
    equity-route : (publisher bundle, no liquidity) an ES parent admitted on the endpoint-2
                   route; with no candidate it creates no order and is cancelled.
    two-segment  : BUY 1 M03 (endpoint 1) and BUY 1 ES (endpoint 2) both fill.
    denomination : BUY 127 LAB:SP500:NANO -> 1 ES + 2 MES + 7 NES (planner denomination).
    twap-cl / vwap-cl   : BUY 10 M03 over 4 bins -> releases [2,3,2,3] / [1,2,4,3].
    twap-nes / vwap-nes : BUY 27 NES over 4 bins -> releases [6,7,7,7] / [2,6,10,9].
    deep-depth2  : BUY 2 LAB:CL:M01 -> one bundle at 70.00 via depth-2 recipe 7 o 47.
    deep-depth1  : paired control at matcher depth 1 -> only the direct 70.40 x1 fills.
    fence-uncovered: BUY 1 M03 fills privately while the CL native channels are silent
                   (bundle FEED faults) -> wave.blocked FENCE_NOT_COVERED, holds kept, parent
                   never terminal, core stop times out to FAILED (never a false seal).
    gap-unrecovered: CL definitions lost for the whole run while > 256 CL incremental
                   packets arrive -> the receiver records a channel-wide
                   DEFINITION_STARTUP_BOUND gap (exported on market.commit, readiness.gates
                   and the CL book rows) that no recovery covers (3 attempts refused
                   RECOVERY_CONTRACT_UNAVAILABLE, then RECOVERY_EXHAUSTED); the engine never
                   reaches RUNNING, refuses the submission, and creates no order or exposure.
    gap-post-running: a CL incremental loss (both paths, to the end) starts after the
                   first slice of a BUY 10 M03 TWAP filled and swallows one packet -> the
                   receiver withdraws owner 101 (AUXILIARY_TAIL_EVIDENCE, UNREPAIRED_GAP), 3
                   recovery attempts refused RECOVERY_CONTRACT_UNAVAILABLE, RECOVERY_EXHAUSTED;
                   no later slice creates a job, child or send (cross-checked in the
                   simulator's own journal: one NewOrder, before the loss); the wallet holds
                   the 2 pre-loss lots only.
    fence-missing: (tag-three bundle, atlas-scenario/2 FENCE_DROP before any order) BUY 1
                   M03 fills and is credited but never fenced -> wave.blocked FENCE_MISSING,
                   holds kept, no account fence, parent never terminal, core stop FAILED;
                   the simulator truth log shows FENCE_DROP dispatched.
    late-group   : (tag-three bundle, atlas-scenario/2 LATE_GROUP at t=11.5 s) BUY 1 M03
                   ends FILLED; the repeated execution is refused by the ledger ->
                   execution.quarantined + account.fenced FINANCE_ACCOUNT_FENCE with no
                   economic change; readiness fails account:fenced (trading_ready false);
                   a follow-up BUY is refused 503 ACCOUNT_FENCED; the truth log shows
                   LATE_GROUP dispatched.
    late-group-within: (tag-three bundle; FORWARDING_HOLD + CANCEL shrink the book while
                   the child is held, LATE_GROUP at t=11.5 s) BUY 5 M03 IOC child fills 2,
                   the parent is cancelled (CANCELLED_WITH_RESIDUAL); the repeated 2-lot
                   execution (cumulative 4 <= 5) is posted and credited, then
                   wave.late_execution AFTER_RECONCILED + account.fenced
                   TERMINAL_HISTORY_EXCEEDED + decision FAULT LATE_GROUP_AFTER_TERMINAL,
                   session frozen and account fenced (readiness fails session:0:frozen and
                   account:fenced), follow-up BUY refused ACCOUNT_FENCED.

Every scenario additionally verifies the run's ATJR v6 core journal with the independent
reader `journal_check.py` (record integrity, input/decision pairing, record count, and
agreement of every exported core.decision with the journal), and then replays it through
the real core reducers with the same atlas-engine binary that recorded the run:
`atlas-engine --replay --config RUN/engine.json --journal RUN/engine/core.atjr` must exit 0
with `verified` and `digest_match` true (every decision deterministic, final state digest
equal to the last recorded decision's). `--recheck` has no binary: it re-judges the
original run's saved replay report (labelled not rerun), or records NOT_RUN if none.

Exit status: 0 when every check passed, 1 otherwise.
"""
import argparse
import hashlib
import json
import queue
import shutil
import signal
import subprocess
import sys
import threading
import time
from fractions import Fraction
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
sys.path.insert(0, str(HERE))
import expectations as X  # noqa: E402  (hand-computed economics beside this script)
import journal_check as J  # noqa: E402  (independent ATJR v6 reader beside this script)

PUBLISHER = ROOT / 'scenarios/catalog-contract-v2/publisher'
BUNDLES = HERE / 'bundles'
TEMPLATE = HERE / 'engine.template.json'
# Side label of the receiver book rows exported by `status` (`books`).
SELL = 'SELL'
# core/include/atlas/core/catalog.hpp TradingState order: unknown, closed, preopen, open,
# halted, expired -> halted is 4 in the plant copy exported by `status.ticker_inputs`.
HALTED = 4
# contracts::AccountScope (core/include/atlas/contracts/execution.hpp).
FUTURES, BROKER = 1, 2
# The simulator's hidden truth log (atlas-marketlab --truth) in a run directory.
SIM_TRUTH = 'marketlab.truth.jsonl'


def compact(value):
    """Serialize JSON exactly as the companion fixtures are written."""
    return json.dumps(value, sort_keys=True, ensure_ascii=False, separators=(',', ':')).encode()


STARTED = time.monotonic()


def log(message):
    """Progress marker on stderr with seconds since start (shows where a run stalls)."""
    print(f'[demo {time.monotonic() - STARTED:7.1f}s] ' + message, file=sys.stderr, flush=True)


def bind_companion(engine, run_dir, bundle_dir):
    """Copy a bundle with its receiver companion and bind it to this engine binary."""
    identity = json.loads(subprocess.run([str(engine), '--identity'], capture_output=True,
                                         text=True, check=True, timeout=60).stdout)
    binary, build = identity['receiver_binary_sha256'], identity['receiver_build_sha256']
    copy = run_dir / 'publisher'
    if copy.exists():
        shutil.rmtree(copy)
    shutil.copytree(bundle_dir, copy)
    evidence = json.loads((copy / 'receiver-capability-evidence.json').read_text())
    evidence['binary_sha256'], evidence['build_sha256'] = binary, build
    evidence_bytes = compact(evidence) + b'\n'
    (copy / 'receiver-capability-evidence.json').write_bytes(evidence_bytes)
    binding = json.loads((copy / 'receiver-binding.json').read_text())
    binding['receiver_binary_sha256'], binding['receiver_build_sha256'] = binary, build
    binding['capability_evidence']['length'] = str(len(evidence_bytes))
    binding['capability_evidence']['sha256'] = hashlib.sha256(evidence_bytes).hexdigest()
    binding['startup_policy'] = 'FROM_PACKET_ONE'
    (copy / 'receiver-binding.json').write_bytes(compact(binding) + b'\n')
    return copy


class Lines:
    """Background reader turning a process stream into a queue of lines."""

    def __init__(self, stream, sink=None):
        self.queue = queue.Queue()
        self.sink = sink

        def pump():
            """Copy every line to the sink file and the queue; None marks EOF."""
            for line in stream:
                if self.sink:
                    self.sink.write(line)
                    self.sink.flush()
                self.queue.put(line)
            self.queue.put(None)

        threading.Thread(target=pump, daemon=True).start()

    def until(self, predicate, timeout):
        """Next line satisfying `predicate` within `timeout` seconds (None on EOF/timeout)."""
        deadline = time.monotonic() + timeout
        while True:
            try:
                line = self.queue.get(timeout=max(0.0, deadline - time.monotonic()))
            except queue.Empty:
                return None
            if line is None or predicate(line):
                return line


# ---- engine-status predicates used by `await` steps (engine-received data only) ----

def offer_visible(instrument, price_text, lots):
    """Predicate: the receiver book row of `instrument` shows SELL `lots` at `price`."""
    coefficient = X.price(price_text)

    def check(status):
        """True once the engine's own receiver generation carries the offer."""
        for book in status.get('books', []):
            if book['instrument'] != instrument:
                continue
            for side in book['sides']:
                if side['side'] == SELL and any(
                        level['price'] == coefficient and level['quantity'] == lots
                        for level in side['levels']):
                    return True
        return False
    check.label = f'receiver book shows SELL {lots} @ {price_text} on {instrument}'
    return check


def halted(instrument):
    """Predicate: the ticker plant's copy of `instrument` is HALTED."""
    def check(status):
        """True once the plant copy reports the halted trading state."""
        return any(row['instrument'] == instrument and row['trading_state'] == HALTED
                   for row in status.get('ticker_inputs', []))
    check.label = f'ticker plant copy of {instrument} is HALTED'
    return check


def owner_gap(owner, reason):
    """Predicate: the engine's readiness gate of receiver `owner` lists a `reason` gap.

    Reads `status.gates.markets[*].unrecovered_gaps`, the engine's export of its own
    receiver's gap list; nothing about the simulator is consulted.
    """
    def check(status):
        """True once the owner's gate carries an unrecovered gap with that reason."""
        return any(row['owner'] == owner and
                   any(gap['reason'] == reason for gap in row.get('unrecovered_gaps', []))
                   for row in status.get('gates', {}).get('markets', []))
    check.label = f'receiver owner {owner} reports an unrecovered {reason} gap'
    return check


def await_(predicate, timeout=30):
    """Scenario step: poll the engine `status` until `predicate` holds (or time out)."""
    return ('await', predicate, timeout)


# ---- scenarios: bundle, pre-connect commands, post-ready steps, expectation key ----

def scenarios():
    """name -> dict(bundle, before, after, planner, expect). Steps are commands/awaits."""
    m03_offer = offer_visible(X.CL_M03, '70', 5)
    return {
        'first-trade': dict(
            bundle='first-trade', before=[],
            after=[await_(m03_offer), 'submit ft-1 BUY LAB:CL:M03 1 immediate 4',
                   'wait-terminal ft-1 30']),
        # The same trade against the committed publisher bundle, whose bound scenario
        # rests SELL 5 @ 70.00 on M03 at t=0, before the first definition loop. It needs
        # receiver startup buffering (FROM_PACKET_ONE holds incrementals until the
        # definitions verify); without it the row is dropped as DEFINITION_MISSING.
        'first-trade-t0': dict(
            bundle=None, before=[],
            after=[await_(m03_offer), 'submit ft-1 BUY LAB:CL:M03 1 immediate 4',
                   'wait-terminal ft-1 30']),
        'refusal': dict(
            bundle='refusal',
            before=['submit early-1 BUY LAB:CL:M03 1 immediate 4'],
            # Guard 69.99 (coefficient 6999) is one tick below the visible 70.00 ask: every
            # wave must be refused. The parent is cancelled and must end terminal.
            after=[await_(m03_offer), 'submit guard-1 BUY LAB:CL:M03 1 immediate 2 6999',
                   'sleep 3', 'cancel guard-1', 'wait-terminal guard-1 20',
                   await_(halted(X.CL_M02)), 'submit halt-1 BUY LAB:CL:M02 1 immediate 2',
                   'sleep 3', 'cancel halt-1', 'wait-terminal halt-1 20']),
        'equity-route': dict(
            bundle=None, before=[],
            after=['submit eq-1 BUY LAB:ES:DEC26 1 immediate 2', 'sleep 3', 'cancel eq-1',
                   'wait-terminal eq-1 20']),
        'two-segment': dict(
            bundle='two-segment', before=[],
            after=[await_(m03_offer), await_(offer_visible(X.ES, '7000.25', 2)),
                   'submit cl-1 BUY LAB:CL:M03 1 immediate 4',
                   'submit es-1 BUY LAB:ES:DEC26 1 immediate 4',
                   'wait-terminal cl-1 30', 'wait-terminal es-1 30']),
        'denomination': dict(
            bundle='denomination', before=[], planner='denomination',
            after=[await_(offer_visible(X.ES, '7000.25', 2)),
                   await_(offer_visible(X.MES, '7000.25', 5)),
                   await_(offer_visible(X.NES, '7000.50', 20)),
                   'submit nano-127 BUY LAB:SP500:NANO 127 immediate 4',
                   'wait-terminal nano-127 30']),
        'twap-cl': dict(
            bundle='schedule-cl', before=[],
            after=[await_(offer_visible(X.CL_M03, '70', 12)),
                   'submit twap-1 BUY LAB:CL:M03 10 twap 8', 'wait-terminal twap-1 40']),
        'vwap-cl': dict(
            bundle='schedule-cl', before=[],
            after=[await_(offer_visible(X.CL_M03, '70', 12)),
                   'submit vwap-1 BUY LAB:CL:M03 10 vwap 8', 'wait-terminal vwap-1 40']),
        'twap-nes': dict(
            bundle='schedule-nes', before=[],
            after=[await_(offer_visible(X.NES, '7000.50', 60)),
                   'submit twap-27 BUY LAB:NES:DEC26 27 twap 8', 'wait-terminal twap-27 40']),
        'vwap-nes': dict(
            bundle='schedule-nes', before=[],
            after=[await_(offer_visible(X.NES, '7000.50', 60)),
                   'submit vwap-27 BUY LAB:NES:DEC26 27 vwap 8', 'wait-terminal vwap-27 40']),
        # The deep scenarios change phase at 21.5 s (CAL halted); the parent is submitted
        # as soon as the M01 offer is visible, well inside phase 1.
        'deep-depth2': dict(
            bundle='deep-depth2', before=[],
            after=[await_(offer_visible(X.CL_M01, '70.40', 1)),
                   'submit deep-1 BUY LAB:CL:M01 2 immediate 4', 'wait-terminal deep-1 30']),
        'deep-depth1': dict(
            bundle='deep-depth1', before=[],
            after=[await_(offer_visible(X.CL_M01, '70.40', 1)),
                   'submit deep-1 BUY LAB:CL:M01 2 immediate 4', 'wait-terminal deep-1 30']),
        # Fail-closed wave reconciliation. The CL native channels go silent 1 ms after the
        # marker M01 offer is published, so submitting only once the engine's own
        # receiver shows the marker guarantees the fill's public depletion is lost. The
        # core wave lifetime is 5 s (RuntimePolicyV1::wave_lifetime_ns); 'sleep 9' covers
        # it. The parent can never become terminal, so the stop drain cannot complete:
        # the core must time out to FAILED instead of claiming a sealed run.
        'fence-uncovered': dict(
            bundle='fence-uncovered', before=[], drain=3, core_lifecycle='FAILED',
            # The CL incremental (101) and snapshot (301) channels are silent after the
            # marker (the definition loop 201 still runs), so no packet ever reveals a gap:
            # owner 101 loses availability only when its snapshot loop goes stale (receiver
            # AUX_FRESHNESS), and live readiness must then report it.
            final_ready=False, final_down={101: {'cause': 'AUX_FRESHNESS'}},
            after=[await_(m03_offer), await_(offer_visible(X.CL_M01, '80', 1)),
                   'submit fence-1 BUY LAB:CL:M03 1 immediate 4', 'sleep 9',
                   'wait-terminal fence-1 1']),
        # Unrecovered receiver gap. The engine must NOT become ready (ready=False): the
        # 20 s wait covers the flood (t=1.5..2.1 s) and many 1 s definition intervals. The
        # gap must then be visible in the engine's own gate, the submission must be
        # refused, and 'sleep 5' lets further loops and recovery attempts pass before the
        # final status proves the gap still stands.
        'gap-unrecovered': dict(
            bundle='gap-unrecovered', before=[], ready=False, ready_timeout=20,
            # The receiver's refused recovery attempts may end on the transport deadline,
            # a CONNECT_FAILED I/O fault on this owner's channel (see
            # receiver_integrity_checks).
            recovery_channels=(X.GAP['owner'],),
            refused={'submit gap-1 BUY LAB:CL:M03 1 immediate 4': 'RUN_NOT_RUNNING'},
            after=[await_(owner_gap(X.GAP['owner'], X.GAP['reason'])),
                   'submit gap-1 BUY LAB:CL:M03 1 immediate 4', 'sleep 5']),
        # Market-data loss after RUNNING. The 20 s TWAP (four 5 s bins) is submitted as soon
        # as the engine's own receiver shows the M03 offer (t ~ 1.5 s), so its first slice
        # fills before the CL incremental loss (t >= 3.0 s) and its three later
        # slices fall due after the receiver has failed the CL owner. 'sleep 18' outlasts
        # the last bin (submit + 15 s) so every later slice was due before the final status.
        'gap-post-running': dict(
            bundle='gap-post-running', before=[],
            recovery_channels=(X.GAP_POST_RUNNING['owner'],),
            # Owner 101 fails after RUNNING (see expectations.GAP_POST_RUNNING): live readiness
            # must drop, keeping the detection as the cause and the exhaustion as the latest.
            final_ready=False,
            final_down={X.GAP_POST_RUNNING['owner']: {
                'cause': X.GAP_POST_RUNNING['detection_reason'],
                'withdrawal': X.GAP_POST_RUNNING['withdrawal_lines'][-2],
                'worst': 'FAILED'}},
            after=[await_(offer_visible(X.CL_M03, '70', 12)),
                   'submit gpr-1 BUY LAB:CL:M03 10 twap 20', 'sleep 18']),
        # Missing publication fence (tag-three bundle, atlas-scenario/2 FENCE_DROP before
        # any engine order). The fill is reported and posted but never fenced, so after one
        # wave lifetime (5 s; 'sleep 9' covers it) the wave must be BLOCKED FENCE_MISSING
        # and the parent can never become terminal: as in fence-uncovered, the stop drain
        # cannot complete and the core must time out to FAILED. Market data stays healthy,
        # so readiness stays true to the end. `truth` records the simulator's hidden truth
        # log (read only after the run) to prove the fault was dispatched.
        'fence-missing': dict(
            bundle='fence-missing', before=[], drain=3, core_lifecycle='FAILED', truth=True,
            after=[await_(m03_offer), 'submit fm-1 BUY LAB:CL:M03 1 immediate 4', 'sleep 9',
                   'wait-terminal fm-1 1']),
        # Late execution group (tag-three bundle, LATE_GROUP at t=11.5 s). The parent fills
        # and ends FILLED about 0.1 s after the submit (t ~ 2 s); 'sleep 14' then outlasts
        # the late group by about 2 s before a follow-up submission, which the account
        # fence must refuse, and the final status and stop. The latched fence keeps
        # trading_ready false (readiness gate account:fenced).
        'late-group': dict(
            bundle='late-group', before=[], truth=True, final_ready=False,
            refused={X.LATE_GROUP['refused']: 'ACCOUNT_FENCED'},
            after=[await_(m03_offer), 'submit lg-1 BUY LAB:CL:M03 1 immediate 4',
                   'wait-terminal lg-1 30', 'sleep 14', X.LATE_GROUP['refused']]),
        # Late execution group within the original order (tag-three bundle; see
        # make_bundles.HOLD_NS): the engine must see both LAB offers (SELL 5 in total) and
        # submit before the 3-lot offer is cancelled 1.4 s later (a timing precondition the
        # TIMING PRECONDITION check measures), so its BUY 5 IOC child fills 2. An
        # immediate parent's deadline is at least 60 s (engine/src/commands.cpp), so
        # after the held child has ended ('sleep 5') the client cancels the parent,
        # which ends CANCELLED_WITH_RESIDUAL; 'sleep 9' then outlasts the LATE_GROUP
        # (t=11.5 s, about 10 s after the offer) before a follow-up submission, which the
        # account fence must refuse. The frozen session and the account fence keep
        # trading_ready false.
        'late-group-within': dict(
            bundle='late-group-within', before=[], truth=True, final_ready=False,
            refused={X.LATE_GROUP_WITHIN['refused']: 'ACCOUNT_FENCED'},
            after=[await_(m03_offer), 'submit lw-1 BUY LAB:CL:M03 5 immediate 4', 'sleep 5',
                   'cancel lw-1', 'wait-terminal lw-1 20', 'sleep 9',
                   X.LATE_GROUP_WITHIN['refused']]),
    }


# ---- reconciliation against expectations.py ----

def parents_by_instruction(projection):
    """instruction id -> parent projection row."""
    return {p['instruction']: p for p in projection['parents']}


def wallet(projection, scope):
    """One wallet scope: non-zero positions and money coefficients (missing -> None)."""
    for row in projection['wallets']:
        if row['scope'] == scope:
            money = {k: row[k]['coefficient'] for k in
                     ('fees', 'cash', 'held_margin', 'reference_gross', 'initial_cash')}
            return {i: q for i, q in row['positions'].items() if q}, money
    return None, None


def wallet_checks(projection, account, checks):
    """Futures wallet == `account` (exact coefficients); broker wallet untouched."""
    positions, money = wallet(projection, FUTURES)
    checks.append(('futures wallet (scope 1) present', money is not None))
    if money is None:
        return
    want = {i: q for i, q in account['positions'].items() if q}
    checks.append((f'futures positions {want} (got {positions}): no other exposure',
                   positions == want))
    for key in ('fees', 'cash', 'held_margin', 'reference_gross'):
        checks.append((f"futures {key} == {account[key]} USD (coefficient "
                       f"{X.money(account[key])}; got {money[key]})",
                       money[key] == X.money(account[key])))
    checks.append(('futures initial cash == 1,000,000 USD',
                   money['initial_cash'] == X.money(X.INITIAL_CASH)))
    positions, money = wallet(projection, BROKER)
    checks.append((f'broker wallet (scope 2) untouched: no position, no fee, cash '
                   f'1,000,000 USD (got {positions}, {money})',
                   money is not None and not positions and money['fees'] == 0
                   and money['held_margin'] == 0
                   and money['cash'] == money['initial_cash'] == X.money(X.INITIAL_CASH)))


def grant_amounts(events, parent):
    """Distinct grant amounts of `parent` in dispatch order (one per released grant)."""
    seen, amounts = set(), []
    for event in events:
        if event['kind'] == 'job.dispatched' and event['parent'] == parent \
                and event['grant'] not in seen:
            seen.add(event['grant'])
            amounts.append(Fraction(event['grant_amount']))
    return amounts


def decision_checks(events, want, checks):
    """The planner.decision of the scenario's first job: chosen selection and runner-up
    resolved to instruments through job.dispatched action rows; frictions compared
    exactly (money coefficients) with expectations.py."""
    decisions = [e for e in events if e['kind'] == 'planner.decision']
    checks.append((f'planner.decision exported ({len(decisions)} found)', bool(decisions)))
    if not decisions:
        return
    decision = decisions[0]
    rows = next((e.get('action_rows', []) for e in events
                 if e['kind'] == 'job.dispatched' and e['job'] == decision['job']), [])
    by_ordinal = {row['ordinal']: row['target'] for row in rows}

    def resolve(selected):
        """{instrument: bundles} of a selection, or None if an ordinal is unknown."""
        chosen = {}
        for item in selected:
            if item['ordinal'] not in by_ordinal:
                return None
            target = by_ordinal[item['ordinal']]
            chosen[target] = chosen.get(target, 0) + item['bundles']
        return chosen

    chosen = resolve(decision['selected'])
    checks.append((f"planner chose {want['choice']} (got {chosen})", chosen == want['choice']))
    friction = decision['friction']['coefficient']
    checks.append((f"planner friction of the choice == {want['friction']} USD (coefficient "
                   f"{X.money(want['friction'])}; got {friction})",
                   friction == X.money(want['friction'])))
    runner, runner_friction = want['runner_up']
    found = [a for a in decision.get('alternatives', []) if resolve(a['selected']) == runner]
    got = found[0]['friction']['coefficient'] if found else None
    checks.append((f"planner alternative {runner} friction == {runner_friction} USD "
                   f"(coefficient {X.money(runner_friction)}; got {got})",
                   got == X.money(runner_friction)))


def reconcile(name, projection, events, checks):
    """Append the scenario's hand-computed economic checks to `checks`."""
    expected = X.SCENARIOS[name]
    parents = parents_by_instruction(projection)
    orders = projection['orders']
    for instruction, want in expected['parent'].items():
        parent = parents.get(instruction)
        checks.append((f'{instruction}: parent exists', parent is not None))
        if parent is None:
            continue
        if want['outcome'] is not None:
            checks.append((f"{instruction}: outcome {want['outcome']} "
                           f"(got {parent.get('outcome')})",
                           parent.get('outcome') == want['outcome']))
        checks.append((f"{instruction}: confirmed {want['confirmed']} "
                       f"(got {parent['confirmed']})",
                       Fraction(parent['confirmed']) == want['confirmed']))
    # Child orders: per instrument, side/endpoint/limit and the total filled lots.
    rows = expected.get('children') or [expected['children_total']]
    expected_instruments = {row[0] for row in rows}
    stray = [o for o in orders if o['instrument'] not in expected_instruments]
    checks.append((f'no child order on any other instrument ({len(stray)} found)', not stray))
    for instrument, side, endpoint, lots, limit in rows:
        mine = [o for o in orders if o['instrument'] == instrument]
        filled = sum(o['historical'] for o in mine)
        checks.append((f'{instrument}: children filled {lots} (got {filled} in {len(mine)} '
                       f'children)', bool(mine) and filled == lots))
        checks.append((f'{instrument}: every child {side} on endpoint {endpoint}',
                       bool(mine) and all(o['side'] == side and o['endpoint'] == endpoint
                                          for o in mine)))
        checks.append((f'{instrument}: every child limit {limit} (coefficient '
                       f'{X.price(limit)}; got {sorted({o["limit"] for o in mine})})',
                       bool(mine) and all(o['limit'] == X.price(limit) for o in mine)))
        checks.append((f'{instrument}: child cumulative fees == fee policy 1 on its lots',
                       bool(mine) and all(o['fees']['coefficient'] ==
                                          X.money(X.child_fee(o['historical'])) for o in mine)))
        # Each child's report stream. Exported gateway report frames carry no child id
        # (the core resolves it), so the frames are those on the child's endpoint between
        # its authorization and its terminal core event; the core's own child.report and
        # child.fill events then attribute an acknowledgement and a fill to the child.
        for order in mine:
            own = [e for e in events if e['kind'] == 'core.event'
                   and e.get('child') == order['child']]
            begin = min((e['t_ns'] for e in own if e['event'] == 'child.authorized'),
                        default=None)
            end = max((e['t_ns'] for e in own if e['event'] == 'child.terminal'), default=None)
            frames = [e for e in events if e['kind'] == 'gateway.event' and e['event'] == 2
                      and e['endpoint'] == order['endpoint'] and begin is not None
                      and end is not None and begin <= e['t_ns'] <= end]
            names = [e['event'] for e in own]
            checks.append((f"child {order['child'][:8]}: authorized, acknowledged "
                           f"(child.report), filled (child.fill) and terminal ({names})",
                           all(n in names for n in ('child.authorized', 'child.report',
                                                    'child.fill', 'child.terminal'))))
            checks.append((f"child {order['child'][:8]}: >= 2 gateway report frames on "
                           f"endpoint {order['endpoint']} within its life (got "
                           f"{[e['type'] for e in frames]})", len(frames) >= 2))
    if 'releases' in expected:
        parent = parents.get(next(iter(expected['parent'])))
        amounts = grant_amounts(events, parent['parent']) if parent else []
        checks.append((f"schedule releases {expected['releases']} "
                       f"(got {[str(a) for a in amounts]})",
                       amounts == [Fraction(r) for r in expected['releases']]))
    if 'decision' in expected:
        decision_checks(events, expected['decision'], checks)
    wallet_checks(projection, expected['account'], checks)


def published_candidates(events, target, after_ns):
    """Candidate rows for `target` in exported core market decisions after `after_ns`."""
    return [c for e in events if e['kind'] == 'core.decision' and e['t_ns'] >= after_ns
            for c in e.get('market', {}).get('candidates', []) if c['target'] == target]


def refusal_checks(projection, events, results, checks):
    """No order, fill, position, fee or live reservation from any refused parent."""
    early = results['submit early-1 BUY LAB:CL:M03 1 immediate 4']
    checks.append((f"submission before readiness refused ({early.get('code')})",
                   not early['ok'] and early.get('code') == 'RUN_NOT_RUNNING'))
    for instruction in ('guard-1', 'halt-1'):
        checks.append((f'{instruction} admitted (the refusal is the engine\'s, not the CLI\'s)',
                       any(p['instruction'] == instruction for p in projection['parents'])))
        checks.append((f'{instruction} ended terminal after cancel',
                       results[f'wait-terminal {instruction} 20']['ok']))
        parent = parents_by_instruction(projection).get(instruction, {}).get('parent')
        jobs = [e for e in events if e['kind'] == 'job.dispatched' and e['parent'] == parent]
        checks.append((f'{instruction}: no planning job dispatched ({len(jobs)} found)',
                       parent is not None and not jobs))
    # The guard refusal is causal only if the engine really had executable M03 liquidity
    # as a candidate while guard-1 was live: a BUY row at 70.00 (coefficient 7000) above
    # the 69.99 guard. Without it the "refusal" would only show an empty market.
    submitted = [e['t_ns'] for e in events
                 if e['kind'] == 'command.submit' and e['instruction'] == 'guard-1']
    rows = published_candidates(events, X.CL_M03, submitted[0]) if submitted else []
    checks.append((f'guard-1: M03 BUY candidate at limit 7000 published while live '
                   f'({len(rows)} rows), above guard 6999',
                   any(r['side'] == 'BUY' and r['limit'] == X.price('70') for r in rows)))
    # The halted market must yield no M02 candidate at all once halt-1 is live.
    submitted = [e['t_ns'] for e in events
                 if e['kind'] == 'command.submit' and e['instruction'] == 'halt-1']
    rows = published_candidates(events, X.CL_M02, submitted[0]) if submitted else None
    checks.append((f'halt-1: no M02 candidate published while halted ({rows})',
                   rows == []))
    checks.append((f"no child order at all ({len(projection['orders'])} found)",
                   not projection['orders']))
    checks.append(('no execution recorded', not projection['fills']))
    # A refused order leaves the futures wallet exactly at its initial state.
    wallet_checks(projection, X.account([]), checks)


# Gateway report frame types (LAB v1 wire, exported as gateway.event event 2 `type`).
PUBLICATION_FENCE = 14
# The bundle's CL native incremental channel (make_bundles.CL_INCREMENTAL), owner 101.
CL_NATIVE = 101
# RuntimePolicyV1::wave_lifetime_ns default used by the engine host.
WAVE_LIFETIME_NS = 5_000_000_000


def fence_checks(projection, events, results, checks):
    """Fail-closed reconciliation of a wave whose PublicationFence is never covered.

    Expected (independently of engine output): the child fills privately and its venue
    fence arrives, but no later public cut on the CL native channel is ever committed, so
    after one wave lifetime the core emits exactly one `wave.blocked` FENCE_NOT_COVERED
    for the parent, never reconciles the wave or terminates the parent, keeps the source
    holds published to the ticker plant, and sends no further order.
    """
    parent = parents_by_instruction(projection).get('fence-1', {})
    pid = parent.get('parent')
    mine = [e for e in events if e['kind'] == 'core.event' and e.get('parent') == pid]
    blocked = [e for e in mine if e['event'] == 'wave.blocked']
    checks.append((f"fence-1: exactly one wave.blocked FENCE_NOT_COVERED "
                   f"(got {[e['detail'] for e in blocked]})",
                   pid is not None and [e['detail'] for e in blocked] == ['FENCE_NOT_COVERED']))
    names = [e['event'] for e in mine]
    checks.append((f'fence-1: no wave.reconciled, parent.terminal or wave.late_execution '
                   f'({names})',
                   not {'wave.reconciled', 'parent.terminal',
                        'wave.late_execution'} & set(names)))
    checks.append((f"fence-1: parent not terminal in the final projection "
                   f"(lifecycle {parent.get('lifecycle')})",
                   pid is not None and parent.get('lifecycle') != 'TERMINAL'))
    checks.append(('fence-1: wait-terminal did not see a terminal parent',
                   results.get('wait-terminal fence-1 1', {}).get('ok') is False))
    authorized = [e['t_ns'] for e in mine if e['event'] == 'wave.authorized']
    resolved = [e['t_ns'] for e in mine if e['event'] == 'wave.private_resolved']
    # Blocking is the lifetime backstop: no earlier than one lifetime after authorization
    # (same engine LOCAL_MONOTONIC clock), and only after the private resolution.
    checks.append((f'fence-1: blocked only after private resolution and >= one wave '
                   f'lifetime ({WAVE_LIFETIME_NS} ns) after authorization',
                   len(authorized) == 1 and len(resolved) == 1 and len(blocked) == 1
                   and blocked[0]['t_ns'] >= resolved[0]
                   and blocked[0]['t_ns'] - authorized[0] >= WAVE_LIFETIME_NS))
    # The venue's fence did arrive (so the reason is NOT_COVERED, not MISSING): a type-14
    # report frame on endpoint 1 after the child's authorization.
    frames = [e for e in events if e['kind'] == 'gateway.event' and e['event'] == 2
              and e['type'] == PUBLICATION_FENCE and e['endpoint'] == 1
              and authorized and e['t_ns'] >= authorized[0]]
    checks.append((f'fence-1: PublicationFence frame received on endpoint 1 ({len(frames)})',
                   bool(frames)))
    # The receiver committed nothing more for the CL owner once fence-1 existed. Filter by
    # owner, not channel, so a commit for that owner arriving on its snapshot or recovery
    # channel (e.g. a recovery install) also counts.
    submitted = [e['t_ns'] for e in events
                 if e['kind'] == 'command.submit' and e['instruction'] == 'fence-1']
    later = [e for e in events if e['kind'] == 'market.commit' and e['owner'] == CL_NATIVE
             and e['commits'] and submitted and e['t_ns'] >= submitted[0]]
    checks.append((f'fence-1: no receiver commit for owner {CL_NATIVE} after the '
                   f'submit ({len(later)} found)', bool(submitted) and not later))
    # Source holds stay published: after the first nonzero hold overlay, none drops to 0.
    holds = [e['holds'] for e in events if e['kind'] == 'ticker.holds']
    first = next((i for i, h in enumerate(holds) if h), None)
    checks.append((f'fence-1: ticker source holds kept to the end ({holds})',
                   first is not None and all(h >= 1 for h in holds[first:])))
    checks.append((f"fence-1: exactly one child order ({len(projection['orders'])})",
                   len(projection['orders']) == 1))
    failed = [e for e in events if e['kind'] == 'core.event' and e['event'] == 'run.failed']
    checks.append((f"core stop timed out its drain (run.failed {[e['detail'] for e in failed]})",
                   [e['detail'] for e in failed] == ['SHUTDOWN_DRAIN_TIMEOUT']))


# LAB v1 gateway frame type of ExecutionFragment (GatewayPayload variant index + 1), the
# carrier of every economic group, including a late one.
EXECUTION_FRAGMENT = 10
# gateway.event `control` of a status control (order_gateway ControlKind status) and
# `outcome` of a fully written frame (contracts TransportOutcomeKind frame_submitted).
STATUS_CONTROL = 2
FRAME_SUBMITTED = 4
# Scenario gateway-endpoint fault names whose dispatch only the simulator's truth log can
# show (FORWARDING_HOLD shapes late-group-within's timing).
GATEWAY_FAULTS = ('FENCE_DROP', 'LATE_GROUP', 'FORWARDING_HOLD')


def truth_fault_checks(run_dir, want, checks):
    """The scripted gateway faults of the bound scenario were dispatched exactly as scheduled.

    Expected (from the bundle the run bound, never from engine output): the simulator's
    truth log (`atlas-marketlab --truth`) lists exactly the GATEWAY_FAULTS events of the
    run's bound scenario copy (`publisher/`), each once, with its scenario event index,
    and their names are `want`. Exchange::scripted writes the
    `{"type":"fault","fault":NAME,"script_index":I}` row when it dispatches the event,
    before the fault is applied, so the row proves dispatch, not effect; each scenario's
    own checks prove the effect from the engine's export. Read after the run only; the
    engine never sees it.
    """
    bundle = json.loads((run_dir / 'publisher/bundle.json').read_text())
    path = next(a['path'] for a in bundle['artifacts'] if a['role'] == 'SCENARIO')
    events = json.loads((run_dir / 'publisher' / path).read_text())['events']
    scheduled = [(e['fault'], index) for index, e in enumerate(events)
                 if e['type'] == 'FAULT' and e['fault'] in GATEWAY_FAULTS]
    truth = run_dir / SIM_TRUTH
    rows = [json.loads(line) for line in truth.read_text().splitlines()] \
        if truth.exists() else None
    dispatched = [(r['fault'], r['script_index']) for r in rows or []
                  if r.get('type') == 'fault' and r.get('fault') in GATEWAY_FAULTS]
    checks.append((f'simulator truth log: gateway faults dispatched exactly as scheduled in '
                   f'the bound scenario (scheduled {scheduled}, dispatched {dispatched}, want '
                   f'names {want})',
                   rows is not None and dispatched == scheduled and
                   [name for name, _ in scheduled] == want))


def fence_missing_checks(projection, events, results, checks):
    """Fail-closed reconciliation of a wave whose executed child is never fenced.

    Expected (expectations.FENCE_MISSING, derived from source): the child fills and ends
    privately, but no PublicationFence ever arrives for it, so after one wave lifetime the
    core emits exactly one `wave.blocked` FENCE_MISSING for the parent, never reconciles
    the wave or terminates the parent, keeps the source holds published, sends no further
    order and raises no account fence; the receiver keeps committing the CL owner (the
    block is about the missing private association, not missing market data).
    """
    want = X.FENCE_MISSING
    instruction = want['instruction']
    parent = parents_by_instruction(projection).get(instruction, {})
    pid = parent.get('parent')
    mine = [e for e in events if e['kind'] == 'core.event' and e.get('parent') == pid]
    blocked = [e for e in mine if e['event'] == 'wave.blocked']
    checks.append((f"{instruction}: exactly one wave.blocked {want['reason']} "
                   f"(got {[e['detail'] for e in blocked]})",
                   pid is not None and [e['detail'] for e in blocked] == [want['reason']]))
    names = [e['event'] for e in mine]
    checks.append((f'{instruction}: no wave.reconciled, parent.terminal, wave.late_execution '
                   f'or execution.quarantined ({names})',
                   not {'wave.reconciled', 'parent.terminal', 'wave.late_execution',
                        'execution.quarantined'} & set(names)))
    checks.append((f"{instruction}: parent not terminal in the final projection "
                   f"(lifecycle {parent.get('lifecycle')})",
                   pid is not None and parent.get('lifecycle') != 'TERMINAL'))
    checks.append((f'{instruction}: wait-terminal did not see a terminal parent',
                   results.get(f'wait-terminal {instruction} 1', {}).get('ok') is False))
    authorized = [e['t_ns'] for e in mine if e['event'] == 'wave.authorized']
    resolved = [e['t_ns'] for e in mine if e['event'] == 'wave.private_resolved']
    checks.append((f'{instruction}: blocked only after private resolution and >= one wave '
                   f'lifetime ({WAVE_LIFETIME_NS} ns) after authorization',
                   len(authorized) == 1 and len(resolved) == 1 and len(blocked) == 1
                   and blocked[0]['t_ns'] >= resolved[0]
                   and blocked[0]['t_ns'] - authorized[0] >= WAVE_LIFETIME_NS))
    # The fault removed the venue's fence: no type-14 frame on the endpoint after the
    # child's authorization (contrast fence-uncovered, where it arrives). Its private
    # reports did arrive (checked per child by reconcile).
    frames = [e for e in events if e['kind'] == 'gateway.event' and e['event'] == 2
              and e['type'] == PUBLICATION_FENCE and e['endpoint'] == want['endpoint']
              and authorized and e['t_ns'] >= authorized[0]]
    checks.append((f"{instruction}: no PublicationFence frame on endpoint {want['endpoint']} "
                   f'after authorization ({len(frames)} found)',
                   bool(authorized) and not frames))
    # Market data stayed live: the trade's public depletion is published by the matcher
    # when the child executes (before its private report), so the receiver commits the CL
    # owner after the child's authorization; the block cannot be a missing public cut.
    later = [e for e in events if e['kind'] == 'market.commit' and e['owner'] == CL_NATIVE
             and e['commits'] and authorized and e['t_ns'] > authorized[0]]
    checks.append((f'{instruction}: receiver committed owner {CL_NATIVE} after the child\'s '
                   f'authorization ({len(later)} commits)', bool(later)))
    holds = [e['holds'] for e in events if e['kind'] == 'ticker.holds']
    first = next((i for i, h in enumerate(holds) if h), None)
    checks.append((f'{instruction}: ticker source holds kept to the end ({holds})',
                   first is not None and all(h >= 1 for h in holds[first:])))
    checks.append((f"{instruction}: exactly one child order ({len(projection['orders'])})",
                   len(projection['orders']) == 1))
    fenced = [e for e in events if e['kind'] == 'core.event' and e['event'] == 'account.fenced']
    checks.append((f"{instruction}: no account fence (account_fenced "
                   f"{projection.get('account_fenced')}, events {len(fenced)})",
                   projection.get('account_fenced') is False and not fenced))
    failed = [e for e in events if e['kind'] == 'core.event' and e['event'] == 'run.failed']
    checks.append((f"core stop timed out its drain (run.failed {[e['detail'] for e in failed]})",
                   [e['detail'] for e in failed] == ['SHUTDOWN_DRAIN_TIMEOUT']))


def late_group_checks(projection, events, results, status, checks):
    """Quarantine of an execution group arriving after its child and parent ended.

    Expected (expectations.LATE_GROUP, derived from source): the parent ends FILLED (its
    wave reconciled) before the late group; the group is delivered as one more
    ExecutionFragment on endpoint 1, the real ledger refuses it (posted history above the
    original order) and rolls it back, so the core emits exactly one
    `execution.quarantined` for the child, whose detail is the ledger's reason
    EXECUTION_HISTORY_GAP, and one `account.fenced` FINANCE_ACCOUNT_FENCE in the same
    decision, which commits with code EXECUTION_QUARANTINED and does not move the finance
    revision; no late-group OMS code, wave.late_execution or outcome correction appears,
    and only one fill exists. From the fence on, readiness fails exactly account:fenced
    while RUNNING and at the final status (`fenced_readiness_checks`).
    The latched fence then refuses a follow-up submission (`fenced_refusal_checks`).
    """
    want = X.LATE_GROUP
    instruction = want['instruction']
    parent = parents_by_instruction(projection).get(instruction, {})
    pid = parent.get('parent')
    child = projection['orders'][0]['child'] if len(projection['orders']) == 1 else None
    core = [e for e in events if e['kind'] == 'core.event']
    quarantined = [e for e in core if e['event'] == want['event']]
    checks.append((f"{instruction}: exactly one {want['event']} {want['detail']}, for its "
                   f"child and parent (got "
                   f"{[(e.get('detail'), e.get('parent'), e.get('child')) for e in quarantined]})",
                   pid is not None and child is not None and len(quarantined) == 1
                   and quarantined[0].get('detail') == want['detail']
                   and quarantined[0].get('parent') == pid
                   and quarantined[0].get('child') == child))
    fenced = [e for e in core if e['event'] == 'account.fenced']
    checks.append((f"{instruction}: exactly one account.fenced {want['account_fence']} in the "
                   f"same input as the quarantine; projection account fenced with reasons "
                   f"{projection.get('account_fence_reasons')} "
                   f"(got {[(e['detail'], e.get('input')) for e in fenced]})",
                   len(fenced) == 1 and fenced[0]['detail'] == want['account_fence']
                   and len(quarantined) == 1
                   and fenced[0].get('input') == quarantined[0].get('input')
                   and projection.get('account_fenced') is True
                   and projection.get('account_fence_reasons') == [want['account_fence']]))
    # Ordering pins the timing: the wave reconciled and the parent ended FILLED before the
    # late group arrived, so it is a group after a TERMINAL child.
    reconciled = [e['seq'] for e in core if e['event'] == 'wave.reconciled'
                  and e.get('parent') == pid]
    terminal = [e for e in core if e['event'] == 'parent.terminal' and e.get('parent') == pid]
    checks.append((f'{instruction}: wave.reconciled and parent.terminal FILLED precede the '
                   f'quarantine (reconciled {reconciled}, terminal '
                   f'{[(e["seq"], e["detail"]) for e in terminal]})',
                   len(reconciled) == 1 and len(terminal) == 1
                   and terminal[0]['detail'] == 'FILLED' and len(quarantined) == 1
                   and reconciled[0] < quarantined[0]['seq']
                   and terminal[0]['seq'] < quarantined[0]['seq']))
    # The late group itself: an economic-group frame on the endpoint after the parent ended.
    frames = [e for e in events if e['kind'] == 'gateway.event' and e['event'] == 2
              and e['type'] == EXECUTION_FRAGMENT and e['endpoint'] == want['endpoint']
              and terminal and e['t_ns'] > terminal[0]['t_ns']]
    checks.append((f"{instruction}: one ExecutionFragment frame on endpoint {want['endpoint']} "
                   f'after the parent ended ({len(frames)} found)', len(frames) == 1))
    # The quarantining decision committed under its own code with no financial effect:
    # its finance revision equals the one before it (the ledger rolled the group back).
    decisions = [e for e in events if e['kind'] == 'core.decision']
    at = [i for i, e in enumerate(decisions)
          if quarantined and e.get('input') == quarantined[0].get('input')]
    before = decisions[at[0] - 1].get('finance_revision') if at and at[0] > 0 else None
    after = decisions[at[0]].get('finance_revision') if at else None
    row = decisions[at[0]] if at else {}
    checks.append((f"{instruction}: the quarantining decision is COMMITTED {want['code']} and "
                   f'leaves the finance revision unchanged ({before} -> {after}, decision '
                   f"{row.get('decision')} {row.get('code')})",
                   len(at) == 1 and before is not None and before == after
                   and row.get('decision') == 'COMMITTED' and row.get('code') == want['code']))
    codes = sorted({e.get('code') for e in decisions})
    names = [e['event'] for e in core if e.get('parent') == pid]
    checks.append((f'{instruction}: no OMS late-group code {list(want["absent_codes"])}, '
                   f'wave.late_execution or parent.outcome_corrected (codes {codes})',
                   not set(want['absent_codes']) & set(codes)
                   and not {'wave.late_execution', 'parent.outcome_corrected'} & set(names)))
    checks.append((f"{instruction}: exactly one fill recorded ({len(projection['fills'])})",
                   len(projection['fills']) == 1))
    checks.append((f"{instruction}: final parent TERMINAL (lifecycle {parent.get('lifecycle')})",
                   parent.get('lifecycle') == 'TERMINAL'))
    fenced_readiness_checks(instruction, want['failed_gates'], 'the account fence',
                            fenced[0]['seq'] if len(fenced) == 1 else None, events, status,
                            checks)
    fenced_refusal_checks(projection, events, results, want['refused'],
                          fenced[0]['seq'] if len(fenced) == 1 else None, checks)


def fenced_readiness_checks(instruction, gates, what, after_seq, events, status, checks):
    """Readiness after an account fence (engine/src/host.cpp failed_gates, T10r).

    The fence latches and refuses every submission, so every `readiness.gates` line after
    export seq `after_seq` while the core is RUNNING, and the final status, must fail
    exactly `gates` (in failed_gates order), with trading_ready false. At least one such
    RUNNING line must exist, so the check cannot pass vacuously.
    """
    lines = [e for e in events if e['kind'] == 'readiness.gates' and after_seq is not None
             and e['seq'] > after_seq and e.get('lifecycle') == 'RUNNING']
    final = status.get('gates', {})
    checks.append((f"{instruction}: readiness after {what} fails exactly {gates} while "
                   f"RUNNING, and the final status too (lines "
                   f"{[e['failed_gates'] for e in lines]}, final {final.get('failed_gates')}, "
                   f"trading_ready {final.get('trading_ready')})",
                   bool(lines) and all(e['failed_gates'] == gates
                                       and e.get('trading_ready') is False for e in lines)
                   and final.get('failed_gates') == gates
                   and final.get('trading_ready') is False))


def fenced_refusal_checks(projection, events, results, command, fenced_seq, checks):
    """A submission after the account fence creates nothing.

    Expected (execution/src/oms.cpp admit_parent, derived from source): once the account
    is fenced, `command` is refused 503 ACCOUNT_FENCED with decision REFUSED before any
    parent, grant, order or exposure exists, so the run keeps exactly one parent and one
    child order, and the refusing decision follows the `account.fenced` event (export seq
    `fenced_seq`). Economics are unchanged (the scenario's wallet checks still hold).
    """
    instruction = command.split()[1]
    reply = results.get(command, {})
    detail = reply.get('detail', {})
    checks.append((f"{instruction}: refused 503 ACCOUNT_FENCED, decision REFUSED (got "
                   f"{detail.get('http_status')} {reply.get('code')} {detail.get('decision')})",
                   reply.get('ok') is False and reply.get('code') == 'ACCOUNT_FENCED'
                   and detail.get('http_status') == 503 and detail.get('decision') == 'REFUSED'))
    refusals = [e for e in events if e['kind'] == 'core.decision'
                and e.get('code') == 'ACCOUNT_FENCED']
    checks.append((f'{instruction}: the one ACCOUNT_FENCED decision follows account.fenced '
                   f'(decision seqs {[e["seq"] for e in refusals]}, fence seq {fenced_seq})',
                   fenced_seq is not None and len(refusals) == 1
                   and refusals[0]['seq'] > fenced_seq
                   and refusals[0].get('decision') == 'REFUSED'))
    instructions = sorted(p['instruction'] for p in projection['parents'])
    checks.append((f'{instruction}: no parent and no child order created (parents '
                   f"{instructions}, orders {len(projection['orders'])})",
                   instruction not in instructions and len(projection['parents']) == 1
                   and len(projection['orders']) == 1))


def late_group_within_checks(projection, events, results, status, checks):
    """A late execution group within the original order is posted, then fails closed.

    Expected (expectations.LATE_GROUP_WITHIN, derived from source): one BUY 5 IOC child
    fills 2 and ends IOC_REMAINDER_CANCELLED; its wave reconciles (one benign
    wave.late_fence DUPLICATE per held status request, a count read from the export) and
    the cancelled parent ends CANCELLED_WITH_RESIDUAL before the late group. The group
    (cumulative 4 <= original 5) arrives as one ExecutionFragment, the real ledger posts
    it (finance revision advances, no execution.quarantined, no FINANCE_ACCOUNT_FENCE)
    and the core applies the terminal-history rule in that same decision:
    wave.late_execution AFTER_RECONCILED, account.fenced TERMINAL_HISTORY_EXCEEDED and
    decision FAULT LATE_GROUP_AFTER_TERMINAL, then child.fill 2. The parent outcome is
    not corrected, readiness fails session:0:frozen and account:fenced to the end, and a
    follow-up submission is refused. A TIMING PRECONDITION check reports the
    measured margins, so a miss explains itself.
    """
    want = X.LATE_GROUP_WITHIN
    instruction = want['instruction']
    parent = parents_by_instruction(projection).get(instruction, {})
    pid = parent.get('parent')
    order = projection['orders'][0] if len(projection['orders']) == 1 else {}
    child = order.get('child')
    checks.append((f"{instruction}: one child, original {want['original']}, ended "
                   f"{want['child_terminal']} (got {order.get('original')} "
                   f"{order.get('terminal_reason')})",
                   order.get('original') == want['original']
                   and order.get('terminal_reason') == want['child_terminal']))
    core = [e for e in events if e['kind'] == 'core.event']
    late = [e for e in core if e['event'] == 'wave.late_execution']
    checks.append((f"{instruction}: exactly one wave.late_execution {want['detail']} for its "
                   f"child and parent (got {[(e['detail'], e.get('child')) for e in late]})",
                   pid is not None and child is not None and len(late) == 1
                   and late[0]['detail'] == want['detail'] and late[0].get('parent') == pid
                   and late[0].get('child') == child))
    fenced = [e for e in core if e['event'] == 'account.fenced']
    checks.append((f"{instruction}: exactly one account.fenced {want['account_fence']} in the "
                   f"same input as the late execution; projection account fenced with reasons "
                   f"{projection.get('account_fence_reasons')} "
                   f"(got {[(e['detail'], e.get('input')) for e in fenced]})",
                   len(fenced) == 1 and fenced[0]['detail'] == want['account_fence']
                   and len(late) == 1 and fenced[0].get('input') == late[0].get('input')
                   and projection.get('account_fenced') is True
                   and projection.get('account_fence_reasons') == [want['account_fence']]))
    # The same decision posted the group (finance revision advances) and carries the OMS
    # code with kind fault; it is the run's only FAULT decision.
    decisions = [e for e in events if e['kind'] == 'core.decision']
    at = [i for i, e in enumerate(decisions) if late and e.get('input') == late[0].get('input')]
    before = decisions[at[0] - 1].get('finance_revision') if at and at[0] > 0 else None
    row = decisions[at[0]] if at else {}
    faults = [e.get('code') for e in decisions if e.get('decision') == 'FAULT']
    checks.append((f"{instruction}: the late group's decision is FAULT {want['code']} and "
                   f"advances the finance revision ({before} -> {row.get('finance_revision')}, "
                   f"{row.get('decision')} {row.get('code')}; FAULT codes {faults})",
                   len(at) == 1 and before is not None
                   and row.get('finance_revision') is not None
                   and row['finance_revision'] > before and row.get('decision') == 'FAULT'
                   and row.get('code') == want['code'] and faults == [want['code']]))
    fills = [e for e in core if e['event'] == 'child.fill' and e.get('child') == child]
    checks.append((f"{instruction}: child.fill {want['first_fill']} then {want['late_fill']}, "
                   f"the second in the late group's input (got "
                   f"{[(e['seq'], e['detail']) for e in fills]})",
                   [e['detail'] for e in fills] == [str(want['first_fill']),
                                                    str(want['late_fill'])]
                   and len(late) == 1 and late[0]['seq'] < fills[1]['seq']
                   and fills[1].get('input') == late[0].get('input')))
    names = [e['event'] for e in core]
    reasons = {e.get('detail') for e in fenced}
    checks.append((f'{instruction}: no execution.quarantined, parent.outcome_corrected, '
                   f'FINANCE_ACCOUNT_FENCE or EXTERNAL_OVERFILL (fence reasons {sorted(reasons)})',
                   not {'execution.quarantined', 'parent.outcome_corrected'} & set(names)
                   and not {'FINANCE_ACCOUNT_FENCE', 'EXTERNAL_OVERFILL'} & reasons))
    # Ordering: the child ended, its wave reconciled and the parent ended before the late
    # group. Every status request the core sent while the held child was unresolved
    # (child_status timer, execution/src/core_runtime.cpp: one per status_interval_ns
    # while the child is not terminal) is answered after the wave reconciled with a
    # repeat of the covered fence, a benign wave.late_fence DUPLICATE. How many requests
    # go out depends on when the held reports reach the engine (a timing fact, not a
    # source fact), so the expected count is read from the export: the ClientEventKind
    # control_outcome (5) rows naming the child whose control is a status request
    # (order_gateway ControlKind status = 2) and whose transport outcome is
    # frame_submitted (TransportOutcomeKind 4: the whole frame was written), distinct by
    # request. A cancel control, a control rejected before send (unsent_control) or a
    # possibly-sent one is not counted, so an ambiguous write fails the check closed. No
    # position filter: the core sends no status request for a terminal child (the timer
    # needs a non-terminal child and child.terminal disarms it, execution/src/oms.cpp),
    # but the IO thread may queue the terminal report before the last status write
    # completes, so a request row may follow child.terminal in the export. At least one
    # is required (the hold outlasts status_after_ns).
    mine = [e for e in core if e.get('parent') == pid]
    seq = {name: [e['seq'] for e in mine if e['event'] == name]
           for name in ('child.terminal', 'wave.reconciled')}
    terminal = [e for e in mine if e['event'] == 'parent.terminal']
    late_fences = [e for e in mine if e['event'] == 'wave.late_fence']
    requests = sorted({e['request'] for e in events if e['kind'] == 'gateway.event'
                       and e['event'] == 5 and e.get('gateway_child') == child
                       and e.get('control') == STATUS_CONTROL
                       and e.get('outcome') == FRAME_SUBMITTED})
    checks.append((f"{instruction}: child.terminal, wave.reconciled, one wave.late_fence "
                   f"DUPLICATE per status request sent for the child (>= 1; "
                   f"{len(requests)} sent, late fences "
                   f"{[(e['seq'], e['detail']) for e in late_fences]}) and parent.terminal "
                   f"{want['parent_reason']} precede the late execution ({seq}, terminal "
                   f"{[(e['seq'], e['detail']) for e in terminal]})",
                   len(late) == 1 and len(terminal) == 1
                   and terminal[0]['detail'] == want['parent_reason']
                   and len(requests) >= 1
                   and [e['detail'] for e in late_fences] == ['DUPLICATE'] * len(requests)
                   and all(len(v) == 1 and v[0] < late[0]['seq'] for v in seq.values())
                   and terminal[0]['seq'] < late[0]['seq']
                   and all(seq['wave.reconciled'][0] < e['seq'] < late[0]['seq']
                           for e in late_fences)))
    timing_checks(want, events, mine, child, requests, checks)
    frames = [e for e in events if e['kind'] == 'gateway.event' and e['event'] == 2
              and e['type'] == EXECUTION_FRAGMENT and e['endpoint'] == want['endpoint']
              and terminal and e['t_ns'] > terminal[0]['t_ns']]
    checks.append((f"{instruction}: one ExecutionFragment frame on endpoint {want['endpoint']} "
                   f'after the parent ended ({len(frames)} found)', len(frames) == 1))
    checks.append((f"{instruction}: two fills recorded ({len(projection['fills'])}); final "
                   f"parent TERMINAL (lifecycle {parent.get('lifecycle')})",
                   len(projection['fills']) == 2 and parent.get('lifecycle') == 'TERMINAL'))
    # The frozen session and the account fence fail readiness from the late group on.
    fenced_readiness_checks(instruction, want['failed_gates'], 'the late group',
                            late[0]['seq'] if len(late) == 1 else None, events, status, checks)
    fenced_refusal_checks(projection, events, results, want['refused'],
                          fenced[0]['seq'] if len(fenced) == 1 else None, checks)


def timing_checks(want, events, mine, child, requests, checks):
    """TIMING PRECONDITION of late-group-within, with the measured margins in its text.

    The bundle cancels the 3-lot offer `cancel_after_offer_ns` after the offers. The
    engine sizes its child to SELL 5 only if it authorized the child before its receiver
    committed that cancel; this margin depends on the host's speed, which no source fact
    bounds. The anchor is explicit: the offers are the channel's market.commit rows the
    engine had applied when it authorized the child, which must share one publisher
    sending time (both offers rest at the same scenario instant); the cancel is the
    channel's commit whose sending time is exactly that anchor plus
    `cancel_after_offer_ns`. If the child was authorized after the cancel, the rows before
    it carry two sending times, no anchor exists and the check fails, naming them. The
    text also reports the venue's trade after the cancel (the next commit on the channel,
    scenario time), the child's send-to-terminal latency and the number of status
    requests, so a FAIL elsewhere in this scenario can be read against the timing that
    produced it.
    """
    commits = [e for e in events if e['kind'] == 'market.commit'
               and e.get('channel') == want['channel'] and 'source_sending_time' in e]
    sent = [e['source_sending_time']['value_ns'] for e in commits]
    authorized = [e for e in mine if e['event'] == 'child.authorized' and e.get('child') == child]
    offers = sorted({value for value, e in zip(sent, commits)
                     if len(authorized) == 1 and e['seq'] < authorized[0]['seq']})
    anchor = offers[0] if len(offers) == 1 else None
    cancel = next((i for i, value in enumerate(sent) if anchor is not None
                   and value - anchor == want['cancel_after_offer_ns']), None)
    ended = [e for e in mine if e['event'] == 'child.terminal' and e.get('child') == child]
    sends = [e for e in events if e['kind'] == 'gateway.event' and e['event'] == 3
             and e.get('gateway_child') == child]

    def seconds(ns):
        """Signed nanoseconds as seconds with millisecond precision, or None."""
        return None if ns is None else f'{ns / 1e9:+.3f} s'

    margin = (commits[cancel]['t_ns'] - authorized[0]['t_ns']
              if cancel is not None and len(authorized) == 1 else None)
    trade = (sent[cancel + 1] - sent[cancel]
             if cancel is not None and cancel + 1 < len(sent) else None)
    latency = ended[0]['t_ns'] - sends[0]['t_ns'] if ended and sends else None
    checks.append((f"TIMING PRECONDITION: child.authorized precedes the channel-"
                   f"{want['channel']} market.commit of the cancel (offers' sending times "
                   f"before authorize {offers}; authorize -> cancel "
                   f"commit {seconds(margin)}; venue trade after the cancel "
                   f"{seconds(trade)} scenario time; send -> child.terminal "
                   f"{seconds(latency)}; status requests {len(requests)})",
                   cancel is not None and len(authorized) == 1
                   and authorized[0]['seq'] < commits[cancel]['seq'] and margin > 0))


def gap_lines(events, kind, owner):
    """Export rows of receiver `owner` from `kind` lines, in export order.

    `market.commit` lines are one row per owner; `readiness.gates` lines carry every
    owner under `markets`, so each yields that owner's row (if listed).
    """
    if kind == 'market.commit':
        return [e for e in events if e['kind'] == kind and e['owner'] == owner]
    return [row for e in events if e['kind'] == kind
            for row in e.get('markets', []) if row['owner'] == owner]


def gap_recorded_checks(events, checks):
    """The DEFINITION_STARTUP_BOUND gap of X.GAP was recorded and exported exactly.

    The first withdrawal of the CL owner carrying the gap reason is the application of
    the packet one past the startup successor bound, its exported gap list is exactly
    the expected single channel-wide entry, no earlier line names a gap, the readiness
    gate exports the same list with the owner unavailable, and the healthy owner never
    exports a gap.
    """
    want, owner = X.GAP['gaps'], X.GAP['owner']
    commits = gap_lines(events, 'market.commit', owner)
    withdrawn = [e for e in commits if e.get('withdrawal_reason') == X.GAP['reason']]
    first = withdrawn[0] if withdrawn else {}
    checks.append((f"gap: owner {owner} withdrawn with reason {X.GAP['reason']} on packet "
                   f"{X.GAP['trigger_packet']} (successor bound {X.GAP['successor_packets']} "
                   f"+ 1; got packet {first.get('packet_sequence')}, "
                   f"{len(withdrawn)} withdrawal line(s))",
                   first.get('packet_sequence') == X.GAP['trigger_packet']))
    checks.append((f"gap: that market.commit exports unrecovered_gaps == {want} "
                   f"(got {first.get('unrecovered_gaps')})",
                   first.get('unrecovered_gaps') == want))
    # No owner-101 line before the withdrawal names any gap: the list is not stale noise.
    before = commits[:commits.index(first)] if first else commits
    checks.append((f'gap: no earlier owner {owner} market.commit lists a gap '
                   f'({sum(bool(e["unrecovered_gaps"]) for e in before)} found)',
                   bool(first) and all(e['unrecovered_gaps'] == [] for e in before)))
    gated = [row for row in gap_lines(events, 'readiness.gates', owner)
             if row['unrecovered_gaps']]
    checks.append((f'gap: a readiness.gates line exports owner {owner} unavailable with '
                   f'unrecovered_gaps == {want} ({len(gated)} line(s))',
                   bool(gated) and all(row['unrecovered_gaps'] == want and
                                       row['available'] is False for row in gated)))
    for healthy in X.GAP['healthy_owners']:
        rows = (gap_lines(events, 'market.commit', healthy) +
                gap_lines(events, 'readiness.gates', healthy))
        checks.append((f'gap: owner {healthy} never exports a gap ({len(rows)} lines)',
                       bool(rows) and all(r['unrecovered_gaps'] == [] for r in rows)))


def watermark(run_dir, channel):
    """The simulator's final published packet sequence of `channel` (post-run, or None)."""
    path = run_dir / 'marketlab.result.json'
    if not path.exists():
        return None
    for row in json.loads(path.read_text()).get('stream_packet_watermarks', []):
        if row['channel_id'] == channel:
            return int(row['last_canonical_sequence'])
    return None


def receiver_recovery_records(run_dir, channel):
    """RECOVERY_REQUEST and RECOVERY_RESULT records of `channel` in the receiver journal.

    `engine/receiver.atjr` (ATJR v2, written by the engine's receiver adapter) stores each
    record as a canonical JSON object (`schema_version` atlas-md-receiver-journal/1).
    This is a byte scan, not a verified ATJR read: every object that starts with
    `{"channel_ids":` is decoded and kept when its schema and channel match. CRC and
    framing are not checked; a record split across fragments would not decode and a
    nested copy would decode twice, so the caller requires exact counts and either
    defect fails its check rather than passing it.

    Returns (requests, attempt results, all results). An attempt result is a
    RECOVERY_RESULT tied to one of the requests by both `attempt_id` and `request_id` and
    not a REJECTED snapshot-candidate refusal: a passively received snapshot candidate
    refused while an ALRC attempt is in flight is journaled under that attempt's id, so
    counting every result would miscount the attempts. `all results` keeps every record
    for the no-installation safety check.
    """
    path = run_dir / 'engine/receiver.atjr'
    if not path.exists():
        return [], [], []
    text = path.read_bytes().decode('latin-1')  # JSON payloads are ASCII; 1:1 byte map
    decoder, found, cursor = json.JSONDecoder(), [], 0
    while (cursor := text.find('{"channel_ids":', cursor)) >= 0:
        try:
            record, end = decoder.raw_decode(text, cursor)
        except ValueError:
            cursor += 1
            continue
        cursor = end
        if record.get('schema_version') == 'atlas-md-receiver-journal/1' and \
                record.get('channel_ids') == [channel]:
            found.append(record)
    requests = [r for r in found if r.get('kind') == 'RECOVERY_REQUEST']
    results = [r for r in found if r.get('kind') == 'RECOVERY_RESULT']
    pairs = {(r.get('data', {}).get('attempt_id'), r.get('data', {}).get('request_id'))
             for r in requests}
    attempts = [r for r in results if r.get('result') != 'REJECTED' and
                (r.get('data', {}).get('attempt_id'), r.get('data', {}).get('request_id'))
                in pairs]
    return requests, attempts, results


def gap_unrecovered_checks(projection, books, events, status, run_dir, checks):
    """Fail-closed handling of a receiver gap no recovery can cover (bundle gap-unrecovered).

    Expected (X.GAP, derived from the bundle and receiver contract): the gap is recorded
    and exported; it is never cleared, so the CL owner never becomes available, the
    engine never reaches RUNNING, the CL book rows carry the gap reason with no level,
    the submission is refused and no parent, job, candidate, order, fill or exposure
    exists. The simulator's result (read after the run) confirms the scenario really
    published past the bound and really published the definitions that were lost.
    """
    owner, want = X.GAP['owner'], X.GAP['gaps']
    gap_recorded_checks(events, checks)
    commits = gap_lines(events, 'market.commit', owner)
    first = next((i for i, e in enumerate(commits) if e['unrecovered_gaps']), None)
    after = commits[first:] if first is not None else []
    checks.append((f'gap: never cleared: every later owner {owner} market.commit still '
                   f'exports {want} and none is available ({len(after)} lines)',
                   bool(after) and all(e['unrecovered_gaps'] == want and
                                       not e.get('available') for e in after)))
    # Why nothing covered it (X.GAP): the receiver's three recovery attempts (fixed policy)
    # all fail, and exhaustion is terminal (owner_runtime.cpp: FAILED, no automatic
    # retry). The owner never commits a generation, so no snapshot loop can anchor.
    reasons = [e.get('withdrawal_reason') for e in after]
    checks.append((f'gap: recovery exhausted after the gap: exactly one RECOVERY_EXHAUSTED '
                   f'withdrawal of owner {owner} follows it ({reasons})',
                   reasons.count('RECOVERY_EXHAUSTED') == 1))
    checks.append((f'gap: owner {owner} never committed a book generation (commits '
                   f'{sorted({e["commits"] for e in commits})})',
                   bool(commits) and all(e['commits'] == 0 for e in commits)))
    final = [row for row in status['gates']['markets'] if row['owner'] == owner]
    checks.append((f"gap: final status gate of owner {owner} still unavailable with {want} "
                   f"(got {final})",
                   len(final) == 1 and final[0]['available'] is False and
                   final[0]['unrecovered_gaps'] == want))
    healthy = [row for row in status['gates']['markets']
               if row['owner'] in X.GAP['healthy_owners']]
    checks.append((f"gap: healthy owner(s) {X.GAP['healthy_owners']} available with no gap "
                   f"in the final status ({healthy})",
                   len(healthy) == len(X.GAP['healthy_owners']) and
                   all(r['available'] and r['unrecovered_gaps'] == [] for r in healthy)))
    attempts = X.GAP['recovery_attempts']
    requests = status.get('receiver', {}).get('recovery_requests', 0)
    checks.append((f'gap: the receiver made exactly {attempts} recovery requests '
                   f'(status counter {requests})', requests == attempts))
    # The engine's own receiver journal records why each attempt failed; the export has
    # no recovery-result line, so the reasons are read from the journal's JSON payloads.
    requested, results, every = receiver_recovery_records(run_dir, owner)
    checks.append((f'receiver journal: no recovery result for channel {owner} installed '
                   f'anything ({len(every)} results, none OK)',
                   not any(r.get('result') == 'OK' for r in every)))
    checks.append((f"gap: receiver journal: {attempts} RECOVERY_REQUEST records for channel "
                   f"{owner}, the first for {X.GAP['reason']} "
                   f"(got {[r.get('reason') for r in requested]})",
                   len(requested) == attempts and bool(requested) and
                   requested[0].get('reason') == X.GAP['reason']))
    checks.append((f"gap: receiver journal: every attempt FAILED "
                   f"{X.GAP['recovery_failure']}, none installed (got "
                   f"{[(r.get('result'), r.get('reason')) for r in results]})",
                   len(results) == attempts and
                   all(r.get('result') == 'FAILED' and
                       r.get('reason') == X.GAP['recovery_failure'] for r in results)))
    # Book rows of the gapped owner, both in the last live status and in the final
    # projection written at stop: exactly one row per instrument the bound configuration
    # assigns to the owner (the gap is channel-wide), each carrying the reason and no level.
    configuration = json.loads((run_dir / 'publisher/configuration.json').read_text())
    scope = sorted(next(c['native']['instrument_ids'] for c in configuration['channels']
                        if c['id'] == owner and 'native' in c))
    for label, rows in (('status', status.get('books', [])), ('final projection', books)):
        mine = [b for b in rows if b['owner'] == owner]
        checks.append((f"gap: the {label} lists one owner {owner} book row per configured "
                       f"instrument ({len(mine)} rows, {len(scope)} configured), each with "
                       f"unrecovered_gap {X.GAP['reason']} and no level",
                       sorted(b['instrument'] for b in mine) == scope and
                       all(b.get('unrecovered_gap') == X.GAP['reason'] and not b['sides']
                           for b in mine)))
    running = [e for e in events if e['kind'] == 'readiness.running' and e.get('running')]
    checks.append((f'gap: the engine never reached RUNNING ({len(running)} running lines)',
                   not running))
    # The refusal code of the submission itself is checked by `evaluate` (spec 'refused').
    checks.append((f"gap: no parent admitted ({len(projection['parents'])} found)",
                   not projection['parents']))
    jobs = [e for e in events if e['kind'] == 'job.dispatched']
    checks.append((f'gap: no planning job dispatched ({len(jobs)} found)', not jobs))
    published = [c for e in events if e['kind'] == 'core.decision'
                 for c in e.get('market', {}).get('candidates', [])]
    checks.append((f"gap: no candidate published ({len(published)} in decisions, "
                   f"{len(projection['candidates'])} in the projection)",
                   not published and not projection['candidates']))
    checks.append((f"gap: no child order ({len(projection['orders'])}) and no execution "
                   f"({len(projection['fills'])})",
                   not projection['orders'] and not projection['fills']))
    wallet_checks(projection, X.account([]), checks)
    published_101 = watermark(run_dir, owner)
    checks.append((f"gap: simulator published > {X.GAP['successor_packets']} CL incremental "
                   f"packets (channel {owner} watermark {published_101})",
                   published_101 is not None and published_101 > X.GAP['successor_packets']))
    definitions = watermark(run_dir, 201)
    checks.append((f'gap: simulator published CL definitions that the FEED fault dropped '
                   f'(channel 201 watermark {definitions})',
                   definitions is not None and definitions >= 1))


# marketlab InputKind (marketlab/include/marketlab/live_kernel.hpp): a gateway frame and a
# scripted scenario event in the simulator's applied-input journal.
SIM_FRAME, SIM_SCENARIO = 2, 6
# LAB v1 gateway frame type of NewOrder: GatewayPayload variant index + 1
# (core/include/atlas/wire/records.hpp; the frame header is u32 length, u16 version, u16 type).
WIRE_NEW_ORDER = 3


def simulator_inputs(run_dir):
    """Applied inputs of the simulator's own journal, in its final owner order.

    `marketlab.journal` (marketlab/src/live_kernel.cpp InputJournal) is a text file: one
    header line, one line per applied input `effective requested handled kind source hex`
    and an `end` footer written only when the run finished cleanly. Returns a list of
    dicts (position, effective simulator time, kind, source, frame type for gateway frames)
    or None if the journal is missing or has no footer. Times are the simulator's own
    clock and are only compared with each other, never with engine times.
    """
    path = run_dir / 'marketlab.journal'
    if not path.exists():
        return None
    lines = path.read_text().splitlines()
    if len(lines) < 2 or not lines[-1].startswith('end '):
        return None
    rows = []
    for position, line in enumerate(lines[1:-1]):
        effective, _requested, _handled, kind, source, payload = line.split(' ')
        frame = bytes.fromhex(payload) if payload != '-' else b''
        rows.append({'position': position, 'effective': int(effective), 'kind': int(kind),
                     'source': int(source),
                     'type': int.from_bytes(frame[6:8], 'little')
                     if int(kind) == SIM_FRAME and len(frame) >= 8 else None})
    return rows


def first_withdrawal(events, owner, after_ns):
    """The first `market.commit` of `owner` at or after `after_ns` that withdraws it."""
    return next((e for e in gap_lines(events, 'market.commit', owner)
                 if e['t_ns'] >= after_ns and e.get('withdrawal_reason')), None)


def gap_post_running_checks(projection, events, status, run_dir, checks):
    """Fail-closed handling of a CL market-data loss that starts after RUNNING.

    Expected (X.GAP_POST_RUNNING, derived from the bundle, the TWAP arithmetic and the
    receiver contract, never from a run):
    (a) the receiver commits the CL owner live through the first fill; exactly one CL
        incremental packet (the offer published inside the loss, the simulator's last on
        that channel) is missing and only the CL snapshot loop advertises it, so the
        owner is withdrawn AUXILIARY_TAIL_EVIDENCE on the snapshot channel, then
        UNREPAIRED_GAP when the A/B repair deadline passes (both paths lost the packet);
        three recovery attempts, all anchored at the last committed cut, are refused
        RECOVERY_CONTRACT_UNAVAILABLE and the episode ends RECOVERY_EXHAUSTED;
    (b) the owner is never available again (final gate INVALID / FAILED); owner 102 is;
    (c) the core withdraws the market: M03 candidates are published while the owner is
        live and never from the withdrawal on, and the first core market decision after
        it lists M03 as invalidated; no planning job, child authorization or gateway
        send/progress/unsent event happens after the withdrawal (exactly one transport
        outcome in the whole run, the first child's, on endpoint 1) although grants keep
        being created, from the second bin boundary on, and are returned unused until the
        stop; the simulator's own journal holds exactly one NewOrder, applied before the
        scripted loss fault;
    (d) only the first slice (2 lots) was dispatched and filled, its wave reconciled
        while the owner was live, and the parent is left unfilled (wallet economics are
        reconciled by `reconcile` from expectations.SCENARIOS).
    The engine-wide live `trading_ready` (false once owner 101 fails) and the owner's
    root cause are asserted for every scenario by `readiness_checks`.
    """
    want = X.GAP_POST_RUNNING
    owner = want['owner']
    running = [e['t_ns'] for e in events if e['kind'] == 'readiness.running' and e.get('running')]
    checks.append((f'gpr: the engine reached RUNNING exactly once ({len(running)} lines)',
                   len(running) == 1))
    began = running[0] if running else None
    withdrawal = first_withdrawal(events, owner, began) if began is not None else None
    w_ns = withdrawal['t_ns'] if withdrawal else None
    published = watermark(run_dir, owner)
    configuration = json.loads((run_dir / 'publisher/configuration.json').read_text())
    snapshot = next(c['native']['snapshot_channel_id'] for c in configuration['channels']
                    if c['id'] == owner and 'native' in c)
    checks.append((f"gpr: the first withdrawal of owner {owner} after RUNNING is "
                   f"{want['detection_reason']} on its snapshot channel {snapshot} (got "
                   f"{withdrawal and (withdrawal.get('withdrawal_reason'), withdrawal.get('channel'))})",
                   bool(withdrawal) and
                   withdrawal['withdrawal_reason'] == want['detection_reason'] and
                   withdrawal['channel'] == snapshot))
    if w_ns is None:
        return
    commits = gap_lines(events, 'market.commit', owner)
    before = [e for e in commits if began <= e['t_ns'] < w_ns]
    checks.append((f'gpr: owner {owner} stayed available from RUNNING until the withdrawal '
                   f'({len(before)} commit lines, none withdrawn)',
                   bool(before) and
                   all(e.get('available') and not e.get('withdrawal_reason') for e in before)))
    # Exactly one packet is missing: the last cut the receiver committed on the owner's own
    # channel is one below the simulator's final packet there (the lost offer).
    cuts = [e['cut']['packet'] for e in commits
            if e.get('cut') and e['cut']['channel'] == owner and e['t_ns'] < w_ns]
    last_cut = max(cuts, default=None)
    checks.append((f'gpr: last committed cut of channel {owner} is packet {last_cut}, exactly '
                   f'one below the simulator\'s last packet {published} (the lost offer)',
                   last_cut is not None and published is not None and last_cut == published - 1))
    # (a)/(b) The exact withdrawal lines of the owner from the gap to the stop, and the
    # owner is never available again.
    after = [e for e in commits if e['t_ns'] >= w_ns]
    reasons = [e.get('withdrawal_reason') for e in after]
    checks.append((f"gpr: owner {owner} withdrawal lines from the gap on are exactly "
                   f"{want['withdrawal_lines']} (got {reasons})",
                   reasons == want['withdrawal_lines']))
    checks.append((f'gpr: owner {owner} never available again after the withdrawal '
                   f'({len(after)} market.commit lines)',
                   bool(after) and not any(e.get('available') for e in after)))
    final = [row for row in status['gates']['markets'] if row['owner'] == owner]
    checks.append((f"gpr: final status gate of owner {owner}: available false, validity "
                   f"{want['final_validity']}, synchronization {want['final_synchronization']}, "
                   f"cut still packet {last_cut} (got {final})",
                   len(final) == 1 and final[0]['available'] is False and
                   final[0]['validity'] == want['final_validity'] and
                   final[0]['synchronization'] == want['final_synchronization'] and
                   (final[0].get('cut') or {}).get('packet') == last_cut))
    healthy = [row for row in status['gates']['markets'] if row['owner'] in want['healthy_owners']]
    checks.append((f"gpr: healthy owner(s) {want['healthy_owners']} still available in the "
                   f"final status ({healthy})",
                   len(healthy) == len(want['healthy_owners']) and
                   all(r['available'] for r in healthy)))
    # (a) Why it failed: the receiver journal's recovery records for the CL channel.
    attempts = want['recovery_attempts']
    requested, results, every = receiver_recovery_records(run_dir, owner)
    checks.append((f'receiver journal: no recovery result for channel {owner} installed '
                   f'anything ({len(every)} results, none OK)',
                   not any(r.get('result') == 'OK' for r in every)))
    request_reasons = [r.get('reason') for r in requested]
    checks.append((f"gpr: receiver journal: RECOVERY_REQUEST reasons for channel {owner} are "
                   f"{want['request_reasons']} (got {request_reasons})",
                   request_reasons == want['request_reasons']))
    anchors = [r.get('data', {}).get('after_cut', {}).get('packet_sequence') for r in requested]
    checks.append((f'gpr: receiver journal: every recovery request is anchored after the last '
                   f'committed cut, packet {last_cut} (got {anchors})',
                   len(anchors) == attempts and all(a == str(last_cut) for a in anchors)))
    outcomes = [(r.get('result'), r.get('reason')) for r in results]
    # Safety: no attempt installed anything, so the owner stayed unavailable to the end.
    checks.append((f'gpr: recovery safety: all {attempts} attempts FAILED, none installed, and '
                   f'owner {owner} never available again (got {outcomes})',
                   len(results) == attempts and
                   all(r.get('result') == 'FAILED' for r in results) and
                   bool(after) and not any(e.get('available') for e in after)))
    # Reason: each attempt was refused for the expected cause (the V1 aggregate). A
    # transport or assembly failure (e.g. CHUNK_CONFLICT from a lost reply frame) is a
    # different defect and fails this check even though the outcome stayed fail-closed.
    checks.append((f"gpr: recovery reason: every attempt FAILED {want['recovery_failure']} "
                   f"(got {outcomes})",
                   len(results) == attempts and
                   all(r.get('reason') == want['recovery_failure'] for r in results)))
    counter = status.get('receiver', {}).get('recovery_requests', 0)
    checks.append((f'gpr: the receiver made exactly {attempts} recovery requests (status '
                   f'counter {counter})', counter == attempts))
    # (d) The pre-loss slice: dispatched, filled and reconciled before the withdrawal.
    parent = parents_by_instruction(projection).get('gpr-1', {})
    pid = parent.get('parent')
    mine = [e for e in events if e['kind'] == 'core.event' and e.get('parent') == pid]
    fills = [e for e in mine if e['event'] == 'child.fill']
    reconciled = [e for e in mine if e['event'] == 'wave.reconciled']
    checks.append((f"gpr: the first slice filled {want['filled_before_loss']} and its wave "
                   f"reconciled before the withdrawal (fills {[e['detail'] for e in fills]})",
                   pid is not None and len(fills) == 1 and len(reconciled) == 1 and
                   fills[0]['detail'] == str(want['filled_before_loss']) and
                   fills[0]['t_ns'] < w_ns and reconciled[0]['t_ns'] < w_ns))
    amounts = grant_amounts(events, pid) if pid else []
    checks.append((f"gpr: only the first release {want['releases'][:1]} of "
                   f"{want['releases']} was dispatched to the planner (got "
                   f"{[str(a) for a in amounts]})",
                   amounts == [Fraction(r) for r in want['releases'][:1]]))
    # (c) The core withdrew the market: candidates exist while live, none afterwards, and
    # its first market decision from the withdrawal on invalidates M03.
    decisions = [e for e in events if e['kind'] == 'core.decision' and 'market' in e]
    # The rows published_candidates(events, M03, RUNNING) yields from decisions before the
    # withdrawal; published_candidates(events, M03, withdrawal) covers the rest.
    live = [c for e in decisions if began <= e['t_ns'] < w_ns
            for c in e['market'].get('candidates', []) if c['target'] == X.CL_M03]
    at_limit = [c for c in live if c['side'] == 'BUY' and c['limit'] == X.price('70')]
    checks.append((f'gpr: M03 BUY candidate at limit 7000 published while owner {owner} was '
                   f'live ({len(live)} M03 rows before the withdrawal, {len(at_limit)} BUY at '
                   f'7000)', bool(at_limit)))
    late_rows = published_candidates(events, X.CL_M03, w_ns)
    checks.append((f'gpr: no M03 candidate published from the withdrawal on '
                   f'({len(late_rows)} found)', not late_rows))
    first_after = next((e for e in decisions if e['t_ns'] >= w_ns), None)
    invalidated = first_after['market'].get('invalidated', []) if first_after else []
    checks.append((f'gpr: the first core market decision from the withdrawal on invalidates '
                   f'M03 ({len(invalidated)} instruments invalidated)',
                   first_after is not None and X.CL_M03 in invalidated))
    # Dispatch stopped: no job, authorization or send after the withdrawal, although
    # grants keep being created (from the second bin boundary on) and expire unused.
    jobs = [e for e in events if e['kind'] == 'job.dispatched' and e['t_ns'] >= w_ns]
    checks.append((f'gpr: no planning job dispatched after the withdrawal ({len(jobs)} found)',
                   not jobs))
    authorized = [e for e in events if e['kind'] == 'core.event'
                  and e['event'] == 'child.authorized']
    late = [e for e in authorized if e['t_ns'] >= w_ns]
    checks.append((f'gpr: exactly one child authorized, before the withdrawal '
                   f'({len(authorized)} authorized, {len(late)} after)',
                   len(authorized) == 1 and not late))
    # ClientEventKind (execution/order_gateway client.hpp): 3 transport outcome, 4 unsent
    # (intent rejected before any operation), 6 progress (partial transmission).
    outcomes_all = [e for e in events if e['kind'] == 'gateway.event' and e['event'] == 3]
    checks.append((f'gpr: exactly one gateway transport outcome in the whole run, on endpoint '
                   f'1, before the withdrawal (got '
                   f'{[(e["endpoint"], e["t_ns"] < w_ns) for e in outcomes_all]})',
                   len(outcomes_all) == 1 and outcomes_all[0]['endpoint'] == 1 and
                   outcomes_all[0]['t_ns'] < w_ns))
    late_io = [e for e in events if e['kind'] == 'gateway.event' and e['event'] in (3, 4, 6)
               and e['t_ns'] >= w_ns]
    checks.append((f'gpr: no gateway transport outcome, unsent or progress event after the '
                   f'withdrawal ({[e["event"] for e in late_io]})', not late_io))
    # The export carries no grant amount or bin index, so the bins are not proven one by
    # one. What is exported: the initial grant (consumed by the first slice), then no grant
    # until the second bin opens, then a grant re-created after every expiry until the
    # stop, each returned unused. The withdrawal must precede that second-bin grant.
    grants = [e for e in mine if e['event'] == 'grant.created']
    second = grants[1]['t_ns'] if len(grants) > 1 else None
    submitted = [e['t_ns'] for e in events
                 if e['kind'] == 'command.submit' and e['instruction'] == 'gpr-1']
    stopped = [e['t_ns'] for e in events if e['kind'] == 'run.stop']
    bin_ns = want['bin_seconds'] * 1_000_000_000
    last_bin = (len(want['releases']) - 1) * bin_ns
    checks.append((f'gpr: the withdrawal precedes the first grant created after the initial '
                   f'one (the second bin) and the run outlasted the last bin (submit + '
                   f'{last_bin} ns)',
                   second is not None and w_ns < second and len(submitted) == 1 and
                   len(stopped) == 1 and stopped[0] > submitted[0] + last_bin))
    created = [e for e in mine if e['event'] == 'grant.created' and e['t_ns'] >= w_ns]
    returned = [e for e in mine if e['event'] == 'grant.returned' and e['t_ns'] >= w_ns]
    checks.append((f"gpr: grants kept being re-created after the withdrawal and every one was "
                   f"returned unused (EXPIRED, or SHUTDOWN at stop; {len(created)} created, "
                   f"{len(returned)} returned {sorted({e['detail'] for e in returned})})",
                   bool(created) and len(returned) == len(created) and
                   {e['detail'] for e in returned} <= {'EXPIRED', 'SHUTDOWN'}))
    remaining = Fraction(parent.get('target', 0)) - Fraction(parent.get('historical', 0))
    checks.append((f"gpr: parent left unfilled: target {want['target']}, historical/confirmed "
                   f"{want['filled_before_loss']}, {remaining} lots never executed, not "
                   f"terminal (lifecycle {parent.get('lifecycle')}, outcome "
                   f"{parent.get('outcome')})",
                   pid is not None and Fraction(parent['target']) == want['target'] and
                   Fraction(parent['historical']) == want['filled_before_loss'] and
                   Fraction(parent['confirmed']) == want['filled_before_loss'] and
                   parent.get('lifecycle') != 'TERMINAL' and parent.get('outcome') is None))
    # The simulator's own record: exactly one NewOrder frame, on endpoint 1, applied before
    # the scripted loss fault (simulator order and simulator clock), none after it.
    inputs = simulator_inputs(run_dir)
    scenario = json.loads(next((run_dir / 'publisher/scenarios').glob('*.json')).read_text())
    loss = [k for k, e in enumerate(scenario['events'])
            if e['type'] == 'FAULT' and e['loss_bp'] == '10000']
    checks.append(('gpr: simulator journal complete (footer present) and the bundle has '
                   f'exactly one loss fault ({loss})', inputs is not None and len(loss) == 1))
    if inputs is None or len(loss) != 1:
        return
    fault = [r for r in inputs if r['kind'] == SIM_SCENARIO and r['source'] == loss[0]]
    orders = [r for r in inputs if r['kind'] == SIM_FRAME and r['type'] == WIRE_NEW_ORDER]
    checks.append((f'gpr: simulator applied the loss fault once and exactly one NewOrder, '
                   f'on endpoint 1, before it ({len(fault)} fault, '
                   f'{[(o["source"], o["position"]) for o in orders]} orders)',
                   len(fault) == 1 and len(orders) == 1 and orders[0]['source'] == 1 and
                   orders[0]['position'] < fault[0]['position'] and
                   orders[0]['effective'] < fault[0]['effective']))


# Longest gap between the last pre-RUNNING readiness line and the stop flush for which a
# missing healthy RUNNING line is explained by the host's 250 ms post-RUNNING spacing.
READINESS_COALESCE_NS = 500_000_000


def readiness_checks(spec, final, events, status, checks):
    """Engine-wide readiness truthfulness, checked in every scenario from saved files.

    Expected (from the scenario definition, not from engine output): a scenario that
    reaches RUNNING (`ready`, default True) records exactly one `readiness.running`, and
    its first post-RUNNING `readiness.gates` line is healthy (RUNNING requires every gate
    to hold). `trading_ready` is live: at the final status it must equal `final_ready`
    (default: `ready`), and a scenario that loses an owner after RUNNING must also record
    that degradation as a post-RUNNING line naming exactly the `final_down` owners, with
    each owner's root `cause` (and, where pinned, latest `withdrawal` and worst state).
    Every line and the final status must be self-consistent: trading_ready is true exactly
    when RUNNING was reached and `failed_gates` is empty, and the failed owners are exactly
    the unavailable market rows. The run's last line is the stop flush (lifecycle no longer
    RUNNING, `lifecycle` among the failed gates), and projection.json carries one final
    market row per owner whose `withdrawal`/`cause` are null exactly when it is available.
    """
    lines = [e for e in events if e['kind'] == 'readiness.gates']
    running = [e for e in events if e['kind'] == 'readiness.running' and e.get('running')]
    gates = status.get('gates', {})

    def consistent(row):
        """trading_ready and the failed-owner lists agree with the row's own gates."""
        down = sorted(m['owner'] for m in row.get('markets', []) if not m['available'])
        named = sorted(int(g.split(':')[1]) for g in row.get('failed_gates', [])
                       if g.startswith('owner:'))
        return (row.get('trading_ready') == (bool(row.get('reached_running')) and
                                             not row.get('failed_gates'))
                and sorted(row.get('failed_required_owners', [])) == down == named)

    checks.append((f'readiness: all {len(lines)} readiness.gates lines and the final status '
                   'are self-consistent (trading_ready iff reached_running and no failed '
                   'gate; failed owners = unavailable rows)',
                   bool(lines) and all(consistent(r) for r in lines + [gates])))
    want_ready = spec.get('ready', True)
    if want_ready:
        start = running[0]['seq'] if running else None
        before = [r for r in lines if start is not None and r['seq'] < start]
        after = [r for r in lines if start is not None and r['seq'] > start]
        first = after[0] if after else {}
        healthy = (first.get('reached_running') is True and first.get('trading_ready') is True
                   and first.get('failed_gates') == [])
        # Post-RUNNING lines are spaced kPostRunningSpacingNs (250 ms) from the previous
        # line, which is written just before RUNNING, so the healthy RUNNING state is
        # deferred; a run stopped inside that window coalesces it into the stop flush. That
        # is accepted only when the flush is the sole post-RUNNING line, comes within 500 ms
        # of the last pre-RUNNING line (the window plus check-cadence jitter under
        # emulation) and shows no gate failing except `lifecycle`; a longer RUNNING phase
        # must still show its healthy line.
        coalesced = (len(after) == 1 and bool(before) and
                     first.get('reached_running') is True and
                     first.get('lifecycle') != 'RUNNING' and
                     first.get('failed_gates') == ['lifecycle'] and
                     first['t_ns'] - before[-1]['t_ns'] < READINESS_COALESCE_NS)
        checks.append((f'readiness: exactly one readiness.running (got {len(running)}); the '
                       f'first line after it is healthy (ready {first.get("trading_ready")}, '
                       f'failed {first.get("failed_gates")}'
                       f'{", coalesced into the stop flush" if coalesced else ""})',
                       len(running) == 1 and (healthy or coalesced)
                       and not any(r.get('reached_running') for r in before)))
    else:
        checks.append(('readiness: never RUNNING (no readiness.running, no line with '
                       'reached_running)',
                       not running and not any(r.get('reached_running') for r in lines)))
    final_ready = spec.get('final_ready', want_ready)
    checks.append((f'readiness: final status trading_ready {gates.get("trading_ready")} '
                   f'(want {final_ready}), reached_running {gates.get("reached_running")} '
                   f'(want {want_ready})',
                   gates.get('trading_ready') is final_ready and
                   gates.get('reached_running') is want_ready))
    down = spec.get('final_down', {})
    if want_ready and down:
        want_gates = [f'owner:{owner}' for owner in sorted(down)]
        degraded = [r for r in lines if r.get('lifecycle') == 'RUNNING' and
                    r.get('reached_running') and r.get('trading_ready') is False]
        checks.append((f'readiness: degradation after RUNNING exported as a readiness.gates '
                       f'line with failed_gates {want_gates} '
                       f'(got {[r["failed_gates"] for r in degraded]})',
                       bool(degraded) and degraded[0]['failed_gates'] == want_gates and
                       gates.get('failed_gates') == want_gates))
        rows = {m['owner']: m for m in gates.get('markets', [])}
        for owner, want in sorted(down.items()):
            row = rows.get(owner, {})
            got = {'cause': (row.get('cause') or {}).get('reason'),
                   'withdrawal': (row.get('withdrawal') or {}).get('reason'),
                   'worst': row.get('worst_synchronization_state')}
            checks.append((f'readiness: owner {owner} final cause/withdrawal/worst {got} '
                           f'match {want}',
                           row.get('available') is False and
                           all(got[k] == v for k, v in want.items())))
    last = lines[-1] if lines else {}
    stop = next((e['seq'] for e in events if e['kind'] == 'run.stop'), None)
    checks.append((f'readiness: last readiness.gates line is the stop flush (lifecycle '
                   f'{last.get("lifecycle")}, failed {last.get("failed_gates")})',
                   bool(last) and last.get('lifecycle') != 'RUNNING' and
                   'lifecycle' in last.get('failed_gates', []) and
                   stop is not None and last['seq'] < stop))
    markets = final.get('markets', [])
    owners = sorted(m['owner'] for m in gates.get('markets', []))
    checks.append((f'readiness: projection.json markets has one row per owner {owners}; '
                   'withdrawal and cause are null exactly when available',
                   sorted(m['owner'] for m in markets) == owners and
                   all(m['available'] == (m.get('withdrawal') is None) ==
                       (m.get('cause') is None) for m in markets)))
    # Book rows repeat their owner's withdrawal and cause, in status and in projection.json.
    for label, books, rows in (('status', status.get('books', []), gates.get('markets', [])),
                               ('projection.json', final.get('books', []), markets)):
        by_owner = {m['owner']: m for m in rows}
        checks.append((f'readiness: {label} book rows ({len(books)}) carry their owner\'s '
                       'withdrawal and cause',
                       all('cause' in b and b['owner'] in by_owner and
                           b.get('cause') == by_owner[b['owner']].get('cause') and
                           b.get('withdrawal') == by_owner[b['owner']].get('withdrawal')
                           for b in books)))


def receiver_integrity_checks(spec, status, run_dir, checks):
    """Receiver I/O integrity, checked in every scenario from saved files.

    Expected: no scenario injects a receiver-side fault; the FEED faults some bundles use
    are simulator-side drops the receiver sees as sequence gaps. So the engine's own
    ingest must be clean in every run: no payload unreadable from the descriptor pool
    (`unreadable`, `unreadable_recovery`), no refused handle release (`unreleased`) and no
    ingress loss latch (`ingress_faults`). Receiver I/O faults (`io_faults`, which also
    carry SLOT_LEAKED, INGRESS_FULL and the drain/seal faults) must be absent, except in
    a scenario whose spec names `recovery_channels`: there a recovery attempt may end on
    the ALRC transport deadline or a closed connection, recorded as CONNECT_FAILED on that
    owner's channel, and nothing else is allowed. The stop must seal the receiver capture
    (`receiver_seal.success`) and the core journal (`core_journal.ok`). A leaked slot or a
    lost payload would otherwise pass silently whenever it did not also break readiness.
    """
    receiver = status.get('receiver', {})
    counters = {key: receiver.get(key) for key in
                ('unreadable', 'unreadable_recovery', 'unreleased', 'ingress_faults')}
    checks.append((f'receiver: clean ingest {counters}',
                   all(value == 0 for value in counters.values())))
    # Owner ids are their incremental channel ids, which is what a recovery fault carries.
    allowed = set(spec.get('recovery_channels', ()))
    run = json.loads((run_dir / 'engine/run.json').read_text())
    seal = run.get('receiver_seal', {})
    # The live status (last poll) and the stop seal (the whole run, after the reactor
    # sealed) carry the same fault fields; both must hold the same rule.
    for label, block in (('status', receiver), ('stop seal', seal)):
        io_fault_checks(label, block, allowed, checks)
    release_deferral_check(receiver, seal, checks)
    checks.append((f"receiver: capture sealed (success {seal.get('success')}, reason "
                   f"{seal.get('reason')}) and core journal ok "
                   f"({run.get('core_journal', {}).get('ok')})",
                   seal.get('success') is True and
                   run.get('core_journal', {}).get('ok') is True))


def release_deferral_check(receiver, seal, checks):
    """Core pool releases deferred under contention (T10o) are exported consistently.

    Expected: the status block carries `releases_deferred` (every deferral so far) and
    `releases_pending` (those not yet completed) as non-negative integers with pending no
    larger than deferred, and the stop seal carries the whole run's `releases_deferred`,
    which cannot be smaller than the count at the last status poll. A nonzero count is
    healthy (the release completed later); one that never completed is a SLOT_LEAKED
    fault, which io_fault_checks rejects. Pending is not required to be 0 in the status
    poll: a contended release can legitimately be queued at that instant.
    """
    deferred, pending = receiver.get('releases_deferred'), receiver.get('releases_pending')
    sealed = seal.get('releases_deferred')
    counts = (deferred, pending, sealed)
    checks.append((f'receiver: release deferral exported (status deferred {deferred}, '
                   f'pending {pending}; seal deferred {sealed})',
                   all(isinstance(value, int) and not isinstance(value, bool) and value >= 0
                       for value in counts) and
                   pending <= deferred <= sealed))


def io_fault_checks(label, block, allowed, checks):
    """One receiver fault block (`io_fault_count`, `io_fault_counts`, first 16 `io_faults`).

    Expected: the per-error counts sum to the exact total; every error other than
    CONNECT_FAILED counts zero; CONNECT_FAILED is allowed only when the scenario names
    `recovery_channels`, and then every listed row is CONNECT_FAILED on one of them. The
    total must fit in the 16 listed rows, so no fault goes unchecked (a recovery scenario
    makes at most a handful of attempts).
    """
    total = block.get('io_fault_count')
    counts = block.get('io_fault_counts')
    rows = block.get('io_faults')
    unexpected = [f for f in rows or []
                  if not (f.get('error') == 'CONNECT_FAILED' and f.get('channel') in allowed)]
    other = {k: v for k, v in (counts or {}).items()
             if v and not (k == 'CONNECT_FAILED' and allowed)}
    checks.append((f'receiver: no unexpected I/O fault in {label} (count {total}, counts '
                   f'nonzero {other or {}}, recovery-transport channels allowed '
                   f'{sorted(allowed)}, unexpected rows {unexpected})',
                   isinstance(counts, dict) and isinstance(rows, list) and
                   total == sum(counts.values()) == len(rows) and not other
                   and not unexpected))


def simulator_checks(name, run_dir, checks):
    """Compare the simulator's own run result (read after the run) with expectations."""
    path = run_dir / 'marketlab.result.json'
    checks.append(('simulator wrote its run result', path.exists()))
    if not path.exists():
        return
    result = json.loads(path.read_text())
    # v2:RunResult: lifecycle SEALED requires a sealed run with no undelivered reports and
    # no failed/pending publication (marketlab/src/live_exchange.cpp).
    checks.append((f"simulator run sealed (lifecycle {result.get('lifecycle')}, "
                   f"reasons {result.get('quality_reasons')})",
                   result.get('lifecycle') == 'SEALED'))


def main():
    """Run one scenario end to end and write checks.json; exit 0 only if all pass."""
    table = scenarios()
    parser = argparse.ArgumentParser()
    parser.add_argument('--build', default='build/linux-debug')
    parser.add_argument('--run-dir', required=True)
    parser.add_argument('--scenario', default='first-trade', choices=sorted(table))
    parser.add_argument('--planner', choices=('direct', 'denomination'), default=None)
    parser.add_argument('--bundle', help='override the scenario bundle directory')
    parser.add_argument('--recheck', action='store_true',
                        help='only re-evaluate the checks of an existing --run-dir')
    args = parser.parse_args()
    if args.recheck:
        return recheck(args.scenario, Path(args.run_dir).resolve())
    spec = table[args.scenario]
    planner = args.planner or spec.get('planner', 'direct')
    bundle_dir = (Path(args.bundle).resolve() if args.bundle else
                  BUNDLES / spec['bundle'] if spec['bundle'] else PUBLISHER)
    build = (ROOT / args.build).resolve()
    engine, marketlab = build / 'engine/atlas-engine', build / 'marketlab/atlas-marketlab'
    run_dir = Path(args.run_dir).resolve()
    run_dir.mkdir(parents=True, exist_ok=True)

    companion = bind_companion(engine, run_dir, bundle_dir)
    config = TEMPLATE.read_text().replace('@SHARED_BUNDLE@', str(companion / 'bundle.json'))
    config = config.replace('@RECEIVER_BINDING@', str(companion / 'receiver-binding.json'))
    # The template's planner is replaced by the selected one (same closed schema).
    document = json.loads(config)
    document['planner'] = planner
    config = json.dumps(document, indent=2)
    (run_dir / 'engine.json').write_text(config)
    (run_dir / 'scenario.json').write_text(json.dumps(
        {'scenario': args.scenario, 'bundle': str(bundle_dir.relative_to(ROOT))
         if bundle_dir.is_relative_to(ROOT) else str(bundle_dir), 'planner': planner,
         'bundle_root': json.loads((bundle_dir / 'bundle.json').read_text())['root']},
        indent=2))

    log('starting engine')
    engine_out = open(run_dir / 'engine.stdout.jsonl', 'w')
    engine_err = open(run_dir / 'engine.stderr.log', 'w')
    proc = subprocess.Popen([str(engine), '--config', str(run_dir / 'engine.json'),
                             '--run-dir', str(run_dir / 'engine')],
                            stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=engine_err,
                            text=True, bufsize=1)
    replies = Lines(proc.stdout, engine_out)
    if not replies.until(lambda l: 'engine.started' in l, 60):
        raise SystemExit('engine did not start; see engine.stderr.log')

    def send(command, timeout=90):
        """Send one command and return its JSON reply."""
        log('> ' + command)
        proc.stdin.write(command + '\n')
        proc.stdin.flush()
        line = replies.until(lambda l: '"command":' in l and l.lstrip().startswith('{'), timeout)
        if line is None:
            raise SystemExit('no reply to ' + command)
        reply = json.loads(line)
        log('< ' + json.dumps({k: v for k, v in reply.items() if k not in ('status', 'gates')})[:400])
        return reply

    def wait_for(predicate, timeout):
        """Poll `status` until the engine-received state satisfies `predicate`."""
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            status = send('status')['status']
            if predicate(status):
                return True
            send('sleep 0.25')
        return False

    results, checks = {}, []
    for command in spec['before']:
        results[command] = send(command)

    log('starting simulator')
    sim_out = open(run_dir / 'marketlab.stdout.log', 'w')
    # A scenario that must prove a scripted simulator fault was dispatched asks for the
    # simulator's hidden truth log; it is written for the run record and read only after
    # the run.
    truth = ['--truth', str(run_dir / SIM_TRUTH)] if spec.get('truth') else []
    sim = subprocess.Popen([str(marketlab), '--bundle', str(bundle_dir / 'bundle.json'),
                            '--port-offset', '0', '--journal', str(run_dir / 'marketlab.journal'),
                            '--result', str(run_dir / 'marketlab.result.json')] + truth,
                           stdout=subprocess.PIPE, stderr=open(run_dir / 'marketlab.stderr.log', 'w'),
                           text=True)
    if not Lines(sim.stdout, sim_out).until(lambda l: 'atlas-marketlab ready:' in l, 60):
        raise SystemExit('simulator not ready; see marketlab.stderr.log')

    try:
        send('connect')
        ready_timeout = spec.get('ready_timeout', 90)
        ready = send(f'wait-ready {ready_timeout}', timeout=ready_timeout + 30)
        if spec.get('ready', True):
            checks.append(('engine reached RUNNING through its readiness gates', ready['ok']))
        else:
            # A scenario whose market data must keep the engine closed (gap-unrecovered).
            checks.append((f'engine did NOT reach RUNNING within {ready_timeout} s '
                           f'(wait-ready ok={ready["ok"]})', ready['ok'] is False))
        for step in spec['after']:
            if isinstance(step, tuple):
                _, predicate, timeout = step
                ok = wait_for(predicate, timeout)
                checks.append((f'await: {predicate.label}', ok))
                continue
            results[step] = send(step, timeout=120)
        status = send('status')['status']
        (run_dir / 'status.json').write_text(json.dumps(status, indent=2))
        summary = send(f"stop {spec.get('drain', 10)}", timeout=120)['summary']
    finally:
        proc.stdin.close()
        try:
            proc.wait(timeout=60)
        except subprocess.TimeoutExpired:
            proc.kill()
        sim.send_signal(signal.SIGINT)
        try:
            sim.wait(timeout=60)
        except subprocess.TimeoutExpired:
            sim.kill()

    (run_dir / 'replies.json').write_text(json.dumps(
        {'live_checks': [{'check': c, 'ok': bool(ok)} for c, ok in checks],
         'replies': results, 'summary': summary}, indent=2))
    return evaluate(args.scenario, spec, run_dir, bundle_dir, planner, results, status,
                    summary, checks, engine=engine)


def replay_checks(engine, run_dir, prior=None):
    """Replay the run's core journal through the real reducers (atlas-engine --replay).

    Uses the binary that recorded the run (its receiver companion names that binary, so
    any other build is refused). Passes only on exit 0 with `verified` and
    `digest_match` true; returns (checks, facts) where facts is the replay's JSON report
    or the reason it could not run. The run directory is only read. Without a binary
    (`--recheck`) the original run's saved report, if any, is re-judged and labelled as
    not rerun: a recorded replay that failed or timed out (no exit status), or one made
    over a journal whose SHA-256 no longer matches the run's core.atjr, stays a failure.
    """
    if engine is None:
        if not prior or prior.get('verdict') == 'NOT_RUN':
            return [], {'verdict': 'NOT_RUN', 'detail': 'recheck has no engine binary'}
        journal = run_dir / 'engine/core.atjr'
        current = (hashlib.sha256(journal.read_bytes()).hexdigest()
                   if journal.exists() else None)
        same = prior.get('journal', {}).get('sha256') == current
        ok = (same and prior.get('exit') == 0 and prior.get('verified') is True
              and prior.get('digest_match') is True)
        return [(f"replay: original run's core journal replay (not rerun by --recheck) "
                 f"verdict {prior.get('verdict')}, exit {prior.get('exit')}, journal "
                 f"{'unchanged' if same else 'CHANGED or missing'}", ok)], \
            dict(prior, source='original run (not rerun)')
    command = [str(engine), '--replay', '--config', str(run_dir / 'engine.json'),
               '--journal', str(run_dir / 'engine/core.atjr')]
    try:
        done = subprocess.run(command, capture_output=True, text=True, timeout=900)
    except subprocess.TimeoutExpired:
        return [('replay: atlas-engine --replay finished within 900 s', False)], \
            {'verdict': 'TIMEOUT'}
    try:
        report = json.loads(done.stdout.strip().splitlines()[-1])
    except (ValueError, IndexError):
        report = {'verdict': 'NO_REPORT', 'stderr': done.stderr[-2000:]}
    report['exit'] = done.returncode
    ok = (done.returncode == 0 and report.get('verified') is True
          and report.get('digest_match') is True)
    replay = report.get('replay', {})
    return [(f"replay: core journal replays VERIFIED through the real reducers (exit "
             f"{done.returncode}, verdict {report.get('verdict')}, applied "
             f"{replay.get('applied')}, mismatches {replay.get('mismatch_count')}, "
             f"digest_match {report.get('digest_match')})", ok)], report


def evaluate(name, spec, run_dir, bundle_dir, planner, results, status, summary, checks,
             engine=None, prior_replay=None):
    """Post-run checks over the saved artifacts; writes checks.json, returns exit status.

    `checks` arrives holding the live-only checks (readiness, awaits); everything added
    here is recomputed purely from files in `run_dir`, so `--recheck` reproduces it.
    """
    final = json.loads((run_dir / 'engine/projection.json').read_text())
    projection = final['projection']
    events = [json.loads(l) for l in (run_dir / 'engine/events.jsonl').read_text().splitlines()]
    checks.append(('export sequence is gap-free',
                   [e['seq'] for e in events] == list(range(1, len(events) + 1))))
    checks.append(('every export line carries clock scope',
                   all(e['clock']['id'] == 3 and e['clock']['domain'] == 'LOCAL_MONOTONIC'
                       for e in events)))
    checks.append(('no reservation left live',
                   all(r['status'] != 1 for r in projection['reservations'])))
    refused = spec.get('refused', {})
    for command, reply in results.items():
        if command in refused:
            # A submission the scenario requires the engine itself to refuse, with a code.
            checks.append((f"{command.split()[1]} refused {refused[command]} "
                           f"(got ok={reply.get('ok')} {reply.get('code')})",
                           reply.get('ok') is False and reply.get('code') == refused[command]))
        elif command.startswith('submit ') and command not in spec['before']:
            checks.append((f"{command.split()[1]} accepted by the core ({reply.get('code')})",
                           bool(reply.get('ok'))))
    if name in X.SCENARIOS:
        reconcile(name, projection, events, checks)
    if name == 'refusal':
        refusal_checks(projection, events, results, checks)
    if name == 'equity-route':
        checks.append(('both gateway sessions READY_NEW and core-ready',
                       len(status['gates']['sessions']) == 2 and
                       all(s['gateway'] == 'READY_NEW' and s['core_ready']
                           for s in status['gates']['sessions'])))
        checks.append(('no equity order without an equity candidate',
                       not projection['orders']))
        checks.append(('ES parent ended terminal after cancel',
                       results['wait-terminal eq-1 20']['ok']))
    if name == 'fence-uncovered':
        fence_checks(projection, events, results, checks)
    if name == 'fence-missing':
        fence_missing_checks(projection, events, results, checks)
        truth_fault_checks(run_dir, X.FENCE_MISSING['faults'], checks)
    if name == 'late-group':
        late_group_checks(projection, events, results, status, checks)
        truth_fault_checks(run_dir, X.LATE_GROUP['faults'], checks)
    if name == 'late-group-within':
        late_group_within_checks(projection, events, results, status, checks)
        truth_fault_checks(run_dir, X.LATE_GROUP_WITHIN['faults'], checks)
    if name == 'gap-unrecovered':
        gap_unrecovered_checks(projection, final.get('books', []), events, status,
                               run_dir, checks)
    if name == 'gap-post-running':
        gap_post_running_checks(projection, events, status, run_dir, checks)
    readiness_checks(spec, final, events, status, checks)
    receiver_integrity_checks(spec, status, run_dir, checks)
    simulator_checks(name, run_dir, checks)
    lifecycle = spec.get('core_lifecycle', 'SEALED')
    checks.append((f"engine stop left the core {lifecycle} (got {summary.get('core_lifecycle')})",
                   summary.get('core_lifecycle') == lifecycle))
    # Core journal (ATJR v6) integrity and agreement with the export (independent reader),
    # then a reducer replay with the recording binary.
    journal, journal_facts = J.check_run(run_dir)
    checks.extend(journal)
    replay, journal_facts['replay'] = replay_checks(engine, run_dir, prior_replay)
    checks.extend(replay)
    # What the engine itself could see: receiver book rows, the plant's copies/gates and
    # any receiver-gap quarantine, recorded either way for diagnosis.
    diagnostics = {
        'receiver_books': status.get('books', []),
        'ticker_inputs': [t for t in status.get('ticker_inputs', [])
                          if t['levels'] != [0, 0, 0, 0] or t['gate']],
        'quarantined': status.get('quarantined', []),
        'quarantine_events': [e for e in events if e['kind'] == 'candidate.quarantine'],
        'candidates': projection['candidates'],
    }
    report = {'scenario': name, 'bundle': str(bundle_dir), 'planner': planner,
              'checks': [{'check': c, 'ok': bool(ok)} for c, ok in checks],
              'passed': all(ok for _, ok in checks), 'summary': summary,
              'journal': journal_facts, 'diagnostics': diagnostics}
    (run_dir / 'checks.json').write_text(json.dumps(report, indent=2))
    for check, ok in checks:
        print(('PASS ' if ok else 'FAIL ') + check)
    return 0 if all(ok for _, ok in checks) else 1


def recheck(name, run_dir):
    """Re-evaluate a finished run directory from its saved artifacts (no processes)."""
    spec = scenarios()[name]
    saved = json.loads((run_dir / 'replies.json').read_text())
    meta = json.loads((run_dir / 'scenario.json').read_text())
    status = json.loads((run_dir / 'status.json').read_text())
    checks = [(c['check'], c['ok']) for c in saved['live_checks']]
    previous = run_dir / 'checks.json'
    prior = (json.loads(previous.read_text()).get('journal', {}).get('replay')
             if previous.exists() else None)
    return evaluate(name, spec, run_dir, Path(meta['bundle']), meta['planner'],
                    saved['replies'], status, saved['summary'], checks, prior_replay=prior)


if __name__ == '__main__':
    sys.exit(main())
