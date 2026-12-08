#!/usr/bin/env python3
"""Summarize a CME MDP 3.0 packet capture (pcap / pcapng, optionally .gz or .zst).

Reports, per UDP destination (one MDP channel feed): packets, messages, sequence range and gaps,
time span, peak packets/second, SBE schema/version and template counts. Pairs destinations whose
packets are byte-identical copies (the A and B feeds of one channel).

Usage:
    python3 tools/mdp3_inspect.py data/cme/<file>.pcap.gz [--max-packets N] [--json]

Standard library only (.zst uses the zstandard package or the zstd command). Streams the file, so multi-GB
captures are fine; use --max-packets for a quick look. Capture files are course-licensed: keep
them under data/ (git-ignored) and record their origin in an import manifest (spec §6.3).

MDP 3.0 framing used here: packet header = u32 MsgSeqNum, u64 SendingTime (ns since epoch);
then repeated messages = u16 MsgSize (includes itself), SBE header u16 BlockLength,
u16 TemplateID, u16 SchemaID, u16 Version, body. All little-endian.
"""
import argparse
import collections
import gzip
import hashlib
import json
import shutil
import struct
import subprocess
import sys

# Best-effort names for common MDP 3.0 templates; confirm against the pinned templates_FixBinary.xml.
TEMPLATE_NAMES = {
    4: 'ChannelReset', 12: 'AdminHeartbeat', 15: 'AdminLogin', 16: 'AdminLogout',
    30: 'SecurityStatus', 37: 'MDIncrementalRefreshVolume', 39: 'QuoteRequest',
    46: 'MDIncrementalRefreshBook', 47: 'MDIncrementalRefreshOrderBook',
    48: 'MDIncrementalRefreshTradeSummary', 49: 'MDIncrementalRefreshDailyStatistics',
    50: 'MDIncrementalRefreshLimitsBanding', 51: 'MDIncrementalRefreshSessionStatistics',
    52: 'SnapshotFullRefresh', 53: 'SnapshotFullRefreshOrderBook',
    54: 'MDInstrumentDefinitionFuture', 55: 'MDInstrumentDefinitionOption',
    56: 'MDInstrumentDefinitionSpread', 57: 'MDInstrumentDefinitionFixedIncome',
    58: 'MDInstrumentDefinitionRepo', 63: 'MDInstrumentDefinitionFX',
}

MDP_PACKET_HEADER = struct.Struct('<IQ')
SBE_MESSAGE_HEADER = struct.Struct('<HHHHH')  # MsgSize, BlockLength, TemplateID, SchemaID, Version


# ---------- capture readers: yield (timestamp_ns, linktype, frame_bytes) ----------

def open_capture(path):
    if path.endswith('.gz'):
        return gzip.open(path, 'rb')
    if path.endswith('.zst'):
        try:
            import zstandard  # optional
        except ImportError:
            if not shutil.which('zstd'):
                sys.exit('reading .zst needs the `zstd` command or the zstandard package')
            return subprocess.Popen(['zstd', '-dcq', '--', path], stdout=subprocess.PIPE).stdout
        return zstandard.ZstdDecompressor().stream_reader(open(path, 'rb'))
    return open(path, 'rb')


def read_exact(f, n):
    data = f.read(n)
    while 0 < len(data) < n:
        more = f.read(n - len(data))
        if not more:
            break
        data += more
    return data


def pcap_frames(f, header):
    magic = header[:4]
    formats = {b'\xd4\xc3\xb2\xa1': ('<', 1000), b'\x4d\x3c\xb2\xa1': ('<', 1),
               b'\xa1\xb2\xc3\xd4': ('>', 1000), b'\xa1\xb2\x3c\x4d': ('>', 1)}
    endian, frac_to_ns = formats[magic]
    rest = read_exact(f, 20)
    linktype = struct.unpack(endian + 'I', rest[16:20])[0] & 0x0FFFFFFF
    record = struct.Struct(endian + 'IIII')
    while True:
        head = read_exact(f, 16)
        if len(head) < 16:
            return
        sec, frac, incl, _ = record.unpack(head)
        data = read_exact(f, incl)
        if len(data) < incl:
            return
        yield sec * 1_000_000_000 + frac * frac_to_ns, linktype, data


