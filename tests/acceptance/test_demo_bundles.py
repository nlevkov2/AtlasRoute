#!/usr/bin/env python3
"""Static acceptance checks of the engine-demo fixture bundles and their expectations.

Purpose
    Verify, without building or running anything, that every bundle under
    `scenarios/engine-demo/bundles/` is admissible by construction and that the hand
    expectations in `scenarios/engine-demo/expectations.py` rest on the catalog terms
    they claim. This is an independent re-derivation: it re-hashes bytes on disk and
    recomputes identities with its own code rather than calling `make_bundles.py`
    (except for the byte-reproducibility check, which runs its `--check` mode).

What is checked, per bundle
    * every `bundle.json` artifact reference matches the bytes on disk, and the index
      root is the SHA-256 of the path-sorted path/length/sha256 index (the loader's
      HASH_MISMATCH conditions);
    * `run-manifest.json` binds the same SCENARIO bytes and both it and
      `configuration.json` carry the effective-configuration hash recomputed here from
      the scenario's native depth/matching/background/feeds and the run policies;
    * `receiver-binding.json` names that scenario, configuration, bundle and manifest;
    * every artifact other than the scenario, configuration, manifest, bundle index and
      receiver binding is byte-identical to the committed publisher bundle (no economic,
      limit, channel or identity drift);
    * every scenario event happens at or after 1.5 s (after the first two definition
      loops), except gap-unrecovered's definition-loss fault at t=0, PLACE prices lie on
      the instrument's tick grid inside its price band and catalog guards, and quantities
      are positive integers;
    * the deep-demo bundles are the migrated v2 scenarios with times shifted by 1.5 s;
    * fence-uncovered and gap-unrecovered carry exactly their documented FEED faults, and
      gap-unrecovered's flood exceeds the receiver's startup successor bound read from the
      bundle's own limits (with expectations.GAP agreeing with the bundle);
    * gap-post-running carries one CL incremental loss (total, both paths, never lifted)
      that swallows exactly one later offer, timed between the first and second TWAP bins
      (with expectations.GAP_POST_RUNNING agreeing).
    And once: the catalog terms copied into expectations.py (fees, margins, anchors,
    multipliers, caps, initial cash, volume profile) equal the committed catalog files.

Usage
    python3.12 tests/acceptance/test_demo_bundles.py      (exit 0 = all checks passed)
"""
import hashlib
import json
import subprocess
import sys
from fractions import Fraction
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
DEMO = ROOT / 'scenarios/engine-demo'
PUBLISHER = ROOT / 'scenarios/catalog-contract-v2/publisher'
DEEP = ROOT / 'scenarios/ticker-plant/deep-demo/v2'
sys.path.insert(0, str(DEMO))
import expectations as X  # noqa: E402

# Files a demo bundle is allowed to differ in from the publisher bundle.
REBOUND = {'bundle.json', 'configuration.json', 'run-manifest.json', 'receiver-binding.json'}
OFFSET_NS = 1_500_000_000
FAILURES = []


def check(label, ok):
    """Record one check result and print it."""
    print(('PASS ' if ok else 'FAIL ') + label)
    if not ok:
        FAILURES.append(label)


def sha(data):
    """Hex SHA-256 of bytes."""
    return hashlib.sha256(data).hexdigest()


def compact(value):
    """Compact sorted JSON bytes (no trailing newline): the hashing form of settings."""
    return json.dumps(value, sort_keys=True, separators=(',', ':'), ensure_ascii=False).encode()


def rational(value):
    """Catalog {n, d} rational as an exact Fraction."""
    return Fraction(int(value['n']), int(value['d']))


def effective_hash(scenario, catalog, configuration):
    """Independent restatement of the loader's normalized scenario settings hash."""
    selection = set(configuration['selection']['instrument_ids'])
    matching = {i['id']: i['matching_policy'] for i in catalog['instruments']
                if i['id'] in selection}
    matching.update(scenario.get('matching', {}))
    background = scenario.get('background')
    feeds = scenario.get('public_feeds')
    assert background is None and feeds is None, 'demo scenarios carry no background/feeds'
    settings = {'native_depth': int(scenario.get('native_depth', '1')), 'matching': matching,
                'implied_tie_order': scenario.get('implied_tie_order', 'STANDARD'),
                'background': None, 'public_feeds': None}
    for key in ('correction_policy', 'correction_fee_policy', 'futures_cash_policy'):
        settings[key] = configuration[key]
    return sha(compact(settings))


