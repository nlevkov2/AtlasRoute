# AtlasRoute

AtlasRoute is a futures execution engine written in C++20. You give it an instruction like "buy 10 lots of crude over the next 8 seconds" or "get 127 units of S&P 500 exposure," and it works out which contracts to trade, at what price, and when.

The price on the screen isn't always the best one you can get. AtlasRoute looks for cheaper ways to reach the same position, either by trading through spreads (implied liquidity) or by mixing different contract sizes.

We also built the exchange it trades against. `atlas-marketlab` is a separate program that publishes market data in CME's MDP 3.0 format and takes orders over TCP. The engine can only see it over the network. The market is synthetic and no real money is involved.

IE 421, Fall 2026, Group 18, University of Illinois Urbana-Champaign. **The full write-up is in the [final report](FINAL_REPORT.md).**

![How the engine, exchange and recorder connect](docs/images/architecture.svg)

## Contents

- [Results](#results)
- [Try it in one minute](#try-it-in-one-minute)
- [What it does](#what-it-does)
- [How it works](#how-it-works)
- [Running the full system](#running-the-full-system)
- [Building and testing](#building-and-testing)
- [Repository layout](#repository-layout)
- [Documentation](#documentation)
- [Limitations](#limitations)
- [Team](#team)

## Results

We ran the same 18 scenarios in three environments. Each scenario starts the real engine and the real exchange, trades over the network, and compares the outcome with values worked out by hand ahead of time.

| Environment | Scenarios | Checks | Replays verified | Packets dropped by the capture |
|---|---|---|---|---|
| Single machine (reference) | 18/18 | 1,002/1,002 | 18/18 | Not captured |
| Three local servers | 18/18 | 1,002/1,002 | 18/18 | 0 |
| Google Cloud (run 1) | 18/18 | 1,002/1,002 | 18/18 | 0 |
| Google Cloud (run 2) | 18/18 | 1,002/1,002 | 18/18 | 0 |

The orders, fills, fees and final balances on Google Cloud matched the single-machine reference both times. The saved reference runs are in [`evidence/engine-demo/release-cab2a78`](evidence/engine-demo/release-cab2a78), and the per-scenario tables are in the [local server](deploy/lab/README.md) and [Google Cloud](deploy/gcp/README.md) guides.

## Try it in one minute

You can look through all 18 saved runs without building anything. The dashboard only needs Python 3.12 or newer:

```sh
python3 dashboard/server.py --evidence-dir evidence/engine-demo/release-cab2a78
```

Open <http://localhost:8088> and pick a scenario from the menu. **Load Snapshot** shows the finished run, and **Stream SSE** plays its events back.

![The dashboard showing the 127-unit S&P 500 order](docs/images/dashboard.png)

Good ones to start with:

| Scenario | What to look for |
|---|---|
| `deep-depth2` | 2 crude filled at $70.00 while the screen shows $70.40 |
| `denomination` | The contract mixes the planner compared for 127 units of S&P 500 |
| `twap-cl`, `vwap-cl` | 10 lots released in pieces over 8 seconds |
| `late-group` | A fill the engine can't account for, and the account locking |
| `gap-post-running` | A market data gap that stops trading in one market |

## What it does

### Finds prices the feed doesn't show

In our crude scenario, one first-month contract is offered at $70.40. Three other offers are on the book at the same time:

| Instrument | What you get | Offer |
|---|---|---|
| Ratio spread | Buy 2 of month 1, sell 1 of month 2 | $70.10 |
| Calendar spread | Buy 1 of month 2, sell 1 of month 3 | $0.20 |
| Third month | Buy 1 of month 3 | $69.70 |

Buy all three and months 2 and 3 cancel out. That leaves 2 first-month contracts for $140.00, or **$70.00 each**. The exchange can match an order at that price, but it only publishes first-level implied prices, so it never shows up in the feed. The engine works it out from the books it receives.

### Picks the cheapest mix of contract sizes

S&P 500 futures come in different sizes. We count ES as 100 units, MES as 10 and NES as 1. For a target of 127 units, the planner compares the combinations on the book by price and fees:

| Mix | Cost |
|---|---|
| **1 ES + 2 MES + 7 NES** | **$26.75** |
| 1 ES + 1 MES + 17 NES | $37.00 |

### Spreads orders over time

Orders can go out immediately, with TWAP, or with VWAP using a fixed volume profile. For 10 lots over 8 seconds, TWAP releases 2, 3, 2, 3 and VWAP releases 1, 2, 4, 3.

### Stops when something is wrong

- It doesn't trade until every feed, order session and log writer is healthy.
- If a feed has a gap it can't repair, it stops that market and keeps the others running.
- If a fill arrives that it can't account for, it locks the account and refuses new orders.
- If an order would break a cash, margin or exposure limit, it refuses the order before sending it.

### Can be replayed

Every input is written to a journal. Replaying the journal has to produce the same decisions and the same final state. The exchange can be replayed too, and its output has to match byte for byte.

## How it works

1. **Receive:** the receiver takes market data on two copies of each feed (A and B), so one lost packet doesn't matter, and rebuilds the order books.
2. **Price:** the ticker plant works out direct and implied prices from those books.
3. **Schedule:** the core decides how much of the order to release now.
4. **Plan:** the planner picks the contracts and routes.
5. **Check:** the ledger checks cash, margin, fees and limits, and reserves the money. All amounts are exact integers, never floating point.
6. **Send:** the gateway sends orders over TCP, and fills update the positions.
7. **Confirm:** the engine waits to see the trade in the public feed before counting on that liquidity again.

The three-server setup puts the engine, the exchange and a packet recorder on separate machines. The recorder gets a copy of the traffic between the other two. After each run, [`capture_audit.py`](deploy/capture/capture_audit.py) reads the capture and checks that every market data packet arrived on at least one feed. It doesn't use the engine's logs.

| Component | Folder | What it does |
|---|---|---|
| Market data receiver | [`market_data/`](market_data/README.md) | Decodes the feeds, combines A and B, rebuilds books |
| Ticker plant | [`implied/`](implied/README.md) | Direct and implied prices |
| Planner | [`planner/`](planner/README.md) | Compares contract mixes |
| Core and order gateway | [`execution/`](execution/README.md) | Order lifecycle, schedules, sessions with the exchange |
| Engine program | [`engine/`](engine/README.md) | Puts the parts together as `atlas-engine` |
| Simulated exchange | [`marketlab/`](marketlab/README.md) | Matching, implied orders, market data, faults |
| Dashboard | [`dashboard/`](dashboard) | Live and saved runs in the browser |
| Analytics | [`analysis/`](analysis/README.md) | Exported data to Parquet, DuckDB and an HTML report |

## Running the full system

### On one machine

This needs Docker. The engine and exchange are built with a pinned Linux toolchain, so the first setup downloads about 1.3 GB and takes a while.

```sh
# One-time setup, from the repository root
python3 tools/bootstrap
python3 tools/bootstrap_os
docker build --platform linux/amd64 --network=none -f dev/Dockerfile -t atlasroute-task1a:local .

# Open a shell in the build container
docker run --rm -it --platform linux/amd64 --network=none \
  -v "$PWD:/workspace" -w /workspace atlasroute-task1a:local bash
```

Then, inside the container:

```sh
cmake --preset linux-release
ninja -C build/linux-release -j2 atlas-engine atlas-marketlab

python3.12 scenarios/engine-demo/run_demo.py \
  --build build/linux-release --run-dir build/demo-runs/first-trade --scenario first-trade
```

It prints `PASS` or `FAIL` for every check. The [runbook](docs/demo/RUNBOOK.md) covers all 18 scenarios and what each one should produce.

To run only the exchange with packet capture, use the [local demo stack](deploy/demo/README.md) (`deploy/demo/demo.sh`).

### On three of your own servers

You need three Ubuntu 24.04 x86-64 machines you can reach over SSH as root.

```sh
cd deploy/lab
cp hosts.env.example hosts.env        # fill in the three addresses
./lab.sh all first-trade denomination # set up, build, deploy, mirror, run
./lab.sh run twap-cl                  # run more scenarios later
```

Details are in [`deploy/lab/README.md`](deploy/lab/README.md).

### On Google Cloud

You need a project with billing enabled. **This creates servers that cost money until you run `down`.** One full session cost us about $1.

```sh
deploy/gcp/gcp.sh preflight      # check account, quota and files
deploy/gcp/gcp.sh up             # network, firewall, three servers
deploy/gcp/gcp.sh mirror-up      # packet mirroring
deploy/gcp/gcp.sh mirror-check   # confirm the recorder sees the traffic
deploy/gcp/gcp.sh lab            # build and deploy
deploy/gcp/gcp.sh dashboard      # optional, http://localhost:8090
deploy/gcp/gcp.sh run            # all 18 scenarios
deploy/gcp/gcp.sh verify         # compare with the reference results
deploy/gcp/gcp.sh down           # delete everything
```

Details are in [`deploy/gcp/README.md`](deploy/gcp/README.md).

### Sending your own orders

The engine reads one command per line and answers each with one line of JSON:

```text
connect
wait-ready 30
submit my-order BUY LAB:CL:M03 10 twap 8
wait-terminal my-order 30
status
stop
```

The full command list is in [`engine/README.md`](engine/README.md).

## Building and testing

Inside the build container:

```sh
cmake --preset linux-debug
cmake --build --preset linux-debug
ctest --preset linux-debug
```

There are also presets for `linux-release`, `linux-asan-ubsan`, `linux-tsan` and `linux-fuzz`. On Apple Silicon, use `python3.12 tools/ctest_emulated.py --preset linux-debug --timeout 900` in place of `ctest`.

Compiler versions, pinned dependencies, the unofficial macOS build, and the exchange's ports and options are in the [development reference](docs/DEVELOPMENT.md).

## Repository layout

| Folder | Contents |
|---|---|
| `engine/`, `engine_io/`, `execution/`, `planner/`, `implied/`, `market_data/` | The execution engine |
| `marketlab/` | The simulated exchange |
| `core/`, `contracts/`, `protocol/` | Types and message formats both sides share |
| `dashboard/`, `analysis/` | Dashboard and analytics |
| `deploy/` | Docker, packet capture, local server and Google Cloud deployment |
| `scenarios/` | Test scenarios and their expected results |
| `evidence/` | Saved results from past runs |
| `tests/`, `tools/`, `cmake/`, `dev/` | Tests, checkers and the build toolchain |
| `docs/` | Specification, design documents and images |
| `FINAL_REPORT.md` | Final report |

## Documentation

| Document | What it covers |
|---|---|
| [Final report](FINAL_REPORT.md) | What we built, results, lessons learned, contributions |
| [Runbook](docs/demo/RUNBOOK.md) | Running every scenario and its expected result |
| [Engineering specification](docs/AtlasRoute_Engineering_Specification.md) | The full design, including parts we didn't build |
| [Development reference](docs/DEVELOPMENT.md) | Toolchain, build and contract details |
| [Packet capture](deploy/capture/README.md) | Capturing a run and checking it |

## Limitations

- It has never connected to a real exchange.
- If the engine stops, it can't resume. Each run starts fresh.
- VWAP uses a fixed profile and doesn't adapt during the day.
- The engine takes text commands. The API adapter isn't connected to it yet.
- Fractional ETF shares, options and multiple currencies are in the specification but not in the engine demo.
- We focused on correct results and haven't tuned the engine for low latency.

## Team

| Name | Area |
|---|---|
| [Nate Levkov](https://github.com/nlevkov2) | Specification, execution engine, integration |
| [Richard Zou](https://github.com/Richard-Zouzzz) | Simulated exchange |
| [Miguel Gil](https://github.com/miguelg9) | API adapter, dashboard, analytics |
| [Aryan Singh](https://aryansingh.cc) | Deployment, integration, packet capture, Google Cloud |

We used AI coding assistants, mainly Claude Code, during development.
