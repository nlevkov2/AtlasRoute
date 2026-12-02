#!/usr/bin/env python3
"""Build dependency-complete JSON/OpenAPI and analytics contracts from explicit fields.

Foundation definitions are imported byte-semantically without editing the 1A schema.
Every object is closed; decimal/counter strings preserve financial precision. JSON
Schemas define representations; the C++/Python semantic validators check relations.
"""
import copy
import json
from pathlib import Path
ROOT=Path(__file__).resolve().parents[2]
D=copy.deepcopy(json.loads((ROOT/'contracts/schemas/foundations.schema.json').read_text())['$defs'])


def ref(name):
    """Reference a definition within the dependency-complete schema document."""
    return {'$ref':'#/$defs/'+name}


def obj(fields,optional=()):
    """Close material objects and require every field unless explicitly optional."""
    return {'type':'object','properties':fields,'required':[n for n in fields if n not in optional],'additionalProperties':False}


def arr(item,maximum,minimum=0):
    """Bind every repeating group to a declared resource envelope."""
    return {'type':'array','items':item,'minItems':minimum,'maxItems':maximum}


def enum(*names):
    """Freeze a closed textual domain; numeric wire codes live in lab-v1.json."""
    return {'enum':list(names)}


def text(maximum=256,minimum=0):
    """Bound UTF-8 text at schema level; codecs additionally enforce byte lengths."""
    return {'type':'string','minLength':minimum,'maxLength':maximum}


ID=ref('id'); HASH=ref('hash'); U=ref('u64'); I=ref('i64'); RAT=ref('rational'); BOOL={'type':'boolean'}
# Discover the foundation rational definition's actual name rather than redefining units.
if 'rational' not in D:
    RAT=ref('rat')
DEC={'type':'string','pattern':r'^-?(0|[1-9][0-9]*)(\.[0-9]{1,12})?$','maxLength':34}
D['Decimal']=DEC
D['Counter']=U
def native_quantity_pattern(positive=False):
    """Describe exactly 0..INT64_MAX native steps without floating-point conversion."""
    maximum=str(2**63-1)
    alternatives=[] if positive else ['0']
    alternatives.append('[1-9][0-9]{0,17}')
    for index,digit in enumerate(maximum):
        lower=1 if index==0 else 0
        upper=int(digit)-1
        if upper>=lower:
            prefix=maximum[:index]
            choice=str(lower) if lower==upper else '['+str(lower)+'-'+str(upper)+']'
            alternatives.append(prefix+choice+'[0-9]{'+str(len(maximum)-index-1)+'}')
    alternatives.append(maximum)
    return '^('+'|'.join(alternatives)+')$'
D['NativeQuantity']={'allOf':[ref('i64'),{'type':'string','pattern':native_quantity_pattern()}]}
D['PositiveNativeQuantity']={'allOf':[ref('i64'),{'type':'string','pattern':native_quantity_pattern(True)}]}
NQ=ref('NativeQuantity');PQ=ref('PositiveNativeQuantity')
D['PositiveCounter']={'type':'string','pattern':'^[1-9][0-9]{0,19}$','maxLength':20}
P=ref('PositiveCounter')
D['ChannelCut']=obj({'channel_id':{'type':'integer','minimum':1,'maximum':4294967295},'channel_epoch':P,'packet_sequence':P,'message_ordinal':{'type':'integer','minimum':0,'maximum':4294967295},'event_ordinal':P})
D['Fence']=obj({'fence_id':ID,'watermarks':arr(ref('ChannelCut'),128,1)})
D['ClockStamp']=obj({'host_id':ID,'boot_id':ID,'clock_id':{'type':'integer','minimum':1,'maximum':4294967295},'clock_epoch':P,'domain':enum('LOCAL_MONOTONIC','UTC_REALTIME','EXCHANGE_REPORTED','VIRTUAL_LOGICAL'),'value_ns':I,'mapping_id':ID},('mapping_id',))
D['ClockMapping']=obj({'mapping_id':ID,'monotonic':ref('ClockStamp'),'realtime':ref('ClockStamp'),'valid_from':I,'valid_until':I,'timescale':text(64,1),'leap_smear':text(64,1),'offset_error_ns':U,'drift_error_ns':U,'version':P})
D['LocalClockDescription']=obj({'clock_id':{'type':'integer','minimum':1},'host_id':ID,'boot_id':ID,'initial_epoch':P,'domain':enum('LOCAL_MONOTONIC','UTC_REALTIME','EXCHANGE_REPORTED','VIRTUAL_LOGICAL'),'unit':{'const':'ns'},'timescale':text(64,1),'leap_smear':text(64,1),'timestamp_method':text(64,1),'purpose':text(256,1)})
D['SourceClockDescription']=obj({'source_clock_id':{'type':'integer','minimum':1},'source':enum('ENGINE','MARKETLAB','COLLECTOR','PROVIDER'),'host_id':ID,'boot_id':ID,'unknown_host_reason':text(256,1),'initial_epoch':P,'domain':enum('LOCAL_MONOTONIC','UTC_REALTIME','EXCHANGE_REPORTED','VIRTUAL_LOGICAL'),'channels':arr({'type':'integer','minimum':1},128),'unit':{'const':'ns'},'timescale':text(64,1),'leap_smear':text(64,1),'timestamp_method':text(64,1),'event_time_semantics':text(256,1),'observed_latency_eligible':BOOL},('host_id','boot_id','unknown_host_reason'))
D['SourceClockDescription']['allOf']=[{'oneOf':[{'required':['host_id','boot_id'],'properties':{'unknown_host_reason':False}},{'required':['unknown_host_reason'],'properties':{'host_id':False,'boot_id':False}}]},{'if':{'properties':{'domain':{'const':'VIRTUAL_LOGICAL'}}},'then':{'properties':{'observed_latency_eligible':{'const':False}}}}]
D['ClockRegistry']=obj({'version':{'const':1},'run_id':ID,'local_clocks':arr(ref('LocalClockDescription'),128,1),'source_clocks':arr(ref('SourceClockDescription'),128),'mappings':arr(ref('ClockMapping'),1024)})
D['Measurement']=obj({'environment':enum('SYNTHETIC_MARKET','HISTORICAL_OBSERVATION','REPLAY_DRIVEN_SIMULATION'),'measurement_kind':enum('OBSERVED_LOCAL','OBSERVED_CROSS_CLOCK','EXCHANGE_REPORTED','INFERRED','VIRTUAL_SIMULATED'),'source':enum('ENGINE','MARKETLAB','COLLECTOR','PROVIDER'),'timestamp_method':text(64,1),'quality':text(64,1),'reason':text(256),'value_ns':{'oneOf':[I,{'type':'null'}]},'uncertainty_ns':{'oneOf':[U,{'type':'null'}]},'requested_hold_ns':U,'intended_release':ref('ClockStamp'),'actual_release':ref('ClockStamp'),'scheduler_overshoot_ns':I},('requested_hold_ns','intended_release','actual_release','scheduler_overshoot_ns'))
D['CausalRef']=obj({'node_id':ID,'role':text(64,1)})
D['EntityRef']=obj({'kind':enum('EVENT','VIEW','COMMAND','PARENT','CHILD','GRANT','JOB','RESERVATION','EXECUTION','PACKET','SPAN'),'run_id':ID,'id':ID})
D['Coverage']=obj({'status':enum('COMPLETE','PARTIAL','UNAVAILABLE'),'universe_hash':HASH,'scope':text(256,1),'searched_levels':{'type':'integer','minimum':0,'maximum':10},'composition_depth':{'type':'integer','minimum':0,'maximum':2},'examined':U,'remaining':U,'truncation_reasons':arr(text(128,1),32)})
D['MessageKey']=obj({'run_id':ID,'channel_id':{'type':'integer','minimum':1},'channel_epoch':P,'packet_sequence':P,'message_ordinal':{'type':'integer','minimum':0}})
D['InstrumentCut']=obj({'instrument_id':ID,'instrument_sequence':P})
D['BookDelta']=obj({'instrument_id':ID,'definition_version':P,'instrument_sequence':P,'domain':enum('EXPLICIT','DISSEMINATED_IMPLIED'),'side':enum('BUY','SELL'),'action':enum('INSERT_RANK','CHANGE_RANK','DELETE_RANK','DELETE_FROM_RANK','CLEAR_SIDE','UPSERT_PRICE','DELETE_PRICE'),'rank':{'type':'integer','minimum':1,'maximum':10},'price':I,'quantity':NQ},('rank','price','quantity'))
# Freeze operation-specific optional fields instead of permitting guessed upserts.
D['BookDelta']['allOf']=[]
for action,needed in [('INSERT_RANK',{'rank','price','quantity'}),('CHANGE_RANK',{'rank','price','quantity'}),('DELETE_RANK',{'rank'}),('DELETE_FROM_RANK',{'rank'}),('CLEAR_SIDE',set()),('UPSERT_PRICE',{'price','quantity'}),('DELETE_PRICE',{'price'})]:
    D['BookDelta']['allOf'].append({'if':{'properties':{'action':{'const':action}}},'then':{'required':sorted(needed),'properties':{name:False for name in {'rank','price','quantity'}-needed}}})