def files(base):
    """Relative path -> bytes for every file under `base`."""
    return {str(p.relative_to(base)): p.read_bytes() for p in base.rglob('*') if p.is_file()}


def check_bundle(directory, catalog_by_id):
    """All static admissibility checks for one bundle directory."""
    name = directory.name
    bundle = json.loads((directory / 'bundle.json').read_bytes())
    for artifact in bundle['artifacts']:
        data = (directory / artifact['path']).read_bytes()
        if str(len(data)) != artifact['length'] or sha(data) != artifact['sha256']:
            check(f'{name}: artifact {artifact["path"]} matches its reference', False)
    check(f'{name}: every bundle artifact matches its exact-bytes reference', True)
    index = [{k: a[k] for k in ('path', 'length', 'sha256')}
             for a in sorted(bundle['artifacts'], key=lambda a: a['path'].encode())]
    check(f'{name}: bundle root is the index hash', sha(compact(index)) == bundle['root'])
    scenarios = [a for a in bundle['artifacts'] if a['role'] == 'SCENARIO']
    check(f'{name}: exactly one SCENARIO artifact', len(scenarios) == 1)
    scenario_ref = scenarios[0]
    scenario_bytes = (directory / scenario_ref['path']).read_bytes()
    scenario = json.loads(scenario_bytes)

    configuration = json.loads((directory / 'configuration.json').read_bytes())
    manifest = json.loads((directory / 'run-manifest.json').read_bytes())
    catalog = json.loads((directory / 'foundation/catalog.json').read_bytes())
    expected_effective = effective_hash(scenario, catalog, configuration)
    check(f'{name}: configuration effective hash recomputed',
          configuration['scenario_binding']['effective_configuration_sha256']
          == expected_effective)
    check(f'{name}: run-manifest effective hash recomputed',
          manifest['scenario_binding']['effective_configuration_sha256'] == expected_effective)
    manifest_scenarios = [a for a in manifest['artifacts'] if a['role'] == 'SCENARIO']
    check(f'{name}: run-manifest binds the same scenario bytes',
          len(manifest_scenarios) == 1 and manifest_scenarios[0] == scenario_ref)

    binding = json.loads((directory / 'receiver-binding.json').read_bytes())
    config_bytes = (directory / 'configuration.json').read_bytes()
    manifest_bytes = (directory / 'run-manifest.json').read_bytes()
    bundle_bytes = (directory / 'bundle.json').read_bytes()
    check(f'{name}: receiver binding names the scenario',
          binding['scenario_sha256'] == sha(scenario_bytes))
    check(f'{name}: receiver binding names the configuration',
          binding['market_configuration_sha256'] == sha(config_bytes))
    check(f'{name}: receiver binding names the bundle bytes and root',
          binding['shared_bundle']['sha256'] == sha(bundle_bytes)
          and binding['shared_bundle']['length'] == str(len(bundle_bytes))
          and binding['shared_bundle_root'] == bundle['root'])
    check(f'{name}: receiver binding names the run manifest',
          binding['source_run_manifest']['sha256'] == sha(manifest_bytes)
          and binding['source_run_manifest']['length'] == str(len(manifest_bytes)))

    # Only the scenario and the identities derived from it may differ from the publisher.
    mine, original = files(directory), files(PUBLISHER)
    extra = set(mine) - set(original) - {scenario_ref['path']}
    missing = set(original) - set(mine) - {'scenarios/empty.json'}
    changed = {p for p in set(mine) & set(original) if mine[p] != original[p]} - REBOUND
    check(f'{name}: no file outside the rebound set differs from the publisher bundle '
          f'(extra {sorted(extra)}, missing {sorted(missing)}, changed {sorted(changed)})',
          not extra and not missing and not changed)
    # Within the rebound files, only the documented fields may change.
    for path, allowed in [('configuration.json', {'scenario_binding'}),
                          ('run-manifest.json', {'scenario_binding', 'artifacts'}),
                          ('bundle.json', {'artifacts', 'root'}),
                          ('receiver-binding.json', {'scenario_sha256', 'shared_bundle',
                                                     'shared_bundle_root',
                                                     'source_run_manifest',
                                                     'market_configuration_sha256'})]:
        a, b = json.loads(mine[path]), json.loads(original[path])
        drift = {k for k in set(a) | set(b) if a.get(k) != b.get(k)} - allowed
        check(f'{name}: {path} differs only in {sorted(allowed)} (drift {sorted(drift)})',
              not drift)

    # Event timing and order validity against the catalog. The single documented
    # exception is gap-unrecovered's definition-loop FEED fault at t=0, which must precede
    # the first loop (checked in detail by check_gap_bundle).
    early = [e for e in scenario['events'] if int(e['time_ns']) < OFFSET_NS
             and not (name == 'gap-unrecovered' and e['type'] == 'FAULT'
                      and e['feed'] == 'DEFINITION')]
    times = [int(e['time_ns']) for e in scenario['events'] if e['type'] != 'FAULT'
             or name != 'gap-unrecovered']
    check(f'{name}: every event at or after 1.5 s apart from documented definition-loss '
          f'faults (first other event at {min(times)} ns, {len(early)} early)', not early)
    for event in scenario['events']:
        if event['type'] != 'PLACE':
            continue
        spec = catalog_by_id[event['instrument']]
        price = Fraction(event['price'])
        band = spec['pricing']['bands'][0]
        on_grid = ((price - rational(band['origin'])) / rational(band['step'])).denominator == 1
        inside = rational(band['lower']) <= price < rational(band['upper'])
        guards = (rational(spec['admission']['sell_guard']) <= price
                  <= rational(spec['admission']['buy_guard']))
        quantity = int(event['quantity'])
        check(f"{name}: {event['ref']} {event['side']} {event['quantity']} @ {event['price']} "
              f'on tick grid, inside band and guards, positive integer quantity',
              on_grid and inside and guards and quantity > 0)


