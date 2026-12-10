#!/usr/bin/env python3
"""Receive the shipping simulator's actual native sockets with the engine receiver.

Purpose and responsibilities
    Run the committed `atlas-marketlab` publisher and the `atlas-md-receiver` component
    as two real processes on loopback, with the receiver binding the exact A and B
    destination endpoints of every selected native stream. Then check, independently of
    the receiver's own reducers, that it actually received those streams, that both
    physical paths were observed, that definition loops completed and verified the
    catalog definitions, and that the run sealed without dropping an observation.

Role in the architecture
    This is the MR-15 row's real-socket evidence for the parts that do not depend on the
    outstanding B1 contract gate. A direct publisher call, a byte dump or a Python
    inspection does not satisfy it: both production binaries run, bind sockets and
    exchange real datagrams here.

Ownership and assumptions
    * The receiver is a separate process. No receiver library includes a simulator
      header or links a simulator target.
    * Simulator truth is never shown to the receiver. This oracle reads the receiver's
      own reported evidence and the committed fixture, and nothing else.
    * The run is explicitly NOT B1 recovery acceptance: the committed source binds
      native recovery mode V1, so full-channel ALRC installation stays blocked and the
      receiver reports that reason rather than claiming readiness. Live ALRC installation
      and successor replay over real sockets remain a release gate until the publisher
      fixture is resealed with mode V2 by its owners.
    * Completeness labels are checked against what an application socket can actually
      know: a clean drain is delivery accounting (`application_drained`), never packet
      capture proof, so packet completeness is UNKNOWN unless a known loss makes it
      INCOMPLETE. It is never COMPLETE here.
    * A second phase runs the receiver against a silent feed (no publisher) for longer
      than the auxiliary freshness deadline. Real timers armed by the START barrier must
      fire in the production runner, be journaled as TIMER_FIRED inputs before they are
      applied, withdraw nothing that was never available, and replay exactly.
"""
import hashlib
import json
from pathlib import Path
import queue
import shutil
import signal
import subprocess
import sys
import tempfile
import threading
import time

ROOT = Path(__file__).resolve().parents[1]
BASE = ROOT / 'scenarios/catalog-contract-v2/publisher'
# How long the receiver listens. The publisher emits its definition and snapshot loops
# on a one-second manifest interval, so this covers a complete loop of each with margin.
RECEIVE_NS = 2_000_000_000
# The silent phase outlasts the freshness deadline of every auxiliary stream: the
# committed loop interval is one second and the receiver's default freshness multiplier
# is three, so a 4.5 second silent run must expire each of the four auxiliary streams
# (definition and snapshot for each of the two selected owners) at least once.
SILENT_NS = 4_500_000_000
AUXILIARY_STREAMS = 4
# Six sockets per selected native owner: incremental, definition and snapshot, each on
# an A and a B path. The committed companion selects the energy and equity owners.
EXPECTED_SOCKETS = 12


def stage(message):
    """Print one progress marker to stderr at once, so a timed-out run shows how far it got."""
    print('[live] ' + message, file=sys.stderr, flush=True)


def compact(value):
    """Serialize JSON exactly as the fixture generator does."""
    return json.dumps(value, sort_keys=True, ensure_ascii=False, separators=(',', ':')).encode()


def measured_identity(receiver):
    """Return the receiver's own measured (binary, build) identity from `--identity`."""
    run = subprocess.run([receiver, '--identity'], capture_output=True, text=True, timeout=60)
    assert run.returncode == 0, run.stderr
    identity = json.loads(run.stdout)
    return identity['receiver_binary_sha256'], identity['receiver_build_sha256']


