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
      (with expectations.GAP_POST_RUNNING agreeing);
    * owning tag and scenario format: the tag-three bundles (fence-missing, late-group,
      late-group-within) say `atlas-contracts/3.0.0` in bundle, configuration and run manifest, bind
      `atlas-scenario/2` in the configuration and the document, carry byte copies of
      `contracts/shared-v3.schema.json`, `contracts/scenario-v2.schema.json` and
      `contracts/schemas/foundations-v3.schema.json` bound as SHARED_SCHEMA,
      SCENARIO_SCHEMA and (manifest) CONFIG_SCHEMA, drop the unbound scenario-v1 schema,
      keep every native owner on recovery mode V1 with no recovery schema hash or
      NATIVE_RECOVERY_SCHEMA, and differ from the publisher only in those fields; every
      other bundle stays tag two / atlas-scenario/1 with no such file;
    * fence-missing carries exactly one FENCE_DROP (endpoint 1, count 1) at 1.5 s, at or
      before the offer, and late-group exactly one LATE_GROUP on endpoint 1 at least 5 s
      after the offer, each on the M03 endpoint from the catalog (expectations agreeing);
    * late-group-within holds endpoint-1 client frames (FORWARDING_HOLD, below the
      simulator gateway's silence limit from the bundle's own heartbeat settings) from
      before its two M03 offers (SELL 2 + SELL 3 @ 70 at 1.5 s), cancels the 3-lot offer
      inside the hold, ends the hold after the cancel and fires LATE_GROUP >= 5 s after
      the offer; the expected late cumulative (twice the surviving offer) stays within the
      child's original (the visible total), as expectations.LATE_GROUP_WITHIN says.
    With `--probe PATH` (the built `atlas-contract-probe`), every bundle is also loaded by
    the real core: `--shared bundle.json` must admit it with the committed index root and
    `--run-contract-only run-manifest.json` must admit its run manifest. Without a probe
    those checks are reported as NOT RUN, never as passed.
    And once: the catalog terms copied into expectations.py (fees, margins, anchors,
    multipliers, caps, initial cash, volume profile) equal the committed catalog files.

Usage
    python3.12 tests/acceptance/test_demo_bundles.py [--probe build/linux-debug/atlas-contract-probe]
    (exit 0 = all checks passed)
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
# Bundles bound to the proposed tag-three owning contract and atlas-scenario/2.
TAG_THREE = {'fence-missing', 'late-group', 'late-group-within'}
OWNING = {2: 'atlas-contracts/2.0.0', 3: 'atlas-contracts/3.0.0'}
# Tag-three schema copies: bundle path -> committed source.
V3_SCHEMAS = {'shared-v3.schema.json': ROOT / 'contracts/shared-v3.schema.json',
              'scenario-v2.schema.json': ROOT / 'contracts/scenario-v2.schema.json',
              'foundations-v3.schema.json': ROOT / 'contracts/schemas/foundations-v3.schema.json'}
# Artifact roles a tag-three bundle rebinds (beyond SCENARIO and CONFIGURATION).
V3_ROLES = {'SHARED_SCHEMA', 'SCENARIO_SCHEMA', 'CONFIG_SCHEMA'}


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

    # Only the scenario and the identities derived from it may differ from the publisher;
    # a tag-three bundle also adds its three v3 schema copies and drops scenario-v1.
    three = name in TAG_THREE
    mine, original = files(directory), files(PUBLISHER)
    added = set(V3_SCHEMAS) if three else set()
    dropped = {'scenario-v1.schema.json'} if three else set()
    extra = set(mine) - set(original) - {scenario_ref['path']} - added
    missing = set(original) - set(mine) - {'scenarios/empty.json'} - dropped
    changed = {p for p in set(mine) & set(original) if mine[p] != original[p]} - REBOUND
    check(f'{name}: no file outside the rebound set differs from the publisher bundle '
          f'(extra {sorted(extra)}, missing {sorted(missing)}, changed {sorted(changed)})',
          not extra and not missing and not changed and added <= set(mine)
          and not dropped & set(mine))
    if three:
        check(f'{name}: the three v3 schemas are byte copies of the committed contracts',
              all(mine.get(path) == source.read_bytes() for path, source in V3_SCHEMAS.items()))
    # Within the rebound files, only the documented fields may change (tag three: also
    # the owning tag and software contract/config version).
    owning = {'schema_version', 'software'} if three else set()
    for path, allowed in [('configuration.json', {'scenario_binding'} | owning),
                          ('run-manifest.json', {'scenario_binding', 'artifacts'} | owning),
                          ('bundle.json', {'artifacts', 'root'} | (owning - {'software'})),
                          ('receiver-binding.json', {'scenario_sha256', 'shared_bundle',
                                                     'shared_bundle_root',
                                                     'source_run_manifest',
                                                     'market_configuration_sha256'})]:
        a, b = json.loads(mine[path]), json.loads(original[path])
        drift = {k for k in set(a) | set(b) if a.get(k) != b.get(k)} - allowed
        check(f'{name}: {path} differs only in {sorted(allowed)} (drift {sorted(drift)})',
              not drift)
    tag_checks(name, three, json.loads(mine['configuration.json']),
               json.loads(original['configuration.json']), manifest,
               json.loads(original['run-manifest.json']), bundle,
               json.loads(original['bundle.json']), scenario)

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