def check_deep():
    """Deep-demo bundles are the migrated scenarios shifted by 1.5 s, otherwise equal."""
    for depth in ('depth1', 'depth2'):
        source = json.loads((DEEP / f'{depth}.scenario.json').read_bytes())
        bound = json.loads((DEMO / f'bundles/deep-{depth}/scenarios/deep-{depth}.json')
                           .read_bytes())
        same = len(source['events']) == len(bound['events']) and all(
            {k: v for k, v in a.items() if k != 'time_ns'} ==
            {k: v for k, v in b.items() if k != 'time_ns'} and
            int(b['time_ns']) == int(a['time_ns']) + OFFSET_NS
            for a, b in zip(source['events'], bound['events']))
        check(f'deep-{depth}: migrated events preserved in order, times + 1.5 s', same)
        check(f'deep-{depth}: native_depth preserved ({bound.get("native_depth", "1")})',
              bound.get('native_depth', '1') == source.get('native_depth', '1'))


def check_fence_bundle():
    """fence-uncovered: total loss on the CL native incremental and snapshot channels,
    strictly after the marker offer and the M03 offer, both on that same native owner.

    The channel/kind pairs are read from the bundle's own configuration (native channel
    whose instrument list includes M01 and M03), not from make_bundles.py constants.
    """
    directory = DEMO / 'bundles/fence-uncovered'
    scenario = json.loads((directory / 'scenarios/fence-uncovered.json').read_bytes())
    configuration = json.loads((directory / 'configuration.json').read_bytes())
    owner = next(c for c in configuration['channels'] if 'native' in c
                 and {X.CL_M01, X.CL_M03} <= set(c['native']['instrument_ids']))
    kinds = {str(owner['id']): 'INCREMENTAL',
             str(owner['native']['snapshot_channel_id']): 'SNAPSHOT'}
    faults = [e for e in scenario['events'] if e['type'] == 'FAULT']
    places = [e for e in scenario['events'] if e['type'] == 'PLACE']
    check(f'fence-uncovered: FEED faults on exactly the CL native incremental and snapshot '
          f'channels {kinds} ({[(f["channel"], f["feed"]) for f in faults]})',
          sorted((f['channel'], f['feed']) for f in faults) == sorted(kinds.items()))
    check('fence-uncovered: every fault is total loss on both paths with no delay/jitter',
          all(f['fault'] == 'FEED' and f['path'] == 'BOTH' and f['loss_bp'] == '10000'
              and f['delay_ns'] == '0' and f['jitter_ns'] == '0' for f in faults))
    last_place = max(int(e['time_ns']) for e in places)
    check('fence-uncovered: silence starts after every offer is published (marker last)',
          all(int(f['time_ns']) > last_place for f in faults)
          and max(places, key=lambda e: int(e['time_ns']))['ref'] == 'marker')
    check('fence-uncovered: the M03 offer and the marker are on that native owner',
          {e['instrument'] for e in places} <= set(owner['native']['instrument_ids']))


