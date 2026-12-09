#!/usr/bin/env python3
"""AtlasRoute engine demo: one real run of atlas-engine against atlas-marketlab.

Purpose
    Drive the actual engine (receiver, ticker plant, core, ledger adapter, gateway client,
    planner worker) against the actual LAB simulator on loopback, save every artifact in
    one run directory, and check the run's own evidence:

    1. Bind a private copy of the committed v2 publisher companion to the engine binary
       under test (measured `--identity`, the same rebinding tools/test_receiver_live.py
       performs) and select the engine-side startup policy FROM_PACKET_ONE, which anchors
       the receiver at packet 1 of each stream. The engine therefore binds its market
       sockets BEFORE the publisher starts; nothing about the simulator changes.
    2. Write the engine configuration from engine.template.json.
    3. Start atlas-engine (commands on stdin), then atlas-marketlab, then send: connect,
       wait-ready, the scenario's submissions, wait-terminal, status, stop.
    4. Check: the engine reached RUNNING through its own readiness gates; each submitted
       parent reached a terminal outcome; for every FILLED parent the ledger position of
       its instrument equals the parent's confirmed progress and the sum of its children's
       historical fills; the wallet fee total equals the sum of child cumulative fees; no
       reservation is still live; the export contains the gateway reports and core fills.

    The simulator's hidden state is never read: only its stdout readiness banner, and its
    run result/journal are saved as artifacts beside the engine's.

Usage
    run_demo.py --build build/linux-debug --run-dir runs/demo-1
                [--scenario first-trade|refusal|equity-route] [--planner direct|denomination]

Scenarios (built in)
    first-trade : one immediate BUY of 1 LAB:CL:M03 on endpoint 1 (the bound scenario rests
                  5 lots offered at 70 on M03 from time zero; the background is off in v2).
    refusal     : a BUY submitted before readiness (refused: RUN_NOT_RUNNING), then a
                  price guard below any executable ask: no order may be created, and the
                  parent is cancelled and must end terminal.
    equity-route: an ES parent admitted and routed to the second gateway session
                  (endpoint 2); with no equity ticker it must create no order, and it is
                  cancelled to a terminal state.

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
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
PUBLISHER = ROOT / 'scenarios/catalog-contract-v2/publisher'
TEMPLATE = Path(__file__).resolve().parent / 'engine.template.json'
# LAB:CL:M03, the instrument the bound scenario rests liquidity on at time zero.
M03 = '01000000000000000300000000000000'


def compact(value):
    """Serialize JSON exactly as the companion fixtures are written."""
    return json.dumps(value, sort_keys=True, ensure_ascii=False, separators=(',', ':')).encode()


def log(message):
    """Progress marker on stderr (a stalled run shows how far it got)."""
    print('[demo] ' + message, file=sys.stderr, flush=True)


def bind_companion(engine, run_dir):
    """Copy the publisher companion and bind it to this engine binary (FROM_PACKET_ONE)."""
    identity = json.loads(subprocess.run([str(engine), '--identity'], capture_output=True,
                                         text=True, check=True, timeout=60).stdout)
    binary, build = identity['receiver_binary_sha256'], identity['receiver_build_sha256']
    copy = run_dir / 'publisher'
    if copy.exists():
        shutil.rmtree(copy)
    shutil.copytree(PUBLISHER, copy)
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


def scenario_commands(name):
    """(before_connect, after_ready) command lists of a built-in scenario."""
    if name == 'first-trade':
        return [], ['submit ft-1 BUY LAB:CL:M03 1 immediate 4', 'wait-terminal ft-1 30']
    if name == 'refusal':
        return (['submit early-1 BUY LAB:CL:M03 1 immediate 4'],
                # A guard far below any executable ask: the core must refuse every wave.
                # The parent's deadline is max(2 x duration, 60 s), so it is cancelled
                # after a few grant cycles and must end terminal with no order.
                ['submit guard-1 BUY LAB:CL:M03 1 immediate 2 -9999', 'sleep 3',
                 'cancel guard-1', 'wait-terminal guard-1 20'])
    if name == 'equity-route':
        # Endpoint 2 (equity segment, second gateway session): admission and routing of an
        # ES parent. No equity ticker exists yet, so no candidate and no order may appear.
        return [], ['submit eq-1 BUY LAB:ES:DEC26 1 immediate 2', 'sleep 3', 'cancel eq-1',
                    'wait-terminal eq-1 20']
    raise SystemExit('unknown scenario ' + name)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--build', default='build/linux-debug')
    parser.add_argument('--run-dir', required=True)
    parser.add_argument('--scenario', default='first-trade')
    parser.add_argument('--planner', choices=('direct', 'denomination'), default='direct')
    args = parser.parse_args()
    build = (ROOT / args.build).resolve()
    engine, marketlab = build / 'engine/atlas-engine', build / 'marketlab/atlas-marketlab'
    run_dir = Path(args.run_dir).resolve()
    run_dir.mkdir(parents=True, exist_ok=True)

    companion = bind_companion(engine, run_dir)
    config = TEMPLATE.read_text().replace('@SHARED_BUNDLE@', str(companion / 'bundle.json'))
    config = config.replace('@RECEIVER_BINDING@', str(companion / 'receiver-binding.json'))
    # The template's planner is replaced by the selected one (same closed schema).
    document = json.loads(config)
    document['planner'] = args.planner
    config = json.dumps(document, indent=2)
    (run_dir / 'engine.json').write_text(config)
    before, after = scenario_commands(args.scenario)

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

    results = {}
    for command in before:
        results[command] = send(command)

    log('starting simulator')
    sim_out = open(run_dir / 'marketlab.stdout.log', 'w')
    sim = subprocess.Popen([str(marketlab), '--bundle', str(PUBLISHER / 'bundle.json'),
                            '--port-offset', '0', '--journal', str(run_dir / 'marketlab.journal'),
                            '--result', str(run_dir / 'marketlab.result.json')],
                           stdout=subprocess.PIPE, stderr=open(run_dir / 'marketlab.stderr.log', 'w'),
                           text=True)
    if not Lines(sim.stdout, sim_out).until(lambda l: 'atlas-marketlab ready:' in l, 60):
        raise SystemExit('simulator not ready; see marketlab.stderr.log')

    checks = []
    try:
        send('connect')
        ready = send('wait-ready 90', timeout=120)
        checks.append(('engine reached RUNNING through its readiness gates', ready['ok']))
        for command in after:
            results[command] = send(command, timeout=120)
        status = send('status')['status']
        (run_dir / 'status.json').write_text(json.dumps(status, indent=2))
        summary = send('stop 10', timeout=120)['summary']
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

    projection = json.loads((run_dir / 'engine/projection.json').read_text())['projection']
    events = [json.loads(l) for l in (run_dir / 'engine/events.jsonl').read_text().splitlines()]
    checks.append(('export sequence is gap-free',
                   [e['seq'] for e in events] == list(range(1, len(events) + 1))))
    checks.append(('every export line carries clock scope',
                   all(e['clock']['id'] == 3 and e['clock']['domain'] == 'LOCAL_MONOTONIC'
                       for e in events)))
    wallets = {w['scope']: w for w in projection['wallets']}
    orders = projection['orders']
    for parent in projection['parents']:
        mine = [o for o in orders if o['parent'] == parent['parent']]
        if parent.get('outcome') == 'FILLED':
            instrument = mine[0]['instrument']
            position = sum(w['positions'].get(instrument, 0) for w in wallets.values())
            filled = sum(o['historical'] for o in mine)
            signed = filled if parent['side'] == 'BUY' else -filled
            checks.append((f"{parent['instruction']}: ledger position == fills == confirmed",
                           position == signed and str(filled) == parent['confirmed']))
    fee_total = sum(w['fees']['coefficient'] for w in wallets.values())
    child_fees = sum(o['fees']['coefficient'] for o in orders)
    checks.append(('wallet fees == sum of child cumulative fees', fee_total == child_fees))
    checks.append(('no reservation left live',
                   all(r['status'] != 1 for r in projection['reservations'])))
    # What the engine itself could see of the target instrument: the receiver's book rows,
    # the plant's copy and gate, and any receiver-gap quarantine. Recorded either way so a
    # failed fill shows whether liquidity ever reached the engine.
    diagnostics = {
        'target': M03,
        'receiver_book': [b for b in status.get('books', []) if b['instrument'] == M03],
        'ticker_input': [t for t in status.get('ticker_inputs', []) if t['instrument'] == M03],
        'quarantined': [q for q in status.get('quarantined', []) if q['instrument'] == M03],
        'quarantine_events': [e for e in events if e['kind'] == 'candidate.quarantine'],
    }
    if args.scenario == 'first-trade':
        checks.append(('target offer visible in the engine receiver book',
                       any(side['side'] == 'SELL' for b in diagnostics['receiver_book']
                           for side in b['sides'])))
        outcome = results['wait-terminal ft-1 30']['outcome']
        checks.append(('ft-1 FILLED', outcome == 'FILLED'))
        checks.append(('gateway reports exported',
                       any(e['kind'] == 'gateway.event' and e['event'] == 2 for e in events)))
        checks.append(('core recorded a fill',
                       any(e['kind'] == 'core.event' and e['event'] == 'child.fill' for e in events)))
    if args.scenario == 'refusal':
        early = results['submit early-1 BUY LAB:CL:M03 1 immediate 4']
        checks.append(('submission before readiness refused', not early['ok']))
        guard_orders = [o for o in orders for p in projection['parents']
                        if p['instruction'] == 'guard-1' and o['parent'] == p['parent']]
        checks.append(('guard parent created no order', not guard_orders))
        checks.append(('guard parent ended terminal after cancel',
                       results['wait-terminal guard-1 20']['ok']))
    if args.scenario == 'equity-route':
        created = results['submit eq-1 BUY LAB:ES:DEC26 1 immediate 2']
        checks.append(('ES parent admitted on the endpoint-2 route', created['ok']))
        checks.append(('both gateway sessions READY_NEW and core-ready',
                       len(status['gates']['sessions']) == 2 and
                       all(s['gateway'] == 'READY_NEW' and s['core_ready']
                           for s in status['gates']['sessions'])))
        checks.append(('no equity order without an equity candidate', not orders))
        checks.append(('ES parent ended terminal after cancel', results['wait-terminal eq-1 20']['ok']))
    checks.append(('engine stop sealed the core', summary.get('core_lifecycle') == 'SEALED'))
    report = {'scenario': args.scenario, 'checks': [{'check': c, 'ok': bool(ok)} for c, ok in checks],
              'summary': summary, 'diagnostics': diagnostics}
    (run_dir / 'checks.json').write_text(json.dumps(report, indent=2))
    for check, ok in checks:
        print(('PASS ' if ok else 'FAIL ') + check)
    return 0 if all(ok for _, ok in checks) else 1


if __name__ == '__main__':
    sys.exit(main())
