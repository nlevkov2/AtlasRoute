#!/usr/bin/env python3
"""Independent byte fixtures transcribed directly from Task 1B §7 tables.

This module deliberately imports neither the registry generator nor C++ encoders.
Struct packs, literal offset assertions and separate read-side tables expose ordering,
width, optionality and framing mistakes shared by a production encoder/decoder.
These are authored reference vectors; external workstream review remains required.
"""
import hashlib
import json
import struct
from pathlib import Path
ROOT=Path(__file__).resolve().parents[2]


def p(fmt,*values):
    """Pack explicit standard-width little-endian fields without native alignment."""
    return struct.pack('<'+fmt,*values)


def identity(n):
    """Published Task 1A IDs concatenate two little-endian u64 halves."""
    return p('QQ',n,1)


def blob(b):
    """Encode a u32 byte length, never an array element count."""
    return p('I',len(b))+b


def text(s):
    """Encode strict UTF-8 text under a u16 byte length."""
    b=s.encode();return p('H',len(b))+b


def vector(items):
    """Encode a small repeating group with a u16 count."""
    return p('H',len(items))+b''.join(items)


def opt(b=None):
    """Encode an actual 0/1 optional tag even for present zero numeric values."""
    return b'\0' if b is None else b'\1'+b


def rat(n,d=1):
    """Reference fractions are already reduced, with positive signed i64 denominators."""
    return p('qq',n,d)


def crc32c(b):
    """Reference Castagnoli polynomial loop, pinned by the standard published vector."""
    x=0xffffffff
    for byte in b:
        x^=byte
        for _ in range(8):x=(x>>1)^(0x82f63b78 if x&1 else 0)
    return x^0xffffffff


