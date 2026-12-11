#!/usr/bin/env python3
"""Generate the receiver's companion configuration and journal schemas.

Purpose and responsibilities
    Produce three trusted artifacts owned by the receiver workstream:

      contracts/market-data-receiver-v1.schema.json  the companion ReceiverRunBinding
      contracts/receiver-journal-v1.schema.json      the ATJR v2 payload schemas
      protocol/md-receiver-v1.json                   the receiver journal registry

    plus the embedded copies the binary trusts
    (`core/src/receiver_schema.inc`, `core/src/receiver_journal_schema.inc`).

Role in the architecture
    These are companion artifacts, not changes to any released contract. Existing
    manifests need no companion file and remain unchanged for their existing users;
    existing loaders reject the new companion as an unknown root, and the receiver's
    own `admit_receiver` dispatches it separately.

Ownership and assumptions
    * Shared-contract and API/data owners must approve and reserve the journal file
      kind, record tags, JSON payload identities and stage numbers before release.
      This generator implements the proposal locally and claims no approval.
    * Primitive shapes are reused from the committed v2 definitions so the companion
      cannot drift from the shared spellings of an identity, a hash or a counter.
    * Nothing here edits `protocol/lab-v1.json`, the frozen v1/v2 schemas or any
      released copy.
"""
import copy
import hashlib
import json
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
RECEIVER_ID = 'https://atlasroute.invalid/contracts/market-data-receiver-v1.schema.json'
JOURNAL_ID = 'https://atlasroute.invalid/contracts/receiver-journal-v1.schema.json'
# The frozen LAB registry this receiver registry is layered beside, never edited.
LAB_REGISTRY = 'protocol/lab-v1.json'
# Proposed stage numbers, appended after the committed 1..60 without renumbering any.
STAGES = {
    'recovery_trigger': 61,
    'recovery_request_enqueue': 62,
    'recovery_reply_first_byte': 63,
    'recovery_reply_final_byte': 64,
    'recovery_aggregate_verified': 65,
    'recovery_replay_begin': 66,
    'recovery_replay_end': 67,
    'recovery_install': 68,
    'auxiliary_rebase': 69,
    'receiver_availability_change': 70,
}


# The only artifact paths this generator may write. Asserting the exact set keeps it
# from ever overwriting a released v1 or v2 contract.
WRITABLE = ('contracts/market-data-receiver-v1.schema.json',
            'contracts/receiver-journal-v1.schema.json',
            'protocol/md-receiver-v1.json')


def write(path, value):
    """Write deterministic artifact bytes, refusing to touch a released artifact."""
    assert path in WRITABLE, path
    (ROOT / path).write_text(json.dumps(value, sort_keys=True, separators=(',', ':')) + '\n')


def closed(properties, optional=()):
    """Build a closed record, requiring every field except the explicitly optional."""
    return dict(type='object', properties=properties, additionalProperties=False,
                required=[k for k in properties if k not in optional])


def ref(name):
    """Reference a definition in the same trusted document."""
    return {'$ref': '#/$defs/' + name}


def arr(items, maximum, minimum=0, unique=False):
    """Bound an array and optionally require distinct JSON values."""
    value = dict(type='array', items=items, minItems=minimum, maxItems=maximum)
    if unique:
        value['uniqueItems'] = True
    return value


def integer(maximum, minimum=1):
    """Describe a bounded numeric registry or count field."""
    return dict(type='integer', minimum=minimum, maximum=maximum)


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


def closure(base, roots, extra):
    """Return the transitive closure of `roots` in `base`, plus `extra` definitions."""
    defs = dict(extra)
    pending = list(roots)
    while pending:
        name = pending.pop()
        if name in defs:
            continue
        if name not in base:
            continue
        defs[name] = copy.deepcopy(base[name])
        pending.extend(local_references(defs[name]))
    for value in list(extra.values()):
        pending = list(local_references(value))
        while pending:
            name = pending.pop()
            if name in defs or name not in base:
                continue
            defs[name] = copy.deepcopy(base[name])
            pending.extend(local_references(defs[name]))
    return defs