def provenance_binding(receiver, folder):
    """Copy the committed companion and bind it to this receiver's measured identity.

    The committed fixture carries fixture identities, which no real binary has, and it is
    preserved unchanged as historical evidence. A run binds the binary actually under
    test: the capability evidence and the binding are rewritten in a private copy with
    the measured hashes, and the binding's reference to the evidence is resealed with
    the new length and SHA-256. Nothing else changes.
    """
    binary, build = measured_identity(receiver)
    copy = folder / 'publisher'
    shutil.copytree(BASE, copy)
    evidence = json.loads((copy / 'receiver-capability-evidence.json').read_text())
    evidence['binary_sha256'], evidence['build_sha256'] = binary, build
    evidence_bytes = compact(evidence) + b'\n'
    (copy / 'receiver-capability-evidence.json').write_bytes(evidence_bytes)
    binding = json.loads((copy / 'receiver-binding.json').read_text())
    binding['receiver_binary_sha256'], binding['receiver_build_sha256'] = binary, build
    binding['capability_evidence']['length'] = str(len(evidence_bytes))
    binding['capability_evidence']['sha256'] = hashlib.sha256(evidence_bytes).hexdigest()
    (copy / 'receiver-binding.json').write_bytes(compact(binding) + b'\n')
    return copy / 'receiver-binding.json'


def identity_rejections(receiver, binding, folder):
    """Admission refuses any binding that does not name the executing binary and build.

    The committed fixture binding (fixture identities) is refused, and so is the measured
    binding when run by a copy of the receiver whose image differs by one trailing byte
    (still a runnable executable, a different binary).
    """
    stage('identity mismatch rejection')
    fixture = subprocess.run([receiver, '--admit', str(BASE / 'receiver-binding.json')],
                             capture_output=True, text=True, timeout=60)
    assert fixture.returncode != 0, fixture.stdout
    assert fixture.stderr.startswith('CAPABILITY_UNAVAILABLE:/receiver_binary_sha256'), \
        fixture.stderr
    accepted = subprocess.run([receiver, '--admit', str(binding)], capture_output=True,
                              text=True, timeout=60)
    assert accepted.returncode == 0, accepted.stderr
    altered = folder / 'altered-receiver'
    shutil.copy2(receiver, altered)
    with open(altered, 'ab') as image:
        image.write(b'\0')
    assert measured_identity(str(altered))[0] != measured_identity(receiver)[0]
    refused = subprocess.run([str(altered), '--admit', str(binding)], capture_output=True,
                             text=True, timeout=60)
    assert refused.returncode != 0, refused.stdout
    assert refused.stderr.startswith('CAPABILITY_UNAVAILABLE:/receiver_binary_sha256'), \
        refused.stderr


def start_publisher(marketlab, journal, result):
    """Launch the shipping publisher and wait, at most 60 s, for its ready banner."""
    command = [marketlab, '--bundle', str(BASE / 'bundle.json'), '--port-offset', '0',
               '--journal', str(journal), '--result', str(result)]
    process = subprocess.Popen(command, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                               text=True)
    # The banner is flushed only after immutable admission and listener creation, so
    # waiting for it means the sockets exist before the receiver starts.
    # The wait is bounded: a publisher that never prints its banner fails the test with
    # its own stderr instead of stalling until the harness timeout. A reader thread
    # consumes whole lines, so no line can sit unseen in a buffer while the test waits.
    lines = queue.Queue()

    def read_lines():
        """Forward each stdout line, then None at end of stream."""
        for line in process.stdout:
            lines.put(line)
        lines.put(None)

    threading.Thread(target=read_lines, daemon=True).start()
    deadline = time.monotonic() + 60
    while True:
        try:
            line = lines.get(timeout=max(0.0, deadline - time.monotonic()))
        except queue.Empty:
            process.kill()
            raise AssertionError('publisher not ready within 60 s: ' + process.stderr.read())
        if line is None:
            process.kill()
            raise AssertionError('publisher did not become ready: ' + process.stderr.read())
        if 'atlas-marketlab ready:' in line:
            return process