def pcapng_frames(f, first4):
    interfaces = []  # (linktype, ns_per_tick)
    endian = '<'
    block_type_bytes = first4
    while True:
        if len(block_type_bytes) < 4:
            return
        length_bytes = read_exact(f, 4)
        if len(length_bytes) < 4:
            return
        if block_type_bytes == b'\x0a\x0d\x0d\x0a':  # section header: byte-order magic follows
            bom = read_exact(f, 4)
            endian = '<' if bom == b'\x4d\x3c\x2b\x1a' else '>'
            total = struct.unpack(endian + 'I', length_bytes)[0]
            read_exact(f, total - 12)
            interfaces = []
        else:
            btype = struct.unpack(endian + 'I', block_type_bytes)[0]
            total = struct.unpack(endian + 'I', length_bytes)[0]
            body = read_exact(f, total - 8)
            if len(body) < total - 8:
                return
            body = body[:-4]  # trailing length copy
            if btype == 1:  # interface description
                linktype = struct.unpack(endian + 'H', body[:2])[0]
                ns_per_tick = 1000.0  # default microseconds
                pos = 8
                while pos + 4 <= len(body):
                    code, olen = struct.unpack(endian + 'HH', body[pos:pos + 4])
                    if code == 0:
                        break
                    if code == 9 and olen >= 1:  # if_tsresol
                        r = body[pos + 4]
                        ns_per_tick = 1e9 * (2.0 ** -(r & 0x7F) if r & 0x80 else 10.0 ** -r)
                    pos += 4 + ((olen + 3) & ~3)
                interfaces.append((linktype, ns_per_tick))
            elif btype == 6:  # enhanced packet
                iface, hi, lo, cap, _ = struct.unpack(endian + 'IIIII', body[:20])
                linktype, ns_per_tick = interfaces[iface]
                yield int(((hi << 32) | lo) * ns_per_tick), linktype, body[20:20 + cap]
            elif btype == 3:  # simple packet: no timestamp
                linktype, _ = interfaces[0]
                yield 0, linktype, body[4:]
        block_type_bytes = read_exact(f, 4)


def frames(path):
    f = open_capture(path)
    first4 = read_exact(f, 4)
    if first4 == b'\x0a\x0d\x0d\x0a':
        yield from pcapng_frames(f, first4)
    elif first4 in (b'\xd4\xc3\xb2\xa1', b'\x4d\x3c\xb2\xa1', b'\xa1\xb2\xc3\xd4', b'\xa1\xb2\x3c\x4d'):
        yield from pcap_frames(f, first4)
    else:
        sys.exit(f'{path}: not a pcap or pcapng file')


# ---------- link / IP / UDP ----------

def udp_payload(linktype, frame):
    """Return ((dst_ip, dst_port), payload) for an unfragmented IPv4 UDP datagram, else None."""
    if linktype == 1:  # Ethernet, optional 802.1Q / QinQ tags
        pos, ethertype = 14, struct.unpack('!H', frame[12:14])[0]
        while ethertype in (0x8100, 0x88A8) and len(frame) >= pos + 4:
            ethertype = struct.unpack('!H', frame[pos + 2:pos + 4])[0]
            pos += 4
        if ethertype != 0x0800:
            return None
        ip = frame[pos:]
    elif linktype == 101:  # raw IP
        ip = frame
    elif linktype == 113:  # Linux cooked v1
        if struct.unpack('!H', frame[14:16])[0] != 0x0800:
            return None
        ip = frame[16:]
    elif linktype == 276:  # Linux cooked v2
        if struct.unpack('!H', frame[0:2])[0] != 0x0800:
            return None
        ip = frame[20:]
    else:
        return None
    if len(ip) < 20 or ip[0] >> 4 != 4 or ip[9] != 17:
        return None
    ihl = (ip[0] & 0x0F) * 4
    flags_frag = struct.unpack('!H', ip[6:8])[0]
    if flags_frag & 0x3FFF:  # fragment
        return None
    total = struct.unpack('!H', ip[2:4])[0]
    udp = ip[ihl:total]
    if len(udp) < 8:
        return None
    dst = '.'.join(str(b) for b in ip[16:20])
    port = struct.unpack('!H', udp[2:4])[0]
    return (dst, port), udp[8:]


# ---------- MDP 3.0 ----------

def mdp_messages(payload):
    """Yield (template_id, schema_id, version) per message; raise ValueError if framing breaks."""
    pos = MDP_PACKET_HEADER.size
    while pos < len(payload):
        if pos + SBE_MESSAGE_HEADER.size > len(payload):
            raise ValueError('truncated message header')
        size, _, template, schema, version = SBE_MESSAGE_HEADER.unpack_from(payload, pos)
        if size < SBE_MESSAGE_HEADER.size or pos + size > len(payload):
            raise ValueError('bad MsgSize')
        yield template, schema, version
        pos += size


AB_SAMPLE_PACKETS = 200_000  # per stream; bounds memory on multi-GB captures


class Stream:
    def __init__(self):
        self.packets = 0
        self.messages = 0
        self.malformed = 0
        self.first_seq = self.last_seq = None
        self.gap_packets = 0       # sequence numbers skipped going forward
        self.late_or_duplicate = 0  # sequence at or below the highest already seen
        self.first_ts = self.last_ts = None
        self.per_second = collections.Counter()
        self.templates = collections.Counter()
        self.schemas = collections.Counter()
        self.sending_span = [None, None]



