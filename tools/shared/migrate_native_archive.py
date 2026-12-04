#!/usr/bin/env python3
"""Reindex retained native observation JSONL with explicit manifest flow context.

Payload bytes and physical observation order are preserved. Full existing
MessageKeys distinguish incremental/definition/snapshot streams before IDs are
created; canonical rows, trace links and raw indexes are regenerated together in
an atomic new directory. This is an offline inspection/export boundary, never a
native trading decoder or a relabeling of a legacy engine checkpoint.
"""
import argparse
import hashlib
import json
import re
from pathlib import Path
import shutil
import tempfile
import sys
sys.path.insert(0,str(Path(__file__).resolve().parents[1]))

from shared.migrate_scenario import bounded, compact, pairs
from shared.native_v2 import decode


def streams(manifest):
    """Flatten native A/B destination bindings without assigning identity by template."""
    result=[]
    for channel in manifest['channels']:
        native=channel.get('native')
        if not native:continue
        for kind,number,a,b in [('INCREMENTAL',channel['id'],channel['path_a'],channel['path_b']),
             ('DEFINITION',native['definition_channel_id'],native['definition_a'],native['definition_b']),
             ('SNAPSHOT',native['snapshot_channel_id'],native['snapshot_a'],native['snapshot_b'])]:
            for path,endpoint in [('A',a),('B',b)]:
                result.append(dict(channel_id=number,channel_epoch=channel['epoch'],feed=kind,path=path,
                                   address=endpoint['address'],port=endpoint['port']))
    return result


def reindex(observations,manifest,descriptor):
    """Build canonical packets/messages plus exact per-observation byte associations."""
    registry=streams(manifest);packets={};messages={};physical=[];links=[];raw=bytearray();packet_refs=set()
    owners=[int(p['prefix']) for p in manifest['producers'] if p['owner']=='collector']
    if len(owners)!=1 or not 0<owners[0]<2**64:raise ValueError('COLLECTOR_PRODUCER_REQUIRED')
    producer=owners[0]
    for ordinal,observation in enumerate(observations,1):
        if set(observation)!={'capture_id','packet_ordinal','address','port','feed','hex'}:raise ValueError('OBSERVATION_SHAPE')
        capture=observation['capture_id'];packet_ordinal=observation['packet_ordinal']
        if not isinstance(capture,str) or not re.fullmatch('[0-9a-f]{32}',capture) or int(capture,16)==0 or not isinstance(packet_ordinal,str) or not re.fullmatch('[1-9][0-9]*',packet_ordinal) or int(packet_ordinal)>=2**64:raise ValueError('PACKET_REF_REQUIRED')
        if (capture,packet_ordinal) in packet_refs:raise ValueError('DUPLICATE_PACKET_REF')
        packet_refs.add((capture,packet_ordinal))
        matches=[s for s in registry if s['address']==observation['address'] and s['port']==observation['port'] and s['feed']==observation['feed']]
        if len(matches)!=1:raise ValueError('AMBIGUOUS_FLOW_CONTEXT')
        stream=matches[0]
        if not isinstance(observation['hex'],str) or len(observation['hex'])>2840:raise ValueError('NATIVE_PACKET_BOUND')
        payload=bytes.fromhex(observation['hex'])
        sequence,utc,rows=decode(payload,descriptor)
        key=dict(run_id=manifest['run_id'],channel_id=stream['channel_id'],channel_epoch=stream['channel_epoch'],packet_sequence=str(sequence))
        token=compact(key);digest=hashlib.sha256(payload).hexdigest()
        prior=packets.get(token)
        conflict=prior is not None and prior['payload_sha256']!=digest
        if prior is None:packets[token]=dict(key,payload_sha256=digest,valid=True)
        elif conflict:prior['valid']=False
        begin=len(raw);raw.extend(payload)
        physical.append(dict(key,capture_id=capture,packet_ordinal=packet_ordinal,observation_ordinal=str(ordinal),path=stream['path'],raw_offset=str(begin),length=str(len(payload)),
                             payload_sha256=digest,conflicting_duplicate=conflict,sending_time_ns=str(utc)))
        for message_ordinal,row in enumerate(rows):
            message_key=dict(key,message_ordinal=message_ordinal)
            message_token=compact(message_key)
            # Allocate existing run-qualified producer/counter IDs once per full key.
            # Retained source admission order and mapping reproduce them on replay.
            existing=messages.get(message_token)
            counter=2*(len(messages)+1)
            message_id=existing['message_id'] if existing else (producer.to_bytes(8,'little')+(counter-1).to_bytes(8,'little')).hex()
            trace_id=existing['trace_id'] if existing else (producer.to_bytes(8,'little')+counter.to_bytes(8,'little')).hex()
            record=dict(message_key,message_id=message_id,trace_id=trace_id,template_id=row['template'],
                payload_sha256=hashlib.sha256(payload[row['offset']:row['offset']+row['length']]).hexdigest())
            if message_token not in messages:messages[message_token]=record
            links.append(dict(message_id=message_id,trace_id=trace_id,capture_id=capture,packet_ordinal=packet_ordinal,observation_ordinal=str(ordinal),
                raw_begin=str(begin+row['offset']),raw_end=str(begin+row['offset']+row['length'])))
    return dict(packets=list(packets.values()),messages=list(messages.values()),observations=physical,links=links),bytes(raw)


