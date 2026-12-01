#!/usr/bin/env python3
"""Create small self-contained CONTRACT_ONLY examples and immutable artifact bindings.

No matching, HTTP or capture service is simulated here. Examples deliberately include
private-terminal/public-pending state, unknown counters, causal fan-in/out and exact
cut/range identities, so independent validators can reject dishonest interpretations.
"""
import copy
import hashlib
import json
import shutil
from pathlib import Path
ROOT=Path(__file__).resolve().parents[2]
OUT=ROOT/'scenarios/shared'
OUT.mkdir(exist_ok=True)


def compact(v):
    """Encode the restricted canonical project JSON form with sorted UTF-8 keys."""
    return json.dumps(v,sort_keys=True,ensure_ascii=False,separators=(',',':')).encode()


def save(name,v):
    """Write deterministic LF JSON; hashes include the exact terminating LF."""
    (OUT/name).write_bytes(compact(v)+b'\n')


def identity(n):
    """Generate the published producer/counter byte form without importing C++ code."""
    return (n.to_bytes(8,'little')+(1).to_bytes(8,'little')).hex()


configuration=json.loads((ROOT/'scenarios/foundations/configuration.json').read_bytes())
# New capacity choices have their own exact immutable artifact identity; imported
# Task 1A files/root remain unchanged. No financial unit or static policy is altered.
configuration['transport']['safety_keys']=1024
configuration['transport']['trace_queue']=16384
# This stable source index excludes generated fixture bytes, OpenAPI examples and
# compatibility copies, which contain this configuration's own content identity.
# The release inventory separately hashes every source/artifact and compiled binary.
source_index=[]
for folder in ('core','tools','tests','cmake','dev','protocol','contracts'):
    for path in sorted((ROOT/folder).rglob('*')):
        if not path.is_file() or '__pycache__' in path.parts or 'baselines' in path.parts or 'corpus' in path.parts or path.name=='openapi.json':continue
        if path.suffix not in ('.cpp','.hpp','.inc','.py','.json','.cmake') and path.name not in ('check_contracts','bootstrap','bootstrap_os'):continue
        source_index.append([path.relative_to(ROOT).as_posix(),hashlib.sha256(path.read_bytes()).hexdigest()])
