#!/usr/bin/env python3
"""Expand the published Task 1B ordered field tables into the v1 registry and C++.

This is a deterministic cold developer tool, never part of runtime dispatch. Its
explicit tables are reviewed against §7; independent vectors do not import it.
Regeneration must preserve the checked-in compatibility snapshot and golden bytes.
"""
import json
from pathlib import Path
ROOT=Path(__file__).resolve().parents[2]
RECORDS={}


def record(name, fields):
    """Record an ordered table, retaining field units, bounds and rejection semantics."""
    rows=[]
    for index,spec in enumerate(fields.split()):
        name_,type_=spec.split(':',1)
        rows.append(dict(order=index,name=name_,type=type_,unit=unit(name_,type_),optional=type_.startswith('Opt<'),validator='strict primitive/domain; '+name+'.'+name_,bound=bound(type_)))
    RECORDS[name]=rows


def bound(t):
    """Expose every variable-size field's explicit maximum in the registry."""
    if ',' in t:return int(t.rsplit(',',1)[1][:-1])
    if t.startswith(('Text<','Blob<')):return int(t[5:-1])
    return None


def unit(n,t):
    """Name field units; primitive encoding never implies financial interchangeability."""
    if t=='Rat':return 'exact whole units in referenced instrument/currency domain'
    if 'quantity' in n or n in ('leaves','filled','original','ratio'):return 'native quantity steps (<= INT64_MAX)'
    if 'price' in n:return 'catalog quote-scale coefficient'
    if 'seq' in n or 'ordinal' in n:return 'named sequence/ordinal domain'
    if n.endswith('_ns') or n=='value_ns':return 'nanoseconds in named clock domain'
    if t=='Id':return 'Task 1A canonical 16-byte opaque identity'
    if t=='Hash':return 'SHA-256 exact content bytes'
    return 'dimensionless or named registry reference'