def inspect(path, max_packets=None):
    streams = collections.defaultdict(Stream)
    copies = collections.defaultdict(set)  # packet digest -> destinations carrying it
    other = 0
    for count, (ts, linktype, frame) in enumerate(frames(path)):
        if max_packets is not None and count >= max_packets:
            break
        udp = udp_payload(linktype, frame)
        if udp is None or len(udp[1]) < MDP_PACKET_HEADER.size:
            other += 1
            continue
        dst, payload = udp
        s = streams[dst]
        seq, sending = MDP_PACKET_HEADER.unpack_from(payload)
        s.packets += 1
        try:
            msgs = list(mdp_messages(payload))
        except ValueError:
            s.malformed += 1
            continue
        s.messages += len(msgs)
        for template, schema, version in msgs:
            s.templates[template] += 1
            s.schemas[(schema, version)] += 1
        if s.last_seq is None:
            s.first_seq = s.last_seq = seq
        elif seq > s.last_seq:
            s.gap_packets += seq - s.last_seq - 1
            s.last_seq = seq
        else:
            s.late_or_duplicate += 1
        s.first_ts = ts if s.first_ts is None else min(s.first_ts, ts)
        s.last_ts = ts if s.last_ts is None else max(s.last_ts, ts)
        s.per_second[ts // 1_000_000_000] += 1
        s.sending_span = [sending if s.sending_span[0] is None else min(s.sending_span[0], sending),
                          sending if s.sending_span[1] is None else max(s.sending_span[1], sending)]
        if s.packets <= AB_SAMPLE_PACKETS:
            copies[hashlib.blake2b(payload, digest_size=16).digest()].add(dst)

    # A/B: destinations that share most of their packets byte-for-byte.
    shared = collections.Counter()
    for dsts in copies.values():
        ordered = sorted(dsts)
        for i in range(len(ordered)):
            for j in range(i + 1, len(ordered)):
                shared[(ordered[i], ordered[j])] += 1
    pairs = []
    for (a, b), n in sorted(shared.items()):
        smaller = min(streams[a].packets, streams[b].packets, AB_SAMPLE_PACKETS)
        if smaller and n >= 0.5 * smaller:
            pairs.append({'a': f'{a[0]}:{a[1]}', 'b': f'{b[0]}:{b[1]}', 'identical_packets': n})

    out = {'file': path, 'non_mdp_frames': other, 'streams': [], 'ab_pairs': pairs}
    for (ip, port), s in sorted(streams.items()):
        span_s = (s.last_ts - s.first_ts) / 1e9 if s.first_ts is not None else 0
        out['streams'].append({
            'destination': f'{ip}:{port}',
            'packets': s.packets, 'messages': s.messages, 'malformed_packets': s.malformed,
            'seq_first': s.first_seq, 'seq_last': s.last_seq,
            'seq_gap_packets': s.gap_packets, 'seq_late_or_duplicate': s.late_or_duplicate,
            'capture_span_s': round(span_s, 6),
            'peak_packets_per_s': max(s.per_second.values()) if s.per_second else 0,
            'schemas': [{'schema': k[0], 'version': k[1], 'messages': v} for k, v in sorted(s.schemas.items())],
            'templates': [{'id': t, 'name': TEMPLATE_NAMES.get(t, '?'), 'messages': n}
                          for t, n in sorted(s.templates.items())],
        })
    return out


def print_report(r):
    print(f"{r['file']}: {len(r['streams'])} MDP streams, {r['non_mdp_frames']} other frames")
    for s in r['streams']:
        print(f"\n{s['destination']}: {s['packets']} packets, {s['messages']} messages, "
              f"seq {s['seq_first']}..{s['seq_last']} (gap {s['seq_gap_packets']}, late/dup {s['seq_late_or_duplicate']}), "
              f"{s['capture_span_s']} s, peak {s['peak_packets_per_s']} pkt/s, malformed {s['malformed_packets']}")
        print('  schema/version: ' + ', '.join(f"{x['schema']}/{x['version']} x{x['messages']}" for x in s['schemas']))
        for t in s['templates']:
            print(f"  template {t['id']:>3} {t['name']:<40} {t['messages']}")
    print('\nA/B pairs: ' + (', '.join(f"{p['a']} = {p['b']} ({p['identical_packets']} identical)"
                                    for p in r['ab_pairs']) or 'none found'))


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument('capture')
    ap.add_argument('--max-packets', type=int)
    ap.add_argument('--json', action='store_true')
    args = ap.parse_args()
    report = inspect(args.capture, args.max_packets)
    if args.json:
        json.dump(report, sys.stdout, indent=2)
        print()
    else:
        print_report(report)


if __name__ == '__main__':
    main()