source_hash=hashlib.sha256(compact(source_index)).hexdigest()
configuration['software']['software_hash']=source_hash
configuration['software']['dirty_tree']=source_hash
configuration['software']['build_hash']=hashlib.sha256((ROOT/'CMakeLists.txt').read_bytes()+(ROOT/'CMakePresets.json').read_bytes()).hexdigest()
save('configuration-v1b.json',configuration)
run=identity(90);host=identity(91);boot=identity(92)
H=hashlib.sha256((OUT/'configuration-v1b.json').read_bytes()).hexdigest()
catalog=json.loads((ROOT/'scenarios/foundations/catalog.json').read_bytes())
by_alias={a:i for i in catalog['instruments'] for a in i['aliases']}
inst=by_alias['LAB:ES:DEC26'];es=inst['id'];mes=by_alias['LAB:MES:DEC26']['id'];nes=by_alias['LAB:NES:DEC26']['id']
cut={'channel_id':2,'channel_epoch':'1','packet_sequence':'7','message_ordinal':1,'event_ordinal':'3'}
stamp={'host_id':host,'boot_id':boot,'clock_id':1,'clock_epoch':'1','domain':'VIRTUAL_LOGICAL','value_ns':'100'}
message={'run_id':run,'channel_id':2,'channel_epoch':'1','packet_sequence':'7','message_ordinal':0}
last=dict(message,message_ordinal=1)
delta={'instrument_id':es,'definition_version':'1','instrument_sequence':'1','domain':'EXPLICIT','side':'SELL','action':'UPSERT_PRICE','price':'700025','quantity':'10'}
status={'instrument_id':es,'raw_state':'OPEN','normalized_state':'OPEN','order_permission':True,'implication_permission':False,'proxy_reference_valid':True,'capability_version':'1'}
event={'run_id':run,'config_hash':H,'config_epoch':'1','catalog_hash':hashlib.sha256((ROOT/'scenarios/foundations/catalog.json').read_bytes()).hexdigest(),'catalog_epoch':'1','channel_id':2,'channel_epoch':'1','event_ordinal':'3','first':message,'last':last,'instrument_cuts':[{'instrument_id':es,'instrument_sequence':'1'}],'ordered_records':[{'type':'BOOK_DELTA','body':delta},{'type':'EVENT_END','body':{'channel_epoch':'1','event_ordinal':'3','first':message,'last':last,'authoritative':True}}],'observation_refs':[identity(100)],'causal_refs':[],'validity':'VALID'}
observation={'observation_id':identity(100),'run_id':run,'host_id':host,'boot_id':boot,'adapter':'LAB_MD_V1','channel_id':2,'path':'A','receive_ordinal':'1','first_byte':stamp,'final_byte':dict(stamp,value_ns='110'),'raw_span_id':identity(101),'decode_outcome':'VALID'}
money={'currency':1,'amount':'0'}
child={'child_id':identity(102),'parent_id':identity(103),'instrument_id':nes,'quantity_domain':'CONTRACT','original_quantity':'2','filled_quantity':'2','leaves_quantity':'0','maximum_still_fillable':'0','lifecycle':'TERMINAL','terminal_reason':'FILLED','cancellation':'NONE','execution_certainty':'KNOWN','pending_request_ids':[],'cumulative_fee':money,'session_id':identity(104),'session_epoch':'1','endpoint_id':2,'reconciliation':'PRIVATE_RESOLVED_PUBLIC_PENDING','publication_fence':{'fence_id':identity(105),'watermarks':[cut]}}
recovery_cut={'session_id':identity(104),'session_epoch':'1','applied_command_seq':'1','included_report_seq':'2','account_revision':'1'}
account={'format_version':1,'run_id':run,'account_id':identity(106),'account_scope':'FUTURES','config_hash':H,'cut':recovery_cut,'children':[{'state':child,'accepted_semantic_hash':H}],'executions':[{'execution_id':identity(107),'child_id':child['child_id'],'group_version':1}],'corrections':[],'balances':[{'currency':1,'amount':'1000000'}],'positions':[{'instrument':nes,'domain':'CONTRACT','steps':'2'}],'cumulative_fees':[money],'terminal_residuals':[],'history_complete':True,'missing_history_reason':'','accepted_child_capacity':'65536','economic_identity_capacity':'65536'}
market_snapshot={'format_version':1,'snapshot_id':identity(108),'run_id':run,'config_hash':H,'catalog_hash':hashlib.sha256((ROOT/'scenarios/foundations/catalog.json').read_bytes()).hexdigest(),'cut':cut,'definitions':[{'instrument':inst,'source_namespace':'LAB','capability_version':'1'}],'states':[status],'direct_depth':[delta],'implied_depth':[],'instrument_cuts':[{'instrument_id':es,'instrument_sequence':'1'}]}
request={'run_id':run,'client_instruction_id':'strategy-a-0007','mandate':'TARGET_EXPOSURE','direction':'BUY','target':{'exposure_basis':'LAB:SP500:NANO','quantity':'127'},'allowed_instruments':['LAB:ES:DEC26','LAB:MES:DEC26','LAB:NES:DEC26'],'schedule':{'algorithm':'TWAP','start_time':'0','end_time':'600000000000','calendar_id':'1','max_wave_progress':'27','clock_domain':'VIRTUAL_LOGICAL'},'limits':{'price_guards':{'LAB:ES:DEC26':'7001.00','LAB:MES:DEC26':'7001.00','LAB:NES:DEC26':'7001.00'},'max_fee_usd':'20.00','max_simulated_margin_usd':'20000.00','max_participation':'0.05','participation_basis':'LAB:SP500:NANO:VOLUME','max_terminal_residual':'0'},'completion_policy':'CANCEL_REMAINDER_AT_END'}
# Mirror the master's illustrative submission with existing LAB catalog names and
# the fixture run's logical clock, preserving the 127 target and 27 wave arithmetic.
examples=[{'schema':n,'value':v} for n,v in [('ParentRequest',request),('PhysicalObservation',observation),('CompleteMarketEvent',event),('MarketSnapshot',market_snapshot),('AccountRecovery',account),('ChildState',child)]]
for name,value in [('api-request.json',request),('market-event.json',event),('market-snapshot.json',market_snapshot),('account-recovery.json',account),('observation.json',observation)]:save(name,value)
coverage={'status':'COMPLETE','universe_hash':H,'scope':'fixture ES one-level','searched_levels':1,'composition_depth':0,'examined':'1','remaining':'0','truncation_reasons':[]}
parent={'instruction_id':identity(103),'run_id':run,'configuration_version':'1','parent_version':'1','basis_id':201,'core_sequence':'4','event_cursor':{'run_id':run,'run_epoch':'1','event_sequence':'2'},'lifecycle':'ACTIVE','condition':'READY','reason':'','since':stamp,'original_target':{'n':'127','d':'1'},'confirmed_progress':{'n':'2','d':'1'},'maximum_still_fillable':{'n':'0','d':'1'},'unspent_grants':{'n':'0','d':'1'},'remaining_target':{'n':'125','d':'1'},'lifetime_expenditure':money,'reconciliation':'PRIVATE_RESOLVED_PUBLIC_PENDING','grants':[],'deficits':[],'children':[child]}
ready={'live':True,'ready':False,'reasons':['CONTRACT_ONLY'],'core_sequence':'4'}
snapshot={'run_id':run,'core_sequence':'4','last_public_cursor':{'run_id':run,'run_epoch':'1','event_sequence':'2'},'cash_accounts':[{'account_scope':'FUTURES','balances':[{'currency':1,'amount':'1000000'}]},{'account_scope':'BROKER','balances':[{'currency':1,'amount':'1000000'}]}],'positions':[{'instrument':nes,'domain':'CONTRACT','steps':'2'}],'instructions':[parent],'unresolved_children':[],'readiness':ready}
public_event={'cursor':{'run_id':run,'run_epoch':'1','event_sequence':'3'},'core_sequence':'5','event':'instruction.changed','instruction_id':parent['instruction_id'],'projection':dict(parent,reason='qualifying price improvement',core_sequence='5',event_cursor={'run_id':run,'run_epoch':'1','event_sequence':'3'})}
api_examples={'normalization':{'request':request,'equivalent_request':copy.deepcopy(request),'if_match_a':'"'+H+'"','if_match_b':'"'+'34'*32+'"','retry_order':['lookup committed identity','return original outcome','only new key checks current ETag/state/risk']},'snapshot':snapshot,'later_events':[public_event],'expired_cursor':{'run_id':identity(89),'run_epoch':'1','event_sequence':'1'},'error':{'type':'https://atlasroute.invalid/problems/resnapshot','title':'Resnapshot required','status':410,'detail':'Cursor history is unavailable','instance':'/v1/events','code':'RESNAPSHOT_REQUIRED','run_id':run}}
api_examples['normalization']['equivalent_request']['target']['quantity']='127.000'
examples.extend({'schema':n,'value':v} for n,v in [('ParentProjection',parent),('SnapshotProjection',snapshot),('PublicEvent',public_event),('Problem',api_examples['error'])])
save('api-examples.json',api_examples)
# Source -> two views -> one plan -> sent and unsent children, with causal fan-in/out.
nodes=[]
for ordinal,stage in enumerate([5,7,10,26,31,41],1):
    nodes.append({'run_id':run,'host_id':host,'boot_id':boot,'producer_id':1,'owner_sequence':str(ordinal),'node_id':identity(200+ordinal),'trace_id':identity(200),'core_sequence':str(ordinal),'stage':stage,'stamp':dict(stamp,value_ns=str(ordinal*100)),'entities':[],'outcome':'UNSENT' if ordinal==6 else 'OK','reason':'RISK_REFUSED' if ordinal==6 else ''})
