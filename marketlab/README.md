# atlas-marketlab — simulated CME exchange (spec §9)

Independent process. The engine sees it only through network protocols; it never reads simulator books, RNG state or hidden allocations.

## Scope checklist

- [x] §9.2 Event kernel, virtual mode: (time, ordinal) order, cancel/compact, causal parents, commit log, seeded RNG streams
- [ ] §9.2 Event kernel, socket mode: wall-clock mapping, fair ingress draining, overdue-work tracking
- [x] §9.3 Seeded background generator: factor groups with mean reversion and common/idiosyncratic shocks, add/cancel/marketable participants, 40-order target with cancel-then-replace, 8,192 resting cap, independent streams, action log; runs live at 1 ms steps with lateness stats
- [ ] §9.3 Scenario loader, scripted cases, event-heap integration
- [x] §9.4 Direct single-instrument FIFO book (profile F): limit DAY/IOC, cancel, tick/lot/band validation
- [x] §9.4 SegmentEngine: multi-book transactional matching with first-generation unit-ratio implied routes (implied-in and implied-out), direct-before-implied at equal price, exact economic identity, segment-unique handles; CL 3-month curve + 2 calendar spreads
- [x] §9.4 Allocation stages: TOP (min 3 lots, cumulative cap 40), FIFO share, pro-rata with lot quanta and min 2, threshold pro-rata, leveling, FIFO residual; profiles F/A/C/O/K per instrument; TOP tracking; checked against an independent Python oracle (`tests/reference/allocation.py`)
- [ ] §9.4 LMM profiles T/S/Q, iceberg display quantity and refresh priority, higher-generation/ratio implied, SA/FS/AI/GD, options RFQ/UDS, FX
- [ ] §9.5 Native matching completeness (`SIMULATOR_CAPACITY_EXCEEDED`, never false `NO_LIQUIDITY`)
- [x] §9.6 Segment gateway on the shared LAB v1 wire (`atlas::wire`): handshake with config/catalog hashes, sequencing with duplicate and integrity checks, credits, heartbeats, IOC orders, hashed economic groups with fees and spread legs, replay batches, `SNAPSHOT_REQUIRED`, publication fences, run-wide futures account with validated account snapshots (up to 1 MiB), `--trace` ATJR file with g0/g1/o0/o1/a0/a1/m0/m1 per order
- [x] §9.6 TCP transport (Boost.Asio): frame reassembly, ordered writes, one session per segment, heartbeat-timeout close; equity + energy endpoints
- [ ] §9.6 Rates and FX endpoints, UDS/RFQ, forwarding hold, fault injection
- [x] §9.7 Shared `ALMD` market data: definitions, status, trades and best-10 explicit depth and catalog-permitted implied depth per complete event, 1,200-byte datagrams, A/B UDP with per-path delay/jitter/loss; `ALRC` request/response snapshots cut at the last published event and valid under the shared schema
- [ ] §9.7 CME SBE native subset
- [ ] §9.8 Fractional broker and synthetic futures fund (NAV + premium/discount)
- [ ] §9.9 WebSocket stream + REST snapshot with delay/conflation profiles
- [ ] §9.10 Run manifest, fault injection as kernel events, run sealing

Week 1 gate (§12.2): event kernel, gateway protocol, direct matcher.

## Real CME MDP 3.0 captures

The course page `https://vpn2.fintech.illinois.edu/pcaps/` (UIUC sign-in) has raw CME MDP 3.0 packet captures for 2025-02-01 to 2025-04-30, plus IEX DEEP and NASDAQ ITCH. Spec §6.3 assumed no genuine CME pcap was available, so these become the byte-level reference.

| Use | Owner | When |
|---|---|---|
| Conformance corpus for the native SBE decoder (packet/message headers, template IDs, nulls, events spanning packets) | Engineer A | now |
| Byte-structure reference for the simulator's CME SBE native-subset publication (§9.7) | marketlab | next, before the CME encoder |
| Real implied/spread MBP levels to compare with `SegmentEngine` implied prices | marketlab | with the CME encoder |
| Arrival rate, size and displacement inputs for the background generator (still declared LAB assumptions) | marketlab | week 3, via a small historical importer |
| Packet/message indexing pipeline before the GCP mirror exists | Engineer D | now |
| Realistic open-loop packet rates for qualification load (§9.3, §13.4) | all | week 4 |
| IEX/NASDAQ ETF quotes for fund premium/discount and broker fill behavior (§9.8) | marketlab | week 3, optional |

Rules (spec §6.3):
- Captures are observations, not fills: they never prove how a hypothetical AtlasRoute order would have filled. The synthetic corpus stays the acceptance baseline, and every test must pass without them.
- A historical snapshot may seed a scenario's opening book; it never refills liquidity mid-run after consumption.
- Keep files under `data/` (git-ignored, as are `*.pcap*` and `*.zst`). Never commit captures or the site's credentials. Record origin, retrieval time, date window, hashes and complete-file vs prefix status in an import manifest.

Inspect a capture: streams, A/B pairing, sequence gaps, SBE schema/version and template counts, peak rate.

```bash
python3 tools/mdp3_inspect.py data/cme/<file> --max-packets 1000000
```
