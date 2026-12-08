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
- [x] §9.4 Options, switched on per run (scenario `options`, `NativeOptions::options`): the 14 options and the eight pair shapes, SA and GD over them; tick bands with outward rounding by the exact quote's band; activation `INACTIVE -> WAITING -> ACTIVE -> INACTIVE` per strategy with the profile's wait and window, no extension, ended by any option of the group leaving OPEN; options-only LMM stages; quote protection (a maker's quotes are removed after the profile's count of implied executions or net position); GD quoted as the signed sum of its group averages, direct trades with later groups at their fair reference and the first solved, inside each leg's premium bounds (`tests/options_test.cpp`, `tests/segment_engine_test.cpp`)
- [x] §9.4 LAB readings for options: a cabinet-priced level is no implied source unless the cabinet price is the instrument's smallest tick (true for every catalog option, so the exclusion is exercised only in the engine test); activation deadlines apply with the first exchange event at or after them, not on their own timer; direct orders precede implied ones at an equal price, as the catalog policy says
- [x] §9.4 Options, added since: the premium an order pays at its limit (quote times the strategy's divisor, times the multiplier) is reserved from the cash check at admission; a strategy's activation state is carried in its public `SecurityStatus` and republished when it changes; a direct GD fill whose solved group premium leaves its legs' bounds is refused before anything matches; under v1 a fill debits the premium of each allocated option position as one cash settlement rounded to the cent; activation is in recovery snapshots too; the background market quotes the option outrights (fourth shock group, on the tick of the band their price is in); an implied aggregate of an option strategy is as old as its latest constituent and ranks ahead of a direct order at the same price that arrived later; a refreshed display slice takes a new arrival stamp; a bust returns the debited premium; background quotes stepped across a tick band go on the grid of the band they land in
- [ ] §9.4 Options still open: under v2 no premium is debited (fees-only ledger)
- [ ] §9.4 Options and the FX triangle under the v2 catalog: blocked by the v2 contract, not by the simulator. Native publication may not advertise template 55 or options (CME-02), the Spot+ fixtures stay unrelabelled, and the pinned fees-only futures ledger refuses settlement records (CMP-04), so `publisher_capabilities()` lists neither
- [x] §9.4 FX triangle, switched on per run (scenario `fx`, `NativeOptions::fx`): spot and link books for EUR/USD and USD/CAD beside the futures; each book is implied from the other two books of its pair (future = spot + link, spot = future - link, link = future - spot), one whole contract at a time, one hop only, so a displayed implied price is never a source; spot in base units, future and link in contracts; contracts round down and spot quantity rounds up to a whole unit; inverted USD/CAD prices at 1/price on the other side, rounded outward; spot fills report base and quote settlement amounts exact, rounded to the cent ties-to-even, with the signed residual; a resting spot remainder under 1,000 is cancelled; three spot and two future/link converted levels are displayed
- [x] §9.4 LAB readings for FX (the catalog lists no triangle recipe): spot quotes the pair's OTC convention, the link the futures-spot basis in that same convention (signed, tick 0.00001), and the future its contract's; an inverted pair's future is the inverse rate; the `TRIANGLE` definitions carry the policy and have no book; implied fills post under the triangle's implied allocation policy
- [x] §9.4 FX, added since: one contract is swept from several spot levels when none holds a whole one, priced at the exact average; the FX segment runs when a scenario sets `fx` (`fx-triangle.json`); tests cover the LAB feed (converted depth and trades in base units) and a bust; a spot reprice keeps the exact base amount and settles the quote amount at the new rate
- [ ] §9.4 FX still open: settlement amounts are reported but move no cash (the futures account holds one currency; multi-currency balances are assigned to Miguel)
- [x] §9.4 FX link-spread improvement and calendar-derived alternatives: when an implied future or spot rounds to its tick and the link at the rounded price is a whole link tick, the aggressor pays the rounded price and the link source takes the improvement (otherwise, as for most inverted rates, the aggressor pays the exact price); FX routes follow a future's compiled calendar routes, so a calendar-derived alternative comes first at an equal price. The v1 FX segment lists no FX calendar, so live v1 runs have none; the v2 6E/6C calendars feed it once FX moves to v2
- [x] §9.4 LAB spot fee: USD 1 per 100,000 base units, charged in proportion with cumulative cent rounding (catalog fee policy 3), so spot orders fit the normal fee cap
- [x] §9.5 Native matching completeness: every quote examines every recipe, so there is no search cutoff to mistake for `NO_LIQUIDITY`; a universe above 16,384 recipes fails at startup with `SIMULATOR_CAPACITY_EXCEEDED`
- [x] §9.6 Segment gateway on the shared LAB v1 wire (`atlas::wire`): handshake with config/catalog hashes, sequencing with duplicate and integrity checks, credits, heartbeats, IOC orders, hashed economic groups with fees and spread legs, replay batches, `SNAPSHOT_REQUIRED`, publication fences, run-wide futures account with validated account snapshots (up to 1 MiB), `--trace` ATJR file with g0/g1/o0/o1/a0/a1/m0/m1 per order
- [x] §9.6 TCP transport (Boost.Asio): frame reassembly, ordered writes, one session per segment, heartbeat-timeout close; energy, equity and rates endpoints
- [x] §9.6 Forwarding hold and transport faults: disconnect, outage, delayed or lost reports, partial write
- [x] §9.6 Rates endpoint 3 with the four SR3 futures and their background market (one shared factor group): FIFO as the catalog says, algorithm A through a scenario's `matching`
- [x] §9.4 Rates strategies over SR3 legs quoted at another price scale: mixed-tick SP and BF inward (rounded outward, the buyer keeps the improvement) and outward; a middle leg implied from `MIXED_BF` fills and prints at the two adjacent ticks, and one implied from `MIXED_CALENDARS` keeps its exact price privately; AI inward only; AB and PK direct only. LAB readings: direct mixed-tick trades anchor on the legs' frozen settlements, and PK moves every leg equally from settlement, its own anchor being its quote there
- [x] §9.4 With the v2 catalog: a butterfly against two calendars keeps exact private leg prices and publishes three strategy prints, and a coarse-tick SP improves the source spread when its outright rounds outward
- [x] §9.6 FX endpoint 4 with the v2 catalog: FX futures and their calendars (policy K)
- [x] §9.6 `RFQ` on the gateway and as a scenario event, answered with `RFQAcknowledgement`; `CreateUDS` resolves a recognized option shape over existing options to its listed definition, gives equivalent requests the first one's definition ID and starts the automatic RFQ in an OPEN group. Futures legs, nested legs and unlisted shapes are refused
- [ ] §9.6 `CreateUDS` for shapes the catalog does not list: outstanding requirement, deferred past the current milestone, which supports listed shapes only. It needs a shared-contract decision first. Orders, accounts, publishers and `wire::validate_order` resolve instruments in the hashed, immutable catalog that clients bind at `Connect`; a definition compiled at run time lives outside that hash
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
- [ ] §9.10 Capture failure (the collector's); automatic DAY session end; account snapshots above the 32 MiB ALRC aggregate (v2 runs: the admitted recovery bytes)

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

## Demo viewer

`atlas-marketlab-watch` plays a scripted market in virtual time and redraws the public books, built from the published packets only. Explicit and implied depth sit side by side, with the last trade per instrument and the recent events below. Each scripted event is a beat: its caption shows on top and the view pauses there (`--step` waits for Enter instead). `scenarios/marketlab/demo.json` runs the seeded background market with four beats: the FX books imply a spot offer, the FX triangle trades, a crude halt removes the implied calendar spreads, and a large buy sweeps the front month. Run it from the repository root:

```bash
build/mac/marketlab/atlas-marketlab-watch --scenario scenarios/marketlab/demo.json --filter CL:M01,CL:M02,LAB:SP:LAB,USD_CAD --step
```

`--pace MS` is the pause per frame, `--tick MS` the simulated time between frames, `--beat MS` the pause at a beat without `--step`, and `--filter` limits the instruments shown (comma-separated name fragments).