edges=[{'source':nodes[a-1]['node_id'],'destination':nodes[b-1]['node_id'],'kind':'CAUSES','quality':'EXACT','reason':''} for a,b in [(1,2),(1,3),(2,4),(3,4),(4,5),(4,6)]]
connection={'host_id':host,'boot_id':boot,'protocol':'TCP','source_endpoint':'127.0.0.1:10002','destination_endpoint':'127.0.0.1:20002','incarnation':'1'}
packets=[]
for n,length in [(1,60),(2,80),(3,60)]:
    packets.append({'capture_id':identity(300),'interface':'fixture0','packet_ordinal':str(n),'object_id':'fixture-only.bin','record_offset':str((n-1)*128),'data_offset':str((n-1)*128+16),'captured_length':str(length),'original_length':str(length),'outer_protocol_offset':'0','inner_protocol_offset':'0','payload_offset':'20','flow_id':identity(301),'direction':'OUTBOUND','geneve_source':'','geneve_destination':'','geneve_options_hex':'','timestamp':stamp,'timestamp_method':'FIXTURE_LOGICAL'})
associations=[]
# Message 1 [0,80) spans packets 1/2; message 2 [80,100) coalesces in
# packet 2, and packet 3 retransmits the first 40 stream bytes.
for msg,mb,me,p,pb,pe,retrans in [(1,0,40,1,20,60,False),(1,40,80,2,20,60,False),(2,80,100,2,60,80,False),(1,0,40,3,20,60,True)]:
    associations.append({'message_id':identity(310+msg),'message_span':{'connection':connection,'direction':'OUTBOUND','begin':str(0 if msg==1 else 80),'end':str(80 if msg==1 else 100)},'message_begin':str(mb),'message_end':str(me),'capture_id':identity(300),'packet_ordinal':str(p),'packet_begin':str(pb),'packet_end':str(pe),'quality':'EXACT','provenance':'SYNTHETIC_FIXTURE','reason':'','retransmission':retrans,'overlap':False,'encrypted':False})