def primitives():
    """Return the receiver-owned serialized primitive shapes of specification §9.3."""
    return {
        # Canonical decimal strings: no plus sign, no leading zero, no negative zero.
        'U32S': dict(type='string', pattern=r'^(0|[1-9][0-9]{0,9})$', maxLength=10),
        'PositiveU32S': dict(type='string', pattern=r'^[1-9][0-9]{0,9}$', maxLength=10),
        'U64S': dict(type='string', pattern=r'^(0|[1-9][0-9]{0,19})$', maxLength=20),
        'PositiveU64S': dict(type='string', pattern=r'^[1-9][0-9]{0,19}$', maxLength=20),
        'I64S': dict(type='string', pattern=r'^(0|-?[1-9][0-9]{0,19})$', maxLength=20),
        # Stable reason and enumeration code form.
        'Code': dict(type='string', pattern=r'^[A-Z][A-Z0-9_]{0,63}$'),
        # A relative UTF-8 artifact path with no absolute, traversal, empty or dot
        # component. Symlink escape is a separate read-time check.
        'ArtifactPath': dict(type='string', minLength=1, maxLength=4096,
                             pattern=r'^(?!/)(?!.*(^|/)\.\.?(/|$))(?!.*//).+$'),
        'ArtifactRef': closed(dict(role=ref('Code'), path=ref('ArtifactPath'),
                                   length=ref('PositiveU64S'), sha256=ref('hash'))),
        # Canonical numeric address: IPv4 minimal dotted quad, or lowercase minimal
        # IPv6 hextets with at most one compressed run and no zone or bracket.
        'NumericAddress': dict(type='string', minLength=1, maxLength=45,
                               pattern=(r'^((25[0-5]|2[0-4][0-9]|1[0-9]{2}|[1-9]?[0-9])'
                                        r'(\.(25[0-5]|2[0-4][0-9]|1[0-9]{2}|[1-9]?[0-9])){3}'
                                        r'|[0-9a-f:]{2,45})$')),
        'Port': integer(65535, 1),
        'PacketKey': closed(dict(run_id=ref('id'), channel_id=integer(4294967295),
                                 channel_epoch=ref('PositiveU64S'),
                                 packet_sequence=ref('PositiveU64S'))),
        'MessageKey': closed(dict(packet=ref('PacketKey'),
                                  ordinal=integer(4294967295, 0))),
    }


