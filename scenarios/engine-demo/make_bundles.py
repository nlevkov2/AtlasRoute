#!/usr/bin/env python3
"""Generate the engine-demo fixture bundles: publisher-bundle copies binding new scenarios.

Purpose
    The committed v2 publisher bundle (`scenarios/catalog-contract-v2/publisher`) binds
    `scenarios/empty.json`, which rests its liquidity at scenario time zero. The live
    simulator (`marketlab/src/live_exchange.cpp`, `LiveExchange::start`) admits time-zero
    events before it posts the first native definition loop, so a receiver that anchors
    at packet one drops those incrementals (`DEFINITION_MISSING`) and the engine never
    sees the book. Each bundle written here is a byte-for-byte copy of that publisher
    bundle whose SCENARIO artifact is replaced by a demo scenario whose events start at
    `OFFSET_NS` (1.5 s) after the market-open commit, i.e. after the first definition
    loop (posted immediately after open) and after the second (1 s
    `definition_interval_ns` later), so every book is built from packet one.

Responsibilities
    * Write `scenarios/engine-demo/bundles/<name>/` for every bundle in `BUNDLES`.
    * Re-bind every identity the scenario bytes reach, exactly as
      `tools/generate_catalog_contract_v2.py` and `tools/shared/generate_receiver_fixture.py`
      do for the publisher bundle: the normalized effective-configuration hash in
      `configuration.json` and `run-manifest.json` (the shared loader's HASH_MISMATCH at
      `/scenario_binding/effective_configuration_sha256`), the SCENARIO and CONFIGURATION
      artifact references and the index root in `bundle.json`, the SCENARIO reference in
      `run-manifest.json`, and the scenario/configuration/bundle/run-manifest identities in
      `receiver-binding.json`.
    * `--check` regenerates into a temporary directory and fails if any committed byte
      differs, so the committed bundles stay reproducible from this file.

Ownership and assumptions
    * Fixture generation only. Nothing in the publisher bundle, the catalog, the run
      configuration's economics, limits, channels or identities changes; only the bound
      scenario and the identities derived from its bytes/normalized settings do. The run
      id is deliberately kept (every demo run gets its own run directory).
    * The receiver binding keeps the publisher fixture's receiver binary/build identity
      and MIDSTREAM_SNAPSHOT policy; `run_demo.py` rebinds a private copy to the measured
      engine binary and FROM_PACKET_ONE at run time, as it already did for the publisher.
    * Scenario contents are constructed LAB inputs, not market observations. Expected
      economics for each bundle live in `scenarios/engine-demo/expectations.py`, written
      from these prices/quantities and the catalog fee policy, never from engine output.
    * Tag-two fault bundles use only the shared scenario's FEED faults (the tag-three
      bundles below add the two atlas-scenario/2 gateway faults): fence-uncovered silences
      the CL incremental/snapshot channels mid-run; gap-unrecovered silences the CL
      definition loop from scenario time 0 (its one event before OFFSET_NS, deliberately
      ahead of the first definition loop) and floods the CL incremental channel past the
      receiver's startup successor bound; gap-post-running opens a CL incremental loss
      on both paths after the engine's first TWAP fill and loses the channel's last packet
      inside it, so only the CL snapshot loop shows the hole. No simulator behaviour or
      binding is altered.
    * The deep-demo bundles bind the migrated `scenarios/ticker-plant/deep-demo/v2`
      scenarios with every event time shifted by `OFFSET_NS`; event order, prices,
      quantities and `native_depth` are preserved, so the README's hand computation holds.

Tag-three bundles (`TAG_THREE`: fence-missing, late-group, late-group-within)
    The simulator faults FENCE_DROP and LATE_GROUP exist only in the proposed shared
    `atlas-scenario/2` format, which only a tag-three (`atlas-contracts/3.0.0`) owning
    contract may bind (core/src/config.cpp `manifest()`; docs/contracts/ownership.md,
    Proposed, unapproved). For these three bundles only, `promote_tag_three` moves the
    owning artifacts to tag three as the loader requires, then the common rebinding in
    `build` reseals every identity from the resulting bytes:
      * `configuration.json` and `run-manifest.json`: `schema_version` and
        `software.contract_version` `atlas-contracts/3.0.0`, `software.config_version`
        "3", `scenario_binding.format_version` `atlas-scenario/2`; the scenario document
        itself says `atlas-scenario/2`;
      * `bundle.json`: `schema_version` 3.0.0, SHARED_SCHEMA `shared-v3.schema.json` and
        SCENARIO_SCHEMA `scenario-v2.schema.json` (core `validate_native_artifacts`
        compares SHARED_SCHEMA with the compiled v3 bytes and SCENARIO_SCHEMA with the
        pinned scenario-v2 hash); the run manifest binds the same two schemas plus the v3
        CONFIG_SCHEMA `foundations-v3.schema.json`. All three are byte copies of
        `contracts/`;
      * native recovery stays mode V1 (`LAB_ALRC_NATIVE_CUT_V1`, the committed source's
        binding): no `recovery_schema_sha256` and no NATIVE_RECOVERY_SCHEMA artifact is
        added (the v3 schema forbids the hash under V1), and the receiver companion's V1
        recovery rows keep naming the released shared-v2 MarketSnapshot fragment, so
        `shared-v2.schema.json` stays in the bundle. The now-unbound
        `scenario-v1.schema.json` is removed. No run, epoch, catalog, economic, limit or
        channel field changes, and no configuration hash is written anywhere else.
    The eleven tag-two bundles never enter this path, so their bytes are unchanged.
"""
import argparse
import copy
import filecmp
import hashlib
import json
import shutil
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
PUBLISHER = ROOT / 'scenarios/catalog-contract-v2/publisher'
OUT = Path(__file__).resolve().parent / 'bundles'
DEEP = ROOT / 'scenarios/ticker-plant/deep-demo/v2'
CONTRACTS = ROOT / 'contracts'
sys.path.insert(0, str(ROOT / 'tools'))
from shared.migrate_scenario import effective_settings  # noqa: E402  (shared loader mirror)