def check_gap_bundle():
    """gap-unrecovered: whole-run total loss of the CL definition loop from t=0 plus a flood
    of one-lot M03 offers larger than the receiver's startup successor bound.

    The owner, its definition channel and the bound are read from the bundle's own
    configuration and limits, not from make_bundles.py; expectations.GAP must agree.
    """
    directory = DEMO / 'bundles/gap-unrecovered'
    scenario = json.loads((directory / 'scenarios/gap-unrecovered.json').read_bytes())
    configuration = json.loads((directory / 'configuration.json').read_bytes())
    limits = json.loads((directory / 'limits.json').read_bytes())
    owner = next(c for c in configuration['channels'] if 'native' in c
                 and X.CL_M03 in c['native']['instrument_ids'])
    bound = int(limits['successor_packets'])
    faults = [e for e in scenario['events'] if e['type'] == 'FAULT']
    places = [e for e in scenario['events'] if e['type'] == 'PLACE']
    check(f"gap-unrecovered: exactly one fault, a FEED DEFINITION fault on the M03 owner's "
          f"definition channel {owner['native']['definition_channel_id']} "
          f"({[(f['channel'], f['feed']) for f in faults]})",
          [(f['fault'], f['channel'], f['feed']) for f in faults] ==
          [('FEED', str(owner['native']['definition_channel_id']), 'DEFINITION')])
    check('gap-unrecovered: the fault is total loss on both paths, no delay/jitter, at t=0 '
          '(before the first definition loop) and never lifted',
          all(f['path'] == 'BOTH' and f['loss_bp'] == '10000' and f['delay_ns'] == '0'
              and f['jitter_ns'] == '0' and f['time_ns'] == '0' for f in faults))
    times = [int(e['time_ns']) for e in places]
    check(f'gap-unrecovered: {len(places)} offers > successor bound {bound}, all SELL 1 @ 70 on '
          f'M03 at strictly increasing times, and nothing else is scheduled',
          len(places) > bound and len(places) + len(faults) == len(scenario['events'])
          and all(e['instrument'] == X.CL_M03 and e['side'] == 'SELL' and e['price'] == '70'
                  and e['quantity'] == '1' for e in places)
          and times == sorted(set(times)))
    healthy = [c['id'] for c in configuration['channels'] if 'native' in c
               and X.ES in c['native']['instrument_ids']]
    check(f"gap-unrecovered: expectations.GAP owner {X.GAP['owner']}, bound "
          f"{X.GAP['successor_packets']} (trigger {X.GAP['trigger_packet']}) and healthy owner "
          f"{X.GAP['healthy_owners']} match the bundle ({owner['id']}, {bound}, {healthy})",
          X.GAP['owner'] == owner['id'] and X.GAP['successor_packets'] == bound
          and X.GAP['trigger_packet'] == bound + 1
          and list(X.GAP['healthy_owners']) == healthy)
    check(f"gap-unrecovered: the owner's recovery mode is {owner['native']['recovery_mode']} "
          f"(the V1 ALRC aggregate the receiver refuses, expectations.GAP recovery_failure)",
          owner['native']['recovery_mode'] == 'LAB_ALRC_NATIVE_CUT_V1'
          and X.GAP['recovery_failure'] == 'RECOVERY_CONTRACT_UNAVAILABLE')