def receiver_binding(base):
    """Build the companion ReceiverRunBinding schema."""
    extra = primitives()
    recovery_modes = ('LAB_ALRC_NATIVE_CUT_V1', 'LAB_ALRC_NATIVE_CUT_V2')
    extra['CanonicalSource'] = closed(dict(instrument_id=ref('id'),
                                           channel_id=integer(4294967295)))
    extra['RecoveryBinding'] = closed(dict(channel_id=integer(4294967295),
                                           mode={'enum': list(recovery_modes)},
                                           aggregate_schema_id=dict(type='string', minLength=1,
                                                                    maxLength=2048),
                                           aggregate_schema=ref('ArtifactRef')))
    extra['MulticastBinding'] = closed(dict(channel_id=integer(4294967295),
                                            path={'enum': ['A', 'B']},
                                            group_address=ref('NumericAddress'),
                                            port=ref('Port'),
                                            interface_address=ref('NumericAddress')))
    extra['ReceiverClock'] = closed(dict(host_id=ref('id'), boot_id=ref('id'),
                                         clock_id=integer(4294967295),
                                         clock_epoch=ref('PositiveU64S'),
                                         domain={'enum': ['LOCAL_MONOTONIC',
                                                          'VIRTUAL_LOGICAL']}))
    extra['ReceiverProducer'] = closed(dict(role={'enum': ['IO', 'CORE']},
                                            producer_id=integer(4294967295),
                                            prefix=ref('PositiveU64S')))
    # Serialized limits of specification §9.5. Every member is optional and is
    # materialized to its default before the effective hash is computed.
    limits = dict(market_descriptors=integer(4096), recovery_control_descriptors=integer(256),
                  reorder_packets=integer(256), successor_packets=integer(256),
                  reorder_bytes=ref('PositiveU64S'), successor_bytes=ref('PositiveU64S'),
                  duplicate_cache_packets=integer(4096), event_bytes=ref('PositiveU64S'),
                  event_records=integer(16384), definition_bytes=ref('PositiveU64S'),
                  definition_instruments=integer(128), snapshot_bytes=ref('PositiveU64S'),
                  snapshot_chunks=integer(32), core_batch_descriptors=integer(64),
                  pool_bytes=ref('PositiveU64S'), immutable_bytes=ref('PositiveU64S'),
                  immutable_generations=integer(64, 2), reader_leases=integer(256))
    extra['ReceiverLimits'] = closed(limits, tuple(limits))
    timers = dict(ab_repair_ns=ref('PositiveU64S'), event_timeout_ns=ref('PositiveU64S'),
                  loop_freshness_multiplier=integer(10),
                  recovery_attempt_ns=ref('PositiveU64S'),
                  retry_backoff_ns=arr(ref('PositiveU64S'), 2, 2),
                  recovery_attempts={'const': 3},
                  drain_timeout_ns=ref('PositiveU64S'))
    extra['ReceiverTimers'] = closed(timers, tuple(timers))
    extra['ReceiverCapabilityEvidence'] = closed(dict(
        schema_version={'const': 'atlas-md-receiver-capability/1'},
        feature={'const': 'cme-mdp3-engine-decoder'},
        version={'const': '1'},
        binary_sha256=ref('hash'), build_sha256=ref('hash'),
        # IMPLEMENTED supports explicitly unready component development; only TESTED
        # plus passed acceptance evidence can support live readiness.
        state={'enum': ['IMPLEMENTED', 'TESTED']},
        selected_incremental_channels=arr({'enum': [101, 102, 103]}, 3, 1, True),
        acceptance_ids=arr(dict(type='string', pattern=r'^MR-[0-9]{2}$'), 32, 0, True),
        artifacts=arr(ref('ArtifactRef'), 128, 1)))
    root = dict(
        schema_version={'const': 'atlas-md-receiver/1'},
        kind={'const': 'RECEIVER_RUN_BINDING'},
        schema=ref('ArtifactRef'),
        protocol_registry=ref('ArtifactRef'),
        journal_schema=ref('ArtifactRef'),
        source_run_manifest=ref('ArtifactRef'),
        shared_bundle=ref('ArtifactRef'),
        run_id=ref('id'), run_epoch=ref('PositiveU64S'), config_epoch=ref('PositiveU64S'),
        shared_bundle_root=ref('hash'),
        catalog_sha256=ref('hash'), market_configuration_sha256=ref('hash'),
        native_layout_sha256=ref('hash'), native_byte_layout_sha256=ref('hash'),
        native_source_sha256=ref('hash'), clock_registry_sha256=ref('hash'),
        scenario_sha256=ref('hash'),
        selected_incremental_channels=arr({'enum': [101, 102, 103]}, 3, 1, True),
        canonical_sources=arr(ref('CanonicalSource'), 128, 1),
        recoveries=arr(ref('RecoveryBinding'), 3, 1),
        startup_policy={'enum': ['MIDSTREAM_SNAPSHOT', 'FROM_PACKET_ONE']},
        transport_mode={'enum': ['MANIFEST_UNICAST', 'TEST_MULTICAST']},
        peer_addresses=arr(ref('NumericAddress'), 16, 1, True),
        multicast_bindings=arr(ref('MulticastBinding'), 18, 0, True),
        receiver_clock=ref('ReceiverClock'),
        producers=arr(ref('ReceiverProducer'), 2, 2),
        receiver_binary_sha256=ref('hash'), receiver_build_sha256=ref('hash'),
        capability_evidence=ref('ArtifactRef'),
        limits=ref('ReceiverLimits'), timers=ref('ReceiverTimers'))
    optional = ('startup_policy', 'transport_mode', 'peer_addresses', 'multicast_bindings',
                'producers', 'limits', 'timers')
    extra['ReceiverRunBinding'] = closed(root, optional)
    # A nonempty multicast list is required exactly for the test transport and
    # forbidden for the manifest unicast transport.
    extra['ReceiverRunBinding']['allOf'] = [
        {'if': {'properties': {'transport_mode': {'const': 'TEST_MULTICAST'}},
                'required': ['transport_mode']},
         'then': {'required': ['multicast_bindings'],
                  'properties': {'multicast_bindings': {'minItems': 1}}},
         'else': {'properties': {'multicast_bindings': {'maxItems': 0}}}}]
    defs = closure(base, (), extra)
    return {'$schema': base['$schema'] if '$schema' in base
            else 'https://json-schema.org/draft/2020-12/schema',
            '$id': RECEIVER_ID, '$ref': '#/$defs/ReceiverRunBinding',
            'title': 'AtlasRoute market-data receiver run binding v1',
            'description': ('Companion receiver configuration. It binds exact source '
                            'artifacts, selected native owners, canonical per-instrument '
                            'state sources, recovery mode and schema, limits, timers and '
                            'binary-owned capability evidence. It cannot override '
                            'economics or edit a source run artifact.'),
            '$defs': defs}


