#!/usr/bin/env python3
"""Generate the P0 tag-three owning schemas and the native recovery aggregate.

Purpose and responsibilities
    Produce, from the committed v2 definitions, four trusted artifacts:

      contracts/shared-v3.schema.json              owning transport roots at tag 3.0.0
      contracts/schemas/foundations-v3.schema.json the v3 foundation-bundle root
      contracts/native-market-snapshot-v2.schema.json the new recovery aggregate
      contracts/scenario-v2.schema.json            the atlas-scenario/2 scenario root

    plus the embedded copies the binary trusts
    (`core/src/shared_v3_schema.inc`, `core/src/native_snapshot_v2_schema.inc`).

Role in the architecture
    P0 is a producer and shared-contract compatibility correction, separate from the
    receiver implementation. It resolves B1: the current ALRC output copies a native
    `RptSeq` of zero into a field whose schema requires a positive counter, so a
    correct full-scope native snapshot is rejected. The new aggregate replaces
    `instrument_cuts` with explicitly named `native_report_baselines`, in which zero
    means NEVER_UPDATED.

    The v3 vocabulary also defines scenario tag `atlas-scenario/2` (`ScenarioV2`,
    `ScenarioEventV2`): every atlas-scenario/1 event plus the simulator faults
    FENCE_DROP {endpoint, count} and LATE_GROUP {endpoint}, which the engine demo needs
    to exercise `wave.blocked FENCE_MISSING` and late-group quarantine. The imported
    `Scenario`/`ScenarioEvent` definitions stay byte-identical, so an atlas-scenario/1
    document means the same thing under v2 and v3, and a tag-two ScenarioBinding still
    admits only atlas-scenario/1. Only the v3 ScenarioBinding `format_version` widens
    to the two-value enum.

Ownership and assumptions
    * Shared-contract and simulator owners must approve and reserve the tag, the
      aggregate `$id` and the new artifact role before release. This generator
      implements the proposal locally; it claims no approval.
    * Nothing here edits shared-v1 or shared-v2, their embedded hashes, or any
      released copy. v3 is a transport-version bump: imported foundation, catalog,
      profile and economic artifacts keep their existing tags, bytes and IDs and are
      still validated by their original trusted v2 schema.
    * atlas-scenario/2, its schema `$id` and the two fault variants are equally a
      proposal (docs/contracts/ownership.md); the simulator owner implemented their
      semantics in marketlab, but no shared-contract approval has occurred.
    * A v3 shared bundle may carry the exact source run-manifest bytes under the
      SharedArtifact role `SOURCE_RUN_MANIFEST` (required by the core loader whenever
      any channel selects recovery mode V2), so the publisher can read the admitted
      `run_manifest_sha256` the same way it reads `config_hash` and `catalog_hash`. The
      SharedArtifact role is free text in every tag; the loader gives that role meaning
      only under tag three. The closed RunManifest `artifact` enum does not gain it, so
      a run manifest can never reference a run manifest. The only schema change is the
      v3 SharedBundle artifact bound (`SHARED_BUNDLE_MAX_ARTIFACTS`): the publisher
      baseline already holds 31 artifacts, so the v2 bound of 32 cannot fit both
      NATIVE_RECOVERY_SCHEMA and SOURCE_RUN_MANIFEST.
    * `PositiveCounter` is not widened. The zero baseline gets its own U32S-shaped
      definition instead, so no existing positive-counter field changes meaning.
"""
import copy
import json
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
# The owning transport artifacts that move to tag three. Every other definition keeps
# its existing tag, because v3 changes transport versioning, not economics.
OWNING_TAG_THREE = ('RunManifest', 'SharedBundle', 'configuration', 'run_manifest', 'bundle')
# The two recovery modes a v3 native binding may declare.
RECOVERY_MODES = ('LAB_ALRC_NATIVE_CUT_V1', 'LAB_ALRC_NATIVE_CUT_V2')
# The artifact role the aggregate schema is referenced under; added only in v3.
RECOVERY_SCHEMA_ROLE = 'NATIVE_RECOVERY_SCHEMA'
# Upper bound on v3 SharedBundle artifacts (v2: 32). Room for the 31-artifact publisher
# baseline plus NATIVE_RECOVERY_SCHEMA and SOURCE_RUN_MANIFEST, with bounded headroom.
SHARED_BUNDLE_MAX_ARTIFACTS = 64
AGGREGATE_ID = 'https://atlasroute.invalid/contracts/native-market-snapshot-v2.schema.json'
SHARED_V3_ID = 'https://atlasroute.invalid/contracts/shared-v3.schema.json'
FOUNDATIONS_V3_ID = 'https://atlasroute.invalid/contracts/schemas/foundations-v3.schema.json'
SCENARIO_V2_ID = 'https://atlasroute.invalid/contracts/scenario-v2.schema.json'
# Scenario tag two: the only scenario format a v3 ScenarioBinding adds.
SCENARIO_TWO = 'atlas-scenario/2'
# The faults atlas-scenario/2 adds, with their fields besides time_ns/type/fault. Field
# shapes are copied from existing v1 variants (`endpoint` from DISCONNECT, `count` from
# REPORT_DROP: numeric text, zero allowed) so no new primitive is introduced.
SCENARIO_TWO_FAULTS = (('FENCE_DROP', ('endpoint', 'count')), ('LATE_GROUP', ('endpoint',)))