def tag_checks(name, three, configuration, base_configuration, manifest, base_manifest,
               bundle, base_bundle, scenario):
    """Owning tag, scenario format, schema bindings and recovery mode of one bundle.

    `three` selects the tag-three expectation (see the module docstring); otherwise the
    bundle must keep tag two and atlas-scenario/1 exactly as the publisher has them.
    """
    tag, version = (3, 'atlas-scenario/2') if three else (2, 'atlas-scenario/1')
    software = {k for k in set(configuration['software']) | set(base_configuration['software'])
                if configuration['software'].get(k) != base_configuration['software'].get(k)}
    binding = {k for k in set(configuration['scenario_binding'])
               | set(base_configuration['scenario_binding'])
               if configuration['scenario_binding'].get(k)
               != base_configuration['scenario_binding'].get(k)}
    check(f'{name}: owning tag {OWNING[tag]} in bundle, configuration and run manifest; '
          f'format {version} bound and declared by the document',
          bundle['schema_version'] == configuration['schema_version'] ==
          manifest['schema_version'] == configuration['software']['contract_version'] ==
          manifest['software']['contract_version'] == OWNING[tag]
          and configuration['software']['config_version'] ==
          manifest['software']['config_version'] == str(tag)
          and configuration['scenario_binding']['format_version'] == version
          and manifest['scenario_binding'] == configuration['scenario_binding']
          and scenario['schema_version'] == version)
    allowed_software = {'contract_version', 'config_version'} if three else set()
    allowed_binding = {'effective_configuration_sha256'} | ({'format_version'} if three
                                                            else set())
    check(f'{name}: software differs only in {sorted(allowed_software)} (got {sorted(software)}) '
          f'and scenario_binding only in {sorted(allowed_binding)} (got {sorted(binding)})',
          software <= allowed_software and binding <= allowed_binding)

    def roles(document):
        """role -> artifact path of one artifact list."""
        return {a['role']: a['path'] for a in document['artifacts']}

    for label, mine, base in (('bundle', bundle, base_bundle),
                              ('run manifest', manifest, base_manifest)):
        moved = {r for r in set(roles(mine)) | set(roles(base))
                 if roles(mine).get(r) != roles(base).get(r)}
        want = {'SCENARIO'} | ((V3_ROLES if label == 'run manifest' else
                                V3_ROLES - {'CONFIG_SCHEMA'}) if three else set())
        check(f'{name}: {label} artifact roles rebound to new paths are exactly '
              f'{sorted(want)} (got {sorted(moved)})', moved == want)
    if three:
        check(f'{name}: v3 schema roles bind shared-v3, scenario-v2 and foundations-v3',
              roles(bundle)['SHARED_SCHEMA'] == roles(manifest)['SHARED_SCHEMA'] ==
              'shared-v3.schema.json' and roles(bundle)['SCENARIO_SCHEMA'] ==
              roles(manifest)['SCENARIO_SCHEMA'] == 'scenario-v2.schema.json'
              and roles(manifest)['CONFIG_SCHEMA'] == 'foundations-v3.schema.json')
    natives = [c['native'] for c in configuration['channels'] if 'native' in c]
    check(f'{name}: every native owner keeps recovery mode V1 with no recovery schema hash '
          f'and no NATIVE_RECOVERY_SCHEMA artifact',
          bool(natives) and all(n['recovery_mode'] == 'LAB_ALRC_NATIVE_CUT_V1'
                                and 'recovery_schema_sha256' not in n for n in natives)
          and 'NATIVE_RECOVERY_SCHEMA' not in roles(bundle)
          and 'NATIVE_RECOVERY_SCHEMA' not in roles(manifest))