record('MoneyRecord','currency_id:u32 amount:i64')
record('SessionLimits','heartbeat_interval_ns:u64 missed_intervals:u16 new_rate:u32 new_burst:u32 control_rate:u32 control_burst:u32 command_capacity:u32 retained_reports:u32 replay_max_records:u16 max_frame_bytes:u32')
record('ChannelCut','channel_id:u32 channel_epoch:u64 packet_sequence:u64 message_ordinal:u32 event_ordinal:u64')
record('Fence','fence_id:Id watermarks:Vec<ChannelCut,128>')
record('RecoveryCut','session_id:Id session_epoch:u64 applied_command_seq:u64 included_report_seq:u64 account_revision:u64')
record('OrderState','original:u64 filled:u64 leaves:u64 lifecycle:u8 terminal_reason:Opt<u16> cancel_state:u8 cumulative_fee:MoneyRecord')
record('UDSLeg','instrument_id:Id side:u8 ratio:u64')
record('OriginalReport','wire_sequence:u64 type:u16 body:Blob<60000>')
record('PostingLeg','instrument_id:Id position_change:i64 allocated_price:Rat policy_id:u32')
record('Settlement','currency_id:u32 exact:Rat rounded:MoneyRecord residual:Rat')
record('AllocationView','group_ordinal:u16 instrument_id:Id signed_quantity:i64 price:Rat policy_id:u32 role:u8')
record('EconomicGroup','execution_id:Id child_id:Id group_version:u32 instrument_id:Id target_quantity:u64 target_price:Rat cumulative_target_quantity:u64 target_leaves:u64 postings:Vec<PostingLeg,128> settlements:Vec<Settlement,64> cumulative_fees:Vec<MoneyRecord,8> public_fence:Opt<Fence> views:Vec<AllocationView,128>')
GW=[
('Connect','session_id:Id client_id:Id requested_epoch:u64 last_report_applied:u64 config_hash:Hash catalog_hash:Hash credential:Blob<256>'),
('SessionReady','session_id:Id account_id:Id next_command_seq:u64 latest_report_seq:u64 catalog_epoch:u64 capabilities_hash:Hash limits:SessionLimits'),
('NewOrder','request_id:Id child_id:Id instrument_id:Id catalog_epoch:u64 definition_version:u64 side:u8 order_type:u8 tif:u8 quantity:u64 limit_price:i64'),
('CancelOrder','request_id:Id child_id:Id'),('OrderStatus','request_id:Id child_id:Opt<Id>'),
('ReplayReports','request_id:Id first_report_seq:u64 last_report_seq:u64 max_records:u16'),
('Heartbeat','heartbeat_id:u64 echo_id:Opt<u64>'),
('Reject','request_id:Opt<Id> child_id:Opt<Id> original_command_seq:Opt<u64> reason:u16 detail:Text<256>'),
('OrderReport','report_id:Id child_id:Id originating_request:Opt<Id> original_command_seq:Opt<u64> state:OrderState publication_fence:Opt<Fence>'),
('ExecutionFragment','report_id:Id child_id:Id execution_id:Id group_version:u32 fragment_index:u16 fragment_count:u16 group_hash:Hash fragment:Blob<60000>'),
('Correction','report_id:Id child_id:Id correction_id:Id prior_execution_id:Id prior_group_version:u32 replacement_execution:Opt<Id> reason:u16'),
('ReplayBatch','request_id:Id first_original_seq:u64 last_original_seq:u64 records:Vec<OriginalReport,1024> complete:bool'),
('RecoveryRequired','request_id:Id reason:u16 snapshot_cut_id:Opt<Id>'),
('PublicationFence','child_id:Id terminal_report_seq:u64 fence:Fence'),
('CreateUDS','request_id:Id client_definition_id:Id group_id:u32 shape:u16 legs:Vec<UDSLeg,26>'),
('UDSAcknowledgement','request_id:Id definition_id:Id instrument_id:Id authoritative_definition_pending:bool'),
('RFQ','request_id:Id instrument_id:Id'),
('RFQAcknowledgement','request_id:Id instrument_id:Id activation_state:u8 wait_until:Opt<i64> active_until:Opt<i64> clock_domain:u8'),
('AccountSnapshotRequest','request_id:Id after_report_seq:Opt<u64>'),
('RecoverySnapshotChunk','request_id:Id snapshot_id:Id cut:RecoveryCut chunk_index:u16 chunk_count:u16 total_hash:Hash content:Blob<60000>')]
record('SourceTime','source_clock_id:u32 clock_epoch:u64 domain:u8 value_ns:i64')
MD=[('DefinitionChunk','definition_id:Id index:u16 count:u16 whole_hash:Hash JSON_bytes:Blob<1024>'),
('BookDelta','instrument_id:Id definition_version:u64 instrument_sequence:u64 domain:u8 side:u8 action:u8 rank:Opt<u16> price:Opt<i64> quantity:Opt<u64>'),
('Trade','instrument_id:Id definition_version:u64 instrument_sequence:u64 trade_id:Opt<Id> price:i64 quantity:u64 quantity_domain:u8 event_time:Opt<SourceTime> correction_ref:Opt<Id> volume_role:u8'),
('SecurityStatus','instrument_id:Opt<Id> product_group_id:Opt<u32> raw_state:u16 normalized_state:u8 permission_bits:u16 activation_state:Opt<u8> capability_version:u64'),
('EventEnd','preceding_record_count:u32 catalog_epoch:u64')]
RC=[('SnapshotRequest','scope:Vec<Id,128> after_cut:Opt<ChannelCut>'),
('SnapshotChunk','snapshot_id:Id cut:ChannelCut index:u16 count:u16 whole_hash:Hash content:Blob<60000>'),
('SnapshotComplete','snapshot_id:Id cut:ChannelCut whole_hash:Hash'),
('RecoveryReject','reason:u16 detail:Text<256>')]
for n,f in GW+MD+RC: record(n,f)
# Binary trace payloads are fully expanded. Large normalized journal inputs have
# canonical typed JSON content, named schemas, and validators rather than opaque bytes.
record('ClockStamp','host_id:Id boot_id:Id clock_id:u32 clock_epoch:u64 domain:u8 value_ns:i64 mapping_id:Opt<Id>')
record('EntityRef','kind:u16 id:Id')
record('TraceNode','node_id:Id producer_id:u32 owner_sequence:u64 trace_id:Id core_sequence:Opt<u64> stage:u16 stamp:ClockStamp entities:Vec<EntityRef,128> outcome:u16 reason:Text<256> cut:Opt<ChannelCut> value:Opt<i64>')
record('TraceEdge','source:Id destination:Id kind:u8 quality:u8 reason:Text<256>')
record('ClockMapping','mapping_id:Id monotonic:ClockStamp realtime:ClockStamp valid_from:i64 valid_until:i64 timescale:Text<64> leap_smear:Text<64> offset_error_ns:u64 drift_error_ns:u64 mapping_version:u64')
record('Health','producer_id:u32 health_sequence:u64 stamp:ClockStamp component:Text<64> scope:Text<128> state:u8 reason:Text<256> queue_high_water:u64 pool_high_water:u64 loss_count:u64 sealed_watermark:u64 spool_bytes:u64 upload_state:u8 captured_length:Opt<u64> original_length:Opt<u64> capture_drops:Opt<u64> unavailable_reason:Text<128> clock_quality:u8')
record('JournalInput','schema_kind:u16 canonical_json:Blob<33554426>')
record('JournalFragment','group_id:Id group_version:u32 index:u16 count:u16 logical_type:u16 whole_hash:Hash fragment:Blob<60000>')
record('Dequeue','core_sequence:u64 producer_id:u32 input_id:Id owner_sequence:u64 applied_at:ClockStamp')
record('Timer','timer_id:Id scheduled:ClockStamp fired:ClockStamp parent_id:Opt<Id>')
record('ChosenCopy','channel_id:u32 channel_epoch:u64 packet_sequence:u64 message_ordinal:u32 chosen_observation:Id all_observations:Vec<Id,16> canonical_hash:Hash')
record('WorkerResult','job_id:Id result_hash:Hash examined:u64 remaining:u64 status:u8')
JR=[('JournalInput',''),('TraceNode',''),('TraceEdge',''),('ClockMapping',''),('Health',''),('Dequeue',''),('Timer',''),('ChosenCopy',''),('WorkerResult',''),('JournalFragment','')]
STAGES='first_fragment final_required_byte decode event_assembly_ready complete_event_commit invalidation direct_publication implied_refresh_start implied_refresh_end coverage_publication callback_receive strategy_emit_direct strategy_emit_normalized api_receive api_queue core_apply parent_create response_delivery timer_fire grant_create grant_return worker_enqueue worker_start worker_end result_receive revalidation reservation_accept reservation_reject journal_enqueue session_enqueue send_call_begin send_call_end partial_range software_tx private_final_byte private_decode ack_receipt fill correction cancellation child_terminal public_fence_satisfied g0 g1 o0 o1 a0 a1 m0 m1 capture_probe capture_heartbeat capture_fault queue_loss stop_request fence_ack stop_commit seal_watermark drain_watermark clock_mapping_change'.split()
ENUMS={'Side':['BUY','SELL'],'OrderType':['LIMIT'],'TIF':['IOC','DAY'],'BookDomain':['EXPLICIT','DISSEMINATED_IMPLIED'],'BookOperation':['INSERT_RANK','CHANGE_RANK','DELETE_RANK','DELETE_FROM_RANK','CLEAR_SIDE','UPSERT_PRICE','DELETE_PRICE'],'ClockDomain':['LOCAL_MONOTONIC','UTC_REALTIME','EXCHANGE_REPORTED','VIRTUAL_LOGICAL'],'VolumeRole':['CANONICAL_NATIVE','LEG_REPRESENTATION','NON_BENCHMARK'],'GatewayLifecycle':['ACCEPTED','WORKING','TERMINAL'],'Cancellation':['NONE','REQUESTED','PENDING','CONFIRMED','REJECTED'],'Activation':['INACTIVE','WAITING','ACTIVE'],'TradingState':['UNKNOWN','CLOSED','PREOPEN','OPEN','HALTED','EXPIRED'],'AllocationRole':['SUMMARY','LEG','GROUP'],'Stage':STAGES}
# Finite failure registry shared by gateway and validators; additions are material.
ERRORS='INVALID_REQUEST WRONG_SEGMENT INVALID_QUANTITY INVALID_PRICE UNSUPPORTED_TIF UNSUPPORTED_DEFINITION SESSION_NOT_READY SEQUENCE_GAP INTEGRITY_FAULT SNAPSHOT_REQUIRED SIMULATOR_CAPACITY_EXCEEDED CAPACITY_EXCEEDED UNKNOWN_CHILD RISK_REFUSED NOT_OPEN UNSUPPORTED_VERSION CONFIG_MISMATCH CANCEL_REJECTED INVALID_CORRECTION RECOVERY_INCOMPLETE'.split()
ENUMS['QuantityDomain']=['CONTRACT','SHARE_STEP','SPOT_BASE_STEP']
ENUMS['UDSShape']=['OPTION_CALENDAR','VERTICAL','DIAGONAL','STRADDLE','STRANGLE','DOUBLE','GUTS','RISK_REVERSAL','SA','GD']
ENUMS['EntityKind']=['EVENT','VIEW','COMMAND','PARENT','CHILD','GRANT','JOB','RESERVATION','EXECUTION','PACKET','SPAN']
ENUMS['TraceEdgeKind']=['CAUSES','USES_VIEW','AUTHORIZES','DELIVERS','POSTS','OBSERVES','CORRECTION','PUBLICATION']
ENUMS['CorrelationQuality']=['EXACT','AGGREGATED','INFERRED','AMBIGUOUS','UNMATCHED']
ENUMS['TraceOutcome']=['OK','REJECTED','UNSENT','PARTIAL_POSSIBLY_SENT','UNKNOWN','INVALIDATED','SUPERSEDED','FAILED','WAITING']
ENUMS['HealthState']=['READY','DEGRADED','FAILED','STOPPING']
ENUMS['UploadState']=['IDLE','PENDING','COMPLETE','FAILED']
ENUMS['ClockQuality']=['EXACT_LOCAL','MAPPED','UNAVAILABLE','INVALID']
ENUMS['SearchStatus']=['OPTIMAL_IN_STATED_UNIVERSE','INFEASIBLE_IN_STATED_UNIVERSE','FEASIBLE_BUDGET_LIMIT','NO_FEASIBLE_FOUND_WITHIN_BUDGET','STALE_INPUT','INVALID_INPUT']
ENUMS['Reason']=ERRORS
ENUMS['TerminalReason']=['FILLED','IOC_REMAINDER_CANCELLED','USER_CANCELLED','DAY_EXPIRED','REJECTED','SESSION_RESET','INSTRUMENT_CLOSED']
ENUMS['CorrectionReason']=['TRADE_BUST','PRICE_ADJUSTMENT','QUANTITY_ADJUSTMENT','ALLOCATION_ADJUSTMENT']
SEMANTICS={
'NewOrder':'nonzero catalog/definition versions; Side 1..2, OrderType 1, TIF 1..2; positive quantity <=INT64_MAX; immutable catalog supplies units/steps/ticks/endpoint permissions',
'BookDelta':'strict operation field presence/absence per §7.4; one-based rank 1..10; LAB insert/change/upsert quantity >0; domain 1..2',
'OrderState':'0 <= filled <= original <=INT64_MAX; leaves <= original-filled; lifecycle 1..3; cancellation 1..5; terminal_reason exists exactly for terminal and leaves is zero',
'EconomicGroup':'positive target quantity; cumulative >= target fill; posting/view/settlement row bounds; settlement exact=rounded+residual; allocation views never post',
'OriginalReport':'original wire sequence >0; report types only; nested replay forbidden; nested body receives the same strict decoder',
'ExecutionFragment':'group version >0; fragment_count 1..64; index<count; hash-verified full group required before posting',
'ChannelCut':'channel/epoch/packet/event all nonzero; ordinal zero-based; caller must identify authoritative event end; compare only within same channel/reset epoch',
'Fence':'1..128 watermarks; at most one per channel; no hidden origins/prices; all committed public cuts must cover before holds release',
'RecoverySnapshotChunk':'count 1..1024; index<count; <=32MiB full aggregate; exact RecoveryCut and hash consistency',
'SnapshotChunk':'count 1..1024; index<count; <=32MiB full aggregate; channel and epoch match recovery header',
'DefinitionChunk':'count 1..1024; index<count; <=1MiB full aggregate; validate canonical InstrumentSpec before publication',
'ClockStamp':'nonzero host/boot/clock/epoch; domain 1..4; mappings required for cross-clock measurement',
'TraceNode':'nonzero owner sequence/producer; stage in fixed registry; optional core sequence positive; all entity refs resolved or explicitly incomplete',
'TraceEdge':'different endpoints; kind 1..8; quality 1..5; sealed DAG acyclic with all required references',
'JournalInput':'schema_kind 1..6; aggregate <=32 MiB including its 6-byte prefix; canonical typed JSON must validate against named shared-v1 definitions; no credentials/truth fields',
'Health':'explicit absent unsupported counters with reason; captured_length<=original_length; loss changes evidence quality'
}
ENUM_FIELDS={
('UDSLeg','side'):'Side',('NewOrder','side'):'Side',('NewOrder','order_type'):'OrderType',('NewOrder','tif'):'TIF',
('OrderState','lifecycle'):'GatewayLifecycle',('OrderState','cancel_state'):'Cancellation',('OrderState','terminal_reason'):'TerminalReason',
('CreateUDS','shape'):'UDSShape',('RFQAcknowledgement','activation_state'):'Activation',('RFQAcknowledgement','clock_domain'):'ClockDomain',
('BookDelta','domain'):'BookDomain',('BookDelta','side'):'Side',('BookDelta','action'):'BookOperation',
('Trade','quantity_domain'):'QuantityDomain',('Trade','volume_role'):'VolumeRole',('SecurityStatus','normalized_state'):'TradingState',('SecurityStatus','activation_state'):'Activation',
('SourceTime','domain'):'ClockDomain',('ClockStamp','domain'):'ClockDomain',('EntityRef','kind'):'EntityKind',
('TraceNode','stage'):'Stage',('TraceNode','outcome'):'TraceOutcome',('TraceEdge','kind'):'TraceEdgeKind',('TraceEdge','quality'):'CorrelationQuality',
('Health','state'):'HealthState',('Health','upload_state'):'UploadState',('Health','clock_quality'):'ClockQuality',('WorkerResult','status'):'SearchStatus',
('Reject','reason'):'Reason',('RecoveryRequired','reason'):'Reason',('RecoveryReject','reason'):'Reason',('Correction','reason'):'CorrectionReason',('AllocationView','role'):'AllocationRole'}
for record_name,rows in RECORDS.items():
    for row in rows:
        if record_name=='MoneyRecord' and row['name']=='amount':row['unit']='signed coefficient in 10^-8 currency_id units'
        if record_name=='PostingLeg' and row['name']=='position_change':row['unit']='signed native position steps of instrument_id'
        if record_name=='Heartbeat':row['unit']='opaque u64 heartbeat token; zero is a valid token, absence uses Opt'
        if record_name=='SourceTime' and row['name']=='source_clock_id':row['unit']='ClockRegistry.source_clocks source identity; clock semantics pinned in run manifest'
        if (record_name,row['name']) in ENUM_FIELDS:
            enum_name=ENUM_FIELDS[record_name,row['name']];row['enum_ref']='#/enums/'+enum_name;row['bound']={'minimum':1,'maximum':len(ENUMS[enum_name])}
        t=row['type'];row['validator']=SEMANTICS.get(record_name,'closed material record; exact field order; no trailing bytes')+'; '+('nonzero canonical identity' if t=='Id' else 'nonzero SHA-256 content identity' if t=='Hash' else 'strict reduced signed i64/positive i64 rational' if t=='Rat' else '0/1 only' if t=='bool' else 'bounded unsigned/signed primitive or recursively validated named record: '+t)