# 1.5 s after the market-open commit: after the first definition loop (posted right after
# open) and the second (definition_interval_ns = 1 s), on every native channel.
OFFSET_NS = 1_500_000_000


def iid(counter):
    """Catalog instrument id: prefix 1 and the counter, both 8-byte little endian."""
    return ((1).to_bytes(8, 'little') + counter.to_bytes(8, 'little')).hex()


M01, M02, M03 = iid(1), iid(2), iid(3)
ES, MES, NES = iid(27), iid(28), iid(29)


def place(ref, instrument, side, price, quantity, at_ns=0):
    """One resting DAY limit order at OFFSET_NS + at_ns (scenario-relative ns)."""
    return {'type': 'PLACE', 'ref': ref, 'instrument': instrument, 'side': side,
            'price': price, 'quantity': str(quantity), 'tif': 'DAY',
            'time_ns': str(OFFSET_NS + at_ns)}


def state(instrument, value, at_ns):
    """Instrument trading-state change at OFFSET_NS + at_ns."""
    return {'type': 'STATE', 'instrument': instrument, 'state': value,
            'time_ns': str(OFFSET_NS + at_ns)}


def feed_loss(channel, feed, at_ns):
    """Total loss on both A/B paths of one native public channel from OFFSET_NS + at_ns.

    A shared atlas-scenario/1 FEED fault (contracts/scenario-v1.schema.json): the live
    simulator draws every later packet of that channel as dropped (`ABFeed::send_on`,
    loss_bp 10000), so nothing published after the fault reaches any receiver. Modeled
    drops are not publication failures; the simulator still seals its run.
    """
    return {'type': 'FAULT', 'fault': 'FEED', 'channel': str(channel), 'feed': feed,
            'path': 'BOTH', 'loss_bp': '10000', 'delay_ns': '0', 'jitter_ns': '0',
            'time_ns': str(OFFSET_NS + at_ns)}


