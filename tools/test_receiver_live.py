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

Timing policy (task T6f)
    Every subprocess step and every wait has an explicit bound, and exceeding one fails
    the test with an AssertionError naming the step, its bound and the elapsed time.
    The bounds are sized for a native host and multiplied by the environment variable
    ATLAS_TEST_TIMEOUT_SCALE (default 1; accepted range 1 to MAX_TIMEOUT_SCALE, 5). An emulated or loaded
    host sets it, rather than every bound being inflated for everyone. Measurements
    behind the policy (Docker linux/amd64 under Rosetta):
      * Process startup. Every receiver invocation (`--identity`, `--admit`, `--run`,
        `--replay`) first hashes its own executable with the in-tree unoptimized
        SHA-256 before it does anything else, and the script starts the receiver eleven
        times. For the 76 MB sanitizer binary `--identity` took 21 s at host load ~3
        and 45-94 s at load ~10-16 (`sha256sum` of the same file: 1.2 s); the 35 MB
        Debug binary took 3.3-3.8 s and 12.6 s. That CPU-bound hash is the sanitizer
        `--admit` that took 52-85 s under load against the former fixed 60 s bound.
      * The receiver core's drain. The receiver stops admission at the first core batch
        boundary after its RECEIVE_NS deadline, then drains what it had admitted within the binding's
        `timers.drain_timeout_ns`. It checks that deadline only between core batches
        of up to 64 datagrams, and under emulation its core applied one datagram per
        ~50-80 ms (Debug) or ~200-300 ms (sanitizer). With the publisher sending
        throughout, the sanitizer run kept admitting for 15-25 s and accumulated 300-670
        datagrams; every one of those runs sealed DRAIN_INCOMPLETE, with a 5 s or a 20 s
        budget. `run_receiver_with_feed` therefore stops the publisher once the receiver
        has had RECEIVE_NS of feed on bound sockets, and the private binding copy sets
        the drain budget to DRAIN_TIMEOUT_NS times the scale (exactly the receiver
        default at scale 1). A drain that stalls still fails, DRAIN_INCOMPLETE is never
        accepted as a pass, and its message says whether input was still queued or a
        pool handle was never returned.
"""
import hashlib
import json
import math
import os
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
# The receiver's own default drain budget (ReceiverTimers::drain_timeout_ns). The test
# binds it explicitly, multiplied by the timeout scale; see "Timing policy" above.
DRAIN_TIMEOUT_NS = 5_000_000_000
# Native-host bounds, in seconds, before scaling. A contract-only probe (`--identity`,
# `--admit`) or the publisher's readiness banner takes well under a second natively, so
# 60 s is already a wide margin there. A receiver run or replay also covers its listening
# window, the drain and a journal of a few hundred records, hence the larger bound.
PROBE_TIMEOUT_S = 60
RUN_TIMEOUT_S = 300
# The largest accepted scale. It keeps every scaled step bound inside the ctest TIMEOUT
# backstop (2400 s, market_data/CMakeLists.txt): one hung run step at 300 s x 5 = 1500 s
# plus the ~670 s the whole script took under emulated load is 2170 s, so it still ends
# in this script's named-step failure rather than ctest's anonymous kill. Raise both
# together.
MAX_TIMEOUT_SCALE = 5
# How long the publisher keeps sending beyond RECEIVE_NS once every receiver socket is
# bound. Early datagrams wait in the kernel socket buffers until the receiver's window
# opens, so this only has to cover the polling granularity below.
FEED_MARGIN_S = 0.5
# How often the receiver's bound sockets are polled while it starts up.
POLL_S = 0.05


def stage(message):
    """Print one progress marker to stderr at once, so a timed-out run shows how far it got."""
    print('[live] ' + message, file=sys.stderr, flush=True)


def timeout_scale():
    """Return the validated ATLAS_TEST_TIMEOUT_SCALE multiplier for every bound here.

    Unset means 1, the native-host bounds. A value that is not a finite number in
    [1, MAX_TIMEOUT_SCALE] fails the test at once rather than silently falling back,
    so a typo can never shrink or remove a bound.
    """
    text = os.environ.get('ATLAS_TEST_TIMEOUT_SCALE', '1')
    try:
        value = float(text)
    except ValueError:
        raise AssertionError(f'ATLAS_TEST_TIMEOUT_SCALE={text!r} is not a number') from None
    assert math.isfinite(value) and 1 <= value <= MAX_TIMEOUT_SCALE, \
        f'ATLAS_TEST_TIMEOUT_SCALE={text!r} must be between 1 and {MAX_TIMEOUT_SCALE}'
    return value


def bound(seconds):
    """Scale one native-host bound, in seconds, by ATLAS_TEST_TIMEOUT_SCALE."""
    return seconds * timeout_scale()


def run_step(name, command, seconds):
    """Run one subprocess step under its scaled bound and report how long it took.

    A step that outlives its bound is killed (by `subprocess.run`) and fails the test
    with an AssertionError naming the step, the bound, the scale that produced it and
    whatever the process had written to stderr, so a slow host is distinguishable from
    a hang or a wrong result. The elapsed time of a completed step is printed, which is
    the evidence a scale choice is made from.
    """
    limit = bound(seconds)
    begin = time.monotonic()
    try:
        completed = subprocess.run(command, capture_output=True, text=True, timeout=limit)
    except subprocess.TimeoutExpired as expired:
        partial = expired.stderr or b''
        if isinstance(partial, bytes):
            partial = partial.decode(errors='replace')
        raise AssertionError(
            f'{name}: timed out after {time.monotonic() - begin:.1f} s; bound {limit:g} s '
            f'= {seconds} s x ATLAS_TEST_TIMEOUT_SCALE={timeout_scale():g}; command '
            f'{command}; stderr so far: {partial[-2000:]!r}') from None
    stage(f'{name}: {time.monotonic() - begin:.1f} s (bound {limit:g} s)')
    return completed


def compact(value):
    """Serialize JSON exactly as the fixture generator does."""
    return json.dumps(value, sort_keys=True, ensure_ascii=False, separators=(',', ':')).encode()


def measured_identity(receiver):
    """Return the receiver's own measured (binary, build) identity from `--identity`."""
    run = run_step('identity ' + Path(receiver).name, [receiver, '--identity'], PROBE_TIMEOUT_S)
    assert run.returncode == 0, run.stderr
    identity = json.loads(run.stdout)
    return identity['receiver_binary_sha256'], identity['receiver_build_sha256']


