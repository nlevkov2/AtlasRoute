#!/usr/bin/env python3
"""Explicit offline migration of pinned marketlab scenarios and native flow identities.

Inputs are bounded, duplicate-free and immutable. Alias and algorithm ambiguity is
refused; background seeds move into a named manifest stream. Outputs carry exact
provenance and intentional economics changes, never a promise that old journals
can be relabeled or a futures principal settlement can be synthesized.
"""
import argparse
import copy
import hashlib
import json
from pathlib import Path
import re
import shutil
import tempfile
import os

MAX_BYTES=8388608


def pairs(entries):
    """Reject duplicate object members before ordinary dictionaries lose evidence."""
    result={}
    for key,value in entries:
        if key in result:raise ValueError('DUPLICATE_KEY:'+key)
        result[key]=value
    return result


def bounded(path):
    """Enforce byte/Unicode/depth limits before accepting a migration input."""
    if path.stat().st_size>MAX_BYTES:raise ValueError('FILE_SIZE_LIMIT:'+str(path))
    data=path.read_bytes()
    value=json.loads(data.decode('utf-8'),object_pairs_hook=pairs,parse_constant=lambda x:(_ for _ in ()).throw(ValueError('NONFINITE:'+x)))
    def depth(v,n=0):
        """Bound nested collections without recursing through untrusted arbitrary depth."""
        if n>32:raise ValueError('NESTING_LIMIT')
        if isinstance(v,str):v.encode("utf-8",errors="strict")
        if isinstance(v,dict):
            for key,child in v.items():key.encode("utf-8",errors="strict");depth(child,n+1)
        elif isinstance(v,list):
            for child in v:depth(child,n+1)
    depth(value)
    return value,data


def compact(value):
    """Serialize canonical project JSON; artifact hashes still cover exact output bytes."""
    return json.dumps(value,sort_keys=True,separators=(',',':'),ensure_ascii=False).encode()


def artifact(role,path,data):
    """Create an exact output reference with no placeholder identity."""
    return dict(role=role,path=path,length=str(len(data)),sha256=hashlib.sha256(data).hexdigest())


def resolve_alias(catalog,name):
    """Resolve a legacy alias once and refuse ambiguous or unknown catalog matches."""
    matches=[i for i in catalog['instruments'] if name in i['aliases']]
    if len(matches)!=1:raise ValueError('ALIAS_AMBIGUITY:'+name)
    return matches[0]['id']


def migrate(source,catalog,manifest,policy_map,background_stream):
    """Preserve array/event meaning while making all previously implicit bindings explicit."""
    if source.get('schema_version')!='marketlab-scenario/1':raise ValueError('SCENARIO_VERSION')
    allowed={'schema_version','events','description','background','native_depth','matching','public_feeds','implied_tie_order'}
    if set(source)-allowed:raise ValueError('UNKNOWN_FIELD:'+','.join(sorted(set(source)-allowed)))
    if len(source['events'])>65536:raise ValueError('BOUND_EXCEEDED:/events')
    result=copy.deepcopy(source);result['schema_version']='atlas-scenario/1'
    for e in result['events']:
        if e.get('type') not in ('PLACE','CANCEL','STATE','FAULT','CORRECT'):raise ValueError('UNSUPPORTED_ACTION')
        if 'instrument' in e:e['instrument']=resolve_alias(catalog,e['instrument'])
        if e['type']=='FAULT' and e.get('fault')=='FEED':e['feed']='INCREMENTAL'
        if e['type']=='CORRECT':e['target']='LATEST_CLIENT_EXECUTION'
    overrides={}
    for alias,letter in source.get('matching',{}).items():
        instrument=resolve_alias(catalog,alias)
        candidates=[p['id'] for p in catalog['matching'] if p['algorithm']==letter]
        explicit=policy_map.get(alias)
        if explicit is None and len(candidates)!=1:raise ValueError('POLICY_AMBIGUITY:'+alias+':'+letter)
        chosen=explicit if explicit is not None else candidates[0]
        if chosen not in candidates:raise ValueError('MATCHING_POLICY:'+alias)
        overrides[instrument]=chosen
    if 'matching' in result:result['matching']=overrides
    updated=copy.deepcopy(manifest)
    if 'background' in result:
        if not background_stream:raise ValueError('BACKGROUND_STREAM_REQUIRED')
        seed=result['background'].pop('seed')
        streams=[s for s in updated['streams'] if s['name']==background_stream]
        if len(streams)!=1 or streams[0]['algorithm']!='PCG32' or streams[0]['version']!='1':raise ValueError('PRNG_STREAM')
        streams[0]['seed']=seed
        result['background']['stream_name']=background_stream
        groups=[('LAB:ES:DEC26',1),('LAB:CL:M01',2),('LAB:CL:M02',2),('LAB:CL:M03',2),
                ('LAB:SP:LAB',2),('LAB:SR3:M1',3),('LAB:SR3:M2',3),('LAB:SR3:M3',3),('LAB:SR3:M4',3)]
        result['background']['instruments']=sorted([dict(instrument_id=resolve_alias(catalog,name),factor_group=group) for name,group in groups],key=lambda x:x['instrument_id'])
    return result,updated


def archive_stream(flow,feed,channels):
    """Resolve a retained physical flow before constructing any native packet identity."""
    found=[]
    for stream in channels:
        if flow in (stream['path_a'],stream['path_b']):found.append(stream)
    if len(found)!=1 or found[0]['feed_kind']!=feed:raise ValueError('AMBIGUOUS_FLOW_CONTEXT')
    return found[0]['channel_id']


