#!/usr/bin/env python3
"""Independent ATJR v5 core-journal verifier for engine-demo run directories.

Purpose
    Read the core journal a real `atlas-engine` run wrote (`<run>/engine/core.atjr`) with
    a reader written from the documented format alone (execution/include/atlas/execution/
    core_journal.hpp and the field lists in execution/src/archive_types.hpp), not with the
    engine's own reader, and check it against the run's other artifacts:

    * header: magic "ATJR", file version 5, file kind 4, producer 2, nonzero config hash,
      run id == the bound bundle's run id, host/boot ids == the engine configuration;
    * every physical record: length bounds, record version 5, CRC32C (Castagnoli) over
      tag..payload, nonzero sequence and identity, payload length; fragment groups (tag 10)
      contiguous, same identity/sequence/tag, reassembled body SHA-256 equal to the group
      hash and larger than one direct record;
    * logical records: CoreInput (tag 14, schema 13) and CoreDecision (tag 15, schema 11)
      strictly paired at the same admission CoreSeq, admissions strictly increasing, the
      decision's input id equal to its input record's id, and no trailing input without
      its decision (a complete journal);
    * the logical record count equals the engine's own `core_journal.records` summary;
    * every exported `core.decision` line (events.jsonl) equals the journaled decision of
      the same admission: input id, producer, owner sequence, commit, classification,
      code, finance revision, canonical state digest and effect count. The export is
      written by a different writer thread than the journal, so agreement shows both
      carry the same core decisions.

What this is NOT
    It is not a replay. A replay re-applies every journaled input through the core's
    reducers (`atlas::execution::replay_journal`, execution/src/replay.cpp) with the
    same RuntimeBinding and financial port and compares the replayed decisions/digests
    with the recorded ones. No built binary exposes that entry point for an engine run
    directory (only the C++ unit suites call it, over their own in-memory journals), so
    a reducer replay of a demo journal cannot be run from here. `replay_entry_point()`
    records that fact in every result instead of silently passing it.

Usage
    journal_check.py RUN_DIR            prints a JSON result; exit 0 iff every check passed
    (run_demo.py imports `check_run` and appends the checks to each scenario's checks.json)
"""
import hashlib
import json
import sys
from pathlib import Path

# core_journal.hpp constants (format version 5 = T10c state digest layout 3).
VERSION, KIND, PRODUCER = 5, 4, 2
TAG_INPUT, TAG_DECISION, TAG_FRAGMENT = 14, 15, 10
SCHEMA = {TAG_INPUT: 13, TAG_DECISION: 11}
HEADER_BYTES, OVERHEAD, CEILING = 92, 40, 65536
DIRECT = CEILING - OVERHEAD
FRAGMENT_HEADER, FRAGMENT_WIDTH, FRAGMENT_VERSION = 62, 60000, 1
# runtime_types.hpp DecisionKind / Producer spellings as exported by the engine host.
DECISIONS = {1: 'COMMITTED', 2: 'DUPLICATE', 3: 'REFUSED', 4: 'FAULT', 5: 'NOOP'}
PRODUCERS = {1: 'API', 2: 'IO_PRIVATE', 3: 'IO_SAFETY', 4: 'WORKER', 5: 'CORE_INTERNAL',
             6: 'TIMER', 7: 'MARKET', 8: 'ADMIN'}


def _crc_table():
    """Reflected CRC-32C (Castagnoli, polynomial 0x82F63B78) byte table."""
    table = []
    for byte in range(256):
        crc = byte
        for _ in range(8):
            crc = (crc >> 1) ^ (0x82F63B78 if crc & 1 else 0)
        table.append(crc)
    return table


CRC_TABLE = _crc_table()


def crc32c(data):
    """CRC-32C with initial value and final xor 0xFFFFFFFF (wire::crc32c)."""
    crc = 0xFFFFFFFF
    for byte in data:
        crc = (crc >> 8) ^ CRC_TABLE[(crc ^ byte) & 0xFF]
    return crc ^ 0xFFFFFFFF


def le(data, at, width):
    """Unsigned little-endian integer of `width` bytes at offset `at`."""
    return int.from_bytes(data[at:at + width], 'little')


def decode_decision(body):
    """CoreDecision archive bytes -> dict (field order of archive_types.hpp).

    input id 16 | admission u64 | commit u64 | effective_ns i64 | kind u8 |
    code u32-length string | finance_revision u64 | state_digest 32 | effects u32 count
    of u64. Trailing bytes refuse the record, as the archive decoder does.
    """
    at = 0

    def take(width):
        """Next `width` bytes; raises on a short body."""
        nonlocal at
        if at + width > len(body):
            raise ValueError('DECISION_TRUNCATED')
        chunk = body[at:at + width]
        at += width
        return chunk

    row = {'input': take(16).hex(), 'admission': le(take(8), 0, 8),
           'commit': le(take(8), 0, 8), 'effective_ns': le(take(8), 0, 8),
           'kind': take(1)[0]}
    row['code'] = take(le(take(4), 0, 4)).decode('utf-8')
    row['finance_revision'] = le(take(8), 0, 8)
    row['state_digest'] = take(32).hex()
    row['effects'] = le(take(4), 0, 4)
    take(8 * row['effects'])
    if at != len(body):
        raise ValueError('DECISION_TRAILING')
    return row