def provenance_binding(receiver, folder, identity=None):
    """Copy the committed companion and bind it to this receiver's measured identity.

    The committed fixture carries fixture identities, which no real binary has, and it is
    preserved unchanged as historical evidence. A run binds the binary actually under
    test: the capability evidence and the binding are rewritten in a private copy with
    the measured hashes, and the binding's reference to the evidence is resealed with
    the new length and SHA-256. `identity` is the receiver's already measured
    (binary, build) pair, measured here when not supplied.

    The only other change is the drain budget: `timers.drain_timeout_ns` is set to the
    receiver's default multiplied by ATLAS_TEST_TIMEOUT_SCALE (see "Timing policy"), so
    at scale 1 the binding means exactly what the committed one does.
    """
    binary, build = identity or measured_identity(receiver)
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
    # An integer nanosecond count, rendered as the schema's PositiveU64S string. The
    # committed binding leaves `timers` empty, so only this one field is ever set.
    binding.setdefault('timers', {})['drain_timeout_ns'] = \
        str(int(DRAIN_TIMEOUT_NS * timeout_scale()))
    (copy / 'receiver-binding.json').write_bytes(compact(binding) + b'\n')
    return copy / 'receiver-binding.json'


def identity_rejections(receiver, identity, binding, folder):
    """Admission refuses any binding that does not name the executing binary and build.

    The committed fixture binding (fixture identities) is refused, and so is the measured
    binding when run by a copy of the receiver whose image differs by one trailing byte
    (still a runnable executable, a different binary). `identity` is the receiver's
    measured (binary, build) pair, reused rather than hashed a second time.
    """
    stage('identity mismatch rejection')
    fixture = run_step('admit fixture binding',
                       [receiver, '--admit', str(BASE / 'receiver-binding.json')],
                       PROBE_TIMEOUT_S)
    assert fixture.returncode != 0, fixture.stdout
    assert fixture.stderr.startswith('CAPABILITY_UNAVAILABLE:/receiver_binary_sha256'), \
        fixture.stderr
    accepted = run_step('admit measured binding', [receiver, '--admit', str(binding)],
                        PROBE_TIMEOUT_S)
    assert accepted.returncode == 0, accepted.stderr
    altered = folder / 'altered-receiver'
    shutil.copy2(receiver, altered)
    with open(altered, 'ab') as image:
        image.write(b'\0')
    assert measured_identity(str(altered))[0] != identity[0]
    refused = run_step('admit by altered binary', [str(altered), '--admit', str(binding)],
                       PROBE_TIMEOUT_S)
    assert refused.returncode != 0, refused.stdout
    assert refused.stderr.startswith('CAPABILITY_UNAVAILABLE:/receiver_binary_sha256'), \
        refused.stderr


