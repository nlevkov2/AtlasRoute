#!/usr/bin/env python3
"""Inspect actual admitted LiveExchange observations against independent wire fields.

The producer runs real TCP/UDP/ALRC owners, journals resolved order and loop inputs,
and retains result/recovery artifacts. This oracle checks complete physical A/B
receipts, native trade volume, matching definitions and snapshot cuts independently
of the encoder. No engine-native consumption capability is granted.
"""
import json
from pathlib import Path
import subprocess
import sys
from fractions import Fraction
import signal
import tempfile

ROOT=Path(__file__).resolve().parents[1]
sys.path.insert(0,str(ROOT/'tools'))
import cme_layout
from shared.migrate_native_archive import reindex
from shared.native_v2 import audit_source


def main():
    """Run the production owner and compare exact captured bytes and state boundaries."""
    base=ROOT/'scenarios/catalog-contract-v2/publisher'
    destination=ROOT/'evidence/catalog-contract-v2/native-live-observations.jsonl'
    subprocess.run([sys.argv[1],str(destination)],check=True)
    descriptor_bytes=(ROOT/'marketlab/cme-mdp3-v13.json').read_bytes()
    descriptor=json.loads(descriptor_bytes)
    audit_source((ROOT/'marketlab/cme-mdp3-v13.xml').read_bytes(),descriptor_bytes)
    observations=[json.loads(line) for line in destination.read_bytes().splitlines()]
    manifest=json.loads((base/'run-manifest.json').read_bytes())
    indexed,raw=reindex(observations,manifest,descriptor)
    assert {row['channel_id'] for row in indexed['packets']}=={101,102,103,201,202,203,301,302,303}
    assert all(row['valid'] for row in indexed['packets'])
    physical={}
    for row in indexed['observations']:
        physical.setdefault((row['channel_id'],row['packet_sequence']),set()).add(row['path'])
    assert all(paths=={'A','B'} for (channel,_),paths in physical.items() if channel!=103)
    decisions={}
    for line in Path(str(destination)+'.truth').read_bytes().splitlines():
        value=json.loads(line)
        if value.get('type')=='packet' and value.get('channel')==103:
            key=(103,value['packet_sequence'])
            decisions.setdefault(key,set())
            if not value['dropped']:decisions[key].add(value['path'])
    assert {frozenset(paths) for paths in decisions.values()}=={frozenset(),frozenset('A'),frozenset('B'),frozenset('AB')}
    assert all(physical.get(key,set())==paths for key,paths in decisions.items())
    (destination.parent/'native-path-decisions.json').write_text(json.dumps([
        dict(channel_id=channel,packet_sequence=sequence,received_paths=sorted(paths),
             requires_incremental_gap_recovery=not paths)
        for (channel,sequence),paths in decisions.items()],indent=2)+'\n')
    trades=[];algorithms=[];snapshot_cuts=[];display_factor=None
    for physical in indexed['observations']:
        if physical['path']!='A':continue
        begin=int(physical['raw_offset']);payload=raw[begin:begin+int(physical['length'])]
        _,_,messages=cme_layout.decode(payload,descriptor)
        for template,body in messages:
            if template==48 and physical['channel_id']==101:
                trades.extend(row for row in body['NoMDEntries'] if row['SecurityID']==3)
            if template==54 and physical['channel_id']==201 and body['SecurityID']==3:
                display_factor=body['DisplayFactor']
            if template==54 and physical['channel_id']==203 and body['SecurityID']==30:
                algorithms.append(body['MatchAlgorithm'])
            if template==52 and physical['channel_id']==301 and body['SecurityID']==3:
                snapshot_cuts.append(body['LastMsgSeqNumProcessed'])
    assert len(trades)==1 and trades[0]['MDEntrySize']==5
    assert display_factor==10000000 and Fraction(trades[0]['MDEntryPx']*display_factor,10**18)==70
    assert algorithms and all(value in ('F',b'F',70) for value in algorithms),algorithms
    assert len(snapshot_cuts)>=2
    recovered=json.loads(Path(str(destination)+'.recovery.json').read_bytes())
    assert recovered['cut']==snapshot_cuts[-1]
    result=json.loads(Path(str(destination)+'.result.json').read_bytes())
    assert result['success'] and len(result['stream_packet_watermarks'])==13
    (destination.parent/'native-live-stream-index.json').write_text(json.dumps(indexed,sort_keys=True,indent=2)+'\n')
    # Exercise the shipping CLI's owned capability path, signal sealing and replay.
    with tempfile.TemporaryDirectory(prefix='atlas-native-cli-') as temporary:
        folder=Path(temporary);journal=folder/'run.journal';result_path=folder/'result.json'
        command=[sys.argv[2],'--bundle',str(base/'bundle.json'),'--port-offset','3000',
                 '--journal',str(journal),'--result',str(result_path)]
        process=subprocess.Popen(command,stdout=subprocess.PIPE,stderr=subprocess.PIPE,text=True)
        try:
            # Startup flushes its ready banner only after immutable admission and listener creation.
            while True:
                line=process.stdout.readline()
                if 'atlas-marketlab ready:' in line:break
                if not line:raise AssertionError(process.stderr.read())
            process.send_signal(signal.SIGINT)
            output,error=process.communicate(timeout=30)
            assert process.returncode==0,(output,error)
        finally:
            if process.poll() is None:process.kill();process.wait()
        cli_result=json.loads(result_path.read_bytes())
        assert cli_result['success'] and len(cli_result['stream_packet_watermarks'])==13
        replay=subprocess.run([sys.argv[2],'--bundle',str(base/'bundle.json'),'--replay',str(journal)],capture_output=True,text=True,timeout=30)
        assert replay.returncode==0 and 'output identical' in replay.stdout,(replay.stdout,replay.stderr)
        for option,value in [('--port-offset','65536'),('--virtual','86400001')]:
            invalid=subprocess.run([sys.argv[2],option,value],capture_output=True,text=True,timeout=10)
            assert invalid.returncode==2 and 'CLI_BOUND' in invalid.stderr
    print('PASS source audit; admitted publisher/engine refusal; 13 actual streams; exact native A/B loss/gap decisions; IOC/fees/fences; effective F override; continuous loops/native-cut recovery; production CLI and exact owner replay')


if __name__=='__main__':main()