D['Trade']=obj({'instrument_id':ID,'definition_version':P,'instrument_sequence':P,'trade_id':ID,'price':I,'quantity':PQ,'quantity_domain':enum('CONTRACT','SHARE_STEP','SPOT_BASE_STEP'),'event_time':ref('ClockStamp'),'event_time_semantics':text(128,1),'correction_ref':ID,'volume_role':enum('CANONICAL_NATIVE','LEG_REPRESENTATION','NON_BENCHMARK')},('trade_id','event_time','correction_ref'))
D['SecurityStatus']=obj({'instrument_id':ID,'product_group_id':{'type':'integer','minimum':1},'raw_state':text(64,1),'normalized_state':enum('UNKNOWN','CLOSED','PREOPEN','OPEN','HALTED','EXPIRED'),'order_permission':BOOL,'implication_permission':BOOL,'proxy_reference_valid':BOOL,'activation_state':enum('INACTIVE','WAITING','ACTIVE'),'capability_version':P},('instrument_id','product_group_id','activation_state'))
# The exact immutable InstrumentSpec JSON representation is imported from 1A.
instrument_name='instrument'
assert instrument_name in D
D['Definition']=obj({'instrument':ref(instrument_name),'source_namespace':enum('LAB','CME_IMPORTED','HISTORICAL_PROVIDER'),'capability_version':P})
D['EventEnd']=obj({'channel_epoch':P,'event_ordinal':P,'first':ref('MessageKey'),'last':ref('MessageKey'),'authoritative':{'const':True}})
D['UnknownMaterial']=obj({'schema_id':{'type':'integer','minimum':0},'template_id':{'type':'integer','minimum':0},'version':U,'known_scope':arr(ID,128),'invalidation_reason':text(256,1)})
D['MarketRecord']={'oneOf':[obj({'type':{'const':tag},'body':ref(name)}) for tag,name in [('DEFINITION','Definition'),('BOOK_DELTA','BookDelta'),('TRADE','Trade'),('SECURITY_STATUS','SecurityStatus'),('EVENT_END','EventEnd'),('UNKNOWN_MATERIAL','UnknownMaterial')]]}
D['CompleteMarketEvent']=obj({'run_id':ID,'config_hash':HASH,'config_epoch':P,'catalog_hash':HASH,'catalog_epoch':P,'channel_id':{'type':'integer','minimum':1},'channel_epoch':P,'event_ordinal':P,'first':ref('MessageKey'),'last':ref('MessageKey'),'instrument_cuts':arr(ref('InstrumentCut'),128),'ordered_records':arr(ref('MarketRecord'),16384,1),'observation_refs':arr(ID,16384,1),'causal_refs':arr(ref('CausalRef'),16384),'event_time':ref('ClockStamp'),'validity':enum('VALID','STALE','INVALID')},('event_time',))
D['BookView']=obj({'instrument_id':ID,'domain':enum('EXPLICIT','DISSEMINATED_IMPLIED','LOCAL_DERIVED'),'catalog_epoch':P,'lineage_epoch':P,'view_version':P,'complete_event_cut':ref('ChannelCut'),'known_depth':{'type':'integer','minimum':0,'maximum':10},'validity':enum('VALID','STALE','INVALID'),'coverage':ref('Coverage')})
D['ResourceKey']=obj({'instrument_id':ID,'known_source_domain':{'type':'integer','minimum':1},'side':enum('BUY','SELL'),'price':I,'lineage_epoch':P})
D['ResourceConsumption']=obj({'key':ref('ResourceKey'),'lots_per_bundle':PQ})
D['Candidate']=obj({'target_id':ID,'side':enum('BUY','SELL'),'theoretical_quote':RAT,'displayed_quote':I,'order_limit':I,'target_quantum':PQ,'maximum_bundles':NQ,'delivered_exposure':arr(obj({'basis_id':{'type':'integer','minimum':1},'amount':RAT}),32),'progress':RAT,'fee_policy_id':{'type':'integer','minimum':1},'friction_policy':text(128,1),'predicted_friction':ref('money'),'consumption':arr(ref('ResourceConsumption'),64),'source_views':arr(ref('BookView'),64,1),'recipe_id':{'type':'integer','minimum':1},'recipe_version':P,'policy_version':P,'composition_depth':{'type':'integer','minimum':0,'maximum':2},'conflict_component_id':ID,'evidence_refs':arr({'type':'integer','minimum':1},128),'opportunity_kind':enum('DIRECT','DISSEMINATED_IMPLIED','LOCAL_DERIVED'),'actionability':enum('NATIVE_VERIFIED','LAB_NATIVE','ANALYTICAL_ONLY'),'opaque_origins':BOOL,'coverage':ref('Coverage')},('recipe_id','recipe_version'))
D['Candidate']['allOf']=[{'if':{'required':['recipe_id']},'then':{'required':['recipe_version']}},{'if':{'required':['recipe_version']},'then':{'required':['recipe_id']}},{'if':{'properties':{'opportunity_kind':{'const':'LOCAL_DERIVED'}}},'then':{'required':['recipe_id','recipe_version']}}]
D['PhysicalObservation']=obj({'observation_id':ID,'run_id':ID,'host_id':ID,'boot_id':ID,'adapter':text(64,1),'channel_id':{'type':'integer','minimum':1},'path':enum('A','B','WS','REST','HISTORICAL'),'receive_ordinal':P,'first_byte':ref('ClockStamp'),'final_byte':ref('ClockStamp'),'raw_span_id':ID,'kernel_stamp':ref('ClockStamp'),'decode_outcome':text(64,1)},('kernel_stamp',))
D['MarketSnapshot']=obj({'format_version':{'const':1},'snapshot_id':ID,'run_id':ID,'config_hash':HASH,'catalog_hash':HASH,'cut':ref('ChannelCut'),'definitions':arr(ref('Definition'),128,1),'states':arr(ref('SecurityStatus'),128,1),'direct_depth':arr(ref('BookDelta'),2560),'implied_depth':arr(ref('BookDelta'),2560),'instrument_cuts':arr(ref('InstrumentCut'),128,1)})
D['RecoveryCut']=obj({'session_id':ID,'session_epoch':P,'applied_command_seq':U,'included_report_seq':U,'account_revision':P})
D['ChildState']=obj({'child_id':ID,'parent_id':ID,'instrument_id':ID,'quantity_domain':enum('CONTRACT','SHARE_STEP','SPOT_BASE_STEP'),'original_quantity':PQ,'filled_quantity':NQ,'leaves_quantity':NQ,'maximum_still_fillable':NQ,'lifecycle':enum('AUTHORIZED','QUEUED','SUBMITTED','WORKING','TERMINAL'),'terminal_reason':text(128,1),'cancellation':enum('NONE','REQUESTED','PENDING','CONFIRMED','REJECTED'),'execution_certainty':enum('NOT_SENT','KNOWN','UNKNOWN'),'pending_request_ids':arr(ID,32),'cumulative_fee':ref('money'),'session_id':ID,'session_epoch':P,'endpoint_id':{'type':'integer','minimum':1,'maximum':5},'reconciliation':enum('OPEN','PRIVATE_RESOLVED_PUBLIC_PENDING','RECONCILED','BLOCKED'),'publication_fence':ref('Fence')},('terminal_reason','publication_fence'))
D['AccountRecovery']=obj({'format_version':{'const':1},'run_id':ID,'account_id':ID,'account_scope':enum('FUTURES','BROKER'),'config_hash':HASH,'cut':ref('RecoveryCut'),'children':arr(obj({'state':ref('ChildState'),'accepted_semantic_hash':HASH}),65536),'executions':arr(obj({'execution_id':ID,'child_id':ID,'group_version':{'type':'integer','minimum':1}}),65536),'corrections':arr(obj({'correction_id':ID,'prior_execution_id':ID,'prior_group_version':{'type':'integer','minimum':1},'replacement_execution_id':ID},('replacement_execution_id',)),65536),'balances':arr(ref('money'),8,1),'positions':arr(ref('position'),128),'cumulative_fees':arr(ref('money'),8),'terminal_residuals':arr(obj({'parent_id':ID,'residual':RAT}),65536),'history_complete':BOOL,'missing_history_reason':text(256),'accepted_child_capacity':P,'economic_identity_capacity':P})
# External API uses public catalog names, resolved before constructing wire messages.
D['PublicName']=text(128,1)
D['Schedule']=obj({'algorithm':enum('IMMEDIATE','TWAP','STATIC_VWAP','ADAPTIVE_VWAP'),'start_time':text(64,1),'end_time':text(64,1),'calendar_id':ref('PublicName'),'max_wave_progress':ref('Decimal'),'clock_domain':enum('UTC_REALTIME','VIRTUAL_LOGICAL'),'deadline':text(64,1),'benchmark_id':ref('PublicName'),'volume_profile_id':ref('PublicName'),'missing_forecast_policy':enum('PAUSE','TWAP_FALLBACK')},('clock_domain','deadline','benchmark_id','volume_profile_id','missing_forecast_policy'))
D['Limits']=obj({'price_guards':{'type':'object','minProperties':1,'maxProperties':128,'additionalProperties':DEC},'max_fee_usd':DEC,'max_simulated_margin_usd':DEC,'max_participation':DEC,'participation_basis':ref('PublicName'),'max_terminal_residual':DEC,'max_cash_usd':DEC,'max_gross_usd':DEC},('max_cash_usd','max_gross_usd'))
D['ParentRequest']=obj({'run_id':ID,'client_instruction_id':ref('PublicName'),'mandate':enum('CLOSE_INSTRUMENT','TARGET_EXPOSURE','EXECUTE_LISTED_STRATEGY'),'direction':enum('BUY','SELL'),'target':obj({'instrument_id':ref('PublicName'),'exposure_basis':ref('PublicName'),'quantity':DEC},('instrument_id','exposure_basis')),'allowed_instruments':arr(ref('PublicName'),128,1),'substitution_profile':ref('PublicName'),'schedule':ref('Schedule'),'limits':ref('Limits'),'completion_policy':enum('CANCEL_REMAINDER_AT_END','FAIL_WITH_RESIDUAL')},('substitution_profile',))
D['ParentAmendment']=obj({'target_quantity':DEC,'allowed_instruments':arr(ref('PublicName'),128,1),'schedule':ref('Schedule'),'limits':ref('Limits')},('target_quantity','allowed_instruments','schedule','limits'))
D['ParentAmendment']['minProperties']=1
D['DefinitionRequest']=obj({'run_id':ID,'client_definition_id':ref('PublicName'),'product_group':ref('PublicName'),'shape':enum('OPTION_CALENDAR','VERTICAL','DIAGONAL','STRADDLE','STRANGLE','DOUBLE','GUTS','RISK_REVERSAL','SA','GD'),'legs':arr(obj({'instrument_id':ref('PublicName'),'side':enum('BUY','SELL'),'ratio':PQ}),26,2)})
D['RFQRequest']=obj({'run_id':ID,'client_request_id':ref('PublicName')})
D['ControlRequest']=obj({'run_id':ID,'client_request_id':ref('PublicName')})
D['MutationIdentity']=obj({'authenticated_client_id':ID,'scope':enum('trade'),'run_epoch':P,'operation_resource':text(256,1),'idempotency_key':text(128,1),'client_request_id':text(128,1),'normalized_digest':HASH,'original_if_match':text(128,1)},('original_if_match',))
D['CoreCommand']=obj({'command_id':ID,'run_id':ID,'config_hash':HASH,'producer_id':{'type':'integer','minimum':1},'boot_id':ID,'owner_sequence':P,'payload_version':{'const':1},'causal_refs':arr(ref('CausalRef'),16384),'mutation':ref('MutationIdentity'),'operation':enum('SubmitParent','PauseParent','ResumeParent','CancelParent','AmendPausedParent','CreateDefinition','RequestRFQ','ReadProjection','ReadSnapshot'),'body':{'oneOf':[ref(n) for n in ['ParentRequest','ParentAmendment','DefinitionRequest','RFQRequest']]+[obj({})]}},('mutation',))
D['Cursor']=obj({'run_id':ID,'run_epoch':P,'event_sequence':U})
D['Grant']=obj({'grant_id':ID,'parent_id':ID,'parent_version':P,'config_version':P,'state':enum('AVAILABLE','IN_PLANNING','COMMITTED','RETURNED'),'amount':RAT,'consumed':RAT,'returned':RAT,'basis_id':{'type':'integer','minimum':1},'expiry':ref('ClockStamp')})
D['ParentProjection']=obj({'instruction_id':ID,'run_id':ID,'configuration_version':P,'parent_version':P,'basis_id':{'type':'integer','minimum':1},'core_sequence':P,'event_cursor':ref('Cursor'),'lifecycle':enum('ACTIVE','PAUSE_REQUESTED','PAUSED','CANCEL_REQUESTED','TERMINAL'),'condition':enum('READY','WAITING_FOR_DATA','WAITING_FOR_RECONCILIATION','BLOCKED_UNKNOWN_CHILD','BLOCKED_RISK','DEADLINE_REACHED'),'reason':text(256),'since':ref('ClockStamp'),'terminal_outcome':enum('FILLED','CANCELLED_WITH_RESIDUAL','FAILED_WITH_RESIDUAL'),'original_target':RAT,'confirmed_progress':RAT,'maximum_still_fillable':RAT,'unspent_grants':RAT,'remaining_target':RAT,'lifetime_expenditure':ref('money'),'reconciliation':enum('OPEN','PRIVATE_RESOLVED_PUBLIC_PENDING','RECONCILED','BLOCKED'),'grants':arr(ref('Grant'),64),'deficits':arr(obj({'row_id':text(128,1),'amount':RAT}),128),'children':arr(ref('ChildState'),256)},('terminal_outcome',))
D['AdmissionLimits']=obj({'bounds':ref('bounds'),'transport':ref('transport'),'operational_limits':ref('PoolLimits'),'limiting_values':arr(obj({'name':text(128,1),'value':DEC,'unit':text(64,1)}),128),'ordinary_idempotency_capacity':{'const':98976},'safety_idempotency_capacity':{'const':1024}})
D['Accepted']=obj({'command_id':ID,'run_id':ID,'instruction_id':ID,'definition_id':ID,'configuration_version':P,'state':text(64,1),'event_cursor':ref('Cursor'),'core_sequence':P,'status_uri':text(256,1),'limits':ref('AdmissionLimits')},('instruction_id','definition_id','configuration_version','limits'))
D['ConfigurationProjection']=obj({'instruction_id':ID,'configuration_version':P,'etag':text(128,1),'specification':ref('ParentRequest')})
D['OrdersPage']=obj({'run_id':ID,'core_sequence':P,'orders':arr(ref('ChildState'),256),'next_cursor':{'oneOf':[text(256,1),{'type':'null'}]}})
D['Ready']=obj({'live':BOOL,'ready':BOOL,'reasons':arr(text(256,1),128),'core_sequence':U})
D['RunProjection']=obj({'run_id':ID,'run_epoch':P,'clock_mode':enum('VIRTUAL','SOCKET_MONOTONIC'),'catalog_hash':HASH,'profile_hash':HASH,'environment':enum('SYNTHETIC_MARKET','HISTORICAL_OBSERVATION','REPLAY_DRIVEN_SIMULATION'),'readiness':ref('Ready'),'limits':ref('AdmissionLimits')})
D['InstrumentProjection']=obj({'definition':ref('instrument'),'market_state':ref('SecurityStatus'),'packet_format':enum('LAB_EXTENSION','DOCUMENTED_SUBSET'),'native_support':enum('DECLARED','IMPLEMENTED','TESTED')})
D['Instruments']=obj({'run_id':ID,'catalog_epoch':P,'instruments':arr(ref('InstrumentProjection'),128,1)})
D['CashAccountSnapshot']=obj({'account_scope':enum('FUTURES','BROKER'),'balances':arr(ref('money'),8,1)})
D['AccountRiskSnapshot']=obj({'native_account':ref('account'),'cash_accounts':arr(ref('CashAccountSnapshot'),2,2),'revision':P})
D['SnapshotProjection']=obj({'run_id':ID,'core_sequence':P,'last_public_cursor':ref('Cursor'),'cash_accounts':arr(ref('CashAccountSnapshot'),2,2),'positions':arr(ref('position'),128),'instructions':arr(ref('ParentProjection'),64),'unresolved_children':arr(ref('ChildState'),256),'readiness':ref('Ready')})
D['PublicEvent']=obj({'cursor':ref('Cursor'),'core_sequence':P,'event':enum('instruction.changed','order.changed','order.fill','order.correction','risk.changed','service.changed'),'instruction_id':ID,'child_id':ID,'execution_id':ID,'quantity':DEC,'price':DEC,'reason':text(256),'projection':{'oneOf':[ref('ParentProjection'),ref('ChildState'),ref('Ready')]}},('instruction_id','child_id','execution_id','quantity','price','reason','projection'))
D['Problem']=obj({'type':text(256,1),'title':text(128,1),'status':{'enum':[400,409,410,412,422,429,503]},'detail':text(1024),'instance':text(256,1),'code':text(128,1),'run_id':ID,'field':text(256),'retry_after_ms':U},('field','retry_after_ms'))
D['PostingLeg']=obj({'instrument_id':ID,'signed_position_steps':I,'quantity_domain':enum('CONTRACT','SHARE_STEP','SPOT_BASE_STEP'),'allocated_price':RAT,'allocation_policy_id':{'type':'integer','minimum':1},'posting_role':enum('POSITION','CURRENCY')})
D['EconomicGroup']=obj({'execution_id':ID,'child_id':ID,'group_version':{'type':'integer','minimum':1},'instrument_id':ID,'target_quantity':PQ,'target_price':RAT,'cumulative_target_quantity':PQ,'target_leaves':NQ,'posting_legs':arr(ref('PostingLeg'),128,1),'settlements':arr(obj({'currency_id':{'type':'integer','minimum':1},'exact':RAT,'rounded':ref('money'),'residual':RAT}),64),'cumulative_fees':arr(ref('money'),8),'publication_fence':ref('Fence'),'allocation_views':arr(obj({'group_ordinal':{'type':'integer','minimum':0},'instrument_id':ID,'signed_quantity':I,'price':RAT,'policy_id':{'type':'integer','minimum':1},'role':enum('SUMMARY','LEG','GROUP')}),128)},('publication_fence',))
D['ExecutionReport']=obj({'run_id':ID,'report_id':ID,'original_report_sequence':P,'economic_execution_id':ID,'child':ref('ChildState'),'economic_group':ref('EconomicGroup')},('economic_execution_id','economic_group'))
D['TraceNode']=obj({'run_id':ID,'host_id':ID,'boot_id':ID,'producer_id':{'type':'integer','minimum':1},'owner_sequence':P,'node_id':ID,'trace_id':ID,'core_sequence':P,'stage':{'type':'integer','minimum':1,'maximum':60},'stamp':ref('ClockStamp'),'entities':arr(ref('EntityRef'),128),'outcome':text(64,1),'reason':text(256),'cut':ref('ChannelCut'),'value':I},('core_sequence','cut','value'))
D['TraceEdge']=obj({'source':ID,'destination':ID,'kind':enum('CAUSES','USES_VIEW','AUTHORIZES','DELIVERS','POSTS','OBSERVES','CORRECTION','PUBLICATION'),'quality':enum('EXACT','AGGREGATED','INFERRED','AMBIGUOUS','UNMATCHED'),'reason':text(256)})
D['ConnectionKey']=obj({'host_id':ID,'boot_id':ID,'protocol':enum('TCP','UDP','TLS'),'source_endpoint':text(128,1),'destination_endpoint':text(128,1),'incarnation':P})
D['StreamSpan']=obj({'connection':ref('ConnectionKey'),'direction':enum('INBOUND','OUTBOUND'),'begin':U,'end':U})
D['PacketRef']=obj({'capture_id':ID,'interface':text(128,1),'packet_ordinal':P,'object_id':text(256,1),'record_offset':U,'data_offset':U,'captured_length':U,'original_length':U,'outer_protocol_offset':U,'inner_protocol_offset':U,'payload_offset':U,'flow_id':ID,'direction':enum('INBOUND','OUTBOUND'),'geneve_source':text(128),'geneve_destination':text(128),'geneve_options_hex':text(1024),'timestamp':ref('ClockStamp'),'timestamp_method':text(64,1)})
D['ByteAssociation']=obj({'message_id':ID,'message_span':ref('StreamSpan'),'message_begin':U,'message_end':U,'capture_id':ID,'packet_ordinal':P,'packet_begin':U,'packet_end':U,'quality':enum('EXACT','AGGREGATED','INFERRED','AMBIGUOUS','UNMATCHED'),'provenance':text(128,1),'reason':text(256),'retransmission':BOOL,'overlap':BOOL,'encrypted':BOOL})
D['Correlation']=obj({'group_id':ID,'private_ids':arr(ID,128),'public_ids':arr(ID,128),'quality':enum('EXACT','AGGREGATED','INFERRED','AMBIGUOUS','UNMATCHED'),'reason':text(256,1),'observable_fields':arr(text(64,1),32)})
D['Health']=obj({'run_id':ID,'boot_id':ID,'producer_id':{'type':'integer','minimum':1},'health_sequence':P,'observed':ref('ClockStamp'),'component':text(64,1),'scope':text(128,1),'state':enum('READY','DEGRADED','FAILED','STOPPING'),'reason':text(256),'queue_high_water':U,'pool_high_water':U,'loss_count':U,'last_sealed_watermark':U,'spool_bytes':U,'upload_state':enum('IDLE','PENDING','COMPLETE','FAILED'),'captured_length':{'oneOf':[U,{'type':'null'}]},'original_length':{'oneOf':[U,{'type':'null'}]},'capture_drops':{'oneOf':[U,{'type':'null'}]},'counter_unavailable_reason':text(256),'clock_quality':enum('EXACT_LOCAL','MAPPED','UNAVAILABLE','INVALID')})
D['ArchiveSegment']=obj({'role':text(64,1),'path':text(4096,1),'object_id':text(256,1),'sha256':HASH,'length':U,'first_watermark':U,'last_watermark':U,'sealed':BOOL,'uploaded':BOOL,'privacy':enum('PRIVATE','RESTRICTED_TRUTH'),'retention_days':{'type':'integer','minimum':1}})
D['RunResult']=obj({'run_id':ID,'configuration_root':HASH,'lifecycle':enum('CONFIGURED','SYNCHRONIZING','READY','RUNNING','STOPPING','DRAINING','SEALED','FAILED'),'qualification':enum('CAPTURED_QUALIFICATION','CORRECTNESS_ONLY','OVERHEAD_CONTROL'),'packet_completeness':enum('COMPLETE','INCOMPLETE','UNKNOWN'),'trace_completeness':enum('COMPLETE','INCOMPLETE','UNKNOWN'),'artifacts':arr(ref('ArchiveSegment'),4096),'unresolved_children':arr(ID,256),'final_public_cuts':arr(ref('ChannelCut'),128),'quality_reasons':arr(text(256,1),128),'success':BOOL})
D['NativeLayout']=obj({'manifest_version':{'const':1},'format':{'const':'DOCUMENTED_SUBSET'},'capability':{'const':'DECLARED'},'enabled_trading_channels':{'type':'array','maxItems':0},'source_url':text(2048,1),'retrieval_status':enum('NOT_ACQUIRED','ACQUIRED_UNAUDITED'),'source_sha256':HASH,'required_semantics':arr(enum('DEFINITIONS_LISTED_LEGS','EXPLICIT_MBP','IMPLIED_MBP','TRADES','SECURITY_STATE','SNAPSHOT_RECOVERY_CUTS'),6,6),'unsupported_template_policy':{'const':'INVALIDATE_KNOWN_SCOPE_ELSE_CHANNEL'},'harmless_skip_templates':arr({'type':'integer','minimum':0},1024),'layouts':arr(obj({'schema_id':{'type':'integer','minimum':0},'schema_version':{'type':'integer','minimum':0},'template_id':{'type':'integer','minimum':0},'block_length':{'type':'integer','minimum':0},'group_dimensions':arr(obj({'name':text(128,1),'count_width':{'enum':[1,2,4]},'block_length_width':{'enum':[1,2,4]}}),32),'fields':arr(obj({'name':text(128,1),'offset':{'type':'integer','minimum':0},'primitive':text(32,1),'null':text(64),'scale':{'type':'integer','minimum':-18,'maximum':18},'semantic':text(128,1)}),256),'packet_framing':text(2048,1),'message_framing':text(2048,1),'event_end_semantics':text(1024,1),'book_operation_mapping':arr(obj({'source_action':text(64,1),'normalized_action':D['BookDelta']['properties']['action'],'zero_quantity_permitted':BOOL}),16),'provenance_url':text(2048,1),'source_hash':HASH,'audited':{'const':False}}),128)},('source_sha256',))
D['NativeLayout']['properties']['required_semantics']['uniqueItems']=True
D['NativeLayout']['allOf']=[{'if':{'properties':{'retrieval_status':{'const':'ACQUIRED_UNAUDITED'}}},'then':{'required':['source_sha256']}}]
D['PoolLimits']=obj({'journal_fragments':{'const':1024},'journal_group_bytes':{'const':'33554432'},'market_descriptors':{'const':4096},'private_descriptors':{'const':4096},'api_ordinary_descriptors':{'const':1024},'safety_descriptors_per_lane':{'const':256},'job_descriptors':{'const':64},'result_descriptors':{'const':64},'trace_descriptors_per_producer':{'const':16384},'pool_bytes':P,'successor_packets':P,'successor_bytes':P,'definition_chunks':{'const':1024},'definition_bytes':{'const':'1048576'},'snapshot_chunks':{'const':1024},'snapshot_bytes':{'const':'33554432'},'execution_fragments':{'const':64},'execution_group_bytes':P,'accepted_child_capacity':P,'economic_identity_capacity':P,'collector_heartbeat_ns':{'const':'1000000000'},'collector_stale_ns':{'const':'3000000000'},'maximum_udp_bytes':{'type':'integer','minimum':1200,'maximum':65507},'admitted_recovery_bytes':P,'admitted_recovery_chunks':{'type':'integer','minimum':1,'maximum':1024}})
D['SharedArtifact']=obj({'role':text(64,1),'path':text(4096,1),'length':U,'sha256':HASH})
D['SharedBundle']=obj({'schema_version':{'const':'atlas-contracts/1.0.0'},'kind':{'const':'SHARED_CONTRACT_BUNDLE'},'scope':{'const':'CONTRACT_ONLY'},'foundation_path':text(256,1),'foundation_root':HASH,'artifacts':arr(ref('SharedArtifact'),32,8),'root':HASH,'limits':ref('PoolLimits')})
# Explicit remaining owned execution/planning/transport schema definitions.
D['WorkBudget']=obj({'nodes':U,'tuple_pops':U,'pushes':U,'bytes':U})
D['PoolHandle']=obj({'pool_id':{'type':'integer','minimum':1},'slot':{'type':'integer','minimum':0},'generation':P,'owner':P,'bytes':U})
D['DispatchToken']=obj({'run_id':ID,'boot_id':ID,'parent_version':P,'reservation_id':ID,'dispatch_fence_generation':P})
D['ResourceVersion']=obj({'key':ref('ResourceKey'),'view':ref('BookView'),'available_native_lots':NQ})
D['ScenarioRiskRow']=obj({'row_id':text(128,1),'scenario_id':text(128,1),'output_unit':text(64,1),'coefficients':arr(obj({'factor_id':{'type':'integer','minimum':1},'coefficient':RAT}),32,1),'current_value':RAT,'positive_limit':RAT,'negative_limit':RAT})
D['ProxyMode']=obj({'mode_id':{'type':'integer','minimum':1},'instrument_id':ID,'side':enum('BUY','SELL'),'limit_price':I,'depth_share_steps':NQ,'minimum_share_steps':NQ,'fee_policy_id':{'type':'integer','minimum':1},'substitution_profile':text(128,1),'source_view':ref('BookView')},('minimum_share_steps',))
D['ProxySelection']=obj({'mode_id':{'type':'integer','minimum':1},'share_steps':PQ})
D['PlanningJob']=obj({'job_id':ID,'state':enum('QUEUED','RUNNING','SUPERSEDED','COMPLETED'),'parent_id':ID,'parent_version':P,'run_id':ID,'config_hash':HASH,'grant':ref('Grant'),'catalog_epoch':P,'profile_versions':arr(obj({'profile_id':{'type':'integer','minimum':1},'version':P,'content_hash':HASH}),256),'actions':arr(ref('Candidate'),12),'proxy_modes':arr(ref('ProxyMode'),10),'resources':arr(ref('ResourceVersion'),768),'risk_rows':arr(ref('risk'),128),'scenario_risk_rows':arr(ref('ScenarioRiskRow'),128),'account_snapshot':ref('AccountRiskSnapshot'),'admission_reference_prices':arr(obj({'instrument_id':ID,'price':RAT,'allocation_policy_id':{'type':'integer','minimum':1}}),128),'now':ref('ClockStamp'),'deadline':ref('ClockStamp'),'budget':ref('WorkBudget'),'coverage':ref('Coverage'),'retry_cause':text(128,1),'dispatch_token':ref('DispatchToken'),'acknowledged_owner':P})
D['PlanningResult']=obj({'job_id':ID,'parent_id':ID,'parent_version':P,'grant_config_version':P,'config_hash':HASH,'selected':arr(obj({'action_ordinal':{'type':'integer','minimum':0,'maximum':11},'bundles':NQ}),12),'proxy_selection':ref('ProxySelection'),'incumbent_validated':BOOL,'predicted_progress':RAT,'predicted_friction':ref('money'),'constraint_summaries':arr(ref('risk'),128),'search_status':enum('OPTIMAL_IN_STATED_UNIVERSE','INFEASIBLE_IN_STATED_UNIVERSE','FEASIBLE_BUDGET_LIMIT','NO_FEASIBLE_FOUND_WITHIN_BUDGET','STALE_INPUT','INVALID_INPUT'),'work':ref('WorkBudget'),'remaining_search_work':U,'coverage':ref('Coverage'),'exhaustive':BOOL},('proxy_selection',))
D['SourceHold']=obj({'resource':ref('ResourceKey'),'native_quantity':NQ,'conflict_component_id':ID,'opaque_component':BOOL})
D['Reservation']=obj({'reservation_id':ID,'parent_id':ID,'wave_id':ID,'children':arr(ID,256),'source_holds':arr(ref('SourceHold'),768),'maximum_progress':RAT,'cash':ref('money'),'inventory':arr(ref('position'),128),'margin':ref('money'),'fees':ref('money'),'positive_risk_rows':arr(ref('ScenarioRiskRow'),128),'negative_risk_rows':arr(ref('ScenarioRiskRow'),128)})
D['SessionKey']=obj({'run_id':ID,'endpoint_id':{'type':'integer','minimum':1,'maximum':5},'segment_id':{'type':'integer','minimum':1,'maximum':5},'session_id':ID,'session_epoch':P})
D['SendAttempt']=obj({'attempt_id':ID,'child_id':ID,'session':ref('SessionKey'),'connection_incarnation':P,'intended_stream_begin':U,'intended_stream_end':U})
D['TransportOutcome']=obj({'attempt_id':ID,'kind':enum('REJECTED_BEFORE_SEND','ZERO_BYTES_SENT','PARTIAL_POSSIBLY_SENT','FRAME_SUBMITTED','TRANSPORT_FAILED_UNKNOWN'),'successful_range':obj({'begin':U,'end':U}),'byte_cursor':U,'reason':text(256)},('successful_range',))
D['FenceAck']=obj({'run_id':ID,'boot_id':ID,'generation':P,'last_started_frame':ID,'connections':arr(obj({'session':ref('SessionKey'),'incarnation':P,'byte_cursor':U}),5),'affected_attempt_ids':arr(ID,256)},('last_started_frame',))
D['Correction']=obj({'report_id':ID,'child_id':ID,'correction_id':ID,'prior_execution_id':ID,'prior_group_version':{'type':'integer','minimum':1},'replacement_execution_id':ID,'reason':text(256,1)},('replacement_execution_id',))
D['SnapshotRequest']=obj({'channel_id':{'type':'integer','minimum':1},'channel_epoch':P,'scope':arr(ID,128),'causal_after_cut':ref('ChannelCut')},('causal_after_cut',))
D['OwnedEnvelope']=obj({'run_id':ID,'config_epoch':P,'config_hash':HASH,'producer_id':{'type':'integer','minimum':1},'boot_id':ID,'owner_sequence':P,'command_id':ID,'payload_version':{'const':1},'causal_refs':arr(ref('CausalRef'),16384),'owned_payload':{'oneOf':[ref('CoreCommand'),ref('CompleteMarketEvent'),ref('PlanningJob'),ref('PlanningResult'),ref('ExecutionReport'),ref('PoolHandle')]}})
D['RestObservation']=obj({'poll_start':ref('ClockStamp'),'poll_end':ref('ClockStamp'),'source_as_of':{'oneOf':[ref('ClockStamp'),{'type':'null'}]},'source_cut':ref('ChannelCut'),'freshness_reason':text(256,1)},('source_cut',))
D['Readiness']=obj({'live':BOOL,'ready':BOOL,'definitions_ready':BOOL,'feeds_synchronized':BOOL,'simulator_ready':BOOL,'sessions_reconciled':BOOL,'capture_ready_probe':BOOL,'engine_trace_ready':BOOL,'market_trace_ready':BOOL,'qualification':enum('CAPTURED_QUALIFICATION','CORRECTNESS_ONLY','OVERHEAD_CONTROL'),'collector_last_local_receive':ref('ClockStamp'),'collector_stale_ns':P,'reasons':arr(text(256,1),128)},('collector_last_local_receive',))