registry=dict(lab_product_groups={'1':'ENERGY','2':'EQUITY','3':'RATES','4':'FX','5':'BROKER'},group_registry_scope='LAB fixture catalog groups only; native product groups require their audited source/catalog mapping',package='atlas-contracts/1.0.0',wire_version=1,encoding='little-endian; no padding; reduced i64/i64 Rat; strict UTF-8; fields consume all bytes',headers={'gateway':{'bytes':44,'fields':[['total_length',0,'u32'],['version',4,'u16'],['type',6,'u16'],['run_id',8,'Id'],['session_epoch',24,'u64'],['wire_sequence',32,'u64'],['endpoint_id',40,'u32']]},'market':{'magic':'ALMD','bytes':50,'maximum_bytes':1200,'fields':[['length',4,'u32'],['version',8,'u16'],['flags',10,'u16'],['run_id',12,'Id'],['channel_id',28,'u32'],['channel_epoch',32,'u64'],['packet_sequence',40,'u64'],['message_count',48,'u16']]},'recovery':{'magic':'ALRC','bytes':56,'maximum_bytes':65536},'journal':{'magic':'ATJR','bytes':92,'maximum_record_bytes':65536,'crc32c':'82f63b78; init ffffffff; xor ffffffff'}},records=RECORDS,semantic_validators=SEMANTICS,enums={n:{v:i+1 for i,v in enumerate(vs)} for n,vs in ENUMS.items()},messages={k:{str(i+1):n for i,(n,_) in enumerate(v)} for k,v in [('gateway',GW),('market',MD),('recovery',RC),('journal',JR)]},json_payload_schemas={'1':'complete-market-event','2':'core-command','3':'execution-report','4':'physical-observation','5':'planning-job','6':'planning-result'},limits={'definition_chunks':1024,'definition_bytes':1048576,'snapshot_chunks':1024,'snapshot_bytes':33554432,'execution_fragments':64,'execution_bytes':33554432,'journal_group_bytes':33554432,'journal_fragments':1024})
(ROOT/'protocol/lab-v1.json').write_text(json.dumps(registry,indent=2)+'\n')