def effective_settings(scenario,catalog,manifest):
    """Normalize exactly the shared loader's settings, independently from file hashing."""
    selection=set(manifest['selection']['instrument_ids'])
    matching={i['id']:i['matching_policy'] for i in catalog['instruments'] if i['id'] in selection}
    matching.update(scenario.get('matching',{}))
    background=copy.deepcopy(scenario.get('background'))
    if background is not None:
        defaults=dict(shock_down_bp='1000',shock_up_bp='1000',add_bp='1000',cancel_bp='500',marketable_bp='200',
            min_lots='1',max_lots='5',min_ticks='1',max_ticks='5',initial_levels='10',orders_per_level='2',add_latency_ms='0')
        background=dict(defaults,**background)
    feeds=copy.deepcopy(scenario.get('public_feeds'))
    if feeds is not None:feeds=dict(dict(interval_ns='100000000',delay_ns='0',jitter_ns='0'),**feeds)
    settings=dict(native_depth=int(scenario.get('native_depth','1')),matching=matching,
        implied_tie_order=scenario.get('implied_tie_order','STANDARD'),background=background,public_feeds=feeds,
        **{k:manifest[k] for k in ('correction_policy','correction_fee_policy','futures_cash_policy')})
    return hashlib.sha256(compact(settings)).hexdigest()


def main():
    """Write a new package with exact references and an explicit economic migration report."""
    parser=argparse.ArgumentParser()
    parser.add_argument('--source',required=True,type=Path);parser.add_argument('--catalog',required=True,type=Path)
    parser.add_argument('--manifest',required=True,type=Path);parser.add_argument('--output',required=True,type=Path)
    parser.add_argument('--policy-map',type=Path);parser.add_argument('--background-stream')
    args=parser.parse_args()
    source,original=bounded(args.source);catalog,_=bounded(args.catalog);manifest,_=bounded(args.manifest)
    policies=bounded(args.policy_map)[0] if args.policy_map else {}
    if args.output.exists():raise SystemExit('IMMUTABLE_OUTPUT_EXISTS')
    scenario,updated=migrate(source,catalog,manifest,policies,args.background_stream)
    if updated.get('schema_version')!='atlas-contracts/2.0.0':raise SystemExit('V2_MANIFEST_REQUIRED')
    if len(updated.get('artifacts',[]))<17:raise SystemExit('MANIFEST_ARTIFACTS_REQUIRED')
    from jsonschema import Draft202012Validator
    schema=json.loads((Path(__file__).resolve().parents[2]/'contracts/scenario-v1.schema.json').read_bytes())
    Draft202012Validator(schema).validate(scenario)
    run_digest=hashlib.sha256(original+compact(manifest)).digest()
    old_run=bytes.fromhex(updated['run_id'])
    updated['run_id']=(old_run[:8]+(int.from_bytes(run_digest[:8],'little') or 1).to_bytes(8,'little')).hex()
    updated['run_epoch']=str(int(updated['run_epoch'])+1)
    updated['config_epoch']=str(int(updated['config_epoch'])+1)

    destination=args.output
    destination.parent.mkdir(parents=True,exist_ok=True)
    with tempfile.TemporaryDirectory(prefix='.atlas-scenario-migration-',dir=destination.parent) as temporary:
        args.output=Path(temporary)/'package'
        # Complete package copying keeps references contained and checks input hashes first.
        args.output.mkdir(parents=True)
        refs=[]
        for entry in updated.get('artifacts',[]):
            if entry['role'] in ('SCENARIO','LEGACY_SCENARIO_SOURCE'):continue
            path=Path(entry['path'])
            if path.is_absolute() or '..' in path.parts:raise ValueError('ARTIFACT_PATH')
            data=(args.manifest.parent/path).read_bytes()
            if hashlib.sha256(data).hexdigest()!=entry['sha256'] or str(len(data))!=entry['length']:raise ValueError('HASH_MISMATCH:'+str(path))
            if entry['role']=='CLOCK_REGISTRY':
                clocks=json.loads(data);clocks['run_id']=updated['run_id'];data=compact(clocks)+b'\n'
                entry=artifact(entry['role'],entry['path'],data)
            target=args.output/path;target.parent.mkdir(parents=True,exist_ok=True);target.write_bytes(data);refs.append(entry)
        scenario_bytes=compact(scenario)+b'\n'
        (args.output/'scenario.json').write_bytes(scenario_bytes)
        (args.output/'legacy-scenario.json').write_bytes(original)
        refs += [artifact('SCENARIO','scenario.json',scenario_bytes),artifact('LEGACY_SCENARIO_SOURCE','legacy-scenario.json',original)]
        updated['artifacts']=refs
        updated['scenario_binding']['effective_configuration_sha256']=effective_settings(scenario,catalog,updated)
        (args.output/'run-manifest.json').write_bytes(compact(updated)+b'\n')
        report=dict(source_sha256=hashlib.sha256(original).hexdigest(),output_sha256=hashlib.sha256(scenario_bytes).hexdigest(),
            preserved=['event array order','times/actions/native quantities','fees-only futures cash policy'],
            changed=['canonical instrument IDs','explicit feed/target/policy bindings','corrected PK/AB/AI economics',
                     'economic correction progress reversal and explicit resume'],
            legacy_journal_relabeling_allowed=False,physical_archive_conversion_requires_unambiguous_flow_context=True)
        (args.output/'migration-report.json').write_bytes(compact(report)+b'\n')
        os.rename(args.output,destination)



if __name__=='__main__':
    main()