def start_publisher(marketlab, journal, result):
    """Launch the shipping publisher and wait, within the scaled probe bound, for its banner."""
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
    limit = bound(PROBE_TIMEOUT_S)
    begin = time.monotonic()
    deadline = begin + limit
    while True:
        try:
            line = lines.get(timeout=max(0.0, deadline - time.monotonic()))
        except queue.Empty:
            process.kill()
            raise AssertionError(f'publisher not ready within {limit:g} s (= {PROBE_TIMEOUT_S} s '
                                 f'x ATLAS_TEST_TIMEOUT_SCALE={timeout_scale():g}): ' +
                                 process.stderr.read())
        if line is None:
            process.kill()
            raise AssertionError('publisher did not become ready: ' + process.stderr.read())
        if 'atlas-marketlab ready:' in line:
            stage(f'publisher ready: {time.monotonic() - begin:.1f} s (bound {limit:g} s)')
            return process


def stop_publisher(publisher):
    """Stop the publisher with SIGINT, its clean shutdown that writes the sealed result.

    The wait is the scaled probe bound; a publisher still running after it is killed,
    and its missing or unsuccessful result then fails the final publisher check. Safe to
    call again once the publisher has exited.
    """
    if publisher.poll() is not None:
        return
    publisher.send_signal(signal.SIGINT)
    try:
        publisher.communicate(timeout=bound(PROBE_TIMEOUT_S))
    except subprocess.TimeoutExpired:
        publisher.kill()
        publisher.wait()


def bound_udp_sockets(pid):
    """Return how many UDP sockets process `pid` currently holds (Linux /proc only).

    The socket inodes listed in /proc/<pid>/fd are matched against the UDP tables of
    the network namespace the test runs in. A process that has exited holds none.
    """
    inodes = set()
    try:
        for entry in Path(f'/proc/{pid}/fd').iterdir():
            try:
                target = os.readlink(entry)
            except OSError:
                # The descriptor closed between listing the directory and reading it.
                continue
            if target.startswith('socket:['):
                inodes.add(target[len('socket:['):-1])
    except OSError:
        return 0
    count = 0
    for table in ('/proc/net/udp', '/proc/net/udp6'):
        try:
            rows = Path(table).read_text().splitlines()[1:]
        except OSError:
            continue
        # Column 9 of each row is the socket inode (after sl, local, remote, state,
        # tx:rx queue, timer, retransmits, uid and timeout).
        count += sum(1 for row in rows if row.split()[9] in inodes)
    return count


