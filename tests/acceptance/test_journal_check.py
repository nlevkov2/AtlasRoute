#!/usr/bin/env python3
"""Mutation tests of scenarios/engine-demo/journal_check.py over a real engine run.

Purpose
    `journal_check.py` is the demo's independent ATJR v6 reader. A reader that accepts
    everything would make its checks meaningless, so this test takes the core journal and
    export of an actual `atlas-engine` run (a run directory written by run_demo.py), first
    requires that the untouched copy passes every journal check, then applies one defect
    at a time to a private copy and requires the specific check to fail:

    * one payload byte flipped inside a record           -> RECORD_CRC defect;
    * the file cut in the middle of the last record       -> RECORD_TRUNCATED defect;
    * the file cut cleanly before the last decision record -> pairing and record-count
      checks fail (a trailing input without its decision);
    * the header file version changed from 6 to 5         -> header check fails;
    * one exported core.decision state digest altered     -> export agreement fails;
    * the engine summary's journal record count altered   -> count check fails.

    The run directory is never modified; every mutation works on a temporary copy of
    `engine.json`, `publisher/run-manifest.json` and `engine/{core.atjr,events.jsonl,
    run.json}`.

Usage
    python3.12 tests/acceptance/test_journal_check.py RUN_DIR   (exit 0 = all passed)
"""
import json
import shutil
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / 'scenarios/engine-demo'))
import journal_check as J  # noqa: E402

FILES = ['engine.json', 'publisher/run-manifest.json', 'engine/core.atjr',
         'engine/events.jsonl', 'engine/run.json']
FAILURES = []
# Every mutated copy lives under this directory, removed when the test ends.
SCRATCH = Path(tempfile.mkdtemp(prefix='journal-check-'))


def check(label, ok):
    """Record one result and print it."""
    print(('PASS ' if ok else 'FAIL ') + label)
    if not ok:
        FAILURES.append(label)


def copy_run(source, destination):
    """Copy only the files journal_check reads into a fresh directory."""
    for relative in FILES:
        target = destination / relative
        target.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(source / relative, target)


def failing(run_dir, fragment):
    """Labels of failed checks whose text contains `fragment` (plus the defect fact)."""
    checks, facts = J.check_run(run_dir)
    return [c for c, ok in checks if not ok and fragment in c], facts


def record_offsets(data):
    """Start offsets of every physical record after the 92-byte header."""
    offsets, cursor = [], J.HEADER_BYTES
    while cursor < len(data):
        offsets.append(cursor)
        cursor += J.le(data, cursor, 4)
    return offsets


def mutate(source, name, change):
    """Run `change(directory)` on a fresh copy; return that copy's path."""
    directory = SCRATCH / name
    copy_run(source, directory)
    change(directory)
    return directory


def main():
    """Baseline must pass; each single defect must fail its specific check."""
    if len(sys.argv) != 2:
        raise SystemExit('usage: test_journal_check.py RUN_DIR')
    source = Path(sys.argv[1]).resolve()
    baseline = mutate(source, 'baseline', lambda d: None)
    checks, facts = J.check_run(baseline)
    check(f'baseline: all {len(checks)} journal checks pass on the real run',
          bool(checks) and all(ok for _, ok in checks))
    journal = (source / 'engine/core.atjr').read_bytes()
    offsets = record_offsets(journal)
    check(f'baseline: {len(offsets)} physical records', len(offsets) >= 4)

    def flip(directory):
        """Flip one byte inside the payload of the second record."""
        data = bytearray((directory / 'engine/core.atjr').read_bytes())
        data[offsets[1] + 40] ^= 0x01
        (directory / 'engine/core.atjr').write_bytes(bytes(data))
    failed, facts = failing(mutate(source, 'flip', flip), 'every record verifies')
    check(f"flipped byte -> RECORD_CRC ({facts.get('defect')})",
          bool(failed) and facts.get('defect') == 'RECORD_CRC')

    def cut_inside(directory):
        """Drop the final 7 bytes (inside the last record)."""
        (directory / 'engine/core.atjr').write_bytes(journal[:-7])
    failed, facts = failing(mutate(source, 'cut', cut_inside), 'every record verifies')
    check(f"mid-record truncation -> RECORD_TRUNCATED ({facts.get('defect')})",
          bool(failed) and facts.get('defect') == 'RECORD_TRUNCATED')

    def drop_last(directory):
        """Cut cleanly at the start of the last record (the final decision)."""
        (directory / 'engine/core.atjr').write_bytes(journal[:offsets[-1]])
    run_dir = mutate(source, 'drop', drop_last)
    paired, _ = failing(run_dir, 'logical records pair')
    counted, _ = failing(run_dir, 'logical record count')
    check('missing final decision -> pairing and record-count checks fail',
          bool(paired) and bool(counted))

    def old_version(directory):
        """Rewrite the header file version to 5 (a pre-T10d journal)."""
        data = bytearray((directory / 'engine/core.atjr').read_bytes())
        data[4:6] = (5).to_bytes(2, 'little')
        (directory / 'engine/core.atjr').write_bytes(bytes(data))
    failed, _ = failing(mutate(source, 'version', old_version), 'header ATJR version 6')
    check('header version 5 -> header check fails', bool(failed))

    def alter_digest(directory):
        """Change one character of the last exported core.decision state digest."""
        path = directory / 'engine/events.jsonl'
        lines = path.read_text().splitlines()
        index = max(i for i, line in enumerate(lines) if '"core.decision"' in line)
        event = json.loads(lines[index])
        digest = event['state_digest']
        event['state_digest'] = ('0' if digest[0] != '0' else '1') + digest[1:]
        lines[index] = json.dumps(event, separators=(',', ':'))
        path.write_text('\n'.join(lines) + '\n')
    failed, _ = failing(mutate(source, 'digest', alter_digest), 'exported core.decision')
    check('altered exported state digest -> export agreement fails', bool(failed))

    def alter_count(directory):
        """Claim one more journal record in the engine summary."""
        path = directory / 'engine/run.json'
        summary = json.loads(path.read_text())
        summary['core_journal']['records'] += 1
        path.write_text(json.dumps(summary))
    failed, _ = failing(mutate(source, 'count', alter_count), 'logical record count')
    check('summary record count off by one -> count check fails', bool(failed))

    shutil.rmtree(SCRATCH)
    print(f'{len(FAILURES)} failure(s)')
    return 1 if FAILURES else 0


if __name__ == '__main__':
    sys.exit(main())