def cpp(t):
    """Map field primitives to bounded owned C++ carriers, independent of ABI layout."""
    if t in ('u8','u16','u32','u64','i64'): return {'i64':'std::int64_t'}.get(t,'std::uint'+t[1:]+'_t')
    if t.startswith('Opt<'):return 'std::optional<'+cpp(t[4:-1])+'>'
    if t.startswith('Vec<'):
        item,cap=t[4:-1].rsplit(',',1);return f'List<{cpp(item)},{cap}>'
    if t=='Rat':return 'Rational'
    return t


header=['// Generated owned LAB v1 carriers and ordered field traversal from protocol/lab-v1.json.', '// Regenerate with tools/shared/generate_protocol.py; no native object layout is serialized.', '#pragma once','#include <atlas/wire/primitives.hpp>','namespace atlas::wire {']
for n,rows in RECORDS.items():
    header+=['// '+n+': ordered, bounded fields; semantics are validated before publication.', 'struct '+n+' {']+[f'  {cpp(r["type"])} {r["name"]}{{}};' for r in rows]+['};']
for name,vs in ENUMS.items():
    header+=['enum class '+name+'Code : std::uint16_t { '+', '.join(f'{v.lower()}_value={i+1}' for i,v in enumerate(vs))+' };']
for group,items in [('Gateway',GW),('Market',MD),('Recovery',RC),('Journal',JR)]:
    header+=['using '+group+'Payload = std::variant<'+','.join(n for n,_ in items)+'>;']
