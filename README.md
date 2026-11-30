# AtlasRoute

Low-latency C++ execution platform (implied liquidity, smart order routing) running against an independently implemented simulated CME Globex exchange. Full design: [docs/AtlasRoute_Engineering_Specification.md](docs/AtlasRoute_Engineering_Specification.md).

## Layout (spec §12.1)

| Dir | Contents | Owner |
|---|---|---|
| `marketlab/` | Simulated exchange: event kernel, matching, segment gateways, A/B feeds, broker, WS/REST (§9) | Richard |
| `core/`, `market_data/`, `implied/`, `execution/`, `api/`, `capture/`, `analysis/` | Engine, feeds, routing, API, evidence | other engineers |
| `scenarios/` | Immutable run manifests | shared |
| `tests/reference/` | Independent Python oracles | shared |

## Build and test

Needs CMake ≥ 3.20 and Boost ≥ 1.80 (`brew install boost cmake`).

```bash
cmake -S . -B build -DATLAS_SANITIZE=ON && cmake --build build -j && ctest --test-dir build
```

Run the simulator (equity segment on 9101, energy on 9102, live background market; `--seed N`, `--no-background`):

```bash
./build/atlas-marketlab
```

| Port | What |
|---|---|
| TCP 9101 / 9102 | Order entry: equity (ES 1001) / energy (CL1-3 2001-2003, spreads CL1-2 2101, CL2-3 2102) |
| UDP 9211 + 9212 / 9221 + 9222 | Market data A + B: equity / energy LAB channels (sent to `--md-host`) |
| TCP 9311 / 9321 | Snapshot: equity / energy (one snapshot per connection) |

Market-data packet layout: `marketlab/include/marketlab/md_protocol.hpp`.