def write(path, value):
    """Write deterministic schema bytes, refusing to touch a released v1/v2 artifact."""
    assert ('v3' in path or 'native-market-snapshot-v2' in path or
            path == 'contracts/scenario-v2.schema.json'), path
    (ROOT / path).write_text(json.dumps(value, sort_keys=True, separators=(',', ':')) + '\n')


def closed(properties, optional=()):
    """Build a closed record, requiring every field except the explicitly optional."""
    return dict(type='object', properties=properties, additionalProperties=False,
                required=[k for k in properties if k not in optional])


def ref(name):
    """Reference a definition in the same trusted document."""
    return {'$ref': '#/$defs/' + name}


def native_binding_v3(binding):
    """Return the v3 projection of a NativeBinding.

    Every existing field is preserved. Only `recovery_mode` changes, from the v2
    constant to the closed two-value enum, and `recovery_schema_sha256` is added. The
    conditional requires it exactly for mode V2 and forbids it for mode V1, so a
    legacy binding cannot carry a schema hash and a V2 binding cannot omit one.
    """
    value = copy.deepcopy(binding)
    value['properties']['recovery_mode'] = {'enum': list(RECOVERY_MODES)}
    value['properties']['recovery_schema_sha256'] = ref('hash')
    value['allOf'] = [
        {'if': {'properties': {'recovery_mode': {'const': RECOVERY_MODES[1]}},
                'required': ['recovery_mode']},
         'then': {'required': ['recovery_schema_sha256']},
         'else': {'properties': {'recovery_schema_sha256': False}}}]
    return value


def local_references(node):
    """Yield every local `$defs` name a schema fragment references, recursively."""
    if isinstance(node, dict):
        target = node.get('$ref')
        if isinstance(target, str) and target.startswith('#/$defs/'):
            yield target[len('#/$defs/'):]
        for value in node.values():
            yield from local_references(value)
    elif isinstance(node, list):
        for value in node:
            yield from local_references(value)