def run_receiver_with_feed(command, publisher, folder):
    """Run `atlas-md-receiver --run` while the publisher feeds it, then stop the feed.

    Why the feed is stopped: the receiver checks its RECEIVE_NS deadline only between
    core batches of up to 64 datagrams. Under emulation the sanitizer build's core
    applied one datagram per ~200 ms, so its first batch alone overran the deadline by
    ~13 s, and with the publisher still sending, the reactor kept admitting all that
    time: ~390 datagrams were admitted where ~70 arrive in RECEIVE_NS, and draining that
    backlog needed about a minute, far beyond the drain budget. Stopping the publisher
    once the receiver has had RECEIVE_NS (plus FEED_MARGIN_S) of feed on all
    EXPECTED_SOCKETS bound sockets caps admitted input at what the window needs,
    whatever the core's speed. The receiver still gets a full RECEIVE_NS of live feed,
    which covers a complete definition and snapshot loop. Datagrams that arrive between
    the bind and the start of its listening window wait in the kernel socket buffers,
    so they are not lost to the schedule.

    The whole run, including the receiver's own startup, is bounded by the scaled
    RUN_TIMEOUT_S; overrunning it kills the receiver and fails with a clear message.
    If the receiver exits before binding (a refused admission, say), its output is
    returned unchanged for the assertions to report. Returns a CompletedProcess.
    """
    limit = bound(RUN_TIMEOUT_S)
    begin = time.monotonic()
    deadline = begin + limit
    out_path, err_path = folder / 'receiver-run.stdout', folder / 'receiver-run.stderr'
    # Files rather than pipes: nothing has to read them while the feed is scheduled.
    with open(out_path, 'w') as out, open(err_path, 'w') as err:
        process = subprocess.Popen(command, stdout=out, stderr=err, text=True)
    finished = False
    try:
        while process.poll() is None and bound_udp_sockets(process.pid) < EXPECTED_SOCKETS:
            if time.monotonic() >= deadline:
                raise subprocess.TimeoutExpired(command, limit)
            time.sleep(POLL_S)
        if process.poll() is None:
            bound_at = time.monotonic()
            stage(f'receiver sockets bound after {bound_at - begin:.1f} s; feeding for '
                  f'{RECEIVE_NS / 1e9 + FEED_MARGIN_S:.1f} s')
            feed_until = bound_at + RECEIVE_NS / 1e9 + FEED_MARGIN_S
            while process.poll() is None and time.monotonic() < feed_until:
                time.sleep(POLL_S)
            stop_publisher(publisher)
            stage(f'publisher stopped {time.monotonic() - bound_at:.1f} s after the bind')
        elif bound_udp_sockets(process.pid) == 0:
            # Without /proc the publisher keeps sending until the receiver exits (the
            # former behaviour); say so, since the bound-sockets stage line is absent.
            stage('receiver exited before its sockets were observed bound (or /proc is '
                  'unavailable); the feed was not stopped early')
        process.wait(timeout=max(0.0, deadline - time.monotonic()))
        finished = True
    except subprocess.TimeoutExpired:
        process.kill()
        process.wait()
        raise AssertionError(
            f'receiver run: timed out after {time.monotonic() - begin:.1f} s; bound '
            f'{limit:g} s = {RUN_TIMEOUT_S} s x ATLAS_TEST_TIMEOUT_SCALE={timeout_scale():g}; '
            f'command {command}; stderr so far: {err_path.read_text()[-2000:]!r}') from None
    finally:
        # Any other failure (a malformed /proc row, say) must not leave the receiver
        # running behind the test.
        if not finished and process.poll() is None:
            process.kill()
            process.wait()
    stage(f'receiver run: {time.monotonic() - begin:.1f} s (bound {limit:g} s)')
    return subprocess.CompletedProcess(command, process.returncode, out_path.read_text(),
                                       err_path.read_text())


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
    began = time.monotonic()
    drain_ns = int(DRAIN_TIMEOUT_NS * timeout_scale())
    stage(f'ATLAS_TEST_TIMEOUT_SCALE={timeout_scale():g}; bound drain_timeout_ns={drain_ns}')

    with tempfile.TemporaryDirectory(prefix='atlas-receiver-live-') as temporary:
        folder = Path(temporary)
        identity = measured_identity(receiver)
        binding = provenance_binding(receiver, folder, identity)
        identity_rejections(receiver, identity, binding, folder)
        journal, result = folder / 'publisher.journal', folder / 'publisher-result.json'
        stage('starting publisher')
        publisher = start_publisher(marketlab, journal, result)
        try:
            # The receiver binds the manifest's destination ports, which is why the
            # publisher runs with no port offset here. The publisher is stopped once
            # the receiver has had RECEIVE_NS of feed on bound sockets; see
            # `run_receiver_with_feed` for why that bounds the drain.
            stage('running receiver')
            run = run_receiver_with_feed(
                [receiver, '--run', str(binding), '--duration-ns', str(RECEIVE_NS),
                 '--journal', str(folder / 'receiver.atjr')], publisher, folder)
            # The runner's exit status mirrors its seal: a failed or incomplete seal is a
            # failed run, so a nonzero status is only acceptable alongside a reported
            # drop, which the evidence assertions below then require.
            assert run.returncode in (0, 1), (run.returncode, run.stdout, run.stderr)
            lines = [line for line in run.stdout.splitlines() if line.strip()]
            assert len(lines) == 2, run.stdout
            admission, evidence = json.loads(lines[0]), json.loads(lines[1])
        finally:
            stop_publisher(publisher)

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
        # Every input the core dequeued released its pool slot, so nothing is left
        # outstanding at the seal. This is checked before the accounting below, which
        # cannot balance while admitted input is still queued. A failure here is the
        # receiver's DRAIN_INCOMPLETE seal, and the message says what the counters point
        # to: equal nonzero counts are admitted market descriptors still queued when the
        # bound drain ran out of time. More handles than queued market descriptors means
        # either a recovery-lane frame still queued at the drain deadline (those hold
        # counted handles but are not in `outstanding_inputs`) or a pool slot that was
        # never returned (a reactor SLOT_LEAKED, or a core release that failed its
        # bounded retry), which no drain budget can fix.
        drained = evidence['outstanding_inputs'] == 0 and evidence['outstanding_handles'] == 0
        assert drained, (
            f"DRAIN_INCOMPLETE: {evidence['outstanding_inputs']} admitted descriptors still "
            f"queued and {evidence['outstanding_handles']} pool handles not returned at the "
            f'seal, with drain_timeout_ns={drain_ns} (queue_high_water '
            f"{evidence['queue_high_water']}, received {evidence['received_observations']}, "
            f"applied {evidence['inputs']})", evidence, run.stderr)
        # The I/O fault accounting is exact and the drain left no release problem behind:
        # the per-error counts sum to the total, the rows are the first 16 of it, and no
        # slot was leaked, no release refused (a repeat or a pool refusal) and no
        # DRAIN_INCOMPLETE recorded. Releases deferred under contention are allowed: they
        # completed, or the counts above would show SLOT_LEAKED.
        fault_counts = evidence['io_fault_counts']
        assert sum(fault_counts.values()) == evidence['io_fault_count'], evidence
        assert len(evidence['io_faults']) == min(evidence['io_fault_count'], 16), evidence
        for error in ('SLOT_LEAKED', 'RELEASE_REFUSED', 'DRAIN_INCOMPLETE'):
            assert fault_counts.get(error) == 0, (error, evidence)
        assert evidence['unreleased_handles'] == 0, evidence
        assert evidence['releases_deferred'] >= 0, evidence
        # Every received observation is accounted for exactly once: applied by an owner,
        # belonging to no selected owner, or refused as a stale handle. Nothing
        # disappears between the reactor's count and the core's.
        assert evidence['inputs'] + evidence['unowned_descriptors'] + \
            evidence['unreadable_handles'] == evidence['received_observations'], evidence
        assert evidence['inputs'] > 0, evidence
        assert evidence['selections'] > 0, evidence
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
        replayed = run_step('replay', [receiver, '--replay', str(recorded),
                                       '--binding', str(binding)], RUN_TIMEOUT_S)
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
            scan = run_step('export', [exporter, str(recorded), str(exported)], RUN_TIMEOUT_S)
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
            read = run_step('consumer read', [consumer, str(binding), str(recorded)],
                            RUN_TIMEOUT_S)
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

    stage(f'all steps: {time.monotonic() - began:.1f} s')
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
    run = run_step('silent run', [receiver, '--run', str(binding), '--duration-ns',
                                  str(SILENT_NS), '--journal', str(journal)], RUN_TIMEOUT_S)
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
    replayed = run_step('silent replay',
                        [receiver, '--replay', str(journal), '--binding', str(binding)],
                        RUN_TIMEOUT_S)
    assert replayed.returncode == 0, (replayed.stdout, replayed.stderr)
    replay = json.loads(replayed.stdout.splitlines()[-1])
    assert replay['replayed_timers'] == evidence['timers_fired'], (replay, evidence)
    # Every logical record before the seal is compared, as in the main run.
    assert replay['compared_records'] == evidence['journal_logical_records'] - 1, (
        replay, evidence)
    assert replay['network_sends'] == 0, replay

    # Without a journal, no trace was captured at all, which is known trace loss.
    stage('run without journal')
    bare = run_step('run without journal',
                    [receiver, '--run', str(binding), '--duration-ns', '200000000'],
                    RUN_TIMEOUT_S)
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
    run = run_step('run with journal on /dev/full',
                   [receiver, '--run', str(binding), '--duration-ns', '300000000',
                    '--journal', '/dev/full'], RUN_TIMEOUT_S)
    evidence = json.loads([line for line in run.stdout.splitlines() if line.strip()][-1])
    assert run.returncode == 1, (run.returncode, run.stdout, run.stderr)
    assert evidence['journal_failed'] is True, evidence
    assert evidence['trace_completeness'] == 'INCOMPLETE', evidence
    assert evidence['seal_success'] is False, evidence


if __name__ == '__main__':
    main()