D['ExactProgress']=obj({'amount':RAT,'basis_id':{'type':'integer','minimum':1}})
D['NormalizedSchedule']=obj({'algorithm':enum('IMMEDIATE','TWAP','STATIC_VWAP','ADAPTIVE_VWAP'),'calendar_id':{'type':'integer','minimum':1},'start':ref('ClockStamp'),'end':ref('ClockStamp'),'deadline':ref('ClockStamp'),'maximum_wave':ref('ExactProgress'),'benchmark_id':text(128,1),'volume_profile_id':text(128,1),'missing_forecast_policy':enum('PAUSE','TWAP_FALLBACK')},('benchmark_id','volume_profile_id'))
D['NormalizedParentLimits']=obj({'price_guards':arr(obj({'instrument_id':ID,'coefficient':I}),128,1),'participation_basis_id':{'type':'integer','minimum':1},'participation_cap':RAT,'residual_tolerance':ref('ExactProgress'),'lifetime_fees':ref('money'),'cash':ref('money'),'margin':ref('money'),'gross':ref('money')})
D['NormalizedParentSpec']=obj({'run_id':ID,'client_id':ID,'client_instruction_id':text(128,1),'mandate':enum('CLOSE_INSTRUMENT','TARGET_EXPOSURE','EXECUTE_LISTED_STRATEGY'),'direction':enum('BUY','SELL'),'instrument_id':ID,'exposure_basis_id':{'type':'integer','minimum':1},'target':ref('ExactProgress'),'allowed_instrument_ids':arr(ID,128,1),'substitution_profile':text(128,1),'schedule':ref('NormalizedSchedule'),'limits':ref('NormalizedParentLimits'),'completion_policy':enum('CANCEL_REMAINDER_AT_END','FAIL_WITH_RESIDUAL')},('instrument_id','substitution_profile'))
D['NormalizedDefinitionRequest']=obj({'client_definition_id':text(128,1),'group_id':{'type':'integer','minimum':1},'shape':enum('OPTION_CALENDAR','VERTICAL','DIAGONAL','STRADDLE','STRANGLE','DOUBLE','GUTS','RISK_REVERSAL','SA','GD'),'legs':arr(obj({'instrument_id':ID,'signed_contract_ratio':I}),26,2)})
D['NormalizedRFQRequest']=obj({'instrument_id':ID,'request_id':ID})
D['NormalizedParentAmendment']=obj({'target':ref('ExactProgress'),'allowed_instrument_ids':arr(ID,128,1),'schedule':ref('NormalizedSchedule'),'limits':ref('NormalizedParentLimits')},('target','allowed_instrument_ids','schedule','limits'))
D['NormalizedParentAmendment']['minProperties']=1