def check_gateway_fault_bundles(catalog_by_id):
    """fence-missing and late-group carry exactly their documented gateway faults.

    The endpoint is the M03 instrument's gateway endpoint read from the catalog, not from
    make_bundles.py; expectations.FENCE_MISSING / LATE_GROUP must agree with the bundle.
    """
    endpoint = str(catalog_by_id[X.CL_M03]['endpoint'])
    for name, want in (('fence-missing', X.FENCE_MISSING), ('late-group', X.LATE_GROUP)):
        events = json.loads((DEMO / f'bundles/{name}/scenarios/{name}.json')
                            .read_bytes())['events']
        faults = [e for e in events if e['type'] == 'FAULT']
        places = [e for e in events if e['type'] == 'PLACE']
        check(f"{name}: exactly the faults {want['faults']} on the M03 endpoint {endpoint} "
              f"(got {[(f['fault'], f.get('endpoint')) for f in faults]}); expectations "
              f"endpoint {want['endpoint']}",
              [f['fault'] for f in faults] == want['faults']
              and all(f['endpoint'] == endpoint for f in faults)
              and str(want['endpoint']) == endpoint)
        check(f'{name}: one M03 SELL 5 @ 70 offer at 1.5 s and nothing else',
              len(places) + len(faults) == len(events) and
              [(p['instrument'], p['side'], p['price'], p['quantity'], int(p['time_ns']))
               for p in places] == [(X.CL_M03, 'SELL', '70', '5', OFFSET_NS)])
        if name == 'fence-missing':
            drop = faults[0] if faults else {}
            check('fence-missing: FENCE_DROP count 1 at 1.5 s, listed before the offer (so it '
                  'applies before any engine order)',
                  drop.get('count') == '1' and int(drop.get('time_ns', -1)) == OFFSET_NS
                  and events.index(drop) < events.index(places[0]))
        else:
            late = faults[0] if faults else {}
            check('late-group: LATE_GROUP carries no count and fires >= 5 s after the offer '
                  '(the engine child must have filled and ended first)',
                  'count' not in late and
                  int(late.get('time_ns', 0)) - OFFSET_NS >= 5_000_000_000)


def check_late_group_within(catalog_by_id):
    """late-group-within shrinks the book under a held child, then repeats its fill.

    Static facts of the committed bundle (times, quantities, endpoints from the catalog
    and the bundle's own transport settings, never from make_bundles.py), and agreement
    of expectations.LATE_GROUP_WITHIN with them. Whether the engine actually submits
    inside the window is a live fact, checked by run_demo.py.
    """
    name = 'late-group-within'
    want = X.LATE_GROUP_WITHIN
    directory = DEMO / f'bundles/{name}'
    endpoint = str(catalog_by_id[X.CL_M03]['endpoint'])
    events = json.loads((directory / f'scenarios/{name}.json').read_bytes())['events']
    transport = json.loads((directory / 'configuration.json').read_bytes())['transport']
    faults = [e for e in events if e['type'] == 'FAULT']
    places = [e for e in events if e['type'] == 'PLACE']
    cancels = [e for e in events if e['type'] == 'CANCEL']
    check(f"{name}: exactly the faults {want['faults']} on the M03 endpoint {endpoint} "
          f"(got {[(f['fault'], f.get('endpoint')) for f in faults]}); expectations "
          f"endpoint {want['endpoint']}",
          [f['fault'] for f in faults] == want['faults']
          and all(f['endpoint'] == endpoint for f in faults)
          and str(want['endpoint']) == endpoint)
    offers = [(p['ref'], p['instrument'], p['side'], p['price'], p['quantity'],
               int(p['time_ns'])) for p in places]
    check(f'{name}: M03 SELL 2 and SELL 3 @ 70 at 1.5 s, one CANCEL, nothing else '
          f'(offers {offers})',
          len(places) + len(faults) + len(cancels) == len(events)
          and [o[1:] for o in offers] == [(X.CL_M03, 'SELL', '70', '2', OFFSET_NS),
                                         (X.CL_M03, 'SELL', '70', '3', OFFSET_NS)])
    hold, release, late = (faults + [{}, {}, {}])[:3]
    cancel = cancels[0] if len(cancels) == 1 else {}
    cancelled = next((p for p in places if p['ref'] == cancel.get('ref')), {})
    delay = int(hold.get('delay_ns', 0))
    # The simulator gateway drops a client silent for heartbeat_misses intervals; the
    # hold onset adds `delay` to one interval of the engine's frames.
    silence = int(transport['heartbeat_ns']) * int(transport['heartbeat_misses'])
    check(f"{name}: the hold ({delay} ns) is listed first at 1.5 s and stays below the "
          f"gateway silence limit minus one heartbeat ({silence} - "
          f"{transport['heartbeat_ns']} ns)",
          events and events[0] is hold and int(hold.get('time_ns', -1)) == OFFSET_NS
          and 0 < delay < silence - int(transport['heartbeat_ns']))
    check(f"{name}: the 3-lot offer is cancelled after the offers and inside the hold of a "
          f"child sent at the offer ({cancel.get('time_ns')} in ({OFFSET_NS}, "
          f"{OFFSET_NS + delay}))",
          cancelled.get('quantity') == '3'
          and OFFSET_NS < int(cancel.get('time_ns', 0)) < OFFSET_NS + delay)
    check(f"{name}: the hold ends (delay 0) after the cancel, and LATE_GROUP (no count) "
          f">= 5 s after the offer and after the release",
          release.get('delay_ns') == '0'
          and int(release.get('time_ns', 0)) > int(cancel.get('time_ns', 0))
          and 'count' not in late
          and int(late.get('time_ns', 0)) - OFFSET_NS >= 5_000_000_000
          and int(late.get('time_ns', 0)) > int(release.get('time_ns', 0)))
    visible = sum(int(p['quantity']) for p in places)
    surviving = visible - int(cancelled.get('quantity', 0))
    # run_demo.py locates the cancel's market.commit by this offset from the offers.
    offset = int(cancel.get('time_ns', 0)) - OFFSET_NS
    check(f"{name}: expectations agree (original {want['original']} = visible {visible}, "
          f"first fill {want['first_fill']} = surviving {surviving}, late fill "
          f"{want['late_fill']}; late cumulative {2 * surviving} <= original; cancel "
          f"{want['cancel_after_offer_ns']} ns = {offset} ns after the offers)",
          want['original'] == visible and want['first_fill'] == surviving
          and want['late_fill'] == surviving and 2 * surviving <= visible
          and want['cancel_after_offer_ns'] == offset)