health={'run_id':run,'boot_id':boot,'producer_id':3,'health_sequence':'1','observed':stamp,'component':'collector','scope':'fixture-only','state':'DEGRADED','reason':'NO_CAPTURE_SERVICE','queue_high_water':'0','pool_high_water':'0','loss_count':'0','last_sealed_watermark':'0','spool_bytes':'0','upload_state':'IDLE','captured_length':None,'original_length':None,'capture_drops':None,'counter_unavailable_reason':'No live collector in contract-only fixture','clock_quality':'UNAVAILABLE'}
result={'run_id':run,'configuration_root':H,'lifecycle':'SEALED','qualification':'CORRECTNESS_ONLY','packet_completeness':'UNKNOWN','trace_completeness':'UNKNOWN','artifacts':[],'unresolved_children':[],'final_public_cuts':[cut],'quality_reasons':['FIXTURES_NOT_CAPTURED_TRAFFIC'],'success':True}
correlation={'group_id':identity(400),'private_ids':[identity(401)],'public_ids':[identity(402),identity(403)],'quality':'AMBIGUOUS','reason':'same price/time has multiple observable candidates','observable_fields':['instrument_id','price','time_window']}
obs={'scope':'CONTRACT_ONLY','nodes':nodes,'edges':edges,'packets':packets,'associations':associations,'correlations':[correlation],'health':[health],'measurements':[{'environment':'SYNTHETIC_MARKET','measurement_kind':'OBSERVED_CROSS_CLOCK','source':'MARKETLAB','timestamp_method':'UNAVAILABLE','quality':'UNAVAILABLE','reason':'actual CME MSGW-to-OME is not observable from this corpus','value_ns':None,'uncertainty_ns':None}],'result':result,'marketlab_stage_identity':{'g0':'100','g1':'120','o0':'150','o1':'180','rejected_ome':None},'rest':{'poll_start':stamp,'poll_end':dict(stamp,value_ns='200'),'source_as_of':None,'reason':'freshness only; source event unavailable'}}
# Synthetic packet storage makes every demonstrated data offset/range recoverable.
# These are fixture payload bytes, never a PCAP or a captured network measurement.
stream=bytes(range(100));packet_file=bytearray(384)
for number,payload in [(1,stream[:40]),(2,stream[40:100]),(3,stream[:40])]:
    start=(number-1)*128+16
    content=bytes(20)+payload
    packet_file[start:start+len(content)]=content