# Typed core command bodies are selected by operation rather than a permissive union.
core_fields=D['CoreCommand']['properties']
core_fields['resource_id']=ID
D['CoreCommand']={'oneOf':[]}
for operation,body_name in [('SubmitParent','NormalizedParentSpec'),('PauseParent',None),('ResumeParent',None),('CancelParent',None),('AmendPausedParent','NormalizedParentAmendment'),('CreateDefinition','NormalizedDefinitionRequest'),('RequestRFQ','NormalizedRFQRequest'),('ReadProjection',None),('ReadSnapshot',None)]:
    fields=copy.deepcopy(core_fields)
    if operation not in ('PauseParent','ResumeParent','CancelParent','AmendPausedParent','ReadProjection'):fields.pop('resource_id')
    fields['operation']={'const':operation};fields['body']=ref(body_name) if body_name else obj({})
    optional=('mutation',) if operation.startswith('Read') else ()
    D['CoreCommand']['oneOf'].append(obj(fields,optional))
# Bound small JSON integer references to the corresponding finite wire widths.
# Financial amounts and potentially large counters remain exact strings.
def integer_bounds(value,name=''):
    """Admit no unbounded JSON number where the public carrier is u16/u32."""
    if isinstance(value,dict):
        if value.get('type')=='integer' and 'maximum' not in value:value['maximum']=65535 if name=='group_ordinal' else 4294967295
        for key,child in value.items():
            if key=='properties':
                for field,rule in child.items():integer_bounds(rule,field)
            else:integer_bounds(child,name)
    elif isinstance(value,list):
        for child in value:integer_bounds(child,name)
