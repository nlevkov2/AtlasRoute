# Task 1A implementation and handoff

Implementation is present on `task1a`, with changes unstaged and uncommitted. The released development scope is **CONTRACT_ONLY**, under the proposed `atlas-contracts/1.0.0` baseline. **G1A remains open for affected-consumer acknowledgement and authoritative native Linux CI, including TSan.** No week-one network, native SBE, matching, API, capture or cloud gate is claimed.

The authority is the repository master specification, SHA-256 `fcdbfe8b9b87aebc34851f90360bf1e6da6243cc2e881cb6d182679639db9ddd`, and the copied Task 1A specification in `docs/specs/01a-core-foundations.md`. The user's explicit implementation authorization superseded the specification's pre-implementation status paragraph. Technical pins and financial defaults were retained.

## Implemented files and boundaries

- `CMakeLists.txt`, `CMakePresets.json`, `cmake/`, `dev/`, `dependencies.lock.json`, `.github/workflows/foundations.yml`: fixed Linux toolchain, measured archive/system-package/image identities, explicit bootstrap, offline builds, warnings, sanitizer/fuzz presets and formatting.
- `core/include/atlas/core/` and `core/src/`: eight independently compiled public headers, strong identities/epochs/units, checked exact numerics, decimal conversion, bounded containers, sparse normalization, origin-aware variable ticks, immutable catalogs, closed policies/profiles/recipes, static validation, strict JSON configuration and SHA-256 bundles.
- `contracts/schemas/foundations.schema.json`: the versioned 2020-12 schema/field/enum registry, including conditional option/FX fields and the complete eventual run-manifest shape. The trusted schema digest is compiled into the C++ loader.
- `scenarios/foundations/`: fourteen immutable artifacts plus their bundle descriptor; 84 synthetic LAB definitions, seven literal profiles, 26 declarative recipes, 26-leg strip, all quote-policy categories, exact fund holdings/scenarios, denominations, FX and worked examples.
- `tests/contracts/`, `tests/reference/`, `tests/fuzz/`, `tools/`: three independent consumers, non-sending probe, focused Boost tests, independent Fraction/Decimal/hash/schema checks, compile rejection controls, filesystem/Unicode/size checks and parser fuzz infrastructure.
- `README.md`, `docs/contracts/`, `docs/specs/`: build/use instructions, ownership, stable failures, source specifications and handoff. The original simulator scaffold received purpose/function comments and formatting; it remains outside the foundation build.

The complete path/length/SHA-256 source and binary inventory is in [`evidence/task1a-release.json`](../../evidence/task1a-release.json). Its source index excludes mutable evidence to avoid a self-reference. Exact dependency and fixture identities are recorded separately from compiled binary identities. Public target dependencies are described in [ownership.md](ownership.md).

## Actual verification

The recorded environment is Linux x86-64 in a Docker image running through Rosetta on macOS ARM64. Both caches were provisioned a second time from empty directories using finalized fixed URLs/hashes: **19 dependency/source archives and 96 OS binary archives** passed. The provisioned image was built with `--network=none`; all configure/build/test/probe/fuzz commands also ran with networking disabled. The Ubuntu base digest and measured compiler, linker, formatter, Python, standard-library and local image identities are in `dev/ubuntu.lock.json`, `dev/toolchain.lock.json` and `evidence/toolchain-identity.txt`.

| Check | Result and evidence |
|---|---|
| Debug configure/build/CTest | 6/6 CTest entries passed; `evidence/linux-debug-*.log` |
| Release configure/build/CTest | 6/6 passed; `evidence/linux-release-*.log` |
| ASan/UBSan, separate build | 6/6 passed, with no sanitizer findings; `evidence/linux-asan-ubsan-*.log` |
| Python independent reference suite | 16 tests passed; 4,193 arithmetic/rounding/variable-tick vectors; six compile-fail cases plus positive control; included in CTest's detailed log |
| Schema/configuration | Complete positive bundle passed Python 2020-12 and C++ validation; 48 negative checks in `tools/check_contracts`, plus separate file-boundary tests |
| Public headers and consumers | Eight separate header translation units and engine/simulator/API-data consumers compiled; all three loaded the same bundle |
| Formatting | Pinned Clang 18 formatter check passed; `evidence/format-check.log` |
| Fuzz smoke | Decimal and strict JSON parser targets run with seed 173 for at least 60 seconds each; actual execution counts/durations and sanitizer output are in `evidence/fuzz-decimal.log` and `evidence/fuzz-config.log` |
| TSan, separate build | Configure/build passed; runtime **unverified** locally because the sanitizer cannot initialize its shadow-memory layout under Rosetta |

CTest needed the documented local emulator signal-wakeup helper; native CI uses ordinary CTest. The initial sanitizer configuration suite exceeded a 180-second emulator timeout. The complete suite subsequently passed with a 900-second test-runner limit; no assertions, financial bounds or fuzz-duration requirements were reduced. An intermediate formatter failure was corrected by expanding local field-loading macros into explicit assignments. Repeated lexical regexes are cached per validation call, with no shared mutable schema cache.

TSan first failed before application startup when Docker's default seccomp policy blocked its ASLR/personality request. A separate, network-disabled container with the required permission still failed with `ThreadSanitizer: memory layout is incompatible, even though ASLR is disabled`. Both startup diagnoses are preserved under `evidence/diagnostics/` and `evidence/tsan-unconfined-startup.log`. This is not counted as a passing TSan test. The native Linux CI workflow supplies the TSan container permission; it has not been executed on a repository remote during this task.

`evidence/type-sizes.json` records informative C++ sizes/alignments and the 128 MiB pool envelope. These are not wire layouts or performance claims. No latency/throughput target was measured.

## Gate and next responsibilities

Step 1A.1 has local clean-cache/offline evidence and exact pins; its authoritative native CI reproduction remains unverified. Step 1A.2 has exact numeric, type, identity, rounding and boundary evidence. Step 1A.3 has complete contract-only catalog/configuration fixtures, schema/semantic rejection and independent hash/economic checks. Step 1A.4 has runnable independent probes and this hash-based release subset; affected-consumer acknowledgement remains pending for execution, simulator and API/data/analytics.

Task 1B must supply actual operational schemas/binding validation, wire codecs, queues, command/report/market/clock/trace interfaces and OpenAPI. Missing artifacts are explicit errors; a contract-only catalog cannot open a trading run. Task 1C must close the combined A01–A14 matrix, comprehensive randomized/adversarial/boundary/fuzz qualification, native TSan/queue ownership tests, compatibility snapshots and consumer acceptance. Static fences, additive UDS installation, dynamic state changes and reset/recovery reducers remain future implementation obligations.

The synthetic quote domains are explicit LAB bounds around the selected guards (including negative futures prices). Numeric admission checks use the full supported domains and conservative gross constituent sums, not only incoming client guards.

No technical deviation from the approved baseline is intended. The unresolved items above are verification/review limits, not substituted implementations or waived requirements.