(OUT/'fixture-only.bin').write_bytes(packet_file)
save('observability.json',obs)
for n,values in [('TraceNode',nodes),('TraceEdge',edges),('PacketRef',packets),('ByteAssociation',associations),('Correlation',[correlation]),('Health',[health]),('RunResult',[result]),('Measurement',obs['measurements'])]:examples.extend({'schema':n,'value':v} for v in values)
save('schema-examples.json',examples)
clock_registry={'version':1,'run_id':run,'local_clocks':[],'source_clocks':[],'mappings':[]}
for h in configuration['hosts']:
    clock_registry['local_clocks'].append({'clock_id':1,'host_id':h['host'],'boot_id':h['boot'],'initial_epoch':h['clock'],'domain':'VIRTUAL_LOGICAL','unit':'ns','timescale':'RUN_LOGICAL_ZERO','leap_smear':'NONE','timestamp_method':'VIRTUAL_LOGICAL_STEP','purpose':h['role']+' local logical clock; excluded from observed timing distributions'})
market=next(h for h in configuration['hosts'] if h['role']=='MARKET')
clock_registry['source_clocks'].append({'source_clock_id':1,'source':'MARKETLAB','host_id':market['host'],'boot_id':market['boot'],'initial_epoch':market['clock'],'domain':'VIRTUAL_LOGICAL','channels':[c['id'] for c in configuration['channels']],'unit':'ns','timescale':'RUN_LOGICAL_ZERO','leap_smear':'NONE','timestamp_method':'VIRTUAL_LOGICAL_STEP','event_time_semantics':'LAB complete matching-event logical timestamp; not CME or observed socket time','observed_latency_eligible':False})
save('clock-registry.json',clock_registry)
examples.append({'schema':'ClockRegistry','value':clock_registry})
limits={'journal_fragments':1024,'journal_group_bytes':'33554432','market_descriptors':4096,'private_descriptors':4096,'api_ordinary_descriptors':1024,'safety_descriptors_per_lane':256,'job_descriptors':64,'result_descriptors':64,'trace_descriptors_per_producer':16384,'pool_bytes':'134217728','successor_packets':'256','successor_bytes':'1048576','definition_chunks':1024,'definition_bytes':'1048576','snapshot_chunks':1024,'snapshot_bytes':'33554432','execution_fragments':64,'execution_group_bytes':'1048576','accepted_child_capacity':'65536','economic_identity_capacity':'65536','collector_heartbeat_ns':'1000000000','collector_stale_ns':'3000000000','maximum_udp_bytes':1200,'admitted_recovery_bytes':'1048576','admitted_recovery_chunks':32}
save('limits.json',limits)
# Every external endpoint receives a concrete request/response schema example.
config=json.loads((OUT/'configuration-v1b.json').read_bytes())
admission={'bounds':config['bounds'],'transport':config['transport'],'operational_limits':limits,'limiting_values':[{'name':'wave_atoms','value':'256','unit':'nominal progress atoms'}],'ordinary_idempotency_capacity':98976,'safety_idempotency_capacity':1024}
accepted={'command_id':identity(501),'run_id':run,'instruction_id':parent['instruction_id'],'configuration_version':'1','state':'ACTIVE','event_cursor':snapshot['last_public_cursor'],'core_sequence':'4','status_uri':'/v1/instructions/'+parent['instruction_id'],'limits':admission}
endpoint_examples={'ParentRequest':request,'ParentAmendment':{'target_quantity':'130'},'DefinitionRequest':{'run_id':run,'client_definition_id':'recognized-option-pair','product_group':'ENERGY','shape':'OPTION_CALENDAR','legs':[{'instrument_id':'LAB:CL_OPTION:0','side':'BUY','ratio':'1'},{'instrument_id':'LAB:CL_OPTION:4','side':'SELL','ratio':'1'}]},'RFQRequest':{'run_id':run,'client_request_id':'rfq-1'},'ControlRequest':{'run_id':run,'client_request_id':'cancel-1'},'Accepted':accepted,'ConfigurationProjection':{'instruction_id':parent['instruction_id'],'configuration_version':'1','etag':'"'+hashlib.sha256(compact({'instruction_id':parent['instruction_id'],'configuration_version':'1','specification':request})).hexdigest()+'"','specification':request},'ParentProjection':parent,'OrdersPage':{'run_id':run,'core_sequence':'4','orders':[child],'next_cursor':None},'Ready':ready,'RunProjection':{'run_id':run,'run_epoch':'1','clock_mode':'VIRTUAL','catalog_hash':market_snapshot['catalog_hash'],'profile_hash':hashlib.sha256((ROOT/'scenarios/foundations/profiles.json').read_bytes()).hexdigest(),'environment':'SYNTHETIC_MARKET','readiness':ready,'limits':admission},'Instruments':{'run_id':run,'catalog_epoch':'1','instruments':[{'definition':inst,'market_state':status,'packet_format':'LAB_EXTENSION','native_support':'DECLARED'}]},'SnapshotProjection':snapshot,'PublicEvent':public_event,'Problem':api_examples['error']}
for name,value in endpoint_examples.items():
    if not any(e['schema']==name for e in examples):examples.append({'schema':name,'value':value})
