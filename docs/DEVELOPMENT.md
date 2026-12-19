# Development reference

Toolchain, build, contract and simulator details. For what AtlasRoute is and how to run it, start with the [main README](../README.md). Commands here run from the repository root.

AtlasRoute is a simulated C++20 execution platform and independent exchange laboratory. The authoritative [engineering specification](AtlasRoute_Engineering_Specification.md) describes the eventual system. [Task 1A](specs/01a-core-foundations.md) supplies exact financial primitives, immutable definitions and configuration validation. It starts no trading services.

The proposed package baseline is `atlas-contracts/1.0.0`. This incremental **CONTRACT_ONLY** subset is identified by its exact source and artifact hashes, not by an assumption that all future Task 1B boundaries already exist. See the [release record](contracts/task1a-release.md) for actual results and pending review/qualification.

## Provision the fixed Linux environment

Authoritative target: Ubuntu 24.04, Linux x86-64, Clang/LLD/clang-format 18.1.8, CMake 3.30.5, Ninja 1.12.1, Python 3.12.7, Boost 1.86.0 and nlohmann/json 3.11.3. Python schema tools and every transitive runtime package are hash locked. Bootstrap requires Python 3.11+ and curl on the host; no Python packages are needed there.

```sh
python3 tools/bootstrap
python3 tools/bootstrap_os
docker pull --platform linux/amd64 ubuntu@sha256:562111b88caa79c71391c0c4d3c2114a7d5c35915c20561fd893cb1e07929e6b
docker build --platform linux/amd64 --network=none -f dev/Dockerfile -t atlasroute-task1a:local .
docker run --rm -it --platform linux/amd64 --network=none -v "$PWD:/workspace" atlasroute-task1a:local bash
```

Downloads occur only in the two explicit bootstrap commands and the base-image pull. Archive length/hash mismatches fail; an existing corrupt cache is never silently replaced. `--verify-only` performs no downloads. `--cache-dir PATH` allows a separately empty cache for clean-provisioning verification. Exact archive/source URLs, licenses and dependency relationships live in [dependencies.lock.json](../dependencies.lock.json) and [the OS package lock](../dev/os-packages.lock.json). The latter also pins the legacy `libtinfo5` dependency needed by the upstream Clang binary; no incompatible ABI symlink is used. The image records its installed package list and compiler/linker identity under `/opt/atlas`.

The image requires Docker BuildKit (enabled explicitly in CI). It mounts verified
archives read-only during installation, installs the needed LLVM tools and complete
Clang runtime resources, and retains all Boost headers. Full original archives,
including source-audit inputs, remain in the verified host cache. See the
[CI storage investigation](contracts/task1a-ci-storage.md) for disk budgets,
diagnostics and validation results.

Inside the provisioned container:

```sh
cmake --preset linux-debug
cmake --build --preset linux-debug
ctest --preset linux-debug
cmake --build build/linux-debug --target format-check
ATLAS_BUILD="$PWD/build/linux-debug" ATLAS_CXX=/opt/atlas/llvm/bin/clang++ python3.12 -m unittest discover -s tests/reference -v
python3.12 tools/check_contracts --build build/linux-debug
build/linux-debug/atlas-contract-probe scenarios/foundations/bundle.json
```

Matching configure/build/test presets exist for `linux-release`, `linux-asan-ubsan`, `linux-tsan` and `linux-fuzz`. ASan/UBSan and TSan use separate binaries. Fuzz smoke uses `python3.12 tools/fuzz_smoke.py --build build/linux-fuzz`; the default is 60 seconds per parser with seed 173. Native Linux x86-64 CI is authoritative. No network, exchange credentials or cloud account is needed after provisioning.