for definition_name,definition in D.items():
    if definition_name[:1].isupper():integer_bounds(definition)

# The normative registry for every domain field, including imported Task 1A fields.
registry={'package':'atlas-contracts/1.0.0','definitions':{n:{'fields':{k:{'schema':v,'required':k in d.get('required',[]),'unit':'referenced exact unit; decimal strings never binary floating point'} for k,v in d.get('properties',{}).items()}} for n,d in D.items()},'stage_registry':'protocol/lab-v1.json#/enums/Stage','enum_rule':'Task 1B enums: 0 reserved, consecutive 1-based listed order; imported Task 1A enums retain explicit wire mappings'}
(ROOT/'contracts/domain-v1.json').write_text(json.dumps(registry,indent=2)+'\n')
S={'$schema':'https://json-schema.org/draft/2020-12/schema','$id':'https://atlasroute.invalid/contracts/shared-v1.schema.json','title':'AtlasRoute shared contracts v1','$defs':D,'$ref':'#/$defs/SharedBundle'}
schema_text=json.dumps(S,sort_keys=True,separators=(',',':'))+'\n'
(ROOT/'contracts/shared-v1.schema.json').write_text(schema_text)
# Embed the same trusted schema as data so pure offline consumers require no cwd.
(ROOT/'core/src/shared_schema.inc').write_text('// Generated dependency-complete trusted JSON schema; no runtime filesystem access.\nR"ATLAS_SCHEMA('+schema_text+')ATLAS_SCHEMA"\n')
for filename,name in [('account-recovery-v1','AccountRecovery'),('market-snapshot-v1','MarketSnapshot'),('native-layout-v1','NativeLayout'),('run-result-v1','RunResult'),('api-v1','ParentRequest'),('observability-v1','TraceNode')]:
    (ROOT/'contracts'/f'{filename}.schema.json').write_text(json.dumps({'$schema':S['$schema'],'$id':f'https://atlasroute.invalid/contracts/{filename}.schema.json','$ref':'shared-v1.schema.json#/$defs/'+name},indent=2)+'\n')