command={'command_id':identity(550),'run_id':run,'config_hash':H,'producer_id':1,'boot_id':boot,'owner_sequence':'1','payload_version':1,'causal_refs':[],'mutation':{'authenticated_client_id':identity(551),'scope':'trade','run_epoch':'1','operation_resource':'POST /v1/instructions','idempotency_key':'fixture-key','client_request_id':'fixture-request','normalized_digest':H},'operation':'SubmitParent','body':request}
# Independently construct the same resolved semantic body as the API projection.
from decimal import Decimal
normalized_request=copy.deepcopy(request)
# The explicit small fixture has no nested decimal arrays; normalize leaf values.
for field in ('quantity',):normalized_request['target'][field]=format(Decimal(normalized_request['target'][field]).normalize(),'f')
normalized_request['target']['exposure_basis']='201'
normalized_request['allowed_instruments']=sorted(by_alias[name]['id'] for name in request['allowed_instruments'])
normalized_request['limits']['price_guards']={by_alias[name]['id']:format(Decimal(price).normalize(),'f') for name,price in request['limits']['price_guards'].items()}
for name,amount in list(normalized_request['limits'].items()):
    if name.startswith('max_'):normalized_request['limits'][name]=format(Decimal(amount).normalize(),'f')
normalized_request['limits']['max_cash_usd']='1000000'
normalized_request['limits']['max_gross_usd']='1000000'
normalized_request['schedule']['deadline']=normalized_request['schedule']['end_time']
normalized_request['schedule']['missing_forecast_policy']='PAUSE'
command['mutation']['normalized_digest']=hashlib.sha256(compact({'client_id':identity(551),'run_epoch':'1','operation_resource':'POST /v1/instructions','body':normalized_request,'headers':{}})).hexdigest()
# Core owns mapped clock stamps and typed native units; it never re-parses an
# archived HTTP UTC schedule under a newer wall-clock mapping during replay.
logical_clock=lambda ns:dict(stamp,value_ns=ns)
progress=lambda amount:{'amount':{'n':amount,'d':'1'},'basis_id':201}
core_spec={'run_id':run,'client_id':identity(551),'client_instruction_id':request['client_instruction_id'],'mandate':'TARGET_EXPOSURE','direction':'BUY','exposure_basis_id':201,'target':progress('127'),'allowed_instrument_ids':normalized_request['allowed_instruments'],'schedule':{'algorithm':'TWAP','calendar_id':1,'start':logical_clock('0'),'end':logical_clock('600000000000'),'deadline':logical_clock('600000000000'),'maximum_wave':progress('27'),'missing_forecast_policy':'PAUSE'},'limits':{'price_guards':[{'instrument_id':by_alias[name]['id'],'coefficient':str(int(Decimal(price)*(10**by_alias[name]['pricing']['scale'])))} for name,price in request['limits']['price_guards'].items()],'participation_basis_id':201,'participation_cap':{'n':'1','d':'20'},'residual_tolerance':progress('0'),'lifetime_fees':{'currency':1,'amount':'20'},'cash':{'currency':1,'amount':'1000000'},'margin':{'currency':1,'amount':'20000'},'gross':{'currency':1,'amount':'1000000'}},'completion_policy':'CANCEL_REMAINDER_AT_END'}
command['body']=core_spec
examples.append({'schema':'NormalizedParentSpec','value':core_spec})
report={'run_id':run,'report_id':identity(552),'original_report_sequence':'1','child':child}
examples.extend([{'schema':'CoreCommand','value':command},{'schema':'ExecutionReport','value':report}])
save('core-command.json',command)
save('execution-report.json',report)
save('api-endpoint-examples.json',endpoint_examples)
save('schema-examples.json',examples)
api=json.loads((ROOT/'contracts/openapi.json').read_bytes())
for path,methods in api['paths'].items():
    for method,operation in methods.items():
        if 'requestBody' in operation:
            content=operation['requestBody']['content']['application/json'];name=content['schema']['$ref'].rsplit('/',1)[1];content['example']=endpoint_examples[name]
        for response in operation['responses'].values():
            if 'content' in response:
                for mime,content in response['content'].items():
                    if mime=='application/json':
                        name=content['schema']['$ref'].rsplit('/',1)[1]
                        if name in endpoint_examples:content['example']=endpoint_examples[name]
                    elif mime=='text/event-stream':content['example']='id: '+run+':1:3\nevent: instruction.changed\ndata: '+compact(public_event).decode()+'\n\n'