def check_gap_post_running_bundle():
    """gap-post-running: one CL incremental loss on both paths, open to the end of the run,
    that starts after the engine's first TWAP slice can fill and swallows exactly one
    packet, the channel's last, early enough that the next snapshot loop exposes the hole
    (withdrawing the owner) well before the second TWAP bin.

    The owner, its snapshot interval and recovery mode are read from the bundle's own
    configuration, not from make_bundles.py; expectations.GAP_POST_RUNNING must agree.
    """
    name = 'gap-post-running'
    directory = DEMO / f'bundles/{name}'
    scenario = json.loads((directory / f'scenarios/{name}.json').read_bytes())
    configuration = json.loads((directory / 'configuration.json').read_bytes())
    owner = next(c for c in configuration['channels'] if 'native' in c
                 and X.CL_M03 in c['native']['instrument_ids'])
    want = X.GAP_POST_RUNNING
    events = scenario['events']
    faults = [e for e in events if e['type'] == 'FAULT']
    places = [e for e in events if e['type'] == 'PLACE']
    check(f"{name}: exactly one fault, total FEED INCREMENTAL loss on the M03 owner's channel "
          f"{owner['id']}, both paths, no delay/jitter, never lifted "
          f"({[(f['channel'], f['feed'], f['loss_bp'], f['path']) for f in faults]})",
          [(f['fault'], f['channel'], f['feed'], f['loss_bp'], f['path'], f['delay_ns'],
            f['jitter_ns']) for f in faults] ==
          [('FEED', str(owner['id']), 'INCREMENTAL', '10000', 'BOTH', '0', '0')])
    kinds = [(e['type'], e.get('ref')) for e in events]
    check(f'{name}: order is offer, loss, lost offer and nothing else ({kinds})',
          kinds == [('PLACE', 'm03-ask'), ('FAULT', None), ('PLACE', 'lost')])
    times = [int(e['time_ns']) for e in events]
    check(f'{name}: events in strictly increasing time order', times == sorted(set(times)))
    ask, lost = places[0], places[-1]
    check(f"{name}: M03 SELL {ask['quantity']} @ {ask['price']} at 1.5 s covers the "
          f"{want['target']}-lot parent", ask['instrument'] == X.CL_M03
          and ask['side'] == 'SELL' and ask['price'] == '70' and
          int(ask['quantity']) >= want['target'] and int(ask['time_ns']) == OFFSET_NS)
    loss = int(faults[0]['time_ns'])
    interval = int(owner['native']['snapshot_interval_ns'])
    second_bin = OFFSET_NS + want['bin_seconds'] * 1_000_000_000
    # The first slice is released when the offer becomes visible (t >= 1.5 s), the second
    # one bin later. The loss must leave >= 1 s for the first fill, and the next snapshot
    # loop after the lost offer (<= one interval later) must still precede the earliest
    # second bin by >= 1 s. No recovery time is budgeted: the owner is withdrawn (and its
    # candidates invalidated) at that loop's tail evidence, before any recovery attempt;
    # the episode's own length (up to 3 x 2 s attempts + 100/200 ms backoff by the
    # receiver's fixed policy) does not affect dispatch.
    check(f'{name}: the loss opens >= 1 s after the offer and the lost offer plus one snapshot '
          f'interval ({interval} ns) stays >= 1 s before the earliest second bin ({loss}, '
          f'{lost["time_ns"]}, {second_bin})',
          loss - OFFSET_NS >= 1_000_000_000 and loss < int(lost['time_ns'])
          and second_bin - (int(lost['time_ns']) + interval) >= 1_000_000_000)
    check(f'{name}: every offer is on the faulted native owner',
          {e['instrument'] for e in places} <= set(owner['native']['instrument_ids']))
    healthy = [c['id'] for c in configuration['channels'] if 'native' in c
               and X.ES in c['native']['instrument_ids']]
    check(f"{name}: expectations.GAP_POST_RUNNING owner {want['owner']} and healthy owner "
          f"{want['healthy_owners']} match the bundle ({owner['id']}, {healthy}); recovery "
          f"mode {owner['native']['recovery_mode']} is the refused V1 ALRC aggregate",
          want['owner'] == owner['id'] and list(want['healthy_owners']) == healthy
          and owner['native']['recovery_mode'] == 'LAB_ALRC_NATIVE_CUT_V1'
          and want['recovery_failure'] == 'RECOVERY_CONTRACT_UNAVAILABLE')


