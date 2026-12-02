# Task 1A — Core Infrastructure and Financial Foundations

**Project:** AtlasRoute

**Status:** Overall technical direction and architecture approved; decomposition under review; implementation not authorized

**Date:** 30 November 2026

**Contract baseline proposed:** `atlas-contracts/1.0.0`, LAB wire version `1`

The requirements source is **AtlasRoute Engineering Specification, 29 November 2026**, SHA-256 `fcdbfe8b9b87aebc34851f90360bf1e6da6243cc2e881cb6d182679639db9ddd`. **M§n** refers to its section numbers. **[M]** identifies a master requirement, **[D]** a task-level design decision, and **[F]** a future runtime implementation obligation whose contract is defined now. Detailed choices are [D] unless labeled otherwise. The master prevails over a conflict; report it rather than silently changing a contract.

This document owns its detailed subtask scope. The [Task 1 overview](01-foundations.md) supplies shared authority, traceability, scope and open items. The three task documents preserve the full foundation requirements and eventual acceptance criteria. Cross-document links identify imported contracts, not permission to omit an owned deliverable. No application implementation is authorized by this document update.

## 1. Objectives, scope and non-goals

Establish reproducible C++20/Linux tooling, exact financial primitives, identities/epochs, immutable instrument/economic definitions, declarative rule/profile metadata, and validated configuration. All three workstreams must be able to consume this buildable foundation without operational messages, codecs or running services.

The detailed requirements are in sections 4–6 below. Operational structures, queues, wire/execution/API/observability contracts belong to Task 1B; comprehensive qualification and final A01–A14 closure belong to Task 1C. Focused correctness checks accompany 1A implementation before G1A.

No order matching, implied valuation, candidate search, denomination optimizer, risk reservation reducer, ledger posting reducer, schedules, live API server, sockets, capture agent, Terraform/deployment, SQL database or analytics UI is implemented in this task. No real CME credentials/connectivity, production order transport, iLink/FIXP certification, external credit/clearing, paid data dependency, speculative sharding, generic plugin framework or general optimization solver is introduced. [M: M§1, M§3, M§8.3, M§12.3]

Task 1 acceptance is **not** acceptance of Phase A market data, the master’s week-one network/capture gate, or any master release gate. Those remain mandatory later. [M: M§12.2, M§13.1]

## 2. Requirements and dependencies