(ROOT/'contracts/openapi.json').write_text(json.dumps(api,indent=2)+'\n')


native={'manifest_version':1,'format':'DOCUMENTED_SUBSET','capability':'DECLARED','enabled_trading_channels':[],'source_url':'https://www.cmegroup.com/ftp/SBEFix/Production/Templates/templates_FixBinary.xml','retrieval_status':'NOT_ACQUIRED','required_semantics':['DEFINITIONS_LISTED_LEGS','EXPLICIT_MBP','IMPLIED_MBP','TRADES','SECURITY_STATE','SNAPSHOT_RECOVERY_CUTS'],'unsupported_template_policy':'INVALIDATE_KNOWN_SCOPE_ELSE_CHANNEL','harmless_skip_templates':[],'layouts':[]}
save('native-layout.json',native)
# Copy every pinned 1A artifact verbatim. The original folder remains untouched.
(OUT/'foundation').mkdir(exist_ok=True)
for file in (ROOT/'scenarios/foundations').iterdir():
    if file.is_file():shutil.copyfile(file,OUT/'foundation'/file.name)
for src,name in [('contracts/shared-v1.schema.json','shared-v1.schema.json'),('protocol/lab-v1.json','lab-v1.json'),('contracts/openapi.json','openapi.json'),('contracts/domain-v1.json','domain-v1.json'),('contracts/analytics-v1.json','analytics-v1.json'),('contracts/operational-enums-v1.json','operational-enums-v1.json'),('contracts/ownership-v1.json','ownership-v1.json'),('contracts/api-behavior-v1.json','api-behavior-v1.json')]:shutil.copyfile(ROOT/src,OUT/name)