On Apple Silicon, Docker may use Rosetta for Linux x86-64. The observed libuv child-wait problem can stall CTest after a test process has already exited ([upstream report](https://github.com/libuv/libuv/issues/4279)). For local diagnosis, `python3.12 tools/ctest_emulated.py --preset linux-debug --timeout 900` sends periodic SIGCHLD and brief STOP/CONT to wake the wait while preserving every test and its actual exit status. This is recorded separately from native Linux CI qualification. Optional native macOS/ARM builds require explicitly supplying the pinned header directories and `-DATLAS_ALLOW_UNPINNED=ON`; they do not satisfy the authoritative gate.

## Public dependencies

| Target | Contents | Dependencies |
|---|---|---|
| `atlas::types` | Exact arithmetic, units, IDs/epochs, bounded vectors, tick rounding | C++ standard library; explicitly checked `__int128` compiler extension |
| `atlas::contracts` | Immutable instruments, policies, recipes, evidence and profiles; static economic validation | `atlas::types` |
| `atlas::config` | Bounded strict JSON loading, exact-byte SHA-256, trusted schemas, immutable bundles/topology | `atlas::contracts`; private nlohmann/json headers |

Public includes use `<atlas/core/...>`. Every header is compiled in its own translation unit. Three independent [consumer programs](../tests/contracts) load the same bundle without engine/simulator implementation dependencies. `atlas::wire`, `atlas::queues`, operational messages and OpenAPI are Task 1B deliverables and have no dummy success targets here. The `marketlab` simulator is a downstream consumer of these libraries.

The master module layout reserves `implied/`, `execution/`, `api/`, `capture/` and `analysis/` for their owning workstreams; `market_data/` and `protocol/` are now populated by the market-data receiver below. Empty directories need no placeholder libraries. Ownership, contracts, numeric limits and future barriers are documented in [docs/contracts](contracts/ownership.md).

## Fixture identity and review

`scenarios/foundations/bundle.json` is a complete contract-only bundle, with 84 LAB definitions, seven literal profiles, 26 declarative recipes, a 26-leg strip, all required quote-policy categories, fund holdings/scenarios and worked financial examples. It is not a partially valid trading-run manifest. The full run-manifest shape is defined now, but missing 1B artifacts fail explicitly and operational binding validation cannot claim readiness before 1B exists.

`python3 tools/generate_foundations.py` deliberately regenerates fixture bytes and their identities. Use `--revision REVISION` when authoring inside the image without Git. Review the generated diff; regeneration is never part of configure/build/test. The generator records a source-content identity and build-recipe identity; actual compiled binary hashes are recorded separately in release evidence.

Every immutable file is hashed exactly as supplied. The bundle root hashes compact sorted JSON entries `{length,path,sha256}`, ordered by UTF-8 path bytes. Lengths are strings. The descriptor is the root-output/index carrier and is excluded from its own file list; all behavior-bearing metadata lives in the indexed configuration/catalog files. There are no mutable seals in this bundle. Whitespace changes a file/config hash. The `--semantic` probe separately demonstrates schema-known decimal normalization with original semantic headers preserved; the actual operational command schemas/idempotency reducer belong to Task 1B and later runtime work.

## Task 1B shared contracts

The Task 1B implementation adds `atlas::operational`, `atlas::wire`, `atlas::queues` and `atlas::trace` while retaining the standalone Task 1A dependency boundary. See [the handoff](contracts/task1b-release.md) and [protocol/developer commands](contracts/task1b-protocol.md).

`tools/check_contracts --build build/linux-debug --subset all` checks both implemented subsets. The non-sending `atlas-contract-probe --shared scenarios/shared/bundle.json` validates the complete immutable operational bundle. Three CTest consumers exchange owned native-order/economic-report fixture artifacts. `atlas-trace-export` and `tools/shared/export_fixture_bundle.py` supply verified binary-prefix and six-dataset JSONL examples. All output remains `CONTRACT_ONLY`; native layouts and trading services are not promoted to readiness.

## Market-data receiver (`market_data/`)

The engine-side native receiver (spec §10) builds as part of the project and links `atlas::trace`. It binds CME MDP 3.0 multicast A and B paths, decodes the six pinned templates with exact integer arithmetic, arbitrates both physical paths, maintains market-by-price books, recovers coverage from an ALRC server, and records an ATJR version-two journal that replays exactly with sockets disabled. Its engine receiver state is independent of the simulator's matching state: no receiver header includes a simulator header and no receiver target links a simulator target.

It is implemented and tested but **not receiver-ready, and it never enables engine trading**. The committed source binds native recovery mode V1, so full-channel recovery installation stays blocked and the runner reports that reason rather than readiness. Scope, usage, status and the outstanding cross-workstream release gates: [market_data/README.md](../market_data/README.md). Per-capability evidence and what remains unverified: [evidence/market-data-receiver/README.md](../evidence/market-data-receiver/README.md).

## Exchange simulator (`marketlab/`)

The simulated exchange (spec §9) builds as part of the project and links `atlas::wire`. Scope and status: [marketlab/README.md](../marketlab/README.md).

Unofficial native macOS build (the pinned Linux presets stay authoritative). Unpack the locked Boost and JSON archives to `.cache/toolchain/{boost,json}` first:

```sh
cmake -S . -B build/mac -DATLAS_ALLOW_UNPINNED=ON -DATLAS_TOOLCHAIN="$PWD/.cache/toolchain" -DCMAKE_BUILD_TYPE=Debug -DATLAS_SANITIZER=address
cmake --build build/mac -j
ctest --test-dir build/mac -R marketlab
build/mac/marketlab/atlas-marketlab
```

Addresses and ports come from the run manifest (`scenarios/shared/configuration-v1b.json`); `--port-offset N` shifts all of them. `--scenario FILE` runs a [scripted market](../scenarios/marketlab/README.md); `--journal FILE` records a run and `--replay FILE` checks that it reproduces exactly.

| Endpoint | Orders (TCP) | Market data A / B (UDP) | Recovery (TCP) |
|---|---|---|---|
| 1 energy | 10001 | 12003 / 12004 | 12005 |
| 2 equity | 10002 | 12006 / 12007 | 12008 |
| 3 rates (SR3 futures and strategies) | 10003 | 12009 / 12010 | 12011 |
| 5 fund broker | 10005 | on channel 1 | on channel 1 |

Public WebSocket stream: 14000. REST: `GET /v1/market/snapshot`, `GET /v1/fund` and `GET /health/ready` on 14001. `--virtual MS` runs the market in simulated time without sockets. The first SIGINT or SIGTERM seals the run; `--result FILE` then writes the shared `RunResult`, and `--truth FILE` keeps hidden simulator truth, which must never reach the engine.

The isolated catalog contract v2 implementation, migration commands, readiness boundaries and evidence are documented in [catalog-contract-v2-migration.md](contracts/catalog-contract-v2-migration.md). Check `evidence/catalog-contract-v2/status.json` for the current acceptance decision; catalog admission alone does not qualify the publisher release.
