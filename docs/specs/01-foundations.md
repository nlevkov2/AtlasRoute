# Phase A, Task 1 — Foundations Overview

**Project:** AtlasRoute

**Status:** Overall technical direction and architecture approved; Task 1A/1B/1C decomposition proposed for review; implementation has not been authorized

**Date:** 30 November 2026

**Contract baseline proposed:** `atlas-contracts/1.0.0`, LAB wire version `1`

**Primary workstreams:** Execution engine; exchange simulator; GCP infrastructure, collection, analytics and external API

## 1. Authority, inputs and current state

This overview and the three linked task specifications define the first implementation task, rather than implementing the whole first week of the master plan. Completing it must let the three workstreams build against executable common contracts without sharing trading implementations. The user has approved its overall technical direction and architecture and requested the incremental decomposition below before implementation. The detailed specification is split into three task documents; the split preserves every technical requirement, architectural decision and eventual acceptance criterion. The decomposition remains under review, and the current authorization is to update this document only.

The authoritative requirements input is **AtlasRoute Engineering Specification, 29 November 2026**, supplied as `AtlasRoute_Engineering_Specification.md`. Its SHA-256 is `fcdbfe8b9b87aebc34851f90360bf1e6da6243cc2e881cb6d182679639db9ddd`. Master references below use that document's section numbers, written as **M§n**. The source supplied for this review was `/Users/natelevkov/Documents/Codex/2026-11-03/files-pasted-by-the-user-you/outputs/AtlasRoute_Engineering_Specification.md`; that workstation path is provenance, not a build dependency.

Initial repository inspection on 30 November 2026 found an initialized Git repository at `/Users/natelevkov/Documents/ChatGPT/AtlasRoute`, with no commits, tracked files, configured remotes, application code, build files, documentation or applicable `AGENTS.md`. There is no existing ABI, implementation or deployment to preserve. This specification was subsequently added as the first project artifact; the three task documents add no application code. It does not claim that any capability is already implemented.

**Requirement labels:**

- **[M]** is established by the master. The associated master reference defines its scope.
- **[D]** is a recommended design decision made here to resolve an open implementation choice. Once this task specification is approved, it is normative for this task.
- **[F]** is a future implementation obligation whose interface or behavior is frozen now. A declaration or fixture in this task does not count as implementation of that future feature.

Unless a paragraph says otherwise, detailed representations, field layouts, defaults added here and implementation techniques are **[D]**. They must not be presented as CME behavior. If a master requirement conflicts with this proposal, the master prevails and the discrepancy requires a specification amendment. The user's three workstreams supersede the master’s illustrative four-engineer assignment; they do not change the required single core/risk authority.

## 2. Objectives, scope and task boundary

### 2.1 Objectives

1. Establish reproducible C++20/Linux builds, dependency boundaries, CI and independent contract tests.
2. Make units, identities, epochs, quantities, prices, rounding and instrument economics unambiguous.
3. Freeze the engine/simulator wire boundary, normalized complete-event boundary, order/report identities and reconciliation semantics.
4. Freeze API-to-core commands, immutable planning/status views, lifecycle vocabularies and overload behavior without implementing their trading reducers.
5. Make trace records usable by the collection team, including clock domains and many-to-many packet/message associations.
6. Supply small, independent, runnable fixtures that expose incompatible assumptions before runtime integration.

### 2.2 Deliverable classification

