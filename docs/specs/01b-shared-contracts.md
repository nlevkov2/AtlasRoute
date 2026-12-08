# Task 1B — Shared Contracts, Protocols and Observability

**Project:** AtlasRoute

**Status:** Overall technical direction and architecture approved; decomposition under review; implementation not authorized

**Date:** 30 November 2026

**Contract baseline proposed:** `atlas-contracts/1.0.0`, LAB wire version `1`

The requirements source is **AtlasRoute Engineering Specification, 29 November 2026**, SHA-256 `fcdbfe8b9b87aebc34851f90360bf1e6da6243cc2e881cb6d182679639db9ddd`. **M§n** refers to its section numbers. **[M]** identifies a master requirement, **[D]** a task-level design decision, and **[F]** a future runtime implementation obligation whose contract is defined now. Detailed choices are [D] unless labeled otherwise. The master prevails over a conflict; report it rather than silently changing a contract.

This document owns its detailed subtask scope. The [Task 1 overview](01-foundations.md) supplies shared authority, traceability, scope and open items. The three task documents preserve the full foundation requirements and eventual acceptance criteria. Cross-document links identify imported contracts, not permission to omit an owned deliverable. No application implementation is authorized by this document update.

## 1. Objectives, scope and non-goals

Build dependency-complete shared data structures, communication schemas and pure binary codecs on Task 1A. Freeze normalized market events/recovery, candidate resources, execution/OMS/planning/risk interfaces, API and observability contracts so each workstream can develop independently.

This task implements the bounded codecs, queue adapter, validators, fixture exporters and probes specified below. It imports, rather than redefines, 1A financial units, instrument economics and immutable configuration. Trading reducers, matching/search/risk algorithms, reactors/servers, capture and deployment remain future work.

No order matching, implied valuation, candidate search, denomination optimizer, risk reservation reducer, ledger posting reducer, schedules, live API server, sockets, capture agent, Terraform/deployment, SQL database or analytics UI is implemented in this task. No real CME credentials/connectivity, production order transport, iLink/FIXP certification, external credit/clearing, paid data dependency, speculative sharding, generic plugin framework or general optimization solver is introduced. [M: M§1, M§3, M§8.3, M§12.3]

Task 1 acceptance is **not** acceptance of Phase A market data, the master’s week-one network/capture gate, or any master release gate. Those remain mandatory later. [M: M§12.2, M§13.1]

## 2. Requirements and entry dependencies