def write_archive(source,manifest_path,descriptor_path,output):
    """Validate all input first, then atomically install a new self-contained archive."""
    if output.exists():raise ValueError('IMMUTABLE_OUTPUT_EXISTS')
    manifest,manifest_bytes=bounded(manifest_path);descriptor,descriptor_bytes=bounded(descriptor_path)
    if source.stat().st_size>8388608:raise ValueError('FILE_SIZE_LIMIT')
    data=source.read_bytes()
    refs=[a for a in manifest['artifacts'] if a['role']=='NATIVE_BYTE_LAYOUT']
    if len(refs)!=1 or hashlib.sha256(descriptor_bytes).hexdigest()!=refs[0]['sha256'] or str(len(descriptor_bytes))!=refs[0]['length']:raise ValueError('NATIVE_DESCRIPTOR_BINDING')
    observations=[json.loads(line,object_pairs_hook=pairs) for line in data.splitlines()]
    if len(observations)>65536:raise ValueError('BOUND_EXCEEDED')
    result,raw=reindex(observations,manifest,descriptor)
    output.parent.mkdir(parents=True,exist_ok=True)
    temporary=Path(tempfile.mkdtemp(prefix='.native-migration-',dir=output.parent))
    try:
        for name,rows in result.items():
            (temporary/(name+'.jsonl')).write_bytes(b''.join(compact(row)+b'\n' for row in rows))
        (temporary/'raw.bin').write_bytes(raw)
        report=dict(format='atlas-native-archive-migration/1',source_sha256=hashlib.sha256(data).hexdigest(),
            manifest_sha256=hashlib.sha256(manifest_bytes).hexdigest(),descriptor_sha256=hashlib.sha256(descriptor_bytes).hexdigest(),
            physical_observations=len(result['observations']),canonical_packets=len(result['packets']),
            canonical_messages=len(result['messages']),engine_replay_qualified=False,
            files=[dict(path=p.name,length=str(p.stat().st_size),sha256=hashlib.sha256(p.read_bytes()).hexdigest()) for p in sorted(temporary.iterdir())])
        (temporary/'migration-report.json').write_bytes(compact(report)+b'\n')
        temporary.rename(output)
    except BaseException:
        shutil.rmtree(temporary);raise


def main():
    """Require retained observations plus explicit manifest/descriptor and new destination."""
    parser=argparse.ArgumentParser(description=__doc__)
    for name in ('source','manifest','descriptor','output'):parser.add_argument('--'+name,type=Path,required=True)
    args=parser.parse_args();write_archive(args.source,args.manifest,args.descriptor,args.output)


if __name__=='__main__':main()