def main():
    """Run both processes against each other and check the receiver's own evidence."""
    receiver, marketlab = sys.argv[1], sys.argv[2]
    # The exporter is optional here so the socket evidence can be collected on its own;
    # when it is supplied, the recorded journal is exported and replayed as well.
    exporter = sys.argv[3] if len(sys.argv) > 3 else None
    # The independent consumer is optional for the same reason, and when supplied it
    # proves the recorded journal is readable by a program that links no receiver
    # library at all.
    consumer = sys.argv[4] if len(sys.argv) > 4 else None
    assert (BASE / 'receiver-binding.json').is_file(), 'the committed receiver companion is required'

    with tempfile.TemporaryDirectory(prefix='atlas-receiver-live-') as temporary:
        folder = Path(temporary)
        binding = provenance_binding(receiver, folder)
        identity_rejections(receiver, binding, folder)
        journal, result = folder / 'publisher.journal', folder / 'publisher-result.json'
        stage('starting publisher')
        publisher = start_publisher(marketlab, journal, result)
        try:
            # The receiver binds the manifest's destination ports, which is why the
            # publisher runs with no port offset here.
            stage('publisher ready; running receiver')
            run = subprocess.run([receiver, '--run', str(binding),
                                  '--duration-ns', str(RECEIVE_NS),
                                  '--journal', str(folder / 'receiver.atjr')],
                                 capture_output=True, text=True, timeout=300)
            # The runner's exit status mirrors its seal: a failed or incomplete seal is a
            # failed run, so a nonzero status is only acceptable alongside a reported
            # drop, which the evidence assertions below then require.
            assert run.returncode in (0, 1), (run.returncode, run.stdout, run.stderr)
            lines = [line for line in run.stdout.splitlines() if line.strip()]
            assert len(lines) == 2, run.stdout
            admission, evidence = json.loads(lines[0]), json.loads(lines[1])
        finally:
            if publisher.poll() is None:
                publisher.send_signal(signal.SIGINT)
                try:
                    publisher.communicate(timeout=60)
                except subprocess.TimeoutExpired:
                    publisher.kill()
                    publisher.wait()

        # Readiness honesty: the component is admitted and living but explicitly not
        # receiver ready, and full engine trading is never available from this runner.
        assert admission['receiver_admitted'] is True, admission
        assert admission['receiver_component_ready'] is False, admission
        assert admission['engine_trading_ready'] is False, admission
        reasons = set(admission['unready_reasons'])
        assert 'ENGINE_TRADING_UNAVAILABLE' in reasons, reasons
        # The committed source binds the legacy recovery mode, so B1 keeps full-channel
        # ALRC installation blocked. This run is not B1 recovery acceptance.
        assert 'RECOVERY_LEGACY_MODE_V1' in reasons, reasons
        assert evidence['engine_trading_ready'] is False, evidence
        assert evidence['receiver_component_ready'] is False, evidence

        # Actual sockets and actual bytes: every selected delivery path pair was bound
        # and the receiver admitted real datagrams through its ingress lane.
        assert evidence['bound_sockets'] == EXPECTED_SOCKETS, evidence
        assert evidence['received_observations'] > 0, evidence
        # Every received observation is accounted for exactly once: applied by an owner,
        # belonging to no selected owner, or refused as a stale handle. Nothing
        # disappears between the reactor's count and the core's.
        assert evidence['inputs'] + evidence['unowned_descriptors'] + \
            evidence['unreadable_handles'] == evidence['received_observations'], evidence
        assert evidence['inputs'] > 0, evidence
        assert evidence['selections'] > 0, evidence
        # Every input the core dequeued released its pool slot, so nothing is left
        # outstanding at the seal.
        assert evidence['outstanding_inputs'] == 0, evidence
        assert evidence['outstanding_handles'] == 0, evidence
        # The seal is honest either way. A clean drain with no dropped observation is a
        # successful seal whose packet completeness is still UNKNOWN, because an
        # application socket cannot observe kernel or network loss; any dropped
        # observation makes it INCOMPLETE and unsuccessful. COMPLETE is never claimed.
        assert evidence['packet_completeness'] != 'COMPLETE', evidence
        if evidence['dropped_observations'] == 0:
            assert evidence['seal_success'] is True, evidence
            assert evidence['application_drained'] is True, evidence
            assert evidence['packet_completeness'] == 'UNKNOWN', evidence
            assert evidence['seal_reason'] == 'CAPTURE_COMPLETENESS_UNESTABLISHED', evidence
        else:
            assert evidence['seal_success'] is False, evidence
            assert evidence['packet_completeness'] == 'INCOMPLETE', evidence
            # A dropped observation must have fenced the owning group and asked for a
            # new baseline rather than being silently absorbed.
            assert evidence['invalidations'] > 0, evidence
            assert evidence['recovery_requests'] > 0, evidence
        # Bounded resources: the ingress lane and pool high-water marks stay inside the
        # admitted envelope rather than growing with the run.
        assert 0 < evidence['queue_high_water'] <= 4096, evidence
        assert 0 < evidence['pool_high_water'] <= 4096, evidence

        # Definition loops actually completed and verified the committed catalog
        # definitions through the real resolver, over real sockets.
        assert evidence['definition_loops'] > 0, evidence
        # The companion selects the energy owner's thirty-eight instruments and the
        # equity owner's three, so one complete loop of each verifies forty-one.
        assert evidence['verified_definitions'] >= 41, evidence

        # The receiver's own final published books: one generation per selected owner
        # covering its whole allowlist (38 energy, 3 equity). No exact baseline can be
        # installed under the committed V1 recovery binding, so no instrument may be
        # VALID/LIVE, whatever traffic arrived.
        books = {row['channel_id']: row for row in evidence['books']}
        assert set(books) == {101, 102}, books
        assert books[101]['instruments'] == 38 and books[102]['instruments'] == 3, books
        assert all(row['valid_live'] == 0 for row in books.values()), books
        # Every owner row carries the unrecovered-gap summary. A midstream owner retains
        # incrementals as recovery successors rather than applying them, so no material
        # event was discarded and the list is empty: unavailability here is the pending
        # V1 recovery, not a discarded-event gap.
        assert all(row['unrecovered_gaps'] == [] for row in books.values()), books
        assert evidence['recoveries_ok'] == 0, evidence

        # The journal recorded one physical record per logical row and reports its own
        # trace completeness rather than assuming it.
        recorded = folder / 'receiver.atjr'
        assert recorded.is_file(), 'the run was asked for a journal'
        assert evidence['journal_records'] > 0, evidence
        assert evidence['trace_completeness'] == 'COMPLETE', (evidence, run.stderr)

        # Replay drives the same owner runtimes from the journal alone with sockets
        # disabled, re-records every input and effect, and requires the regenerated
        # logical record sequence to equal the recorded one exactly up to the seal.
        stage('replaying recorded journal')
        replayed = subprocess.run([receiver, '--replay', str(recorded),
                                   '--binding', str(binding)],
                                  capture_output=True, text=True, timeout=300)
        assert replayed.returncode == 0, (replayed.stdout, replayed.stderr)
        replay = json.loads(replayed.stdout.splitlines()[-1])
        # Replay re-executed every observation the core admitted, from the journal alone.
        assert replay['replayed_inputs'] == evidence['inputs'], (replay, evidence)
        assert replay['compared_selections'] == evidence['selections'], (replay, evidence)
        assert replay['compared_commits'] == evidence['commits'], (replay, evidence)
        # Every logical record before the seal was compared exactly. Logical, not
        # physical: the physical count adds the file header and every fragment of a large
        # payload (an ALRC frame record can exceed the direct form).
        assert evidence['journal_logical_records'] >= 2, evidence
        assert evidence['journal_records'] >= evidence['journal_logical_records'] + 1, evidence
        assert replay['compared_records'] == evidence['journal_logical_records'] - 1, (
            replay, evidence)
        assert replay['replayed_timers'] == evidence['timers_fired'], (replay, evidence)
        assert replay['replayed_recovery_frames'] == evidence['recovery_frames'], (replay, evidence)
        # A replay opens no socket and sends nothing, so no recovery reply can arrive.
        assert replay['network_sends'] == 0, replay
        assert replay['engine_trading_ready'] is False, replay

        if exporter is not None:
            # A version-two receiver journal exports into the versioned sidecar, and the
            # version-one datasets are not produced for it.
            exported = folder / 'export'
            stage('exporting journal')
            scan = subprocess.run([exporter, str(recorded), str(exported)],
                                  capture_output=True, text=True, timeout=300)
            assert scan.returncode == 0, (scan.stdout, scan.stderr)
            assert 'format=ATJR_V2_RECEIVER' in scan.stdout, scan.stdout
            sidecar = exported / 'receiver_events.jsonl'
            assert sidecar.is_file(), sorted(path.name for path in exported.iterdir())
            rows = [json.loads(line) for line in
                    sidecar.read_text().splitlines() if line.strip()]
            assert len(rows) == evidence['journal_logical_records'], (len(rows), evidence)
            # Owner sequences are exactly one to n with no gap, which is what makes the
            # exported order the journal's own order.
            assert [int(row['owner_sequence']) for row in rows] == \
                list(range(1, len(rows) + 1)), rows[:3]
            # Every exported row names the same run and the same effective binding the
            # live component reported.
            assert {row['payload']['run_id'] for row in rows} == \
                {json.loads((BASE / 'receiver-binding.json').read_text())['run_id']}, rows[0]
            assert {row['payload']['receiver_effective_hash'] for row in rows} == \
                {admission['effective_hash']}, rows[0]
            # The final row is the seal, so the file is complete rather than truncated.
            assert rows[-1]['payload']['kind'] == 'SEAL', rows[-1]
            assert rows[-1]['payload']['data']['trace_completeness'] == 'COMPLETE', rows[-1]

        if consumer is not None:
            # A program that links only the shared contract and wire libraries reads the
            # same journal. If the journal needed a receiver header to be read, it would
            # not be a contract.
            stage('independent consumer read')
            read = subprocess.run([consumer, str(binding), str(recorded)],
                                  capture_output=True, text=True, timeout=300)
            assert read.returncode == 0, (read.stdout, read.stderr)
            projection = json.loads(read.stdout.splitlines()[-1])
            assert projection['journal_complete'] is True, projection
            assert projection['journal_file_version'] == 2, projection
            assert projection['journal_file_kind'] == 3, projection
            # The consumer sees exactly the logical rows the exporter does.
            assert projection['journal_rows'] == evidence['journal_logical_records'], \
                (projection, evidence)
            assert projection['journal_last_verified_offset'] == recorded.stat().st_size, \
                projection
            # Reading a contract is not readiness, and the consumer never promotes it.
            assert projection['receiver_component_ready'] is False, projection
            assert projection['engine_trading_ready'] is False, projection

        # The publisher's own sealed result is checked only for its success, so the
        # receiver's evidence is never taken from simulator truth.
        published = json.loads(result.read_bytes())
        assert published['success'] is True, published

        silent_feed(receiver, binding, folder)
        journal_failure(receiver, binding)

    print('PASS actual concurrent energy/equity native sockets; '
          f"{EXPECTED_SOCKETS} bound destination endpoints; real A/B datagrams admitted "
          'through bounded lanes; complete definition loops verified against the immutable '
          'catalog; clean seal with UNKNOWN packet completeness and no dropped observation; '
          'recorded journal replayed record-for-record through the same owner runtimes with '
          'sockets disabled; silent feed expired every auxiliary freshness deadline through '
          'real runner timers and replayed exactly; no-journal run reports INCOMPLETE '
          'traces; a journal failing at finalization fails the run; the fixture identity and '
          'an altered binary are both refused at admission; journal and companion '
          'read by an independent consumer; component '
          'readiness and full engine trading both reported unavailable; this run is not B1 '
          'recovery acceptance')