def definition_loss(time_ns):
    """Total loss on both paths of the CL native definition loop (201) from absolute `time_ns`.

    Unlike `feed_loss`, the time is scenario-absolute, so a fault at 0 is admitted before
    the simulator posts its first native definition loop (`LiveExchange::start` admits
    time-zero events first): no CL definition packet reaches any receiver afterwards.
    """
    return {'type': 'FAULT', 'fault': 'FEED', 'channel': str(CL_DEFINITION),
            'feed': 'DEFINITION', 'path': 'BOTH', 'loss_bp': '10000', 'delay_ns': '0',
            'jitter_ns': '0', 'time_ns': str(time_ns)}


def fence_drop(endpoint, count, at_ns):
    """FENCE_DROP at OFFSET_NS + at_ns: the endpoint's next `count` trading children are
    never fenced (an atlas-scenario/2 fault; marketlab/src/gateway.cpp `Gateway::fence`)."""
    return {'type': 'FAULT', 'fault': 'FENCE_DROP', 'endpoint': str(endpoint),
            'count': str(count), 'time_ns': str(OFFSET_NS + at_ns)}


def late_group(endpoint, at_ns):
    """LATE_GROUP at OFFSET_NS + at_ns: repeat the endpoint's latest client execution under
    a new execution ID (an atlas-scenario/2 fault; `Gateway::late_group`, which throws if
    the endpoint has no execution yet, so the time must follow the engine's fill)."""
    return {'type': 'FAULT', 'fault': 'LATE_GROUP', 'endpoint': str(endpoint),
            'time_ns': str(OFFSET_NS + at_ns)}


def cancel(ref, at_ns):
    """Cancel the LAB resting order `ref` at OFFSET_NS + at_ns (a shared scenario CANCEL;
    marketlab/src/scenario.cpp requires `ref` to be placed earlier and cancelled once)."""
    return {'type': 'CANCEL', 'ref': ref, 'time_ns': str(OFFSET_NS + at_ns)}


def forwarding_hold(endpoint, delay_ns, at_ns):
    """FORWARDING_HOLD at OFFSET_NS + at_ns: every later client frame of `endpoint` is
    applied `delay_ns` after the simulator observed it, in order (a shared scenario fault;
    marketlab/src/live_kernel.cpp `LiveKernel::admit`); delay 0 ends the hold."""
    return {'type': 'FAULT', 'fault': 'FORWARDING_HOLD', 'endpoint': str(endpoint),
            'delay_ns': str(delay_ns), 'time_ns': str(OFFSET_NS + at_ns)}


def flood():
    """FLOOD_ORDERS resting M03 SELL 1 @ 70.00 offers, FLOOD_STEP_NS apart from OFFSET_NS."""
    return [place(f'flood-{k}', M03, 'SELL', '70', 1, k * FLOOD_STEP_NS)
            for k in range(FLOOD_ORDERS)]


