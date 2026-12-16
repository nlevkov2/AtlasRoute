#!/usr/bin/env python3
"""Audit LAB market-data completeness from raw packet captures (spec §10.2, §13.3).

Reads PCAPNG/PCAP files directly (standard library only), unwraps GENEVE-mirrored
frames (UDP 6081, spec §6.2), finds LAB ALMD and native CME MDP 3.0 datagrams on the
A/B UDP ports named in the run manifest, and reports per channel and path:

  * packets, first/last packet_sequence, duplicates, out-of-order arrivals;
  * sequences missing on path A only, on path B only, and on BOTH paths. A sequence
    missing on one path is recovered by A/B arbitration; one missing on both is a real
    feed gap that the receiver must recover from the ALRC snapshot service.

A capture is an observation: a sequence absent from the capture may have been lost on
the wire, dropped by the capture point, or never sent. Pair this audit with the capture
tool's own drop counters (dumpcap/capinfos) before calling a run COMPLETE.

Usage:
  capture_audit.py --manifest scenarios/shared/configuration-v1b.json FILE [FILE ...]
                   [--json OUT] [--allow-both-path-gaps]
Exit status: 0 when no channel has a both-path gap, 1 otherwise, 2 on bad input.
"""
import argparse
import json
import pathlib
import struct
import sys

ALMD = b"ALMD"
ALMD_HEADER = 50  # protocol/lab-v1.json headers.market.bytes
GENEVE_PORT = 6081


def iter_frames(path):
    """Yield (linktype, frame bytes) from a PCAPNG or classic PCAP file."""
    data = path.read_bytes()
    if data[:4] == b"\x0a\x0d\x0d\x0a":
        yield from _pcapng(data)
    elif data[:4] in (b"\xd4\xc3\xb2\xa1", b"\x4d\x3c\xb2\xa1"):
        yield from _pcap(data, "<")
    elif data[:4] in (b"\xa1\xb2\xc3\xd4", b"\xa1\xb2\x3c\x4d"):
        yield from _pcap(data, ">")
    else:
        raise ValueError(f"{path}: not a PCAP or PCAPNG file")


def _pcapng(data):
    offset, endian, linktypes = 0, "<", []
    while offset + 12 <= len(data):
        block_type = struct.unpack_from(endian + "I", data, offset)[0]
        if block_type == 0x0A0D0D0A:  # section header: byte order may change per section
            endian = "<" if data[offset + 8:offset + 12] == b"\x4d\x3c\x2b\x1a" else ">"
            linktypes = []
        length = struct.unpack_from(endian + "I", data, offset + 4)[0]
        if length < 12 or offset + length > len(data):
            return  # a ring file still being written ends in a partial block
        if block_type == 1:  # interface description
            linktypes.append(struct.unpack_from(endian + "H", data, offset + 8)[0])
        elif block_type == 6:  # enhanced packet
            interface, _, _, captured = struct.unpack_from(endian + "IIII", data, offset + 8)
            yield linktypes[interface], data[offset + 28:offset + 28 + captured]
        elif block_type == 3:  # simple packet
            captured = length - 16
            yield linktypes[0], data[offset + 12:offset + 12 + captured]
        offset += length


def _pcap(data, endian):
    linktype = struct.unpack_from(endian + "I", data, 20)[0] & 0x0FFFFFFF
    offset = 24
    while offset + 16 <= len(data):
        captured = struct.unpack_from(endian + "I", data, offset + 8)[0]
        if offset + 16 + captured > len(data):
            return
        yield linktype, data[offset + 16:offset + 16 + captured]
        offset += 16 + captured


_FRAGMENTS = {}


def _reassemble(packet):
    """Collect one IPv4 fragment; return the reassembled packet once every piece is in."""
    header = (packet[0] & 0x0F) * 4
    total, ident, flags = struct.unpack_from(">HHH", packet, 2)
    key = (packet[12:20], ident, packet[9])
    entry = _FRAGMENTS.setdefault(key, {"pieces": {}, "end": None, "header": None})
    offset = (flags & 0x1FFF) * 8
    entry["pieces"][offset] = packet[header:total]
    if offset == 0:
        entry["header"] = bytearray(packet[:header])
    if not flags & 0x2000:  # last fragment
        entry["end"] = offset + total - header
    if entry["header"] is None or entry["end"] is None:
        return None
    data, cursor = bytearray(), 0
    for start in sorted(entry["pieces"]):
        if start > cursor:
            return None  # a hole remains
        data += entry["pieces"][start][cursor - start:]
        cursor = max(cursor, start + len(entry["pieces"][start]))
    if cursor < entry["end"]:
        return None
    del _FRAGMENTS[key]
    head = entry["header"]
    struct.pack_into(">HHH", head, 2, len(head) + entry["end"], ident, 0)
    return bytes(head) + bytes(data[:entry["end"]])


