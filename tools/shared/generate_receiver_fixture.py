#!/usr/bin/env python3
"""Generate the receiver companion fixture beside the committed publisher bundle.

Purpose and responsibilities
    Write the files a `ReceiverRunBinding` needs, into the committed publisher fixture
    directory so every artifact reference is a relative path with no traversal
    component, as the companion's artifact rules require:

      receiver-binding.json              the companion binding itself
      market-data-receiver-v1.schema.json  copy of the trusted companion schema
      receiver-journal-v1.schema.json      copy of the trusted journal payload schema
      md-receiver-v1.json                  copy of the receiver journal registry
      receiver-capability-evidence.json    binary-owned capability evidence
      receiver-acceptance-evidence.json    the acceptance evidence it references

Role in the architecture
    Fixture generation only. It adds files beside the committed publisher bundle and
    changes none of them: the bundle's own artifact index does not list these, so the
    shared root and every released identity stay exactly as committed.

Ownership and assumptions
    * The companion binds the exact committed source run-manifest bytes and the
      validated shared-bundle index root. Those are read from the artifacts on disk,
      never retyped, so a resealed fixture cannot silently disagree.
    * The generated binding selects native recovery mode V1, because the committed
      source configuration binds the released legacy mode. It is therefore structurally
      admissible for unready legacy development and is explicitly NOT B1 recovery
      acceptance evidence.
    * `receiver_binary_sha256` and `receiver_build_sha256` are fixture identities
      derived from two fixed documented strings, so the C++ test can derive the same
      pair. A live run binds the actually measured binary and build instead; a fixture
      cannot know them.
"""
import hashlib
import json
import shutil
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
# The committed publisher fixture directory. Every companion artifact reference is
# relative to it, which is why the companion is written here rather than in a new tree.
BASE = ROOT / 'scenarios/catalog-contract-v2/publisher'
# Documented derivations of the fixture's binary and build identities. A live receiver
# binds its own measured identity; these exist so a fixture and its test agree.
FIXTURE_BINARY_SEED = 'atlas-md-receiver fixture binary identity'
FIXTURE_BUILD_SEED = 'atlas-md-receiver fixture build identity'
# Files copied in from the generated contracts so the companion can bind them by a
# relative path. The copies are byte identical to the generated artifacts.
COPIES = {
    'market-data-receiver-v1.schema.json': 'contracts/market-data-receiver-v1.schema.json',
    'receiver-journal-v1.schema.json': 'contracts/receiver-journal-v1.schema.json',
    'md-receiver-v1.json': 'protocol/md-receiver-v1.json',
}


def compact(value):
    """Encode the project's restricted sorted compact UTF-8 representation."""
    return json.dumps(value, sort_keys=True, ensure_ascii=False, separators=(',', ':')).encode()


def reference(role, path):
    """Build one exact artifact reference from the bytes actually on disk."""
    data = (BASE / path).read_bytes()
    return {'role': role, 'path': path, 'length': str(len(data)),
            'sha256': hashlib.sha256(data).hexdigest()}


def artifact_hash(bundle_path, role):
    """Return one admitted artifact's recorded hash from a bundle descriptor."""
    bundle = json.loads((BASE / bundle_path).read_bytes())
    for artifact in bundle['artifacts']:
        if artifact['role'] == role:
            return artifact['sha256']
    raise KeyError(role)