def read_journal(data):
    """Parse header and records; returns (header, logical records, defect or None).

    Each logical record is (tag, sequence, payload). Parsing stops at the first defect,
    which is returned with the records verified before it (as the C++ reader does).
    """
    if len(data) < HEADER_BYTES:
        return None, [], 'HEADER_TRUNCATED'
    header = {'magic': data[0:4], 'version': le(data, 4, 2), 'kind': le(data, 6, 2),
              'run': data[8:24].hex(), 'host': data[24:40].hex(), 'boot': data[40:56].hex(),
              'producer': le(data, 56, 4), 'config': data[60:92].hex()}
    records, cursor, group = [], HEADER_BYTES, None
    while cursor < len(data):
        rest = data[cursor:]
        if len(rest) < OVERHEAD:
            return header, records, 'RECORD_TRUNCATED'
        total = le(rest, 0, 4)
        if total < OVERHEAD or total > CEILING:
            return header, records, 'RECORD_LENGTH'
        if len(rest) < total:
            return header, records, 'RECORD_TRUNCATED'
        if le(rest, 4, 2) != VERSION:
            return header, records, 'RECORD_VERSION'
        if le(rest, total - 4, 4) != crc32c(rest[:total - 4]):
            return header, records, 'RECORD_CRC'
        tag, sequence, ident = le(rest, 6, 2), le(rest, 8, 8), rest[16:32]
        length = le(rest, 32, 4)
        if length != total - OVERHEAD or sequence == 0 or not any(ident):
            return header, records, 'RECORD_DOMAIN'
        payload = rest[36:36 + length]
        cursor += total
        if tag == TAG_FRAGMENT:
            if len(payload) < FRAGMENT_HEADER:
                return header, records, 'FRAGMENT_LENGTH'
            gid, version = payload[0:16], le(payload, 16, 4)
            index, count, ltag = le(payload, 20, 2), le(payload, 22, 2), le(payload, 24, 2)
            whole, width = payload[26:58], le(payload, 58, 4)
            if (version != FRAGMENT_VERSION or not 0 < count <= 1024 or index >= count
                    or not 0 < width <= FRAGMENT_WIDTH
                    or len(payload) != FRAGMENT_HEADER + width or gid != ident
                    or ltag not in SCHEMA):
                return header, records, 'FRAGMENT_DOMAIN'
            if group is None:
                if index != 0:
                    return header, records, 'FRAGMENT_SUFFIX'
                group = dict(id=gid, sequence=sequence, count=count, next=0, tag=ltag,
                             whole=whole, body=bytearray())
            if (group['id'] != gid or group['count'] != count or group['tag'] != ltag
                    or group['whole'] != whole or group['next'] != index
                    or group['sequence'] != sequence):
                return header, records, 'FRAGMENT_INTEGRITY'
            group['body'] += payload[FRAGMENT_HEADER:]
            group['next'] += 1
            if group['next'] != group['count']:
                continue
            body = bytes(group['body'])
            if hashlib.sha256(body).digest() != group['whole'] or len(body) <= DIRECT:
                return header, records, 'FRAGMENT_INTEGRITY'
            tag, group = group['tag'], None
        else:
            if group is not None:
                return header, records, 'GROUP_INTERRUPTED'
            body = payload
        if tag not in SCHEMA:
            return header, records, 'UNKNOWN_TAG'
        # Logical body: u16 schema | u32 payload length | payload.
        if len(body) < 6 or le(body, 0, 2) != SCHEMA[tag] or le(body, 2, 4) != len(body) - 6:
            return header, records, 'SCHEMA'
        records.append((tag, sequence, body[6:]))
    if group is not None:
        return header, records, 'GROUP_TRUNCATED'
    return header, records, None


def replay_entry_point():
    """Why no reducer replay runs here (kept in every result, never a pass)."""
    return ('NOT_RUN: no built binary exposes atlas::execution::replay_journal for an '
            'engine run directory; atlas-engine has no replay option and only the C++ '
            'unit suites (core-recovery-replay, core-cow-sources-bounds) call it on '
            'in-memory journals')