# Native segment-1 channels of the publisher configuration: CL incrementals on 101, its
# snapshot loop on 301 (the definition loop 201 keeps running).
CL_INCREMENTAL, CL_SNAPSHOT = 101, 301
# The CL native definition loop channel (gap-unrecovered silences it).
CL_DEFINITION = 201
# gap-unrecovered: the receiver binding's startup successor bound (publisher limits.json
# `successor_packets`) is 256, so a FROM_PACKET_ONE receiver without CL definitions can
# hold incremental packets 1..256 and must record a DEFINITION_STARTUP_BOUND gap when 257
# arrives. FLOOD_ORDERS one-lot M03 offers at one price, one every FLOOD_STEP_NS, each
# change the displayed top level, so the publisher emits at least one incremental packet
# per order (more than 256 in total) while the definitions are lost.
FLOOD_ORDERS, FLOOD_STEP_NS = 300, 2_000_000
# fence-uncovered: the marker offer is published 1 s after the M03 offer; both native
# channels then go silent 1 ms later, before any engine order can reach the matcher (the
# engine only submits after its own receiver shows the marker).
MARKER_NS, SILENCE_NS = 1_000_000_000, 1_001_000_000
# gap-post-running (all relative to OFFSET_NS): the engine submits a 20 s TWAP (four 5 s
# bins) once its receiver shows the M03 offer, so its first slice is released and filled
# within about 0.5 s of OFFSET_NS and its second slice is due 5 s later. The CL incremental
# channel loses every packet on both paths from LOSS_NS (1.5 s, well after the first fill
# and its public depletion) for the rest of the run, and one M01 offer is published inside
# the window (LOST_NS) so exactly one CL incremental packet, the channel's last, is lost.
# Nothing else is ever published on that channel, so the only evidence of the hole is the
# CL snapshot loop (channel 301, delivered, every 1 s from market open), whose advertised
# last incremental packet the receiver cannot reach: the next loop (within ~1 s of LOST_NS,
# about 2.5 s before the second slice is due) withdraws the owner, and since the advertised
# position never grows again the repair deadline is armed exactly once. (A revealing
# packet after a lifted window was tried and rejected: the first loop after it re-arms the
# deadline a second time, before or after recovery exhaustion depending on timing.)
LOSS_NS, LOST_NS = 1_500_000_000, 1_700_000_000
# late-group: the engine buys as soon as its receiver shows the M03 offer (published at
# OFFSET_NS); recorded first-trade runs fill and end the parent about 0.1 s after the
# submit, roughly 2 s after market open. LATE_GROUP_NS (10 s after the offer) leaves a
# wide margin, so the endpoint has an execution to repeat (Gateway::late_group throws
# otherwise) and the child is TERMINAL with its wave reconciled before the late group.
LATE_GROUP_NS = 10_000_000_000
# Gateway endpoint of segment 1 (LAB:CL), the engine's only route for M03.
CL_ENDPOINT = 1
# late-group-within: the engine sizes its immediate child to the visible capacity
# (execution/src/planning_coordinator.cpp: quantum x bundles, gated by the public
# capacity), so a child can only fill partly if the book shrinks while it is in flight.
# Two LAB offers (2 + 3 lots) rest at OFFSET_NS, so the engine sees SELL 5 and sends a
# BUY 5 IOC child (three recorded runs sent it about 0.13-0.16 s after the offers). From
# OFFSET_NS every endpoint-1 client frame is applied HOLD_NS later (FORWARDING_HOLD), so
# the child reaches matching HOLD_NS after it was sent (recorded trades 1.63-1.67 s after
# the offers). The 3-lot offer is cancelled WITHIN_CANCEL_NS after the offers, below
# HOLD_NS, so any child sent after the offers is applied after the cancel: it fills 2
# and the venue cancels its IOC remainder 3. The engine must also authorize its child
# before its receiver commits the cancel (else it would size the child to 2); that
# margin (1.26 s measured in a development run; 0.85-0.88 s at the former 1.0 s) is a
# timing precondition which run_demo.py measures and reports. HOLD_NS stays below 2 s:
# the simulator gateway drops a client silent for 3 heartbeat intervals (3 x 1 s,
# marketlab/src/gateway.cpp), and the hold onset adds HOLD_NS to one interval. The hold
# ends (delay 0) WITHIN_RELEASE_NS after the offers, after the child; the late group then
# repeats the 2-lot group as cumulative 4, within the child's original 5. All three
# times, like every helper's `at_ns`, are relative to OFFSET_NS (absolute scenario time =
# OFFSET_NS + value: hold 1.5 s, cancel 2.9 s, release 4.5 s).
HOLD_NS = 1_500_000_000
WITHIN_CANCEL_NS = 1_400_000_000
WITHIN_RELEASE_NS = 3_000_000_000


# The segment-2 books of the denomination demo (also the deep demo's equity rows):
# ES 7000.25 x2 / 7000.50 x3, MES 7000.25 x5, NES 7000.50 x20.
EQUITY_BOOKS = [place('es1', ES, 'SELL', '7000.25', 2), place('es2', ES, 'SELL', '7000.50', 3),
                place('mes', MES, 'SELL', '7000.25', 5), place('nes', NES, 'SELL', '7000.50', 20)]


