# atlas-marketlab — simulated CME exchange (spec §9)

Independent process. The engine sees it only through network protocols; it never reads simulator books, RNG state or hidden allocations.

## Scope checklist

- [x] §9.2 Event kernel, virtual mode: (time, ordinal) order, cancel/compact, causal parents, commit log, seeded RNG streams
- [x] §9.2 Event kernel, socket mode (`LiveKernel`): gateway frames, heartbeat ticks, disconnects, background steps and script events in one time/ordinal order, bounded batches between socket polls, late inputs clamped, timer lateness counted; `--journal` records applied inputs with credentials removed, `--replay` must reproduce every report and market-data byte
- [x] §9.2 Feed delay, jitter and loss settings change as ordered script events; every per-packet decision is in the truth file (they affect delivery only, so they are not replay inputs)
- [x] §9.2 Virtual runs without sockets or waiting (`--virtual MS`, `run_virtual`), with chosen input ties
- [x] §9.6 Gateway command queue: up to 4,096 frames wait per connection, then TCP pushes back; a forwarding hold delays frames in parallel; cancels are traced
- [x] §9.7 Trade IDs and logical event times
- [x] §9.1 Account admission: margin with no offsets, per-instrument position cap, account gross reference value, fee cap and cash, all from the manifest and catalog; contract starting positions
- [x] §9.1 Stress rows: limits in USD, coefficients in USD per native contract of net factor exposure, both signs; `--no-gross-cap` drops the provisional account gross cap for one run and is journaled
- [x] §9.2 PCG32 version 1 from the manifest streams (`background`, `a-faults`, `b-faults`), with derived substreams per instrument and channel
- [x] §9.3 Seeded background generator: factor groups with mean reversion and common/idiosyncratic shocks, add/cancel/marketable participants, 40-order target with cancel-then-replace, 8,192 resting cap, independent streams, action log; runs live at 1 ms steps with lateness stats
- [x] §9.3 Scenario loader (a simulator-owned format until the shared contracts admit scenario events; then it moves there) (`scenarios/marketlab/`): scripted place, cancel and trading-state events plus background settings, as kernel events
- [x] §9.3 Trading state per instrument: only OPEN instruments match, directly or as an implied source; published as `SecurityStatus` and in snapshots
- [x] §9.4 Direct single-instrument FIFO book (profile F): limit DAY/IOC, cancel, tick/lot/band validation
- [x] §9.4 SegmentEngine: multi-book transactional matching with N-leg and ratio implied routes (IN and OUT), indivisible bundles over several price levels, native depth 0, 1 or 2 (scenario `native_depth`, default 1), versioned source comparator, direct before implied at equal price, outward-rounded quotes with exact source economics; SP, SD, AQ, BF, CF, RATIO, EA, SA (up to 26 legs) and FS on the CL curve; direct leg allocation by catalog policy; checked against an independent exhaustive matcher (`tests/reference/implied.py`)
- [x] §9.4 Allocation stages: TOP (min 3 lots, cumulative cap 40), LMM entitlements with a one-lot minimum, FIFO share, pro-rata with lot and bundle quanta and min 2, threshold pro-rata, leveling, FIFO residual; profiles F/A/C/O/K/Q/S/T built from the catalog policies; TOP tracking; display quantity with hidden reserve and lost priority on refresh; on non-FIFO targets direct orders and non-overlapping implied slices share one pool; checked against independent Python references (`tests/reference/allocation.py`, `implied.py`)
- [x] §8.3 Side-effect trading on reopening (`LAB_REOPEN_V1`) and a reversed implied tie order as a sensitivity run
- [x] §9.4 With the v2 catalog: LMM stages in live runs (policy T on AB/PK, policy K on the FX calendars; makers 1 and 2 at 5% and 6%), and the O/Q pro-rata threshold of ten displayed lots
- [ ] §9.4 Options: the catalog's options are not admitted, so there is no activation (`INACTIVE -> WAITING -> ACTIVE`), cabinet exclusion, variable-tick rounding, quote protection, premium reservation or option LMM
- [ ] §9.4 GD strategies
- [ ] §9.4 FX triangle: `FX_LINK` and `FX_SPOT` are not admitted, so there are no spot notional quantities, inverted USD/CAD conversion, residual cancel or cent settlement rounding
- [x] §9.5 Native matching completeness: every quote examines every recipe, so there is no search cutoff to mistake for `NO_LIQUIDITY`; a universe above 16,384 recipes fails at startup with `SIMULATOR_CAPACITY_EXCEEDED`
- [x] §9.6 Segment gateway on the shared LAB v1 wire (`atlas::wire`): handshake with config/catalog hashes, sequencing with duplicate and integrity checks, credits, heartbeats, IOC orders, hashed economic groups with fees and spread legs, replay batches, `SNAPSHOT_REQUIRED`, publication fences, run-wide futures account with validated account snapshots (up to 1 MiB), `--trace` ATJR file with g0/g1/o0/o1/a0/a1/m0/m1 per order
- [x] §9.6 TCP transport (Boost.Asio): frame reassembly, ordered writes, one session per segment, heartbeat-timeout close; energy, equity and rates endpoints
- [x] §9.6 Forwarding hold and transport faults: disconnect, outage, delayed or lost reports, partial write
- [x] §9.6 Rates endpoint 3 with the four SR3 futures and their background market (one shared factor group): FIFO as the catalog says, algorithm A through a scenario's `matching`
- [x] §9.4 Rates strategies over SR3 legs quoted at another price scale: mixed-tick SP and BF inward (rounded outward, the buyer keeps the improvement) and outward; a middle leg implied from `MIXED_BF` fills and prints at the two adjacent ticks, and one implied from `MIXED_CALENDARS` keeps its exact price privately; AI inward only; AB and PK direct only. LAB readings: direct mixed-tick trades anchor on the legs' frozen settlements, and PK moves every leg equally from settlement, its own anchor being its quote there
- [x] §9.4 With the v2 catalog: a butterfly against two calendars keeps exact private leg prices and publishes three strategy prints, and a coarse-tick SP improves the source spread when its outright rounds outward
- [x] §9.6 FX endpoint 4 with the v2 catalog: FX futures and their calendars (policy K)
- [ ] §9.6 `CreateUDS` and `RFQ` (the gateway rejects both explicitly)
- [x] §9.7 Shared `ALMD` market data: definitions, status, trades and best-10 explicit depth and catalog-permitted implied depth per complete event, 1,200-byte datagrams, A/B UDP with per-path delay/jitter/loss; `ALRC` request/response snapshots cut at the last published event and valid under the shared schema
- [x] §9.7 CME MDP 3.0 packets, schema 1 version 13 (`CmePublisher`): security status 30, book 46, trade summary 48, snapshot 52, future and spread definitions 54 and 56 with `MatchAlgorithm`, rebuilt from the LAB packets of the same events. Byte layout in `cme-mdp3-v13.json`, derived from CME's schema by `tools/cme_layout.py`; `tools/test_cme_sbe.py` decodes the packets with it and rebuilds every book
- [x] §9.7 CME packets on live A/B UDP sockets with the v2 publisher bundle (`scenarios/catalog-contract-v2/publisher`): incremental, definition and snapshot streams, per-path faults, native-cut `ALRC` recovery and journal replay (`marketlab-native-live`)
- [ ] §9.7 CME electronic volume 37, option definitions 55, order counts, aggressor sides and order-level data; native streams exclude the fund and options
- [ ] Release qualification: the TSan suite has not run on native Linux x86-64 (`evidence/catalog-contract-v2/status.json`, `release_complete: false`)
- [x] §9.8 Fractional broker on endpoint 5 (`BrokerGateway`): own cash and shares, limit DAY orders in 0.001-share steps, partial fills at the quotes, working remainders reconsidered on every quote change, unsolicited reports with replay while the client is away, cancels, session end, reservations, minimum notional, cumulative fees and cent settlement, `BROKER` account snapshots. Synthetic fund (`FundMarket`): NAV from its dated holdings at live CL prices, accrual and expense, seeded premium, quotes and trades published on channel 1
- [x] §9.8 Fund record (holdings, NAV, as-of time) over WebSocket and REST, with a stale-holdings fault
- [x] §9.8 Fund stress rows through the futures behind the shares
- [x] §9.9 WebSocket stream and REST snapshot rebuilt only from published packets; PRECISE (every event with its cut) and CONFLATED (merged per interval, no identities) profiles, seeded delay and jitter; LAB JSON, because the shared contracts define no WS/REST payload
- [x] §9.10 Fault script (simulator format until the shared contracts admit events), run sealing with drained reports, shared-schema `RunResult` (`--result`) with artifact hashes and final cuts, restricted truth file (`--truth`)
- [x] §9.10 Readiness as the shared `Health` record (`GET /health/ready`); scripted trade busts and price corrections; duplicated reports
- [ ] §9.10 Capture failure (the collector's); automatic DAY session end; account snapshots above 1 MiB (about 1,000 orders)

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

The material catalog/scenario package uses the isolated `scenarios/catalog-contract-v2` corpus. See [the v2 implementation and migration guide](../docs/contracts/catalog-contract-v2-migration.md) for pinned checks, source-audit requirements, native stream identity, exact scenario binding and correction accounting. LAB wire formats remain version 1, and native engine consumption remains separate.
