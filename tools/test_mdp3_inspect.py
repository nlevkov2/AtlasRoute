"""Self-check for mdp3_inspect.py on synthetic captures with known contents. Exit 0 = pass.

Builds the same traffic as classic pcap (ns, Ethernet + 802.1Q), gzip'd pcap, and pcapng (us,
raw IP), then checks streams, A/B pairing, gaps, duplicates, malformed packets and templates.
"""
import gzip
import os
import struct
import sys
import tempfile

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import mdp3_inspect  # noqa: E402

BASE_NS = 1_740_787_200_000_000_000  # 2025-03-01T00:00:00Z


def sbe(template, body=b'\x00' * 6, schema=1, version=13):
    return struct.pack('<HHHHH', 10 + len(body), len(body), template, schema, version) + body


def mdp(seq, *messages):
    return struct.pack('<IQ', seq, BASE_NS + seq) + b''.join(messages)


def ipv4_udp(dst, port, payload):
    udp = struct.pack('!HHHH', 50000, port, 8 + len(payload), 0) + payload
    ip = struct.pack('!BBHHHBBH4s4s', 0x45, 0, 20 + len(udp), 0, 0, 64, 17, 0,
                     bytes([10, 0, 0, 1]), bytes(int(x) for x in dst.split('.')))
    return ip + udp


def ethernet_vlan(ip):
    return b'\x01\x00\x5e\x00\x00\x01' + b'\x02' * 6 + struct.pack('!HHH', 0x8100, 42, 0x0800) + ip


A, B, OTHER = ('224.0.31.1', 14310), ('224.0.32.1', 15310), ('224.0.31.2', 14311)


def traffic():
    """(ts_ns, dst, payload) list. Channel A/B carries seq 1..10 with 4 missing on A only."""
    out = []
    for seq in range(1, 11):
        payload = mdp(seq, sbe(46), sbe(48)) if seq % 2 else mdp(seq, sbe(46))
        t = BASE_NS + seq * 1_000_000
        if seq != 4:
            out.append((t, A, payload))
        out.append((t + 500, B, payload))
    out.append((BASE_NS + 20_000_000, A, mdp(10, sbe(46))))  # duplicate seq on A
    out.append((BASE_NS + 21_000_000, OTHER, mdp(1, sbe(54), sbe(30))))
    out.append((BASE_NS + 22_000_000, OTHER, mdp(2) + struct.pack('<H', 400)))  # MsgSize overruns
    return out


def write_pcap(path, compress=False):
    opener = gzip.open if compress else open
    with opener(path, 'wb') as f:
        f.write(struct.pack('<IHHiIII', 0xa1b23c4d, 2, 4, 0, 0, 65535, 1))  # ns, Ethernet
        for ts, (ip, port), payload in traffic():
            frame = ethernet_vlan(ipv4_udp(ip, port, payload))
            f.write(struct.pack('<IIII', ts // 1_000_000_000, ts % 1_000_000_000, len(frame), len(frame)) + frame)
        arp = b'\xff' * 6 + b'\x02' * 6 + struct.pack('!H', 0x0806) + b'\x00' * 28  # not IP
        f.write(struct.pack('<IIII', 0, 0, len(arp), len(arp)) + arp)


def block(btype, body):
    pad = (-len(body)) % 4
    total = 12 + len(body) + pad
    return struct.pack('<II', btype, total) + body + b'\x00' * pad + struct.pack('<I', total)


def write_pcapng(path):
    with open(path, 'wb') as f:
        f.write(block(0x0A0D0D0A, struct.pack('<IHHq', 0x1A2B3C4D, 1, 0, -1)))
        f.write(block(1, struct.pack('<HHI', 101, 0, 65535) + struct.pack('<HH', 0, 0)))  # raw IP, default us
        for ts, (ip, port), payload in traffic():
            pkt = ipv4_udp(ip, port, payload)
            us = ts // 1000
            f.write(block(6, struct.pack('<IIIII', 0, us >> 32, us & 0xFFFFFFFF, len(pkt), len(pkt)) + pkt))


def check(report, expect_other):
    streams = {s['destination']: s for s in report['streams']}
    a, b, o = streams['224.0.31.1:14310'], streams['224.0.32.1:15310'], streams['224.0.31.2:14311']
    assert report['non_mdp_frames'] == expect_other, report['non_mdp_frames']
    assert a['packets'] == 10 and a['seq_first'] == 1 and a['seq_last'] == 10
    assert a['seq_gap_packets'] == 1 and a['seq_late_or_duplicate'] == 1
    assert b['packets'] == 10 and b['seq_gap_packets'] == 0 and b['seq_late_or_duplicate'] == 0
    assert b['messages'] == 15
    assert {t['id']: t['messages'] for t in b['templates']} == {46: 10, 48: 5}
    assert b['schemas'] == [{'schema': 1, 'version': 13, 'messages': 15}]
    assert o['malformed_packets'] == 1 and o['packets'] == 2
    assert {t['name'] for t in o['templates']} == {'MDInstrumentDefinitionFuture', 'SecurityStatus'}
    assert report['ab_pairs'] == [{'a': '224.0.31.1:14310', 'b': '224.0.32.1:15310', 'identical_packets': 9}]
    assert a['peak_packets_per_s'] >= 1 and a['capture_span_s'] > 0


def main():
    with tempfile.TemporaryDirectory() as d:
        pcap, pcap_gz, pcapng = (os.path.join(d, n) for n in ('t.pcap', 't.pcap.gz', 't.pcapng'))
        write_pcap(pcap)
        write_pcap(pcap_gz, compress=True)
        write_pcapng(pcapng)
        check(mdp3_inspect.inspect(pcap), expect_other=1)
        check(mdp3_inspect.inspect(pcap_gz), expect_other=1)
        check(mdp3_inspect.inspect(pcapng), expect_other=0)
        limited = mdp3_inspect.inspect(pcap, max_packets=5)
        assert sum(s['packets'] for s in limited['streams']) == 5
    print('test_mdp3_inspect: all passed')


if __name__ == '__main__':
    main()