def udp_payload(linktype, frame):
    """Return (destination port, payload) of an IPv4/IPv6 UDP frame, else None."""
    if linktype == 1:  # Ethernet (Linux loopback is captured as Ethernet)
        ethertype, cursor = struct.unpack_from(">H", frame, 12)[0], 14
        while ethertype in (0x8100, 0x88A8):  # VLAN tags
            ethertype, cursor = struct.unpack_from(">H", frame, cursor + 2)[0], cursor + 4
    elif linktype == 113:  # Linux cooked (SLL)
        ethertype, cursor = struct.unpack_from(">H", frame, 14)[0], 16
    elif linktype == 276:  # Linux cooked v2 (SLL2)
        ethertype, cursor = struct.unpack_from(">H", frame, 0)[0], 20
    elif linktype in (0, 108):  # BSD loopback / null
        family = struct.unpack_from("<I", frame, 0)[0]
        ethertype, cursor = (0x0800 if family == 2 else 0x86DD), 4
    elif linktype == 101:  # raw IP
        ethertype, cursor = (0x0800 if frame[0] >> 4 == 4 else 0x86DD), 0
    else:
        return None
    if ethertype == 0x0800:
        if len(frame) < cursor + 20 or frame[cursor + 9] != 17:
            return None
        if struct.unpack_from(">H", frame, cursor + 6)[0] & 0x3FFF:
            # A fragment. Feed datagrams fit one frame, but a mirrored (GENEVE) copy of a
            # full-size packet arrives as outer fragments: reassemble, then parse it whole.
            whole = _reassemble(frame[cursor:])
            return udp_payload(101, whole) if whole else None
        cursor += (frame[cursor] & 0x0F) * 4
    elif ethertype == 0x86DD:
        if len(frame) < cursor + 40 or frame[cursor + 6] != 17:
            return None
        cursor += 40
    else:
        return None
    if len(frame) < cursor + 8:
        return None
    port, length = struct.unpack_from(">HH", frame, cursor + 2)  # destination port, length
    payload = frame[cursor + 8:cursor + length]
    if port == GENEVE_PORT and len(payload) >= 8:
        # Mirrored traffic (spec §6.2): the collector archives the original GENEVE
        # frames; audit the inner packet. Header: ver/optlen, flags, protocol, VNI.
        options = (payload[0] & 0x3F) * 4
        protocol = struct.unpack_from(">H", payload, 2)[0]
        inner = payload[8 + options:]
        if protocol == 0x6558:  # transparent Ethernet bridging
            return udp_payload(1, inner)
        if protocol == 0x0800:
            return udp_payload(101, inner)
        return None
    return port, payload


def load_paths(manifest_path):
    """Map UDP port -> (channel id, 'A'|'B', kind) from the run manifest's channels.

    kind is 'LAB' for ALMD channels (sequence in the ALMD header) and 'NATIVE' for the
    CME MDP 3.0 incremental channels (sequence = the packet header's 4-byte MsgSeqNum).
    """
    manifest = json.loads(pathlib.Path(manifest_path).read_text())
    paths = {}
    for channel in manifest.get("channels", []):
        kind = "LAB" if str(channel.get("format", "LAB")).startswith("LAB") else "NATIVE"
        for name, key in (("A", "path_a"), ("B", "path_b")):
            endpoint = channel.get(key)
            if endpoint and endpoint.get("protocol", "").startswith("UDP"):
                paths[int(endpoint["port"])] = (int(channel["id"]), name, kind)
    if not paths:
        raise ValueError(f"{manifest_path}: no UDP A/B channel paths")
    return paths


def missing(sequences, first, last):
    """Sequences in [first, last] absent from the set."""
    return sorted(set(range(first, last + 1)) - sequences)


def ranges(values, limit=8):
    """Compress sorted integers to 'a-b' ranges for display."""
    out, start, prev = [], None, None
    for value in values:
        if start is None:
            start = prev = value
        elif value == prev + 1:
            prev = value
        else:
            out.append(f"{start}" if start == prev else f"{start}-{prev}")
            start = prev = value
    if start is not None:
        out.append(f"{start}" if start == prev else f"{start}-{prev}")
    return ", ".join(out[:limit]) + (f", … ({len(out) - limit} more ranges)" if len(out) > limit else "")