def check_run(run_dir):
    """Checks (label, ok) for one run directory, plus facts for the report."""
    run_dir = Path(run_dir)
    checks, facts = [], {'replay': replay_entry_point()}
    path = run_dir / 'engine/core.atjr'
    checks.append(('journal: engine/core.atjr present', path.exists()))
    if not path.exists():
        return checks, facts
    data = path.read_bytes()
    header, records, defect = read_journal(data)
    facts.update(bytes=len(data), sha256=hashlib.sha256(data).hexdigest(),
                 logical_records=len(records), defect=defect)
    checks.append((f'journal: every record verifies to the end of file (defect {defect})',
                   defect is None))
    if header is None:
        return checks, facts
    engine = json.loads((run_dir / 'engine.json').read_text())['engine']
    manifest_path = run_dir / 'publisher/run-manifest.json'
    run_id = json.loads(manifest_path.read_text())['run_id'] if manifest_path.exists() else None
    checks.append(('journal: header ATJR version 5 kind 4 producer 2, nonzero config hash '
                   f"(got {header['magic']!r} v{header['version']} k{header['kind']} "
                   f"p{header['producer']})",
                   header['magic'] == b'ATJR' and header['version'] == VERSION
                   and header['kind'] == KIND and header['producer'] == PRODUCER
                   and int(header['config'], 16) != 0))
    checks.append((f"journal: header run {header['run']} == bound run manifest run {run_id}",
                   run_id is not None and header['run'] == run_id))
    checks.append(('journal: header host/boot == engine.json host_id/boot_id',
                   header['host'] == engine['host_id'] and header['boot'] == engine['boot_id']))
    # Logical pairing: input then decision at the same admission, admissions increasing.
    decisions, pairing, previous = {}, True, 0
    for index in range(0, len(records), 2):
        pair = records[index:index + 2]
        if len(pair) != 2 or pair[0][0] != TAG_INPUT or pair[1][0] != TAG_DECISION \
                or pair[0][1] != pair[1][1] or pair[0][1] <= previous:
            pairing = False
            break
        previous = pair[0][1]
        try:
            decision = decode_decision(pair[1][2])
        except ValueError:
            pairing = False
            break
        input_body = pair[0][2]
        decision['producer'] = PRODUCERS.get(le(input_body, 16, 4), 'UNKNOWN')
        decision['owner_sequence'] = le(input_body, 20, 8)
        if decision['input'] != input_body[:16].hex() or decision['admission'] != pair[0][1]:
            pairing = False
            break
        decisions[decision['admission']] = decision
    checks.append((f'journal: {len(records)} logical records pair input/decision at '
                   'strictly increasing admissions; each decision names its input',
                   pairing and len(records) % 2 == 0 and bool(records)))
    summary_path = run_dir / 'engine/run.json'
    summary = json.loads(summary_path.read_text()) if summary_path.exists() else {}
    claimed = summary.get('core_journal', {})
    checks.append((f"journal: logical record count {len(records)} == engine summary "
                   f"core_journal.records {claimed.get('records')} (ok {claimed.get('ok')})",
                   claimed.get('ok') is True and claimed.get('records') == len(records)))
    # Export agreement: every exported decision equals the journaled one.
    events_path = run_dir / 'engine/events.jsonl'
    exported = [json.loads(line) for line in events_path.read_text().splitlines()
                if '"core.decision"' in line] if events_path.exists() else []
    exported = [e for e in exported if e['kind'] == 'core.decision']
    differing = []
    for event in exported:
        mine = decisions.get(event['admission'])
        want = None if mine is None else {
            'input': mine['input'], 'producer': mine['producer'],
            'owner_sequence': mine['owner_sequence'], 'commit': mine['commit'],
            'decision': DECISIONS.get(mine['kind'], 'UNKNOWN'), 'code': mine['code'],
            'finance_revision': mine['finance_revision'],
            'state_digest': mine['state_digest'], 'effects': mine['effects']}
        got = {k: event.get(k) for k in ('input', 'producer', 'owner_sequence', 'commit',
                                         'decision', 'code', 'finance_revision',
                                         'state_digest', 'effects')}
        if want != got:
            differing.append(event['admission'])
    checks.append((f'journal: all {len(exported)} exported core.decision lines equal the '
                   f'journaled decision of their admission (differing {differing[:5]})',
                   bool(exported) and not differing))
    if decisions:
        last = decisions[max(decisions)]
        facts.update(final_admission=last['admission'], final_commit=last['commit'],
                     final_state_digest=last['state_digest'],
                     final_finance_revision=last['finance_revision'],
                     final_decision=DECISIONS.get(last['kind']), final_code=last['code'])
    return checks, facts


def main():
    """CLI: verify one run directory and print the result as JSON."""
    if len(sys.argv) != 2:
        raise SystemExit('usage: journal_check.py RUN_DIR')
    checks, facts = check_run(sys.argv[1])
    print(json.dumps({'checks': [{'check': c, 'ok': bool(ok)} for c, ok in checks],
                      'facts': facts}, indent=2))
    return 0 if all(ok for _, ok in checks) else 1


if __name__ == '__main__':
    sys.exit(main())