| Area | Implement within Task 1 | Subtask allocation | Define now; implement in later application tasks |
|---|---|---|---|
| Repository/build | CMake targets, presets, pinned dependency acquisition, Linux dev image definition, CI, developer instructions | 1A establishes tooling; 1B adds its implemented targets; 1C completes the full verification matrix | Service packaging, performance tuning, release deployment |
| Shared primitives | Strong types, checked arithmetic, decimal conversion, rational operations, rounding, IDs, bounded containers, queue wrapper | 1A owns financial/identity/container primitives; 1B owns the queue wrapper; 1C comprehensively qualifies both | Trading algorithms and scheduling calculations |
| Reference/configuration | Versioned schemas, typed immutable loader, structural/economic validation, hashes and a small synthetic catalog | 1A owns definitions, declarative profile/recipe metadata and configuration; 1B adds message/artifact schema bindings; 1C completes validation coverage | Full rule compiler, complete product corpus, intrarun UDS commit machinery, historical importers |
| Market data | Normalized definitions/deltas/trades/status/complete-event and recovery records; fixture validators | 1B delivers contracts and focused checks; 1C completes adversarial/compatibility coverage | SBE decoder/encoder, A/B arbiter, MBP reducer, event assembler, snapshot client/server |
| LAB gateway | Binary schema registry; framing and codecs for the v1 gateway/control/report records in Task 1B; independent byte vectors | 1B delivers schemas/codecs and reviewed release vectors; 1C comprehensively verifies them | Sockets, credits, matching, broker, report replay service, OMS |
| LAB market data | Separate channel format/schema; bounded codecs and complete-event fixtures | 1B delivers schemas/codecs and focused fixtures; 1C completes the full matrix | Feed publishers, recovery services, runtime normalized adapters |
| Execution/API | Typed command/report/job/result/projection contracts and validation; OpenAPI and JSON schemas; examples | 1B delivers interfaces/schemas and focused consumer probes; 1C verifies all cases and compatibility | HTTP/SSE server/client, command reducers, idempotency store, scheduler, allocator, risk and ledger |
| Evidence | Stage/edge/clock/byte-range schemas; binary record codec; manifest/health schemas; trace fixture exporter | 1A defines immutable run configuration; 1B delivers observation/result contracts, codec and exporter; 1C verifies causal/quality integrity | Writer threads, packet capture, reassembly, Parquet importer, SQL/report, GCS uploads |
| Concurrency | Bounded SPSC adapter and ownership tests; pool-handle format | 1B delivers the adapter, ownership contract and focused tests; 1C completes stress/sanitizer coverage | Runtime threads, job pools, draining policy implementation and dispatch fences |
| Integration | Contract probes, Python reference decoders/arithmetic checks, negative fixtures | Focused checks accompany 1A/1B; 1C completes the independent suite, compatibility baseline and final handoff | Full network vertical path and integrated qualification run |

The codecs specified in Task 1B are pure bounded transformations and the probes are development tools, not application services. Do not add dummy `atlas-engine` or `atlas-marketlab` executables that return successful readiness or fabricated fills. Empty module directories need no placeholder library.

### 2.3 Explicit non-goals

No order matching, implied valuation, candidate search, denomination optimizer, risk reservation reducer, ledger posting reducer, schedules, live API server, sockets, capture agent, Terraform/deployment, SQL database or analytics UI is implemented in this task. No real CME credentials/connectivity, production order transport, iLink/FIXP certification, external credit/clearing, paid data dependency, speculative sharding, generic plugin framework or general optimization solver is introduced. [M: M§1, M§3, M§8.3, M§12.3]

Task 1 acceptance is **not** acceptance of Phase A market data, the master’s week-one network/capture gate, or any master release gate. Those remain mandatory later. [M: M§12.2, M§13.1]

### 2.4 Incremental subtasks and release principle

Task 1 is delivered through three incremental subtasks. Task 1A owns build/financial/immutable-definition/configuration requirements; Task 1B owns operational structures, interfaces, protocols and observability; Task 1C owns comprehensive verification, compatibility and final handoff. The files below own the detailed specification for their respective scopes.

| Subtask | Objective and scope | Output milestone |
|---|---|---|
| **[Task 1A](01a-core-foundations.md) — Core infrastructure, shared financial primitives, identities, instrument definitions and configuration** | Establish the reproducible build and immutable financial/reference/configuration foundation | A reviewed, buildable foundation subset with focused correctness evidence, usable without 1B message/codecs |
| **[Task 1B](01b-shared-contracts.md) — Shared data structures, communication protocols, binary codecs, execution interfaces, API contracts and observability contracts** | Build the shared boundary representations and pure infrastructure implementations on 1A | Reviewed contract subsets released as their dependencies stabilize, followed by a complete 1B bundle |
| **[Task 1C](01c-validation-handoff.md) — Comprehensive testing, validation, compatibility verification and cross-workstream handoff** | Complete independent verification across the combined foundation and close every eventual acceptance criterion | Fully qualified Task 1 baseline and final cross-workstream handoff |

The implementation dependency is **1A → 1B → 1C**, with rolling delivery inside 1B. Test planning and independent oracle/vector authoring can start alongside the corresponding 1A/1B work after implementation is separately authorized. Every implementation increment includes focused tests before its contracts are released; Task 1C is the comprehensive qualification stage, not the first time correctness is checked.

A workstream may consume an accepted 1A subset or a dependency-complete 1B contract subset without waiting for unrelated 1B work or full 1C qualification. Such a release states its exact scope, source revision/content hashes, passed checks and outstanding 1C evidence. It does not claim completion of Task 1 or any runtime capability. Downstream application work still requires its own applicable specification/authorization; this decomposition does not authorize beginning it now. No requirement is waived, replaced by a stub or moved beyond Task 1 merely because qualification occurs in 1C.

## 3. Requirements and dependency traceability