def generate():
    """Write the companion and its evidence, and return the companion's path."""
    for name, source in COPIES.items():
        shutil.copyfile(ROOT / source, BASE / name)

    bundle = json.loads((BASE / 'bundle.json').read_bytes())
    configuration = json.loads((BASE / 'configuration.json').read_bytes())
    # The owner selection is the committed energy and equity owners. Rates is left out
    # deliberately so a partial selection is exercised rather than assumed.
    selected = [101, 102]
    # Canonical sources are exactly the union of those owners' allowlists, each
    # instrument once, naming its own owner. No second native or LAB source may exist.
    canonical = []
    for channel in configuration['channels']:
        native = channel.get('native')
        if not native or channel['id'] not in selected:
            continue
        for instrument in native['instrument_ids']:
            canonical.append({'instrument_id': instrument, 'channel_id': channel['id']})
    canonical.sort(key=lambda row: row['instrument_id'])

    binary = hashlib.sha256(FIXTURE_BINARY_SEED.encode()).hexdigest()
    build = hashlib.sha256(FIXTURE_BUILD_SEED.encode()).hexdigest()

    # Acceptance evidence first: the capability evidence references it by exact bytes.
    acceptance = {
        'schema_version': 'atlas-md-receiver-acceptance/1',
        'description': ('Receiver acceptance evidence index for this fixture. It records '
                        'which acceptance rows the committed test suite actually runs; it '
                        'claims no row that is pending an external gate.'),
        'revision': 'working-tree',
        'rows': [
            {'id': 'MR-01', 'name': 'Layout and template scope', 'state': 'PASSED',
             'test': 'md-native-decode'},
            {'id': 'MR-02', 'name': 'Parser boundaries', 'state': 'PASSED',
             'test': 'md-native-decode'},
            {'id': 'MR-03', 'name': 'Exact finance and nulls', 'state': 'PASSED',
             'test': 'md-native-decode'},
            {'id': 'MR-04', 'name': 'Definitions', 'state': 'PASSED',
             'test': 'md-native-decode'},
            {'id': 'MR-05', 'name': 'A/B canonical application', 'state': 'PASSED',
             'test': 'md-native-state'},
            {'id': 'MR-06', 'name': 'Reorder, loss and limits', 'state': 'PARTIAL',
             'test': 'md-native-state',
             'note': 'Pool and control-lane exhaustion need the live I/O harness.'},
            {'id': 'MR-07', 'name': 'Complete events', 'state': 'PASSED',
             'test': 'md-native-state'},
            {'id': 'MR-08', 'name': 'Report sequence and ranks', 'state': 'PASSED',
             'test': 'md-native-state'},
            {'id': 'MR-09', 'name': 'Domain/status validity', 'state': 'PASSED',
             'test': 'md-native-state'},
            {'id': 'MR-10', 'name': 'Identity and epochs', 'state': 'PARTIAL',
             'test': 'md-native-state',
             'note': 'Socket-generation refusal needs the live I/O harness.'},
            {'id': 'MR-11', 'name': 'SBE snapshots', 'state': 'PASSED',
             'test': 'md-native-recovery'},
            {'id': 'MR-12', 'name': 'ALRC contract correction', 'state': 'PARTIAL',
             'test': 'md-native-contracts',
             'note': 'Legacy rejection and the new aggregate pass; owner approval of the '
                     'tag-three contract remains an external release gate.'},
            {'id': 'MR-13', 'name': 'Recovery transaction/failures', 'state': 'PASSED',
             'test': 'md-native-recovery'},
            {'id': 'MR-23', 'name': 'Snapshot cursor installation', 'state': 'PASSED',
             'test': 'md-native-recovery'},
            {'id': 'MR-25', 'name': 'Serialized configuration/P0 contracts',
             'state': 'PARTIAL', 'test': 'md-native-contracts',
             'note': 'Two independent implementations agree on the aggregate; the '
                     'companion binding is covered by md-receiver-config.'},
        ],
    }
    (BASE / 'receiver-acceptance-evidence.json').write_bytes(compact(acceptance) + b'\n')

    evidence = {
        'schema_version': 'atlas-md-receiver-capability/1',
        'feature': 'cme-mdp3-engine-decoder',
        'version': '1',
        'binary_sha256': binary,
        'build_sha256': build,
        # IMPLEMENTED, not TESTED: this fixture supports explicitly unready component
        # development. Live component readiness additionally requires TESTED evidence
        # plus the applicable passed acceptance rows for the selected subset.
        'state': 'IMPLEMENTED',
        'selected_incremental_channels': selected,
        'acceptance_ids': sorted({row['id'] for row in acceptance['rows']
                                  if row['state'] == 'PASSED'}),
        'artifacts': [reference('ACCEPTANCE_EVIDENCE', 'receiver-acceptance-evidence.json')],
    }
    (BASE / 'receiver-capability-evidence.json').write_bytes(compact(evidence) + b'\n')

    binding = {
        'schema_version': 'atlas-md-receiver/1',
        'kind': 'RECEIVER_RUN_BINDING',
        'schema': reference('RECEIVER_SCHEMA', 'market-data-receiver-v1.schema.json'),
        'protocol_registry': reference('RECEIVER_PROTOCOL_REGISTRY', 'md-receiver-v1.json'),
        'journal_schema': reference('RECEIVER_JOURNAL_SCHEMA', 'receiver-journal-v1.schema.json'),
        'source_run_manifest': reference('SOURCE_RUN_MANIFEST', 'run-manifest.json'),
        'shared_bundle': reference('SOURCE_SHARED_BUNDLE', 'bundle.json'),
        'run_id': configuration['run_id'],
        'run_epoch': configuration['run_epoch'],
        'config_epoch': configuration['config_epoch'],
        'shared_bundle_root': bundle['root'],
        # The catalog comes from the nested foundation; the market configuration hash is
        # the shared bundle's own CONFIGURATION artifact, which differs from the
        # foundation's CONFIGURATION reference in this baseline.
        'catalog_sha256': artifact_hash('foundation/bundle.json', 'CATALOG'),
        'market_configuration_sha256': artifact_hash('bundle.json', 'CONFIGURATION'),
        'native_layout_sha256': artifact_hash('bundle.json', 'NATIVE_LAYOUT'),
        'native_byte_layout_sha256': artifact_hash('bundle.json', 'NATIVE_BYTE_LAYOUT'),
        'native_source_sha256': artifact_hash('bundle.json', 'NATIVE_SCHEMA_SOURCE'),
        'clock_registry_sha256': artifact_hash('bundle.json', 'CLOCK_REGISTRY'),
        'scenario_sha256': artifact_hash('bundle.json', 'SCENARIO'),
        'selected_incremental_channels': selected,
        'canonical_sources': canonical,
        # Mode V1 for both owners: the committed source configuration binds the released
        # legacy mode, and a receiver may not override its source's mode.
        'recoveries': [
            {'channel_id': channel,
             'mode': 'LAB_ALRC_NATIVE_CUT_V1',
             'aggregate_schema_id':
                 'https://atlasroute.invalid/contracts/shared-v2.schema.json#/$defs/'
                 'MarketSnapshot',
             'aggregate_schema': reference('LEGACY_MARKET_SCHEMA', 'shared-v2.schema.json')}
            for channel in selected],
        'startup_policy': 'MIDSTREAM_SNAPSHOT',
        'transport_mode': 'MANIFEST_UNICAST',
        'peer_addresses': ['127.0.0.1'],
        'receiver_clock': {
            # The receiver declares its own local-monotonic tuple on the source
            # execution host rather than relabelling a simulated source clock. The
            # proposed execution clock number is three, after the committed virtual
            # execution clock one and the native source clock two.
            'host_id': configuration['topology']['execution_host'],
            'boot_id': next(host['boot'] for host in configuration['hosts']
                            if host['host'] == configuration['topology']['execution_host']),
            'clock_id': 3,
            'clock_epoch': '1',
            'domain': 'LOCAL_MONOTONIC',
        },
        'producers': [
            # The next free committed values after execution 1, market 2 and collector 3.
            {'role': 'IO', 'producer_id': 4, 'prefix': '4'},
            {'role': 'CORE', 'producer_id': 5, 'prefix': '5'},
        ],
        'receiver_binary_sha256': binary,
        'receiver_build_sha256': build,
        'capability_evidence': reference('RECEIVER_CAPABILITY_EVIDENCE',
                                         'receiver-capability-evidence.json'),
        # Empty objects materialize every §9.5 default before the effective hash.
        'limits': {},
        'timers': {},
    }
    path = BASE / 'receiver-binding.json'
    path.write_bytes(compact(binding) + b'\n')
    return path


if __name__ == '__main__':
    print(generate().relative_to(ROOT))
