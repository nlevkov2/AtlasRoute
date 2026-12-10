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

- Mirrored frames larger than about 1,450 bytes (full-size TCP segments) arrive at the collector
  as outer IP fragments; the audit checks the market-data feeds, which fit.
- One scenario at a time: the bundle ports are fixed.