| ID | Requirement or dependency | Master source | Foundation consequence |
|---|---|---|---|
| R01 | Entire system is simulated; truth is unavailable to trading decisions | M§1–4, M§9.1, M§9.9 | LAB namespaces, independent binaries and private truth artifact boundary |
| R02 | One core owner and account-wide reservation authority; immutable worker/API boundaries | M§2.2, M§3, M§5.3, M§11.1 | Owned envelopes, total owner sequence, bounded single-producer queues |
| R03 | Product segments are owners, not alternative venues | M§5.2, M§9.6 | Stable security-to-segment mapping, independent session/directional sequence keys |
| R04 | Exact financial arithmetic; quote, exposure and allocated economics differ | M§6.1, M§8.2–8.4, M§9.4 | Distinct types and policy identifiers; no universal quote-times-multiplier rule |
| R05 | Bounds distinguish representation failure from incomplete search | M§2.2, M§8.2, M§8.5–8.6, M§9.5 | Explicit capacities and coverage/search statuses; no silent truncation |
| R06 | Complete matching events, redundant observations, gap invalidation and consistent recovery | M§5.2, M§9.6–9.7 | Physical observations separate from canonical events; event/snapshot cuts |
| R07 | Provenance, legal integer bundles and opaque liquidity conflicts | M§8.4–8.5, M§8.9 | Resource lineage, multiplicity, target quantum and conflict-component contracts |
| R08 | Mandates have distinct progress; schedules reserve unresolved quantities | M§5.3, M§7.3, M§8.6–8.9 | Rational progress mapping, grants and child certainty are separate |
| R09 | Futures/options IOC; fund fractional limit DAY; corrections post once | M§2.2, M§5.3, M§9.6, M§9.8 | Typed order modes, economic execution groups, stable report identities |
| R10 | Broad rule families include 26-leg strips, options and inverse FX | M§8.3–8.7, M§9.4 | No four-leg struct; grouped quote policies; report versus settlement quantity |
| R11 | Evidence/support/profile are independent; static and dynamic epochs differ | M§2.3, M§5.2, M§8.3 | Separate evidence records and capabilities; explicit run/catalog barriers |
| R12 | Real HTTP/SSE, idempotency, conditional changes and coherent cuts | M§7.1–7.7 | API schemas and core-command semantics fixed before server implementation |
| R13 | Stop fences, unknown sends and crash/reconcile restart | M§5.4, M§7.5, M§9.6, M§13.3 | Dispatch token, send cursor and run-identity contracts; no automatic resubmit |
| R14 | Complete causal DAG and exact byte recovery | M§4, M§10.1, M§11.2 | Multiple causal edges, connection incarnations and stream ranges |
| R15 | Environment, time source, measurement kind and completeness are independent | M§10.2, M§11.3–11.4 | Typed clock/quality metadata; nulls for unavailable observations |
| R16 | Explicit qualification mode and capture failure stop behavior | M§6.2, M§9.10, M§10.2 | Readiness/health contract and mode-dependent dispatch gating |
| R17 | Self-contained fixtures, independent oracles and reproducibility | M§6.3, M§12.1, M§13.2–13.5 | Offline fixture pack, independently authored bytes and Python exact arithmetic |

Dependency order is units/identity → instrument economics → messages/events → commands/reports → planning/risk and status projections → integration/evidence. Complete book commits must precede implied validity; private fills plus public-depletion reconciliation must precede repeated waves. Native/displayed rule profiles must be fixed before the simulator and engine claim compatible routes. Actual GCP mirroring must precede captured qualification, but is not a prerequisite to this task. Optional external samples cannot gate the synthetic foundation. [M: M§12.1–12.2]


## 4. Assumptions, unresolved decisions and technical risks

### 4.1 Approved technical basis and decomposition assumptions

The user has approved the overall technical direction and architecture. The technical choices below are retained; this revision asks for review of their allocation and delivery gates, without reopening or changing them.

