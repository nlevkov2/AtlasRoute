# AtlasRoute

Low-latency C++ execution platform (implied liquidity, smart order routing) running against an independently implemented simulated CME Globex exchange. Full design: [docs/AtlasRoute_Engineering_Specification.md](docs/AtlasRoute_Engineering_Specification.md).

## Layout (spec §12.1)

| Dir | Contents | Owner |
|---|---|---|
| `marketlab/` | Simulated exchange: event kernel, matching, segment gateways, A/B feeds, broker, WS/REST (§9) | Richard |
| `core/`, `market_data/`, `implied/`, `execution/`, `api/`, `capture/`, `analysis/` | Engine, feeds, routing, API, evidence | other engineers |
| `scenarios/` | Immutable run manifests | shared |
| `tests/reference/` | Independent Python oracles | shared |

## Build

```bash
cmake -S . -B build && cmake --build build
```