def shifted(path):
    """A migrated deep-demo scenario with every event time moved later by OFFSET_NS."""
    scenario = json.loads(path.read_bytes())
    for event in scenario['events']:
        event['time_ns'] = str(int(event['time_ns']) + OFFSET_NS)
    scenario['description'] = (scenario['description'] + ' Engine-demo copy: every event '
                               'time shifted by +1.5 s so liquidity follows the first '
                               'native definition loop.')
    return scenario


def scenario(description, events, native_depth=None, version='atlas-scenario/1'):
    """A shared scenario document (no background, no matching overrides).

    `version` is atlas-scenario/1, or atlas-scenario/2 for a TAG_THREE bundle.
    """
    document = {'schema_version': version, 'description': description,
                'events': events}
    if native_depth is not None:
        document['native_depth'] = str(native_depth)
    return document


# name -> scenario. Every price/quantity here is what expectations.py computes from.
BUNDLES = {
    'first-trade': scenario(
        'Engine demo first trade: LAB:CL:M03 SELL 5 @ 70.00 rests from t=1.5 s (after the '
        'first native definition loop). One immediate BUY 1 must fill 1 @ 70.00.',
        [place('m03-ask', M03, 'SELL', '70', 5)]),
    'refusal': scenario(
        'Engine demo bounded refusal: M03 SELL 5 @ 70.00 visible from t=1.5 s (a price '
        'guard below it must create no order); M02 SELL 5 @ 70.00 at t=1.5 s and HALTED '
        'at t=2.0 s (no order may be created on the halted market).',
        [place('m03-ask', M03, 'SELL', '70', 5), place('m02-ask', M02, 'SELL', '70', 5),
         state(M02, 'HALTED', 500_000_000)]),
    'two-segment': scenario(
        'Engine demo two segments: M03 SELL 5 @ 70.00 on segment 1 (endpoint 1) and the '
        'ES/MES/NES denomination books on segment 2 (endpoint 2), all from t=1.5 s.',
        [place('m03-ask', M03, 'SELL', '70', 5)] + copy.deepcopy(EQUITY_BOOKS)),
    'denomination': scenario(
        'Engine demo denomination choice in basis 201 LAB:SP500:NANO: ES SELL 7000.25 x2 '
        '/ 7000.50 x3, MES SELL 7000.25 x5, NES SELL 7000.50 x20 from t=1.5 s.',
        copy.deepcopy(EQUITY_BOOKS)),
    'schedule-cl': scenario(
        'Engine demo TWAP/static-VWAP on LAB:CL:M03: SELL 12 @ 70.00 from t=1.5 s, enough '
        'for one 10-lot parent (gross cap 1,000,000 USD admits at most 14 CL lots).',
        [place('m03-ask', M03, 'SELL', '70', 12)]),
    'schedule-nes': scenario(
        'Engine demo TWAP/static-VWAP E=27 on LAB:NES:DEC26 (segment 2): SELL 60 @ '
        '7000.50 from t=1.5 s, enough for a 27-lot TWAP and a 27-lot VWAP parent.',
        [place('nes-ask', NES, 'SELL', '7000.50', 60)]),
    'fence-uncovered': scenario(
        'Engine demo fail-closed wave reconciliation: M03 SELL 5 @ 70.00 from t=1.5 s and '
        'a marker M01 SELL 1 @ 80.00 at t=2.5 s; from t=2.501 s every packet of the CL '
        'native incremental (101) and snapshot (301) channels is lost on both paths. An '
        'immediate BUY 1 M03 submitted after the marker is visible fills privately, but '
        'the public depletion its PublicationFence names never reaches the receiver, so '
        'the wave must become BLOCKED (FENCE_NOT_COVERED) with its holds kept.',
        [place('m03-ask', M03, 'SELL', '70', 5),
         place('marker', M01, 'SELL', '80', 1, MARKER_NS),
         feed_loss(CL_INCREMENTAL, 'INCREMENTAL', SILENCE_NS),
         feed_loss(CL_SNAPSHOT, 'SNAPSHOT', SILENCE_NS)]),
    'gap-unrecovered': scenario(
        'Engine demo unrecovered receiver gap: every packet of the CL native definition loop '
        '(201) is lost on both paths from t=0, before the first loop, for the whole run; '
        'from t=1.5 s 300 one-lot M03 SELL @ 70.00 offers (2 ms apart) push more than 256 '
        'CL incremental packets past a FROM_PACKET_ONE receiver that cannot apply them. Its '
        'startup successor bound (256) is crossed, so it must record a channel-wide '
        'DEFINITION_STARTUP_BOUND gap at packet 1 that no recovery can cover (installation '
        'needs verified definitions; the owner never committed, so no snapshot loop can '
        'anchor; ALRC V1 recovery is refused as RECOVERY_CONTRACT_UNAVAILABLE); the engine '
        'must never reach RUNNING or route.',
        [definition_loss(0)] + flood()),
    'gap-post-running': scenario(
        'Engine demo market-data loss after RUNNING: M03 SELL 12 @ 70.00 from t=1.5 s; from '
        't=3.0 s to the end every packet of the CL native incremental channel (101) is lost '
        'on both paths, and an M01 SELL 1 @ 80.00 published at t=3.2 s is lost with it (the '
        "channel's last packet; the CL snapshot loop still advertises it). A TWAP parent whose "
        'first slice filled before the loss must not dispatch any later slice: the receiver '
        'cannot repair the hole (A and B both lost, ALRC V1 recovery refused), so the CL '
        'owner fails closed.',
        [place('m03-ask', M03, 'SELL', '70', 12),
         feed_loss(CL_INCREMENTAL, 'INCREMENTAL', LOSS_NS),
         place('lost', M01, 'SELL', '80', 1, LOST_NS)]),
    'deep-depth2': shifted(DEEP / 'depth2.scenario.json'),
    'deep-depth1': shifted(DEEP / 'depth1.scenario.json'),
    'fence-missing': scenario(
        'Engine demo missing publication fence (atlas-scenario/2, tag three): FENCE_DROP '
        'endpoint 1 count 1 at t=1.5 s, before any engine order, then M03 SELL 5 @ 70.00. '
        "The engine's one BUY 1 child trades and ends with no PublicationFence, so its "
        'wave must become BLOCKED (FENCE_MISSING) with holds kept and the fill credited.',
        [fence_drop(CL_ENDPOINT, 1, 0), place('m03-ask', M03, 'SELL', '70', 5)],
        version='atlas-scenario/2'),
    'late-group': scenario(
        'Engine demo late execution group (atlas-scenario/2, tag three): M03 SELL 5 @ 70.00 '
        "from t=1.5 s and LATE_GROUP endpoint 1 at t=11.5 s, long after the engine's BUY 1 "
        'child filled and its parent ended FILLED. The repeated execution (new ID, '
        'cumulative 2 of an original 1) must be quarantined, changing no engine economics.',
        [place('m03-ask', M03, 'SELL', '70', 5), late_group(CL_ENDPOINT, LATE_GROUP_NS)],
        version='atlas-scenario/2'),
    'late-group-within': scenario(
        'Engine demo late execution group within the original order (atlas-scenario/2, '
        'tag three; times are absolute scenario time): M03 SELL 2 and SELL 3 @ 70.00 from '
        't=1.5 s; FORWARDING_HOLD endpoint 1 delays client frames by 1.5 s from t=1.5 s '
        "to t=4.5 s; the 3-lot offer is cancelled at t=2.9 s, while the engine's BUY 5 "
        'IOC child is held, so it fills 2 and its remainder is cancelled; LATE_GROUP '
        'endpoint 1 at t=11.5 s repeats that '
        'group as cumulative 4 of the original 5, which the ledger posts and the core must '
        'treat as execution after a terminal child.',
        [forwarding_hold(CL_ENDPOINT, HOLD_NS, 0),
         place('m03-a', M03, 'SELL', '70', 2), place('m03-b', M03, 'SELL', '70', 3),
         cancel('m03-b', WITHIN_CANCEL_NS),
         forwarding_hold(CL_ENDPOINT, 0, WITHIN_RELEASE_NS),
         late_group(CL_ENDPOINT, LATE_GROUP_NS)],
        version='atlas-scenario/2'),
}
# Bundles promoted to the tag-three owning contract (see the module docstring).
TAG_THREE = {'fence-missing', 'late-group', 'late-group-within'}
OWNING_THREE = 'atlas-contracts/3.0.0'


