#!/usr/bin/env python3
"""Derive the CME MDP 3.0 byte layout AtlasRoute uses from CME's official SBE schema, and decode
packets with it.

Usage: python3 tools/cme_layout.py data/cme-templates/templates_v13.xml > marketlab/cme-mdp3-v13.json

The XML needs a CME login and stays out of git; the JSON records its hash. Standard library only.
"""
import hashlib
import json
import struct
import sys
import xml.etree.ElementTree as ET

SOURCE = 'https://www.cmegroup.com/ftp/SBEFix/Production/Templates/templates_v13.xml'
TEMPLATES = ('30', '46', '48', '52', '54', '55', '56')
SIZES = {'char': 1, 'int8': 1, 'uint8': 1, 'int16': 2, 'uint16': 2, 'int32': 4, 'uint32': 4,
         'int64': 8, 'uint64': 8}


def tag(element):
    return element.tag.split('}')[-1]


def derive(data):
    if b'<!DOCTYPE' in data or b'<!ENTITY' in data:
        raise SystemExit('refusing an XML file with a DTD')
    root = ET.fromstring(data)
    types = {t.get('name'): t for block in root if tag(block) == 'types' for t in block}

    def simple(t):
        """One non-constant primitive, or None for a constant, which takes no bytes."""
        if t.get('presence') == 'constant':
            return None
        out = {'type': t.get('primitiveType'), 'length': int(t.get('length', 1))}
        if t.get('nullValue') is not None:
            out['null'] = int(t.get('nullValue'))
        return out

    def fields(parent, block_length):
        out = []
        for f in parent:
            if tag(f) != 'field':
                continue
            t, offset = types[f.get('type')], f.get('offset')
            if tag(t) in ('enum', 'set'):
                t = types[t.get('encodingType')]
            if tag(t) == 'composite':
                parts = {p.get('name'): p for p in t}
                at = int(offset)
                for name, p in parts.items():
                    if (s := simple(p)) is None:
                        continue
                    if 'exponent' in parts:
                        s['exponent'] = int(parts['exponent'].text)
                        out.append({'name': f.get('name'), 'offset': at, **s})
                    else:
                        out.append({'name': f.get('name') + '.' + name, 'offset': at, **s})
                    at += SIZES[s['type']] * s['length']
            elif (s := simple(t)) is not None:
                out.append({'name': f.get('name'), 'offset': int(offset), **s})
        end = 0
        for f in out:  # contiguous from the start; only trailing padding is allowed
            if f['offset'] != end:
                raise SystemExit(f"{parent.get('name')}/{f['name']}: gap or overlap at {end}")
            end += SIZES[f['type']] * f['length']
        if end > block_length:
            raise SystemExit(f"{parent.get('name')}: fields exceed the block length")
        return out

    def dimension(name):
        at = 0
        for p in types[name]:
            at = int(p.get('offset', at))
            if p.get('name') == 'numInGroup':
                return at
            at += SIZES[p.get('primitiveType')]
        raise SystemExit(name + ' has no numInGroup')

    messages = {}
    for m in root:
        if tag(m) != 'message' or m.get('id') not in TEMPLATES:
            continue
        block = int(m.get('blockLength'))
        messages[m.get('id')] = {
            'name': m.get('name'), 'block_length': block, 'fields': fields(m, block),
            'groups': [{'name': g.get('name'), 'count_offset': dimension(g.get('dimensionType')),
                        'block_length': int(g.get('blockLength')),
                        'fields': fields(g, int(g.get('blockLength')))}
                       for g in m if tag(g) == 'group']}
    if set(messages) != set(TEMPLATES):
        raise SystemExit('schema lacks a required template')
    return {'schema_id': int(root.get('id')), 'schema_version': int(root.get('version')),
            'source': {'url': SOURCE, 'sha256': hashlib.sha256(data).hexdigest(),
                       'length': len(data)},
            'messages': messages}


def value(data, f):
    if f['type'] == 'char':
        return data[f['offset']:f['offset'] + f['length']].rstrip(b'\0').decode('latin1')
    size = SIZES[f['type']]
    v = int.from_bytes(data[f['offset']:f['offset'] + size], 'little',
                       signed=not f['type'].startswith('u'))
    return None if v == f.get('null') else v


def block(data, layout):
    if len(data) < layout['block_length']:
        raise ValueError('truncated block')
    return {f['name']: value(data, f) for f in layout['fields']}


def decode(packet, layout):
    """Return (sequence, sending time, [(template, fields with groups as lists)]).

    Unknown templates are None. Raises ValueError unless every byte is accounted for."""
    if len(packet) < 12:
        raise ValueError('truncated packet header')
    sequence, sent = struct.unpack_from('<IQ', packet)
    out, at = [], 12
    while at < len(packet):
        if at + 10 > len(packet):
            raise ValueError('truncated message header')
        size, root, template, schema, version = struct.unpack_from('<5H', packet, at)
        if size < 10 or at + size > len(packet):
            raise ValueError('bad MsgSize')
        body, at = packet[at + 10:at + size], at + size
        m = layout['messages'].get(str(template))
        if m is None or schema != layout['schema_id']:
            out.append((template, None))
            continue
        if version != layout['schema_version'] or root != m['block_length']:
            raise ValueError(f'template {template}: version {version}, block {root}')
        fields, pos = block(body, m), root
        for g in m['groups']:
            if pos + g['count_offset'] >= len(body):
                raise ValueError('truncated group header')
            length, count = int.from_bytes(body[pos:pos + 2], 'little'), body[pos + g['count_offset']]
            if length != g['block_length']:
                raise ValueError(f"template {template}: {g['name']} entry length {length}")
            pos += g['count_offset'] + 1
            fields[g['name']] = [block(body[pos + k * length:pos + (k + 1) * length], g)
                                 for k in range(count)]
            pos += count * length
        if pos != len(body):
            raise ValueError(f'template {template}: {len(body) - pos} unexplained bytes')
        out.append((template, fields))
    return sequence, sent, out


if __name__ == '__main__':
    if len(sys.argv) != 2:
        sys.exit(__doc__)
    with open(sys.argv[1], 'rb') as source:
        json.dump(derive(source.read()), sys.stdout, indent=1)
    print()
