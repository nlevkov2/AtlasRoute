#!/usr/bin/env python3
"""Generate isolated v2 representation contracts without rewriting v1 artifacts.

The trusted C++ registry embeds these exact definitions. Schemas describe shape;
semantic loaders must additionally prove catalog ownership, hashes, capacities,
accounting lineage and binary capability evidence before enabling services.
"""
import copy
import json
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]


def obj(properties, optional=()):
    """Build a closed record, requiring every field except explicitly optional ones."""
    return dict(type='object', properties=properties, additionalProperties=False,
                required=[k for k in properties if k not in optional])


def arr(items, maximum, minimum=0, unique=False):
    """Bound an array and optionally require distinct JSON values."""
    value = dict(type='array', items=items, minItems=minimum, maxItems=maximum)
    if unique:
        value['uniqueItems'] = True
    return value


def ref(name):
    """Reference a definition in the same trusted document."""
    return {'$ref': '#/$defs/' + name}


def enum(*values):
    """Declare a closed string enumeration."""
    return {'enum': list(values)}


def integer(maximum=4294967295, minimum=1):
    """Describe a bounded numeric registry/count field."""
    return dict(type='integer', minimum=minimum, maximum=maximum)


def string(maximum=4096, minimum=1):
    """Describe a bounded Unicode string; byte limits need semantic validation."""
    return dict(type='string', minLength=minimum, maxLength=maximum)


def write(path, value):
    """Write deterministic schema bytes; no legacy destination is accepted here."""
    assert 'v2' in path or path.endswith('scenario-v1.schema.json')
    (ROOT / path).write_text(json.dumps(value, sort_keys=True, separators=(',', ':')) + '\n')