def encoded(value):
    """The project's compact sorted UTF-8 JSON with a terminal newline (fixture bytes)."""
    return json.dumps(value, sort_keys=True, separators=(',', ':'),
                      ensure_ascii=False).encode() + b'\n'


def reference(base, role, path):
    """Exact artifact reference of the bytes now on disk under `base`."""
    data = (base / path).read_bytes()
    return {'role': role, 'path': path, 'length': str(len(data)),
            'sha256': hashlib.sha256(data).hexdigest()}


def index_root(artifacts):
    """The shared bundle root: SHA-256 of the path-sorted path/length/sha256 index."""
    index = [{k: a[k] for k in ('path', 'length', 'sha256')}
             for a in sorted(artifacts, key=lambda a: a['path'].encode())]
    return hashlib.sha256(json.dumps(index, sort_keys=True,
                                     separators=(',', ':')).encode()).hexdigest()


def replace_ref(artifacts, role, new):
    """Swap the single artifact of `role` for `new`, keeping list order."""
    hits = [i for i, a in enumerate(artifacts) if a['role'] == role]
    if len(hits) != 1:
        raise SystemExit(f'expected exactly one {role} artifact, found {len(hits)}')
    artifacts[hits[0]] = new


def promote_tag_three(dest, configuration, manifest, bundle):
    """Move one bundle's owning artifacts to tag three with scenario format two.

    Mutates the parsed configuration, run manifest and bundle index in place (the caller
    then reseals the scenario, configuration, index root and receiver companion) and
    copies the three trusted v3 schemas from `contracts/` into `dest`. Native recovery
    stays V1; see the module docstring.
    """
    for name in ('shared-v3.schema.json', 'scenario-v2.schema.json'):
        shutil.copyfile(CONTRACTS / name, dest / name)
    shutil.copyfile(CONTRACTS / 'schemas/foundations-v3.schema.json',
                    dest / 'foundations-v3.schema.json')
    (dest / 'scenario-v1.schema.json').unlink()  # bound by nothing once format two is bound
    for document in (configuration, manifest):
        document['schema_version'] = OWNING_THREE
        document['software']['contract_version'] = OWNING_THREE
        document['software']['config_version'] = '3'
        document['scenario_binding']['format_version'] = 'atlas-scenario/2'
    bundle['schema_version'] = OWNING_THREE
    for artifacts in (manifest['artifacts'], bundle['artifacts']):
        replace_ref(artifacts, 'SHARED_SCHEMA',
                    reference(dest, 'SHARED_SCHEMA', 'shared-v3.schema.json'))
        replace_ref(artifacts, 'SCENARIO_SCHEMA',
                    reference(dest, 'SCENARIO_SCHEMA', 'scenario-v2.schema.json'))
    replace_ref(manifest['artifacts'], 'CONFIG_SCHEMA',
                reference(dest, 'CONFIG_SCHEMA', 'foundations-v3.schema.json'))