def journal_schema(base):
    """Build the receiver ATJR v2 payload schema."""
    extra = primitives()
    extra['RetainedBytes'] = closed(dict(length=integer(1421, 0), sha256=ref('hash'),
                                         hex=dict(type='string', pattern=r'^([0-9a-f]{2})*$',
                                                  maxLength=2842),
                                         raw=closed(dict(artifact=ref('ArtifactRef'),
                                                         begin=ref('U64S'), end=ref('U64S')))),
                                    ('hex', 'raw'))
    # Exactly one of the inline hex form or the raw artifact span is present: they are
    # alternative storage for one logical byte string, never both.
    extra['RetainedBytes']['oneOf'] = [{'required': ['hex'], 'properties': {'raw': False}},
                                       {'required': ['raw'], 'properties': {'hex': False}}]
    extra['ConnectionRef'] = closed(dict(host_id=ref('id'), boot_id=ref('id'),
                                         incarnation=ref('PositiveU64S'),
                                         local_address=ref('NumericAddress'),
                                         local_port=ref('Port'),
                                         peer_address=ref('NumericAddress'),
                                         peer_port=ref('Port'),
                                         protocol={'const': 'TCP'}))
    common = dict(schema_version={'const': 'atlas-md-receiver-journal/1'},
                  run_id=ref('id'), receiver_effective_hash=ref('hash'),
                  input_ordinal=ref('PositiveU64S'))
    datagram = closed(dict(
        observation_id=ref('id'), raw_span_id=ref('id'),
        receive_ordinal=ref('PositiveU64S'), channel_id=integer(4294967295),
        channel_epoch=ref('PositiveU64S'), path={'enum': ['A', 'B']},
        socket_generation=ref('PositiveU64S'),
        peer_address=ref('NumericAddress'), peer_port=ref('Port'),
        local_address=ref('NumericAddress'), local_port=ref('Port'),
        first_byte=ref('ClockStamp'), final_byte=ref('ClockStamp'),
        timestamp_method={'const': 'APPLICATION_DATAGRAM_COMPLETION'},
        complete={'type': 'boolean'}, bytes=ref('RetainedBytes'),
        ingress_loss_generation=ref('U64S'),
        kernel=ref('ClockStamp'), kernel_unavailable_reason=ref('Code'),
        original_length=integer(4294967295, 0),
        original_length_unavailable_reason=ref('Code')),
        ('kernel', 'kernel_unavailable_reason', 'original_length',
         'original_length_unavailable_reason'))
    # Each optional measurement is either present or explicitly unavailable: an absent
    # kernel stamp or original length must carry its own reason rather than becoming
    # zero or silently missing.
    datagram['allOf'] = [
        {'oneOf': [{'required': ['kernel'], 'properties': {'kernel_unavailable_reason': False}},
                   {'required': ['kernel_unavailable_reason'], 'properties': {'kernel': False}}]},
        {'oneOf': [{'required': ['original_length'],
                    'properties': {'original_length_unavailable_reason': False}},
                   {'required': ['original_length_unavailable_reason'],
                    'properties': {'original_length': False}}]}]
    alrc = closed(dict(attempt_id=ref('id'), request_id=ref('id'),
                       channel_id=integer(4294967295), channel_epoch=ref('PositiveU64S'),
                       connection=ref('ConnectionRef'), stream_begin=ref('U64S'),
                       stream_end=ref('U64S'), first_byte=ref('ClockStamp'),
                       final_byte=ref('ClockStamp'), bytes=ref('RetainedBytes')))
    transport = closed(dict(attempt_id=ref('id'), request_id=ref('id'),
                            channel_id=integer(4294967295),
                            channel_epoch=ref('PositiveU64S'),
                            connection=ref('ConnectionRef'),
                            event={'enum': ['CONNECTED', 'SEND_COMPLETE', 'SEND_FAILED',
                                            'READ_FAILED', 'CLOSED']},
                            observed_at=ref('ClockStamp'), reason=ref('Code'),
                            stream_begin=ref('U64S'), stream_end=ref('U64S'),
                            bytes=ref('RetainedBytes')),
                       ('stream_begin', 'stream_end', 'bytes'))
    # A retained span and its bytes appear together, or neither does. A failure with no
    # bytes is retained without fabricating a range.
    transport['dependentRequired'] = {'stream_begin': ['stream_end', 'bytes'],
                                      'stream_end': ['stream_begin', 'bytes'],
                                      'bytes': ['stream_begin', 'stream_end']}
    timer = closed(dict(timer_id=ref('id'),
                        timer_kind={'enum': ['AB_REPAIR', 'EVENT_TIMEOUT', 'AUX_FRESHNESS',
                                             'RECOVERY_ATTEMPT', 'RETRY_BACKOFF', 'DRAIN']},
                        scheduled=ref('ClockStamp'), fired=ref('ClockStamp'),
                        processing_generation=ref('PositiveU64S'),
                        channel_id=integer(4294967295), channel_epoch=ref('PositiveU64S'),
                        attempt_id=ref('id')),
                   ('channel_id', 'channel_epoch', 'attempt_id'))
    # The drain timer is not scoped to a stream; every other kind is.
    timer['allOf'] = [
        {'if': {'properties': {'timer_kind': {'const': 'DRAIN'}}, 'required': ['timer_kind']},
         'then': {'properties': {'channel_id': False, 'channel_epoch': False}},
         'else': {'required': ['channel_id', 'channel_epoch']}},
        {'if': {'properties': {'timer_kind': {'enum': ['RECOVERY_ATTEMPT', 'RETRY_BACKOFF']}},
                'required': ['timer_kind']},
         'then': {'required': ['attempt_id']},
         'else': {'properties': {'attempt_id': False}}}]
    ingress = closed(dict(scope={'enum': ['STREAM', 'ALL_SELECTED']},
                          loss_generation=ref('PositiveU64S'),
                          receive_ordinal=ref('PositiveU64S'),
                          observed_at=ref('ClockStamp'), reason=ref('Code'),
                          lost_observations=ref('PositiveU64S'),
                          channel_id=integer(4294967295),
                          channel_epoch=ref('PositiveU64S'),
                          highest_header_observed=ref('PositiveU32S')),
                     ('channel_id', 'channel_epoch', 'highest_header_observed'))
    ingress['allOf'] = [
        {'if': {'properties': {'scope': {'const': 'STREAM'}}, 'required': ['scope']},
         'then': {'required': ['channel_id', 'channel_epoch']}}]
    barrier = closed(dict(barrier_id=ref('id'), action={'enum': ['START', 'STOP']},
                          reason=ref('Code'),
                          previous_receiver_effective_hash=ref('hash')),
                     ('previous_receiver_effective_hash',))
    kinds = {'NATIVE_DATAGRAM': datagram, 'ALRC_FRAME': alrc,
             'RECOVERY_TRANSPORT': transport, 'TIMER_FIRED': timer,
             'INGRESS_FAULT': ingress, 'RUN_BARRIER': barrier}
    extra['ReceiverInput'] = {'oneOf': [
        closed(dict(common, input_id=ref('id'), applied_at=ref('ClockStamp'),
                    kind={'const': name}, data=shape))
        for name, shape in kinds.items()]}
    extra['ReceiverSelection'] = closed(dict(
        common, observation_id=ref('id'), packet_key=ref('PacketKey'),
        payload_sha256=ref('hash'),
        classification={'enum': ['SELECTED', 'EQUIVALENT', 'CONFLICT', 'FUTURE_BUFFERED',
                                 'LATE_UNVERIFIABLE', 'COVERED_LATE_EQUIVALENT',
                                 'COVERED_LATE_UNVERIFIABLE', 'AUX_DISCARDED_LATE']},
        comparison={'enum': ['EXACT_EQUAL', 'DIFFERENT', 'UNAVAILABLE', 'NOT_APPLICABLE']},
        processing_generation=ref('PositiveU64S'),
        compared_observation_id=ref('id'), chosen_observation_id=ref('id')),
        ('compared_observation_id', 'chosen_observation_id'))
    # A compared observation is required exactly for the two byte-comparison outcomes.
    extra['ReceiverSelection']['allOf'] = [
        {'if': {'properties': {'comparison': {'enum': ['EXACT_EQUAL', 'DIFFERENT']}},
                'required': ['comparison']},
         'then': {'required': ['compared_observation_id']},
         'else': {'properties': {'compared_observation_id': False}}}]
    # The named state projection whose canonical bytes the commit digest covers.
    side = closed(dict(domain={'enum': ['EXPLICIT', 'DISSEMINATED_IMPLIED']},
                       side={'enum': ['BUY', 'SELL']},
                       depth_limit=integer(10, 0),
                       levels=arr(closed(dict(price=ref('I64S'),
                                              quantity=ref('PositiveU64S'))), 10),
                       tail={'enum': ['KNOWN_EMPTY', 'UNKNOWN']},
                       crossed={'type': 'boolean'}))
    extra['ReceiverStateProjection'] = closed(dict(
        schema_version={'const': 'atlas-md-receiver-state/1'},
        run_id=ref('id'), receiver_effective_hash=ref('hash'), catalog_sha256=ref('hash'),
        cut=ref('ChannelCut'), lineage_epoch=ref('PositiveU64S'),
        native_report_baselines=arr(closed(dict(instrument_id=ref('id'),
                                                last_report_sequence=ref('U32S'))), 128, 1),
        instruments=arr(closed(dict(
            instrument_id=ref('id'), definition_version=ref('PositiveU64S'),
            explicit_version=ref('PositiveU64S'), implied_version=ref('PositiveU64S'),
            trading_state={'enum': ['UNKNOWN', 'CLOSED', 'PREOPEN', 'OPEN', 'HALTED',
                                    'EXPIRED']},
            order_permission={'type': 'boolean'},
            implication_permission={'type': 'boolean'},
            validity={'enum': ['VALID', 'STALE', 'INVALID']},
            synchronization={'enum': ['UNSYNCHRONIZED', 'LIVE', 'GAP_DETECTED',
                                      'SNAPSHOT_PENDING', 'APPLYING_SUCCESSORS', 'FAILED']},
            sides=arr(side, 4, 4))), 128, 1)))
    # A commit records the cut its generation sits at. A generation that establishes no
    # new cut — an invalidation published before any complete event, for instance — must
    # say so with its own reason instead of writing a zero cut, which would read as a
    # real cut at channel zero, sequence zero.
    commit = closed(dict(core_sequence=ref('PositiveU64S'), cut=ref('ChannelCut'),
                         no_cut_reason=ref('Code'),
                         lineage_epoch=ref('PositiveU64S'), state_sha256=ref('hash'),
                         views=arr(closed(dict(instrument_id=ref('id'),
                                               explicit_version=ref('PositiveU64S'),
                                               implied_version=ref('PositiveU64S'))),
                                   128)),
                    ('cut', 'no_cut_reason'))
    commit['oneOf'] = [{'required': ['cut'], 'properties': {'no_cut_reason': False}},
                       {'required': ['no_cut_reason'], 'properties': {'cut': False}}]
    outcomes = {
        'COMMIT': commit,
        'INVALIDATION': closed(dict(generation=ref('PositiveU64S'),
                                    validity={'enum': ['VALID', 'STALE', 'INVALID']},
                                    synchronization={'enum': ['UNSYNCHRONIZED', 'LIVE',
                                                              'GAP_DETECTED',
                                                              'SNAPSHOT_PENDING',
                                                              'APPLYING_SUCCESSORS',
                                                              'FAILED']},
                                    available={'type': 'boolean'},
                                    last_cut=ref('ChannelCut')), ('last_cut',)),
        'RECOVERY_REQUEST': closed(dict(attempt_id=ref('id'), request_id=ref('id'),
                                        channel_id=integer(4294967295),
                                        channel_epoch=ref('PositiveU64S'),
                                        mode=ref('Code'),
                                        scope=arr(ref('id'), 128, 1),
                                        after_cut=ref('ChannelCut')), ('after_cut',)),
        'RECOVERY_RESULT': closed(dict(
            attempt_id=ref('id'), request_id=ref('id'),
            processing_generation=ref('PositiveU64S'),
            snapshot_source={'enum': ['ALRC', 'NATIVE_SBE']}, snapshot_id=ref('id'),
            snapshot_sha256=ref('hash'), snapshot_cut=ref('ChannelCut'),
            cut_packet_message_count=integer(44), final_cut=ref('ChannelCut'),
            lineage_epoch=ref('PositiveU64S'), core_sequence=ref('PositiveU64S'),
            state_sha256=ref('hash')),
            ('snapshot_source', 'snapshot_id', 'snapshot_sha256', 'snapshot_cut',
             'cut_packet_message_count', 'final_cut', 'lineage_epoch', 'core_sequence',
             'state_sha256')),
        'AUX_REBASE': closed(dict(channel_id=integer(4294967295),
                                  channel_epoch=ref('PositiveU64S'),
                                  processing_generation=ref('PositiveU64S'),
                                  abandoned_begin=ref('PositiveU32S'),
                                  abandoned_end=ref('PositiveU32S'),
                                  processing_next=ref('PositiveU32S')),
                             ('processing_next',)),
        'FAULT': closed(dict(loss_generation=ref('U64S'), counter=ref('PositiveU64S'))),
        'SEAL': closed(dict(last_input_ordinal=ref('U64S'),
                            packet_completeness={'enum': ['COMPLETE', 'INCOMPLETE',
                                                          'UNKNOWN']},
                            trace_completeness={'enum': ['COMPLETE', 'INCOMPLETE',
                                                         'UNKNOWN']},
                            last_verified_owner_sequence=ref('U64S'))),
    }
    results = ['OK', 'STAGED', 'REJECTED', 'FAILED', 'INCOMPLETE', 'CANCELED']
    variants = []
    for name, shape in outcomes.items():
        variant = closed(dict(common, kind={'const': name}, emitted_at=ref('ClockStamp'),
                              channel_ids=arr(integer(4294967295), 16, 1, True),
                              instrument_ids=arr(ref('id'), 128, 0, True),
                              result={'enum': results}, reason=ref('Code'),
                              trace_ids=arr(ref('id'), 128, 0, True), data=shape))
        if name == 'RECOVERY_RESULT':
            # Installation fields are required exactly on an OK result and forbidden on
            # every non-OK result, so a rejected recovery cannot carry success fields.
            variant['allOf'] = [
                {'if': {'properties': {'result': {'const': 'OK'}}, 'required': ['result']},
                 'then': {'properties': {'data': {'required': [
                     'snapshot_source', 'snapshot_id', 'snapshot_sha256', 'snapshot_cut',
                     'cut_packet_message_count', 'final_cut', 'lineage_epoch',
                     'core_sequence', 'state_sha256']}}},
                 'else': {'properties': {'data': {'properties': {
                     'snapshot_source': False, 'snapshot_id': False,
                     'snapshot_sha256': False, 'snapshot_cut': False,
                     'cut_packet_message_count': False, 'final_cut': False,
                     'lineage_epoch': False, 'core_sequence': False,
                     'state_sha256': False}}}}}]
        variants.append(variant)
    extra['ReceiverOutcome'] = {'oneOf': variants}
    defs = closure(base, (), extra)
    return {'$schema': 'https://json-schema.org/draft/2020-12/schema', '$id': JOURNAL_ID,
            'title': 'AtlasRoute receiver journal payloads v1',
            'description': ('Closed ATJR version-two receiver journal payloads. Timers, '
                            'faults and transport outcomes are original replay inputs; '
                            'recorded selections and outcomes are deterministic '
                            'assertions, not a substitute for executing the reducers.'),
            '$defs': defs}