def generate():
    """Extend an owned copy of v1 definitions at an explicit material boundary."""
    base = json.loads((ROOT / 'contracts/shared-v1.schema.json').read_bytes())
    d = copy.deepcopy(base['$defs'])
    u32 = integer()
    policy = dict(correction_policy={'const': 'ECONOMIC_REVERSAL_PAUSE_V1'},
                  correction_fee_policy={'const': 'RETAIN_CUMULATIVE_CHARGES_V1'},
                  futures_cash_policy={'const': 'FEES_ONLY_NO_SETTLEMENT_V1'})
    d['Selection'] = obj(dict(instrument_ids=arr(ref('id'), 128, 1, True),
                             profile_ids=arr(u32, 128, 1, True),
                             publication_channel_ids=arr(u32, 16, 1, True),
                             engine_channel_ids=arr(u32, 16, 0, True)))
    d['NativeBinding'] = obj(dict(
        layout_id={'const': 'CME-MDP3-S1-V13-ATLAS-LAB-1'}, layout_sha256=ref('hash'),
        source_channel_id=u32, definition_channel_id=u32, snapshot_channel_id=u32,
        instrument_ids=arr(ref('id'), 128, 1, True),
        definition_a=ref('endpoint'), definition_b=ref('endpoint'),
        snapshot_a=ref('endpoint'), snapshot_b=ref('endpoint'),
        definition_interval_ns=ref('PositiveCounter'), snapshot_interval_ns=ref('PositiveCounter'),
        max_datagram_bytes={'const': 1420}, recovery_mode={'const': 'LAB_ALRC_NATIVE_CUT_V1'}))
    d['channel']['properties']['native'] = ref('NativeBinding')
    d['channel']['allOf'] = [dict(
        **{'if': {'properties': {'format': {'const': 'DOCUMENTED_SUBSET'}}},
           'then': {'required': ['native']},
           'else': {'properties': {'native': False}}})]
    limits = dict(file_bytes=ref('u64'), event_count=integer(65536),
        event_payload_bytes=integer(4096), order_refs=integer(65536), json_depth=integer(32),
        horizon_ns=ref('u64'), max_delay_ns=ref('u64'), max_jitter_ns=ref('u64'),
        max_outage_ns=ref('u64'), max_stall_ns=ref('u64'), report_fault_count=integer(1000000),
        pending_kernel_events=integer(262144), resting_orders=integer(8192),
        pending_feed_packets=integer(8192), pending_feed_bytes=ref('u64'))
    d['ScenarioBinding'] = obj(dict(artifact_role={'const': 'SCENARIO'},
        schema_role={'const': 'SCENARIO_SCHEMA'}, format_version={'const': 'atlas-scenario/1'},
        source_clock_id=u32, time_origin={'const': 'AFTER_MARKET_OPEN_COMMIT'},
        invalid_event_policy={'const': 'FAIL_RUN_BEFORE_EVENT_COMMIT'},
        effective_configuration_sha256=ref('hash'), limits=obj(limits)))
    for name in ('configuration',):
        d[name]['properties'].update(policy, selection=ref('Selection'), scenario_binding=ref('ScenarioBinding'))
        d[name]['properties']['schema_version'] = {'const': 'atlas-contracts/2.0.0'}
        d[name]['required'] += list(policy) + ['selection', 'scenario_binding']
    # Dynamic policy maps use canonical IDs as keys; semantic resolution remains mandatory.
    numeric_text = dict(type='string', pattern='^(0|[1-9][0-9]*)$', maxLength=20)
    positive_text = dict(type='string', pattern='^[1-9][0-9]*$', maxLength=19)
    script_ref = dict(type='string', pattern='^[A-Za-z0-9_:-]+$', minLength=1, maxLength=64)
    events = []
    common = dict(time_ns=ref('u64'))
    place = obj(dict(common, type={'const': 'PLACE'}, ref=script_ref, instrument=ref('id'),
        side=enum('BUY', 'SELL'), price=ref('Decimal'), quantity=positive_text,
        tif=enum('DAY', 'IOC'), display=numeric_text, lmm=numeric_text), ('display', 'lmm'))
    events.append(place)
    events.append(obj(dict(common, type={'const': 'CANCEL'}, ref=script_ref)))
    events.append(obj(dict(common, type={'const': 'STATE'}, instrument=ref('id'),
                           state=enum('CLOSED', 'PREOPEN', 'OPEN', 'HALTED', 'EXPIRED'))))
    events.append(obj(dict(common, type={'const': 'CORRECT'}, endpoint=positive_text,
                           target={'const': 'LATEST_CLIENT_EXECUTION'}, price=ref('Decimal')), ('price',)))
    faults = {
        'FEED': dict(channel=positive_text, feed=enum('INCREMENTAL', 'DEFINITION', 'SNAPSHOT'),
                     path=enum('A', 'B', 'BOTH'), loss_bp=numeric_text,
                     delay_ns=ref('u64'), jitter_ns=ref('u64')),
        'DISCONNECT': dict(endpoint=positive_text),
        'OUTAGE': dict(endpoint=positive_text, duration_ns=ref('u64')),
        'REPORT_DELAY': dict(endpoint=positive_text, delay_ns=ref('u64')),
        'REPORT_DUPLICATE': dict(endpoint=positive_text, count=numeric_text),
        'REPORT_DROP': dict(endpoint=positive_text, count=numeric_text),
        'PARTIAL_WRITE': dict(endpoint=positive_text),
        'FORWARDING_HOLD': dict(endpoint=positive_text, delay_ns=ref('u64')),
        'STALE_HOLDINGS': dict(stale=enum('TRUE', 'FALSE')),
        'STALL': dict(duration_ns=ref('u64'))}
    for name, fields in faults.items():
        events.append(obj(dict(common, type={'const': 'FAULT'}, fault={'const': name}, **fields)))
    d['ScenarioEvent'] = {'oneOf': events}
    background = dict(stream_name=string(64), instruments=arr(obj(dict(instrument_id=ref('id'), factor_group=u32)),128,1))
    for name in ('shock_down_bp', 'shock_up_bp', 'add_bp', 'cancel_bp', 'marketable_bp',
                 'min_lots', 'max_lots', 'min_ticks', 'max_ticks', 'initial_levels',
                 'orders_per_level', 'add_latency_ms'):
        background[name] = numeric_text
    d['Scenario'] = obj(dict(schema_version={'const': 'atlas-scenario/1'},
        events=arr(ref('ScenarioEvent'), 65536), description=string(4096, 0),
        native_depth=enum('0', '1', '2'),
        matching=dict(type='object', maxProperties=128, additionalProperties=u32),
        implied_tie_order=enum('STANDARD', 'REVERSED'),
        background=obj(background, tuple(k for k in background if k not in ('stream_name','instruments'))),
        public_feeds=obj(dict(profile=enum('PRECISE','CONFLATED'), interval_ns=ref('u64'),
                             delay_ns=ref('u64'), jitter_ns=ref('u64')),
                         ('interval_ns','delay_ns','jitter_ns'))),
        ('description','native_depth','matching','implied_tie_order','background','public_feeds'))
    d['StreamPacketWatermark']=obj(dict(channel_id=u32,channel_epoch=ref('PositiveCounter'),last_canonical_sequence=ref('u64')))
    d['RunResult']['properties']['stream_packet_watermarks']=arr(ref('StreamPacketWatermark'),16,0,True)
    d['RunResult']['required'].append('stream_packet_watermarks')
    # Explicit v2 accounting names never reinterpret historical LAB wire counters.
    child = d['ChildState']
    child['properties']['historical_filled_quantity'] = child['properties'].pop('filled_quantity')
    child['required'].remove('filled_quantity')
    child['properties'].update(economic_filled_quantity=ref('NativeQuantity'),
        economic_progress=ref('rat'), accounting_revision=ref('PositiveCounter'))
    child['required'] += ['historical_filled_quantity','economic_filled_quantity','economic_progress','accounting_revision']
    if 'ParentProjection' in d:
        parent = d['ParentProjection']
        parent['properties'].update(historical_executed_progress=ref('rat'),
            correction_state=enum('NONE','PENDING_GROUP','RECONCILING','RECONCILED'),
            correction_resume_required=dict(type='boolean'), accounting_revision=ref('PositiveCounter'))
        parent['required'] += ['historical_executed_progress','correction_state','correction_resume_required','accounting_revision']
    gateway = copy.deepcopy(child)
    for key in ('parent_id','economic_progress','pending_request_ids','publication_fence','reconciliation'):
        gateway['properties'].pop(key, None)
        if key in gateway['required']: gateway['required'].remove(key)
    gateway['properties']['accepted_semantic_hash']=ref('hash')
    gateway['required'].append('accepted_semantic_hash')
    d['GatewayChildAccounting'] = gateway
    frozen_group = obj(dict(content_sha256=ref('hash'),group=ref('EconomicGroup')))
    d['ExecutionLineageRecord'] = obj(dict(origin_execution_id=ref('id'), child_id=ref('id'),
        instrument_id=ref('id'),quantity_domain=enum('CONTRACT','SHARE_STEP','SPOT_BASE_STEP'),
        original_group=frozen_group,historical_target_quantity=ref('PositiveNativeQuantity'),
        status=enum('ACTIVE','BUSTED'),active_group=frozen_group,
        economic_target_quantity=ref('NativeQuantity'),applied_correction_ids=arr(ref('id'),65536,0,True)),('active_group',))
    d['ExecutionLineageRecord']['allOf']=[{
        'if':{'properties':{'status':{'const':'ACTIVE'}}},
        'then':{'required':['active_group']},
        'else':{'properties':{'active_group':False,'economic_target_quantity':{'const':'0'}}}}]
    d['CorrectionDigest'] = obj(dict(correction_id=ref('id'),child_id=ref('id'),reason=enum('TRADE_BUST','PRICE_ADJUSTMENT'),semantic_sha256=ref('hash'),
        prior_execution_id=ref('id'),prior_group_version=integer(),prior_group_sha256=ref('hash'),
        replacement_execution_id=ref('id'),replacement_group_sha256=ref('hash')),
        ('replacement_execution_id','replacement_group_sha256'))
    d['CorrectionDigest']['allOf']=[
        {'if':{'required':['replacement_execution_id']},'then':{'required':['replacement_group_sha256']}},
        {'if':{'required':['replacement_group_sha256']},'then':{'required':['replacement_execution_id']}}]
    recovery = d['AccountRecovery']
    recovery['properties']['format_version']={'const':2}
    recovery['properties']['children']=arr(ref('GatewayChildAccounting'),65536)
    recovery['properties']['executions']=arr(ref('ExecutionLineageRecord'),65536)
    recovery['properties']['corrections']=arr(ref('CorrectionDigest'),65536)
    recovery['properties'].update(policy,accounting_revision=ref('PositiveCounter'),
        pending_corrections=arr(ref('CorrectionDigest'),65536))
    recovery['required']+=list(policy)+['accounting_revision','pending_corrections']
    # A gateway has no engine parent mapping and may not manufacture its progress/residuals.
    recovery['properties'].pop('terminal_residuals',None)
    recovery['required'].remove('terminal_residuals')
    recovery['allOf']=[{'if':{'properties':{'account_scope':{'const':'FUTURES'}}},
        'then':{'properties':{'executions':{'items':{'properties':{
            'original_group':{'properties':{'group':{'properties':{'settlements':{'maxItems':0}}}}},
            'active_group':{'properties':{'group':{'properties':{'settlements':{'maxItems':0}}}}}}}}}}}]
    d['software']['properties']['contract_version'] = {'const': 'atlas-contracts/2.0.0'}
    d['software']['properties']['config_version'] = {'const': '2'}
    field = obj(dict(name=string(128), offset=integer(65535,0),
        primitive=enum('char','int8','uint8','int16','uint16','int32','uint32','int64','uint64'),
        length=integer(65535,0), presence=enum('REQUIRED','OPTIONAL','CONSTANT'),
        semantic=string(128), null=string(64,0), exponent=integer(18,-18)), ('null','exponent'))
    padding = arr(obj(dict(offset=integer(65535,0),length=integer(65535))),256)
    group = obj(dict(name=string(128), entry_block_length=integer(65535),
        dimension_length=enum(3,8), block_length_offset={'const':0},
        block_length_width={'const':2}, count_offset=enum(2,7), count_width={'const':1},
        max_count={'const':255}, fields=arr(field,256), padding=padding))
    group['allOf'] = [{'if':{'properties':{'dimension_length':{'const':3}}},
                      'then':{'properties':{'count_offset':{'const':2}}},
                      'else':{'properties':{'count_offset':{'const':7}}}}]
    layout = obj(dict(schema_id={'const':1}, schema_version={'const':13},
        template_id=enum(30,46,48,52,54,56), block_length=integer(65535),
        fields=arr(field,256,1), groups=arr(group,5), padding=padding,
        packet_framing=string(2048), message_framing=string(2048),
        event_end_semantics=string(2048),
        book_operation_mapping=copy.deepcopy(d['NativeLayout']['properties']['layouts']['items']['properties']['book_operation_mapping'])))
    support = obj(dict(state=enum('DECLARED','IMPLEMENTED','TESTED'), feature=string(128),
        version={'const':'2'}, test_references=arr(string(4096),128)))
    support['allOf']=[{'if':{'properties':{'state':{'const':'TESTED'}}},'then':{'properties':{'test_references':{'minItems':1}}}}]
    publisher, decoder = copy.deepcopy(support), copy.deepcopy(support)
    publisher['properties']['feature']={'const':'cme-mdp3-publisher'}
    decoder['properties']['feature']={'const':'cme-mdp3-engine-decoder'}
    byte_layout=copy.deepcopy(d['artifact'])
    byte_layout['properties']['role']={'const':'NATIVE_BYTE_LAYOUT'}
    d['NativeLayout'] = obj(dict(manifest_version={'const':2},
        format={'const':'CME_MDP3_V13_LAB'},layout_id={'const':'CME-MDP3-S1-V13-ATLAS-LAB-1'},
        schema_id={'const':1},schema_version={'const':13},
        source=obj(dict(url=string(2048),length=ref('u64'),sha256=ref('hash'),
            retrieval_status=enum('NOT_ACQUIRED','ACQUIRED_UNAUDITED','AUDITED'),retrieval_utc=string(64))),
        byte_layout=byte_layout,publisher=publisher,engine_decoder=decoder,
        enabled_publication_channels=arr(u32,16,0,True),enabled_engine_channels=arr(u32,16,0,True),
        supported_templates={'const':[30,46,48,52,54,56]},
        required_semantics=copy.deepcopy(base['$defs']['NativeLayout']['properties']['required_semantics']),
        layouts=arr(layout,6,6),unsupported_template_policy={'const':'INVALIDATE_KNOWN_SCOPE_ELSE_CHANNEL'},
        harmless_skip_templates=arr(u32,0),audited={'type':'boolean'}))
    d['SharedBundle']['properties']['schema_version']={'const':'atlas-contracts/2.0.0'}
    # Runtime manifests bind exact scenario/schema/native bytes, rather than mutable CLI paths.
    d['RunManifest'] = copy.deepcopy(d['configuration'])
    d['RunManifest']['properties']['kind']={'const':'RUN_MANIFEST'}
    d['RunManifest']['properties']['artifacts']=arr(ref('artifact'),128,17)
    d['RunManifest']['required'].append('artifacts')
    roles=d['artifact']['properties']['role']['enum']
    for role in ('SHARED_SCHEMA','NATIVE_BYTE_LAYOUT','SCENARIO_SCHEMA','SCENARIO','LEGACY_SCENARIO_SOURCE','CLOCK_REGISTRY','NATIVE_SCHEMA_SOURCE'):
        if role not in roles: roles.append(role)
    # Financial schema successors require explicit behavior; no v1 field is widened.
    for definition in d.values():
        if isinstance(definition,dict) and 'schema_version' in definition.get('properties',{}):
            version = definition['properties']['schema_version']
            if version.get('enum') == ['atlas-contracts/1.0.0'] or version.get('const') == 'atlas-contracts/1.0.0':
                definition['properties']['schema_version']={'const':'atlas-contracts/2.0.0'}
    d['matching']['properties']['tie_order']['items']['enum'].append('STAGE_PRIORITY')
    d['profile']['properties']['matching_policies']['maxItems']=10
    d['profile']['properties']['name']['enum']+=['RATES_MIXED_TICK','FX_CALENDAR_LAB']
    d['bundle']['properties']['artifacts']['minItems']=16
    d['bundle']['properties']['artifacts']['maxItems']=32
    d['catalog']['properties']['matching']['maxItems']=10
    d['profiles']['properties']['profiles']['maxItems']=9
    d['instrument']['properties']['lmm_ids']=arr(integer(1000),16,0,True)
    d['instrument']['required'].append('lmm_ids')
    d['allocation']['properties'].update(leg_price_rule=enum('EXISTING_TAG_RULE','EQUAL_SHIFT_FROZEN',
        'ANCHOR_ALL_BUT_LAST_FROZEN','PRESERVE_SOURCE_ECONOMICS','JOINT_CALENDAR_SOURCE_ECONOMICS'),
        allow_private_off_tick={'type':'boolean'})
    d['allocation']['required']+=['leg_price_rule','allow_private_off_tick']
    d['recipe']['properties']['publication_policy']=enum('NATIVE_AND_REQUIRED_LEG_TRADES','STRATEGIES_ONLY')
    d['recipe']['required'].append('publication_policy')
    document = dict(base, **{'$id':'https://atlasroute.invalid/contracts/shared-v2.schema.json', '$defs':d,
        'title':'AtlasRoute shared contracts v2','description':'Version-two representation contracts; runtime/capability and lineage validation are separate required gates.'})
    write('contracts/shared-v2.schema.json', document)
    foundation=dict(document, **{'$id':'https://atlasroute.invalid/contracts/schemas/foundations-v2.schema.json','$ref':'#/$defs/bundle'})
    write('contracts/schemas/foundations-v2.schema.json',foundation)
    for name,definition in [('api-v2','ParentRequest'),('run-result-v2','RunResult')]:
        write('contracts/'+name+'.schema.json',dict(document, **{'$id':f'https://atlasroute.invalid/contracts/{name}.schema.json','$ref':'#/$defs/'+definition}))
    analytics=copy.deepcopy(json.loads((ROOT/'contracts/analytics-v1.json').read_bytes()))
    analytics['version']=2
    analytics['description']='V2 retains physical observations separately from canonical stream keys; all delivery feeds have distinct ChannelIds.'
    for dataset in analytics['datasets'].values():
        dataset['schema']='shared-v2.schema.json'
        for column in dataset['columns'].values():
            if column.get('unit')=='see shared-v1 schema definition': column['unit']='see shared-v2 schema definition'
    key_columns=dict(run_id=dict(logical_type='FIXED_BINARY_16',nullable=False,unit='canonical bytes'),
        channel_id=dict(logical_type='UINT32',nullable=False,unit='registered delivery stream'),
        channel_epoch=dict(logical_type='UINT64_DECIMAL_STRING',nullable=False,unit='epoch'),
        packet_sequence=dict(logical_type='UINT64_DECIMAL_STRING',nullable=False,unit='per-stream packet sequence'))
    for name in ('canonical_packets','canonical_messages'):
        columns=copy.deepcopy(key_columns)
        keys=list(columns)
        if name=='canonical_messages':
            columns['message_ordinal']=dict(logical_type='UINT32',nullable=False,unit='zero-based within packet')
            keys.append('message_ordinal')
        columns['payload_sha256']=dict(logical_type='FIXED_BINARY_32',nullable=False,unit='exact canonical bytes')
        analytics['datasets'][name]=dict(primary_key=keys,join_keys=keys,columns=columns,schema='shared-v2.schema.json')
    analytics['identity_definitions']=dict(message_key={'$ref':'shared-v2.schema.json#/$defs/MessageKey'},channel_cut={'$ref':'shared-v2.schema.json#/$defs/ChannelCut'})
    write('contracts/analytics-v2.json',analytics)

    for name, definition in [('scenario-v1','Scenario'),('native-layout-v2','NativeLayout'),('account-recovery-v2','AccountRecovery')]:
        standalone = dict(document, **{'$id':f'https://atlasroute.invalid/contracts/{name}.schema.json', '$ref':'#/$defs/'+definition})
        write('contracts/'+name+'.schema.json', standalone)
    (ROOT/'core/src/shared_v2_schema.inc').write_text('// Trusted v2 shape definitions generated by tools/shared/generate_v2_schemas.py.\n// Immutable v1 schemas and wire formats are not regenerated here.\nR"atlasv2('+json.dumps(document,sort_keys=True,separators=(',',':'))+')atlasv2"\n')


if __name__ == '__main__':
    generate()