Relevant shared requirements are R01–R05, R07, R10–R11 and R17 in the [overview traceability matrix](01-foundations.md#3-requirements-and-dependency-traceability). In particular: exact financial/quote/allocation semantics (M§6.1, M§8.2–8.4); namespaced identity, owning segments and immutable definitions (M§5.2); admitted bounds (M§2.2); separate evidence/support/profile classifications (M§2.3); and self-contained, independently checked reproducibility (M§6.3, M§12.1, M§13.2–13.5).

No engine, simulator, API, collector or GCP service is a prerequisite. Configuration describes eventual boundaries without implementing them. Full rule compilation and dynamic/run-fence reducers remain future work. Actual toolchain/source hashes must be resolved at step 1A.1; placeholders cannot satisfy G1A.

## 3. Dependency-ordered implementation plan and Gate G1A

**Entry:** review of this decomposition is complete and implementation has been separately authorized. There is no dependency on a working simulator, API, market-data decoder, collector or GCP deployment.

**Technical scope:** [§4](#4-repository-build-and-ownership) build/target/ownership infrastructure; all [§5](#5-shared-primitive-representations) primitive units, IDs, epochs, exact arithmetic, rounding, bounded containers and admitted limits; [§6](#6-instrument-rule-and-immutable-run-contracts) immutable InstrumentSpec, policy/exposure definitions, declarative RecipeSpec, evidence/capability/profile metadata, static validation and run configuration/hashing. Include configuration-side primitive enums, endpoint identities and manifest fields needed to express every eventual boundary. Candidate/resource/view records in [Task 1B §4](01b-shared-contracts.md#4-candidate-resource-and-coverage-structures), dynamic update messages and all operational interfaces belong to 1B. Static/run-fence/UDS behavior remains the future obligation already specified; defining its metadata does not implement its reducer.

| Step | Deliverable | Dependency | Focused check before release |
|---|---|---|---|
| 1A.1 | Repository skeleton, README, CMake/presets, compiler feature checks, pinned bootstrap/lock files, Linux image/CI and test entry points | Authorization | Clean-cache provisioning; network-disabled configure/build/test of implemented targets; exact toolchain and hashes recorded |
| 1A.2 | Strong IDs/epochs, Result/errors, bounded containers, exact numeric/unit library and decimal/rounding conversions | 1A.1 | Independent Python arithmetic vectors, type-rejection checks and representative precision/overflow/negative-rounding cases |
| 1A.3 | Financial/reference/configuration enumeration and schema registries; immutable catalog/profile/manifest loader and hash bundle; foundation catalogs | 1A.2 | Positive configs load; representative invalid fields/bounds/references fail atomically with stable code/path; hashes reproduce independently |
| 1A.4 | Foundation consumer examples, dependency documentation and a recorded 1A release subset | 1A.1–1A.3 | Engine, simulator and API/data consumers can compile/load the same financial definitions without 1B headers or codecs |

**Boundary with 1B:** `atlas::types`, immutable definition portions of `atlas::contracts`, and `atlas::config` must build without `atlas::wire`, `atlas::queues` or operational message implementations. Closed quote/allocation policies and declarative recipes are configuration metadata in 1A; complete-event/candidate/job/report data structures are 1B. The full manifest shape, bounds and required hash/reference fields are fixed in 1A. Actual 1B schema artifacts and their binding checks are supplied in 1B; missing referenced artifacts remain explicit validation failures, never empty hashes or implicit defaults. An early consumer uses a complete self-contained catalog/config fixture within its declared contract-only scope, not a partially valid trading-run manifest. There is no new configuration format or weakened startup validation.

**Gate G1A:** all four rows above pass; public primitive/reference headers compile independently; the financial/identity/catalog/configuration subset is reviewed by its affected consumers and published with exact source/artifact hashes. Open 1C qualification work is listed explicitly. This gate permits reliance on the frozen subset and does not certify unrelated 1B interfaces. It establishes the initial evidence for A01/A03/A04/A12/A14; Task 1C still verifies their full eventual pass conditions.

**Early independent development:** engine and simulator teams can use the same financial types, instrument policies and admitted configurations for their separately authorized internal work. The infrastructure/API team can use the fixed identifiers, configuration/topology metadata, build environment and exact numeric JSON conventions for tooling and service design. Exchange-facing bytes, operational API payloads and trace formats must await their applicable 1B contract release.

## 4. Repository, build and ownership

### 4.1 Layout and target boundaries

Use one repository with the master’s top-level module layout. Public headers use `atlas` namespaces and include paths such as `<atlas/core/quantity.hpp>`.

```text
CMakeLists.txt, CMakePresets.json, cmake/, dependencies.lock.json
dev/                         Linux image recipe and pinned toolchain manifest
core/include/atlas/core/     units, identity, catalog, events, commands, trace types
core/src/                    arithmetic, JSON/config validation, small codecs
protocol/                    wire registry, byte codecs, compatibility manifest
contracts/                   JSON Schemas, API schemas, lifecycle/field registry
market_data/                 normalized-contract declarations; runtime comes later
implied/, execution/         planning/risk interface declarations where needed
api/openapi.yaml             all M§7 endpoints and shared schema references
marketlab/                   simulator-owned code will live here
capture/, analysis/          consumer contracts and later implementations
scenarios/foundations/       immutable synthetic manifests and reference catalogs
tests/contracts/             independent consumers and cross-language vectors
tests/reference/             Python Fraction/Decimal and independent byte decoders
tests/fuzz/                  binary/decimal/config parser entry points
tools/                       contract probe and fixture validation commands
docs/specs/, docs/contracts/ reviewed specs, ownership and protocol tables
.github/workflows/           CI definitions; no repository remote is assumed
```

Targets: `atlas::types` (units, IDs, bounded records), `atlas::contracts` (typed immutable domain messages), `atlas::wire` (pure LAB codecs), `atlas::config` (startup JSON loading/validation), and `atlas::queues` (small Boost queue adapter). `atlas::types` has no Boost, JSON, sockets, filesystem or cloud dependency. Separate translation units keep cold JSON parsing out of hot-path consumers. No shared C++ ABI is promised across processes; serialized bytes are the interprocess contract. No `reinterpret_cast` of a native struct is a codec.

`atlas-engine` and `atlas-marketlab`, when implemented, may both link these targets. Neither links the other's books, reducers, candidate search or matcher. In particular, an exchange order must not contain a client candidate or predicted primitive origins. Offline oracles may share declarative definitions and serialization schemas, but not production arithmetic/control flow they are intended to validate. [M: M§9.1, M§9.5, M§12.1]

### 4.2 Reproducible toolchain and dependencies

**[D] Baseline:** Ubuntu 24.04 LTS Linux x86-64, C++20, Clang 18.1.8, CMake 3.30.5, Ninja 1.12.1, Boost 1.86.0, nlohmann/json 3.11.3 and Python 3.12.7. These are conservative project pins, not claims about current latest releases. Use Boost.Test's included test runner for C++ contract tests and Python `unittest`, `fractions` and `decimal` for independent arithmetic. Pin Python `jsonschema` 4.23.0 plus its transitive packages/hashes for offline schema tests. Do not add a solver, service database, runtime logging framework or package manager solely for this task.

The implementation must record exact source archives, SHA-256 hashes, licenses, transitive dependencies, compiler/linker/standard-library identity and a resolved Linux image digest in lock files. Actual hashes/digests must be measured, never invented. Dependency provisioning is an explicit bootstrap operation; configure/build/test must work without the network from the provisioned cache. A missing or mismatched dependency fails configuration. No `latest`, floating branch, unpinned `FetchContent` or automatic schema refresh is permitted. Native macOS and Linux ARM development may be documented as optional; Linux x86-64 CI is authoritative. Final GCP image/machine selection remains an infrastructure task.

Use target-local `cxx_std_20`, `CXX_STANDARD_REQUIRED=ON`, `CXX_EXTENSIONS=OFF`, compile commands, debug symbols and warnings (`Wall`, `Wextra`, conversion and sign-conversion diagnostics). First-party CI treats warnings as errors; third-party headers are system headers. Check support for signed/unsigned 128-bit integers explicitly; their use is the single documented compiler extension. Do not enable fast-math, `-march=native`, exceptions-disabled builds or LTO by default. Keep ordinary exceptions available for cold startup errors; hot arithmetic/codec APIs return explicit errors and are `noexcept`.

Presets: `linux-debug`, `linux-release`, `linux-asan-ubsan`, `linux-tsan`, `linux-fuzz`. ASan/UBSan and TSan run in separate builds. Provide matching build/test presets, CTest integration and `format-check` using the pinned toolchain's clang-format. CMake must not silently downgrade the language standard; this is the reason for requiring it explicitly. [CMake language-standard behavior](https://cmake.org/cmake/help/latest/prop_tgt/CXX_STANDARD.html)

### 4.3 Three-workstream ownership

| Contract or implementation | Accountable workstream | Required reviewers |
|---|---|---|
| Units, catalog economics, normalized books, recipe/progress/risk/OMS contracts | Execution engine | Simulator for economics/reports; API/analytics for serialization |
| LAB session/order/report and LAB market-data schemas, matcher policies | Exchange simulator | Engine; capture for byte associations |
| API/OpenAPI, trace/clock/health/archive schemas and cloud endpoint manifest | GCP/data/analytics/API | Engine for commands/fences; simulator for market stages |
| Shared build, versioning and compatibility fixtures | Execution engine coordinates | All three |

The engine workstream owns core/OMS/scheduling and allocation/risk despite the master's example assigning these across Engineers B/C. Simulator ownership does not confer mutation access to the engine ledger. The API workstream owns transport and projection serialization; core admission remains in the engine. The collector never becomes a trading-state authority.

## 5. Shared primitive representations

### 5.1 Identity and epoch domains

Use strong wrappers, with no implicit conversion between IDs or counters. Zero is invalid for generated IDs, epochs and applied sequence numbers; absent values use explicit optional fields. Sequence increment overflow is a stop/barrier condition, never wraparound.

| Type/key | Representation and meaning |
|---|---|
| `RunId`, `HostId`, `BootId` | Opaque 128-bit values; boot changes on every process incarnation |
| Parent/child/execution/command/job/grant/reservation/wave/trace IDs | Distinct 128-bit types, run-qualified when exported or indexed |
| `InstrumentId` | Stable opaque 128-bit identity; catalog entry supplies `LAB`, `CME_IMPORTED` or `HISTORICAL_PROVIDER` namespace and external source key |
| `ConfigEpoch`, `CatalogEpoch`, `SessionEpoch`, `ChannelEpoch`, `ClockEpoch` | Independent `u64` wrappers; never inferred from one another |
| `SegmentId` | `u32`: 1 energy, 2 equity, 3 rates, 4 FX; 5 broker endpoint domain; 0 reserved for nontrading administration |
| `ChannelId`, `ProducerId`, `CurrencyId`, policy/recipe/basis IDs | `u32` registry references; separate types and registries |
| `CoreSeq`, `OwnerSeq`, `ApiEventSeq`, `PacketSeq`, `InstrumentSeq`, `CommandSeq`, `ReportSeq` | Separate `u64` domains |
| `CatalogRef` | Run/config identity, catalog epoch and content hash; definitions are immutable in a snapshot |
| `SessionKey` | Run ID, endpoint/segment, stable session ID and session epoch |
| `CanonicalPacketKey` | Run ID, channel ID, channel reset epoch, logical packet sequence; excludes A/B path |
| `MessageKey` | Canonical packet key plus message ordinal; a spanning logical event has several message keys |
| `PublicCursor` | Run ID, run epoch and API event sequence; separate from core or exchange sequences |

Run epoch is a `u64` administrative generation in the run identity record. A new run always has a new `RunId`; retaining the explicit generation assists stale-client diagnostics. A reconnect may retain session epoch only when the simulator resumes exactly the same sequence/accepted-order domain; a new connection still gets a new connection incarnation. A reset creates a new session/channel epoch and requires explicit synchronization, never a sequence-number heuristic.

Generated non-run IDs use an assigned nonzero 64-bit producer prefix plus monotone 64-bit counter. Prefix assignments are unique within the run manifest. Serialize both halves little-endian; the human form is exactly 32 lowercase hex digits of the 16 serialized bytes. IDs are opaque, not UUIDs or time order. Production random `RunId`/`BootId` creation occurs off path; fixtures supply explicit deterministic IDs. External symbol aliases such as `SIM:ES:DEC26` are unique labels resolved through the catalog, not wire identities. Preserve an imported provider's full external identifier separately; never relabel it LAB or claim a LAB ID is a CME security ID.

Existing instrument identities survive an additive UDS catalog epoch. Jobs name the catalog/view versions they used; they do not redefine an existing instrument merely because the catalog epoch increased. Static economics changes require a new configuration/run fence. Dense slots are process-local caches with generation counters, never durable identities. [M: M§5.2, M§5.4, M§7.6, M§9.6]

### 5.2 Numeric types, domains and exact arithmetic

| Type | Storage/unit | Rules |
|---|---|---|
| `Price` / `OrderLimit` / `DisplayedQuote` | Signed `i64` coefficient in the instrument's `10^-price_scale` quote units | `price_scale` fixed per definition, 0–12; negative futures prices valid; wrappers remain distinct |
| `ContractQty`, `BundleCount` | Nonnegative `i64` lots/bundles | Public constructors reject negative values; native order domain must meet lot/target quantum |
| `PositionQty` | Signed `i64` native quantity steps | Instrument/quantity-domain context required |
| `ShareQty` | Nonnegative `i64` share steps | `LAB:OIL_FUND` step is exactly 1/1000 share, not one futures lot |
| `SpotReportQty` | Nonnegative `i64` base-currency quantity steps | Base currency/unit fixed by FX policy; separate from contract-equivalent quantity |
| `Money` | Signed `i64` at 10^-8 currency units plus `CurrencyId` | Posting precision specified separately; no addition across currencies |
| `Rational` | Reduced signed `i64` numerator, positive `i64` denominator | Exact zero is 0/1; denominator zero and unrepresentable results fail |
| `Exposure`, `Progress`, `AllocatedPrice`, `ExactSettlement` | Distinct wrappers around rational values and their basis/unit key | Allocated prices may be off an outright tick; no implicit order-entry conversion |
| `DurationNs` | Signed `i64` nanoseconds | Negative values permitted only for signed observations, not timeouts |

Decimal input grammar is `-?(0|[1-9][0-9]*)(\.[0-9]+)?`; unsigned quantity fields exclude `-`. Reject leading `+`, whitespace, exponent notation, NaN/infinity, thousands separators, negative zero and precision beyond the declared input scale, including excess trailing zero digits. Canonical output removes redundant fractional zeros and emits zero as `0`. Parse incrementally with checks before multiplication/addition/scaling. Internal JSON config/API financial values, rational components and 64-bit counters are strings. Small bounded enum/count fields may be JSON integers as their schema explicitly declares.

No financial computation uses `float`/`double`. Arithmetic APIs return `Result<T, NumericError>` (a small C++20 tagged result, not C++23 `std::expected`). Required errors include parse/precision, domain/unit mismatch, divide-by-zero, overflow and inexact conversion. Use checked signed 128-bit intermediates, cross-cancellation before rational multiplication, GCD reduction and checked narrowing. Rational comparison uses widened cross-products. Rational addition must check the widened sum as well as the products. Handle `INT64_MIN`, its magnitude and division by `-1` without undefined behavior. Reject representational overflow rather than approximate, saturate or round without policy. Conservative false rejection at unsupported intermediate bounds is reported explicitly. Admission validation checks fixture magnitudes and worst-case configured sums fit the supported envelope. No arbitrary-precision library is required in C++.

Provide named `floor_div`, `ceil_div`, `round_nearest_ties_even`, `rescale_exact` and `round_to_step` with a positive divisor/step. C++ truncation toward zero is not mathematical floor for a negative price. Outward displayed implied rounding is ask → ceiling, bid → floor. For user guards, a buy maximum snaps down and a sell minimum snaps up, preserving the guard; reject if no legal tick remains. Explicit order-entry limits must already be legal and are rejected if off grid. Never apply the displayed-quote rounding rule indiscriminately to submitted limits.

For variable ticks, define ordered half-open bands `[lower, upper)` with explicit grid origins and positive rational steps; open ends are optional, not sentinel prices. A legal tick must belong to its own band. Outward rounding searches the destination band's grid and checks again after crossing a boundary. Reject overlaps, holes inside the supported price domain or unrepresentable tick steps. Private allocated prices use exact rational quote units, including finer-than-order-entry precision, and keep their allocation-policy ID. Currency settlement rounding is explicit per policy; FX LAB uses nearest/ties-to-even cents and records exact pre-round value and signed residual. Fees can accumulate exactly before incremental currency posting. [M: M§8.2–8.4, M§8.7, M§9.4]

Do not encode a market-data null as numeric zero or reserve a valid negative price as a null sentinel. Wire/native null sentinels are decoded into optionals before arithmetic. No implicit conversion exists between quote points, cash, contracts, shares, report quantity or nominal progress.

Rational prices are always in **whole instrument quote units**, not scaled integer coefficients: an i64 Price coefficient of 700025 at scale two and an AllocatedPrice of 28001/4 both mean 7000.25 quote points. ExactSettlement is in whole named currency units; Money converts it to 10^-8 units explicitly. Exposure/progress rationals use their named whole basis units. Wire integers retain the catalog scale; wire Rat fields retain these whole-unit meanings. Same-unit arithmetic requires matching instrument/basis/currency keys, not merely matching underlying C++ storage.

### 5.3 Bounded collections and default envelope

Use `BoundedVector<T,N>` (fixed backing array plus checked active size), immutable startup vectors, and explicitly owned/pool-backed variable-length envelopes. `try_push` failure is visible; never truncate a vector. Stable serialized sizes are defined by codecs, not `sizeof(T)`. Sparse vectors are sorted by key, duplicate entries summed with checked arithmetic; economic zeros may be removed, but resource consumptions do not cancel merely because net exposure cancels.

The manifest records admitted bounds and rejects values above the compiled envelope. M§2.2 defaults must be represented: 128 instruments, 10 MBP levels/side, five ordinarily searched levels, 256 recipes, local depth two, 32 distinct primitive source instruments, 64 resource entries/candidate, 26 strategy legs, 8,192 candidates, 64 parents, 256 children, 12 native action choices plus one proxy, 256 nominal wave atoms, 10,000 search nodes and 60 schedule bins. The 32-source/64-resource bound does not restrict a profile to four legs. Exceeding a representational bound rejects startup/admission. Work exhaustion instead sets explicit incomplete coverage/search status.

Add configurable transport/event/pool byte limits rather than multiplying every maximum into every queue element. Proposed local fixture defaults: 64 KiB LAB frame, 8 MiB config file, 1 MiB assembled event, 16,384 normalized records/event, 256 buffered successor packets, and 128 MiB aggregate envelope/job pool. These additional limits are LAB engineering bounds, validated against the selected run, not exchange capabilities. Recovery overflow invalidates/restarts synchronization; event/pool exhaustion never commits an event prefix. A fixture exceeding one bound must identify which bound failed. Larger validated build envelopes require updated compatibility metadata and tests.

## 6. Instrument, rule and immutable run contracts

### 6.1 `InstrumentSpec`

The startup loader returns an immutable catalog only after validating the entire input. The v1 schema requires the following fields; optional fields are conditional on instrument kind, not implicit defaults:

| Group | Required contents |
|---|---|
| Identity | Instrument ID, namespace/source identifier, unique external aliases, definition version, catalog epoch, kind, product/group, segment/endpoint |
| Lifecycle | Dated maturity, expiry/cutoff, settlement kind/date, session/calendar ID, currency/base/quote currencies as applicable |
| Quantity | Native quantity-domain tag (`CONTRACT`, `SHARE_STEP`, `SPOT_BASE_STEP`), rational step, minimum/maximum positive quantity, lot quantum |
| Pricing | Quote unit, price scale, tick-band policy, supported price domain, separate allocation precision and rounding policies |
| Economics | Rational multiplier/value policy, dated factor/exposure basis, signed definition legs and any grouped strategy structure |
| Rules | Family/shape ID, quote-policy ID, direct and implied allocation-policy IDs, matching-policy ID, legal recipe references, explicit implied eligibility/profile references |
| Capabilities | Supported order types/TIF, profile-local support state, rule evidence references, native-layout or LAB-extension channel ID |
| Financial admission | Explicit fee policy, conservative margin/stress rows, gross caps, price guards and valid reference/settlement anchors |

`DefinitionLeg = {instrument_id, signed_contract_ratio}` uses nonzero signed integer ratios. Preserve declared leg/group order for reporting and policy calculations; also derive a canonical flattened exposure vector. A strategy cannot contain itself, reference an unknown leg or exceed the flattened 26-leg envelope. Multiple records for one economic leg are normalized for exposure but retained where their reporting/group allocation is significant. Quantity ratios and quote weights are separate fields. The multiplier does not automatically value every strategy.

`ExposureBasis` names dated economic legs/factors, their units, a rational target direction `d` and a rational progress functional `g` satisfying `g(d)=1`. Exact substitutes must deliver `e*d`, `e>=0`. A listed-strategy parent measures lots of its named strategy; a close parent measures reduction of the named inventory. A zero-net-delta spread still has nonzero strategy progress. Approved substitution profiles are the only source of contract/fund conversions. [M: M§5.3, M§8.6–8.7]

`QuotePolicy` is a closed tagged variant, not an expression interpreter: outright; affine weighted sum/divisor with frozen references; average strip; grouped signed averages; settlement-relative; specialized mixed-tick; non-inverted FX; inverted FX. The affine record carries rational weights, positive divisor, optional constant/reference IDs and side-selection mapping. `AllocationPolicy` separately names direct versus implied economic posting rules, optional nonposting reporting views, anchor fallback, legal private-price precision and residual policy. Unsupported tags are a catalog error. Task 1 validates parameters and reference consistency; proving/executing full family-specific derivations belongs to the rule/compiler and simulator tasks.

### 6.2 Declarative RecipeSpec

`RecipeSpec` includes stable recipe ID/version, target/side/direction, source definition references and quantities, target quantum, quote/allocation policy IDs, eligibility/state gates, local composition depth, native matching eligibility and displayed-generation eligibility. Engine and simulator share this declarative universe and its hash; each independently derives sources and valuations. Compiler-produced adjacency, candidate frontiers and match transactions are private to their owner.

This section owns the immutable declarative recipe metadata and its configuration identity. Operational candidate/resource/coverage records belong to [Task 1B, section 4](01b-shared-contracts.md#4-candidate-resource-and-coverage-structures).

### 6.3 Evidence and capability records

`RuleEvidence` carries evidence ID, exact claim and product/shape/direction scope, `VERIFIED_TRUE | VERIFIED_FALSE | UNKNOWN | HISTORICAL`, source URL, retrieval UTC, optional retained-bytes hash, effective interval and limitations. `LocalSupport` is independently `DECLARED | IMPLEMENTED | TESTED` with feature/schema version and test references. Task 1 fixtures may be TESTED for serialization; their matcher/decoder capability remains DECLARED. `ExecutionProfile` is independently a complete LAB parameter set. Missing imported fields preserve unknownness. Security-definition eligibility, market state and option activation are independent fields.

The LAB profile schema must express all M§8.3 families without claiming they already execute. Include generation depth, native/displayed recipe sets, display level counts, source eligibility, matching/allocation stage parameters, tie ordering, RFQ wait/window, cabinet/variable-tick and quote-protection settings. Supply literal baseline profiles: futures base native/display depth 1/1; deep 2/1; disabled 0/0; options direct-customer sources depth one, one implied level, 250 ms wait and 5 s activation; FX direct-only depth one, three spot/two futures-link levels; AB direct only and AI's explicit allowed constructions. Display levels are not generation depth.

`TradingState = UNKNOWN | CLOSED | PREOPEN | OPEN | HALTED | EXPIRED` is a coarse normalized diagnostic state; actual admission and implication permission bits are explicit and may be more restrictive. Preserve source state codes. `OptionActivation = INACTIVE | WAITING | ACTIVE` is separate: RFQ enters WAITING only under the reviewed OPEN-group conditions, then ACTIVE until expiry; non-OPEN/reset ends it and repeated RFQ does not extend the LAB window. Futures/option capability cannot be inferred from this generic state alone.

Profile validation must preserve negative cases: futures UDS does not become implied-enabled; AB does not imply with outrights; restricted AI does not gain mixed-tick, greater-than-four-leg or recursive eligibility; options do not gain recursive implied sources or futures substitution; ES/MES/NES denomination equivalence does not prove real implied eligibility. Master evidence dated 29 November is retained as evidence supplied by that document, not re-certified as current exchange operation. [M: M§2.3, M§8.3]

### 6.4 Catalog validation and update barriers

Task 1 validates unique IDs/aliases, complete references, currencies and quantity domains, positive steps/divisors/multipliers where required, legal tick domains, flattened leg bounds, consistent product/segment mappings, acyclic definition references, representable monetary values, policy prerequisites, schedule/profile bounds and valid exposure progress mappings. Check all configured default/maximum quantities against numeric and frame bounds. Multi-segment recipes/strategies are rejected in v1: a native target and all its matching sources must belong to one owning segment; a parent may separately route children to several segments/broker. Cross-segment exposure substitutes do not create an atomic cross-segment order.

Do not require a matching implementation for a profile marked DECLARED in a contract-only catalog. Such a catalog cannot open a trading run. Later runtime admission requires implemented/tested capabilities for the selected operations. This avoids both fake readiness and a circular dependency on future engines.

**[F] Static update:** change of leg ratios, holdings/scenarios or valuation conventions requires stop, reconciliation, a run/config fence and new immutable hashes. **[F] Additive option UDS:** only existing legs/recognized shapes; pause the affected component, validate capacity before acceptance, publish definition, atomically install new catalog/recipes, invalidate old affected jobs, then permit tradability. Creation acknowledgement alone is insufficient. Unaffected components continue. Trading-state/eligibility changes use ordered dynamic events and immediately invalidate affected candidates without inventing a static-ratio update. [M: M§5.2, M§9.4]

### 6.5 Run manifest and hashing

Use JSON only for v1 runtime configuration; the master permits JSON/YAML, so an additional YAML parser is unnecessary. JSON Schema dialect is 2020-12. Reject duplicate keys, unknown material fields, invalid Unicode, excessive nesting (default 32), oversized files and unresolved references. An `annotations` object may contain explicitly nonsemantic descriptive strings; executable behavior cannot hide there. Resolve relative files inside the manifest bundle; reject path traversal and unapproved absolute paths.

`RunManifest` includes:

- Contract/config schema versions, run ID/epoch, environment, clock mode, qualification mode, software/build/lock hashes, toolchain identity and source revision/dirty-tree identity.
- Catalog, evidence, rule, native-layout, LAB-schema, calendar, fee/margin, holdings/scenario, volume-profile and fixture-bundle hashes.
- Four independent segment endpoints/sessions, broker endpoint, A/B channels and bindings, recovery endpoint, WS/REST and external API bindings; explicit protocol/format tags.
- All admitted bounds, queue/pool capacities, heartbeat/credit/replay limits, timeouts, staleness policies, retry/catch-up limits and capture-health interval.
- Seeds and versioned independent PRNG stream assignments, deterministic tie/order policy, workload and fault-script hashes; later runtime draw/order logs remain required.
- Initial authoritative/client balances/positions, account-wide limits, parent capability restrictions and authorized producer-prefix assignments.
- Topology, host/boot/clock identities, archive/capture scope, retention, spool bounds, expected health producers and secret **references**, never token values.

Hash exact immutable UTF-8 file bytes with SHA-256; use fixed LF/no BOM for checked-in fixtures. Build a bundle root by hashing a deterministic JSON list of sorted relative paths, lengths and content hashes; exclude the root's own output field and mutable artifact seals. Formatting changes intentionally change a config hash. Keep mutable health/seal results in a separate run-result manifest referencing that root. Idempotency semantic normalization is different from file hashing: canonicalize the typed command with deterministic field order, normalized decimals and original semantic headers, so JSON formatting does not create a second command. Tests must distinguish these two hashes.

For newly serialized typed JSON (definition chunks, snapshots, bundle index and semantic commands), use compact UTF-8 with keys sorted by UTF-8 byte order, no insignificant whitespace, standard JSON escaping, optional absent fields omitted and normalized decimal strings. This is a restricted project encoding, not a claim of general JSON canonicalization. Exact source config bytes are still hashed as supplied. Runtime/HTTP exceptions such as nullable measurement fields follow their schema rather than being silently dropped.

Default initial balances and fee/margin fixtures retain M§9.1 and M§8.7: futures cash USD 1,000,000; broker cash USD 1,000,000; zero holdings unless explicitly seeded; total margin cap USD 250,000; ES/MES/NES charges USD 10,000/1,000/100; CL-equivalent USD 5,000. The fund uses the exact M§8.7 holdings/scenarios, 0.001-share step, USD 0.01 tick, USD 1 minimum positive notional, and cumulative `max(0.01,0.005*filled_shares)` fee with cent rounding. These are LAB values. Other instruments require explicit conservative charges; negative price cannot imply negative margin. Broker cash and futures resources stay separate.

## 7. Focused verification and subtask acceptance

Before G1A, implement the checks in steps 1A.1–1A.4 and record their source/configuration hashes. Required evidence includes:

- A provisioned, network-disabled Linux build, exact compiler/dependency/image identities and independent public-header/consumer builds.
- Independent Python Fraction/Decimal vectors for financial parsing, arithmetic, reduction and rounding; type-rejection checks and representative precision/overflow, zero-divisor, negative-price and variable-tick cases.
- Positive complete self-contained catalog/configuration examples and representative invalid IDs/references, currencies/units, legs/ticks/policies and bounds; failure must be atomic with stable code/path.
- Independent content/configuration hashing, preserved economic fixture values and honest known/unknown capability metadata.

The complete fixture inventory and final acceptance table are in [Task 1C, section 4](01c-validation-handoff.md#4-test-and-fixture-strategy). A01/A03/A04/A12/A14 receive initial evidence here; A02/A06/A11/A13 also consume 1A artifacts. Every eventual A01–A14 condition is still verified against the final combined baseline in 1C. A contract-only catalog never claims trading readiness.

## 8. Decisions and failure behavior

Checked integers/rationals avoid financial drift; strong units prevent contracts, shares, quotes and cash being interchanged. Per-instrument quote scales and exact allocated prices preserve negative/off-grid private prices. Closed policies keep exposure, displayed quotes and economic postings separate. Immutable definitions and hashes support offline reproducibility. The full preserved decision/alternative registry is in [Task 1B, section 9](01b-shared-contracts.md#9-significant-decisions-and-alternatives).

Invalid catalogs, unsupported policies, numeric overflow, unit mismatch, impossible bounds and hash/reference errors fail explicitly. They cannot publish partial definitions, wrapped values or an optimistic fallback. Representational rejection remains separate from future search-budget coverage. The full shared failure/invariant contract is [Task 1B, section 10](01b-shared-contracts.md#10-failure-semantics-and-invariants).

## 9. Handoff, assumptions and risks

G1A releases the reviewed primitive/reference/configuration subset with exact file/revision hashes, focused results, consumer acknowledgement and outstanding 1C checks. Internal work can use those definitions; byte-level integration, operational API payloads and trace formats await their applicable 1B release. Freeze/change discipline is in [Task 1C, section 6](01c-validation-handoff.md#6-incremental-freeze-and-compatibility-discipline); full handoff responsibilities are in [Task 1C, section 7](01c-validation-handoff.md#7-cross-team-integration-and-handoff).

Retain the [overview assumptions/open items](01-foundations.md#4-assumptions-unresolved-decisions-and-technical-risks). Principal 1A risks are unsupported rational magnitudes, incorrect economics, unit/namespace conflation, unresolved immutable references and nonreproducible dependency pins. Validate admitted magnitudes and independent golden values; reject unsupported representations rather than using floating-point fallback. No technical decision is changed by this split, and implementation has not begun.