def registry(journal_bytes):
    """Build the receiver journal registry beside the frozen LAB registry."""
    lab = (ROOT / LAB_REGISTRY).read_bytes()
    return {
        'registry_version': 'atlas-md-receiver-protocol/1',
        'package': 'atlas-contracts/3.0.0',
        # The frozen LAB registry this one is layered beside, bound by exact bytes.
        'base_lab_registry_sha256': hashlib.sha256(lab).hexdigest(),
        'journal_file_version': 2,
        'journal_record_version': 2,
        # File kind three is the receiver journal; the existing v1 binary accepts only
        # kinds one and two and is unchanged.
        'file_kinds': {'3': 'RECEIVER_JOURNAL'},
        # Appended after the committed journal tags one through ten.
        'record_types': {'11': 'ReceiverInput', '12': 'ReceiverSelection',
                         '13': 'ReceiverOutcome'},
        # Appended after the frozen JSON payload identities one through six. These
        # identities are valid only for the corresponding version-two tags above.
        'json_payload_schemas': {'7': 'receiver-input', '8': 'receiver-selection',
                                 '9': 'receiver-outcome'},
        'stages': dict(STAGES),
        'payload_schema_sha256': hashlib.sha256(journal_bytes).hexdigest(),
    }


def generate():
    """Write all three artifacts plus their embedded copies."""
    base = json.loads((ROOT / 'contracts/shared-v2.schema.json').read_bytes())['$defs']
    binding = receiver_binding(base)
    write('contracts/market-data-receiver-v1.schema.json', binding)
    journal = journal_schema(base)
    write('contracts/receiver-journal-v1.schema.json', journal)
    journal_bytes = (ROOT / 'contracts/receiver-journal-v1.schema.json').read_bytes()
    (ROOT / 'protocol/md-receiver-v1.json').write_text(
        json.dumps(registry(journal_bytes), sort_keys=True, separators=(',', ':')) + '\n')
    (ROOT / 'core/src/receiver_schema.inc').write_text(
        '// Trusted receiver companion binding definitions generated by\n'
        '// tools/shared/generate_receiver_schemas.py. Released v1/v2 schemas are not\n'
        '// regenerated here and keep their exact bytes.\n'
        'R"atlasmdr(' + json.dumps(binding, sort_keys=True, separators=(',', ':')) +
        ')atlasmdr"\n')
    (ROOT / 'core/src/receiver_journal_schema.inc').write_text(
        '// Trusted receiver journal payload definitions generated by\n'
        '// tools/shared/generate_receiver_schemas.py. The frozen LAB registry and the\n'
        '// version-one journal format are unchanged.\n'
        'R"atlasmdj(' + json.dumps(journal, sort_keys=True, separators=(',', ':')) +
        ')atlasmdj"\n')


if __name__ == '__main__':
    generate()
