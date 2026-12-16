#!/usr/bin/env python3
"""Independent bounded native vectors and actual UDP capture/index checks.

Literal offsets and financial scales below are authored separately from encoder
control flow. The retained descriptor supplies decoding only; no source audit or
engine-native consumption capability is inferred from these implementation tests.
"""
import copy
import json
from pathlib import Path
import random
import struct
import subprocess
import sys
import tempfile

ROOT=Path(__file__).resolve().parents[1]
sys.path.insert(0,str(ROOT/'tools'))
import cme_layout
from shared.native_v2 import decode, audit_source
from shared.migrate_native_archive import reindex, write_archive


def packet(template,root,body):
    """Frame independently authored SBE body bytes using the literal wire table."""
    return struct.pack('<IQ5H',1,1796169600000000000,10+len(body),root,template,1,13)+body


def vectors():
    """Author all six template/group forms, signed prices and optional nulls explicitly."""
    status=bytearray(30);struct.pack_into('<Q',status,0,123);struct.pack_into('<i',status,20,30)
    status[26:30]=bytes([128,17,0,0]);status[24:26]=b'\xff\xff'
    yield packet(30,30,status)
    for template,order_block in [(46,24),(48,16)]:
        root=struct.pack('<QB2x',123,128)
        row=struct.pack('<qiiIiBB',-1250000000,3,30,1,2147483647,1,0)
        row+=(b'0'+struct.pack('<i',2147483647)+b'\0') if template==46 else struct.pack('<I2x',4294967295)
        assert len(row)==32
        yield packet(template,11,root+struct.pack('<HB',32,1)+row+struct.pack('<H5xB',order_block,0))
    snapshot=bytearray(59);struct.pack_into('<IIII',snapshot,0,1,1,30,1)
    for offset in (35,43,51):struct.pack_into('<q',snapshot,offset,9223372036854775807)
    row=struct.pack('<qibHBBc',-1250000000,3,1,65535,255,128,b'0')
    # Snapshot entry has an optional order count before its level.
    row=struct.pack('<qii b H B B c',-1250000000,3,2147483647,1,65535,255,128,b'0')
    assert len(row)==22
    yield packet(52,59,snapshot+struct.pack('<HB',22,1)+row)
    for template,root_size,algorithm_offset,tick_offset,factor_offset in [(54,224,82,91,99),(56,255,85,94,102)]:
        root=bytearray(root_size);root[0]=128;struct.pack_into('<I',root,1,1);root[5]=ord('A')
        struct.pack_into('<i',root,55,30);root[algorithm_offset]=ord('A')
        struct.pack_into('<q',root,tick_offset,25000000);struct.pack_into('<q',root,factor_offset,100000)
        body=root+struct.pack('<HB',9,1)+struct.pack('<BQ',7,123)
        body+=struct.pack('<HB',4,1)+b'GBX\x0a'+struct.pack('<HB',4,1)+struct.pack('<I',1)+struct.pack('<HB',5,0)
        if template==56:body+=struct.pack('<HB',18,1)+struct.pack('<iBbqi',30,1,1,9223372036854775807,2147483647)
        yield packet(template,root_size,body)


def negative(call):
    """Require malformed material to refuse instead of skipping by its declared size."""
    try:call()
    except (ValueError,struct.error):return
    raise AssertionError('malformed native input accepted')