# Full run metadata binds the same native/wire artifacts, but its DECLARED runtime
# capabilities must still refuse trading readiness after all structural checks.
run_manifest=copy.deepcopy(configuration)
run_manifest['kind']='RUN_MANIFEST'
run_manifest['artifacts']=[]
for artifact in json.loads((OUT/'foundation/bundle.json').read_bytes())['artifacts']:
    if artifact['role']=='CONFIGURATION':continue
    run_manifest['artifacts'].append(dict(artifact,path='foundation/'+artifact['path']))
for role,path in [('LAB_SCHEMA','lab-v1.json'),('NATIVE_LAYOUT','native-layout.json')]:
    data=(OUT/path).read_bytes();run_manifest['artifacts'].append({'role':role,'path':path,'length':str(len(data)),'sha256':hashlib.sha256(data).hexdigest()})
save('run-manifest.json',run_manifest)


def seal():
    """Bind all released operational artifacts plus the nested foundation descriptor."""
    roles={'CLOCK_REGISTRY':'clock-registry.json','BYTE_FIXTURE':'fixture-only.bin','CORE_COMMAND':'core-command.json','EXECUTION_REPORT':'execution-report.json','RUN_MANIFEST_PROBE':'run-manifest.json','API_BEHAVIOR':'api-behavior-v1.json','OPERATIONAL_ENUMS':'operational-enums-v1.json','OWNERSHIP':'ownership-v1.json','ENDPOINT_EXAMPLES':'api-endpoint-examples.json','CONFIGURATION':'configuration-v1b.json','FOUNDATION_BUNDLE':'foundation/bundle.json','SHARED_SCHEMA':'shared-v1.schema.json','LAB_SCHEMA':'lab-v1.json','NATIVE_LAYOUT':'native-layout.json','OPENAPI':'openapi.json','DOMAIN_REGISTRY':'domain-v1.json','ANALYTICS_SCHEMA':'analytics-v1.json','API_EXAMPLES':'api-examples.json','OBSERVABILITY_FIXTURES':'observability.json','GOLDEN_VECTORS':'golden-vectors.json','LIMITS':'limits.json','SCHEMA_EXAMPLES':'schema-examples.json','API_REQUEST':'api-request.json','MARKET_EVENT':'market-event.json','MARKET_SNAPSHOT':'market-snapshot.json','ACCOUNT_RECOVERY':'account-recovery.json','OBSERVATION':'observation.json'}
    if not (OUT/'golden-vectors.json').exists():return
    artifacts=[]
    for role,path in roles.items():
        data=(OUT/path).read_bytes();artifacts.append({'role':role,'path':path,'length':str(len(data)),'sha256':hashlib.sha256(data).hexdigest()})
    index=[{k:a[k] for k in ('path','length','sha256')} for a in sorted(artifacts,key=lambda a:a['path'].encode())]
    save('bundle.json',{'schema_version':'atlas-contracts/1.0.0','kind':'SHARED_CONTRACT_BUNDLE','scope':'CONTRACT_ONLY','foundation_path':'foundation/bundle.json','foundation_root':json.loads((OUT/'foundation/bundle.json').read_bytes())['root'],'artifacts':artifacts,'root':hashlib.sha256(compact(index)).hexdigest(),'limits':limits})


if __name__=='__main__':seal()