# Dataset columns explicitly declare logical types, nullability, units and join keys.
DATASETS={
'runs':('run_id',['run_id','configuration_root','environment','qualification','topology','model_parameters','workload_hash','sealed_manifest']),
'packets':('capture_id,packet_ordinal',['capture_id','packet_ordinal','object_id','record_offset','data_offset','captured_length','original_length','outer_protocol_offset','inner_protocol_offset','payload_offset','flow_id','direction','geneve_source','geneve_destination','geneve_options_hex','timestamp','timestamp_method','ab_path']),
'events':('run_id,node_id',['run_id','node_id','producer_id','owner_sequence','core_sequence','stage','stamp','entities','outcome','reason','cut','value']),
'links':('run_id,link_id',['run_id','link_id','source_id','destination_id','message_id','capture_id','packet_ordinal','message_begin','message_end','packet_begin','packet_end','quality','reason','retransmission','overlap','connection_incarnation','direction','observable_fields','correlation_group_id']),
'orders':('run_id,child_id,report_id',['run_id','parent_id','child_id','report_id','session_id','session_epoch','endpoint_id','send_attempt_id','stream_begin','stream_end','original_quantity','filled_quantity','maximum_still_fillable','cumulative_fees','postings','execution_certainty','cancellation','lifecycle']),
'health_clocks':('run_id,producer_id,health_sequence',['run_id','producer_id','health_sequence','capture_drops','queue_high_water','pool_high_water','spool_bytes','upload_state','clock_epoch','mapping_id','uncertainty_ns','packet_completeness','trace_completeness','counter_unavailable_reason'])}
analytics={}
for n,(pk,fields) in DATASETS.items():
    columns={}
    for f in fields:
        logical='UTF8';unit='named registry/text'
        if f.endswith('_id') or f in ('configuration_root','workload_hash'):logical='FIXED_BINARY_16' if not f.endswith('root') and not f.endswith('hash') else 'FIXED_BINARY_32';unit='canonical bytes'
        if any(s in f for s in ('ordinal','sequence','offset','length','quantity','water','bytes','drops','epoch','uncertainty','begin','end')):logical='UINT64_DECIMAL_STRING';unit='native steps' if 'quantity' in f else ('nanoseconds' if 'ns' in f else 'bytes' if any(s in f for s in ('offset','length','begin','end','bytes')) else 'named counter')
        if f in ('postings','cumulative_fees','entities','stamp','timestamp','cut','topology','model_parameters','sealed_manifest','observable_fields'):logical='TYPED_STRUCT_OR_LIST';unit='see shared-v1 schema definition'
        columns[f]={'logical_type':logical,'nullable':f not in pk.split(','),'unit':unit}
    # Identity domains are explicit: registry IDs and storage object names are not
    # opaque 128-bit IDs merely because their column names end in "_id".
    opaque_ids={'run_id','node_id','capture_id','flow_id','link_id','source_id','destination_id','message_id','parent_id','child_id','report_id','session_id','send_attempt_id','mapping_id','correlation_group_id'}
    for field,column in columns.items():
        if field.endswith('_id') and field not in opaque_ids:column.update(logical_type='UINT32' if field in {'producer_id','endpoint_id','channel_id','clock_id','currency_id'} else 'UTF8',unit='named registry ID' if field!='object_id' else 'archive object/path identity')
        if field=='stage':column.update(logical_type='UINT16_ENUM_CODE',unit='protocol/lab-v1.json#/enums/Stage')
        if field=='value':column.update(logical_type='INT64_DECIMAL_STRING',unit='dimensionless diagnostic integer')
        if field in ('retransmission','overlap'):column.update(logical_type='BOOLEAN',unit='0/1')
    if n=='events':
        columns['event_id']={'logical_type':'FIXED_BINARY_16','nullable':False,'unit':'journal record identity or fixture event identity'}
        pk='run_id,event_id'
    for field,logical,unit in [('record_id','FIXED_BINARY_16','ATJR record identity'),('record_owner_sequence','UINT64_DECIMAL_STRING','file owner sequence'),('record_type','UINT16_ENUM_CODE','LAB journal payload tag'),('file_producer_id','UINT32','producer registry'),('config_hash','FIXED_BINARY_32','SHA-256')]:columns[field]={'logical_type':logical,'nullable':True,'unit':unit}
    analytics[n]={'primary_key':pk.split(','),'columns':columns,'join_keys':[f for f in fields if f.endswith('_id') or f in ('packet_ordinal','session_epoch')],'schema':'shared-v1.schema.json'}