def aggregate_defs(base):
    """Build the `$defs` of the native recovery aggregate.

    Frozen v2 `Definition`, `SecurityStatus`, `BookDelta` and `ChannelCut` are reused
    by pinned local reference rather than being duplicated, so their economics are not
    restated and `PositiveCounter` is not widened. The aggregate adds exactly one new
    type: the native report baseline, whose sequence is a U32S decimal string in which
    zero means NEVER_UPDATED.
    """
    # Pull in exactly the transitive closure of the reused roots, so every local
    # reference resolves and no unrelated definition is duplicated into the aggregate.
    roots = ('Definition', 'SecurityStatus', 'BookDelta', 'ChannelCut', 'id', 'hash')
    defs = {}
    pending = list(roots)
    while pending:
        name = pending.pop()
        if name in defs or name not in base:
            continue
        defs[name] = copy.deepcopy(base[name])
        pending.extend(local_references(defs[name]))
    # Canonical decimal u32 string: no plus sign, no leading zero, zero permitted. The
    # exact 0..4294967295 range is additionally enforced by the trusted C++ validator,
    # because JSON Schema cannot bound the value of a numeric string.
    defs['U32S'] = dict(type='string', pattern=r'^(0|[1-9][0-9]{0,9})$', maxLength=10)
    # One baseline per instrument in the full recovery scope. Zero is NEVER_UPDATED and
    # additionally requires both depth arrays to be empty for that instrument, which is
    # a semantic check the validator performs because JSON Schema cannot express it.
    defs['NativeReportBaseline'] = closed(dict(instrument_id=ref('id'),
                                               last_report_sequence=ref('U32S')))
    depth = lambda domain: dict(  # noqa: E731 - one-line array shape per depth domain
        type='array', minItems=0, maxItems=2560,
        items=dict(allOf=[ref('BookDelta'),
                          {'properties': {'domain': {'const': domain},
                                          'action': {'const': 'UPSERT_PRICE'},
                                          'rank': False}}]))
    defs['NativeMarketSnapshot'] = closed(dict(
        schema_version={'const': 'atlas-native-market-snapshot/2'},
        format_version={'const': 2},
        snapshot_id=ref('id'),
        run_id=ref('id'),
        # The shared bundle's CONFIGURATION artifact hash, as the publisher uses it;
        # not the hash of a standalone run-manifest CONFIGURATION reference.
        config_hash=ref('hash'),
        catalog_hash=ref('hash'),
        run_manifest_sha256=ref('hash'),
        shared_bundle_root=ref('hash'),
        native_layout_sha256=ref('hash'),
        cut=ref('ChannelCut'),
        # Exact count of complete messages in the canonical cut packet. Authoritative
        # coverage only: it does not assert that this receiver received that packet.
        cut_packet_message_count=dict(type='integer', minimum=1, maximum=44),
        definitions=dict(type='array', minItems=1, maxItems=128, items=ref('Definition')),
        states=dict(type='array', minItems=1, maxItems=128,
                    items=dict(allOf=[ref('SecurityStatus'),
                                      {'required': ['instrument_id']}])),
        direct_depth=depth('EXPLICIT'),
        implied_depth=depth('DISSEMINATED_IMPLIED'),
        native_report_baselines=dict(type='array', minItems=1, maxItems=128,
                                     items=ref('NativeReportBaseline'))))
    return defs


def fault_variant(events, name):
    """Return the existing atlas-scenario/1 FAULT variant whose `fault` const is `name`."""
    found = [e for e in events if e['properties'].get('fault') == {'const': name}]
    assert len(found) == 1, name
    return found[0]


def scenario_two(defs):
    """Add the atlas-scenario/2 definitions next to the unchanged imported v1 ones.

    `ScenarioEventV2` is every v1 event variant followed by FENCE_DROP and LATE_GROUP;
    `ScenarioV2` is the v1 `Scenario` with only its tag and event item type changed.
    The v3 ScenarioBinding may name either format; the loader binds the scenario schema
    artifact and the parser to the declared one, so the tag cannot be mixed.
    """
    events = copy.deepcopy(defs['ScenarioEvent']['oneOf'])
    field = {'endpoint': fault_variant(events, 'DISCONNECT')['properties']['endpoint'],
             'count': fault_variant(events, 'REPORT_DROP')['properties']['count']}
    common = fault_variant(events, 'DISCONNECT')['properties']
    for name, keys in SCENARIO_TWO_FAULTS:
        properties = dict(time_ns=copy.deepcopy(common['time_ns']),
                          type=copy.deepcopy(common['type']), fault={'const': name})
        properties.update({k: copy.deepcopy(field[k]) for k in keys})
        events.append(closed(properties))
    defs['ScenarioEventV2'] = {'oneOf': events}
    scenario = copy.deepcopy(defs['Scenario'])
    scenario['properties']['schema_version'] = {'const': SCENARIO_TWO}
    scenario['properties']['events']['items'] = ref('ScenarioEventV2')
    defs['ScenarioV2'] = scenario
    binding = defs['ScenarioBinding']['properties']
    binding['format_version'] = {'enum': [binding['format_version']['const'], SCENARIO_TWO]}