def build(name, document, out):
    """Write one bundle directory `out/name` binding `document` as its SCENARIO."""
    dest = out / name
    if dest.exists():
        shutil.rmtree(dest)
    shutil.copytree(PUBLISHER, dest)
    (dest / 'scenarios/empty.json').unlink()
    scenario_path = f'scenarios/{name}.json'
    (dest / scenario_path).write_bytes(encoded(document))

    # Normalized settings (native depth, matching, background, feeds, policies) are a
    # separate identity from the scenario bytes; the loader recomputes and compares it.
    catalog = json.loads((dest / 'foundation/catalog.json').read_bytes())
    configuration = json.loads((dest / 'configuration.json').read_bytes())
    manifest = json.loads((dest / 'run-manifest.json').read_bytes())
    bundle = json.loads((dest / 'bundle.json').read_bytes())
    if name in TAG_THREE:
        promote_tag_three(dest, configuration, manifest, bundle)
    effective = effective_settings(document, catalog, configuration)
    configuration['scenario_binding']['effective_configuration_sha256'] = effective
    (dest / 'configuration.json').write_bytes(encoded(configuration))

    manifest['scenario_binding']['effective_configuration_sha256'] = effective
    replace_ref(manifest['artifacts'], 'SCENARIO', reference(dest, 'SCENARIO', scenario_path))
    (dest / 'run-manifest.json').write_bytes(encoded(manifest))

    replace_ref(bundle['artifacts'], 'SCENARIO', reference(dest, 'SCENARIO', scenario_path))
    replace_ref(bundle['artifacts'], 'CONFIGURATION',
                reference(dest, 'CONFIGURATION', 'configuration.json'))
    bundle['root'] = index_root(bundle['artifacts'])
    (dest / 'bundle.json').write_bytes(encoded(bundle))

    binding = json.loads((dest / 'receiver-binding.json').read_bytes())
    binding['source_run_manifest'] = reference(dest, 'SOURCE_RUN_MANIFEST', 'run-manifest.json')
    binding['shared_bundle'] = reference(dest, 'SOURCE_SHARED_BUNDLE', 'bundle.json')
    binding['shared_bundle_root'] = bundle['root']
    binding['market_configuration_sha256'] = reference(dest, 'CONFIGURATION',
                                                       'configuration.json')['sha256']
    binding['scenario_sha256'] = reference(dest, 'SCENARIO', scenario_path)['sha256']
    (dest / 'receiver-binding.json').write_bytes(encoded(binding))
    return {'bundle': name, 'root': bundle['root'],
            'scenario_sha256': binding['scenario_sha256'],
            'effective_configuration_sha256': effective,
            'owning': bundle['schema_version'], 'format': document['schema_version'],
            'native_depth': int(document.get('native_depth', '1')),
            'first_event_ns': min(int(e['time_ns']) for e in document['events'])}