def build_vectors():
    """Return all gateway, market, recovery and journal tags plus economic group bytes."""
    I=identity;H=bytes.fromhex('12'*32);run=I(90)
    money=p('Iq',1,0)
    cut=p('IQQIQ',2,1,7,1,3)
    fence=I(105)+vector([cut])
    recovery=I(104)+p('QQQQ',1,1,2,1)
    limits=p('QHIIIIIIHI',1000000000,3,1000,200,100,20,4096,65536,1024,65536)
    # The economic group posts two target lots once; its allocation view is nonposting.
    group=I(107)+I(102)+p('I',1)+I(1)+p('Q',2)+rat(28001,4)+p('QQ',2,0)+vector([I(1)+p('q',2)+rat(28001,4)+p('I',1)])+vector([p('I',1)+rat(-1,100)+p('Iq',1,-1000000)+rat(0)])+vector([money])+opt(fence)+vector([p('H',0)+I(1)+p('q',2)+rat(28001,4)+p('IB',1,1)])
    group_hash=hashlib.sha256(group).digest()
    gw=[
      I(104)+I(500)+p('QQ',0,0)+H+H+blob(b'fixture-private-credential'),
      I(104)+I(106)+p('QQQ',1,0,1)+H+limits,
      I(501)+I(102)+I(1)+p('QQBBBQq',1,1,1,1,1,2,-25),
      I(502)+I(102),I(503)+opt(I(102)),I(504)+p('QQH',1,2,2),p('Q',1)+opt(p('Q',0)),
      opt(I(501))+opt(I(102))+opt(p('Q',1))+p('H',2)+text('wrong segment'),
      I(505)+I(102)+opt(I(501))+opt(p('Q',1))+p('QQQB',2,2,0,3)+opt(p('H',1))+p('B',1)+money+opt(fence),
      I(506)+I(102)+I(107)+p('IHH',1,0,1)+group_hash+blob(group),
      I(507)+I(102)+I(508)+I(107)+p('I',1)+opt()+p('H',1),
      I(509)+p('QQ',1,1)+vector([p('QH',1,8)+blob(opt(I(501))+opt()+opt(p('Q',1))+p('H',2)+text('wrong segment'))])+p('B',1),
      I(510)+p('H',10)+opt(I(108)),I(102)+p('Q',2)+fence,
      I(511)+I(512)+p('IH',1,1)+vector([I(1)+p('BQ',1,1),I(2)+p('BQ',2,1)]),
      I(511)+I(513)+I(514)+p('B',1),I(515)+I(514),
      I(515)+I(514)+p('B',2)+opt(p('q',250000000))+opt(p('q',5250000000))+p('B',4),
      I(516)+opt(p('Q',2)),I(517)+I(518)+recovery+p('HH',0,1)+H+blob(b'{}')]
    md=[I(600)+p('HH',0,1)+H+blob(b'{}'),I(1)+p('QQBBBB',1,1,1,2,6,0)+opt(p('q',-25))+opt(p('Q',10)),I(1)+p('QQ',1,1)+opt(I(601))+p('qQB',-25,2,1)+opt(p('IQBq',1,1,4,100))+opt()+p('B',1),opt(I(1))+opt(p('I',1))+p('HBH',1,4,7)+opt()+p('Q',1),p('IQ',1,1)]
    rc=[vector([I(1)])+opt(cut),I(108)+cut+p('HH',0,1)+H+blob(b'{}'),I(108)+cut+H,p('H',10)+text('snapshot required')]
    stamp=I(91)+I(92)+p('IQBq',1,1,4,100)+opt()
    mono=I(91)+I(92)+p('IQBq',1,1,1,100)+opt()
    real=I(91)+I(92)+p('IQBq',2,1,2,200)+opt()
    raw=json.loads((ROOT/'scenarios/shared/market-event.json').read_bytes());canonical=json.dumps(raw,sort_keys=True,separators=(',',':')).encode()
    jr=[p('H',1)+blob(canonical),I(201)+p('IQ',1,1)+I(200)+opt(p('Q',1))+p('H',5)+stamp+vector([])+p('H',1)+text('')+opt(cut)+opt(p('q',-25)),I(201)+I(202)+p('BB',1,1)+text(''),I(700)+mono+real+p('qq',0,1000)+text('UTC')+text('NONE')+p('QQQ',5,1,1),p('IQ',3,1)+stamp+text('collector')+text('fixture')+p('B',2)+text('no capture')+p('QQQQQ',0,0,0,0,0)+p('B',1)+opt()+opt()+opt()+text('unsupported')+p('B',3),p('QI',1,1)+I(201)+p('Q',1)+stamp,I(701)+stamp+stamp+opt(I(103)),p('IQQI',2,1,7,0)+I(100)+vector([I(100),I(101)])+H,I(702)+H+p('QQB',10,0,1)]
    logical=jr[0]
    jr.append(I(910)+p('IHHH',1,0,1,1)+hashlib.sha256(logical).digest()+blob(logical))
    result=[]
    for i,body in enumerate(gw,1):
        seq=0 if i in (1,2) else i;epoch=0 if i==1 else 1
        raw=p('IHH',44+len(body),1,i)+run+p('QQI',epoch,seq,2)+body
        assert len(raw)==44+len(body) and raw[8:24]==run and struct.unpack_from('<Q',raw,32)[0]==seq
        result.append({'family':'gateway','type':i,'hex':raw.hex()})
    for i,body in enumerate(md,1):
        msg=p('IHHQ',16+len(body),i,0,3)+body
        raw=b'ALMD'+p('IHH',50+len(msg),1,0)+run+p('IQQH',2,1,7,1)+msg
        assert len(raw)<=1200
        result.append({'family':'market','type':i,'hex':raw.hex()})
    for i,body in enumerate(rc,1):
        raw=b'ALRC'+p('IHH',56+len(body),1,i)+run+p('IQ',2,1)+I(800)+body
        result.append({'family':'recovery','type':i,'hex':raw.hex()})
    for i,body in enumerate(jr,1):
        raw=p('IHHQ',40+len(body),1,i,i)+I(900+i)+p('I',len(body))+body
        raw+=p('I',crc32c(raw));result.append({'family':'journal','type':i,'hex':raw.hex()})
    result.append({'family':'group','type':1,'hex':group.hex()})
    header=b'ATJR'+p('HH',1,1)+run+I(91)+I(92)+p('I',1)+H
    assert len(header)==92
    result.append({'family':'journal_header','type':1,'hex':header.hex()})
    assert crc32c(b'123456789')==0xe3069283
    return result


if __name__=='__main__':
    output={'provenance':'Separately authored from Task 1B §7; no registry/production encoder imports. External affected-consumer review pending.','vectors':build_vectors(),'header_audit':{'gateway_length':44,'run_offset':8,'epoch_offset':24,'sequence_offset':32,'endpoint_offset':40,'md_length':50,'recovery_length':56,'journal_length':92},'crc32c_123456789':'e3069283'}
    (ROOT/'scenarios/shared/golden-vectors.json').write_text(json.dumps(output,indent=2)+'\n')
