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
            refused={'submit gap-1 BUY LAB:CL:M03 1 immediate 4': 'RUN_NOT_RUNNING'},
            after=[await_(owner_gap(X.GAP['owner'], X.GAP['reason'])),
                   'submit gap-1 BUY LAB:CL:M03 1 immediate 4', 'sleep 5']),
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
    """
    path = run_dir / 'engine/receiver.atjr'
    if not path.exists():
        return [], []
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
    return ([r for r in found if r.get('kind') == 'RECOVERY_REQUEST'],
            [r for r in found if r.get('kind') == 'RECOVERY_RESULT'])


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
    requested, results = receiver_recovery_records(run_dir, owner)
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
    sim = subprocess.Popen([str(marketlab), '--bundle', str(bundle_dir / 'bundle.json'),
                            '--port-offset', '0', '--journal', str(run_dir / 'marketlab.journal'),
                            '--result', str(run_dir / 'marketlab.result.json')],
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
    if name == 'gap-unrecovered':
        gap_unrecovered_checks(projection, final.get('books', []), events, status,
                               run_dir, checks)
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
