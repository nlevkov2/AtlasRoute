# Three-host lab: engine / exchange / collector

The spec's GCP layout (§6.2), on any three Ubuntu 24.04 x86-64 hosts reachable over SSH as root:
home servers now, GCP VMs later. The real `atlas-engine` trades against the real `atlas-marketlab`
over the network, and the collector records the mirrored traffic between them.

| Host | Runs |
|---|---|
| EXEC | `atlas-engine` (receiver, ticker plant, core, ledger, gateway client, planner) and the scenario driver |
| MARKET | `atlas-marketlab`, started from EXEC over SSH |
| COLLECTOR | `dumpcap` on the GENEVE mirror of EXEC↔MARKET traffic, then the A/B completeness audit |

```sh
cp hosts.env.example hosts.env      # set EXEC_HOST, MARKET_HOST, COLLECTOR_HOST
./lab.sh all two-segment denomination twap-nes   # setup, build, bundles, deploy, mirror, run
./lab.sh run first-trade                          # later runs
./lab.sh status | mirror-down
```

Results land in `runs/<time>-<scenario>/` (git-ignored): the scenario's own checks from
`run_demo.py`, the engine run directory, the collector's capture summary and `audit.json`.

## How it works

- **Toolchain.** `setup` installs the pinned toolchain on EXEC with the team's own
  `dev/install-toolchain.sh`, natively (no Docker; Docker inside LXC cannot restore the archive
  owners). `build` compiles the Release `atlas-engine` and `atlas-marketlab` there.
- **Addresses.** Every committed bundle binds all endpoints to `127.0.0.1`.
  `make_lab_bundle.py` writes a separate copy under `bundles/` with real addresses and re-derives
  every dependent hash using `scenarios/engine-demo/make_bundles.py`'s own helpers:
  - UDP feed destinations and `external_api` → EXEC (the receiver binds them);
  - order gateways, recovery, REST and WebSocket → MARKET (marketlab listens);
  - the receiver's datagram allowlist → MARKET.

  With `127.0.0.1` for both hosts it reproduces the committed bundles byte for byte. No committed
  file is modified.
- **Running.** `run_3host.py` runs the team's `scenarios/engine-demo/run_demo.py` unchanged,
  except that the `atlas-marketlab` it starts runs on MARKET over SSH (`remote-marketlab.sh`
  turns the driver's stop into SIGINT, so the run seals normally). The journal and result are
  copied back before the checks.
- **Mirroring.** `mirror-up` adds a GENEVE device on EXEC and `tc` mirred filters that copy
  every packet to and from MARKET, in both directions, to COLLECTOR, which archives the original
  GENEVE frames. This is the home equivalent of GCP Network Security Integration mirroring. It is
  not NSI, so label it as lab mirroring in any report.

## Limits

- Mirrored frames larger than about 1,450 bytes arrive at the collector as outer IP fragments.
  The capture filter keeps the non-first fragments (they carry no UDP header) and
  `capture_audit.py` reassembles them before unwrapping GENEVE.
- One scenario at a time: the bundle ports are fixed.

## Results, Dec 12 2026, checkpoint cab2a78 (home lab: three Proxmox LXC hosts, Ubuntu 24.04 x86-64, 4 vCPU, 9 GB each)

Build: `engine/demo-baseline` `5c64022` (checkpoint `cab2a78`: Richard's `marketlab/v2-recovery`,
PR #7 and PR #8 merged), Release, pinned Clang 18.1.8, built natively on EXEC. All 18 acceptance
scenarios ran in one pass. Every check is `run_demo.py`'s own (`checks.json`), including the
core-journal replay through `atlas-engine --replay`.

| Scenario | run_demo checks | Journal replay | Collector capture (mirrored) | A/B audit |
|---|---|---|---|---|
| first-trade | 48/48 | VERIFIED | 800, 0 dropped | 7/7 |
| first-trade-t0 | 48/48 | VERIFIED | 711, 0 dropped | 7/7 |
| two-segment | 59/59 | VERIFIED | 823, 0 dropped | 7/7 |
| denomination | 66/66 | VERIFIED | 831, 0 dropped | 7/7 |
| equity-route | 32/32 | VERIFIED | 869, 0 dropped | 6/7: channel 103 sequence 5 missing on both paths, as scheduled (see below) |
| deep-depth1 | 47/47 | VERIFIED | 2,417, 0 dropped | 7/7 |
| deep-depth2 | 48/48 | VERIFIED | 831, 0 dropped | 7/7 |
| twap-cl | 55/55 | VERIFIED | 1,119, 0 dropped | 7/7 |
| twap-nes | 55/55 | VERIFIED | 1,121, 0 dropped | 7/7 |
| vwap-cl | 55/55 | VERIFIED | 1,125, 0 dropped | 7/7 |
| vwap-nes | 55/55 | VERIFIED | 1,123, 0 dropped | 7/7 |
| refusal | 51/51 | VERIFIED | 1,119, 0 dropped | 7/7 |
| fence-uncovered | 60/60 | VERIFIED | 1,453, 0 dropped | 7/7 |
| fence-missing | 59/59 | VERIFIED | 1,666, 0 dropped | 7/7 |
| late-group | 62/62 | VERIFIED | 1,728, 0 dropped | 7/7 |
| late-group-within | 64/64 | VERIFIED | 1,745, 0 dropped | 7/7 |
| gap-unrecovered | 61/61 | VERIFIED | 3,118, 0 dropped | 7/7 |
| gap-post-running | 77/77 | VERIFIED | 2,217, 0 dropped | 7/7 |
| **Total** | **1002/1002** | 18/18 | 0 dropped | |

- **Same result as the single-host acceptance.** Each scenario's check count equals
  `evidence/engine-demo/release-cab2a78/summary.json` (18/18, 1002 checks). The engine projection's
  economics (orders, fills, wallets, parents, finance revision, account fence) are identical to the
  checkpoint's evidence in all 18 scenarios. What differs is timing: clock values, the core sequence
  count in two-segment and denomination, denomination's planner decision count (1 here, 2 locally),
  and gap-unrecovered's book withdrawal cause (`AUX_FRESHNESS` here, `DEFINITION_STARTUP_BOUND`
  locally). The `e36ab05` lab run showed the same differences. The earlier checkpoints `f73fce9`
  and `e36ab05` also gave 18/18 and 1002/1002 here.
- **Everything connected.** A separate gap-post-running run (77/77, replay VERIFIED, 2,229 packets,
  0 dropped) also ran `dashboard/server.py` on EXEC with `--run-dir` on the live run and
  `--capture-audit` on the collector's audit. Its `/v1/events` stream delivered all 132 engine
  events as they were exported, over the run's 20.9 s, from `run.start` to `run.stop`.
- **equity-route gap is planned.** The `publisher` bundle's scenario drops channel 103's incremental
  feed on path A (0.2–0.4 s), on path B (0.4–0.6 s) and on both (0.6–0.8 s). The audit reports exactly
  that: one sequence missing on A only, one on B only, and sequence 5 on both. A single-host loopback
  capture of the same scenario gives the same result.
- **The exchange really ran on MARKET.** The market host holds the marketlab journal and result for
  all 18 runs, and its marketlab binary is byte-identical to the EXEC build. In the collector's
  capture (late-group run, `f73fce9` pass) the inner packets are 692 feed datagrams
  MARKET → EXEC, 211 TCP segments engine → exchange and 256 exchange → engine.
