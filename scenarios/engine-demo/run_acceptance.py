#!/usr/bin/env python3
"""Run engine-demo scenarios in sequence and collect source-bound acceptance evidence.

Purpose
    One command for the demo acceptance pass: for every selected scenario, run
    `run_demo.py` (real atlas-engine against real atlas-marketlab on loopback) in its
    own run directory, then copy the run's text artifacts into
    `evidence/engine-demo/<label>/<scenario>/` and write `summary.json` beside them with
    the source revision, build directory, binary identities, command line, per-check
    results and wall time. Runs are strictly sequential: every scenario uses the same
    manifest ports (15101.. for market data, the gateway endpoints), so two simulators
    may never overlap.

Inputs and assumptions
    * `--revision` is the git commit of the source tree that produced the build; it is
      passed in because the pinned image has no git. `--dirty` records that the tree
      had uncommitted changes when the run started.
    * Binary journals (`*.atjr`, `marketlab.journal`) and bound bundle copies stay in the
      run directory only; evidence keeps text artifacts that can be reviewed in a diff.
      Each summary row carries the core journal's SHA-256, size, final decision digest
      and the independent journal verifier's facts (`journal_check.py`, which checks
      integrity and journal/export agreement) plus `journal.replay`, the JSON report of
      `atlas-engine --replay` over the same journal (reducer replay, must be VERIFIED).
    * A failing scenario is recorded as failed with its checks; nothing is retried or
      relabelled here.

Usage
    run_acceptance.py --build build/linux-debug --runs build/demo-runs \
        --evidence evidence/engine-demo/<label> --revision SHA [--dirty] \
        [--scenario NAME ...]
"""
import argparse
import hashlib
import json
import shutil
import subprocess
import sys
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
DEFAULT = ['first-trade', 'first-trade-t0', 'refusal', 'equity-route', 'two-segment',
           'denomination', 'twap-cl', 'vwap-cl', 'twap-nes', 'vwap-nes', 'deep-depth2',
           'deep-depth1', 'fence-uncovered']
# Text artifacts copied into evidence (relative to the run directory).
KEEP = ['checks.json', 'replies.json', 'scenario.json', 'engine.json', 'status.json',
        'engine.stdout.jsonl',
        'engine.stderr.log', 'marketlab.stdout.log', 'marketlab.stderr.log',
        'marketlab.result.json', 'demo.stdout.log', 'demo.stderr.log',
        'engine/projection.json', 'engine/run.json', 'engine/events.jsonl']


def sha256_file(path):
    """Hex SHA-256 of a file's bytes."""
    return hashlib.sha256(path.read_bytes()).hexdigest()


def run_one(scenario, args):
    """Run one scenario via run_demo.py; return its summary row."""
    run_dir = (ROOT / args.runs / scenario).resolve()
    if run_dir.exists():
        shutil.rmtree(run_dir)
    run_dir.mkdir(parents=True)
    command = [sys.executable, str(HERE / 'run_demo.py'), '--build', args.build,
               '--run-dir', str(run_dir), '--scenario', scenario]
    began = time.monotonic()
    with open(run_dir / 'demo.stdout.log', 'w') as out, \
            open(run_dir / 'demo.stderr.log', 'w') as err:
        try:
            code = subprocess.run(command, stdout=out, stderr=err, cwd=ROOT,
                                  timeout=args.timeout).returncode
        except subprocess.TimeoutExpired:
            code = 'TIMEOUT'
    elapsed = round(time.monotonic() - began, 1)
    checks_path = run_dir / 'checks.json'
    report = json.loads(checks_path.read_text()) if checks_path.exists() else {}
    checks = report.get('checks', [])
    destination = (ROOT / args.evidence / scenario)
    if destination.exists():
        shutil.rmtree(destination)
    destination.mkdir(parents=True)
    for relative in KEEP:
        source = run_dir / relative
        if source.exists():
            target = destination / relative.replace('/', '__')
            shutil.copyfile(source, target)
    return {'scenario': scenario, 'exit': code, 'seconds': elapsed,
            'passed': code == 0 and bool(checks) and all(c['ok'] for c in checks),
            'failed_checks': [c['check'] for c in checks if not c['ok']],
            'check_count': len(checks),
            # Core journal identity and verifier facts (journal_check.py); the binary
            # journal itself stays in the run directory.
            'journal': report.get('journal'),
            'run_dir': str(run_dir.relative_to(ROOT))
            if run_dir.is_relative_to(ROOT) else str(run_dir),
            'command': ' '.join(['python3.12', 'scenarios/engine-demo/run_demo.py'] +
                                command[3:])}


def main():
    """Run the selected scenarios and write evidence/<label>/summary.json."""
    parser = argparse.ArgumentParser()
    parser.add_argument('--build', default='build/linux-debug')
    parser.add_argument('--runs', default='build/demo-runs')  # build/ is git-ignored
    parser.add_argument('--evidence', required=True)
    parser.add_argument('--revision', required=True)
    parser.add_argument('--dirty', action='store_true')
    parser.add_argument('--timeout', type=int, default=600)
    parser.add_argument('--scenario', action='append')
    args = parser.parse_args()
    build = (ROOT / args.build).resolve()
    engine, marketlab = build / 'engine/atlas-engine', build / 'marketlab/atlas-marketlab'
    rows = []
    for scenario in args.scenario or DEFAULT:
        print(f'[acceptance] {scenario} ...', flush=True)
        row = run_one(scenario, args)
        print(f"[acceptance] {scenario}: {'PASS' if row['passed'] else 'FAIL'} "
              f"({row['seconds']} s, {len(row['failed_checks'])} failed checks)", flush=True)
        rows.append(row)
    summary = {
        'schema': 'atlas-engine-demo-acceptance/1',
        'revision': args.revision, 'dirty_tree': args.dirty,
        'build': args.build,
        'binaries': {'atlas-engine': sha256_file(engine),
                     'atlas-marketlab': sha256_file(marketlab)},
        'scenarios': rows,
        'passed': [r['scenario'] for r in rows if r['passed']],
        'failed': [r['scenario'] for r in rows if not r['passed']],
    }
    out = ROOT / args.evidence / 'summary.json'
    out.parent.mkdir(parents=True, exist_ok=True)
    out.write_text(json.dumps(summary, indent=2) + '\n')
    return 0 if not summary['failed'] else 1


if __name__ == '__main__':
    sys.exit(main())