def main():
    """Verify manual vectors and retained loopback observations with independent parsing."""
    descriptor=json.loads((ROOT/'marketlab/cme-mdp3-v13.json').read_bytes())
    audit_source((ROOT/'marketlab/cme-mdp3-v13.xml').read_bytes(),(ROOT/'marketlab/cme-mdp3-v13.json').read_bytes())
    corpus=list(vectors())
    assert len(corpus)==6
    for value in corpus:
        assert len(decode(value,descriptor)[2])==1
        cme_layout.decode(value,descriptor)
        for length in range(len(value)):
            if length==12:continue  # A header-only packet is legal as a no-message observation.
            negative(lambda value=value,length=length:decode(value[:length],descriptor))
        negative(lambda value=value:decode(value+b'\0',descriptor))
    assert cme_layout.decode(corpus[1],descriptor)[2][0][1]['NoMDEntries'][0]['MDEntryPx']==-1250000000
    assert cme_layout.decode(corpus[0],descriptor)[2][0][1]['TradeDate'] is None
    # Forty-three 32-byte rows exactly fill the approved 1420-byte packet envelope.
    root=corpus[1][22:33];row=corpus[1][36:68]
    maximum=packet(46,11,root+struct.pack('<HB',32,43)+row*43+struct.pack('<H5xB',24,0))
    assert len(maximum)==1420 and decode(maximum,descriptor)[2][0]['groups'][0]==('NoMDEntries',43)
    negative(lambda:decode(packet(46,11,root+struct.pack('<HB',32,44)+row*44+struct.pack('<H5xB',24,0)),descriptor))
    # Native mantissas are quote coefficients; DisplayFactor restores whole prices.
    # Both decimals have exponent -9, as pinned by spec section 4.3.
    from fractions import Fraction
    for coefficient,scale in [(7001,2),(999525,4),(110005,5),(-125,2)]:
        raw_price=coefficient*10**9
        display_factor=10**(9-scale)
        altered=bytearray(corpus[1]);struct.pack_into('<q',altered,36,raw_price)
        price=cme_layout.decode(altered,descriptor)[2][0][1]['NoMDEntries'][0]['MDEntryPx']
        assert Fraction(price*display_factor,10**18)==Fraction(coefficient,10**scale)
    for template in (37,55,999):negative(lambda template=template:decode(packet(template,0,b''),descriptor))
    bad=bytearray(corpus[1]);bad[-1]=1
    negative(lambda:decode(bad,descriptor))
    # The 8-byte order dimension must be present even with a zero count.
    negative(lambda:decode(corpus[1][:-1],descriptor))
    rng=random.Random(94103)
    for _ in range(5000):
        value=bytearray(rng.choice(corpus))
        for _ in range(rng.randrange(1,8)):value[rng.randrange(len(value))]=rng.randrange(256)
        try:decode(value,descriptor)
        except ValueError:pass
    with tempfile.TemporaryDirectory(prefix='atlas-native-v2-') as directory:
        capture=Path(directory)/'observations.jsonl'
        subprocess.run([sys.argv[1],str(capture)],check=True)
        event=[bytes.fromhex(value) for value in json.loads(Path(str(capture)+'.event.json').read_bytes())]
        def complete_event(packets):
            """Verify the authored one-event boundary independently of encoder staging."""
            markers=[]
            for packet_index,value in enumerate(packets):
                _,_,messages=decode(value,descriptor)
                for message_index,message in enumerate(messages):
                    indicator=message['body'][26 if message['template']==30 else 8]
                    if indicator&128:markers.append((packet_index,message_index))
            if not packets or markers!=[(len(packets)-1,len(decode(packets[-1],descriptor)[2])-1)]:raise ValueError('NATIVE_EVENT_BOUNDARY')
        complete_event(event)
        negative(lambda:complete_event(event[:-1]))
        changed=list(event);bad=bytearray(changed[0]);bad[30]|=128;changed[0]=bytes(bad)
        negative(lambda:complete_event(changed))
        negative(lambda:complete_event(event+[event[-1]]))
        observations=[json.loads(line) for line in capture.read_bytes().splitlines()]
        manifest=json.loads((ROOT/'scenarios/catalog-contract-v2/run-manifest.json').read_bytes())
        result,raw=reindex(observations,manifest,descriptor)
        assert len(result['observations'])==2*len(result['packets'])
        assert all(row['valid'] for row in result['packets'])
        rates=[row for row in result['messages'] if row['channel_id'] in (103,203,303) and row['packet_sequence']=='1' and row['message_ordinal']==0]
        assert len(rates)==3 and len({row['message_id'] for row in rates})==3 and len({row['trace_id'] for row in rates})==3
        by_key={}
        for observation,physical in zip(observations,result['observations']):
            by_key.setdefault((physical['channel_id'],physical['packet_sequence']),[]).append(observation)
        # The same actual B datagram may win admission without changing canonical identity.
        b_first=[row for pair in by_key.values() for row in reversed(pair)]
        reordered,_=reindex(b_first,manifest,descriptor)
        assert reordered['packets']==result['packets'] and reordered['messages']==result['messages']
        for row in result['observations']:
            value=raw[int(row['raw_offset']):int(row['raw_offset'])+int(row['length'])]
            assert decode(value,descriptor)[0]==int(row['packet_sequence'])
        rates_snapshot=next(row for row in observations if row['feed']=='SNAPSHOT' and row['port']==next(c['native']['snapshot_a']['port'] for c in manifest['channels'] if c['id']==103))
        _,_,rows=cme_layout.decode(bytes.fromhex(rates_snapshot['hex']),descriptor)
        assert rows[0][1]['LastMsgSeqNumProcessed']>=1
        ambiguous=copy.deepcopy(manifest)
        next(c for c in ambiguous['channels'] if c['id']==102)['path_a']=next(c for c in ambiguous['channels'] if c['id']==103)['path_a']
        rates_observation=next(row for row in observations if row['feed']=='INCREMENTAL' and row['port']==next(c['path_a']['port'] for c in manifest['channels'] if c['id']==103))
        negative(lambda:reindex([rates_observation],ambiguous,descriptor))
        wrong=copy.deepcopy(rates_observation);wrong['feed']='DEFINITION'
        negative(lambda:reindex([wrong],manifest,descriptor))
        conflict=copy.deepcopy(rates_observation);conflict['packet_ordinal']='999999';value=bytearray.fromhex(conflict['hex']);value[4]^=1;conflict['hex']=value.hex()
        conflicted,_=reindex([rates_observation,conflict],manifest,descriptor)
        assert len(conflicted['packets'])==1 and not conflicted['packets'][0]['valid']
        conflicted,_=reindex(observations+[conflict],manifest,descriptor)
        assert [(row['channel_id'],row['packet_sequence']) for row in conflicted['packets'] if not row['valid']]==[(103,'1')]
        assert all(row['valid'] for row in conflicted['packets'] if row['channel_id'] in (203,303))
        destination=Path(directory)/'converted'
        write_archive(capture,ROOT/'scenarios/catalog-contract-v2/run-manifest.json',ROOT/'marketlab/cme-mdp3-v13.json',destination)
        assert (destination/'raw.bin').read_bytes()==raw
        retained=ROOT/'evidence/catalog-contract-v2/native-socket-observations.jsonl'
        retained.write_bytes(capture.read_bytes())
        (ROOT/'evidence/catalog-contract-v2/native-stream-index.json').write_text(json.dumps(result,sort_keys=True,indent=2)+'\n')
    print('PASS exact source/descriptor audit, six independent template vectors, malformed/group/unsupported checks, 5000 deterministic mutations, actual A/B observations and three-feed sequence-one identities; production live acceptance is separate')


if __name__=='__main__':main()