G1A must pass for the imported [Task 1A foundation](01a-core-foundations.md). Use its exact types, static policies, declarative RecipeSpec, catalog/profile definitions, manifest shape and hashes. R01–R17 and their master references remain in the [overview traceability matrix](01-foundations.md#3-requirements-and-dependency-traceability); M§3–5 and M§7–12 require the ownership, market/session, financial and evidence boundaries below.

Task 1B supplies the native-layout manifest schema and honest DECLARED capability; exact SBE byte-layout conformance remains a separate market-data audit. No GCP deployment, paid feed or live broker is needed for LAB contract fixtures.

## 3. Dependency-ordered implementation plan and Gate G1B

**Entry:** G1A has passed for the imported foundation subset. All 1A contracts remain in force. A 1B change that would alter a released financial unit, identity or static policy follows [§7.5](#75-compatibility-and-change-rules) change review rather than silently redefining 1A.

**Technical scope:** candidate/resource/coverage structures in [§4](#4-candidate-resource-and-coverage-structures); all [§5](#5-market-data-event-and-recovery-contracts) normalized market-data/event/recovery contracts and native-layout manifest schema; [§6](#6-execution-concurrency-and-api-boundary) execution/API/concurrency boundaries; all [§7](#7-versioned-lab-wire-contracts) LAB framing/payload/chunk codecs and compatibility rules; [§8](#8-time-tracing-artifacts-and-health) clock/trace/journal/byte-association/health/archive/result contracts and fixture exporter. Finalize the corresponding registries, JSON schemas, shared validation and bindings to the 1A manifest. Preserve every runtime non-goal and every [F] obligation.

| Step | Deliverable | Dependency | Focused check before release |
|---|---|---|---|
| 1B.1 | Shared operational enums, owned envelopes, pool handles, resource/view/cut references and common clock/causal references; domain schema/field registry | G1A | Headers compile independently; imported unit/epoch meanings match 1A; no unresolved material references in a released subset |
| 1B.2 | Complete-event/view/recovery and candidate/resource/coverage contracts; native-layout manifest schema; LAB market-data and recovery registries/codecs | 1B.1 and referenced 1A definitions | Reviewed independent vectors, event/cut/snapshot bounds and invalid-input checks; native capability remains DECLARED |
| 1B.3 | Command/report/economic-group and grant/job/result/reservation/projection interfaces; LAB gateway registry/codecs; queue adapter and dispatch/overload/pool-ownership contracts | 1B.1; resource/view/cut shapes from 1B.2 for planning/reconciliation | Independent gateway vectors and fixture consumers; representative lifecycle/unknown-send/group cases; FIFO/full/wrap checks and stale-handle rejection |
| 1B.4 | Complete OpenAPI/JSON contracts, API normalization/idempotency/ETag/cursor examples and API-to-core projection probe | Relevant command/projection shapes from 1B.3 | All M§7 endpoint schemas present; examples/reference resolution pass; no API listener or reducer implied |
| 1B.5 | Trace/clock/stage/edge/health/archive/result schemas; journal/trace codec, byte-association fixtures and JSONL exporter | 1B.1 and entity/cut references from 1B.2–1B.4 as used | Independent record vectors; representative DAG/cut/clock/range/correlation negatives detected; manifest bindings complete |
| 1B.6 | Dependency-complete contract subsets, three workstream probes, compatibility snapshots and complete 1B bundle | Relevant preceding rows; all rows for full G1B | Engine/simulator/API probes compile and exchange released fixture artifacts; no unresolved schema imports or missing material field definitions |

These are dependency relationships, not a requirement to finish all of one row before drafting the next. Common clock/cut/entity definitions needed by several rows are frozen in 1B.1; the specialized observability records/exporter remain 1B.5. Codec implementation follows its own complete field/schema definitions. For example, an API schema can be completed once its command/projection types are frozen without waiting for an unrelated market-data codec or exporter. A dependent planning contract must import a frozen resource/view shape even when its producer codec is still being implemented.

**Rolling contract releases:** publish market-data/recovery, execution/session, API, and observability subsets individually when all their imported definitions and relevant implemented codecs/probes pass focused checks. Each release records the exact included files/revision/hashes, code versus schema-only capabilities, reviewed independent vectors where bytes are involved, passed checks, affected-consumer acknowledgement and outstanding 1C verification. A schema-only future runtime interface is valid only where the existing scope calls for a contract; a codec promised by Task 1 remains an implemented 1B deliverable, not a declaration substituted for code. Do not advertise a subset as ready for byte-level integration before its required codec/vector checks pass.

**Gate G1B:** every 1B deliverable is present; all rolling release dependencies resolve; public headers, schema examples, focused byte vectors, ownership checks and three independent probes pass; the complete 1B artifacts are bound into valid immutable configuration fixtures. This establishes the initial evidence for A02/A05–A10/A12/A14, while 1C completes the comprehensive proof. Teams need not wait for full G1B or 1C to use an already released dependency-complete subset.

## 4. Candidate, resource and coverage structures

Import immutable RecipeSpec, quote/allocation policies, exposure/progress mappings and admitted representation bounds from [Task 1A, section 6](01a-core-foundations.md#6-instrument-rule-and-immutable-run-contracts). Engine and simulator share that declarative universe/hash while independently implementing discovery and matching.

`PrimitiveResourceKey = {instrument_id, direct_or_known_source_domain, side, price, lineage_epoch}`; a resource version additionally records the view/cut and conservative available native quantity. Rank is not identity: an insertion shifting depth levels cannot replenish a resource. Because MBP does not expose order identity, lineage is a client reconciliation construct; it is never described as a known exchange order handle. A gap/reset retires the affected lineage, invalidates candidates and requires rebasing. Outstanding holds are retained until the wave's public fence/snapshot resolves, even when an update deletes/recreates an equal-priced level.

`CandidateView` contains target/side, exact theoretical quote, displayed quote, legal order limit, target quantum, maximum bundle count, delivered exposure/progress, fee/friction policy inputs, source consumption vector with multiplicities, source view references, recipe/policy versions, composition depth, conflict-component ID, evidence references and actionability. `OpportunityKind = DIRECT | DISSEMINATED_IMPLIED | LOCAL_DERIVED`; independent `Actionability = NATIVE_VERIFIED | LAB_NATIVE | ANALYTICAL_ONLY`. Neither kind implies actionability. Disseminated implied liquidity with unknown origins is an opaque alternative mode in its conflict component, not additive capacity alongside known-origin paths. [M: M§8.4–8.5]

The resource vector records **lots per bundle**; order quantity is `bundle_count * target_quantum`. For `S=2*A-B`, OUT via `S+B` has quantum two A lots. Split middle legs can consume distinct levels of the same instrument; repeated resources sum consumption. All capacities count integer legal bundles. Candidate origin vectors are predictions used for conservative reservation, not instructions to the matcher.

Freeze two separate result classifications:

- `Coverage = COMPLETE | PARTIAL | UNAVAILABLE`, plus scope/universe hash, searched levels/depth, examined/remaining work and truncation reasons. COMPLETE means complete in that declared domain only. Dirty/invalid source results are unavailable immediately.
- `SearchStatus = OPTIMAL_IN_STATED_UNIVERSE | INFEASIBLE_IN_STATED_UNIVERSE | FEASIBLE_BUDGET_LIMIT | NO_FEASIBLE_FOUND_WITHIN_BUDGET | STALE_INPUT | INVALID_INPUT`. The first two require exhaustive analysis; candidate coverage and search status remain separate. No `NO_LIQUIDITY` inference from a client cutoff. Simulator capacity exhaustion is `SIMULATOR_CAPACITY_EXCEEDED`, not a market rejection. [M: M§8.5–8.6, M§9.5]

## 5. Market-data event and recovery contracts

### 5.1 Observation versus canonical state

`PhysicalObservation` records run/host/boot, source adapter/channel/path (`A`, `B`, WS, REST or historical), local receive ordinal, first/final required byte timestamps, raw byte span reference, optional kernel timestamp, and decode outcome. Preserve both A/B observations before deduplication. Native packet keys use channel/reset epoch/packet sequence; entry keys additionally retain per-instrument sequence and message/entry ordinal. Chosen-copy identity and the physical observation links are journal inputs. Equal keys with different canonical payload bytes are integrity failures, not ordinary duplicates. Compare the logical protocol region, excluding path-specific transport metadata.

The normalized `MarketRecord` tagged variant has:

| Variant | Essential fields |
|---|---|
| `Definition` | Immutable InstrumentSpec/reference, source namespace, authoritative definition/capability version |
| `BookDelta` | Instrument, explicit/disseminated-implied domain, side, action, price, quantity, optional rank, instrument sequence |
| `Trade` | Published trade identity if available, instrument, native report quantity/unit, price, event time semantics, correction/bust reference, benchmark-volume classification |
| `SecurityStatus` | Instrument/product scope, raw source state, normalized execution/implication permissions, eligibility/activation changes |
| `EventEnd` | Channel epoch, event ordinal, complete-event indicator and covered message/sequence range |
| `UnknownMaterial` | Raw schema/template/version and best identifiable scope; invalidation reason |

Task 1 freezes a small normalized book-operation set: `INSERT_RANK`, `CHANGE_RANK`, `DELETE_RANK`, `DELETE_FROM_RANK`, `CLEAR_SIDE`, `UPSERT_PRICE`, `DELETE_PRICE`. Rank is one-based on wire, converted explicitly internally. Native-layout descriptors map their actual update semantics to these operations; the adapter must not guess that every feed is an upsert. Quantity zero is a valid value only where the operation's source semantics permit it; a delete is an explicit operation. A negative quantity, invalid rank or nonmonotonic price ordering invalidates the affected event. Crossed direct books may be observed and flagged; do not fabricate corrections or silently reorder updates.

`CompleteMarketEvent = {run/config/catalog refs, channel/epoch, event_ordinal, first/final message keys, instrument_sequence_cuts[], ordered_records[], observation_refs[], causal_refs[], event_time?, validity}`. It can span packets and affect several instruments. Only an event with an authoritative end boundary can be committed. The core exposes all its mutations together, advances one core sequence and publishes immutable view versions; observers cannot see half a spread/leg event. If assembly fails, none of its staged mutations publish. Bounded complete-event fixture validation is implemented now; assembly/book reducers are future work.

`BookViewRef` names instrument, domain, catalog/lineage epoch, view version, complete-event cut, depth actually known, validity and coverage. Explicit MBP, disseminated-implied MBP and local-derived views are separate. Depth below the retained range is **unknown**, not empty liquidity. A gap/stale state can leave a diagnostic last view, but it cannot be actionable. Only documented harmless non-book templates can be skipped; unknown material scope invalidates known instruments, otherwise the channel. [M: M§5.2, M§8.2, M§9.7]

### 5.2 Recovery and public depletion

Freeze `SynchronizationState = UNSYNCHRONIZED | LIVE | GAP_DETECTED | SNAPSHOT_PENDING | APPLYING_SUCCESSORS | FAILED`. The future reducer must enforce:

1. Startup has no tradable book before definitions, state and a consistent initial snapshot/event baseline.
2. A missing canonical packet may be repaired by the other path within the configured arbitration window; do not commit an incomplete event while waiting. Unrepaired loss invalidates the dependent scope.
3. `SnapshotRequest` carries channel/epoch, affected scope and optional causal-after reference; `Snapshot` carries snapshot ID, authoritative complete-event/channel cut, catalog definitions/state and separate direct/implied depth, plus chunk count/hash if fragmented.
4. Buffer successors within both packet-count and byte bounds. Install the complete snapshot atomically, discard predecessors at/below the cut, verify successor continuity and apply in order. A snapshot from a wrong epoch or a non-event cut is rejected. Overflow or inconsistency restarts synchronization, never skips a gap.
5. `PublicationFence` is a LAB-only order/wave association with a vector of `(channel_id, channel_epoch, packet_sequence, message_ordinal, event_ordinal)` watermarks. It contains no hidden origins/prices. Clear consumed-source holds only after **all** relevant public cuts commit through those watermarks, or a demonstrably causally later snapshot covers them. Receiving the fence or a private terminal report alone releases nothing. The message ordinal distinguishes two complete events packed into the same packet; recovery applies messages after the exact cut rather than discarding an entire shared packet.
6. If actual native source choice is opaque, invalidate/rebase the whole conflict component after the fence rather than debit only the predicted path. A channel epoch mismatch requires recovery evidence, not numerical comparison across epochs.

These are contract transitions for tests and future reducers, not a Task 1 feed-recovery implementation. [M: M§5.2, M§8.9, M§9.7]

### 5.3 Native documented subset and LAB separation

Pin two manifests independently: native documented layout support and LAB matching-rule support. Task 1 implements the native-layout **manifest schema**, required semantic inventory, source provenance and unsupported-template policy. It does not claim current-schema conformance or implement SBE accessors. The market-data implementation task must populate/audit exact schema ID/version, template IDs, block lengths, group dimensions, nulls/scales, packet/message framing and event flags **before** engine/native publisher integration. Required semantic inventory is definitions (including listed legs), explicit/implied MBP, trades, security state and snapshot/recovery cuts. Options/FX fields outside the audited subset use the separate LAB format.

This is a deliberate boundary: all normalized contracts and the executable LAB codec are frozen now; unverified CME byte offsets are not invented to make a manifest look finished. Task 1 leaves native capabilities `DECLARED`, with no enabled native trading channel. This defers the master’s native-layout implementation gate to the actual market-data task without deleting it. [M: M§6.3, M§12.1–12.2, M§13.1]

The public [CME production directory](https://www.cmegroup.com/ftp/SBEFix/Production/) and its [Templates directory](https://www.cmegroup.com/ftp/SBEFix/Production/Templates/) were inspected during this review; the latter lists `templates_FixBinary.xml` and `templates_v13.xml`. A direct XML retrieval did not complete, so no XML bytes/hash or template-number claims are certified here. The manifest/acquisition tool must take a concrete source URL and expected hash; it must never follow a changing directory implicitly. Public acquisition failure leaves the documented-subset path and LAB tests available, with honest capability metadata. Historical normalized CSV/FIX are separate adapters and cannot masquerade as native A/B packets. Never append LAB fields to a CME template.

## 6. Execution, concurrency and API boundary

### 6.1 Owned command and result envelopes

Each boundary envelope includes run/config identity, producer/boot/owner sequence, typed command/event ID, causal references, payload version and owned payload or generation-checked pool handle. Spans into reactor buffers and pointers into mutable books cannot cross a queue. A small immutable job is copied; larger buffers remain owned by a bounded pool until the receiving owner explicitly releases them. No mutable `shared_ptr<Book>` or general shared-memory reclamation scheme is allowed. [M: M§3, M§11.1]

| Interface | Input → output contract; mutation owner |
|---|---|
| `Book.commit` | CompleteMarketEvent → immutable view refs/invalidation effects; core |
| `Implied.refresh` | Changed leaves, profile and deterministic work budget → CandidateView set/Coverage; core |
| `Scheduler.grant` | Parent snapshot, timer firing and eligible canonical volume cut → Grant; core |
| `Planner.choose` | Owned PlanningJob → PlanningResult proposal; worker |
| `Risk.reserve` | Revalidated proposal/account snapshot → all-or-nothing Reservation or reason; core |
| `Session.submit` | AuthorizedChild → TransportOutcome and byte cursor; I/O owner |
| `OMS.apply` | Ordered private report/economic group → ledger/lifecycle/holds; core |
| `API.apply` | Validated CoreCommand → committed outcome and public projection/cursor; core |

These are typed data-in/data-out contracts, not mandatory virtual classes. Public headers must compile with small fake consumers. This task implements constructors/validation/serialization and contract probes; it does not implement the listed trading operations.

### 6.2 Parent, grant, job, wave and child records

`ParentSpec` requires run/client instruction ID, mandate, direction, named instrument or approved exposure basis, exact target, allowed instruments/substitution profile, schedule/calendar, benchmark/volume profile where applicable, schedule interval/deadline, maximum wave progress, price guards, participation basis/cap, residual tolerance, lifetime fee/cash/margin/gross limits and completion policy. Socket schedule times are UTC mapped once into a monotonic run clock; virtual schedules carry logical timestamps. Reject mixed domains. An immediate schedule still uses grants/risk/OMS. No API command creates a child directly. [M: M§5.3, M§7.3, M§8.8]

Freeze orthogonal state fields:

| Record | States/fields |
|---|---|
| Parent lifecycle | `ACTIVE`, `PAUSE_REQUESTED`, `PAUSED`, `CANCEL_REQUESTED`, `TERMINAL`; separate admission failure and terminal outcome |
| Parent operational condition | `READY`, `WAITING_FOR_DATA`, `WAITING_FOR_RECONCILIATION`, `BLOCKED_UNKNOWN_CHILD`, `BLOCKED_RISK`, `DEADLINE_REACHED`; reason and since-time required |
| Terminal outcome | `FILLED`, `CANCELLED_WITH_RESIDUAL`, `FAILED_WITH_RESIDUAL`; final residual/risk/reconciliation metadata |
| Grant | `AVAILABLE`, `IN_PLANNING`, `COMMITTED`, `RETURNED`; amount, consumed/returned subamounts, parent/config version and expiry |
| Planning job | `QUEUED`, `RUNNING`, `SUPERSEDED`, `COMPLETED`; unique job ID and acknowledged ownership |
| Child lifecycle | `AUTHORIZED`, `QUEUED`, `SUBMITTED`, `WORKING`, `TERMINAL`; separate terminal reason |
| Child cancellation | `NONE`, `REQUESTED`, `PENDING`, `CONFIRMED`, `REJECTED` |
| Execution certainty | `NOT_SENT`, `KNOWN`, `UNKNOWN`; independent of quantity already filled |
| Wave reconciliation | `OPEN`, `PRIVATE_RESOLVED_PUBLIC_PENDING`, `RECONCILED`, `BLOCKED` |

There is no independent “PARTIALLY_FILLED” lifecycle that erases working/cancel-pending status. Filled quantity, cumulative fees, maximum remaining fillable quantity and diagnostic pending request IDs are explicit. A terminal child can retain a public-liquidity hold; a terminal parent has all private child uncertainty resolved, and its reconciliation status remains visible until all public holds are settled. PAUSED requires both terminal children and reconciled holds. [M: M§5.3, M§7.5, M§8.9]

`Grant` records exact rational progress, not native lots. Schedule target quantization is separate from per-fill progress. At all normal transitions:

```text
confirmed_progress + maximum_still_fillable_progress + unspent_grants
    <= admitted_parent_progress
```

A plan may use only part of a grant; atomically commit the reserved portion and explicitly return the rest. Grant return means no double release on the next timer. Stale/no-feasible results return or reactivate the grant with bounded retry; an available grant wakes on a qualifying price/state improvement. Cancellation/amendment supersedes old jobs before authorizing new children. One outstanding job and one unresolved wave per parent; one unresolved wave per shared-liquidity conflict component, with independent components allowed concurrently. [M: M§5.3, M§8.8–8.9]

`PlanningJob` owns parent/config/grant refs; catalog/profile versions; immutable action/resource/risk/account snapshots; admission reference prices; now/deadline; work budget; coverage/universe hash and retry cause. `PlanningResult` returns job/version refs, selected bundle quantities/proxy mode, predicted progress/friction, exact constraint summaries, search status, work counts and candidate coverage. The worker cannot reserve or send. Core revalidation checks run, dispatch fence, parent/grant version, deadline, capabilities, source capacity, limits and account risk. A newer view may be accepted after exact revalidation; version equality is only a fast path. Superseded results cannot release a second grant or create children.

`Reservation` names parent/wave/children, source/conflict holds, maximum progress, exact cash/inventory/margin/fees, and both signs of every scenario risk row. Partial-state safety for independently fillable children uses `h*p + sum(max(0,h*r[i]))`; atomic native strategy legs may be correlated only under their declared profile. The reservation spans segments and broker under one core authority, but sending children is not atomic. Reserve all or reserve none; an unsent rejection returns only demonstrably unsent commitments. [M: M§8.9]

### 6.3 Reports and economic execution groups

An execution report has transport report identity/sequence and separate stable economic execution identity. `EconomicExecutionGroup` contains original child ID, execution ID, group version, native target quantity/price, allocated posting legs, currency settlements, fees, exact progress, publication fence, and optional nonposting strategy/leg views. Posting legs carry their own instruments, signed quantities, exact allocated prices and posting roles. A strategy summary and its legs describe one execution, never two ledger fills. Native target cumulative/leaves quantities are not the sum of absolute leg lots.

If reports are fragmented, each fragment has group ID/version/index/count and total content hash. Do not post an incomplete group. Bounded staging exhaustion, a gap or conflicting duplicate leaves the child unknown and initiates reconciliation; do not post whichever leg arrived first. Incremental fills have distinct execution IDs; replay retains original IDs. Corrections/busts identify the exact prior execution/group version, reverse its identified postings once and apply an explicit replacement. Unknown or conflicting correction references freeze the affected financial scope pending reconciliation. Preserve lifetime expenditure/progress adjustment and expose any newly revealed limit deficit rather than clipping it. [M: M§5.3, M§8.9, M§13.3]

### 6.4 SPSC lanes, dispatch fencing and overload

Use a small nonblocking adapter over Boost.Lockfree `spsc_queue`, with explicit `try_push/try_pop`, fixed descriptor capacity and owner registration in debug builds. Its documented single-writer/single-reader requirement is the reason to use one queue per producer/consumer pair; do not put both reactors on one producer lane. [Boost SPSC contract](https://www.boost.org/doc/libs/1_83_0/doc/html/boost/lockfree/spsc_queue.html)

Future lane topology: I/O→core market/private/control queues; API→core ordinary/safety queues; worker→core results; core→worker jobs; core→I/O ordinary/safety dispatch; core→API outcomes/projections. Each actual journal/trace producer has its own writer lane. Proposed descriptor capacities: market 4,096; private reports 4,096; API ordinary 1,024; every safety/control lane 256; job/result lanes 64; trace lanes 16,384. Pools have separate byte budgets. A queue slot contains a bounded descriptor, not a maximum-sized candidate/event payload. Actual manifests record all capacities and high-water marks.

Contract overload behavior:

- API ordinary queue full: pre-admission 503; no invisible core command. A reserved safety path remains available for cancel/pause/status.
- Market-data observation queue full: record health/loss, invalidate the affected channel and synchronize; no dropped packet treated as valid state.
- Private report queue/pool exhaustion: stop new dispatch, keep commitments reserved, close/backpressure the affected reliable stream as required and reconcile; never silently drop fills.
- Job queue/pool full: preserve grant and retry fairly; no unbounded allocation or blocked core.
- Trace/journal loss: captured qualification fails and requests the stop fence; preserve health evidence and outstanding-order management. Correctness-only cannot falsely advertise a replay-complete journal.
- Safety lane exhaustion: a latched monotone stop-request/fault flag remains observable independently of ordinary queues; no new frame may begin. Existing possibly sent children remain reserved. Status/cancel work resumes after transport recovery; full capacity never implies a successful cancel.

`DispatchToken = {run_id, boot_id, parent_version, reservation_id, dispatch_fence_generation}` accompanies each authorization. Before writing the first byte of each frame, I/O checks the current token/fence. `SendAttempt` records child/session/connection identity and intended stream range. `TransportOutcome` distinguishes `REJECTED_BEFORE_SEND`, `ZERO_BYTES_SENT`, `PARTIAL_POSSIBLY_SENT`, `FRAME_SUBMITTED`, `TRANSPORT_FAILED_UNKNOWN`; socket submission is not exchange acknowledgement. A partial frame must finish or the connection closes; no cancel bytes interleave. I/O returns `FenceAck` with generation, last-started frame, exact per-connection byte cursor and all affected attempt IDs. A stop command commits only after this acknowledgement. Stop prevents new children and allows reserved cancel/status traffic. These runtime operations remain [F]. [M: M§5.4, M§7.5, M§11.1]

### 6.5 External API schema freeze

Task 1 supplies OpenAPI 3.1.1 and reusable JSON Schemas for **all** M§7.2 endpoints, including UDS/RFQ, editable configuration, pause/resume/cancel, paginated orders, coherent snapshot, SSE and health. Pinning a 3.1 patch version preserves the master's 3.1 choice. [OpenAPI 3.1.1](https://spec.openapis.org/oas/v3.1.1.html)

Core commands are `SubmitParent`, `PauseParent`, `ResumeParent`, `CancelParent`, `AmendPausedParent`, `CreateDefinition`, `RequestRFQ`, `ReadProjection` and `ReadSnapshot`. Every mutation envelope has authenticated client ID/scope, run epoch, idempotency key, client request ID, normalized semantic body/header digest and optional original If-Match. Authentication tokens never enter core envelopes, trace exports or archived request bodies.

Freeze these behaviors now; implement them with the API/core tasks:

1. Admission returns 201 only after core application; cancel/pause/UDS in progress return 202 with a stable command identity. A client timeout/disconnect does not cancel a parent.
2. Deduplication key is `(run epoch, client, operation/resource, key)`. Matching committed requests return the original outcome **before** current ETag/risk checks; semantic mismatch returns 409. Client instruction IDs are also unique per client/run. A 100,000-entry active-run table cannot evict old keys; reserve 1,024 of those entries for safety controls and reject new ordinary mutations when ordinary capacity is exhausted. Same-key retries still work. Exhausting reserved keys triggers an explicit service fault/stop rather than executing an unrecorded mutation.
3. PATCH requires PAUSED, no unresolved child/hold, original current strong configuration ETag and idempotency key. Fills do not change configuration ETag. Mandate/direction/basis/instrument identity cannot be amended. New targets/limits cannot undercut confirmed progress/lifetime expenditure. Resume revalidates; pause does not stop schedule time/deadline.
4. Cancel is monotone, does not require latest ETag, fences unsent work and never frees unknown quantity. Late fills remain valid. No timeout fabricates terminal cancellation.
5. Snapshot is an immutable projection at a core cut with last public cursor at that cut. SSE resumes strictly after it; duplicates deduplicate by cursor. Cross-run/expired history requires 410 resnapshot. Subscriber overflow disconnects with gap indication where possible; no silent lifecycle-event skipping.
6. Default bounds remain 64 KiB body, 32 connections, 1,024 commands, 10,000 retained public events, 1 MiB pending bytes/subscriber. Syntax errors use 400; unsupported precision/instructions 422; ETag failure 412; conflict 409; rate limit 429; pre-admission overload 503; expired run/cursor 410. Problem bodies use `application/problem+json` fields specified in M§7.4. Admission/run responses expose all applicable configured envelope limits and limiting values; bounded-wave admission must reject an indivisible action exceeding that envelope, not silently split an illegal bundle. [M: M§2.2]

For this foundation, schema fixtures and an API-to-core projection probe demonstrate normalization/cursor cuts without an HTTP listener. The actual Python network client, bearer validation, SSE resume behavior and concurrent request tests belong to the API implementation task. Loopback plus authenticated tunnel is the default; private listeners require configured TLS/firewall policy. Do not log Authorization headers or weaken API TLS for capture. [M: M§7.1–7.7]

## 7. Versioned LAB wire contracts

### 7.1 General encoding and compatibility

The checked-in `protocol/lab-v1.json` registry is the normative machine-readable expansion of this section. Codecs and schema documentation use that registry; Python golden decoders are separately authored from the published tables. Registry changes require updated independent vectors. Every field has order, primitive type, unit/reference, bound, optionality and semantic validator; an unexplained opaque payload is not a frozen contract.

Encoding primitives: `u8/u16/u32/u64` and two's-complement `i64`, little-endian; `Id` is the 16 bytes defined in [Task 1A §5.1](01a-core-foundations.md#51-identity-and-epoch-domains); `Hash` is 32 SHA-256 bytes; `Rat` is signed `i64` numerator then positive `i64` denominator, required reduced. `Opt<T>` is `u8` 0/1 then T if present. `Vec<T,N>` is `u16` count followed by entries, checked against N and remaining bytes. `Text<N>` is `u16` byte length plus strict UTF-8, no NUL, bounded by N. `Blob<N>` is `u32` byte length and bytes. Use field-specific limits, not unbounded text. Fields consume all body bytes; trailing bytes are invalid in v1. There is no native alignment/padding or host-endian dependency. Native SBE retains its own audited encoding and never uses these LAB rules by implication.

Enums use `u8` unless a table gives another width. For domain enums listed in this document, 0 is invalid/reserved and names receive consecutive values starting at 1 in their listed order. Boolean fields alone use 0/1. Store an explicit registry for tags/policies/errors rather than relying on C++ enum ordering. New material enums, changed units, altered bodies or message meanings require a new wire version; unknown versions/types are rejected before body interpretation. Do not claim forward compatibility by skipping unknown financial fields. Descriptive metadata may evolve only in documented nonmaterial extension records.

Frame decoders return `NEED_MORE`, `FRAME_READY` or an explicit error. They check total length before allocation, handle split headers/bodies and multiple frames per read, and consume no bytes beyond a verified frame. Malformed framing closes the future session; material body rejection preserves no partial order. Schema/type/size failures must not be interpreted as ordinary `NO_LIQUIDITY`. Codecs never advance session state themselves.

### 7.2 Gateway frame header

The master fixes the following 44-byte header. [M: M§9.6]

| Byte offset | Type | Field |
|---|---|---|
| 0 | u32 | Total frame length, including header; 44–65,536 bytes |
| 4 | u16 | Version = 1 |
| 6 | u16 | Message type |
| 8 | Id | Run ID |
| 24 | u64 | Session epoch |
| 32 | u64 | Directional wire sequence |
| 40 | u32 | Segment/endpoint ID |

Each endpoint has its own client→gateway and gateway→client sequence domains. Broker uses endpoint domain 5 and the same framing; it is not a fifth interchangeable futures venue. One connection incarnation maps to one endpoint/session; wrong-segment orders are rejected. After handshake, all frames including heartbeats consume directional wire sequence numbers.

**[D] Handshake exception:** `Connect`, `SessionReady` and handshake failure use wire sequence zero, which never enters the application command/report sequence domain. Connect requests a stable session ID and resume epoch/cursors; requested epoch zero means a new session, and last-applied cursor zero means no reports applied. SessionReady confirms the authoritative nonzero epoch, next expected command sequence and latest report sequence (zero if none). A successful new session starts ordinary sequences at one; resume retains the original domains. This explicit sentinel exception is not permission to apply ordinary sequence zero. A new TCP incarnation is always separately indexed.

Exact bytes with a repeated ordinary sequence are duplicate delivery, not a new command. A different payload at the same sequence is an integrity fault. Stable child/execution IDs remain the application deduplication key across sessions/recovery; a new session cannot submit a conflicting child under an old ID.

### 7.3 Gateway payload inventory

The following notation defines body field order; referenced records are expanded immediately below. Text IDs in API requests are resolved before encoding. `RequestId` is the typed command ID. All quantities on wire are `u64` native quantity steps, range-limited to `INT64_MAX` and validated against the named instrument's domain. Prices are `i64` in its catalog quote scale. Unknown/null values use Opt rather than zero.

| Type | Name | Ordered body fields |
|---|---|---|
| 1 | Connect | session_id:Id, client_id:Id, requested_epoch:u64, last_report_applied:u64, config_hash:Hash, catalog_hash:Hash, credential:Blob<256> |
| 2 | SessionReady | session_id:Id, account_id:Id, next_command_seq:u64, latest_report_seq:u64, catalog_epoch:u64, capabilities_hash:Hash, limits:SessionLimits |
| 3 | NewOrder | request_id:Id, child_id:Id, instrument_id:Id, catalog_epoch:u64, definition_version:u64, side:u8, order_type:u8, tif:u8, quantity:u64, limit_price:i64 |
| 4 | CancelOrder | request_id:Id, child_id:Id |
| 5 | OrderStatus | request_id:Id, child_id:Opt<Id> |
| 6 | ReplayReports | request_id:Id, first_report_seq:u64, last_report_seq:u64, max_records:u16 |
| 7 | Heartbeat | heartbeat_id:u64, echo_id:Opt<u64> |
| 8 | Reject | request_id:Opt<Id>, child_id:Opt<Id>, original_command_seq:Opt<u64>, reason:u16, detail:Text<256> |
| 9 | OrderReport | report_id:Id, child_id:Id, originating_request:Opt<Id>, original_command_seq:Opt<u64>, state:OrderState, publication_fence:Opt<Fence> |
| 10 | ExecutionFragment | report_id:Id, child_id:Id, execution_id:Id, group_version:u32, fragment_index:u16, fragment_count:u16, group_hash:Hash, fragment:Blob<60000> |
| 11 | Correction | report_id:Id, child_id:Id, correction_id:Id, prior_execution_id:Id, prior_group_version:u32, replacement_execution:Opt<Id>, reason:u16 |
| 12 | ReplayBatch | request_id:Id, first_original_seq:u64, last_original_seq:u64, records:Vec<OriginalReport,1024>, complete:bool |
| 13 | RecoveryRequired | request_id:Id, reason:u16, snapshot_cut_id:Opt<Id> |
| 14 | PublicationFence | child_id:Id, terminal_report_seq:u64, fence:Fence |
| 15 | CreateUDS | request_id:Id, client_definition_id:Id, group_id:u32, shape:u16, legs:Vec<UDSLeg,26> |
| 16 | UDSAcknowledgement | request_id:Id, definition_id:Id, instrument_id:Id, authoritative_definition_pending:bool |
| 17 | RFQ | request_id:Id, instrument_id:Id |
| 18 | RFQAcknowledgement | request_id:Id, instrument_id:Id, activation_state:u8, wait_until:Opt<i64>, active_until:Opt<i64>, clock_domain:u8 |
| 19 | AccountSnapshotRequest | request_id:Id, after_report_seq:Opt<u64> |
| 20 | RecoverySnapshotChunk | request_id:Id, snapshot_id:Id, cut:RecoveryCut, chunk_index:u16, chunk_count:u16, total_hash:Hash, content:Blob<60000> |

`SessionLimits` is heartbeat interval ns:u64, missed intervals:u16, new rate:u32, new burst:u32, control rate:u32, control burst:u32, command capacity:u32, retained reports:u32, replay max records:u16 and max frame bytes:u32, in that order. Defaults are 1 second/3 misses, 1,000 new messages per second/200 burst, 100 control per second/20 burst, 4,096 queued commands, 65,536 retained reports and 1,024 records per recovery batch. A batch must additionally fit the frame bound; pagination may return fewer records. New-order credits cannot consume control credits. These defaults are LAB choices already specified in M§9.6.

`Side = BUY | SELL`; `OrderType = LIMIT`; `TIF = IOC | DAY`. Futures/options targets permit IOC only; fund permits DAY only; FX spot/link fixture permissions are explicit instrument capability data, never inferred from a futures TIF. `OrderState` fields are native original qty:u64, cumulative fill:u64, leaves:u64, gateway lifecycle:u8 (`ACCEPTED | WORKING | TERMINAL`), terminal_reason:Opt<u16>, cancel_state:u8 and cumulative_fee:MoneyRecord. Execution certainty is derived locally from transport/reconciliation evidence, not supplied as a gateway assertion. A reject for a cancel does not imply the original order is terminal. Reports may arrive before a delayed acceptance report; cumulative progress/state cannot regress merely because an older report is replayed. Conflicting histories require recovery.

`MoneyRecord` is currency_id:u32 then amount:i64 in 10^-8 units. `UDSLeg` is instrument_id:Id, side:u8 and positive ratio:u64. No client-specified recipe/origin is part of NewOrder. OriginalReport is original wire sequence:u64, original type:u16 and original body:Blob<60000>, restricted to report types; nested replay is forbidden. ReplayBatch itself takes a fresh server wire sequence, while its nested reports retain original identities/sequence. Track wire delivery continuity separately from applied original-report coverage, so replay wrappers do not create a second economic fill.

`Fence` is fence_id:Id then `Vec<ChannelCut,128>`. ChannelCut is channel_id:u32, channel_epoch:u64, packet_sequence:u64, message_ordinal:u32, event_ordinal:u64. Message ordinals are zero-based and must identify a recognized complete-event end (LAB EventEnd or audited native end flag); commit through a cut requires the whole event. `RecoveryCut` contains session_id:Id, session_epoch:u64, applied_command_seq:u64, included_report_seq:u64 and account_revision:u64. Account recovery content is canonical typed JSON conforming to `contracts/account-recovery-v1.schema.json`: format version, run/account/config identities, RecoveryCut, sorted child-state records (including accepted semantic hashes), execution/correction identities needed for deduplication, exact balances and positions, cumulative fees and terminal residuals. Missing required history is explicit, never an empty array pretending completeness. A hash-verified complete aggregate is installed atomically. If report retention is gone, `SNAPSHOT_REQUIRED` never authorizes blindly resending an order. Accepted-child and economic-identity retention capacities must be explicit run bounds; exhaustion refuses new activity rather than evicting identities that could execute/post twice. Recovery aggregation/retention is a future service; its schema/codec fixtures are Task 1 work.

Economic group content inside ExecutionFragment is encoded once in this order: execution/child IDs, group version:u32, instrument ID, target quantity:u64, target price:Rat, cumulative target quantity:u64, target leaves:u64, `Vec<PostingLeg,128>`, `Vec<Settlement,64>`, cumulative fees:Vec<MoneyRecord,8>, optional public Fence, and `Vec<AllocationView,128>`. Parent progress/factors are computed from positions by the client's frozen mandate mapping, not trusted as a gateway authorization. PostingLeg is instrument ID, signed position-step change:i64, allocated price:Rat and allocation-policy ID:u32. Settlement contains currency ID, exact amount:Rat in currency units, rounded MoneyRecord and signed residual:Rat, with `exact = rounded + residual`. AllocationView is group_ordinal:u16, instrument ID, signed quantity:i64, price:Rat, policy ID:u32 and view role:u8 (`SUMMARY | LEG | GROUP`); it is always nonposting. Up to 128 allocation/posting rows accommodate split-price fills without imposing a false 26-row limit on a 26-leg definition. These report-row bounds are separate from the 26-leg/64-source-resource envelope and validated at startup. Whole-group byte size and fragment count (default max 64) are bounded; fragmentation does not increase allowed definition legs or permit partial posting.

Correction carries the reversal association; an optional replacement arrives as a complete economic group. Do not recognize the replacement as additional fills before the correction association is validated. Credentials are consumed only by the future session handshake, excluded from normalized traces/logs and never used as external API bearer tokens. Exact private LAB byte archives are access-controlled under the run's retention policy.

### 7.4 Separate LAB market-data and recovery format

**[D] Datagram header:** magic bytes `ALMD` at offsets 0–3; total datagram length:u32 at 4; version:u16=1 at 8; flags:u16=0 at 10; RunId at 12; ChannelId:u32 at 28; ChannelEpoch:u64 at 32; PacketSeq:u64 at 40; message_count:u16 at 48. Header length is 50 bytes; no padding. Limit ordinary LAB UDP payloads to 1,200 bytes by default. A normalized complete event may span datagrams; a single encoded record must fit or use a bounded definition/snapshot chunk. The manifest validates larger local MTU choices explicitly. A/B send identical logical datagram bytes.

Each message is length:u32 including its 16-byte prefix, type:u16, flags:u16=0, event_ordinal:u64, followed by its body. Bodies are encoded in the following exact field order:

| Type | Name | Ordered fields |
|---|---|---|
| 1 | DefinitionChunk | definition_id:Id, index:u16, count:u16, whole_hash:Hash, JSON_bytes:Blob<1024> |
| 2 | BookDelta | instrument_id:Id, definition_version:u64, instrument_sequence:u64, domain:u8, side:u8, action:u8, rank:Opt<u16>, price:Opt<i64>, quantity:Opt<u64> |
| 3 | Trade | instrument_id:Id, definition_version:u64, instrument_sequence:u64, trade_id:Opt<Id>, price:i64, quantity:u64, quantity_domain:u8, event_time:Opt<SourceTime>, correction_ref:Opt<Id>, volume_role:u8 |
| 4 | SecurityStatus | instrument_id:Opt<Id>, product_group_id:Opt<u32>, raw_state:u16, normalized_state:u8, permission_bits:u16, activation_state:Opt<u8>, capability_version:u64 |
| 5 | EventEnd | preceding_record_count:u32, catalog_epoch:u64 |

`InstrumentCut` in normalized/snapshot records is instrument_id:Id then instrument_sequence:u64. LAB EventEnd checks the count of preceding LAB records with its event ordinal (including definition chunks, excluding EventEnd); instrument cuts are derived from their final instrument sequences. It does not serialize a potentially 128-instrument vector into one UDP record. This preserves the 1,200-byte datagram bound even when one event updates the full catalog across many packets. `SourceTime` is source clock ID:u32, clock epoch:u64, domain:u8 and value_ns:i64; its clock semantics are in the manifest. Book domain is `EXPLICIT | DISSEMINATED_IMPLIED`. Rank operations require rank; INSERT/CHANGE require price and quantity; DELETE_RANK/DELETE_FROM_RANK require neither; CLEAR_SIDE has none of the optional fields; UPSERT_PRICE requires price/quantity, DELETE_PRICE requires price, and price operations forbid rank. Unused optional fields must be absent. The applicable source layout decides whether a zero quantity is valid for insert/change/upsert. Permission bits 0/1/2 mean order admission/implication/proxy-reference validity; higher bits are reserved and must be zero in v1. At least one SecurityStatus scope is required; dual scopes must be consistent.

`VolumeRole = CANONICAL_NATIVE | LEG_REPRESENTATION | NON_BENCHMARK`; only canonical native trades contribute to their named benchmark. A basket conversion is an explicit benchmark profile, not automatic summation of leg prints. Corrections refer to and adjust the original canonical volume contribution. Missing trade IDs preserve correlation ambiguity; the adapter's canonical message/entry key still prevents A/B duplicate volume. Definition chunks are limited to 1,024 pieces and a 1 MiB aggregate, must fit the datagram, and are verified before typed validation/publication. Event ordinals repeat across fragments of one complete event and increase only at committed event boundaries.

Use actual optional encoding from [§7.1](#71-general-encoding-and-compatibility), not ad hoc missing fields. A LAB event ID is public sequencing, not a hidden-origin identifier; native messages receive no analogous undocumented field. Correlation-hiding profiles may omit public trade associations/times where permitted; channel sequencing remains valid. Partial definition or event groups are not actionable.

For LAB snapshot/recovery TCP, the 56-byte header is `ALRC` magic at 0, total length:u32 at 4, version:u16=1 at 8, type:u16 at 10, RunId at 12, ChannelId:u32 at 28, ChannelEpoch:u64 at 32 and request ID at 40. Maximum frame size is 65,536 bytes. Body types/ordered fields are: 1 SnapshotRequest `(scope:Vec<Id,128>, after_cut:Opt<ChannelCut>)`; 2 SnapshotChunk `(snapshot_id:Id, cut:ChannelCut, index:u16, count:u16, whole_hash:Hash, content:Blob<60000>)`; 3 SnapshotComplete `(snapshot_id:Id, cut:ChannelCut, whole_hash:Hash)`; 4 RecoveryReject `(reason:u16, detail:Text<256>)`. Empty scope requests the whole channel. Cut channel/epoch must equal the header. Snapshot content is canonical typed JSON containing snapshot/run/config/catalog identity, the complete cut, authoritative definitions and states, and separate direct/disseminated-implied depth with instrument cuts. The schema and registry fix these same normalized record types. SnapshotComplete never substitutes for missing chunks. Both market/account snapshots default to at most 1,024 chunks and 32 MiB aggregate; startup validates that the admitted state/recovery horizon fits. Pure codecs, chunk-reassembly validation fixtures and rejection cases are implemented now; runtime recovery buffering remains future work.

### 7.5 Compatibility and change rules

Contract package version, wire version, native layout version, run config version and catalog epoch are independent. A contract major change is required for a unit, identity, enum meaning, mandatory field, state or ordering change. Additive nonmaterial documentation may be a patch. Material wire additions require a wire version bump even if the C++ source API can accept them. Renumbering existing codes is prohibited. Handshake checks exact supported wire versions and config/catalog hashes; hash mismatch means not ready. No automatic downgrade or undocumented fallback.

Before merging a breaking contract change, its author updates this task specification or an approved successor, the registry, all affected schemas/fixtures, independent consumers and a migration note. All three workstreams review shared boundary changes. Compatibility CI must compare against a checked-in v1 baseline, so changing both encoder and decoder does not silently redefine v1.

## 8. Time, tracing, artifacts and health

### 8.1 Clock and measurement types

`ClockStamp = {host_id, boot_id, clock_id, clock_epoch, domain, value_ns, optional_mapping_id}`. `domain` distinguishes local monotonic, UTC/realtime, exchange-reported and virtual logical time. Socket deadlines/heartbeat ages use local monotonic time. UTC mapping records contain corresponding monotonic/realtime pairs, valid interval, timescale/leap-smear convention, offset/drift error bound and mapping version. A realtime clock step advances mapping/clock epoch; it does not rewrite monotonic order. Virtual time is never subtracted from wall time or included in observed latency distributions.

Every measurement separately records:

- `environment = SYNTHETIC_MARKET | HISTORICAL_OBSERVATION | REPLAY_DRIVEN_SIMULATION`;
- `measurement_kind = OBSERVED_LOCAL | OBSERVED_CROSS_CLOCK | EXCHANGE_REPORTED | INFERRED | VIRTUAL_SIMULATED`;
- `source = ENGINE | MARKETLAB | COLLECTOR | PROVIDER`, timestamp method, interval quality/reason and optional uncertainty.

Only compatible same-clock stamps yield exact local differences. Cross-clock intervals require a recorded defensible mapping/error bound; otherwise result is absent with reason. Null is not zero. Preserve negative apparent cross-clock differences and quality, never clamp. Send-call completion is not NIC egress; TCP ACK is not order acknowledgement; collector mirror arrival is not engine receipt. Optional kernel TX stamps may be unavailable while send-call stamps remain present. [M: M§11.2–11.3]

### 8.2 Stage and causal graph contract

`TraceNode` has run/host/boot/producer identity, owner sequence, trace ID, optional core sequence, stage code, ClockStamp, entity references, outcome/reason and optional value/cut metadata. `TraceEdge` has source/destination IDs, edge kind and quality. Use several edges for a decision depending on several market views/timers, and several edges from one source to N children. Unsent/rejected children retain nodes/reasons. A node may arrive in an artifact before its parent edge; the sealed DAG must be acyclic and all required references resolved or explicitly incomplete. Do not cap causal fan-in at one “last tick”; overflow fails evidence completeness rather than dropping edges.

Freeze these stage names in a stable numeric registry, grouped below but individually addressable:

| Group | Required stage boundaries |
|---|---|
| Input/market | first fragment, final required byte, decode, event assembly ready, complete-event commit, invalidation, direct publication, implied refresh start/end and coverage publication |
| Strategy/API | callback receive, strategy emit (direct/normalized branch), API receive/queue, core apply, parent create, response delivery |
| Planning/risk | timer fire, grant create/return, worker enqueue/start/end, result receive, revalidation, reservation accept/reject, journal enqueue |
| Transport/OMS | session enqueue, send-call begin/end and exact partial range, optional software TX, private final byte/decode, ack receipt, each fill/correction, cancellation, child terminal, public fence satisfied |
| Marketlab | `g0` framed request ready, `g1` validated queue publish, `o0` OME dequeue, `o1` match commit, `a0/a1` private enqueue/socket submit, `m0/m1` public enqueue/socket submit |
| Evidence/control | capture probe/heartbeat/fault, queue loss, stop request/fence ack/commit, seal/drain watermarks, clock mapping change |

Marketlab stages carry its own boot/clock IDs. Same-host `g1-g0 + o0-g1 = o0-g0` is an executable fixture identity. Rejected-before-OME requests have absent OME stages. Requested artificial hold, planned release, actual release and overshoot are separate fields; they do not become an actual CME latency column. All unavailable actual-CME MSGW-to-OME measurements remain absent with the master’s evidence explanation. [M: M§4, M§7.7, M§11.2–11.3]

### 8.3 Binary journal/trace record envelope

Implement an explicit codec with file magic `ATJR`, format version:u16, file kind:u16 (journal/trace), run ID, host ID, boot ID, producer ID:u32 and config hash in the file header, in that order. Records contain total length:u32, record version:u16, type:u16, owner sequence:u64, record ID:Id, payload length:u32 and payload bytes, followed by CRC32C:u32 over that record excluding the CRC. CRC32C uses reflected polynomial `0x82f63b78`, initial value `0xffffffff` and final XOR `0xffffffff`; freeze the standard `123456789 → 0xe3069283` test vector. Maximum record size is 64 KiB; large logical records use checked fragment/group IDs as with execution groups. CRC detects corruption; sealed SHA-256 hashes establish artifact content identity, not per-order durability.

Typed payloads cover the input/event/command/report/stage/edge/clock/health records above. Material unknown records make deterministic replay unsupported; descriptive unknown trace metadata may be retained as raw bytes with quality flags. A truncated/corrupt tail yields a last verified offset and an incomplete run, never silent successful replay. The hot producer only enqueues owned records; file I/O, flush and upload are future writer work. Log actual core dequeue order, timer firings, selected A/B copies, worker results/work counts and configuration identity, not seeds alone. Replay must disable sending and cannot recover lost inputs from guessed timestamps. [M: M§5.4, M§10.1]

### 8.4 Packet/message association and analytics schema

Schema files must define the master’s datasets `runs`, `packets`, `events`, `links`, `orders`, `health_clocks`, with explicit logical types, nullability, units and primary/join keys. Initial Task 1 exports are small JSONL fixtures; Parquet/DuckDB implementation is later. The same IDs and decimal/rational serialization rules apply in all exports. Financial raw values stay integers/decimal strings with scale metadata, not binary floating-point columns.

`PacketRef` includes capture ID/interface, packet ordinal, object/file ID, record/data offsets, captured/original lengths, outer/inner protocol/payload offsets, flow/direction, GENEVE endpoints/options and timestamp method. Retain original GENEVE bytes. `ConnectionKey` includes host/boot, protocol, endpoints and explicit connection incarnation; port tuple reuse is not identity. `StreamSpan` includes connection key, direction and half-open unwrapped stream byte range. I/O send attempts record cumulative stream offsets and actual successful write ranges; failed/no-byte sends have no successful byte range.

`ByteAssociation` is a many-to-many relation between a message byte range and one or more packet payload ranges, with provenance/quality and retransmission/overlap markers. Several messages can occupy one packet; a message can span packets and retransmissions. A send-call ordinal is never a packet index. Conflicting overlaps/capture gaps produce ambiguous/incomplete associations. For encrypted API/WS traffic, preserve ciphertext plus authorized endpoint span metadata; exact plaintext packet mapping is absent unless legitimately available, not fabricated.

Correlations carry `EXACT | AGGREGATED | INFERRED | AMBIGUOUS | UNMATCHED`, reason, observable matching fields and one-to-many/many-to-one group IDs. Simulator truth links are a separate restricted validation dataset and must not be in engine contracts, order messages or routable decision snapshots. A private option/rates leg without a public outright print is legitimate. A/B pairs require canonical content equivalence. REST records retain poll start/end and optional source-as-of; without source identity/time, report freshness/detection intervals. [M: M§10.1, M§11.4]

### 8.5 Readiness, qualification and lifecycle

`QualificationMode = CAPTURED_QUALIFICATION | CORRECTNESS_ONLY | OVERHEAD_CONTROL`; `Completeness = COMPLETE | INCOMPLETE | UNKNOWN` separately for packet and trace artifacts. Qualification mode does not change financial correctness requirements. A correctness-only probe never claims captured completeness.

`HealthRecord` contains producer/run/boot identity, monotone health sequence, local observation time, component/scope, state/reason, queue/pool high-water/loss counters, last sealed watermark, spool/upload state, capture lengths/drops/counter observability and clock quality. Readiness includes definitions, feed/simulator/session recovery and mode-required capture/trace state. Liveness is separate. Unsupported counters are absent with reason, not zero.

**[D] Local contract default:** collector heartbeat every second and stale after three local monotonic seconds, configurable in the manifest. Core uses its own receive time, not unsynchronized collector clock subtraction. Qualification requires a capture-ready probe/start barrier and both engine/market trace readiness. Capture death, spool exhaustion, trace loss or heartbeat timeout requests the stop fence, rejects new admission and fails the measured interval; cancel/status processing continues. An offline-discovered gap retrospectively degrades completeness. Correct application sequences alone cannot prove full TCP packet capture. [M: M§10.2]

**[F] Run lifecycle:** `CONFIGURED → SYNCHRONIZING → READY → RUNNING → STOPPING → DRAINING → SEALED`, with `FAILED` reachable from every active state. A failed run can drain/seal partial artifacts but cannot become a successful complete qualification. Startup does not automatically create/resume exchange risk. End sealing stops admissions and source generation, resolves or explicitly records outstanding children, drains all writers/network/report tails, verifies final cuts/counts, checksums immutable segments and publishes the result manifest last. Upload retry is idempotent and never overwrites unarchived spool files. Restart uses a new boot/run authorization domain, explicit old-ledger reconciliation/cancel/reset acknowledgement and new-run barrier; no partial journal automatically resubmits orders. [M: M§5.4, M§9.10, M§10.2]

## 9. Significant decisions and alternatives

| Decision | Alternatives considered | Rationale and limit |
|---|---|---|
| Small source-shared C++ contract libraries plus explicit binary schemas | Shared mutable service objects; independent ad hoc structs; a separate contract service | Keeps local builds simple and offline; protocol is independent of C++ object layout; no runtime contract service required |
| Checked scaled `i64`, rational `i64/i64`, widened intermediates | Doubles; one global quantity scale; arbitrary-precision hot-path arithmetic | Matches master exactness, handles fractional progress and inverse conversion, bounds costs; unsupported magnitudes fail explicitly |
| Per-instrument quote scale and exact allocated price | One tick number for every product; forcing private fills onto outright ticks | Preserves mixed-tick rates, average/grouped strips and negative prices without inventing legal order limits |
| Closed policy variants | Universal payoff dot product; generic expression language/plugin system | Exposure identity cannot determine quoted price or leg allocation; finite versioned policies are reviewable and avoid a new language |
| Native LAB target orders with client resource predictions | Client-managed leg execution; transmitting candidate origins as fill instructions | Maintains native atomicity and independent matcher; predicted execution cost remains a model, not a guarantee |
| Public watermark vector plus conservative conflict holds | Release on private fill; assume predicted origin; expose hidden matcher truth | Prevents stale public reuse without leaking sources; may reduce throughput until rebase |
| Small SPSC wrapper over existing Boost queue | New lock-free algorithm; MPMC everywhere; shared locks around mutable state | Matches explicit ownership and existing Boost dependency; topology validation is essential |
| Pure codecs/schema validators now; actual reducers later | Entire week-one vertical slice here; declarations only with no runnable fixtures | Makes parallel development testable while keeping this task foundational; full integrated release obligations remain |
| JSON-only config and OpenAPI 3.1.1 | YAML plus JSON; arbitrary uploaded risk expressions | Reduces parser surface and ambiguous values; validated profiles govern financial semantics |
| Handwritten bounded LAB codecs driven by a field registry | Packed structs; full protobuf/FlatBuffers migration; CME fields with appended LAB data | Master fixes a compact LAB frame; explicit codec avoids ABI/padding and unnecessary runtime dependencies; needs independent vectors |
| Native manifest schema now, byte-layout audit in market-data task | Invent current template offsets; block all foundation work on public acquisition | Separates verified support from declared capability; native publisher/decoder cannot integrate until its manifest is audited |
| Exact-byte configuration hashing | Canonicalizing arbitrary numeric JSON; mutable manifests | No cross-language number formatting ambiguity; formatting edits intentionally change identity; semantic command hashing is separate |
| Linux CI and optional macOS development | Making macOS the latency qualification platform; premature multi-architecture ABI promises | Master targets Linux/GCE; current empty repository offers no portability requirement beyond contract bytes |

The configured bounded integer allocator, one-variable proxy interval method and conditional-profile adaptive VWAP are master choices, not reopened in this foundation. Their result/input contracts must permit incomplete search, exact rational progress and cumulative tolerances. General MILP, Dijkstra, unrestricted hypergraph closure and price-only greedy routing are not foundation dependencies. [M: M§8.1, M§8.5–8.8]

## 10. Failure semantics and invariants

The following table specifies future runtime behavior where appropriate; Task 1 proves that the contracts encode it and that boundary validators reject malformed representations. It does not claim to test an unimplemented OMS or network service.

| Condition | Required scoped behavior | Capacity/account consequence |
|---|---|---|
| Invalid catalog, unsupported policy, impossible bounds, file/hash mismatch | Fail startup before READY, with field path/reason | No children authorized |
| Numeric overflow, unsupported precision or unit mismatch | Reject operation/admission; invariant-breaking runtime overflow requests a stop | No wrapped/saturated posting or optimistic reserve |
| One A/B copy absent | Keep both observations/quality; use valid equivalent copy | Complete canonical event can still commit |
| Same canonical key with conflicting bytes | Integrity failure and affected channel invalidation | Dependent candidates unavailable |
| Both-path gap, incomplete event or unknown material template | Fence affected component; recover consistent snapshot | No partial book publication; private reports continue |
| Derived work/candidate budget exhausted | PARTIAL/UNAVAILABLE coverage with reasons; continue direct/private handling | No stale candidate or false optimality |
| Simulator cannot examine its admitted native universe | Fail/pause with simulator-capacity fault | Never ordinary no-liquidity or client success evidence |
| Wrong segment, invalid quantum/TIF, unsupported definition | Explicit gateway rejection before matching | Client waits for definitive unsent/reject evidence before releasing appropriate reservation |
| Partial send, disconnect, missing/gapped private reports | UNKNOWN and status/replay/snapshot reconciliation | Maximum remaining fill stays reserved; DAY/accepted orders can survive disconnect |
| Terminal private fill precedes public update | PRIVATE_RESOLVED_PUBLIC_PENDING | Source/conflict holds persist until all public cuts cover the fence |
| Duplicate report/execution | Return/retain same identity; no second posting | No second progress or fee charge |
| Conflicting report, unknown correction or inconsistent snapshot | Freeze affected financial scope; reconcile authoritative ledger | Never clip negative balances/overfill or release uncertainty |
| Cancel versus fill; timeout while cancelling | Ordered core events; valid late fill; pending/unknown remains visible | Request/time passage frees no fillable quantity |
| Old job, stale catalog, superseded grant or expired authorization | Discard proposal with reason and atomic grant return/retry policy | Cannot create a child under changed mandate/fence |
| Stale holdings/scenarios or unsupported proxy basis | Pause new proxy use; keep existing broker commitments | No futures substitution by symbol/name or price ratio |
| One segment fails | Fence its dependent instruments/components; independent work can continue | Account-wide risk authority still counts unresolved exposure |
| API saturation/slow SSE | Reject before admission or disconnect subscriber with resnapshot requirement | Existing parent remains live; market handling continues |
| Capture/trace fault in qualification | Fail measurement/admission, perform dispatch stop | Continue control/reconciliation; preserve incomplete evidence |
| Process crash or old-boot authorization | Run incomplete; no automatic sending restart | Reconcile/cancel/reset old effects before a new-run barrier |

The following invariants must be expressible and checked in every later reducer test:

1. No event prefix, incomplete execution group, unaudited definition or stale-epoch proposal becomes actionable.
2. Every native quantity is a legal integral action bundle; independent children are independently fillable and never assumed atomic together.
3. Price rounding, currency posting and report-quantity rounding are separate named operations. Money/position/progress conservation is exact subject only to explicitly posted rounding residuals.
4. Every economic execution posts once; summaries/nonposting allocation views never duplicate legs, cash or fees. Corrections identify what they reverse.
5. Parent conservation counts confirmed, maximum unresolved and unspent grant progress. Cumulative lifetime fee/risk/participation limits span waves; a cancel or requested stop does not erase commitments.
6. Primitive source multiplicities and opaque conflict modes prevent double consumption. New view versions alone cannot replenish held liquidity.
7. There is one total core application order and one account reservation authority; sockets, API and worker never mutate core state directly.
8. A run/session/channel/clock reset is explicit. Numeric equality across epochs is not identity or causal ordering.
9. No qualification or latency claim is stronger than its timestamp domain, paired population and packet/trace completeness support.
10. Every rejected, unsent or possibly sent child is traceable; hidden truth cannot enter any trading input.

## 11. Focused verification and subtask acceptance

Each rolling release must pass its relevant 1B.1–1B.6 checks: header isolation, complete imports, reviewed independent bytes for implemented codecs, representative framing/chunk/bound errors, typed consumer output and applicable lifecycle/clock/quality examples. The queue wrapper needs FIFO/full/wrap and stale-handle checks before release. Positive/negative schema examples and probes execute; a declaration does not satisfy a codec deliverable.

G1B requires all owned deliverables and bindings into valid 1A configuration fixtures. A02/A05–A10/A12/A14 receive initial evidence here. [Task 1C, section 4](01c-validation-handoff.md#4-test-and-fixture-strategy) retains every required oracle, arbitrary-fragmentation case, sanitizer/fuzz threshold, 1M transfer and final A01–A14 condition. Focused checks do not claim an unimplemented runtime capability.

## 12. Rolling handoff, assumptions and risks

Release the market-data/recovery, execution/session, API and observability subsets as described in section 3, with their imported definitions, exact hashes, implemented versus schema-only capabilities, independent vectors/probes, consumer acknowledgement and pending 1C evidence. Consumers pin a stable subset without waiting for unrelated 1B work. Material changes follow section 7.5 and [Task 1C, section 6](01c-validation-handoff.md#6-incremental-freeze-and-compatibility-discipline).

Full responsibilities are in [Task 1C, section 7](01c-validation-handoff.md#7-cross-team-integration-and-handoff); shared assumptions/open items remain in the [overview](01-foundations.md#4-assumptions-unresolved-decisions-and-technical-risks). Principal risks are common encoder/decoder bugs, private/public races, stale epochs, delivery/economic identity confusion, bounded queue/pool exhaustion and overstated evidence. Independent bytes, orthogonal states, bounded ownership and honest null/coverage classifications remain mandatory. No application implementation has begun.
