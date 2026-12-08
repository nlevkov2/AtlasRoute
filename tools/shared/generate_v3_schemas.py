#!/usr/bin/env python3
"""Generate the P0 tag-three owning schemas and the native recovery aggregate.

Purpose and responsibilities
    Produce, from the committed v2 definitions, three trusted artifacts:

      contracts/shared-v3.schema.json              owning transport roots at tag 3.0.0
      contracts/schemas/foundations-v3.schema.json the v3 foundation-bundle root
      contracts/native-market-snapshot-v2.schema.json the new recovery aggregate

    plus the embedded copies the binary trusts
    (`core/src/shared_v3_schema.inc`, `core/src/native_snapshot_v2_schema.inc`).

Role in the architecture
    P0 is a producer and shared-contract compatibility correction, separate from the
    receiver implementation. It resolves B1: the current ALRC output copies a native
    `RptSeq` of zero into a field whose schema requires a positive counter, so a
    correct full-scope native snapshot is rejected. The new aggregate replaces
    `instrument_cuts` with explicitly named `native_report_baselines`, in which zero
    means NEVER_UPDATED.

Ownership and assumptions
    * Shared-contract and simulator owners must approve and reserve the tag, the
      aggregate `$id` and the new artifact role before release. This generator
      implements the proposal locally; it claims no approval.
    * Nothing here edits shared-v1 or shared-v2, their embedded hashes, or any
      released copy. v3 is a transport-version bump: imported foundation, catalog,
      profile and economic artifacts keep their existing tags, bytes and IDs and are
      still validated by their original trusted v2 schema.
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
AGGREGATE_ID = 'https://atlasroute.invalid/contracts/native-market-snapshot-v2.schema.json'
SHARED_V3_ID = 'https://atlasroute.invalid/contracts/shared-v3.schema.json'
FOUNDATIONS_V3_ID = 'https://atlasroute.invalid/contracts/schemas/foundations-v3.schema.json'


def write(path, value):
    """Write deterministic schema bytes, refusing to touch a released v1/v2 artifact."""
    assert 'v3' in path or 'native-market-snapshot-v2' in path, path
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


def generate():
    """Write all three artifacts plus their embedded copies."""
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
    defs['NativeBinding'] = native_binding_v3(defs['NativeBinding'])

    document = dict(base, **{'$id': SHARED_V3_ID, '$defs': defs,
                             'title': 'AtlasRoute shared contracts v3',
                             'description': (
                                 'Version-three owning transport contracts. Imported '
                                 'foundation, catalog, profile and economic artifacts keep '
                                 'their existing v2 tags, bytes and identities; only the '
                                 'owning run manifest, configuration and shared bundle move '
                                 'to tag three, together with the native recovery mode and '
                                 'aggregate schema binding.')})
    write('contracts/shared-v3.schema.json', document)
    foundation = dict(document, **{'$id': FOUNDATIONS_V3_ID, '$ref': '#/$defs/bundle'})
    write('contracts/schemas/foundations-v3.schema.json', foundation)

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
        '// tools/shared/generate_v3_schemas.py. Immutable v1/v2 schemas are not\n'
        '// regenerated here and keep their exact released bytes.\n'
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