def check_expectation_terms():
    """Catalog terms copied into expectations.py equal the committed catalog."""
    foundation = PUBLISHER / 'foundation'
    catalog = json.loads((foundation / 'catalog.json').read_bytes())
    by_id = {i['id']: i for i in catalog['instruments']}
    anchors = {a['id']: rational(a['value']) for a in catalog['anchors']}
    fees = {f['id']: f for f in json.loads((foundation / 'fees-margin.json').read_bytes())['fees']}
    policy = fees[1]
    check('fee policy 1: 1 USD per unit, cumulative, minimum 0, posting scale 2, ties even',
          rational(policy['per_unit']) == X.FEE_PER_CONTRACT and policy['cumulative']
          and rational(policy['minimum']) == 0 and policy['posting_scale'] == X.FEE_POSTING_SCALE
          and policy['rounding'] == 'NEAREST_TIES_EVEN' and policy['currency'] == 1)
    for instrument in X.MARGIN:
        spec = by_id[instrument]
        admission = spec['admission']
        multiplier = rational(spec['multiplier'])
        anchor = anchors[admission['reference']]
        step = rational(spec['quantity']['step'])
        check(f'{spec["aliases"][0]}: fee policy 1, margin {X.MARGIN[instrument]}, '
              f'reference gross {X.REFERENCE_GROSS[instrument]}',
              admission['fee_policy'] == 1
              and Fraction(admission['margin']['amount']) == X.MARGIN[instrument]
              and anchor * multiplier * step == X.REFERENCE_GROSS[instrument])
    configuration = json.loads((PUBLISHER / 'configuration.json').read_bytes())
    limits = configuration['account_limits']
    check('account caps and initial cash as expectations.py states',
          Fraction(limits['gross_cap']['amount']) == X.GROSS_CAP
          and Fraction(limits['margin_cap']['amount']) == X.MARGIN_CAP
          and Fraction(configuration['authoritative']['futures_cash']['amount'])
          == X.INITIAL_CASH
          and configuration['futures_cash_policy'] == 'FEES_ONLY_NO_SETTLEMENT_V1')
    volumes = json.loads((foundation / 'volumes.json').read_bytes())['volumes']
    weights = [rational(b) for b in volumes[0]['bins']]
    check('catalog static VWAP profile is [0.1, 0.2, 0.4, 0.3] (integer weights 1:2:4:3)',
          weights == [Fraction(1, 10), Fraction(1, 5), Fraction(2, 5), Fraction(3, 10)])
    holdings = json.loads((foundation / 'holdings-scenarios.json').read_bytes())
    substitution = next(s for s in holdings['substitutions']
                        if s['id'] == 'LAB:SP500_DENOMINATIONS')
    check('basis 201 denominations ES/MES/NES = 100/10/1 atoms',
          substitution['basis'] == 201 and
          dict(zip(substitution['instruments'], [rational(p) for p in substitution['progress']]))
          == {k: Fraction(v) for k, v in X.NANO_ATOMS.items()})


def main():
    """Run every static check; exit 0 only when all pass."""
    catalog = json.loads((PUBLISHER / 'foundation/catalog.json').read_bytes())
    by_id = {i['id']: i for i in catalog['instruments']}
    directories = sorted(p for p in (DEMO / 'bundles').iterdir() if p.is_dir())
    check(f'demo bundles present ({len(directories)})', len(directories) >= 8)
    for directory in directories:
        check_bundle(directory, by_id)
    check_deep()
    check_fence_bundle()
    check_gap_bundle()
    check_gap_post_running_bundle()
    check_expectation_terms()
    reproducible = subprocess.run([sys.executable, str(DEMO / 'make_bundles.py'), '--check'],
                                  capture_output=True, text=True)
    check('bundles are byte-reproducible from make_bundles.py', reproducible.returncode == 0)
    print(f'{len(FAILURES)} failure(s)')
    return 1 if FAILURES else 0


if __name__ == '__main__':
    sys.exit(main())