def generate(out):
    """Write every bundle under `out` and return their identities."""
    out.mkdir(parents=True, exist_ok=True)
    return [build(name, document, out) for name, document in BUNDLES.items()]


def differences(left, right, prefix):
    """Paths (under `prefix`) whose presence or bytes differ between two directory trees."""
    comparison = filecmp.dircmp(left, right)
    _, mismatch, errors = filecmp.cmpfiles(left, right, comparison.common_files, shallow=False)
    found = [f'{prefix}/{p}' for p in
             comparison.left_only + comparison.right_only + mismatch + errors]
    for sub in comparison.common_dirs:
        found += differences(left / sub, right / sub, f'{prefix}/{sub}')
    return found


def main():
    """Generate (default) or verify (--check) the committed demo bundles."""
    parser = argparse.ArgumentParser()
    parser.add_argument('--check', action='store_true',
                        help='regenerate into a temporary directory and compare bytes')
    args = parser.parse_args()
    if not args.check:
        for row in generate(OUT):
            print(json.dumps(row, sort_keys=True))
        return 0
    with tempfile.TemporaryDirectory() as temporary:
        fresh = Path(temporary) / 'bundles'
        generate(fresh)
        bad = []
        for name in BUNDLES:
            if not (OUT / name).is_dir():
                bad.append(name + ' (missing)')
                continue
            bad += differences(OUT / name, fresh / name, name)
    for path in bad:
        print('DIFFERS ' + path)
    print('bundles reproducible' if not bad else 'bundles differ from make_bundles.py')
    return 0 if not bad else 1


if __name__ == '__main__':
    sys.exit(main())