def probe_checks(probe, directories):
    """Load every bundle with the real core through `atlas-contract-probe`.

    `--shared` runs load_shared_bundle (the engine's and simulator's admission) and must
    report the committed index root; `--run-contract-only` runs the contract-only run
    manifest loader. With no probe, one NOT RUN line is printed and nothing is counted.
    """
    if probe is None:
        print('NOT RUN core loader admission (no --probe given)')
        return
    for directory in directories:
        name = directory.name
        root = json.loads((directory / 'bundle.json').read_bytes())['root']
        shared = subprocess.run([str(probe), '--shared', str(directory / 'bundle.json')],
                                capture_output=True, text=True)
        got = shared.stdout.strip()
        check(f'{name}: core load_shared_bundle admits it with root {root[:12]} '
              f'(exit {shared.returncode}: {got[:160]} {shared.stderr.strip()[:160]})',
              shared.returncode == 0 and json.loads(got or '{}').get('root') == root)
        run = subprocess.run([str(probe), '--run-contract-only',
                              str(directory / 'run-manifest.json')],
                             capture_output=True, text=True)
        check(f'{name}: core contract-only run manifest loader admits it (exit '
              f'{run.returncode}: {run.stdout.strip()[:120]} {run.stderr.strip()[:160]})',
              run.returncode == 0 and run.stdout.startswith('CONTRACT_ONLY'))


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
    """Run every static check (and, with --probe, the core loader checks); exit 0 only
    when all pass."""
    probe = None
    if '--probe' in sys.argv:
        probe = Path(sys.argv[sys.argv.index('--probe') + 1]).resolve()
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
    check_gateway_fault_bundles(by_id)
    check_late_group_within(by_id)
    check(f'tag-three bundles present {sorted(TAG_THREE)}',
          TAG_THREE <= {d.name for d in directories})
    probe_checks(probe, directories)
    check_expectation_terms()
    reproducible = subprocess.run([sys.executable, str(DEMO / 'make_bundles.py'), '--check'],
                                  capture_output=True, text=True)
    check('bundles are byte-reproducible from make_bundles.py', reproducible.returncode == 0)
    print(f'{len(FAILURES)} failure(s)')
    return 1 if FAILURES else 0


if __name__ == '__main__':
    sys.exit(main())
