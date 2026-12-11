# AtlasRoute Engineering Specification

**C++ execution infrastructure, implied liquidity and smart order routing · 29 November 2026**

## 1. Project Definition

AtlasRoute is a low-latency C++ execution platform that accepts trading instructions, reconstructs market state, computes implied liquidity, schedules execution and chooses permitted contract or fund substitutes. It operates against an independently implemented simulated exchange with multiple market segment gateways and a fractional-share broker. Google Cloud packet capture and application instrumentation connect each decision to its market inputs, orders, acknowledgements and fills.

All execution is simulated. CME documentation supplies reference behavior; explicit laboratory profiles supply product parameters and facilities that cannot be established from public information. The executable has no production order transport or financial credentials. Public historical samples support decoder and replay experiments; a complete synthetic corpus supports every integrated acceptance test without a university feed or broker account.

**Notation.** Equations use plain text: `x[i]` is an indexed value; `*`, `/`, `^` and `sum` denote multiplication, division, exponentiation and summation. `O(...)` describes computational growth. MSGW means market segment gateway; OME, order matching engine; MDP, Market Data Platform; MBP/MBO, market by price/order; SBE, Simple Binary Encoding; IOC, immediate-or-cancel; DAY, valid for the configured trading session. TWAP and VWAP are time-weighted and volume-weighted execution schedules. `LAB` identifies a simulation choice, including when it uses a real contract's economic specification.

## 2. System Behavior and Operating Model

### 2.1 Integrated execution

A client submits a parent instruction through the external API or an in-process strategy. AtlasRoute converts the mandate into exact exposure units, allocates schedule grants, evaluates valid direct and implied liquidity, selects legal substitutes, reserves risk and sends children to the appropriate simulated gateway or broker. Private reports update one authoritative ledger. Public market events reconcile consumed liquidity before it can be reused.

The required integrated run demonstrates:

1. A spread-source change propagating through deeper implied constructions and changing a route.
2. Simultaneous activity through independently sequenced energy and equity gateways; additional rates and FX profiles exercising their own gateway mappings.
3. Automated large/micro/nano denomination selection, with exact residuals and native price grids.
4. TWAP, static VWAP and adaptive VWAP releasing multiple waves under participation, price and risk limits.
5. A futures/fund mixture with fractional shares, maturity-sensitive exposure tolerances, partial fills and cancellation races.
6. An external client submitting, monitoring, modifying and cancelling a parent through the actual network API.
7. One market event causing multiple children whose complete causal paths are traceable through application records and mirrored packet bytes.
8. A/B, private/public, WebSocket and REST comparisons from the same simulated event history, including deliberately ambiguous correlations.
9. Segment disconnects, data gaps and capture failures producing defined isolation or stop behavior.

### 2.2 Configured bounds

These bounds define admitted laboratory workloads, not CME capabilities or achieved performance.

| Dimension | Default supported envelope |
|---|---|
| Account and authority | One laboratory account; one execution cell and one risk authority |
| Segment model | Four logical segments: energy, equity, rates and FX; independent session state/endpoint per segment; two or more active concurrently |
| Instrument catalog | Up to 128 instruments, including listed strategies, option legs and one fund; profile-selected subsets per run |
| Book depth | Up to 10 retained MBP levels per side; first five searched for ordinary local implied valuation |
| Recipe topology | Up to 256 compiled legal derivations; local composition depth up to two; sparse vectors up to 32 distinct source instruments and 64 price-level resources |
| Strategy legs | Up to 26 for a listed strip; profile-specific ratios and quote/allocation policies; no universal four-leg restriction |
| Implied working set | Up to 8,192 retained candidates; explicit per-event expansion budgets and coverage flags |
| Parents and children | 64 active parents and 256 active children; one unresolved wave per parent and shared-liquidity conflict component |
| Allocation | Up to 12 native action choices and one fractional proxy per wave; 256 nominal exposure atoms; 10,000 deterministic search nodes |
| Schedules | Immediate, TWAP, static/adaptive VWAP; up to 60 bins; bounded timer catch-up |
| Futures/options children | Marketable-limit IOC against native outright or listed-strategy targets; no client-managed multi-leg execution |
| Fund children | Fractional limit DAY buys and inventory-covered sells |
| Persistence | Append-only event/trace records, packet archive and deterministic replay; explicit stop-and-reconcile restart |

The compiler rejects a rule expansion that exceeds representational bounds; it does not silently drop legs. A work-budget limit is different: affected derived coverage becomes partial or unavailable, while direct books and private reports continue. Large parents execute in bounded waves. A single indivisible action larger than the wave envelope is rejected at admission unless the run explicitly configures and validates a larger envelope. Admission returns all applicable limits to the client.

### 2.3 Evidence and execution classes

Keep three independent classifications:

| Field | Meaning |
|---|---|
| `exchange_evidence` | `VERIFIED_TRUE`, `VERIFIED_FALSE`, `UNKNOWN` or `HISTORICAL`, with source, effective dates and exact claim scope |
| `local_support` | Whether a specific decoder, rule or state transition is implemented and tested |
| `execution_profile` | The fully specified LAB rules used by the simulator, with explicit eligibility, generation, allocation and publication parameters |

An unknown real-product generation ceiling does not block development: the LAB profile has a concrete ceiling. A LAB fill does not verify that ceiling on CME. The evidence registry and profile are included in each run manifest, and the report labels the environment once at run level and on exported results.

## 3. High-Level Architecture

`atlas-engine` has five thread roles:

- **Market/order I/O reactor:** UDP A/B receivers, independent gateway TCP connections, broker connection and WebSocket/REST observation clients. It frames bytes and records local observation times.
- **Core owner:** complete book commits, implied refresh, strategy callbacks, scheduler grants, reservations, parent/child lifecycle and ledger. It establishes one total application order.
- **Planning worker:** bounded search on immutable owned snapshots; it returns proposals and cannot mutate books or risk state.
- **Control/API reactor:** HTTP/SSE connections, authentication, JSON parsing, bounded command queues and publication of immutable status views. It cannot call mutable engine internals.
- **Artifact writer:** drains binary journal/trace queues. No SQL, upload or synchronous disk flush occurs on the routing path.

`atlas-marketlab` runs separately. It contains a deterministic event scheduler, independent matching books, gateway/session models, a fractional broker, market participants and feed publishers. The router observes only protocol messages. Hidden truth identifiers exist solely in a validation dataset and are never made available to trading decisions.

The collector captures GCP-mirrored traffic, builds packet/message indexes and joins application traces. Offline Python reference implementations validate exact arithmetic, allocation and matching. Virtual-clock tests and real-socket runs use the same state reducers: virtual runs prove deterministic behavior; real-socket runs measure actual application/network behavior under the configured simulated market.

## 4. Architecture and Causal Flow

```mermaid
flowchart TB
  CLIENT[External user or trading algorithm] --> API[HTTP and SSE API reactor]
  subgraph ENGINE[Execution VM - atlas-engine]
    API --> CORE[Core owner - parent state risk and ledger]
    IO[Market and order I/O reactor] --> BOOK[Complete direct and implied books]
    BOOK --> IMP[Incremental recipe valuation]
    BOOK --> STRAT[Direct or normalized strategy callback]
    IMP --> STRAT
    STRAT --> CORE
    CORE --> SCHED[TWAP VWAP grants]
    SCHED --> PLAN[Immutable planning worker]
    IMP --> PLAN
    PLAN --> CORE
    CORE --> IO
    CORE --> TRACE[Journal and causal trace writer]
    CORE --> API
  end
  subgraph MARKET[Market VM - atlas-marketlab]
    GW[Independent energy equity rates FX gateways]
    MATCH[Single-owner simulated OME and resting books]
    GEN[Seeded participants and scripted events]
    BROKER[Fractional broker]
    PUB[Binary A/B and WebSocket REST publishers]
    GW --> MATCH
    GEN --> MATCH
    BROKER --> MATCH
    MATCH --> PUB
  end
  IO <--> GW
  IO <--> BROKER
  PUB --> IO
  MIRROR[GCP NSI Packet Mirroring] --> CAP[Collector - PCAPNG and byte indexes]
  TRACE --> CAP
  CAP --> QUERY[Parquet DuckDB and analysis report]
  CAP --> GCS[Private Cloud Storage archive]
```

```mermaid
sequenceDiagram
  participant U as External client
  participant C as Core owner
  participant I as Market I/O and ticker plant
  participant P as Planning worker
  participant G as Simulated gateway and OME
  U->>C: Validated versioned parent command
  G->>I: A/B matching event
  I->>C: Committed views and causal IDs
  C->>P: Schedule grant and immutable candidate snapshot
  P-->>C: Feasible proposal and coverage status
  C->>C: Revalidate and reserve
  C->>G: Independent children through owning sessions
  G->>G: Match current resting books atomically per native order
  G-->>C: Ack, fills, cancel or reject
  G->>I: Public depletion and trade events
  C-->>U: Sequenced status, executions and residuals
```

A scheduled decision links to its timer and every view actually used. One event can cause many children; a child can depend on several events. The trace is a directed acyclic graph, not a single “last tick” identifier. Rejected and unsent children remain represented.

## 5. Components, State and Interfaces

### 5.1 Responsibilities

| Component | Concrete responsibility | Implementation owner |
|---|---|---|
| Reference/rule loader | Signed legs, quote conventions, multipliers, ticks, states, segment mappings, eligibility evidence and compiled legal recipes | Engineer A |
| Binary feed adapter | Bounds-checked SBE subset, redundant-copy arbitration, complete-event commits, gaps and snapshot recovery | A |
| Ticker plant | Separate explicit/disseminated/local books, provenance, incremental invalidation and coverage | A |
| Exchange laboratory | Independent matching, segment sessions, event scheduler, broker and feed publication | Engineer B, rule review by A |
| Core/OMS/schedulers | Application order, commands/reports, lifecycle, grants, TWAP/VWAP and replay | B |
| Allocation and risk | Denomination baseline, shared-resource integer search, fractional allocation, exact ledger and partial-state risk | Engineer C |
| External API | Protocol/server/client, status stream, idempotency and command integration | Engineer D, core contract with B |
| Capture and analytics | GCP deployment, PCAPNG, packet/message joins, latency/correlation reports and artifact sealing | D, hooks supplied by all owners |

### 5.2 Reference and market-data contracts

`InstrumentSpec` contains a namespaced ID/epoch, product, maturity, settlement, currency, multiplier, lot/share step, tick schedule, signed legs, quote policy, allocation policy, segment and recipe IDs. Real imported security IDs remain in a separate namespace; laboratory IDs never masquerade as exchange IDs. A market segment routes a security to its owning engine; different segment gateways are not alternative venues for the same contract.

The loader validates the complete catalog before opening a run. Trading-state and eligibility updates can invalidate recipes intrarun. Changing static leg ratios or fund holdings requires a run fence and new configuration epoch. Recognized option UDS creation is the bounded additive exception: only existing legs and supported shapes are accepted; the affected component pauses while its definition and recipes commit under a new catalog epoch. Other components may continue, and old jobs referencing the changed epoch are invalidated. `RuleEvidence` stores a source URL, retrieval date, hash when bytes are retained, effective interval and claim scope. Daily Security Definition eligibility and intraday market status are distinct inputs.

The native-format adapter implements packet/message framing and the selected definition, MBP, trade, security-status and snapshot layouts. Template IDs, null semantics and field extensions come from the pinned schema/layout manifest. Unknown material messages invalidate their affected scope; if the securities cannot be identified, invalidate the channel. Only documented non-book messages can be skipped by length. Keep physical A/B observations before deduplication; canonical keys include run, channel, reset epoch and sequence. Different payloads for an alleged duplicate are an integrity error.

