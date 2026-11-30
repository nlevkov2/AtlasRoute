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