1. **[D] Task boundary:** this first task establishes executable contracts/build primitives, rather than implementing the master’s entire week-one vertical path. The master does not explicitly define the user's Phase A/Task 1 breakdown. The requested 1A/1B/1C decomposition now distributes that same foundation across incremental delivery and comprehensive qualification.
2. **[D] Ownership:** execution workstream owns engine core/OMS/risk/scheduling as well as data/recipes; simulator owns exchange authority; infrastructure/API owns transport/evidence. No fourth engineering authority is introduced.
3. **[D] Platform and pins:** Linux x86-64 and the explicit conservative toolchain/dependency versions in [Task 1A §4](01a-core-foundations.md#4-repository-build-and-ownership) are acceptable. Resolve actual archive/image hashes while implementing bootstrap; substitutions require a documented pin update, not a silent local version.
4. **[D] LAB representation choices:** 10^-8 Money, per-instrument quote scale 0–12, reduced i64 rationals, closed policy tags, cross-segment native-strategy rejection, handshake sequence-zero exception and LAB MD format remain the task-level decisions covered by the approved overall direction, not master-established details.
5. **[D] Startup formats:** JSON-only runtime manifests and a restricted synthetic contract fixture universe are sufficient now; full product data and historical imports follow their own implementation work.

### 4.2 Open items and their blocking boundaries

| Item | Owner and decision due | Default/recommendation and blocker |
|---|---|---|
| Review of the 1A/1B/1C decomposition and authorization to implement | User before Task 1A code | Overall technical direction/architecture already approved; this revision is for decomposition review only and makes no application changes |
| Native SBE subset's exact revision/templates/offsets/nulls and reviewed vectors | Engine, simulator reviewer, before native adapter/publisher code | DOCUMENTED_SUBSET with retained official provenance; blocks native conformance/integration, not LAB foundation |
| Resolved toolchain/container/dependency archive hashes | Foundation implementer at step 1A.1 | Measure and commit hashes; blocks G1A reproducible build evidence and eventual full acceptance until resolved |
| Complete product-specific rule/allocation parameter files | Engine economics owner and simulator before each family task | Retain master's LAB policies/negative cases; no automatic generic fallback for unsupported policy |
| GCP project/zone/quota, IAM and NSI deployment capability | Infrastructure before cloud deployment | Explicitly provision real prerequisites; no bearing on offline Task 1 acceptance |
| API TLS certificates/token provisioning and LAB run credentials | API/infra and simulator before network services | Secret references only in immutable config; loopback/tunnel default; no production financial credentials |
| Pool/queue/spool sizes and heartbeat thresholds under actual load | Each component owner before qualification | Defaults here are starting bounds; measure high-water/stop behavior, update validated run manifests |

No unresolved item permits an engineer to change a frozen unit or invent a missing economic policy. The listed native/cloud items remain explicit future implementation dependencies. Core representation decisions retain the approved technical direction; incremental releases and their consumer acknowledgement follow [§2.4](#24-incremental-subtasks-and-release-principle) rather than waiting for all of Task 1.

### 4.3 Principal risks and mitigations

- **Contract breadth can turn into premature implementation.** Keep pure representation/validation/codecs in Task 1; future behavior is marked [F] and must earn its own runtime tests. Avoid generic buses, expression engines or universal policy executors.
- **Shared code can conceal a common bug.** Share definitions and encodings, but independently author oracle arithmetic/bytes and matcher discovery. Encoder/decoder round trips are secondary evidence.
- **Rational intermediates or fixed scales may reject large configurations.** Validate envelopes before a run and fuzz extremes. Report unsupported representation; do not introduce hidden floating-point fallback. Increase supported bounds only with reviewed math/codec tests.
- **Private/public races can reuse liquidity or release risk early.** Keep execution certainty, economic posting completion and public reconciliation separate; watermark vectors and conservative opaque conflicts are mandatory.
- **Session replay can confuse delivery and economic identity.** Keep wire sequence, original report sequence, execution ID, correction version and connection incarnation separate, including across reconnects.
- **Static versus dynamic catalog changes can invalidate jobs incompletely.** Freeze static hashes per run and define affected-component additive UDS commit barriers; include catalog/version refs in every job/report/view.
- **A bounded working set can be large despite small queue counts.** Queue handles rather than maximum records; compute worst-case pool bytes, use explicit admission and publish occupancy. Do not copy 8,192 full candidates into every queued job.
- **Measurement quality may be overstated.** Keep clock mappings, environment, measured/logical time, truth/observable joins and packet/trace completeness orthogonal; absence remains null with reason.
- **Empty repository offers no proven build baseline.** Resolve toolchain/source pins and run offline Linux CI before expanding modules. A successful spec review does not establish performance.

The overall technical direction and architecture are approved; this decomposition remains submitted for review, and implementation has not begun or been authorized by this update. Eventual Task 1 completion still requires every A01–A14 criterion at G1C. G1A and rolling 1B releases enable earlier work against stable subsets, with the native-layout audit and first real network/capture integration explicitly assigned at incremental and final handoffs.

## 5. Document ownership and review navigation

- [Task 1A — Core Infrastructure and Financial Foundations](01a-core-foundations.md): build, units/identity, immutable instruments/policies/configuration and G1A.
- [Task 1B — Shared Contracts, Protocols and Observability](01b-shared-contracts.md): candidate/events/execution/API contracts, LAB codecs, queues, evidence and G1B.
- [Task 1C — Verification, Compatibility and Cross-Workstream Handoff](01c-validation-handoff.md): all fixtures/methods, unchanged A01–A14 acceptance conditions, compatibility, handoff and G1C.

Each document contains its owned technical scope, implementation plan, checks, dependencies and handoff requirements. Material changes update the owning document and affected consumers together. This overview supplies shared authority and an index; it is not a fourth implementation subtask or a duplicate protocol specification.
