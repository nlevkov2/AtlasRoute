#!/usr/bin/env python3
"""Export all six analytics dataset fixtures as small exact JSONL artifacts.

This tool reads immutable contract fixtures and invokes the C++ hash-binding probe.
It does not capture packets, infer missing timestamps, write Parquet or run a database.
All rows remain CONTRACT_ONLY; restricted simulator truth is never exported here.
"""
import argparse
import hashlib
import json
from pathlib import Path
import subprocess


def main():
    """Verify the bundle, write deterministic owned rows and publish its result last."""
    parser=argparse.ArgumentParser();parser.add_argument('--bundle',type=Path,required=True);parser.add_argument('--build',type=Path,required=True);parser.add_argument('--output',type=Path,required=True);args=parser.parse_args()
    result=subprocess.run([str(args.build.resolve()/'atlas-contract-probe'),'--shared',str(args.bundle.resolve())],check=True,capture_output=True,text=True)
    identity=json.loads(result.stdout);base=args.bundle.parent
    obs=json.loads((base/'observability.json').read_bytes());api=json.loads((base/'api-examples.json').read_bytes());run=obs['result']['run_id']
    config=json.loads((base/'configuration-v1b.json').read_bytes())
    workload=next(a for a in json.loads((base/'foundation/bundle.json').read_bytes())['artifacts'] if a['role']=='WORKLOAD')
    run_row=dict(obs['result'],scope='CONTRACT_ONLY',configuration_root=identity['root'],environment=config['environment'],topology=config['topology'],model_parameters={'limits':json.loads((base/'limits.json').read_bytes())},workload_hash=workload['sha256'],sealed_manifest=obs['result'])
    rows={'runs':[run_row],'packets':obs['packets'],'events':[dict(n,event_id=n['node_id']) for n in obs['nodes']],'links':[],'orders':[],'health_clocks':obs['health']}
    for i,edge in enumerate(obs['edges']):rows['links'].append(dict(edge,run_id=run,link_id=((600).to_bytes(8,'little')+(i+1).to_bytes(8,'little')).hex(),source_id=edge['source'],destination_id=edge['destination'],link_kind='CAUSAL'))
    for i,association in enumerate(obs['associations']):rows['links'].append(dict(association,run_id=run,link_id=((601).to_bytes(8,'little')+(i+1).to_bytes(8,'little')).hex(),connection_incarnation=association['message_span']['connection']['incarnation'],direction=association['message_span']['direction'],link_kind='BYTE_ASSOCIATION'))
    for i,correlation in enumerate(obs['correlations']):rows['links'].append(dict(correlation,run_id=run,link_id=((602).to_bytes(8,'little')+(i+1).to_bytes(8,'little')).hex(),correlation_group_id=correlation['group_id'],link_kind='CORRELATION'))
    for parent in api['snapshot']['instructions']:
        for child in parent['children']:
            report=json.loads((base/'execution-report.json').read_bytes())
            rows['orders'].append(dict(child,run_id=run,report_id=report['report_id'],original_report_sequence=report['original_report_sequence']))
    args.output.mkdir(parents=True,exist_ok=True);artifacts=[]
    for dataset,records in rows.items():
        data=b''.join(json.dumps(row,sort_keys=True,separators=(',',':')).encode()+b'\n' for row in records)
        path=args.output/(dataset+'.jsonl');path.write_bytes(data);artifacts.append({'dataset':dataset,'path':path.name,'length':str(len(data)),'sha256':hashlib.sha256(data).hexdigest(),'rows':len(records)})
    (args.output/'manifest.json').write_text(json.dumps({'scope':'CONTRACT_ONLY','configuration_root':identity['root'],'packet_completeness':'UNKNOWN','trace_completeness':'UNKNOWN','artifacts':artifacts},indent=2)+'\n')
    print('CONTRACT_ONLY exported six JSONL fixture datasets')


if __name__=='__main__':main()