(ROOT/'contracts/analytics-v1.json').write_text(json.dumps({'version':1,'datasets':analytics,'financial_encoding':'integers/decimal strings and reduced rational structs only'},indent=2)+'\n')
# OpenAPI external references resolve against this directory; no HTTP listener implied.
PARAM={'Run':{'name':'run_id','in':'query','required':True,'schema':ID},'Id':{'name':'id','in':'path','required':True,'schema':ID},'Idempotency':{'name':'Idempotency-Key','in':'header','required':True,'schema':text(128,1)},'IfMatch':{'name':'If-Match','in':'header','required':True,'schema':{'type':'string','pattern':'^"[0-9a-f]{64}"$'}},'After':{'name':'after','in':'query','schema':text(256,1)},'LastEvent':{'name':'Last-Event-ID','in':'header','schema':text(256,1)},'Limit':{'name':'limit','in':'query','schema':{'type':'integer','minimum':1,'maximum':256,'default':64}}}


def api_ref(name):
    """Use reusable OpenAPI component schemas with resolvable external definitions."""
    return {'$ref':'#/components/schemas/'+name}


def response(name,description='Coherent committed projection'):
    """Describe the JSON representation of a successful or problem response."""
    return {'description':description,'content':{'application/json':{'schema':api_ref(name)}}}