header+=['} // namespace atlas::wire']
(ROOT/'core/include/atlas/wire/records.hpp').write_text('\n'.join(header)+'\n')
source=['// Generated ordered v1 field traversal. The handwritten codec owns primitive safety,', '// framing and semantic checks; this file only expands the reviewed field registry.', '#pragma once']
for n,rows in RECORDS.items():
    source+=['// Visit every field in normative byte order, with no omitted trailing fields.',f'template<class IO> void fields(IO &io,{n} &v) {{']+[f'  io(v.{r["name"]});' for r in rows]+['}']
(ROOT/'core/src/contracts/wire_fields.inc').write_text('\n'.join(source)+'\n')
# JSON projection is a cold export concern, never linked into hot primitive types.
projection=['// Generated named JSON projection of reviewed binary fields; integers >=64 bits', '// remain decimal strings. This is used only by the non-sending fixture exporter.']
for n in RECORDS:projection.append(f'[[maybe_unused]] Json project_record(const {n} &v);')
projection+=['// Route an owned composite value through its named projection overload.', 'template<class T> requires (!std::is_integral_v<T>) Json project(const T &v) { return project_record(v); }']
for n,rows in RECORDS.items():
    projection+=['// Export every material '+n+' field under its registry name.',f'[[maybe_unused]] Json project_record(const {n} &v) {{ return Json{{'+','.join('{"'+r['name']+'",project(v.'+r['name']+')}' for r in rows)+'}; }']
(ROOT/'core/src/contracts/wire_json.inc').write_text('\n'.join(projection)+'\n')