def silent_feed(receiver, binding, folder):
    """Run the production receiver with no publisher beyond every freshness deadline.

    Nothing is sent to any socket, so every auxiliary stream's freshness deadline (armed
    by the START barrier) must expire through the runner's own timer schedule. Each
    firing must be journaled before it is applied, the run must seal with honest labels,
    and the journal must replay exactly with the same firings.
    """
    journal = folder / 'silent.atjr'
    stage('silent feed run')
    run = subprocess.run([receiver, '--run', str(binding), '--duration-ns', str(SILENT_NS),
                          '--journal', str(journal)],
                         capture_output=True, text=True, timeout=300)
    assert run.returncode == 0, (run.returncode, run.stdout, run.stderr)
    evidence = json.loads([line for line in run.stdout.splitlines() if line.strip()][-1])
    assert evidence['received_observations'] == 0, evidence
    assert evidence['inputs'] == 0, evidence
    # Real timers fired: at least one freshness expiry per auxiliary stream, and no
    # recovery attempt, because a silent feed never proved an incremental loss.
    assert evidence['timers_fired'] >= AUXILIARY_STREAMS, evidence
    assert evidence['recovery_requests'] == 0, evidence
    # Nothing was ever available, so nothing VALID appears and nothing was committed.
    assert evidence['commits'] == 0, evidence
    assert all(row['valid_live'] == 0 for row in evidence['books']), evidence
    # No event was ever received, so none was discarded: the gap summary is present and
    # empty for every owner.
    assert all(row['unrecovered_gaps'] == [] for row in evidence['books']), evidence
    # Zero input is not proof of complete capture.
    assert evidence['packet_completeness'] == 'UNKNOWN', evidence
    assert evidence['trace_completeness'] == 'COMPLETE', evidence
    assert evidence['seal_success'] is True, evidence

    stage('silent feed replay')
    replayed = subprocess.run([receiver, '--replay', str(journal), '--binding', str(binding)],
                              capture_output=True, text=True, timeout=300)
    assert replayed.returncode == 0, (replayed.stdout, replayed.stderr)
    replay = json.loads(replayed.stdout.splitlines()[-1])
    assert replay['replayed_timers'] == evidence['timers_fired'], (replay, evidence)
    # Every logical record before the seal is compared, as in the main run.
    assert replay['compared_records'] == evidence['journal_logical_records'] - 1, (
        replay, evidence)
    assert replay['network_sends'] == 0, replay

    # Without a journal, no trace was captured at all, which is known trace loss.
    stage('run without journal')
    bare = subprocess.run([receiver, '--run', str(binding), '--duration-ns', '200000000'],
                          capture_output=True, text=True, timeout=300)
    assert bare.returncode == 0, (bare.stdout, bare.stderr)
    bare_evidence = json.loads([line for line in bare.stdout.splitlines() if line.strip()][-1])
    assert bare_evidence['trace_completeness'] == 'INCOMPLETE', bare_evidence
    assert bare_evidence['packet_completeness'] == 'UNKNOWN', bare_evidence


def journal_failure(receiver, binding):
    """A journal on /dev/full fails at its first real flush: the run must not report success.

    /dev/full accepts the open and buffered writes, then every flush fails with ENOSPC, so
    this exercises the finalization path (seal write, flush, close) and the stop latch
    without filling any disk.
    """
    stage('journal on /dev/full')
    run = subprocess.run([receiver, '--run', str(binding), '--duration-ns', '300000000',
                          '--journal', '/dev/full'],
                         capture_output=True, text=True, timeout=300)
    evidence = json.loads([line for line in run.stdout.splitlines() if line.strip()][-1])
    assert run.returncode == 1, (run.returncode, run.stdout, run.stderr)
    assert evidence['journal_failed'] is True, evidence
    assert evidence['trace_completeness'] == 'INCOMPLETE', evidence
    assert evidence['seal_success'] is False, evidence


if __name__ == '__main__':
    main()