def generate():
    """Write all four artifacts plus their embedded copies."""
    base = json.loads((ROOT / 'contracts/shared-v2.schema.json').read_bytes())
    defs = copy.deepcopy(base['$defs'])

    # Owning transport roots move to tag three; everything else keeps its tag.
    for name in OWNING_TAG_THREE:
        if name in defs and 'schema_version' in defs[name].get('properties', {}):
            defs[name]['properties']['schema_version'] = {'const': 'atlas-contracts/3.0.0'}
    defs['software']['properties']['contract_version'] = {'const': 'atlas-contracts/3.0.0'}
    defs['software']['properties']['config_version'] = {'const': '3'}
    # The aggregate schema's own artifact role exists only in the v3 vocabulary, so a
    # tag-two manifest cannot reference it.
    roles = defs['artifact']['properties']['role']['enum']
    if RECOVERY_SCHEMA_ROLE not in roles:
        roles.append(RECOVERY_SCHEMA_ROLE)
    # A v3 shared bundle can carry NATIVE_RECOVERY_SCHEMA and SOURCE_RUN_MANIFEST on top
    # of the 31-artifact publisher baseline, which the v2 bound of 32 cannot hold.
    shared_artifacts = defs['SharedBundle']['properties']['artifacts']
    assert shared_artifacts['maxItems'] == 32, shared_artifacts
    shared_artifacts['maxItems'] = SHARED_BUNDLE_MAX_ARTIFACTS
    defs['NativeBinding'] = native_binding_v3(defs['NativeBinding'])
    scenario_two(defs)

    document = dict(base, **{'$id': SHARED_V3_ID, '$defs': defs,
                             'title': 'AtlasRoute shared contracts v3',
                             'description': (
                                 'Version-three owning transport contracts. Imported '
                                 'foundation, catalog, profile and economic artifacts keep '
                                 'their existing v2 tags, bytes and identities; only the '
                                 'owning run manifest, configuration and shared bundle move '
                                 'to tag three, together with the native recovery mode and '
                                 'aggregate schema binding, and the owning scenario binding '
                                 'may additionally name scenario format atlas-scenario/2. '
                                 'A shared bundle may list up to 64 artifacts, including '
                                 'the source run manifest (role SOURCE_RUN_MANIFEST).')})
    write('contracts/shared-v3.schema.json', document)
    foundation = dict(document, **{'$id': FOUNDATIONS_V3_ID, '$ref': '#/$defs/bundle'})
    write('contracts/schemas/foundations-v3.schema.json', foundation)
    # Standalone atlas-scenario/2 root, the SCENARIO_SCHEMA artifact of a format-two
    # binding (as scenario-v1 is the shared-v2 document rooted at `Scenario`).
    write('contracts/scenario-v2.schema.json',
          dict(document, **{'$id': SCENARIO_V2_ID, '$ref': '#/$defs/ScenarioV2'}))

    aggregate = {'$schema': base['$schema'], '$id': AGGREGATE_ID,
                 '$ref': '#/$defs/NativeMarketSnapshot',
                 'title': 'AtlasRoute native market snapshot v2',
                 'description': (
                     'Versioned native recovery aggregate. Report baselines are named '
                     'explicitly and admit zero for a never-updated instrument, so a '
                     'correct full-scope native snapshot no longer has to misuse a '
                     'positive-counter field. Frozen v2 definition, status, depth and cut '
                     'contracts are reused by pinned local reference.'),
                 '$defs': aggregate_defs(base['$defs'])}
    write('contracts/native-market-snapshot-v2.schema.json', aggregate)

    (ROOT / 'core/src/shared_v3_schema.inc').write_text(
        '// Trusted v3 owning transport definitions generated by\n'
        '// tools/shared/generate_v3_schemas.py (including the proposed atlas-scenario/2\n'
        '// definitions). Immutable v1/v2 schemas are not regenerated here and keep\n'
        '// their exact released bytes.\n'
        'R"atlasv3(' + json.dumps(document, sort_keys=True, separators=(',', ':')) +
        ')atlasv3"\n')
    (ROOT / 'core/src/native_snapshot_v2_schema.inc').write_text(
        '// Trusted native recovery aggregate definitions generated by\n'
        '// tools/shared/generate_v3_schemas.py. This is the B1 resolution: zero is a\n'
        '// baseline, not an applied sequence.\n'
        'R"atlasns2(' + json.dumps(aggregate, sort_keys=True, separators=(',', ':')) +
        ')atlasns2"\n')


if __name__ == '__main__':
    generate()
