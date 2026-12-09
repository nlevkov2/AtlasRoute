# Capture tools

Packet capture and completeness checks for marketlab runs (spec §10.2, §13.3). They work the same
on a laptop, a lab server or a GCP VM.

| File | Purpose |
|---|---|
| `capture_audit.py` | Reads PCAPNG/PCAP directly (standard library only) and checks every `ALMD` market-data packet on the manifest's A/B ports. Per channel it reports packets, duplicates, out-of-order arrivals, and sequences missing on A only, on B only, or on both. Exits 1 if a sequence is missing on both paths |
| `run-native.sh` | One captured run without Docker: `dumpcap` first, the market once capture is writing, SIGINT to seal, then dumpcap drop counters, `capinfos`, CPU/RSS (`pidstat`), the A/B audit and a SHA-256 manifest |
| `scenarios/feed-loss.json` | Known-answer check for the audit: seeded loss on path A (channel 1), path B (channel 2) and both paths (channel 3, 4–8 s) |

```sh
# from a folder holding bin/atlas-marketlab and scenarios/ (as root, for dumpcap)
capture/run-native.sh --seconds 180
capture/run-native.sh --seconds 20 --scenario capture/scenarios/feed-loss.json   # exits 1 by design
python3 capture/capture_audit.py --manifest scenarios/shared/configuration-v1b.json runs/*/capture/*.pcapng
```

## Results, Dec 9 2026 (Ubuntu 24.04 x86-64 LXC, 4 vCPU, native binaries from the demo image)

| Run | Packets | Capture drops | Rate | Market CPU / RSS | A/B audit |
|---|---|---|---|---|---|
| Demo market, 181 s | 1,368,090 (452 MB, 5 ring files) | 0 | ~7,600/s, ~2.5 MB/s | 19.5% of one core, 11 MiB | All 4 channels complete; 342,020 sequences, none missing, duplicated or out of order |
| Feed-loss check, 20 s | 145,410 | 0 | ~7,400/s | 20.1%, 12 MiB | Ch 1: 3,325 missing on A only. Ch 2: 391 missing on B only. Ch 3: 132 A-only, 142 B-only, **11 on both** (expected ≈ 5% × 5% of the window). Exit 1, as designed |

`RunResult.packet_completeness` stays `UNKNOWN` because the simulator captures nothing itself. These
runs are the capture-side evidence, and they are host loopback captures, not GCP NSI mirroring.

## Caveat while no engine is running

Nothing binds the feed ports yet, so the kernel answers every datagram with an ICMP port-unreachable
that quotes the original UDP header. A plain `tshark -Y udp.dstport==…` therefore counts each packet
twice. `capture_audit.py` reads only real UDP datagrams; with tshark, add `!icmp`.
