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
- [x] §9.6 Wire codec + segment gateway session logic: sequencing, credits, heartbeats, duplicates, replay, `SNAPSHOT_REQUIRED`
- [x] §9.6 TCP transport (Boost.Asio): frame reassembly, ordered writes, one session per segment, heartbeat-timeout close; equity + energy endpoints
- [ ] §9.6 Remaining two segments, ingress/OME timestamps, forwarding hold, fault injection
- [x] §9.7 LAB market-data channel: per-event direct MBP deltas + trade prints, channel and per-instrument sequences, events spanning packets, A/B UDP unicast with per-path delay/jitter/loss, TCP snapshot service with sequence cut
- [ ] §9.7 CME SBE native subset, disseminated implied MBP and display rules, publication fence
- [ ] §9.8 Fractional broker and synthetic futures fund (NAV + premium/discount)
- [ ] §9.9 WebSocket stream + REST snapshot with delay/conflation profiles
- [ ] §9.10 Run manifest, fault injection as kernel events, run sealing

Week 1 gate (§12.2): event kernel, gateway protocol, direct matcher.