Commit complete matching events, including events spanning packets. A gap unrepaired by the other path invalidates dependent views. Snapshot recovery buffers successors up to a configured bound, installs a sequence-consistent snapshot, then applies successors in order; overflow restarts synchronization. The LAB recovery transport implements this contract without claiming CME recovery certification. [MDP arbitration](https://cmegroupclientsite.atlassian.net/wiki/spaces/EPICSANDBOX/pages/457672396), [MDP recovery](https://cmegroupclientsite.atlassian.net/wiki/spaces/EPICSANDBOX/pages/457325847).

Direct and disseminated-implied MBP remain separate; MBO is not used by the client. CME MBO does not carry implied orders, and aggregated implied MBP does not reveal exact originating resting orders. Simulator order-level truth remains internal to its matcher. [Implied book](https://cmegroupclientsite.atlassian.net/wiki/spaces/EPICSANDBOX/pages/457422235), [MBO contents](https://cmegroupclientsite.atlassian.net/wiki/spaces/EPICSANDBOX/pages/457605721).

### 5.3 Execution and risk contracts

```text
Book.commit(event) -> valid view version and causal IDs
Implied.refresh(changed_leaves, budget) -> candidates and coverage
Scheduler.grant(parent, timer, observed_volume) -> versioned grant
Planner.choose(grant, views, capabilities, positions) -> proposal
Risk.reserve(proposal) -> all-or-nothing reservation or rejection
Session.submit(authorized_child) -> transport outcome
OMS.apply(report) -> ledger, unresolved quantities and feedback
API.apply(command) -> committed command result and public version
```

Parent mandates are `CLOSE_INSTRUMENT`, `TARGET_EXPOSURE` and `EXECUTE_LISTED_STRATEGY`. Closing requires the named held instrument; a substitute does not close it. An exposure parent permits only its declared equivalent class or fund proxy. A listed-strategy parent preserves its signed leg vector. Every parent includes direction/quantity, allowed instruments, schedule/calendar, benchmark, price/participation guards, residual tolerance, cash/margin/gross limits and deadline policy.

Lifecycle, pending cancellation and execution certainty are separate fields. A partially filled active child can also be cancel-pending. A partial/ambiguous send, disconnect or missing report makes execution certainty `UNKNOWN`; its maximum remaining fillable quantity stays reserved. Duplicate reports post once; corrections reverse identified ledger postings. Native strategy summaries and allocated legs describe one economic execution. Modification uses cancel, confirmed terminal state and a fresh child ID.

The core creates immutable planning jobs only on grant release, reconciliation or an admitted repricing trigger. One outstanding job per parent and fair bounded job ordering prevent floods. Job states are `QUEUED/RUNNING/SUPERSEDED/COMPLETED`; grant states are `AVAILABLE/IN_PLANNING/COMMITTED/RETURNED`. A stale or no-feasible result returns the grant or makes it available with a bounded retry timer. Existing grants wake on price/state improvement; they must not suppress both retries and future release indefinitely.

A worker result is revalidated against parent version, deadline, run, capabilities, prices, source capacity and risk. Exact revalidation may accept a newer book; equality of view versions is a fast path, not the only valid path. Log replan rate and oldest grant age. Cancellation or amendment invalidates old jobs before any new child authorization.

### 5.4 Failure and restart

Separate bounded queues carry stop/cancel/status controls. Before sending the first byte of a new frame, the I/O reactor observes the current dispatch fence. A partially written frame must finish or the connection must close; control frames cannot interleave its bytes. The reactor acknowledges its exact send cursor before a stop becomes committed. Already submitted bytes remain possibly sent.

Journal enqueue is asynchronous. A crash marks the run incomplete; no automatic restart resubmits orders from a partial journal. Old authorizations expire by boot/run epoch. A new run requires simulated gateway ledger reconciliation, cancellation/reset acknowledgement and a new-run barrier. Replay disables sending and reproduces reducer outputs from the logged input order, timer firings, chosen A/B copies, worker results/work counts and configuration hashes. Packet-only replay lacking those inputs is a different, explicitly incomplete reconstruction.

## 6. Technology, Deployment and Data Inputs

### 6.1 Implementation stack

| Layer | Choice and rationale |
|---|---|
| Runtime | C++20, Linux, CMake and a pinned compiler; Boost.Asio/Beast for socket, HTTP and WebSocket code |
| Numerics | Signed scaled integers, checked 128-bit intermediates and rational exposures; no floating-point money or contract quantities |
| Market protocol | Pinned CME SBE layout subset; versioned LAB extension envelope for simulator-only controls and metadata |
| Order protocol | Length-prefixed versioned LAB binary messages; independent directional sequence domains per session |
| API/configuration | JSON API and OpenAPI 3.1 contract; versioned JSON/YAML immutable run manifests |
| Verification | CTest, sanitizers, fuzz targets and independent Python rational/exhaustive oracles |
| Packet recording | dumpcap/libpcap, full-length PCAPNG rotation and capture health statistics |
| Analysis | Batch Parquet importer, DuckDB views and a read-only HTML report; one writer per artifact set |
| Cloud | GCE, NSI Packet Mirroring direct mode and private Cloud Storage; reproducible deployment module |

### 6.2 Google Cloud topology

Use three Linux VMs in one project and zone: execution at an initial 8 vCPU/32 GiB, market at 4 vCPU/16 GiB, collector at 4 vCPU/16 GiB with a bounded disk spool. These are starting configurations, validated by workload measurements. The engine and market use a consumer VPC; the collector uses a producer VPC, instance-group backend and supported internal passthrough load-balancer/deployment chain. Configure project-level NSI profiles/groups, IAM, collector health checks, UDP/6081 and encapsulation MTU according to the deployed NSI topology. [NSI tutorial](https://docs.cloud.google.com/network-security-integration/docs/tutorial/out-of-band-integration-tutorial), [Security profiles](https://docs.cloud.google.com/network-security-integration/docs/security-profiles-overview).

Mirror both directions at the execution VM boundary and archive original GENEVE frames. Source metadata and collector arrival time have separate fields. A capture-ready probe is required before measured execution. One collector serves the run; its failure invalidates captured qualification. [NSI overview](https://docs.cloud.google.com/network-security-integration/docs/out-of-band/out-of-band-integration-overview), [GENEVE format](https://docs.cloud.google.com/network-security-integration/docs/understand-geneve).

Use separate UDP unicast A/B streams in GCP. Cloud Multicast has access, machine and hybrid-connectivity restrictions; it is unnecessary for the laboratory's redundant-feed semantics. The receiver also supports a local multicast test binding. A GCP project with billing, sufficient quota and permission to deploy the mirror is needed for the cloud acceptance run; local development has the identical application topology. An unavailable cloud capability produces a deployment failure with its exact prerequisite, not a software-generated substitute labelled GCP mirroring. [Cloud Multicast](https://docs.cloud.google.com/vpc/docs/multicast/overview).

The API binds to a private interface, with TLS or an authenticated development tunnel. Order and LAB feed endpoints are private and accept only the configured run/account credentials. Capture of plaintext LAB traffic is deliberate within the isolated VPC. Artifact buckets are private, and capture retention is explicit. VPC Flow Logs are supplementary diagnostics, not a full packet recorder. [Flow Logs](https://docs.cloud.google.com/vpc/docs/flow-logs).

### 6.3 Public resources and self-contained input corpus

The default dataset is generated from the checked-in catalog, documented layouts, deterministic seeds and event scripts. It contains complete definitions, book snapshots, incrementals, trades, state changes, A/B copies, gateway reports and broker/WS/REST events. Every supported family has golden positive and negative fixtures. The simulator is a complete producer of the feeds used by AtlasRoute, not a dependency on a commercial feed emulator.

CME's public production directory lists `templates_FixBinary.xml`, versioned templates and `secdef.dat.gz`. Use a deterministic acquisition command that records source, retrieval time, content hash and schema coverage. Directory availability does not prove a particular file was successfully downloaded or that its definitions establish intraday status. The default source-controlled `DOCUMENTED_SUBSET` manifest pins the official field layouts and independently reviewed bytes; an acquired XML schema can validate or replace its generated accessors only after compatibility tests. Current-schema conformance is a recorded build capability, not a prerequisite to the LAB protocol. [CME production files](https://www.cmegroup.com/ftp/SBEFix/Production/), [Schema documentation](https://cmegroupclientsite.atlassian.net/wiki/spaces/EPICSANDBOX/pages/457225459), [Independent decoding example](https://cmegroupclientsite.atlassian.net/wiki/spaces/EPICSANDBOX/pages/457638169).

A publicly downloadable Databento GLBX.MDP3 futures MBP-10 CSV sample is an optional historical input. The provider's sample link returned a CSV header and ESZ5 records dated 22 September 2025 without credentials during research. It contains normalized receive/event timestamps, sequences and ten-level books; it is not raw MDP packet capture, paired A/B observations or private fills. Bound the download by an explicit experiment size, retain provider terms and provenance, and import it through a separate normalized-replay adapter. Use it to exercise price/depth distributions, symbol mapping and replay throughput. Do not infer counterfactual fills or broker/private latency from it. [Provider sample page](https://databento.com/tick-data), [GLBX.MDP3 MBP-10 sample](https://hist.databento.com/v0/dataset/sample/download/glbx.mdp3/mbp-10?sample_type=futures).

Actual binary A/B packets, private execution reports, delayed WebSocket updates and REST snapshots for latency comparison all come from the shared simulated matching events. Section 9 specifies their publication behavior; Section 11 specifies correlation and timing interpretation.

Official CME historical samples also support independent import checks: the [Market Depth catalog](https://cmegroupclientsite.atlassian.net/wiki/spaces/EPICSANDBOX/pages/457091894/Market%2BDepth) links [WTI depth](https://www.cmegroup.com/market-data/datamine-historical-data/files/xnym_md_a6a_fut_20200312-r-00064.gz), [ES spreads](https://www.cmegroup.com/market-data/datamine-historical-data/files/xcme_md_es_fut_spd_20200312-r-00297.gz) and [date-matched definitions](https://www.cmegroup.com/market-data/datamine-historical-data/files/secdef.dat_20200312.gz) for 12 March 2020. They are compressed decoded historical FIX artifacts, not original UDP packets. The links and gzip responses were verified; their complete decoded contents were not audited here. Implement a small historical FIX importer only for the fields already represented by the internal model. The default generated corpus remains sufficient when an external download fails. A genuine CME PCAP sample is not assumed: CME's [Packet Capture Dataset](https://cmegroupclientsite.atlassian.net/wiki/spaces/EPICSANDBOX/pages/457323061/Packet%2BCapture%2BDataset) describes S3 and Data Sales arrangements.

All import manifests record origin, retrieval time, source window, format, hashes, transformation version, rights reference and complete-file versus bounded-prefix status. A truncated prefix ends at the last complete usable event. Historical observation mode preserves original timestamps separately from current replay emission/arrival. It supports book/decision analysis, not ground-truth private fills for hypothetical orders. Interactive synthetic mode is the execution-validation baseline; it never overwrites depleted liquidity with an unrelated historical snapshot.
## 7. External Trading API

### 7.1 Service boundary and ownership

Expose a versioned HTTP/JSON API for external trading algorithms and command-line clients, with Server-Sent Events (SSE) for instruction and order updates. Commands enter the same parent scheduler, planner, risk authority and OMS used by in-process strategies. The API cannot submit a child directly to a gateway or bypass exposure limits.

A small Boost.Beast API adapter runs on its own bounded executor/thread in the engine process. It authenticates, validates request syntax and converts JSON into owned command envelopes. A bounded command queue feeds the single core owner; a response queue returns admission results and immutable projections. The core applies commands in its total event order alongside fills, timers and book events. The API executor never reads mutable books or changes balances. Defaults are a 64 KiB request body, 32 connections, a 1,024-command queue, 10,000 retained public events and 1 MiB pending bytes per subscriber; all are configuration fields; overload returns a defined error instead of blocking market-data handling.

Bind to loopback by default and use an SSH tunnel for remote clients. An explicitly configured private-network listener uses TLS and firewall restrictions. Per-client random bearer tokens grant `read` or `trade` access to the one simulation account; no OAuth authorization server or user-management service is required. Tokens appear only in the Authorization header, not URLs, logs or packet-analysis exports. Token authentication does not expose production financial connectivity. [Bearer-token transport considerations](https://www.rfc-editor.org/rfc/rfc6750.html).

Publish an OpenAPI document, JSON schemas and a minimal Python client that demonstrates submit, snapshot, event resume and cancel. JSON decimal quantities/prices and potentially large counters are strings; integer/rational conversion occurs before core admission. Reject NaN, infinity, unsupported precision and unknown material fields. [OpenAPI specification](https://spec.openapis.org/oas/v3.1.1.html).

### 7.2 Resources and endpoints

| Method and resource | Semantics |
|---|---|
| `GET /v1/run` | Run ID, epoch, clock mode, active catalog/profile hashes, environment and service readiness |
| `GET /v1/instruments` | Supported instrument IDs, definitions, quantity/price units, segment, current market state and capability evidence |
| `POST /v1/instruments/definitions` | Request a bounded recognized option UDS; return creation command/ID, with tradability confirmed only after public definition commit |
| `POST /v1/instruments/{id}/rfq` | Request activation under the instrument's RFQ lifecycle; no order or risk bypass |
| `POST /v1/instructions` | Validate and create an immediate/TWAP/VWAP parent instruction |
| `GET /v1/instructions/{id}` | Current lifecycle, original and remaining target, configuration version, fills, working/unknown quantities, grants, deficits and reason codes |
| `GET /v1/instructions/{id}/configuration` | Editable parent specification and configuration ETag |
| `PATCH /v1/instructions/{id}/configuration` | Conditionally amend the quiescent instruction using `If-Match` |
| `POST /v1/instructions/{id}/pause` / `resume` | Pause releases, cancel/reconcile working children, then enter PAUSED; resume only after risk/state revalidation |
| `POST /v1/instructions/{id}/cancel` | Stop new releases and request cancellation/reconciliation of all remaining children |
| `GET /v1/instructions/{id}/orders` | Paginated child lifecycle, quantities, fills, session identity and causal references |
| `GET /v1/snapshot` | A coherent account/instruction/order projection plus the event cursor defining its cut |
| `GET /v1/events` | Resumable SSE stream of instruction, order, fill, risk and service-state changes |
| `GET /health/live`, `GET /health/ready` | Process health versus readiness to admit instructions; readiness includes required feed/capture/simulator state |

The control API operates on simulation-run IDs. It does not create a new exchange run, erase simulator positions or silently reset failed state. Experiment startup/reset remains an explicit administrative operation with a cancellation/reconciliation barrier.

### 7.3 Submission schema

A target specifies a mandate and a catalog-defined exposure basis; the client does not choose undocumented contract conversion ratios. `CLOSE_INSTRUMENT` requires named held contract quantities, while `TARGET_EXPOSURE` may use approved substitutes. `EXECUTE_LISTED_STRATEGY` identifies the listed strategy and preserves its signed leg vector. Schedule times in socket mode use UTC timestamps; the engine maps them once to its run clock. Virtual-mode clients use the separately documented simulation-time representation and cannot mix the two clock domains.

Instrument-definition requests contain run ID, client definition ID, product group, supported shape and a list of `{instrument_id, side, ratio}` legs, with ratios as positive integer strings. Only existing catalog legs and bounded recognized shapes are accepted. RFQ requests contain run ID and a client request ID; the target instrument is in the URI. Both commands use the same core serialization, idempotency and segment adapter as other controls. Creation returns `202` with command/definition identity; the instrument becomes tradable only after the public definition and capability event commits. These controls never authorize an order.

Example request body for a simulated S&P exposure parent:

```json
{
  "run_id": "run-001",
  "client_instruction_id": "strategy-a-0007",
  "mandate": "TARGET_EXPOSURE",
  "direction": "BUY",
  "target": {
    "exposure_basis": "SIM:SP500:DEC26:NANO",
    "quantity": "127"
  },
  "allowed_instruments": [
    "SIM:ES:DEC26",
    "SIM:MES:DEC26",
    "SIM:NES:DEC26"
  ],
  "schedule": {
    "algorithm": "TWAP",
    "start_time": "2026-11-30T15:00:00Z",
    "end_time": "2026-11-30T15:10:00Z",
    "calendar_id": "SIM:US_EQUITY_SESSION",
    "max_wave_progress": "27"
  },
  "limits": {
    "price_guards": {
      "SIM:ES:DEC26": "7001.00",
      "SIM:MES:DEC26": "7001.00",
      "SIM:NES:DEC26": "7001.00"
    },
    "max_fee_usd": "20.00",
    "max_simulated_margin_usd": "20000.00",
    "max_participation": "0.05",
    "participation_basis": "SIM:SP500_EXPOSURE_VOLUME",
    "max_terminal_residual": "0"
  },
  "completion_policy": "CANCEL_REMAINDER_AT_END"
}
```

Send `Authorization: Bearer ...` and `Idempotency-Key: ...` with every mutation. Prices and limits above are illustrative simulator inputs, not current quotes, fees or margin requirements. VWAP additionally names its benchmark, volume-profile library and permitted missing-forecast behavior. A proxy-enabled parent names a validated substitution profile containing factor scenarios, cumulative tracking tolerance, fractional share step and the transient risk envelope; arbitrary uploaded coefficients cannot bypass profile validation.

The core returns `201 Created` only after it has admitted and created the parent in its ordered state. Include `instruction_id`, `run_id`, configuration version, current state, causal command ID and event cursor. Creation confirms acceptance of the instruction, not any order execution or eventual completion. The laboratory journal is asynchronous: this response is not a claim of crash-durable live execution.

### 7.4 Idempotency, errors and retry

Scope idempotency by run epoch, authenticated client, HTTP operation/resource and key. The core atomically records the key, canonical normalized body and semantic-header hash (including the original If-Match) and command outcome with the associated state transition. A matching committed key returns its stored outcome before evaluating current ETag, state or risk. Repeating the same semantic request returns the original outcome; reusing the key with different semantics returns `409 IDEMPOTENCY_CONFLICT`. A client instruction ID is additionally unique within that client/run. Keep a bounded 100,000-entry mutation-key table for the run; never evict an active-run mutation key and risk executing it twice. At capacity, refuse new mutations except reserved safety-control keys, while duplicate lookups still work. Deduplication survives reconnects during the run; a crashed run does not silently resume under a new epoch.

A transport timeout or client disconnect does not cancel an admitted instruction. Retry with the same idempotency key, or query the returned instruction ID. Do not generate a new key merely because the response was lost. Queue-full rejection occurs before admission and returns `503` with retry guidance. Request syntax errors use `400`; unsupported instructions/precision use `422`; failed configuration preconditions use `412`; rate limits use `429`; expired run/cursor access uses `410`. Financial or capability refusal returns a stable machine-readable reason and the affected field. Use `application/problem+json` with `type`, `title`, `status`, `detail`, `instance`, `code` and `run_id`, omitting secrets. [HTTP semantics](https://www.rfc-editor.org/rfc/rfc9110.html), [Problem Details](https://www.rfc-editor.org/rfc/rfc9457.html).

### 7.5 Amendments and cancellation races

Pause enters `PAUSE_REQUESTED`, stops new grants, fences unsent work and cancels/reconciles existing children using the same controls as cancellation. It becomes `PAUSED` only when all children are terminal and public-liquidity holds are reconciled. PATCH requires PAUSED state; amend that parent, then explicitly resume it; a pause timeout leaves its unresolved commitments visible. Pause does not stop the original schedule clock or deadline. Resume revalidates remaining target, schedule window and risk and applies bounded catch-up; a deadline extension requires an accepted explicit amendment.

The configuration resource has a strong ETag covering only its representation; fills do not mutate that ETag. A PATCH requires the current `If-Match` value and an idempotency key. The core checks both atomically with the proposed changes. Changing mandate, direction, exposure basis or instrument identity requires a new instruction. Target quantity, future schedule parameters, price guards, approved substitute selection and limits may be amended only in PAUSED state with no child working or possibly sent. This makes the effective boundary explicit; it does not retroactively change a previously sent order.

Before accepting an amendment, validate the prospective target against confirmed progress and all lifetime expenditures, validate the new window and capabilities, and ensure no unreconciled wave remains. Reject a target below confirmed progress or a limit already consumed. On acceptance, increment the configuration version, invalidate unsent planner jobs, return their grants and recompute the future schedule. Rejection leaves configuration and grants unchanged. A result from an older planner job cannot create children under the new configuration.

Cancel is a monotone command and does not require the latest configuration ETag. Once the core applies it, the parent enters `CANCEL_REQUESTED`, creates no new grants, invalidates queued/planning work and fences its unsent intents at the I/O owner. Already partially written or possibly submitted children remain committed. Send venue/broker cancels and status requests through reserved control capacity. Return `202 Accepted` while this is in progress, after the core commits the command. Include a command ID and the instruction/status URI; retries with its key return the same command identity, while GET reflects the latest state. A fill ordered before or during cancel processing remains valid; it is posted exactly once. The parent is terminal only after every child is resolved, with a final outcome such as `FILLED`, `CANCELLED_WITH_RESIDUAL`, or `FAILED_WITH_RESIDUAL`. An unresolved child remains visible as cancel-pending/unknown; a timeout never turns it into a canceled child.

The core's total command/report order resolves concurrent amend, cancel and fill operations. If cancel commits first, a subsequent amendment conflicts with the canceled state. If a fill arrives after an amendment request but before its core application, the amendment is checked against that updated state. API acceptance never implies that a cancel prevented all subsequent fill reports.

### 7.6 Coherent snapshots and resumable events

`GET /v1/snapshot` is serviced at a core sequence cut. Its immutable response includes account balances/positions, instructions, unresolved children, capture/feed readiness, applied core sequence and the last public API event cursor at that cut. The event cursor contains run ID, epoch and a monotone API event sequence. It is not an exchange sequence number or a promise that unrelated filtered events are contiguous.

After obtaining a snapshot, connect to `/v1/events` with its cursor in `Last-Event-ID` or the documented `after` parameter. Deliver all later retained events in order. A reconnect can repeat already seen events; clients deduplicate by cursor. A cursor from another run or one older than retained history returns `410 RESNAPSHOT_REQUIRED`. An overloaded subscriber is disconnected with a gap/resnapshot indication where transport permits; lifecycle events are never silently skipped to keep the connection alive. Trading continues independently of a slow monitoring client.

Example SSE record:

```text
id: run-001:epoch-1:194
event: order.fill
data: {"run_id":"run-001","instruction_id":"ins-0007","child_id":"child-0031","fill_id":"fill-0091","quantity":"2","price":"7000.25","core_sequence":"6412"}
```

Terminate each SSE record with a blank line. Heartbeat comments keep idle connections observable without advancing event state. Programmatic clients send the Authorization header; browser clients use a fetch-based event-stream client when custom bearer headers are needed. [SSE and Last-Event-ID](https://html.spec.whatwg.org/multipage/server-sent-events.html).

### 7.7 API integration and tests

Publish `api_received`, `core_applied`, `instruction_created`, `grant_created`, `plan_returned` and response-delivery stages with the command/instruction causal IDs. Request latency includes its API queue; it is separate from exchange acknowledgement latency. The API's read projections and SSE replay buffer are bounded and carry their freshness/cut metadata.

Test duplicate concurrent submission, lost response/retry, conflicting idempotency bodies, malformed decimal units, stale ETags, amend-versus-fill, cancel-versus-send, late fills after cancellation, snapshot/stream reconnection, cursor expiry, slow subscribers, queue overload and run restart. Use an external client over the actual HTTP interface for the end-to-end test; direct C++ method calls do not validate this API.
## 8. Data Structures and Algorithms

### 8.1 Algorithm choices

Implied sources share liquidity; contracts have indivisible denominations; a fund has maturity-dependent exposure; and outstanding children consume future schedule capacity. Price sorting alone cannot solve their joint allocation.

| Approach | Use in AtlasRoute | Correctness and cost tradeoff |
|---|---|---|
| Price/fee heap merge | Independent equal-size liquidity baseline | Efficient; assumes capacities do not overlap and quantities are interchangeable |
| Ordinary shortest path | Not a general implied solver | Negative prices, multi-input rules and shared resources violate the model needed by ordinary Dijkstra search |
| Unrestricted hypergraph closure | Offline comparison on small fixtures | Broad expressiveness, but cyclic closure and candidate growth make unbounded per-event use unsuitable |
| Compiled recipes with incremental valuation | Online implied engine | Legal topology is checked once; only affected valuations are recomputed; bounded coverage is explicit |
| K-best Cartesian frontier | Large additive-price recipe valuation | Avoids enumerating all level combinations; requires monotone component scores and retains provenance |
| Quantity dynamic programming | Independent exact scalar oracle | Practical for separable small quantities; shared source/risk dimensions expand state space |
| Bounded integer enumeration | Joint online allocator | Exact incumbent feasibility and deterministic work limits; optimality only after exhaustive stated-domain search |
| General MILP / stochastic optimization | Research comparators | Can express richer objectives, but solver behavior and calibration add complexity without improving correctness of this bounded release |
| Conditional volume-profile scheduling | Adaptive VWAP | Explainable inputs and feedback; no stochastic-optimality claim |
| One-variable interval intersection | Fractional fund completion | Exact for the specified linear constraints and fixed order mode; avoids a huge fractional-share dynamic program |

Dynamic hyperpath research and CME-assigned graph patents motivate incremental dependencies, not a claim that AtlasRoute reproduces CME's internal implementation. [Dynamic shortest hyperpaths](https://arxiv.org/abs/1202.0082), [CME-assigned implied graph patent](https://patents.google.com/patent/US10395316B2/en).

### 8.2 Core representations

| Structure | Representation and complexity | Bound and failure behavior |
|---|---|---|
| MBP side | Fixed sorted array; `O(L)` rank update, `O(1)` best price | `L<=10`; unobserved depth is unknown, not zero |
| Instrument economics | Separate exposure vector, quote transform and private leg-allocation/value policy | Checked rational coefficients and precision; unsupported policy fails catalog validation |
| Recipe graph | Compiled acyclic derivations and reverse source-to-recipe adjacency | 256 recipes, depth at most two; excess topology rejected before the run |
| Candidate | Target/side, exact quote, rounded quote/limit, integer target quantum, capacity, provenance, depth and evidence | 8,192 slots, up to 64 primitive level resources per candidate; no silent provenance truncation |
| Dirty work | Epoch-marked queues ordered by dependency layer | Invalidated immediately; incomplete work publishes partial coverage |
| Level frontier | Heap of index tuples, visited tuple set and immutable input labels | Explicit pop/push/memory budgets; no stale candidate reuse |
| Parent/grant/child | Dense slots and stable run-qualified IDs | 64 parents, 256 children; admission rejects overflow |
| Planner job | Owned candidate/resource/risk rows and parent version | 12 native choices plus one proxy; one outstanding job per parent |
| Schedules | At most 60 bins, cumulative targets, timer heap and corrected volume ledger | `O(log P)` timer changes; bounded catch-up |
| Journal/trace | Fixed binary records with owner sequence, stage, clock and links | Bounded per-producer queues; loss changes run validity |

All integer parsing checks overflow before scaling. Store money, price, quantity, shares and exposure in distinct types. Price rounding is side-directed; currency posting follows the configured explicit rounding policy. Example: if `p` and `q` are stored integers with decimal scales `s_p` and `s_q`, money units at scale `s_m` are `round_policy(p*q*10^(s_m-s_p-s_q))`, also applying the instrument's rational multiplier where relevant. A negative exponent means exact division before rounding; it is not an integer truncation instruction. Strategy valuation uses its allocation policy rather than this outright formula indiscriminately.

### 8.3 Exchange rules and laboratory profiles

The implementation covers families through shared quantity, quote, allocation and eligibility modules. A family being algebraically representable does not make every real product implied-enabled. Native binary-template support is a separate manifest from matching-rule support; options/FX fields outside that subset travel in a namespaced LAB schema.

| Required rule family | Implemented behavior |
|---|---|
| SP, SD and AQ calendars | Signed-definition IN and both OUT directions; AQ uses its specified reverse calendar direction |
| BF and CF | Butterfly `A-2*B+C`, condor `A-B-C+D`, legal OUT bundles and BF from two calendars; repeated and split-level sources |
| Listed SA and FS strips | Average quotes, distinct direct-match leg-allocation policies, short ordinary cases and a 26-leg SA stress case |
| Packs/bundles and AI | Current average-price AB direct book; legacy settlement-relative PK policy as a separate LAB fixture; AI implication only under its documented same-tick/leg-count conditions |
| Intercommodity/ratio | Two- and three-product integer ratios, settlement-relative and quantity/quote-ratio-different fixtures; economic conversion and indivisible OUT bundles |
| Options | Calendar, vertical, diagonal, straddle, strangle, double, guts and risk-reversal pairs; short SA/GD groups; RFQ lifecycle, recognized UDS, variable ticks, cabinet and quote-protection cases |
| Mixed-tick rates | SP rounding/improvement, BF split middle-leg fills, BF versus two calendars with private allocated precision and spread-only public representations |
| FX Spot+ | One non-inverted EUR/USD and one inverted USD/CAD futures/link/spot triangle; exact conversion, rounded report quantities and residual ledger |
| Allocation | FIFO, pro-rata, TOP, LMM, split and leveling primitives composing F/A/C/O/K/Q/S/T LAB profiles |

The public spread definitions distinguish quantity ratios from price conventions. In particular, SA and FS both average prices; FS uses settlement-based allocation, while a direct SA trade assigns its price to each leg. An EA quantity ratio need not be its quote ratio. Bind these policies to instrument metadata. [Strategy definitions](https://cmegroupclientsite.atlassian.net/wiki/spaces/EPICSANDBOX/pages/457089763/Spreads%2Band%2BCombinations%2BAvailable%2Bon%2BCME%2BGlobex). SOFR packs use current average-price conventions, not the historical change-from-settlement convention. Their documented standalone book does not imply with outright books; AtlasRoute keeps that negative case. [SOFR packs and bundles](https://www.cmegroup.com/education/articles-and-reports/sofr-futures-packs-and-bundles), [Current versus legacy quoting](https://www.cmegroup.com/articles/2024/using-sofr-packs-and-bundles-in-convexity-trades.html).

#### Product evidence registry

This registry describes the evidence checked on 29 November 2026. Notices establish dated enablement, not observation of current trading infrastructure.

| Product/structure | Verified evidence and its scope | LAB decision |
|---|---|---|
| Listed energy SA, including CL/MCL/QM and specified energy families | Enablement March 1/trade March 2, 2026; the linked list defines product scope | Enable selected listed strips; retain source-specific state and generation fields |
| Energy option SA/GD | SA March 1/2; GD May 31/trade June 1, 2026 | Enable short SA/GD fixtures under the options activation model |
| Equity AQ | IN/OUT documented for named EWF/RS1/RSV/RSG/R2V/R2G families from trade date November 16, 2026 | Separate reverse-sign calendar fixture; do not extend the notice to ES/MES/NES |
| Rates SP/BF extension | Documented effective trade date November 23, 2026 for the named SR3/TI3/SR1/TBF3/ESR/ZQ families | All three pricing/report-shape fixtures |
| FX 6A/6B/6C/6E/6J | Historical reenablement June 26, 2023 for first 12 consecutive months | Research metadata; exact current dated inventory remains unverified |
| ES/MES/NES | Contract sizes are known; this research does not establish their current implied flags/ceilings | Enable exact denomination substitution; no implied eligibility inferred from size |
| Futures UDS | Documented not implied-enabled | Direct trading only; identical payoff to a listed strip does not override this |
| SOFR AB | Public product documentation states no outright/pack implication | Direct book plus analytical comparison; no native LAB AB implication |
| AI average-priced implied structure | Documented same-tick and at-most-four-leg implication conditions; no recursive outright-to-SB/BB construction | Positive four-leg case; negative mixed-tick, greater-than-four and prohibited recursive cases |
| Other unknown real securities | Missing flags, state or unsupported rule | Preserve UNKNOWN evidence; use only fully configured LAB identities for execution |

Evidence: [SA notice](https://www.cmegroup.com/notices/electronic-trading/2026/02/20260223.html), [SA product list](https://www.cmegroup.com/notices/electronic-trading/2025/12/enable-implied-functionality-energy-futures.pdf), [GD notice](https://www.cmegroup.com/notices/electronic-trading/2026/05/20260525.html), [option product list](https://www.cmegroup.com/globex/files/enable-implied-functionality-energy-options.pdf), [AQ](https://cmegroupclientsite.atlassian.net/wiki/spaces/EPICSANDBOX/pages/1913225217), [mixed-tick change](https://cmegroupclientsite.atlassian.net/wiki/spaces/EPICSANDBOX/pages/1929314306), [FX notice](https://www.cmegroup.com/notices/electronic-trading/2023/06/20230619.html), [UDS rules](https://cmegroupclientsite.atlassian.net/wiki/spaces/EPICSANDBOX/pages/457226169), [AI definitions](https://cmegroupclientsite.atlassian.net/wiki/spaces/EPICSANDBOX/pages/457089763).

#### Concrete generation and dissemination configuration

No complete current product-by-product recursive-generation table was established. The 2016 removal notice and January 2017 documentation-history change show why old “second generation” terminology cannot be treated as a timeless product capability. Eligibility attributes do not encode a universal recursion limit. [Historical removal](https://www.cmegroup.com/notices/electronic-trading/2016/11/20161107.html), [Documentation history, page 61](https://www.cmegroup.com/globex/files/historical-client-systems-wiki-revision-history.pdf).

Every simulation profile has explicit values:

| LAB profile | Native construction | Published construction | Display levels and state |
|---|---|---|---|
| `FUTURES_BASE` | Selected legal recipes with direct leaves; composition depth 1 | Depth 1 | Two implied price levels; matching-enabled state required |
| `FUTURES_DEEP` | Same declared topology, composition depth 2 | Depth 1 | Two levels; client searches depth 2 |
| `FUTURES_DISABLED` | None | None | Direct trading remains possible |
| `OPTIONS` | Explicit customer sources only; depth 1 | Same eligible sources | One implied level; RFQ wait 250 ms, active interval 5 s |
| `FX_TRIANGLE` | Explicit customer pair constructions only; depth 1 | Same eligible constructions | Three spot implied levels, two futures/link levels |
| `AB_DIRECT` / restricted AI | No AB implication; AI only permitted constructions | Same rule gates | Violations produce negative fixtures, never automatic deeper closure |

The RFQ times and futures extra-depth profile are chosen experiment parameters. “Three FX levels” means three prices, not three generations. The deep-futures experiment is paired with a depth-one run where the deeper-only opportunity cannot fill. Imported Security Definition attribute 872 bit 19 and market-segment metadata are retained when available; missing data does not become false or unlimited. [Futures definition](https://cmegroupclientsite.atlassian.net/wiki/spaces/EPICSANDBOX/pages/457327569).

Native implied execution and publication are separate: implied sides cannot aggress against each other; crossed or ratio-derived quantities may be executable without being displayed. State changes invalidate implied candidates immediately. The selected opening/reenablement side-effect fixture credits improvement according to its spread rule. [General implied processing](https://cmegroupclientsite.atlassian.net/wiki/spaces/EPICSANDBOX/pages/457095346), [Ratio implication](https://cmegroupclientsite.atlassian.net/wiki/spaces/EPICSANDBOX/pages/457092911), [Side Effect Trading](https://cmegroupclientsite.atlassian.net/wiki/spaces/EPICSANDBOX/pages/457574695).

Production iLink/FIXP, clearing/credit networks, covered-option delta allocation, full cross auctions and BPM/BMG guarantees, unlimited UDS recursion and private product exceptions are not implemented. They are distinct facilities beyond this rule engine; unsupported requests receive a specific rejection. Options, rates and FX family support above remains executable through the shared pipeline.

### 8.4 Implied algebra, quoted price and resource legality

Represent instrument exposure by a sparse vector `a[j]` over dated economic legs. A legal construction delivering `q` target contracts must satisfy:

```text
sum(u[j] * a[j], over component actions j) = q * a[target]
```

Signed `u[j]` specifies actual consumed contract quantities. Separately, a rule specifies its quote function and private fill allocation. For supported affine quote policies:

```text
target_quote = (constant + sum(w[j]*source_quote[j])) / divisor
```

`w[j]` need not equal `u[j]`. The constant may include frozen settlement references. A quote transform is valid only with its documented side selection, multiplier/currency conversion and leg-allocation rule. Each compiled rule proves its exposure identity and verifies that allocated fills respect all consumed resting limits. Algebra alone does not authorize native implication.

For equal-multiplier calendar `S=A-B`:

```text
ask(S) = ask(A) - bid(B)       bid(S) = bid(A) - ask(B)
ask(A) = ask(S) + ask(B)       bid(A) = bid(S) + bid(B)
```

A butterfly IN ask `ask(A)-2*bid(B)+ask(C)` consumes one A ask, two B bids and one C ask. A three-leg average-priced strip consumes one lot of each maturity per strip unit, while its quote is their average. Its premium/tick economics and reported leg prices follow its own policy. Reusing `sum(quantity*quote)` as every strategy's displayed price would misprice the strip. Mixed-tick strategy fills keep private allocated precision even when an outright order at that price would be illegal.

Keep theoretical quote, displayed rounded quote, legal order limit, allocated leg price and economic friction as separate fields. Negative prices are valid. For a general strategy, compare the cash/P&L effect of allocated leg prices against admission references, with multipliers and actual contract quantities; an outright shortcut `quote*multiplier` is used only when the policy establishes it.

Flatten candidate `d` into primitive side/price-level resources. An action unit is a legal integer bundle with `target_quantum[d]`. For `S=2*A-B`, the OUT construction `S+B` delivers two A lots, never half a spread for one A. Let `c[d,r]` be source lots per bundle and `b[r]` available lots:

```text
capacity[d] = min(floor(b[r]/c[d,r]), for c[d,r] > 0)
sum(c[d,r]*x[d], over selected d) + existing_hold[r] <= b[r]
delivered_target_lots[d] = target_quantum[d] * x[d]
```

Repeated source use adds multiplicity even when exposure cancels. A multiplied leg may draw from several price levels: enumerate legal integer lot bundles with distinct level origins. A butterfly using two B lots at different bid levels has two B prices and two B resource entries. Bundle price is converted to the target's quote convention before outward rounding. Keep lineage across book versions; an update does not automatically replenish already consumed capacity.

Classify opportunities as direct, disseminated implied or local derived, independently from actionability `NATIVE_VERIFIED`, `LAB_NATIVE` or `ANALYTICAL_ONLY`. LAB deeper matching is authorized by its configured rule profile. An imported real-data profile never turns an unverified deeper construction into a claimed executable CME route. AtlasRoute sends the native target/listed-strategy order; it does not submit separate legs and call them atomic.

Opaque disseminated implied liquidity is an alternative mode within its conflict component: choose that opaque candidate or a known-origin portfolio, not their sum. This conservative overlap rule can forgo liquidity but prevents double counting without inventing hidden origins.

**Shared-capacity example.** Direct A ask is 100; A-B ask is 1.50 for four lots; B ask is 98.20 for six; B-C ask is 1.10 for three; C ask is 97. The shallow A path is 99.70 and the deeper one 99.60. Both use the four A-B lots. Five A units cost `3*99.60+99.70+100=498.50` in this pre-fee universe: three deep, one shallow and one direct. Three deep plus two shallow is infeasible. The independent matcher must derive this consequence from its own resting books.

### 8.5 Incremental valuation and bounded k-best search

Compile permitted directions and compositions at startup. A derivation is an acyclic tree/DAG even if the overall instrument topology has IN/OUT cycles. Reject self-supporting constructions and canonicalize equivalent sparse consumptions plus quote/allocation policy; retain legitimate repeated source multiplicity. `local_depth=0` for explicit inputs and `1+max(input depths)` for compositions. Exchange generation terminology, local composition depth, displayed level count and profile match depth remain distinct.

For each changed complete event, immediately invalidate dependent candidates, then refresh dirty recipes through reverse adjacency. Quantity-only changes update capacity; price changes update price and rank; state/eligibility changes invalidate all affected constructions. Unaffected recipes retain their view versions.

Small recipe instances use direct bounded enumeration as a reference-friendly fast path. Large strips use a best-first Cartesian frontier over per-input label lists. Each label represents a legal integer source bundle, not a fractional lot. Split-level bundles for a ratio leg are generated with ordered integer partitions and exact capacity checks; identical lot permutations are deduplicated. Leg multiplicities and per-leg label counts have compile-time/profile bounds.

For a buy, sort each list by its contribution to increasing target ask; for a sell, transform to increasing negative bid. The heap key uses the exact affine quote score and a deterministic insertion ordinal. Coefficients, side selection and constant must establish monotonicity: a negative quote coefficient selects and orders the appropriate opposing-side labels. A specialized nonlinear conversion that lacks a proved monotone ordering uses bounded exhaustive enumeration for its small configured domain, not this heap algorithm.

```text
refresh(recipe, immutable_inputs, budget):
    construct sorted legal per-input bundle labels
    push tuple (0, ..., 0); mark visited
    while heap nonempty and work/memory budget remains:
        pop best tuple; charge work even if it will be rejected
        combine exact quote, exposure and sparse source multiplicities
        if state, allocation, bundle and shared-capacity checks pass:
            consider candidate for retained frontier
        for each input dimension:
            advance that index by one
            if in range and unseen: charge push, mark and enqueue
    publish candidates and examined/remaining/truncation counters
```

Do not stop at the first invalid tuple: a later tuple may use a disjoint level and be legal. Do not claim the first K valid quotes maximize executable quantity. Retain both price-ranked and origin-diverse alternatives. Safe dominance requires identical target/capabilities, no worse side-adjusted friction and componentwise no worse resource/risk consumption. Price-only truncation is a heuristic with measurable lost opportunity.

For `m` input label lists, naive enumeration is proportional to their size product. Examining `B` tuples entails `O(B*m*log(B*m))` queue operations; storing/hashing a full m-index tuple for each neighbor adds `O(B*m^2)` work. Sparse provenance and leg allocation add their own per-pop cost. At most `O(B*m)` frontier/visited entries each store `O(m)` indices, subject to the actual memory cap. Producing K legal outputs can require far more than K pops because conflicts and allocation failures discard tuples. Charge label generation, invalid tuples and neighbor pushes to the per-event budget. Start with 4,096 tuple pops and 65,536 frontier/visited entries across the dirty batch, with deterministic per-recipe shares and round-robin continuation. A pending derived view remains unavailable until its declared publication boundary; it never presents pre-change prices as current.

Support up to 26 strip legs without `5^26` enumeration. The default strip examples use three and six maturities, while a 26-leg fixture tests sparse arithmetic, resource accounting and budget behavior. Local N/N+1 experiments use display depth one, simulated matching depth two and client depth two; the FX profile independently exercises three displayed spot price levels without recursive inputs. Full recomputation and exhaustive small-universe oracles use independent algorithms and check both values and coverage policy.

### 8.6 Exact denominations and the common planner

CME's corresponding S&P contracts use ES/MES/NES multipliers $50/$5/$0.50 per point: `100:10:1` nano exposure atoms. Match maturity/settlement and retain different native ticks; the NES outright tick differs from MES/ES. Economic scaling does not make positions fungible. [E-nano specifications](https://www.cmegroup.com/markets/equities/e-nano-equity-index.html), [E-nano FAQ](https://www.cmegroup.com/articles/faqs/faq-e-nano-equity-index-futures.html).

For a released exact target `E`, enumerate `100*n_ES+10*n_MES+n_NES=E`. At `E<=256`, at most three ES counts and 26 MES counts need checking; NES follows from the remainder. Compute each instrument's full depth-prefix cost and apply price, lot, margin and inventory constraints. The full-depth denomination result is a separate baseline; search seeds must be representable by the retained candidate universe and validated there. This small exact denomination baseline supplies useful seeds and a comparator; it is not the complete shared-origin planner.

For 27 units, the feasible nonnegative combinations are 27 NES, one MES plus 17 NES, and two MES plus seven NES. Invented per-contract frictions of $2.60/$0.30/$0.05 make two MES plus seven NES cost $0.95 versus $1.35 all-NES. For 127 units, one ES/two MES/seven NES costs $3.55, versus $3.95 for twelve MES/seven NES. These arithmetic fixtures are not fee estimates.

Define progress per mandate before optimizing. `EXECUTE_LISTED_STRATEGY` measures lots of the named strategy, even if its net outright delta is zero. `CLOSE_INSTRUMENT` measures reduction of the named held inventory and permits no substitute to satisfy that reduction. An approved exposure class defines a signed target direction vector `d` and a rational progress functional `g` with `g(d)=1`; exact substitutes deliver `e*d`, `e>=0`, and contribute progress `e`. The fund uses its frozen nominal `h0` and explicit scenario tolerances. Do not sum calendar/condor leg deltas and call zero a zero-size order. Reject a requested exposure basis without an approved progress mapping. Full position/currency vectors remain authoritative for risk and postings.

The integrated planner uses integer variables for up to 12 native action choices. Each action is a fixed-price source bucket or recipe with linear primitive consumption per legal bundle, and specifies delivered exposure, legal quantity domain, price limit, fees and session. Book-level choices and incompatible alternative modes have explicit constraints. `x[a]` counts legal bundles; delivered progress is `x[a]*target_quantum[a]*progress_per_target_contract[a]`, using the mandate mapping above. Native order quantities and per-contract fees use the delivered contract count, not the bundle count. The predicted bucket-cost model is not a guarantee that the exchange will choose those exact origins or prices; actual matching/reports determine execution cost. Multiple predicted paths to the same native target remain predictions; the venue chooses its actual matching source. Combine compatible children only after preserving price limits and quantity reservations.

Optimize lexicographically: maximize permitted nominal progress within the schedule grant, then minimize comparable execution friction at equal progress. For outright futures, friction is signed price deviation from the admission reference times multiplier plus fees. For listed strategies and FX, use the product-specific economic postings/allocations against corresponding references; the displayed strategy quote is not universally a cash-value coefficient. ETF friction uses its own share reference plus a declared conservative basis/fee allowance. Raw futures and ETF quote prices are never compared directly. Configured allowances are sensitivity inputs, not statistically calibrated guarantees.

Hard constraints cover source capacity/conflicts, outstanding grants and orders, cumulative proxy error, per-instrument prices and participation, cash, laboratory margin/stress, inventory/gross exposure and message credits. Every incumbent passes exact arithmetic checks. Search uses deterministic depth-first integer enumeration, with direct-denomination and single-action seeds charged to the same **10,000-node** initial budget.

```text
seed exactly validated plans; include no-trade only when admissible
for each bounded search node:
    update exact partial resource sums
    prune only monotone nonnegative resource overuse or proved
        reachable-interval infeasibility; defer repairable signed constraints
    use an optimistic integer remaining-coverage bound if valid
    complete the one ETF variable analytically, when enabled
    update best feasible progress/cost incumbent
    branch the next legal integer quantity domain
stop at exhausted universe or node budget; return status and examined scope
```

A partial factor imbalance, minimum quantity or lower bound may be repaired by remaining actions or the proxy; failing a full-plan check at an intermediate node is not a valid prune. Fractional progress is kept as an exact rational amount; any integer coverage upper bound rounds outward/up, never down. A coverage bound may ignore coupled constraints to remain optimistic; it must not prune an attainable larger progress value. No cost pruning or LP certificate is required: signed slippage can be negative, so a zero cost lower bound is unsafe. Complete enumeration proves optimality only in the complete stated candidate universe. A budget-limited run with a validated incumbent returns `FEASIBLE_BUDGET_LIMIT`; without one it returns `NO_FEASIBLE_FOUND_WITHIN_BUDGET`. Only exhaustive feasible-domain analysis can prove infeasibility, and that proof is restricted to the stated candidate universe. Neither budget status means “optimal.” Worst-case search is exponential in choices, approximately `product(max_quantity[a]+1)`; counted work, small domains and useful seeds bound engineering effort, not OS scheduling delays.

### 8.7 Fractional futures-fund substitution

Use the fully specified synthetic fund `LAB:OIL_FUND`, with 1,000,000 shares outstanding, 200 near-month and 100 next-month CL-equivalent futures, USD 25,000,000 initial NAV and no swaps. One share carries nominal factor exposure `(0.0002, 0.0001)` futures contracts. Its three fixed scenarios are `(0.0002,0.0001)`, `(0.00021,0.00009)` and `(0.00019,0.00011)`; nominal progress is 0.0003 contract-equivalents per share and the target basket direction is `(2/3,1/3)`. Scenarios are declared basis/holdings uncertainty tests, not estimated probabilities. Beginning share reference price is USD 25.00; quote premium/discount and depth are generated separately from holdings NAV. A target with another maturity direction needs its own validated profile or cannot use this proxy.

Compute NAV changes from the dated futures positions, their actual contract multipliers and price changes plus the configured cash/expense terms. The synthetic portfolio is complete and bundled; there is no broker or issuer-data dependency. An optional real-fund importer retains dated holdings and shares outstanding and rejects missing derivative exposure. USO's issuer describes futures and OTC swaps, so it is not assigned a fixed CL-per-share ratio from its name or price. [USO issuer description](https://www.uscfinvestments.com/uso).

Use at most two protected maturity factors and a finite reviewed scenario set. All actions use the parent's direction convention; quantities below are nonnegative magnitudes. Let `d` be the admission-fixed target direction, `e0` cumulative nominal progress after a proposed futures allocation, `v[f,w]` its cumulative factor change, `H[f,w]` one share's exposure in scenario `w`, `h0>0` its frozen nominal progress per share, and `y` proposed shares. Then:

```text
0 <= y
cumulative_progress = e0 + h0*y <= currently_authorized_progress
abs(v[f,w] + H[f,w]*y - (e0+h0*y)*d[f]) <= tolerance[f]
```

Each enumerated proxy mode fixes a legal broker limit price and a depth cap at that limit. Purchases reserve `limit_price*y + conservative_affine_fee_bound`; sells reserve held inventory, with fees separately bounded. Zero is separate from any positive fixed-fee/min-notional domain. Validate final rounded fees exactly, using a fixed rounding allowance in the affine bound. Predicted depth-prefix execution cost can be evaluated after selecting y; it is not assumed linear for the feasibility proof.

The vector constraint becomes two linear inequalities in **one** unknown `y`. Intersect all scenario/factor intervals with cash, held inventory for sells, broker quantity/depth, minimum notional, participation and partial-state risk limits. If a coefficient is zero, the row is either always satisfied or makes the allocation infeasible. Handle sign correctly when dividing. Evaluate zero separately from the positive minimum-order domain; snap the legal interval inward to the share step using exact arithmetic.

At fixed futures allocation, positive `h0` makes the largest legal share quantity maximize progress. At equal progress there is only one such share quantity; compare its friction against other completed futures/proxy allocations. This removes millions of fractional atoms from the integer search without approximating the stated one-variable linear constraints. More complex nonconvex fees/order modes require separate enumerated profiles or rejection, not an invalid single interval.

Tracking tolerance applies to the **cumulative** parent at current progress, not anew per slice and not against the final target before completion. Final completion checks the full target vector. Intermediate independently filled children use the separately authorized transient risk envelope. Holdings/scenario versions are frozen for the run; a stale or inconsistent publication pauses new proxy orders, while existing commitments remain tracked. A scenario reset requires the catalog/run barrier.

For example, 13.5 shares at nominal 0.02 future units/share deliver 0.27 units. With a coefficient interval `[0.018,0.022]`, exposure lies in `[0.243,0.297]`; a ±0.01 bound fails. Fractional sizing solves denomination error, not uncertain basis. The broker uses a 0.001-share step, USD 0.01 price tick, USD 1.00 minimum positive order notional and a fee of `max(USD 0.01, USD 0.005*filled_shares)` per order, charged cumulatively with cent rounding. Reservation uses an affine upper bound including the minimum and rounding allowance; the ledger charges only the incremental difference in cumulative fees. Buys and inventory-covered sells are supported; shorts are rejected. These are LAB rules, not a representation of a particular brokerage account.

### 8.8 TWAP and VWAP scheduling

For target progress `E`, elapsed eligible trading time `tau` and positive eligible horizon `T`:

```text
TWAP_cumulative = floor_to_atom(E*tau/T)
new_grant = max(0, scheduled_cumulative - confirmed
                  - maximum_unresolved_progress - unspent_grants)
```

Grant creation, consumption by a plan and return on abandoned planning are atomic core transitions. Fractional fills update exact rational progress; only schedule target quantization rounds to a chosen atom, never each fill. Repeated timers cannot release the same budget twice. For E=27 over four equal bins, cumulative `[6,13,20,27]` gives releases `[6,7,7,7]`. Halts, breaks, expiration cutoffs, missed timers and end-of-horizon cancellation follow explicit parent policy. Cancel requests and horizon expiry do not release fillable commitments.

Static VWAP uses nonnegative prior-bin volumes `V[k]`, with positive total, and cumulative rounding of `E*sum(V[1:k])/sum(V)`. Weights `[0.1,0.2,0.4,0.3]` yield releases `[2,6,10,9]` for 27 units. Benchmark volume comes from canonical eligible public trades, not implied-book sizes, A/B duplicates or double-counted spread/leg reports. Corrections update the ledger. Define one native benchmark or an explicit exposure basket; do not average ETF dollars with futures points.

Required adaptive VWAP uses a small prior library of complete volume profiles. At bin boundaries, fit each profile's amplitude to the **observed prefix**, score normalized prefix error and reweight plausible profiles. For profile `m` at time bin `t`, one deterministic implementation is:

```text
amplitude[m] = (epsilon_volume + sum(observed[1:t]))
               / (epsilon_volume + sum(profile[m,1:t]))
error[m] = sum((observed[k]-amplitude[m]*profile[m,k])^2, k<=t)
           / (epsilon_squared_volume + sum(observed[k]^2, k<=t))
weight[m] = normalize(prior_weight[m] / (epsilon_error + error[m]))
future_volume[k] = sum(weight[m]*amplitude[m]*profile[m,k], over m)
```

Use recorded positive stabilizers with the indicated units (epsilon_error is dimensionless), bounded amplitudes and a positive weight floor; normalize by the sum of all positive weights. Before any observations, use prior weights directly. Inputs and weights are logged. Changing the mixture changes future shape; multiplying every future bin by one scalar would not. Reallocate uncommitted residual over positive remaining forecast volume, preserving committed grants and bounded catch-up. No valid forecast means pause or explicitly permitted TWAP fallback, not fabricated liquidity.

This is a transparent heuristic volume-profile scheduler, not an optimal stochastic controller. It is compared with static VWAP and TWAP under the same observable histories, including a shifted case where it performs worse. Research on uncertain-volume VWAP motivates adaptation but does not transfer published performance to AtlasRoute. [Busseti and Boyd](https://web.stanford.edu/~boyd/papers/pdf/vwap_opt_exec.pdf).

Observed participation is a hard gate: per-instrument lots/shares are checked in their native units; any parent basket cap uses an explicit exposure conversion. Forecast volume cannot authorize present participation. Price/risk limits dominate schedule completion; unfilled progress becomes a reported deficit. A fractional DAY child stays committed across bins until terminal resolution.

### 8.9 Partial-state safety and liquidity reconciliation

For a linear account risk row `h`, all current account positions `p` and every independent remaining or proposed child vector `r[i]` across all segments and the broker, the maximum modeled row value is:

```text
worst_row = h*p + sum(max(0,h*r[i]), over i)
```

For proxy tracking, apply the same support bound to the augmented per-parent error `factor_change[f,w] - progress*d[f]`; each child contributes `delta_factor[f,w] - delta_progress*d[f]`. Check it against the named transient tolerance, while the completed-wave interval constraints use the cumulative tracking tolerance. Option premium cash, exact leg/currency inventory and conservative scenario stress rows are included independently of progress.

Check both signs for two-sided limits and every required factor scenario. Native atomic listed strategies may use a correlated leg vector under their profile; separately submitted children are independent. Conservative additive laboratory margin avoids optimistic portfolio offsets. Cash securities reserve maximum debit/fees or held inventory; futures reserve configured margin/stress/fees. Negative futures prices do not make required margin negative.

Keep `confirmed + maximum_still_fillable + unspent_grants <= admitted_parent_progress`, with scenario/vector checks for proxy mandates. Price, fee and resource limits span every wave. No timeout, requested cancel or optimistic reconciliation frees capacity. External corrections can reveal a deficit; freeze admission and report it instead of clipping balances.

Serialize unresolved waves within **shared-liquidity conflict components**, defined by primitive-resource overlap and opaque-origin conflicts, not merely correlated economic factors. Also allow only one unresolved wave per parent. Independent components/parents remain concurrent, with one account-wide reservation authority. This simplifies origin holds at the cost of some throughput; a delayed fractional child can stall its parent, so implement bounded cancel escalation and an explicit blocked state, not unlimited waiting disguised as schedule progress.

Private terminal reports do not prove public books contain the resulting depletion. Keep consumed-origin holds until an authoritative post-trade book fence or recovery snapshot covers the wave. The lab protocol can expose a documented publication watermark or provide a causally requested snapshot; neither reveals hidden prices nor substitutes for the public book. That is a laboratory reconciliation facility, not a claimed universal CME report field. With opaque native source choice, invalidate/rebase the conflict component rather than assume the predicted origin was consumed. This prevents fast private fills plus delayed public data from reusing stale displayed capacity.
## 9. Exchange Simulator

### 9.1 Process boundary and authoritative state

`atlas-marketlab` is an independent C++ process on the market VM. It contains a scenario loader, deterministic event kernel, order-level exchange books, matching-policy modules, four independently configured market-segment gateways, a fractional broker, A/B market-data publishers, snapshot/report-recovery services, and WebSocket/REST publishers. The engine connects only through their network interfaces. It cannot read the simulator's current book, next event, random state or hidden origin allocations.

Maintain order-level truth even though the client consumes MBP. Each instrument has ordered price levels, aggregate quantity, price/time or allocation metadata, and stable order handles. Background orders and AtlasRoute orders consume the same state. The simulator separately owns account cash/inventory, executions and report-replay state. The SOR's risk ledger is a client estimate that must reconcile with those authoritative reports. Default client balances are USD 1,000,000 futures-account cash and USD 1,000,000 broker cash, with zero positions unless a fixture explicitly seeds holdings. Covered-sell and close-position fixtures include those starting lots/shares in both authoritative and client snapshots. LAB margin charges are USD 10,000/1,000/100 per ES/MES/NES contract-equivalent and USD 5,000 per CL-equivalent lot; other fixture instruments require an explicit nonnegative per-lot charge, capped gross inventory and price/stress row in the validated manifest. Strategy charges are the conservative sum of constituent charges, with no portfolio offsets. These amounts are test parameters, not exchange margin estimates. The account's total reserved margin cap is USD 250,000; parent limits may be tighter. The fund broker uses independent cash/inventory resources, never a presumed futures margin offset.

CME documents MSGWs as access to dedicated product-group market segments. AtlasRoute models this separation with independently sequenced endpoints and failure domains; its wire is a versioned laboratory protocol, not iLink/FIXP. [CME iLink architecture](https://cmegroupclientsite.atlassian.net/wiki/spaces/EPICSANDBOX/pages/457220437/iLink+Architecture).

### 9.2 Event kernel and clocks

Every event has `run_id`, simulation timestamp, stable insertion ordinal, event type, source and causal parents. Virtual mode orders the queue by timestamp then ordinal. In socket mode, bounded fair draining first admits available network inputs; the kernel orders that admitted ready set with due timers, assigns its final application ordinal and logs it. Late inputs do not retroactively precede already committed events; they receive an effective time at least the last committed logical time. The run manifest records tie-breaking and random seeds. Tests explicitly vary cancel/fill ties rather than treating one arbitrary tie policy as an exchange guarantee.

In virtual mode, advance directly to the next event; all outcomes are deterministic. In socket mode, map simulated deadlines to a monotonic wall-clock origin, and ingest actual socket arrivals as timestamped events. Record requested emission time, actual emission time and overdue work separately. An overloaded simulator cannot silently compress time and present its configured delay as observed network latency. Replay includes actual ingress ordering and modeled delay samples, not seeds alone.

Use separate random streams for background orders, each segment delay, A/B path faults, private-report delay, broker behavior and WS/REST transformations. Changing one fault parameter should not unintentionally replace the entire background market path. A discrete-event, message-based design is established in market-simulation research; AtlasRoute's product and latency models remain its own declared assumptions. [ABIDES](https://arxiv.org/abs/1904.12066).

### 9.3 Market generation and scripted cases

A scenario manifest defines the instrument catalog, opening books, matching profiles, native/displayed derivation rules, trading-state transitions, reference-factor paths, background order behavior and fault schedule. Namespaced simulation IDs never masquerade as actual CME security IDs. Public schemas/definitions inform layouts and contract conventions; all order flow and prices are generated locally.

Implement two complementary generators:

1. Deterministic scripts place/cancel specific orders and inject spreads, ratio quantities, implied competition, state transitions, negative futures prices, stale proxy data and recovery faults. These provide exact expected results.
2. A seeded background generator produces passive orders, cancellations and aggressor orders around shared underlying/term-structure factors. Arrival rates, order sizes and price displacement are configurable assumptions. Background trades are generated by the matching engine consuming real simulator orders, not by an unrelated random trade-print stream.

Liquidity replenishment creates new orders with new priority; it does not overwrite levels after AtlasRoute fills. One price-factor movement can affect several maturities and proxy prices, creating realistic dependency pressure without claiming calibrated real-market statistics. State transitions drive the configured implication lifecycle, including RFQ/timer behavior for supported options profiles and side-effect matching where applicable.

The baseline background model uses integer price factors at 1 ms logical steps. For each maturity factor, update `F_next = F + round_policy((anchor-F)/100) + common_shock + idiosyncratic_shock`, with independently seeded shocks in `{-1,0,+1}` reference ticks and probabilities `{0.1,0.8,0.1}`. Apply the shared factor before snapping each contract to its own tick. Price anchors, volatility and mean-reversion are LAB inputs; the model is not calibrated market dynamics. Initial examples use equity reference 7,000 points, oil maturity anchors 70/71/72 and fund NAV 25.00. Options and FX use separate positive-price/term-structure profiles with explicit side and inversion policies.

At each step/instrument, bounded participant draws select passive addition, cancellation or marketable order using manifest integer probability thresholds; default probabilities are 0.10, 0.05 and 0.02 respectively, with lot sizes 1–5 and displacement 1–5 ticks. Cancel only an existing owned order. Initialization places ten levels per side with two background orders per level. The participant targets 40 live orders per instrument: an addition at that target becomes a real cancel-then-replacement, and below target it creates a new order; replenishment never overwrites existing liquidity. The target includes already scheduled additions so a delay cannot bypass it. Fill/cancel events release slots. This bounds normal steady-state population; verify it over the full benchmark. Use a version-pinned PRNG with golden vectors and independent streams. Save draw/event sequences so replay does not depend on platform-specific probability distributions. Qualification load uses a separate open-loop scripted rate driver; raising packet rate must not silently change the economic generator assumptions.

The scenario loader imposes at most 8,192 resting background/client orders and a bounded event heap, initially 262,144 scheduled items. Cancelled timer entries are compacted at deterministic barriers. An excess fails the scenario or measured run rather than deleting liquidity. Each run declares the smaller active instrument subset and full generator parameters.

### 9.4 Rule and matching modules

A rule profile separates five responsibilities: instrument/market eligibility, legal quantity/exposure construction, target quote calculation, leg-price allocation, and source priority. The last two cannot be reconstructed from an exposure dot product alone. Average-price strips, settlement-relative strips and quantity-ratio strategies use their specified quote conventions. Native and displayed generation eligibility are distinct.

The matching engine discovers sources from its own current order books and configured native recipe universe. It does not reuse the ticker plant's truncated candidate list or accept a client recipe as a fill instruction. For each incoming native order:

1. Validate run/session/instrument, state, side, lot quantum, supported order type, price guard and account capacity.
2. Discover the best eligible direct and implied sources against current truth, including full declared native depth and source quantities hidden from the displayed view.
3. Compare target-side executable prices with the incoming limit. Apply the product's direct/implied and equal-price source comparator; FIFO, pro-rata and other implemented profiles have explicit allocation code and fixtures.
4. Construct a native match transaction containing every source quantity, target fill, allocated leg fill and resulting book mutation. Check legal bundle divisibility, source capacity and payoff identity before committing.
5. Atomically consume those sources under the single simulator state owner. Recompute affected candidate capacities before continuing the remaining incoming quantity. Never allocate the same source independently to multiple implied routes.
6. Append the committed execution once, then schedule private reports and public book/trade messages independently. An IOC remainder receives a definitive terminal outcome; it is not left as an undocumented resting order.

The simulated exchange follows configured matching priority; it is not a global minimum-cost optimizer over all possible fills. Where public documentation leaves a shared-source allocation detail unresolved, define and name the simulator's deterministic rule, test conservation and include an alternative-policy sensitivity fixture. Do not silently infer proprietary behavior. General implied rules and published source priority provide the authoritative starting points. [Implied orders](https://cmegroupclientsite.atlassian.net/wiki/spaces/EPICSANDBOX/pages/457095346), [Futures implied source priority](https://cmegroupclientsite.atlassian.net/wiki/spaces/EPICSANDBOX/pages/457096650).

#### Allocation stages and source overlap

Model resting orders with stable handles, owner, price, displayed/remaining quantity, entry ordinal, TOP state and optional LAB market-maker identity. Background participants may use resting/display-quantity orders even though AtlasRoute submits IOC futures/options children. FIFO consumes earlier eligible orders. Pro-rata uses displayed quantity, not hidden reserve. The documented algorithm families compose the following stages; product parameters remain profile data. [Supported algorithms](https://cmegroupclientsite.atlassian.net/wiki/spaces/EPICSANDBOX/pages/457218479).

| Profile | Stage composition |
|---|---|
| F | FIFO |
| A | TOP, pro-rata with two-lot minimum, FIFO residual |
| C | Pro-rata with two-lot minimum, FIFO residual |
| O | TOP with configured bounds, threshold pro-rata, FIFO residual |
| T | LMM allocation, FIFO |
| S | TOP, LMM allocation, FIFO |
| Q | TOP, LMM allocation, threshold pro-rata, FIFO residual |
| K | Enabled TOP/LMM stages, FIFO/pro-rata split, optional leveling, FIFO residual |

For stage quantity `Q`, displayed target-lot sizes `q[i]` and total `D`, ordinary provisional pro-rata is `floor(Q*q[i]/D)`. A source slice also has legal target quantum `g[i]`; quantize its allocation down to `g[i]*floor(provisional/g[i])`, cap by legal remaining bundles, and set it to zero below the target-lot minimum allocation. All unallocated quantity passes to the next stage. Materialized source slices and FIFO allocations also respect these quanta. For a LAB K test, use a 40% FIFO share rounded upward, then pro-rata for the remaining share, minimum allocation two, leveling and final FIFO. TOP defaults are minimum three displayed lots, cumulative cap 40, and 100% stage entitlement subject to that cap. LAB option LMM fixtures use 5% and 6% stage entitlements, rounded down with a one-lot minimum per participating LMM and caps for resting/aggressor availability. If insufficient quantity remains for all minima, earlier entry has priority. Neither futures nor implied sources receive LMM entitlement. The percentages are chosen test settings. Every stage debits the actual remainder and cannot allocate more than the aggressor or resting quantity.

Leveling assigns at most one lot to eligible zero-allocation orders from the preceding pro-rata stage, sorted by size then time. A source requiring a larger legal bundle is skipped in this one-lot stage and remains eligible for a later whole-bundle FIFO allocation; an indivisible remainder stays unfilled. TOP cancellation does not transfer its privilege; a refreshed displayed slice receives new priority. These transitions have explicit event tests. [Allocation-step definitions](https://cmegroupclientsite.atlassian.net/wiki/spaces/EPICSANDBOX/pages/457218521).

For futures FIFO, direct resting orders precede implied sources at equal price. The implied-source comparator is encoded as a versioned tuple: source-generation class, strategy rank, intercommodity-product rank, expiry sequence, descending leg count, further spread expiry and stable security ID. Source-generation rank is independent of local derivation depth. Non-FIFO stages exclude implied TOP/LMM rights and use the defined source tie-breaks. [Futures priority](https://cmegroupclientsite.atlassian.net/wiki/spaces/EPICSANDBOX/pages/457096650), [Strategy rank list](https://cmegroupclientsite.atlassian.net/wiki/spaces/EPICSANDBOX/pages/457096600).

Overlapping implied capacities cannot be independently prorated. AtlasRoute's explicit LAB policy materializes non-overlapping event-local source slices by that source comparator, reserving their primitive quantities before allocation. After actual consumption, release unused provisional reservations and recompute before the next allocation pass. This conservative partition is a deterministic simulation choice where public rules do not establish the full internal overlap algorithm. A sensitivity scenario changes source tie order to quantify the choice. The invariant is exact conservation, not matching a proprietary engine's undocumented allocation.

#### Price allocation and exceptional structures

Keep a posting representation distinct from an allocation/reporting view. Direct SA-versus-SA trades assign the trade price to all component legs. For a LAB implied SA created from outright prices 70, 71 and 72, preserve those economic source prices and quote the strategy at 71. An equal-price 71/71/71 strategy allocation may be shown as a nonposting view; it does not generate extra positions or override source-order limits. This implied SA allocation is a declared LAB choice: public SA descriptions do not fully resolve that source-specific reporting case. The aggregate economic amount is conserved. Direct FS matches use the selected settlement-anchor allocation; LAB implied FS preserves actual source economics. AI distinguishes direct allocation from actual source-leg implied allocation. Metadata identifies each policy.

For GD, preserve its constituent SA groups: the quote is the signed sum of their average quotes, not the average of all flattened legs. The selected profile has one product, a bought first SA and at most 26 flattened legs; each SA validates its own consecutive expiries, common strike and option type. Different SA groups may have different strikes. Buying a three-leg SA at average 4 and selling a three-leg SA at average 2 gives GD quote 2 and economic premium `6*multiplier`. For direct LAB allocation, anchor later groups to their valid fair references and solve the first group's price from the signed identity; require every resulting group to meet its configured premium bounds, otherwise reject that direct-allocation scenario. Apply a group's allocated price to its legs. Implied execution instead retains actual source-economic prices and a separate group summary. This concrete direct-allocation fallback is a LAB policy; it does not assert all CME remainder-distribution cases. [GD structure](https://cmegroupclientsite.atlassian.net/wiki/spaces/EPICSANDBOX/pages/457089763).

For a direct strategy match requiring an anchor without a specified product exception, the LAB fallback is last trade, otherwise valid two-sided midpoint, otherwise the frozen reference price. Solve its quote identity for remaining allocations, enforce configured price bands and economic conservation, and reject a fixture whose allocation cannot be represented. This fallback is not applied to the specialized mixed-tick policies. Private fill precision may differ from an outright order-entry tick.

The rates suite implements three separate documented patterns: SP outward leg rounding with the resulting spread improvement; BF double middle-leg quantity split over adjacent ticks; and BF against two calendars with exact private leg allocations and only the permitted public strategy prints. The correlation layer expects that a private leg can legitimately lack an outright print. [Mixed-tick extension](https://cmegroupclientsite.atlassian.net/wiki/spaces/EPICSANDBOX/pages/1929314306).

#### Option activation, definitions and protections

Use `INACTIVE -> WAITING -> ACTIVE -> INACTIVE`. All instruments in the product group must be OPEN; intercommodity option legs must belong to the same group. A qualifying RFQ starts the configured wait; expiry, non-OPEN state or explicit reset ends activation. An RFQ received while waiting/active does not extend the LAB window. A leg-only RFQ cannot activate a different strategy. Implication consumes explicit customer orders only. Option price/time ranking permits an implied aggregate ahead of a later direct order; the LAB aggregate timestamp is the maximum constituent entry ordinal and is renewed when constituent identity or price changes. Cabinet-priced sources are excluded except the minimum-tick exception. Apply destination variable-tick rounding outward, including boundary crossings. [Implied options](https://cmegroupclientsite.atlassian.net/wiki/spaces/EPICSANDBOX/pages/457327346).

The LAB gateway exposes `CreateUDS` and `RFQ` controls to the scenario runner and API capability interface. UDS creation validates an existing-leg recognized shape, canonicalizes it, deduplicates equivalent requests, acknowledges a new stable ID and publishes an authoritative definition. Admission waits for that definition and its recipes to commit. Only the affected component is fenced during additive compilation; bounded catalog/recipe exhaustion rejects creation before it becomes tradable. An eligible creation in an OPEN group publishes its definition before the automatic RFQ starts the normal wait. Creation outside OPEN does not activate implication. Arbitrary nested/covered UDS requests are rejected; flattening a supported group definition never permits recursively implied option inputs. [UDS processing](https://cmegroupclientsite.atlassian.net/wiki/spaces/EPICSANDBOX/pages/457574265).

Scenario quote owners have configurable protection counters. Count implied executions, remove protected quotes through the same event reducer and evaluate net-position thresholds at the configured event boundary. This is a functional LAB quote-protection model, not an institutional mass-quote session implementation. Options parents target exact instruments/strategies; no delta-based futures substitution is inferred. Reserve premiums, gross contract caps and configured conservative stress resources, then post exact allocated option positions.

#### FX triangle quantities and residuals

The FX profile supports only direct-customer futures/link/spot constructions. Use futures-first source ordering, then calendar-derived alternatives, then spot/link sources as the configured futures comparator. Spot quantities are currency notional; futures quantities remain contracts. EUR/USD and inverted USD/CAD use separate conversion policies, with outward quote rounding and link-spread improvement. Report rounding and settlement values are distinct fields. [FX Spot+ specification](https://cmegroupclientsite.atlassian.net/wiki/spaces/EPICSANDBOX/pages/457317709).

The LAB fixtures use 125,000 EUR and 100,000 CAD contract sizes, price scale eight decimal places, spot quantity step one base-currency unit, minimum 1,000 units and a 1,000-unit residual-cancel threshold. These spot thresholds are simulation settings. Non-inverted conversion uses `contracts*base_contract_size`. In the inverse fixture, a futures price of USD 0.7400 per CAD corresponds to an inverse spot reference of `1/0.7400` CAD per USD; two 100,000-CAD contracts represent USD 148,000 base notional. Preserve exact rational conversion before rounding and test side reversal. Round implied spot notional and spot `LastQty` upward to whole base units; implied futures/link quantities round down to whole contracts. Spot `LeavesQty` subtracts the rounded report quantity. Settlement postings separately round computed base/quote currency amounts to cents using the LAB nearest/ties-to-even policy. Preserve pre-round rational amounts and signed rounding residuals for reconciliation. Report quantity, normalized contract-equivalent fill and settlement amounts are distinct types; risk reserves the report-quantity bound and currency rounding allowance. There is no external credit or settlement network.


### 9.5 Native matching completeness versus client search coverage

The engine's bounded analytical search can omit valid routes. The simulator must not omit the same routes merely because the client stops at a candidate budget. Its declared native universe is finite and validated at startup. Small fixtures use exhaustive independent matching. Larger additive recipes use full-depth per-source quantity curves and an independent best-source search, with exact validation of tick, capacity and allocation constraints.

Matching work is not allowed to turn an unexamined route into `NO_LIQUIDITY`. If a configured universe exceeds the simulator's supported resource envelope, reject the scenario at startup. Unexpected resource exhaustion during matching fails or pauses the run with `SIMULATOR_CAPACITY_EXCEEDED`; it is not an ordinary exchange rejection or a claim that the client found all liquidity. Socket-mode lateness is measured. Virtual tests can spend additional computation without inventing a timing result.

For source allocation, collapse identical instrument/side requirements before consuming depth. Ratios may need multiple levels for one legal bundle. No universal four-role limit applies to strips; sparse origin vectors size from the validated profile. A pro-rata allocator must recheck shared-origin capacity during staged allocation, rather than independently pro-rating each derived quote and overconsuming a common leg.

### 9.6 Simulated gateways and recovery

Each segment endpoint owns an independent session epoch, directional command/report sequences, heartbeat state, credits, accepted-order map and replay buffer. Messages are length-prefixed and versioned, with run/session identity and stable client order IDs. Define typed `Connect`, `SessionReady`, `NewOrder`, `CancelOrder`, `OrderStatus`, `ReplayReports`, `Heartbeat`, `Reject` and execution-report payloads. Product-to-segment mapping is enforced; a wrong-segment order is rejected.

The LAB framing header is little-endian: `u32 total_length`, `u16 version`, `u16 type`, 128-bit run ID, `u64 session_epoch`, `u64 directional_sequence` and `u32 segment_id` (44 bytes total). Total frame size is bounded at 64 KiB; body schemas use fixed-width IDs, checked signed scaled prices, nonnegative integer contract/share-step quantities and length-checked optional fields. Reject unsupported versions before interpreting the body. Stable client order IDs and execution IDs are 128-bit and run-scoped. Gateway-created acknowledgements and terminal outcomes reference the original client ID even if they arrive before another delayed report.

Default session policy is one-second heartbeats, disconnect/uncertainty after three missed intervals, 1,000 new-order credits per second with a 200-message burst, and a separate 100-control-message/second lane with a 20-message burst. Cancels/status cannot be consumed by new-order traffic. Gateway queue capacity is 4,096 commands per segment; report retention is 65,536 records per session with batches of at most 1,024. These are LAB values. Sequence gaps stop new admissions and require replay/status reconciliation. Application-level duplicates are idempotent; distinct commands cannot reuse the same directional sequence. Orders surviving disconnect remain matchable until their own TIF/cancel/reset transition.

The gateway timestamps ingress, queues the command, applies an optional configured forwarding hold (zero in the baseline), timestamps OME receipt, and later timestamps report emission. Both gateway and OME clocks are local to marketlab. This yields an exact internally observed simulated-gateway-to-simulated-OME interval, alongside the configured virtual delay. Neither value is called an actual CME measurement.

Duplicate client order IDs with identical accepted semantics return existing status; conflicting reuse is rejected. Report replay preserves original execution identity and must not post a second fill. A connection loss does not erase accepted orders. Reconnection performs status/replay reconciliation before admitting new instructions. Partial writes, command/report gaps, delayed acknowledgements, rejection and disconnect are independently injectable.

Bound replay retention and recovery batches in the lab profile. If required history is gone, return `SNAPSHOT_REQUIRED` and reconcile open orders, executions and account state at an explicit cut. These recovery limits are explicit LAB configuration. A new run epoch is a hard identity fence, created only after all old outstanding effects have been canceled/resolved or explicitly preserved as failed-run state.

For rule fields outside the pinned native subset, use a separate LAB market-data channel with its own schema magic/version and documented `Definition`, `BookDelta`, `Trade`, `Status` and `EventEnd` messages. Never append LAB fields to a CME template. Both adapters emit the same internal typed complete-event contract. The instrument capability response identifies whether its packets use the native documented subset or the LAB extension. Exercise native-format and LAB channels concurrently through the same ticker plant and capture pipeline.

### 9.7 A/B publication and book recovery

Commit exchange events before creating public messages. Encode the selected pinned CME SBE layouts with the correct event boundaries, channel packet sequences and per-instrument sequence fields. The canonical packet is constructed once; A and B send the same logical packet through independently delayed/lossy observation paths. A/B copies are retained as separate packets while client state deduplicates them. Do not add undocumented simulator-only fields to an actual CME layout; put oracle identities in a separate validation artifact.

Publish direct MBP and disseminated implied MBP separately. Configure displayed price levels separately from native generation. The display policy applies the supported hidden-quantity, suppression and rounding rules. Quote generation uses scratch state so measuring available implied depth does not consume live orders or fabricate a trade. A native match may occur through an undisplayed source.

A laboratory snapshot service captures definitions, trading state, direct depth and displayed implied depth at a complete exchange-event boundary and returns its channel-sequence cut. The client buffers successors, installs the complete snapshot, then applies only messages after the cut. Recovery overflow invalidates the view and restarts synchronization; it never skips an unknown gap. This mirrors the purpose of CME's incremental/snapshot recovery while keeping the lab protocol explicit. [CME recovery services](https://cmegroupclientsite.atlassian.net/wiki/spaces/EPICSANDBOX/pages/457325847).

Private completion does not prove the client's public book reflects depletion. A lab-only publication fence associates an order's committed matches with the channel watermark vector covering those public mutations. The SOR clears consumed-origin holds only after every relevant public channel has committed through the fence's watermark, or after installing a causally later consistent snapshot; receiving the fence alone releases nothing. The fence reveals sequencing, not undisplayed prices or source identities. It is not a claimed CME field.

### 9.8 Fractional brokerage and fund prices

The simulated broker has its own exact cash, held-share inventory, order book/working-order state and report identities. It accepts decimal-share quantity limit DAY orders for configured assets and rejects fractional shorts, unsupported steps, illegal limits, insufficient resources and minimum-notional violations under the declared broker profile. Futures and broker requests share no atomic commit.

Marketable orders may fill in several fractional increments at current eligible quotes, never worse than their limit. Unfilled DAY quantity remains working and is reconsidered on quote/liquidity changes. A cancel request is an event that races with fills; only a definitive cancel/fill/expiry response resolves remaining capacity. Session expiry produces explicit terminal reports. Broker holdings/cash queries support recovery after delayed or lost private reports.

A synthetic futures-holding fund has an explicit portfolio and share count. Compute per-share exposure from its dated contracts, and update NAV from those holdings, futures price changes, collateral accrual and configured expenses. Quote price is NAV plus a controlled premium/discount process. The §8.7 holdings profile fixes nominal exposure for a run while explicitly modeling scenario variation and price basis; shares are not fungible futures positions. Holdings publication can be delayed or made stale as a fault; unsupported or changed exposures make the SOR pause new proxy use according to its profile rules. The broker still manages already working orders.

### 9.9 WebSocket, REST and latency comparisons

Publish a real WebSocket event stream and a REST snapshot endpoint derived from the same committed exchange/broker events. The WebSocket service supports configurable delay, aggregation and conflation. REST returns snapshot contents, source-as-of sequence/time and response metadata. Client polling has actual request/response timing; it is not treated as a tick stream.

Run one comparison profile exposing precise simulated event relationships and another hiding or aggregating them. The independent validation dataset knows truth, while the measured joiner uses only the fields actually published. Test one private fill to many public entries, aggregated public trades, absent public legs and ambiguous price/time matches. Distinguish transmission delay, publisher/conflation delay, polling detection delay and clock uncertainty.

All required feed data is generated by this platform. Public schemas, rule descriptions and static reference examples validate conventions; access to paid historical feeds, a university lab, live broker accounts or CME network sessions is not required to execute or validate the system.

### 9.10 Integration and fault controls

A run manifest fixes schema/catalog/rule hashes, simulator generation/display limits, matching policies, random seeds, delay distributions, book-generation parameters, fund model and every injected fault. The administrative runner starts the market, capture and engine services, waits for readiness, then admits API instructions. Run sealing stops new market generation and instruction admission, resolves or records outstanding effects, drains reports/trace/capture and checks final watermarks before publishing a manifest.

Faults cover A/B loss/reordering, both-path gaps, source disappearance between decision and arrival, state closure, ratio/split fills, native-only extra generations, gateway/report outages, broker late fills, stale holdings, overloaded queues and capture failure. They are event-kernel operations with causal records, not ad hoc manual edits to client state.

The integrated acceptance run submits instructions through the external API, uses at least the energy and equity segment sockets and the broker, executes schedule/substitution/implied decisions, injects at least one asynchronous failure, and reconstructs every child from API command to source event, gateway report and captured bytes. Correct matching, API semantics and evidence completeness are verified separately and together.
## 10. Packet Database, Persistence and Analysis

### 10.1 One artifact pipeline

Retain append-only binary event journals and trace streams on both engine and marketlab, each with bounded per-producer queues and its own writer. Marketlab exports gateway/OME/publication stages and a separate hidden-truth relation, tagged by run, host, boot and local sequence. The router never receives that truth dataset. Import both hosts at independently sealed watermarks and join their causal IDs; marketlab trace loss invalidates the corresponding metrics just as engine trace loss does. After a run or sealed interval, batch-import those streams and mirrored PCAPNG into Parquet datasets and DuckDB views. Upload checksummed segments/manifests to a private regional Cloud Storage bucket. The report queries sealed artifacts, not mutable engine internals. One importer owns writes; there are no concurrent writers to a shared database file.

The required packet database supports SQL filtering, timestamp joins, message/order lookup and exact raw-byte recovery. DuckDB queries the sealed Parquet data directly without an operational database service. [DuckDB Parquet support](https://duckdb.org/docs/stable/data/parquet/overview).

| Dataset | Essential records and keys |
|---|---|
| `runs` | Run/config/schema/rule/holdings hashes, environment, topology, capture scope, model parameters, workload and sealed manifests |
| `packets` | Capture interface/sequence, file/object/offset, captured/original length, outer/inner offsets, flow/direction, GENEVE endpoint, A/B identity and timestamp method |
| `events` | Typed message, book commit, view, strategy request, timer, grant, plan and stage; stable IDs, core sequence and clock domain |
| `links` | Packet-to-message byte ranges, causal event/view/decision/child edges, public/private/feed correlations and quality |
| `orders` | Parent/child/run/session/segment IDs, send attempts, ack/fill/cancel/reject, quantities, postings and unresolved status |
| `health_clocks` | Capture/trace drops, spool/upload state, unsupported counters, clock epochs/mappings, uncertainty and run-quality flags |

PCAPNG retains original GENEVE frames; indexes point to inner payloads rather than making a second full raw copy. A packet can contain multiple messages; a TCP message can span packets and retransmissions. Keep many-to-many byte-range links. TCP keys include connection incarnation, direction and unwrapped sequence/stream byte ranges; port reuse is not the same connection. The I/O adapter records cumulative application stream offsets and partial-write ranges. The importer reassembles captured payloads while retaining original retransmissions/control packets; capture gaps or conflicting overlaps make affected mappings incomplete/ambiguous. A send-call index is not a packet index. Reuse the tested framing/decoding contract offline; do not independently invent a second interpretation of message identity. For encrypted external feeds, keep ciphertext and endpoint message/span metadata; exact decrypted-byte mapping is unavailable unless legitimately instrumented, and is not fabricated.

### 10.2 Full capture within bounded experiments

Use dumpcap/libpcap with full snapshot length, file rotation, bounded buffers and statistics. Prevent an uploader backlog from silently overwriting unarchived files. Seal/checksum raw segments before publishing their index manifest; repeated import/upload is idempotent. The source experiment can be paused/stopped, but recorded market packets cannot be recovered by pretending a full queue was a valid sampling policy. [dumpcap](https://www.wireshark.org/docs/man-pages/dumpcap.html).

Capture all packets at the declared boundary during each measured window, including A/B copies, recovery, TCP control and retransmission traffic. Reduce run duration and market breadth rather than sampling away evidence. Initial qualification runs are 10,000 aggregate packet observations/second for 30 minutes, plus 100,000/second for 60-second bursts and a sweep to saturation. At an illustrative 500 stored bytes per observation, these are 9 GB and 3 GB respectively before indexes and traces. A/B copies are already included in aggregate rate. These are workload/sizing inputs, not measured throughput or a cost guarantee.

Classify packet and trace completeness separately as `COMPLETE`, `INCOMPLETE` or `UNKNOWN`. COMPLETE needs auditable boundary coverage, consistent counts and full lengths. Known drops/truncation make an interval incomplete; unobservable loss points may leave completeness unknown even when known-drop counters are zero. Compare controlled mirror capture with independent source capture, recording offload settings and expected capture-point differences. Seeing every application sequence does not prove every TCP packet was captured.

The collector sends low-rate readiness/health heartbeats over a reserved control path. In CAPTURED_QUALIFICATION mode the core requires a capture-ready startup barrier and checks heartbeat age with its local monotonic clock; a timeout, explicit spool fault or trace fault requests the dispatch stop fence. Offline-discovered gaps invalidate the run retrospectively and are not claimed instantly detectable.

In CAPTURED_QUALIFICATION mode, spool limits, capture death or trace overflow stop new admission and fail the measured run; cancel/status processing continues to manage outstanding virtual risk. Preserve partial artifacts and their quality flags. Successful sealing has an end barrier: stop new admission/source generation, resolve or cancel children under policy, drain network/report/journal/trace/capture writers, flush/checksum segments, reconcile final sequence/count watermarks, then publish the manifest. Only fully audited boundaries may be COMPLETE; unresolved orders or an undrained tail remain explicitly qualified. This end-of-run flush does not reintroduce a per-order durable barrier. Capturing plaintext laboratory traffic is appropriate to its isolated test environment; never weaken TLS on a real service for measurement.

The immutable run manifest selects `CAPTURED_QUALIFICATION`, `CORRECTNESS_ONLY` or `OVERHEAD_CONTROL`. Captured qualification enforces capture/trace readiness and loss-stop rules. Correctness-only local/virtual tests do not claim packet completeness. Overhead controls deliberately disable selected instrumentation, retain the correctness ledger and independent aggregate counters, and cannot satisfy captured qualification or causal completeness. This explicit mode distinction makes capture-on/off experiments possible without silently bypassing a safety gate.

### 10.3 Required report

Deliver one small read-only report with four connected views:

1. Parent schedule, filled/working/residual exposure, chosen substitutes, fees and modeled risk.
2. Source event to each child, including direct/normalized branches, worker queue/search, reservation, send, acknowledgement and fills.
3. Packet/message detail with archive offset, raw-byte extraction and capture quality.
4. A/B/private/public/WS/REST paired distributions with match coverage, ambiguity, missing events and clock quality.

Every plot/table identifies run and environment, sample count, units and measurement kind. A table of mean latency without tails/missing data does not pass. A thin HTML/SQL implementation is sufficient; trading commands use the dedicated external API, not the report.
## 11. Concurrency, Latency and Measurement Semantics

### 11.1 Bounded ownership and performance

One core thread owns mutable trading state; one I/O reactor owns sockets; one worker searches immutable snapshots; a control/API reactor serves commands/status; one writer drains records. Use separate bounded SPSC queues for each producer/consumer pair and a priority control lane for stop/cancel/status. Do not repurpose an SPSC queue for multiple producers. The core records dequeue/application order so replay does not infer it from wall-clock arrival.

Book changes invalidate derived state before publication. Plan results are proposals until the core revalidates and reserves. The worker has no reference to mutable book buffers. Avoid general shared-memory reclamation by copying the small job and retaining fixed-size/result pools until the core acknowledges completion. Exhaustion produces explicit backpressure/rejection and health counters, not unlimited allocation.

Measure the single core's saturation point rather than adding distributed shards prematurely. Prefer fixed arrays, integer arithmetic, bounded batch sizes, preallocation and measured CPU affinity before kernel bypass or exotic NIC features. A bounded algorithm is not a hard real-time guarantee on a VM. Small affected-recipe refresh batches must not starve private reports; under pressure, degrade derived coverage while retaining accurate direct books and order handling.

### 11.2 Required timing endpoints

All market, private, WS and REST observations terminate on the execution VM where practical. Same-host monotonic durations provide useful measurements without assuming sub-microsecond synchronization between VMs. Kernel software receive/transmit timestamps are a tested optional precision source within the required timestamp adapter; unsupported transmit timestamps remain missing, with send-call timing separately available. `send()` completion is not NIC egress and TCP ACK is not order acknowledgement. [Linux timestamping](https://docs.kernel.org/networking/timestamping.html).

| Metric | Endpoints retained in the trace |
|---|---|
| Market data to direct book | First fragment → final required byte → decode → complete-event commit; assembly/recovery wait and ready-to-commit reported separately |
| Market data to normalized book | Same receipt → implied refresh/coverage publication → normalized view |
| View to strategy | Publication → callback receipt, including queue/transport where present |
| Strategy processing | Callback receipt → emitted request; direct and normalized branch recorded |
| Request to SOR | Strategy emission or external API receipt → core admission; API response delivery separately |
| Scheduling/planning | Timer/grant creation → worker enqueue/start/end → core receipt/revalidation |
| SOR and send | Admission → reservation → journal enqueue → session queue → send-call begin/end; software TX separately |
| One event to N orders | Per-child event-to-send, first/last child, unsent/rejected reasons |
| Send to acknowledgement/fill | Same child's send → qualifying ack; first/every/last fill receipt and final completion status |
| Gateway to OME | Same-market-host gateway admission, OME queue handoff and match processing, with explicit LAB source |
| Private/public and A/B | Qualified matching event arrivals at the same observation point |
| WebSocket/REST | WS event arrival; REST request/response/source-as-of and observed change bounds |

An application message spanning several TCP packets becomes available at its final required byte. Datagram capture, stream assembly and application callback are different timestamps. Queueing, revalidation and journal enqueue time remain visible; asynchronous journal enqueue is not reported as durable persistence.

### 11.3 Environment, clock and source are independent

Store two classifications:

```text
environment = SYNTHETIC_MARKET | HISTORICAL_OBSERVATION | REPLAY_DRIVEN_SIMULATION
measurement_kind = OBSERVED_LOCAL | OBSERVED_CROSS_CLOCK
                 | EXCHANGE_REPORTED | INFERRED | VIRTUAL_SIMULATED
```

A real measured C++ callback or socket round-trip under a synthetic market is `OBSERVED_LOCAL`, not a virtual timing model. Logical intervals in virtual-clock mode are `VIRTUAL_SIMULATED`. Requested delay holds are model parameters; actual wall-clock intervals containing those holds remain `OBSERVED_LOCAL` under the synthetic environment, never CME-reported. Direct-mode mirror arrival is collector time, not original engine ingress. NSI's richer preview source timestamps are unnecessary for required completion. [GENEVE metadata](https://docs.cloud.google.com/network-security-integration/docs/understand-geneve).

Preserve boot epoch, monotonic clock, wall-time mapping, leap-smear/timescale convention and estimated offset/drift error. Do not subtract raw counters from different hosts. Google's supported accurate-time profiles target roughly millisecond agreement on specified machines; ordinary VM placement does not justify a universal accuracy claim. For cross-clock timestamps with defensible bounds, report `delta +/- (start_error+end_error+mapping_error)`; otherwise report estimated uncertainty or unavailability. An 80-microsecond apparent lead with ±1 ms at each endpoint cannot establish which feed was faster. [GCE time synchronization](https://docs.cloud.google.com/compute/docs/instances/time-synchronization/configure-time-sync).

Public CME documentation defines MSGW/FIFO handling timestamps and message-specific transaction/event semantics, but this research did not establish a public current dataset or universal timestamp pair measuring exactly MSGW receipt to OME receipt. Some event timestamps are shared by private and public messages; subtracting them does not isolate a new physical boundary. Current/historical relative performance announcements are not an absolute per-order measurement. [CME timestamp architecture](https://cmegroupclientsite.atlassian.net/wiki/spaces/EPICSANDBOX/pages/457220437), [MBP event-time definition](https://cmegroupclientsite.atlassian.net/wiki/spaces/EPICSANDBOX/pages/457423069).

Measure that boundary directly in marketlab. Its gateway reactor and OME worker share the market VM's monotonic clock, with separate bounded admission queues per segment. A single OME owner gives atomic source consumption. Bounded fair draining of segment inputs precedes the event kernel's authoritative application order; the chosen order is journaled for replay. Gateway failures are independently scoped, while a marketlab process failure affects all its segments. Record:

| Stamp | Exact boundary |
|---|---|
| `g0` | Complete framed request available before gateway validation |
| `g1` | Timestamp carried in the validated request immediately before release-publishing its OME queue entry |
| `o0` | OME dequeues request and begins processing |
| `o1` | Match/state transaction committed |
| `a0`, `a1` | Private report enqueued, then submitted to socket |
| `m0`, `m1` | Public event enqueued, then submitted to feed socket |

```text
gateway_admission = g1 - g0
queue_handoff = o0 - g1
gateway_to_ome = o0 - g0
ome_processing = o1 - o0
private_output_queue = a1 - a0
gateway_to_private_submit = a1 - g0
```

Report these as `source=MARKETLAB`, `environment=SYNTHETIC_MARKET`, `measurement_kind=OBSERVED_LOCAL`, with the market host/boot/clock ID. A rejected command has no OME interval, not a zero value. Client send-to-ack/fill uses the execution VM clock and remains a separate interval. Do not halve RTT to infer one-way latency.

Baseline socket runs inject no delay. Fault runs retain requested hold, intended release deadline, actual release and scheduler overshoot at each injected stage. Observed latency includes the real code, queueing and holds; the requested hold is not a measured CME value and cannot always be subtracted to infer an undelayed counterfactual. Virtual runs store logical intervals as `VIRTUAL_SIMULATED` and are excluded from observed timing distributions. A comparison column specifically named actual CME MSGW-to-OME remains null with this evidence explanation.

The optional public normalized sample supports a different historical calculation where valid:

```text
publisher_send_ns = ts_recv_ns - ts_in_delta_ns
event_to_publisher_send_ns = publisher_send_ns - ts_event_ns
```

Use the provider's record/profile timestamp definitions. This is an event-to-publication interval, not pure MSGW-to-OME or current GCP latency. Exclude undefined, saturated-delta, snapshot/reconstruction and invalid-receive records; flag negative/inconsistent results instead of clamping. Group by actual source event when established, otherwise label statistics record-weighted. Preserve clock-domain caveats for publisher-to-vendor receipt. [Timestamp encoding](https://databento.com/docs/conventions/common-fields-enums-types), [Provider latency calculation](https://databento.com/docs/examples/algo-trading/latency), [CME dataset mapping](https://databento.com/docs/datasets/glbx-mdp3).

VPC Flow Logs may assist diagnostics but cannot replace full packet capture or measure application acknowledgement latency. They are sampled/aggregated flow observations, not the packet database. [VPC Flow Logs](https://docs.cloud.google.com/vpc/docs/flow-logs).

### 11.4 Feed correlation and honest missing data

Pair A/B by channel/epoch/sequence/message identity and verified equivalent contents. Retain both physical observations; do not discard B before calculating skew. Missing-copy rates and payload mismatches appear beside paired latency distributions.

The lab publishes private execution reports, native-style A/B events, delayed/conflated WebSocket messages and REST snapshots from the same matching outcomes. Implement the actual WS client/server and REST poller/snapshot endpoint; an unused adapter interface is insufficient. The truth dataset supplies exact identities for testing the joiner, while a second join mode uses only fields available in the exposed messages. Hiding IDs, aggregation, split legs, absent public prints and ambiguous same-price trades must produce corresponding quality classes.

Private/public joins are cardinality-aware: one private fill can have several public representations or no outright leg print; a public aggregate can represent several private events. Price/size/time proximity produces inferred candidates, not an exact match. Persist `EXACT`, `AGGREGATED`, `INFERRED`, `AMBIGUOUS`, `UNMATCHED` and reason codes. Wrong-pair rates are tested against simulator truth. The bundled synthetic feeds provide the complete comparison suite; optional historical samples supply only their documented observable fields. CME describes a Trade Summary/private-report correlation using OrderID and TransactTime and excludes conflated feeds from that method. The observable join implements that scoped key where its profile exposes it. [CME correlation specification](https://cmegroupclientsite.atlassian.net/wiki/spaces/EPICSANDBOX/pages/457638199).

WS conflation delay is distinct from transport delay. For REST, record poll start/end and source-as-of when supplied. Without a source event/time, report freshness or detection intervals, not fabricated one-way tick latency. Null means unavailable, not zero. Percentiles must state which population was paired and what fraction could not be compared.
## 12. Implementation Plan

### 12.1 Module layout and integration contracts

Use a single repository with `core/` for typed units, IDs, commands and reducers; `market_data/` for adapters/books/recovery; `implied/` for recipe compilation and incremental valuation; `execution/` for grants, scheduling, allocation, risk and OMS; `api/` for the HTTP/SSE contract; `marketlab/` for independent exchange/broker models; `capture/` and `analysis/` for artifact ingestion/reporting; `scenarios/` for immutable manifests; and `tests/reference/` for independent mathematical oracles. Share wire schemas and immutable instrument definitions where appropriate, but do not share the client candidate-search implementation with the matching oracle.

Before parallel implementation, freeze typed units, quote/allocation policies, run/session epochs, complete-event boundaries, parent/grant transitions, trace IDs and the packet-to-message association contract. Interface fixtures must be executable without the final network deployment. Each owner contributes stage hooks and faults alongside the functionality, so observability is exercised during integration.

### 12.2 Four-week sequence

| Week | Engineer A: data/rules | Engineer B: core/simulator | Engineer C: algorithms/risk | Engineer D: API/cloud/evidence | Integrated completion gate |
|---|---|---|---|---|---|
| 1 | Typed definitions, native-layout manifest, MBP/A-B event commits, recipe interfaces | Event kernel, gateway protocol, direct matcher, core/OMS state skeleton | Unit algebra, denomination baseline, grants/risk rows, shared-resource oracle | HTTP submit/read/cancel skeleton, trace contract, GCP mirrored probe, raw archive | API parent causes risk-checked orders through energy and equity sockets; acknowledgements/fills link to actual captured bytes |
| 2 | Recovery, source provenance, calendars/BF/CF/ratio, scalable strip valuation | Transactional implied matching, allocation primitives, cancel/status/replay, TWAP | Bounded joint search, partial-fill bounds, fractional interval completion | Idempotency/ETags/SSE resume, packet reassembly and Parquet queries, gateway-stage timings | Shared-capacity and denomination cases execute; stale/unknown sources and duplicate commands cannot create extra exposure |
| 3 | SA/FS/AI and option/FX rule profiles, mixed-tick cases, eligibility/UDS invalidation | RFQ/UDS and advanced allocation fixtures, broker, static/adaptive VWAP, public variants | Fund scenarios/cumulative tolerance, economics of broad strategies, adverse cases | WS/REST observers, correlation quality, coherent snapshots, report and sealing | Combined API/scheduling/implied/substitution run with multiple segments, broker and asynchronous fault; every rule family has a network execution fixture |
| 4 | Independent parity and broad-family/long-strip stress | Race/recovery/overload qualification and fixes | Search-cutoff quality, risk/cost/schedule comparative experiments | Capture integrity, open-loop cloud benchmarks, reproducible report/archive | All required gates below pass with explainable ledger, coverage and capture quality |

Core state and simulator work are shared early through stable interfaces: A supplies declarative rule definitions and source tests; C supplies exact allocation/risk oracles; B owns the state transitions and independent matcher; D owns end-to-end client and evidence tests. The broad rule catalog uses common modules rather than four separate engines. Final integration begins with the first gateway/API vertical path, not in week four.

Critical dependencies are explicit: complete book events precede implied validity; action quantity/quote/value contracts precede allocation; fills and public depletion fences precede repeated waves; shared committed simulator events precede cross-feed joins; actual cloud mirror setup precedes capture qualification. Optional public data acquisition runs alongside these tasks and cannot gate synthetic execution.

### 12.3 Release boundary

Required work includes every family/profile in §8.3, the external API, independent exchange/broker execution, schedules/substitution, real network feed comparisons, GCP capture and qualification evidence. Larger product universes, extra public import formats, calibrated market-impact models, hardware timestamping and additional cloud machine comparisons can extend a completed platform. Production exchange connectivity, certification, clearing and account-credit integration require separate projects and are not hidden dependencies of this release.

## 13. Verification, Benchmarking and Acceptance

### 13.1 Completion gates

| Gate | Required evidence |
|---|---|
| Data path | Pinned supported-layout manifest; independent byte vectors; definitions/book/trade/status decoding; A/B, event and snapshot tests; unknown material message invalidation |
| Broad implied rules | Each supported family matches through native LAB targets, changes positions and produces public/private evidence; eligibility negatives are enforced |
| Deeper ticker plant | Incremental/full-recompute parity, long-strip resource accounting, depth-one versus depth-two matching/publication experiment and explicit truncation |
| Integrated allocation | Denomination baseline, shared-resource search and fractional fund influence actual submitted children; every returned incumbent is feasible |
| Temporal execution | Immediate/TWAP/static/adaptive VWAP use the same grants/OMS; partial fills, participation, deadlines, pauses and cancellation change later waves |
| API | External HTTP client creates, monitors, pauses/amends/resumes and cancels; idempotency, ETag and snapshot/stream race tests pass |
| Segments/broker | Independent sessions and wrong-segment refusal; one segment fails while independent work continues; fractional DAY partial/cancel race |
| Financial state | Exact ledger/reconciliation, legal bundle quantities, no duplicate posting or use of UNKNOWN capacity, all-partial-state risk and parent conservation |
| Evidence | Real GCP mirrored packets, source-to-child DAG, raw-byte extraction, API/gateway/OME/ack/fill timings and qualified A/B/private/public/WS/REST comparisons |
| Repeatability | Reproducible runner, hashed profiles and artifacts, deterministic reducer replay, independent oracles, open-loop load and capture-overhead results |

Each feature must alter the integrated platform's behavior. A notebook calculation, unused adapter, static eligibility table or empty metric column is not its implementation. The unavailable actual-CME gateway-to-OME boundary is resolved by the documented measured LAB boundary and separately named historical analysis, not a fabricated sample.

### 13.2 Mathematical and rule tests

Use exact rational reference calculations with control flow independent of C++ production code.

- **Construction and pricing:** signed legs, negative prices, mixed multipliers, side-directed ticks, legal target quanta, quantity/quote-ratio differences and repeated sources. Verify strategy quantity, quote and postings independently.
- **Broad structures:** SP/SD/AQ signs; BF/CF IN and legal OUT; split middle legs; three- and 26-leg SA; FS settlement allocation; four-leg AI positive and disallowed AI/AB negative cases; direct versus implied allocation views with no duplicate postings.
- **Current exceptional rates:** all three documented mixed-tick patterns, off-grid private allocation, split middle quantities and absent outright public prints.
- **Options:** eight pair shapes plus short SA/GD; correct product-group/strike/type validation; RFQ wait/expiry/nonextension; non-OPEN cancellation; creation acknowledgement before authoritative definition; cabinet transition; variable-tick boundary; no recursive implied source; quote-protection removal and futures-UDS negative case.
- **FX:** direct-only triangle paths, non-inverted/inverted conversions, rounded report versus exact settlement, residual posting and side reversal. Three displayed prices must not enable recursive construction.
- **Allocation stages:** F/A/C/O/K/Q/S/T, integer residuals, minimum pro-rata allocation, TOP qualification/cap/loss, refreshed display priority and no implied TOP/LMM rights. Shared-origin slices cannot overconsume a leaf. A two-lot ratio OUT source under pro-rata/leveling with an odd aggressor quantity cannot produce a fractional bundle.
- **Incremental valuation:** compare full recomputation after price/quantity changes, deletions, state/definition changes and recovery. Count illegal Cartesian tuples and enforce memory budgets; no stale derived result can survive a dirty source.
- **Planner:** exhaustive small universes, every forced cutoff, origin-diverse alternatives, incomparable risk/cost vectors and repairable partial-factor imbalance. Compare bounded-search gaps only against the identical candidate universe or explicitly name a larger-universe comparator.
- **Denominations:** exact 27/127 nano examples, native tick differences, insufficient depth/margin and close-instrument versus exposure semantics.
- **Fractional completion:** interval result versus explicit small share grid, zero/negative coefficients, min notional, cumulative fees, uncertainty rejection, stale holdings, inventory-covered sells and exact rational progress across fills.
- **Scheduling/risk:** TWAP/VWAP cumulative examples; zero time/volume, no look-ahead, old jobs, grant retry/return, participation, halted windows and late fills. Enumerate partial-fill corners to verify each linear risk support bound.

Worked quantities are arithmetic fixtures, not measured performance. Require one favorable deeper/substitution case, a greedy shared-capacity counterexample, and adverse/shifted scenarios where the system refuses a route or a simpler benchmark wins.

### 13.3 Protocol, API and fault tests

Fuzz lengths, repeating groups, null fields, templates, versions, string precision and event boundaries. Test A-first/B-first, one-path and both-path loss, mismatched duplicates, channel/session epoch reuse and recovery overflow. Independently reviewed bytes are required; an encoder/decoder round trip alone can preserve a shared bug.

Run real HTTP clients for duplicate concurrent submission, lost response/retry, conflicting keys, stale ETags, amend-versus-fill, pause/resume, cancel-versus-partial-send, slow SSE subscribers, expired cursors and overload. A snapshot plus subsequent events must reconstruct the same state as the core projection at a later cut. A disconnected API client does not terminate a live parent.

Inject partial socket writes, delayed/missing acknowledgements, duplicate reports, out-of-order replay, broker persistence, fill/cancel races and corrections. Reuse the same command/report sequences on different segments to verify namespace isolation. Deliver private fills before public depletion; subsequent waves must retain holds until the relevant publication fence/snapshot. Verify native summary and legs post only once.

Terminate the core, planning worker, market process, individual gateway connection, writer and collector at selected boundaries. Verify requested/committed send fences, possibly-sent children, reserved control capacity, queue/spool exhaustion, upload failure and manifest reconstruction. Old boot/run identities cannot resurrect orders. A discovered capture gap changes evidence quality even if application state still reconciles.

One combined qualification scenario must include external submission, simultaneous energy/equity parents, deeper implication, denominations, fractional proxy, schedule feedback and an asynchronous fault. The broader options/rates/FX fixtures run through the same executable, interfaces and artifact pipeline in additional manifests. All final positions, unresolved orders and source-to-child relations must be explainable.

### 13.4 Performance experiments

Benchmark native decode, event commit, implied invalidation/refresh, planner queue/search/revalidation, risk reservation, API queue/application, socket submission, gateway admission/OME processing, acknowledgements and each fill. Report count, p50/p95/p99/p99.9 when sample size supports them, maxima, timeout/missing rates, throughput, CPU/memory, queue occupancy, candidate coverage and capture/trace loss. Use open-loop scheduled arrivals; a generator that waits for responses can conceal overload.

The base run is 30 minutes at 10,000 aggregate packet observations/second, then 60-second bursts toward 100,000/second and a sweep to saturation. The base manifest contains 12 instruments, five searched levels, 16 active recipes, four parents and at most four dirty recipes per ordinary update, with specified message packing and book/trade/control mix. A/B copies count separately in the aggregate packet rate. Separate manifests exercise all 256 recipes becoming dirty, 26-leg strips, deep shared-source chains and maximum parents. A packet-rate result without recipe/fan-out/work details is insufficient.

Initial processing targets at base load are p99 receipt-to-direct-commit below 250 microseconds, affected-implied publication below 1 ms and grant-ready-to-send-call below 5 ms. They include queueing and revalidation, exclude intentional schedule waiting and identify degraded/incomplete observations. These are targets to measure on the provisioned machines, not CME/GCP guarantees or claimed results. Publish the attained envelope and failed targets if correctness-preserving optimization cannot meet them; do not improve a latency result by hiding omitted derivations.

Compare capture/tracing on and off with identical manifests, while keeping correct execution in both. Measure API load separately from market bursts. Record simulator scheduling lateness so its own overload is visible. Same-host gateway admission plus queue handoff must equal gateway-to-OME; modeled holds and observed delays occupy different columns. Clock steps, missing spans, TCP offload differences, ambiguous trades and REST skipped versions must affect the relevant metric-quality fields.

### 13.5 Execution-quality and reproducibility artifacts

Compare direct-only price/fee allocation, exact denomination allocation, shallow/deep implied routing, integrated shared-resource allocation, futures-only versus permitted fund, and TWAP/static/adaptive VWAP under matched mandates and constraints. Report completion/residual, common-reference implementation shortfall, fees, schedule deviation, exposure error, gross risk and message counts. Synthetic completion or cost improvement does not establish real-market profitability or impact behavior.

Use paired seeds and independent scenario/day blocks for uncertainty estimates; dependent ticks are not millions of independent trials. Freeze prior volume profiles before evaluation, and include a distribution-shift case where adaptive VWAP performs worse. Historical samples can test decoding/workload realism but cannot validate unseen counterfactual fills.

Each accepted run supplies a configuration/profile manifest, software/build identity, source provenance, deterministic event journal, independent expected results, PCAPNG segments, Parquet datasets, completeness audit and generated report. A clean machine must reproduce logical results from the sealed inputs and regenerate the report without contacting an exchange. Real socket timing is reproducible as an experiment with measured variability, not as identical nanosecond values.