def audit(files, paths):
    seen = {}  # (channel, path) -> {"seqs": set, "packets", "dups", "ooo", "last", "epochs"}
    mismatched = 0
    for path in files:
        for linktype, frame in iter_frames(path):
            parsed = udp_payload(linktype, frame)
            if not parsed or parsed[0] not in paths:
                continue
            port, payload = parsed
            channel, path_name, kind = paths[port]
            if kind == "LAB":
                if len(payload) < ALMD_HEADER or payload[:4] != ALMD:
                    continue
                channel_id, epoch, sequence = struct.unpack_from("<IQQ", payload, 28)
                if channel_id != channel:
                    mismatched += 1
                    continue
            else:
                if len(payload) < 12:  # MDP 3.0 packet header: MsgSeqNum u32, SendingTime u64
                    continue
                sequence, epoch = struct.unpack_from("<I", payload, 0)[0], 0
            state = seen.setdefault((channel, path_name), {
                "seqs": set(), "packets": 0, "dups": 0, "ooo": 0, "last": None, "epochs": set()})
            state["packets"] += 1
            state["epochs"].add(epoch)
            if sequence in state["seqs"]:
                state["dups"] += 1
            elif state["last"] is not None and sequence < state["last"]:
                state["ooo"] += 1
            state["seqs"].add(sequence)
            state["last"] = max(sequence, state["last"] or 0)

    report = {"channels": [], "wrong_channel_packets": mismatched}
    for channel in sorted({c for c, _ in seen}):
        a = seen.get((channel, "A"), {"seqs": set(), "packets": 0, "dups": 0, "ooo": 0, "epochs": set()})
        b = seen.get((channel, "B"), {"seqs": set(), "packets": 0, "dups": 0, "ooo": 0, "epochs": set()})
        union = a["seqs"] | b["seqs"]
        first, last = min(union), max(union)
        # Compare both paths over the window both could have carried.
        miss_a, miss_b = set(missing(a["seqs"], first, last)), set(missing(b["seqs"], first, last))
        both = sorted(miss_a & miss_b)
        entry = {
            "channel": channel,
            "first_sequence": first,
            "last_sequence": last,
            "expected": last - first + 1,
            "both_path_gaps": len(both),
            "both_path_gap_ranges": ranges(both),
        }
        for name, state, miss in (("A", a, miss_a), ("B", b, miss_b)):
            entry[name] = {
                "packets": state["packets"],
                "unique": len(state["seqs"]),
                "duplicates": state["dups"],
                "out_of_order": state["ooo"],
                "missing": len(miss),
                "missing_only_here": len(miss - (miss_a & miss_b)),
                "epochs": sorted(state["epochs"]),
            }
        report["channels"].append(entry)
    return report


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("files", nargs="+", type=pathlib.Path)
    parser.add_argument("--manifest", required=True)
    parser.add_argument("--json", type=pathlib.Path, help="also write the report as JSON")
    parser.add_argument("--allow-both-path-gaps", action="store_true",
                        help="exit 0 even when a sequence is missing on both paths")
    args = parser.parse_args()
    try:
        report = audit(sorted(args.files), load_paths(args.manifest))
    except (OSError, ValueError, KeyError, struct.error) as error:
        print(f"capture_audit: {error}", file=sys.stderr)
        return 2
    if args.json:
        args.json.write_text(json.dumps(report, indent=2) + "\n")
    if not report["channels"]:
        print("capture_audit: no ALMD packets on the manifest's A/B ports", file=sys.stderr)
        return 2
    print(f"{'ch':>2} {'seq range':>17} {'path':>4} {'packets':>9} {'missing':>8} "
          f"{'only here':>9} {'dup':>5} {'ooo':>5}")
    worst = 0
    for entry in report["channels"]:
        span = f"{entry['first_sequence']}-{entry['last_sequence']}"
        for name in ("A", "B"):
            p = entry[name]
            print(f"{entry['channel']:>2} {span:>17} {name:>4} {p['packets']:>9} {p['missing']:>8} "
                  f"{p['missing_only_here']:>9} {p['duplicates']:>5} {p['out_of_order']:>5}")
        verdict = ("complete after A/B arbitration" if entry["both_path_gaps"] == 0 else
                   f"{entry['both_path_gaps']} sequences missing on BOTH paths: "
                   f"{entry['both_path_gap_ranges']}")
        print(f"   channel {entry['channel']}: {verdict}")
        worst = max(worst, entry["both_path_gaps"])
    if report["wrong_channel_packets"]:
        print(f"warning: {report['wrong_channel_packets']} ALMD packets carried another channel's id")
    return 0 if worst == 0 or args.allow_both_path_gaps else 1


if __name__ == "__main__":
    sys.exit(main())