O={'openapi':'3.1.1','info':{'title':'AtlasRoute LAB Trading API','version':'1.0.0','description':'Contract only. Mutations are applied by the core. Bearer tokens never enter core/archive envelopes.'},'servers':[{'url':'http://127.0.0.1:14002','description':'Loopback through authenticated tunnel; private listeners require TLS/firewall configuration.'}],'security':[{'bearer':[]}],'paths':{},'components':{'securitySchemes':{'bearer':{'type':'http','scheme':'bearer','description':'Per-client random simulation token with read or trade scope; Authorization header only.'}},'parameters':PARAM,'schemas':{n:{'$ref':'shared-v1.schema.json#/$defs/'+n} for n in D},'responses':{'Problem':{'description':'Stable scoped refusal; no secret material','content':{'application/problem+json':{'schema':api_ref('Problem')}}}}}}
ENDPOINTS=[('get','/v1/run',None,'RunProjection'),('get','/v1/instruments',None,'Instruments'),('post','/v1/instruments/definitions','DefinitionRequest','Accepted'),('post','/v1/instruments/{id}/rfq','RFQRequest','Accepted'),('post','/v1/instructions','ParentRequest','Accepted'),('get','/v1/instructions/{id}',None,'ParentProjection'),('get','/v1/instructions/{id}/configuration',None,'ConfigurationProjection'),('patch','/v1/instructions/{id}/configuration','ParentAmendment','ConfigurationProjection'),('post','/v1/instructions/{id}/pause','ControlRequest','Accepted'),('post','/v1/instructions/{id}/resume','ControlRequest','Accepted'),('post','/v1/instructions/{id}/cancel','ControlRequest','Accepted'),('get','/v1/instructions/{id}/orders',None,'OrdersPage'),('get','/v1/snapshot',None,'SnapshotProjection'),('get','/v1/events',None,'PublicEvent'),('get','/health/live',None,'Ready'),('get','/health/ready',None,'Ready')]
for index,(method,path,request,result) in enumerate(ENDPOINTS):
    status='201' if path=='/v1/instructions' and method=='post' else '202' if request and method=='post' else '200'
    parameters=[]
    if '{id}' in path:parameters.append({'$ref':'#/components/parameters/Id'})
    if request:parameters.append({'$ref':'#/components/parameters/Idempotency'})
    if method=='patch':parameters.append({'$ref':'#/components/parameters/IfMatch'})
    if path.endswith('/orders'):parameters.extend([{'$ref':'#/components/parameters/After'},{'$ref':'#/components/parameters/Limit'}])
    if path.endswith('/events'):parameters.extend([{'$ref':'#/components/parameters/After'},{'$ref':'#/components/parameters/LastEvent'}])
    op={'operationId':method+'_'+str(index),'summary':method.upper()+' '+path,'security':[{'bearer':[]}],'x-required-scope':'trade' if request else 'read','parameters':parameters,'responses':{status:response(result),**{str(e):{'$ref':'#/components/responses/Problem'} for e in [400,409,410,412,422,429,503]}}}
    if request:op['requestBody']={'required':True,'content':{'application/json':{'schema':api_ref(request)}}}
    if 'configuration' in path:op['responses'][status]['headers']={'ETag':{'description':'Strong configuration-only SHA-256; fills do not change it.','schema':text(128,1)}}
    if path.endswith('/events'):
        op['responses']['200']={'description':'SSE records with id cursor, event and compact PublicEvent data; blank-line delimited. Resume strictly after snapshot cursor; 410 requires resnapshot. Subscriber overflow disconnects. Heartbeat comments do not advance cursor.','content':{'text/event-stream':{'schema':{'type':'string'},'example':'id: 5a000000000000000100000000000000:1:194\nevent: order.fill\ndata: {"quantity":"2","price":"7000.25"}\n\n'}},'x-event-schema':api_ref('PublicEvent')}
    if request:op['description']='Committed same-key retries return original outcome before ETag/risk checks. Key scope: run epoch/client/operation/resource/key. Semantic mismatch: 409. No timeout cancels a parent.'
    O['paths'].setdefault(path,{})[method]=op
O['x-bounds']={'body_bytes':65536,'connections':32,'command_queue':1024,'retained_public_events':10000,'subscriber_pending_bytes':1048576,'idempotency_entries':100000,'reserved_safety_keys':1024}
# Parameters and response headers are inside the OpenAPI root, whose reusable
# definitions are components rather than JSON Schema's $defs namespace.
def openapi_refs(value):
    """Resolve locally embedded reusable fields through the OpenAPI components map."""
    if isinstance(value,dict):
        if value.get('$ref','').startswith('#/$defs/'):
            value['$ref']=value['$ref'].replace('#/$defs/','#/components/schemas/')
        for child in value.values():openapi_refs(child)
    elif isinstance(value,list):
        for child in value:openapi_refs(child)
openapi_refs(O)
(ROOT/'contracts/openapi.json').write_text(json.dumps(O,indent=2)+'\n')
