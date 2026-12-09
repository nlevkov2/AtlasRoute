# AtlasRoute core runtime and order management specification

**Status:** Implementation proposal; no code, contract approval, trading qualification or capability promotion is conveyed by this document.  
**Prepared:** 8 December 2026, America/Chicago.  
**Owner:** Engine/core/OMS workstream (Engineer B); financial authority and allocation/risk policies remain the financial workstream (Engineer C); transport remains the gateway workstream; API and artifact integration remain Engineer D.  
**Destination:** /Users/natelevkov/AtlasRoute/AtlasRoute/docs/specs/core-oms.md.

## 1. Authority, inspected baseline and scope

This specification implements the runtime and OMS responsibilities in the [master engineering specification](../AtlasRoute_Engineering_Specification.md), especially §§4, 5.3–5.4, 7.3–7.7, 8.8–8.9, 11.1 and 13. The master controls product requirements; the concrete policies below fill implementation gaps. Proposed cross-workstream APIs are normative implementation targets here, not claims of an approved shared release.

The actual source inspected was **/Users/natelevkov/AtlasRoute/AtlasRoute**, HEAD **28851d76a8f7f675be217d8d5a0a397785c086b6**, branch **market-data-receiver**, also labelled origin/market-data-receiver at inspection. Commit subject: “Implement market-data receiver with recovery, journaling, replay, and regression coverage”; commit timestamp 2026-12-08T04:30:25-06:00. Git status was clean before authoring. The master file SHA-256 was **fcdbfe8b9b87aebc34851f90360bf1e6da6243cc2e881cb6d182679639db9ddd**. This records the observed revision; it does not instruct a checkout. The separate Documents/ChatGPT/AtlasRoute draft workspace was not used as implementation evidence. No worktree assignment or engine-integration-contracts.md is required.

Scope covers one execution cell, one account with separately protected futures/broker wallets, four independently sequenced segments, and one authoritative core application order. All execution is LAB simulation. This document defines order intent, authorization, progress, control, reconciliation and replay. It does not implement gateway TCP/session transport, a second ledger, implied recipe search, detailed route optimization, adaptive forecast estimation or VWAP calibration. Those modules must satisfy the concrete ports specified here.

### 1.1 Verified source versus new work

“Existing” below means verified by source inspection. Test results are separately attributed to retained evidence; no build or qualification was performed for this specification.

| Area | Existing implementation and inspected paths | Work required |
|---|---|---|
| Types/configuration | core/include/atlas/core/{identity,numeric,quantity,catalog,config}.hpp; exact typed units, immutable catalog, checked rational arithmetic, bounded run metadata | Reuse; add runtime policy binding without changing released meanings |
| Execution contracts | core/include/atlas/contracts/{execution,execution_v2,dispatch,candidate,api,observability}.hpp; shared enums, proposals, projections, dispatch helper, validators and normalization | Implement state ownership, scheduling, idempotency store, report ordering and OMS; declarations alone supply none of these services |
| Queues/pools | core/include/atlas/queues/{spsc,pool}.hpp; trivial descriptors, debug SPSC owner checks, StopLatch, generation/owner checked OwnedPool | Compose lanes, return ownership safely, account bytes and credit admission; pool try_lock failure is backpressure, not proof of full capacity |
| Receiver | market_data/include/atlas/market_data/{owner_runtime,receiver,book_store,io}.hpp and matching source; core-side reducers, complete events, immutable generations, availability fencing, asynchronous reactor transport | Embed core-side components on the engine core thread; unify global sequence allocation; integrate invalidation, canonical volume, recovery and source holds |
| Accounting | core/include/atlas/execution/correction_accounting.hpp, core/src/execution/{correction_accounting,gateway_recovery}.cpp | Reuse lineage, frozen mappings, actual settlement cash, retained-fee and pause semantics through the single financial authority; add transactional integration and remove duplicate parent/grant ownership in the live composition |
| Wire/journal | core/include/atlas/wire/{records,codec,receiver_journal}.hpp; LAB carriers, original report replay, bounded group assembly; ATJR v1 and receiver ATJR v2 | Add explicitly versioned core runtime journal payloads and reader; preserve existing bytes/readers |
| Probes/tests | tests/contracts/correction_accounting.cpp, tests/shared/contracts.cpp, tests/market_data/* and independent Python fixtures | Add complete runtime transition oracle and live engine/API integration; consumer probes are not an engine service |
| Service/build | root CMakeLists.txt builds atlas::{types,contracts,config,operational,wire,queues,trace,execution}, marketlab and market_data; atlas-md-receiver is a component runner | New atlas-engine composition, core runtime, OMS and replay targets. No full trading engine, HTTP mutation service or reservation authority is established by the inspected baseline |

### 1.2 Receiver limitations and external gates

The [receiver evidence index](../../evidence/market-data-receiver/README.md) reports revision 3 debug and release suites at 43/43 first-pass tests. ASan/UBSan verification stopped at 41/43; md-native-live and md-native-reference did not run in that sanitizer pass. Revision 3 contract checks, fuzz smoke, native Linux TSan and live repeats were not run. The revision 2 emulator exit hang remains open; absence in revision 3 does not establish resolution. These are retained reports, not newly reproduced results.

The source includes fixes/tests for asynchronous recovery deadlines, shutdown acknowledgement, successor bounds, freshness gating, definition quarantine, availability withdrawal under retention exhaustion, stream loss scoping, snapshot coverage, journal finalization failures and measured binary identities. They still require the outstanding concurrency/acceptance verification. Do not describe fixed-by-source findings as either untouched bugs or fully qualified behavior.

[Ownership gates](../contracts/ownership.md) remain unapproved:

- Shared-contract owner: proposed atlas-contracts/3.0.0, native snapshot aggregate v2, NATIVE_RECOVERY_SCHEMA and v3 schemas.
- Simulator owner: V2 native recovery mode and recovery binding fields.
- API/data owners: receiver ATJR v2 file kind 3, tags 11–13, payload identities 7–9 and receiver_events sidecar.
- Acceptance owner: recorded acceptance run before capability evidence leaves IMPLEMENTED.

Committed recovery binding remains V1 and reports RECOVERY_LEGACY_MODE_V1; full-channel live ALRC installation is blocked under that binding. The receiver runner always reports engine_trading_ready=false. The committed receiver binding contains fixture binary/build identities; the real runner refuses it unless a private deployment binding names its measured binary. A clean component run is not trading readiness.

These facts do not block specification authoring or pure/virtual OMS work. The first execution fixture may use an explicitly admitted complete LAB event source. That is a separate documented adapter/profile, never a claim that blocked native recovery became ready. Native live trading acceptance waits for its actual gates.

## 2. One owner, ports and file ownership

### 2.1 Mutation authority

Exactly one CoreRuntime thread owns all mutable engine trading state: receiver reducers/book stores, derived validity, parents, children, waves, grants, planning metadata, source holds and the financial authority's state handle. Financial algorithms own financial meaning and storage through that handle; they run synchronously only when called by the core. No API, reactor, worker, writer or independent correction thread mutates it.

CoreState is an implementation-private committed root. It contains OMS/scheduler tables and an opaque immutable FinanceStateHandle supplied by the financial module. Each transition prepares replacement touched rows and a prepared financial handle, then installs one root. Readers receive immutable projections only. A financial reservation is never duplicated in an OMS cash counter; source-capacity holds and scheduling grants have different units and purposes.

The reactor owns transport facts: connections, directional wire sequence allocation as specified by its session module, stream cursors, frame buffers, dispatch authorization mirrors and connection incarnations. Those are transport state, not account/trading authority. A reactor observation becomes an OMS fact only when the core applies it.

| Role | Responsibilities | Prohibited authority |
|---|---|---|
| Market/order I/O reactor | One Asio execution thread for market/order sockets; bounded framing, receive evidence, asynchronous sends, dispatch check immediately before first frame byte, transport outcomes, exact fence acknowledgements; service all independent connections fairly | Book arbitration, financial posting, parent progress, inferred cancellation or fill outcomes |
| Core owner | Journaled application order; receiver/OMS reducers; grant releases; proposal revalidation; atomic financial coordination; timers; controls; immutable projections and effects | Synchronous socket calls, file flush/upload, waiting for a worker, unbounded refresh/search |
| Planning worker | One worker; copied immutable PlanningJob; deterministic bounded search; Started/Result/Released notices; no ambient clock/randomness | Reservations, child authorization, mutable book pointers, accepting its own proposal |
| API/control reactor | Authentication/syntax, typed normalization, request admission credits, CoreCommand queues, immutable response/SSE delivery | Direct child submission, mutable state reads, ledger operations, “accepted” response before core decision |
| Artifact writer | Drain ordered producer records, bounded spool, checksums/seals, failure/health notices | Reordering core applications, rewriting financial outcomes, presenting enqueue as durable persistence |

In-process strategies submit the same command/intention path. A bounded core callback may request a parent; it cannot recursively execute CoreRuntime.apply or call gateway submit.

### 2.2 Proposed module/file map

All paths are relative to the inspected repository. The table specifies future files; authoring this document creates none of them.

| File or group | Purpose and owner |
|---|---|
| execution/include/atlas/execution/core_runtime.hpp; execution/src/core_runtime.cpp | Core loop, admission arbitration and effect orchestration; core owner |
| execution/include/atlas/execution/core_state.hpp; execution/src/core_state.cpp | Bounded private state root, generations, ID allocation, invariant validation; core owner |
| execution/include/atlas/execution/oms.hpp; execution/src/oms.cpp | Parent/child/wave transitions and native terminal completeness; OMS owner |
| execution/include/atlas/execution/grants.hpp; execution/src/grants.cpp | Exact grant conservation and transfer; core/scheduler owner |
| execution/include/atlas/execution/planning_coordinator.hpp; execution/src/planning_coordinator.cpp | Fair job dispatch, leases, supersession and result validation; core owner |
| execution/include/atlas/execution/timers.hpp; execution/src/timers.cpp | One bounded timer registry, generations and recorded firings; core owner |
| execution/include/atlas/execution/transaction.hpp; execution/src/transaction.cpp | Stage/commit OMS and prepared finance atomically; core owner, finance reviews interface |
| execution/include/atlas/execution/financial_port.hpp | Finance-owned opaque state/prepare contract consumed by core; financial workstream owns implementation |
| execution/include/atlas/execution/gateway_port.hpp | Owned AuthorizedChild/control effects and ordered gateway input contract; shared boundary, gateway implements |
| execution/include/atlas/execution/receiver_port.hpp; execution/src/receiver_port.cpp | Embed OwnerRuntime, sequence allocator, validity/volume/fence handoff; core with receiver owner |
| execution/include/atlas/execution/projection.hpp; execution/src/projection.cpp | Coherent v2 projections, cut/cursor and bounded publication; core with API owner |
| execution/include/atlas/execution/replay.hpp; execution/src/replay.cpp | Journal driver using identical reducers with sending disabled; core owner |
| execution/src/main.cpp; execution/CMakeLists.txt | atlas-engine composition, lifecycle, role startup/join; engine owner |
| execution/include/atlas/execution/planner_port.hpp; scheduler_port.hpp | Pure owned input/output seams; planner and scheduling workstreams implement their algorithms |
| core/include/atlas/contracts/runtime.hpp; core/src/contracts/runtime.cpp | Proposed cross-owner envelopes/tokens/validators with no runtime dependency; shared owner |
| core/include/atlas/wire/core_journal.hpp; core/src/contracts/core_journal.cpp | New core journal schema/codec registrations; shared/API-data owners |
| market_data/* | Existing receiver remains its owner’s module; only reviewed sequence/publication interface changes here |
| core/src/execution/correction_accounting.cpp and gateway_recovery.cpp | Existing accounting behavior stays finance-owned; transaction extraction/adaptation happens here or in the finance module, not a copied OMS ledger |
| tests/execution/*; tests/reference/test_core_oms.py; scenarios/core-oms/* | Independent fixtures, reducer/port tests and golden decisions; runtime owner and independent validation |
| api/*, gateway/*, implied/*, financial allocation/risk module | Other workstreams; depend on shared types/ports, never on CoreState internals |

Build with existing C++20/pinned Linux toolchain and atlas_target options. Add execution/ after shared libraries and market_data/. Proposed targets: atlas_core_runtime (alias atlas::core_runtime), atlas_oms (atlas::oms), atlas_core_replay (atlas::core_replay), atlas-engine and atlas-core-replay. Pure reducers link shared contracts and the financial port; runtime composition links atlas::market_data and atlas::queues. Socket implementations link only at atlas-engine composition, not into OMS/replay libraries. Existing atlas::execution can remain the accounting library; do not reuse its target name for the new directory.

Dependencies point from composition to runtime/reducers to shared contracts/types. Finance consumes shared execution facts and frozen mandate mappings, not oms.hpp. Gateway consumes shared effects, not CoreRuntime. No client engine target includes or links marketlab internals; real-socket tests launch it as an independent process. Add standalone public-header compilation, CTest entries, existing sanitizer presets and explicit new schema fixtures; never regenerate old golden expectations during configure/test.

Every authored/modified file must start with a detailed header covering purpose, workstream ownership, thread/role, dependencies, state/effects, units/identity domains, bounds and failure/replay behavior. Every function, including private helpers and tests, requires a purpose comment above its definition/declaration describing material preconditions and effects. Inline comments must explain non-obvious reasoning: conservative UNKNOWN holds, send-fence linearization, correction lineage, cumulative fees, exact rounding and non-eviction. Comments cannot substitute for transition tests.

## 3. Application order, clocks and bounded scheduling

### 3.1 Authoritative sequence

CoreSeq is allocated by one engine CoreSequencer and never inferred from arrival timestamps, gateway report numbers, market event ordinals or receiver-local generations. It is nonzero, checked for overflow and unique within run/boot. A run-bound manifest fixes producer prefixes. Child, grant, wave, job, request, attempt and trace IDs are never reused, including after terminal completion.

A selected input gets an Admission step with CoreSeq and the producer's OwnerSeq. Reducer commits/effects within that input get successive CoreSeq values and a zero-based local effect ordinal; all steps of that input are contiguous with no other external input interleaving. A no-op/duplicate still records its admission/outcome. A parent/finance transaction is one atomic Commit step. Market events remain separate atomic commits even when two events arrive in one datagram. The final cut after an input is its last step; projections publish only completed cuts. Trace stages may use the associated step plus stage ordinal without allocating another trading transition.

Input records retain observed first/final byte times and core applied_at separately. Effective logical time is max(previous effective time, admitted local/virtual time); late inputs never retroactively insert before committed state. Wall-clock mappings are frozen from UTC schedule input to the run clock at admission. All comparisons use compatible host/boot/clock/epoch/domain; UTC clock steps do not move already mapped deadlines.

Live scheduling chooses an admissible input, assigns order, records it, then calls the same reducers as replay. Replay follows recorded admissions/commit ordinals, not a fresh arbitration of available inputs.

### 3.2 Receiver handoff and required integration change

Embed each market_data::OwnerRuntime on the core thread. The I/O reactor submits owned DatagramInput, recovery frames, transport outcomes and ingress-loss publications. Reuse complete event assembly, byte identity/arbitration, BookStore fencing and recovery reducers. Never run an independent receiver core thread that owns engine books.

The current ReceiverReducer derives some CoreSeq values from next_event_ordinal or committed_cut.event_ordinal and others from availability_generation. Those are receiver-local domains and can collide across owners and with API/fill transitions. This is verified source behavior, not a claim that the existing component already has global engine order.

Proposed receiver API extension: create(..., PublicationSequencer&), where PublicationSequencer.next(input_id, effect_ordinal) returns Result<CoreSeq> from the core's active application context. Every normal commit, invalidation, availability restoration and recovery installation must use it. OwnerRuntime forwards that context for apply/install paths. Standalone receiver composition supplies its own single sequencer; the integrated engine supplies the engine sequencer. No callback reads a clock or opens a socket.

Because ReducerOutput has separate vectors, add an ordered publication list of references to commit/availability/invalidation/trade effects, each with effect ordinal and CoreSeq. The engine must consume actual reducer order rather than concatenating vectors arbitrarily. An invalidation/fence takes effect before any dependent strategy or plan can run; publication refusal still withdraws availability in place. A generation's stored cut remains a channel event cut, independent of global CoreSeq.

At a complete commit the port supplies: immutable generation/view references, changed instruments, catalog/lineage/version, canonical trades, availability changes, input causes and publication cuts. Derived state is dirtied immediately. Copy bounded planning inputs before releasing receiver leases; workers never retain mutable storage or keep receiver generations alive indefinitely. Source holds survive ordinary book version changes.

### 3.3 Queues, ownership and backpressure

Reuse LaneDescriptor and OwnedEnvelope; SpscQueue payloads remain trivial and at most 256 bytes. Each queue has exactly one producer and one consumer. Separate queues are required even when two producers share a priority class. The selected arrangement is one I/O reactor, one API reactor, one worker and one writer; additional future reactors require additional SPSC pairs.

| Lane, producer → consumer | Default descriptor capacity | Full-lane behavior |
|---|---:|---|
| Market datagrams, I/O → core | 4,096 total, per-stream admission quotas | Count scoped loss, latch ingress generation, retain readable sequence bounds; invalidate affected owner; UDP cannot be backpressured reliably |
| Private reports/transport, I/O → core | 4,096; per-session bounded staging | Stop new children on that session, pause TCP reads with reserved control/fault publication; timeout closes/reconciles; never silently discard an economic report |
| I/O safety notices/fence ACK, I/O → core | 256 reserved | Monotone fault/stop latch and fixed pending ACK storage; fail closed if exhausted |
| API ordinary commands, API → core | 1,024 | Reject before admission with 503; do not create an idempotency entry |
| API stop/pause/cancel/status controls, API → core | 256 reserved | Rate-limit/coalesce admitted identical resource intent; independent stop latch still works; return 503 for unadmitted requests |
| Planning jobs, core → worker | 64 | Keep grants AVAILABLE; no job state advances until ownership transfer succeeds |
| Worker notices/results, worker → core | 64 results plus 256 reserved lease/control notices | Worker retains result and stops accepting another job; never drops result or releases its buffer early |
| New children, core → I/O | 256 | Keep committed outbox intents core-owned; no byte may start without a delivered activation permit |
| Fence/cancel/status/recovery controls, core → I/O | 256 per dedicated safety lane | Fixed retained control-intent table and retries; latch stop; no new sends while safety backlog is unsafe |
| API outcomes/projections, core → API | 1,024 replies, 64 projection descriptors | Reserve reply credit before admitting command; replace only unpublished status snapshots, never mutation results or lifecycle events |
| Journal/trace, each producer → writer | 16,384 descriptors per producer with separate emergency reserve | Stop new admission/dispatch on material journal loss; continue bounded safety management and label incomplete artifacts |
| Writer health/seal, writer → core | 256 | Latch failure outside queue; missing seal ACK never means sealed |

Queue capacity is not a substitute for byte capacity. Lane/pool IDs and role owners are manifest-bound. Acquire → copy → transfer ownership to receiver → publish descriptor; reserve a descriptor credit before transfer so a failed push cannot orphan a transferred buffer. On receive, read/copy, explicitly release, then return credit. If a pool transfer/read/release returns false on try_lock contention, retain the descriptor/handle in a bounded retry slot and retry at the next service visit; do not treat it as bad data or leak the slot. Handle generation/owner mismatch is an integrity fault. No shared span escapes a lock or receive buffer lifetime.

Use a startup-admitted aggregate **128 MiB transport/job/result ownership budget**, matching existing default pool_bytes; larger configurations need a new validated bound. Partition by bytes with no safety borrowing: 16 MiB market, 16 MiB private, 32 MiB planning snapshots, 16 MiB results, 8 MiB transmit, 8 MiB API, 16 MiB recovery and 16 MiB controls/emergency. Descriptor maxima may exceed simultaneously available payload bytes; admission uses both credits. Small/large fixed-size pool classes avoid allocating maximum-size memory for every descriptor. Existing OwnedPool instances may implement these classes; they are not claimed lock-free.

Planning job/result logical size is at most 512 KiB/256 KiB; reject oversized construction rather than truncate risk/provenance. Snapshot assembly up to 32 MiB is a separately budgeted cold slab, one at a time; admitted recovery/group bounds still apply. Journal has its own 64 MiB producer staging budget and a 4 MiB emergency reserve, with maximum 4 MiB output admitted per ordinary transition. These and all retained tables count toward a startup memory ledger capped initially at 512 MiB excluding code, pinned libraries and OS socket buffers. Fail startup when measured/precomputed table/slab sizes exceed the admitted ledger; capacities are not promises of simultaneous arbitrary maximum bodies.

### 3.4 Deterministic fairness and overload policy

One service round snapshots ready lane heads and their admitted counts; arrivals after that snapshot wait for the next round, except monotone safety latches, which are rechecked before dispatch. First observe monotone stop, writer-failure and ingress-loss latches and record changed generations. Then apply this bounded cycle, skipping empty classes:

1. Up to 8 safety inputs, rotating I/O safety then API safety and preserving FIFO within each lane.
2. Up to 32 private/transport inputs, round-robin across energy, equity, rates, FX, broker and market-recovery subqueues; at most 4 consecutive from a session.
3. Up to 8 due timer firings.
4. Up to 32 market datagrams, rotating registered streams, at most 4 per stream.
5. Up to 8 ordinary API commands.
6. Up to 4 worker notices/results.
7. Up to 8 core continuation tasks and one bounded derived-refresh slice.

Persist all class/stream rotation cursors. Never reset a cursor to the lowest ID on each round. A continuously ready ordinary class gets a visit every round despite control traffic. On each potential child activation/start, stop/fence state is checked again, so the safety batch limit never allows unsafe new sends. Status queries are bounded and cannot consume all cancel capacity. Coalesce internal duplicate status/cancel requests per child; API idempotency outcomes remain individually accounted.

Each reducer/continuation has deterministic work limits. Copy/validate a large economic group under its admitted 1 MiB limit, then perform its one atomic commit; do not publish partial financial work. Derived refresh initially gets at most 256 tuple pops per round within the master’s 4,096 per dirty batch and 65,536 frontier entries. It may publish PARTIAL/UNAVAILABLE coverage. It cannot block private reports until all recipes finish. Strategy callbacks are bounded to 128 intents per round and consume ordinary command credits.

Fairness is a bounded-work guarantee for ready classes, not a wall-clock latency guarantee on a VM. Age metrics and queue high-water marks are recorded. At 75% ordinary byte/descriptor occupancy stop optional replans and reduce derived work; at 90% refuse new parent admission and new wave authorization until below 50%. Threshold transitions are recorded core inputs. Critical private backlog, journal failure or lost safety capacity fences affected dispatch immediately. No threshold releases reservations or deletes old reports. Independent segments may continue after a scoped market/session fault if account-wide risk and evidence mode permit it. Account integrity and captured-qualification journal/capture faults stop new account-wide dispatch.

### 3.5 Timers

TimerRegistry.arm(key, generation, deadline, cause) returns a stable timer ID; cancel(key, generation) invalidates that generation. pop_due(now, limit) yields owned TimerFired inputs in (deadline, arm ordinal, timer ID) order. Only applying a recorded firing mutates state. A cancelled/old generation firing is a recorded no-op. Early firing is rejected. Deadline equality forbids new authorization.

The registry includes receiver repair/recovery timers via the receiver port, parent schedule/deadline, grant retry/expiry, worker deadline, report/status escalation, proxy freshness, capture heartbeat and shutdown drain. Keep at most 4,096 active timers and 8,192 heap entries; compact tombstones at recorded service-round barriers when twice the live count or the cap would be exceeded. Timer arm overflow stops new work; it never drops a safety deadline. Catch-up coalesces missed schedule boundaries into the latest cumulative target, at most 4 releases/service round and 8 due timer applications; it never replays each missed historical grant.

## 4. Parent mandates, progress and lifecycle

### 4.1 Admission and frozen semantics

Reuse ParentSpec, ParentAmendment, ScheduleSpec, ParentLimits, Mandate and v2 projections. A parent is created only by a committed core command after validating run/client authority, catalog/economics hashes, supported units, allowed set, schedule/calendar/deadline, residual tolerance, lifetime limits, representational bounds and account capability. A client-provided progress coefficient or implied source ID never overrides the catalog.

| Mandate | Progress and admission rule | Immutable identity |
|---|---|---|
| CLOSE_INSTRUMENT | Exact reduction of the named held native instrument, in its declared quantity basis; side must reduce admitted holdings; reserve closable inventory against all concurrent close/sell claims | Instrument, direction, mandate and exposure basis |
| TARGET_EXPOSURE | Approved frozen mapping g with g(d)=1; native actions contribute nonnegative rational progress; approved fund uses its frozen nominal coefficient plus scenario/transient checks | Direction vector, basis and substitution-profile identity |
| EXECUTE_LISTED_STRATEGY | Lots of the named listed strategy; full signed posting vector remains intact even with zero net outright delta | Listed target, direction, signed definition and allocation policy |

A closed instrument cannot be “closed” by purchasing an economically similar substitute. Separate children are independent partial-fill risks; a native listed strategy may use its catalog-declared correlated vector. Never submit separate legs and call them an atomic listed order.

Create a FrozenChildMapping at authorization containing parent ID/version, mandate basis and exact progress-per-native-step, side, instrument/definition/catalog identity, wallet, accepted command semantic hash and mapping version. Parent mappings are engine-owned; gateway reports cannot invent ParentId or progress. Keep mapping history through corrections and recovery.

ParentProjection.version is a decision revision: increment on changes to mandate configuration, confirmed/unresolved progress, grant ownership, control or eligibility that invalidate an active plan. Job Started notices and monitoring reads do not change it. configuration_version changes only on accepted configuration amendments. accounting_revision comes from the financial authority. Public event sequence changes for any published event. These are distinct domains.

### 4.2 Parent transitions

Persist ParentLifecycle independently from OperationalCondition and TerminalOutcome. An ACTIVE parent may be waiting, risk-blocked or blocked by UNKNOWN children without becoming terminal.

| From | Input and guard | Atomic result and effects |
|---|---|---|
| Absent | Valid submit command with unused instruction identity | Create ACTIVE, admitted target, frozen configuration/version and zero progress; outcome absent; schedule immediate/due work |
| ACTIVE | Pause | PAUSE_REQUESTED; revoke unspent grants/jobs, advance parent fence, request cancels/status for commitments; retain all fillable/source holds |
| ACTIVE or PAUSE_REQUESTED or PAUSED | Cancel | CANCEL_REQUESTED monotonically; same work revocation/fence; return 202 command outcome; no future grants/resume |
| ACTIVE | Completion target/tolerance reached | Stop releases; cancel any remainder; terminal only after terminal guards below |
| ACTIVE | End/deadline or explicit unrecoverable parent failure | Stop releases; chosen completion policy requests cancel; final outcome determined after reconciliation |
| PAUSE_REQUESTED | Fence acknowledged, all native children and economic groups resolved, public holds reconciled, no pending correction | PAUSED; reason and since stamped; schedule clock/deadline continue |
| PAUSED | Valid PATCH with exact configuration ETag | Install validated configuration, increment config/decision revision, return old unspent authority, invalidate jobs; remain PAUSED |
| PAUSED | Resume before deadline, correction reconciliation complete, no live/UNKNOWN child or public hold; limits/capabilities/window valid | ACTIVE; explicit correction-resume flag cleared through finance; schedule bounded cumulative catch-up |
| CANCEL_REQUESTED | All terminal guards pass | TERMINAL; FILLED only for zero residual with valid final vector, otherwise CANCELLED_WITH_RESIDUAL for explicit cancel/end-cancel policy, FAILED_WITH_RESIDUAL for failure policy |
| ACTIVE | Fully resolved, zero residual and valid final vector | TERMINAL/FILLED |
| ACTIVE | Fully resolved after stopping at an admitted positive residual tolerance | TERMINAL/CANCELLED_WITH_RESIDUAL with TARGET_WITHIN_TOLERANCE reason; no more demand |
| Any nonterminal | Valid fill, cancel report, rejection, transport fact or correction | Apply the corresponding child/finance transition; recompute operational condition and completion, never discard because of control state |
| TERMINAL | Duplicate/report/correction/reconciliation | Remain TERMINAL; update corrected economics and outcome when necessary; never reopen demand automatically |
| CANCEL_REQUESTED or TERMINAL | Amend/resume | Conflict; no new grants or children |
| Any | Invalid command/precondition | Record stable refusal with unchanged configuration, grants and financial state |

Terminal guards: no live/native-fillable or UNKNOWN child, no unprocessed cumulative economic group, no unresolved send/fence, no open correction counterpart, all required public-origin holds reconciled, no unspent grant/job capable of authorization. A terminal private child alone does not satisfy the parent guard. A failed shutdown may leave nonterminal parents explicitly unresolved.

For zero residual after a late fill during cancel, outcome is FILLED. Tolerance may stop releases and cancel the remainder with a positive disclosed residual, but not excess independent risk or invalid final factor tracking. Preserve the existing v2 validator: FILLED requires zero residual; tolerated positive residual uses CANCELLED_WITH_RESIDUAL with reason TARGET_WITHIN_TOLERANCE. A bust after terminal FILLED can change outcome to FAILED_WITH_RESIDUAL; lifecycle stays terminal and correction_resume_required remains visible. Replacement demand requires a new parent. Corrections to an ACTIVE parent require pause/reconciliation and explicit resume; cancelling parents remain cancelling.

Operational conditions are computed from a set of blockers, with all blockers retained as reason codes. Primary display precedence: BLOCKED_UNKNOWN_CHILD, WAITING_FOR_RECONCILIATION, BLOCKED_RISK, DEADLINE_REACHED, WAITING_FOR_DATA, READY. Lifecycle explains pause/cancel separately. Record first appearance and resolution, including oldest unresolved commitment age.

### 4.3 Amendments

Amendment is pause → confirmed terminal/reconciled children and holds → PATCH → explicit resume. No native in-place replace is selected. Each replacement order gets a fresh ChildId and request ID. A rejected cancel or UNKNOWN outcome prevents amendment.

PATCH may change target, future schedule, allowed members of the existing approved equivalence class, guards and limits. It cannot change mandate/direction/instrument/basis or introduce arbitrary holdings/scenario coefficients. Revalidate target against corrected confirmed progress and cumulative fees/cash obligations; reject a lower target than progress or already consumed limits. No previously charged fee, economic execution or historical configuration is erased. Validate the entire amendment before changing any grant/configuration. A concurrent cancel that applies first makes PATCH conflict. A fill ordered before PATCH is included in its precondition evaluation.

A pause does not extend schedule/deadline. If the original deadline passes while paused, remain paused/expired until an explicit accepted extension or cancellation/finalization; resume at exact deadline is refused. Limit extensions are explicit amendments, never a consequence of retries.

## 5. Children, certainty and waves

### 5.1 Orthogonal state

Reuse ChildLifecycle {AUTHORIZED, QUEUED, SUBMITTED, WORKING, TERMINAL}, Cancellation {NONE, REQUESTED, PENDING, CONFIRMED, REJECTED}, ExecutionCertainty {NOT_SENT, KNOWN, UNKNOWN} and WaveReconciliation. Do not add PARTIALLY_FILLED as a mutually exclusive lifecycle; quantities carry partial completion.

NOT_SENT means certified zero bytes across every attempted incarnation. KNOWN means authoritative private state and complete economics establish the current fillable amount; it does not mean “will fill.” UNKNOWN means some native acceptance/execution may exist beyond the known prefix. A fully submitted frame starts UNKNOWN until authoritative report/status establishes acceptance or refusal; local successful write is not execution acknowledgement.

Store original native quantity Q; gateway historical cumulative fill counter; locally accounted historical quantity H; corrected economic quantity E; native leaves; maximum_still_fillable U; complete execution lineage; and separate terminal-report completeness. Corrections can reduce E while H and native terminal state stay fixed. Progress comes from active economic postings and frozen mapping, never from raw cumulative counters.

| Lifecycle/certainty before | Event | Result |
|---|---|---|
| Absent | Atomic reserve/authorize | AUTHORIZED/NOT_SENT, U=Q, child and reservation exist before any transport effect |
| AUTHORIZED | Owned intent delivered to gateway outbox | QUEUED/NOT_SENT; still risk committed |
| AUTHORIZED/QUEUED | Certified rejected-before-send or zero-byte withdrawal with fence/attempt reconciliation | TERMINAL/NOT_SENT, U=0; release financial commitment atomically; release predicted unconsumed source hold only with no possible send |
| QUEUED | Send started/partial bytes | SUBMITTED/UNKNOWN; U at least Q−H; retain commitment |
| QUEUED/SUBMITTED | Complete frame submitted locally | SUBMITTED/UNKNOWN pending private proof; U at least Q−H |
| Any unresolved | Accepted/working report with consistent sequence, mapping and complete prior economic groups | WORKING/KNOWN; leaves bounded by Q−H; a fill can establish working state before a separate ack |
| Any unresolved | New complete valid execution group | Increment H once for original activity and update E/progress/finance once; state becomes WORKING or remains/gets TERMINAL only with complete terminal facts |
| WORKING/KNOWN | Disconnect/report gap/report timeout | Preserve lifecycle and quantities; UNKNOWN with conservative U; fence/recover that session |
| Any | Authoritative new-order reject tied to request/command and no prior accepted execution | TERMINAL/KNOWN, U=0 after economic/sequence completeness; rejection itself posts no execution |
| Any unresolved | Definitive IOC/DAY filled/cancelled/expired terminal report and all economic groups accounted | TERMINAL/KNOWN, native leaves=0, U=0; preserve posting/source holds separately |
| TERMINAL | Old ack/working/duplicate | No lifecycle regression; verified duplicate no-op; incompatible new facts quarantine/reconcile |
| TERMINAL | Valid late economic group belonging to the terminal cumulative history | Post once, complete/recompute history; never treat terminal as permission to drop it |
| Any | Conflicting identity/counter/hash or unknown child | No speculative mutation; quarantine, fence affected scope, request recovery |

An AUTHORIZED child reserves Q before it is sent even though certainty is NOT_SENT. NOT_SENT alone does not release it; cancellation needs certified withdrawal of the queued activation and every attempt. Terminal identity tombstones and accepted semantic hashes remain for the run.

If a terminal report states cumulative 4 but only 3 units of original groups have been accounted, keep terminal proof pending and retain a conservative commitment; do not set U to zero or infer the missing price/fee. Under uncertainty U defaults to Q−H. It may exceed native reported leaves until missing history is recovered. Once complete terminal facts agree, release only the unfilled commitment. External evidence exceeding authorized quantities is an integrity/risk incident: preserve the actual valid financial fact, record deficit and stop, never clip it to Q.

### 5.2 Cancellation state

| From | Event | To and semantics |
|---|---|---|
| NONE or REJECTED | Core requests cancel of possibly sent/working child | REQUESTED; allocate cancel request; no release |
| REQUESTED | Cancel frame certified submitted/accepted pending | PENDING; UNKNOWN cancel transmission still retains request and full remaining fill risk |
| REQUESTED/PENDING | Native cancel confirmation plus complete terminal order state | CONFIRMED; child terminal only with economic completeness |
| REQUESTED/PENDING | Cancel reject | REJECTED; child may remain live/UNKNOWN; status/replay escalation; a cancel reject is not a new-order reject |
| Any pending | Child fills completely | Lifecycle TERMINAL after completeness; cancellation may remain REJECTED/NONE or become a documented too-late result; do not invent cancel success |
| CONFIRMED | Late delivery of a pre-cancel execution | Preserve confirmation; apply unique execution once and reconcile terminal cumulative history |
| Any | Repeated same cancel intent | Coalesce transport work; return recorded command outcome for matching API idempotency key |

A cancel request for a child already proven terminal is an idempotent management no-op; it creates no new native order or cancellation claim. Outstanding cancel/status request IDs may be retired as superseded-by-terminal once the order and their byte attempts are resolved; record this local disposition without fabricating a native cancel acknowledgement.

A cancel timeout changes condition to blocked/reconciliation, not cancellation to CONFIRMED. Maintain one current cancel request per child plus history of retired requests; retries follow gateway request-idempotency capabilities and always target the same ChildId.

### 5.3 Waves and liquidity holds

A WaveId groups one authorized proposal, up to 12 native children plus one fractional proxy after legal coalescing. At most one unresolved wave per parent and per shared-liquidity conflict component. Components are defined by primitive-resource overlap and opaque-origin exclusions, not economic correlation. Compute the union of every selected action's resource/conflict set; a wave acquires all involved component locks in sorted ConflictId order in the same core transaction. Independent components and parents execute concurrently.

| Reconciliation state | Trigger | Next state/rule |
|---|---|---|
| OPEN | Authorization | Hold all predicted source consumption and independent child commitments |
| OPEN | All children private-terminal with complete economics and send resolution | PRIVATE_RESOLVED_PUBLIC_PENDING; financial unfilled amounts may be released, consumed public-origin capacity remains held |
| PRIVATE_RESOLVED_PUBLIC_PENDING | Required complete public cuts or validated recovery snapshot cover every required fence and lineage | RECONCILED; release source holds/component lock; next wave may plan |
| OPEN or PRIVATE_RESOLVED_PUBLIC_PENDING | Unknown native source, conflicting lineage, missing/unobtainable fence or reconcile timeout | BLOCKED; request authoritative snapshot/rebase; retain conservative holds |
| BLOCKED | Successful reconciliation over the whole affected component | RECONCILED or return to OPEN if native child remains live; never clear by elapsed time |

A fence is a vector of channel/epoch complete-event cuts; use contracts::covers. No scalar max across unrelated streams/epochs. Ordinary price/quantity changes or an arbitrary later timestamp do not prove depletion. A snapshot must cover the relevant post-order event and be installed through the receiver's atomic recovery path. A new epoch requires explicit mapping/rebase, not numerical epoch comparison.

Predicted source origins are not exchange truth. An opaque native choice fences/rebases its whole conflict component. A fully rejected/never-sent wave with proof of no consumption can release predicted holds without a public depletion fence. A partially executed wave conservatively retains its selected source envelope until the authoritative public reconciliation; do not free “unused” predicted origins merely because the venue could have chosen another path.

Default unresolved DAY escalation: report/status after 1 s without authoritative update; cancel at the parent deadline or earlier admitted maximum wave lifetime of 5 s; status/replay at 1 s intervals for 3 attempts, then BLOCKED_UNKNOWN_CHILD. Overrides are manifest-bound. Escalation does not abandon the child, release holds or free its parent for another wave.

## 6. Grants, jobs and scheduling seams

### 6.1 Conservation

For parent target T, corrected confirmed progress P, maximum still fillable progress U and live unspent grant authority G:

    0 <= P, U, G
    P + U + G <= T
    residual = max(0, T - P)

Financial/vector risk and factor tolerances are additional constraints; scalar progress alone is insufficient. A verified external correction/overfill may reveal a violation: publish the true values plus deficit, revoke unspent grants, stop new authorization and reconcile. Never manufacture equality by clipping P/U.

For each Grant:

    amount = consumed + returned + live_remainder
    consumed >= 0; returned >= 0; live_remainder >= 0

“consumed” records transfer to an authorized child wave, not eventual fill. Returning a consumed amount after native cancellation would double-count transfer history. When a wave finishes unfilled, U shrinks and the scheduler can issue new authority using current cumulative demand. It does not resurrect the old consumed grant.

One live uncommitted grant per parent is selected initially; historical grants remain retained. A retry changes neither T nor cumulative schedule release entitlement. Any finer future grant slicing must preserve the same equations and be versioned.

### 6.2 Grant transitions

| From | Trigger | Result |
|---|---|---|
| Absent | Cumulative schedule entitlement exceeds P+U+G, active/ready eligible parent, capacity | AVAILABLE with unique GrantId, bounded amount and expiry; increment parent decision revision |
| AVAILABLE | Immutable job accepted into owned worker queue | IN_PLANNING; freeze job/grant/config/parent revisions; G unchanged |
| IN_PLANNING | Valid feasible proposal atomically authorized | COMMITTED; consumed=authorized exact maximum progress; return any unused remainder in the same transaction; G decreases as U increases |
| IN_PLANNING | No feasible incumbent, stale result, retryable revalidation failure | AVAILABLE with unchanged remaining authority and bounded next_retry; release old job lease |
| AVAILABLE/IN_PLANNING | Parent pause/cancel/deadline, correction fence, supersession requiring changed grant/config | RETURNED; returned += live remainder; G decreases exactly once |
| AVAILABLE | Explicit expiry before parent deadline | RETURNED; scheduler may later create fresh authority from current entitlement under retry/catch-up policy |
| COMMITTED/RETURNED | Duplicate transition/result | No-op after identity/hash check; never return/consume twice |

Proposal consumption and return are one transaction. Zero-progress/no-trade result cannot consume a grant. A partial feasible proposal may authorize less than the grant; return the balance once, then wait for wave reconciliation before new authority.

### 6.3 Planning job transitions and leases

Reuse PlanningJob/PlanningResult, WorkBudget, SearchStatus, CoverageRecord and JobState. Add a runtime wrapper JobContextV1 rather than silently widening the released job meaning. It carries run epoch, BootId, configuration/catalog/profile hashes, grant revision, parent configuration and decision revisions, account revision, correction WorkToken, eligibility generation, deadline, attempt number, snapshot digest and worker-lease generation. PlanningResultEnvelopeV1 echoes JobId, context digest and lease generation around the existing full PlanningResult. Worker control notices Started/Released identify that lease.

| From | Input | Result |
|---|---|---|
| Absent | Core freezes owned snapshot and publishes descriptor | QUEUED; one authorized outstanding job per parent |
| QUEUED | Valid worker Started notice | RUNNING; no grant/progress mutation |
| QUEUED/RUNNING | Parent/control/correction/version invalidation or deadline | SUPERSEDED immediately; result loses authority; signal worker cancellation; retain buffers until Released/result acknowledgement |
| QUEUED/RUNNING | Matching bounded result received before expiry | COMPLETED; evaluate once; grant transfer/return handled separately |
| SUPERSEDED | Result/Released arrives | Remain SUPERSEDED with retired lease; record stale cause and acknowledge/release; no child |
| COMPLETED | Duplicate result | Verify digest; no second evaluation/transfer |
| Any | Conflicting same JobId/context/result | Integrity fault; fence worker proposals and account dispatch pending investigation |

A result may arrive before its Started notice due to control-lane arbitration; completion is legal from QUEUED and subsequent Started is stale. Worker death/timeout supersedes its jobs; it is never inferred as successful/no-feasible. The process cannot safely reclaim a buffer still referenced by a live stalled worker. A replacement lease starts only after release acknowledgement or thread/process join. Therefore superseding permits logical replacement demand, but actual dispatch waits for the old physical lease to retire; no unbounded queue of retired snapshots.

Worker selection is oldest eligible grant first, then last-served round, then ParentId and GrantId. One worker job executes at a time; no parent may monopolize retries. Immutable snapshots contain at most the stated action/risk/proxy universe and own all referenced values. Run identity is implicit in the current shared PlanningResult but mandatory in the new wrapper.

Search uses manifest-counted work, initially at most 10,000 nodes and the existing 12 native choices/one proxy. Runtime does not interpret a wall-time cutoff as proof of infeasibility. Default job deadline is min(parent deadline, grant expiry, core admission time + 10 ms). Worker checks cancellation every 64 counted nodes; it cannot read current wall time for a financial decision. The core records/apply deadline timer decides expiry; a late physically completed result is stale at application time. A 10 ms budget is a selected LAB policy, not a performance result.

Retry selection: after stale/no-feasible/revalidation refusal, use delays 1, 2, 4, 8 and 16 ms, then park that grant until an admitted material improvement or a 100 ms liveness retry, with at most 5 rapid attempts per improvement generation. Improvements are versioned changes to relevant price/capacity, eligibility, risk headroom, benchmark participation or reconciliation. Debounce to one wake per parent/service round. No work on every raw packet. Never keep a grant stuck IN_PLANNING after losing its job. Existing AVAILABLE grants must wake on the retry/liveness timer even when their existence makes the new_grant formula zero. Log retry count, reasons, replan rate, grant age and parked duration.

### 6.4 Scheduler and planner APIs

These are concrete proposed ports; their algorithms are other workstreams.

| API | Inputs and returned semantics |
|---|---|
| Scheduler.evaluate(ScheduleInput) → ScheduleDecision | Frozen ParentSpec/version, recorded time/timer, P/U/G, halt/calendar state, canonical corrected benchmark volumes, prior forecast state, readiness and catch-up budget. Returns cumulative entitlement, eligible window, next timer, deficit/reason and optional forecast-state version; cannot create a grant |
| Scheduler.amend_future(old_state, accepted_spec, now) → ScheduleDecision | Recompute future entitlement from corrected progress and lifetime commitments; cannot rewrite elapsed volume or release past demand twice |
| Planner.choose(const PlanningJob&, cancellation_view) → PlanningResult | Bounded pure calculation; returns complete selected quantities, all work counters and declared universe/coverage; no reservation |
| Implied.snapshot(changed_scope, budget) → CandidateSnapshot | Immutable CandidateView/resource rows, invalidation generation and explicit coverage; analytical-only candidates cannot authorize sends |
| Finance.snapshot(state) → AccountRiskSnapshot | Immutable exact account revision, separate wallet balances, current reservations/rows and correction readiness; no copied ledger owner |

Immediate entitlement is the full remaining target, limited per wave by maximum_wave and the 256-atom envelope. TWAP entitlement is floor_to_atom(T×eligible_elapsed/eligible_horizon). New authority is max(0, entitlement−P−U−G), bounded by one wave and remaining target. Positive horizon and exact units are admission requirements. Static VWAP uses prior nonnegative volume bins with positive total. Adaptive scheduling consumes only an observed prefix and frozen profile library; it must preserve committed grants and return logged forecast inputs/version/weights through the schedule decision. Detailed forecast fitting belongs to the scheduling workstream.

Hard observed participation is rechecked against actual canonical benchmark volume, native lot/share limits and an explicitly defined basket conversion. No A/B, implied-size, leg-summary or forecast double counting. A public volume correction reduces the observed ledger and may block future releases; it cannot undo an actual fill. Broker DAY commitments remain U across bins. Halts stop eligible trading-time advancement as calendar policy defines, while deadline is still enforced; repricing and reopening trigger bounded catch-up. Required arithmetic fixtures include TWAP T=27 cumulative [6,13,20,27] and static VWAP releases [2,6,10,9].

## 7. Revalidation, financial interface and atomic transactions

### 7.1 Proposal acceptance gate

A PlanningResult is advisory. Core validates all of the following against the current committed state immediately before preparing reservation:

1. Job/context/lease are current and not already handled; run, boot, config hash/epoch, parent decision/config versions, grant ID/revision and correction generation match. Parent is ACTIVE with no stop/pause/cancel/deadline fence.
2. Core effective time is strictly before parent deadline, grant expiry and job deadline. Current session/segment, definition/catalog/profile/holdings and execution capabilities authorize every target and order mode.
3. Result quantities are integral legal bundles/native steps, use only snapshotted action ordinals and proxy modes, fit admitted bounds and declare honest search/coverage status. Recompute progress/exposure/friction/fee bounds from trusted candidate/catalog data; never trust worker constraint summaries.
4. Revalidate source availability/lineage and capacity after existing holds; apply opaque-mode exclusion, component locking and one-wave-per-parent. Recompute selected source bundles and limit grids. An exact equality of view versions is only a fast path.
5. For newer books, exact revalidation may accept unchanged or improved legal capacity/prices under current guards. Record old/new cuts and reason. Re-run current resource and fee/risk checks. A changed lineage, undefined provenance, worsened limit violation or invalid catalog mapping rejects the proposal; do not “update” arbitrary action identity. An unrelated newer account revision also requires a fresh exact finance preparation against the current handle; it is never permission to use the worker's old risk result. Refresh the dispatch/account token only after that full revalidation, and retain the original snapshot token in the trace.
6. Recheck native/basket observed participation, maximum wave, cumulative fees/cash/margin/gross/inventory, per-parent residual/factor scenarios and all independent partial-fill support bounds across every existing/proposed segment and broker child.
7. Verify child/wave/tombstone slots, output/pool/journal credits, source-hold capacity and session new-message credits. Construct all children and frozen mappings before commit. Never authorize only the feasible subset of a jointly validated hedge portfolio unless the entire resulting subset is independently replanned/revalidated.
8. Prepare the finance operation; stage grant transfer, children, wave/source holds and outbox. Commit them together. Only the committed transaction may publish activation effects.

Do not re-use an old Result after a failed gate. Return/retry its grant as specified in §6, recording a stable reason such as STALE_JOB, DEADLINE_REACHED, VIEW_REVALIDATION_FAILED, COMPONENT_BUSY, PARTICIPATION_LIMIT, FINANCE_REFUSED or OUTPUT_CAPACITY. Capacity/price improvements can admit a new job; they do not mutate the worker's old owned inputs.

### 7.2 Financial authority contract

The financial workstream owns balances, positions, lots, settlement residuals, cumulative fees, risk rows, financial reservations, correction lineage and financial deduplication. Core owns application ordering, child facts, parent demand, grant authority and primitive-source holds. Progress is a core-owned aggregation of finance-validated execution contributions using the frozen mapping. Core stores no parallel posting book.

The current CorrectionAccounting is a real accounting reducer with owned ParentAccounting/children/grants and staged-copy operations, not a general all-OMS transaction API. It must be adapted/extracted into this authority, preserving its fixtures and behavior. Do not instantiate that object as one live ledger and build a competing financial ledger in the OMS. Compatibility tests may still exercise its current public wrapper independently.

Proposed FinancialPortV1 API:

| Operation | Exact contract |
|---|---|
| prepare(base: FinanceStateHandle, key: FinancialTxnKey, expected_revision: u64, ops: bounded FinanceOperation list, context: FinancialContext) → Result<PreparedFinance, FinancialError> | Pure staged computation from one immutable base; no externally visible mutation, socket/file effect or callback into core |
| validate(prepared: PreparedFinance, base: FinanceStateHandle) → Check | Check key, base revision/hash, policy identities, bounds and prepared digest. Called before core installation |
| snapshot(base: FinanceStateHandle) → AccountRiskSnapshot | Owned immutable view of both wallets and account-wide reservations at one revision |
| recover(base: FinanceStateHandle, recovery: ValidatedFinancialRecovery, mappings: FrozenMappingSet) → Result<PreparedFinance, FinancialError> | Validate complete gateway recovery joined to engine mappings and retained lineage; no additive repost of included executions |
| describe(prepared: PreparedFinance) → FinancialDelta | Return proposed contribution/reservation/deficit/dedup/fence changes for staging OMS state; never publish it independently |

FinancialTxnKey contains run, boot, input ID, CoreSeq commit step, operation kind and semantic digest. Expected revision is exact; financial prepare refusal on stale base is retryable only by a newly prepared core transaction. No concurrently mutable financial owner exists.

FinanceOperation alternatives:

- BindParentMapping and BindChildMapping: immutable mandate/config/mapping versions, wallet, accepted native semantics and progress functional. Binding cannot overwrite an already accepted child.
- ReserveWave: ReservationId, parent/wave/children, each child's maximum independently fillable position/currency/scenario/progress vector, limits/guard prices, fee policy and wallet. All-or-nothing account-wide risk; no automatic cross-wallet spending.
- ApplyOriginalGroup: retained complete native EconomicGroup bytes/hash, frozen mapping ID, native sequence provenance and fee cumulative facts.
- ApplyCorrection: semantic correction association plus complete replacement if needed, retained current lineage head and policies. Pending counterpart registration may stage a fence without changing economics.
- ApplyNativeState: validated order/terminal proof, historical counters and missing-group completeness; shrink financial child reservation only with proof.
- WithdrawNeverSent: attempt/fence evidence certifying no bytes/capability remain outstanding.
- ReconcileReservations: current complete child set, explicit recovery cut, accepted command mappings and public-hold state; no optimistic release.
- ReconcileCorrection and ExplicitResume: acknowledged fence generation, complete groups, exact limits and strict pre-deadline eligibility. This integration tightens the existing resume boundary so equality with deadline is refused.
- RecordFaultDeficit: authoritative external facts requiring true debt/overfill/limit deficit to be represented; not an authorization for new risk.

FinancialContext contains configuration/catalog/holdings/profile hashes, effective clock, wallet policy IDs, immutable mandate mappings, current/proposed native facts and transaction byte budget. ReserveWave references existing typed Reservation, SourceHold, ScenarioRiskRow, NativeQuantity, Money, Progress and PositionQty meanings; the financial module may return an enriched internal reservation rather than reinterpret the existing single Money fields as a multi-currency balance sheet.

PreparedFinance contains base/new revision, immutable next FinanceStateHandle, semantic digest, changed reservation IDs and FinancialDelta. FinancialDelta contains per-child historical/economic quantity and exact progress changes, per-parent contribution totals, cumulative charged fee changes, new immutable reservation summaries, correction state/resume flags, deficits and required fence scope. Its values must be derived once by finance and checked against staged OMS native facts. It cannot instruct socket actions.

Adoption of prepared.next_state as part of the core root swap is the **only financial commit**. There is no separately fallible second ledger commit after OMS installation. Finance may implement efficient staged deltas/copy-on-write, but the core contract stays all-or-nothing. Prepared objects are move-only logically; their identity cannot commit twice. If finance internally uses mutable storage, all validation/allocation must finish before a nonthrowing install under the same core transaction, with no public observation between installs.

Risk reservation uses the master's support bound for each signed row:

    worst(h) = h * confirmed_account_positions
               + sum(max(0, h * remaining_independent_child_vector))
               + proposed independent-child support

Check both signs, all required scenarios and transient/cumulative parent tracking separately. Native atomic strategy legs use one correlated vector when the profile licenses it. Inventory/cash/margin have distinct constraints. Actual correct external fills/corrections must still commit if they reveal a risk deficit; limits govern authorization, not permission to hide a debt.

Financial policies are pinned explicitly: futures cash is FEES_ONLY_NO_SETTLEMENT_V1 for the current LAB model; principal/notional and fixed-mark P&L are not cash postings. Broker cash uses actual settlement vectors. Price-only correction changes entry economics/valuation without fabricating futures settlement. RETAIN_CUMULATIVE_CHARGES_V1 retains original charges and does not charge the replacement again; this is the implemented/proposed policy, not an invented external approval. Refund/variation-margin alternatives require a reviewed versioned policy and independent fixtures.

### 7.3 Core transaction boundary

CoreTransaction stages, in order: validated input/dedup decision; next financial state; exact parent contributions and child/native history; financial/source reservation changes; grant transitions; wave/component locks; job supersession; dispatch generation/outbox changes; command outcome/idempotency entry; public events/projection cut; and causal/journal records.

Before prepare, reserve all bounded table slots and output/journal credits needed by the maximum admitted transition. The journal transaction bundle includes Admission, result/refusal, prepared digest, commit sequence and effects. Enqueue is asynchronous. A descriptor/byte credit guarantees enqueue cannot fail due to ordinary fullness after root installation. There is no per-order flush.

After every validation succeeds, one nonthrowing root installation commits all staged state. Publish the prebuilt journal bundle/effects from the committed outbox, then immutable API projection. Output publication failure leaves the effect retained in the bounded committed outbox; it cannot undo an order or make an authorization disappear. The outbox is included in checkpoints/inspection but never replayed as live sending after a crash.

Required failure behavior:

| Failure point | State/outcome |
|---|---|
| Admission capacity/syntax failure before core admission | No trading transition or idempotency entry; transport returns defined error |
| Reserve/revalidation/financial prepare refusal for a proposal | No child, reservation, consumed grant or activation; log refusal and atomically restore/return grant |
| Allocation/arithmetic/validation failure while preparing a report transaction | No partial OMS/progress/financial/reservation mutation; retain raw input and previous reservation; apply a separate ordered safety fault/fence; quarantine for reconciliation |
| Financial apply fails after a valid irreversible external fill | Preserve known evidence/UNKNOWN commitment, stop new account dispatch; do not mark report applied or invent compensating execution; repair/recovery must apply that exact fact once |
| Risk deficit discovered by otherwise valid external fill/correction | Commit actual economics and deficit atomically; revoke unspent grants and fence; keep controls working |
| Failure after successful root install | Transaction is committed in process; retry output from committed outbox without reposting; crash may lose journal tail, so stop-and-reconcile is mandatory |
| Writer write/flush/close failure | Stop/fence new dispatch, mark trace incomplete and run unsuccessful; no claim of seal/durability |

On financial failure the transport receive cursor may advance to retain bytes, but the semantic applied-report cursor does not. Later same-session economic inputs cannot bypass the failed ordered record. Other inputs may continue for safety/independent segments, but account-wide new authorization stays blocked until integrity is restored. Never retry a failed mutation by first reducing its reservation.

## 8. Reports, duplicates, reordering and corrections

### 8.1 Private input normalization and sequencing

Gateway module supplies GatewayInputV1: run/session key, connection incarnation, original directional report sequence, outer replay envelope if present, complete retained frame bytes/hash, first/final byte stamps, request/command association and transport validation outcome. It frames/validates wire, but does not post economics. Core decodes existing wire::OrderReport, ExecutionFragment, Correction, Reject and recovery facts through bounded codecs.

Report ordering is per SessionKey (run, SessionId, SessionEpoch) and independent for all four segments and broker. Reconnect in the same accepted-order domain uses a new ConnectionIncarnation, not a reset report namespace. ReportSeq is not global CoreSeq. A ReplayBatch is expanded by its original report numbers; its outer sequence cannot turn old fills into new activity.

Maintain next expected report, retained semantic hashes, a 256-frame/1 MiB out-of-order window per session, replay request bounds and missing ranges. Duplicate original sequence with equal content is an observation only; conflicting content freezes the session. Buffer higher sequences, fence new children on that session, request the missing range (at most 1,024 reports per batch). Replay-retention miss requires account/order snapshot reconciliation, not skipping to the newest number. Missing-range timeout defaults to 1 s and 3 attempts before explicit BLOCKED state.

Do not deduplicate economic activity only by report ID/sequence. Use execution identity/version/content and correction semantic identity. Exact key scoping includes run, wallet/session ownership and accepted child mapping. A duplicate execution arriving under a new valid report sequence is still one execution. A status report’s cumulative filled counter is corroboration, not permission to synthesize a missing priced fill.

### 8.2 Economic group assembly and posting

Use existing EconomicGroup/NativeEconomicGroup and ExecutionFragment carriers. At most 64 fragments/1 MiB per group; at most 256 pending groups/32 MiB aggregate retained content, constrained by configured ownership bytes. Fragment duplicates must have identical count/index/hash/child/version and bytes; mismatch freezes the session. Complete only after exact hash and catalog/posting validation. Native summary and nonposting allocation views are descriptions of the same execution, never additional ledger events.

On an original group, the atomic transaction:

- Resolves the immutable child→parent/mandate mapping.
- Verifies the native target, quantity, posting legs, allocation policy/precision, settlement vectors, cumulative fees and original group identity/hash.
- Finance applies original economic postings once and supplies exact historical/economic progress contributions.
- OMS updates H/E and child state, parent P/U, financial reservation and source reconciliation state together.
- Records economic execution→postings→parent contribution links; publishes one sequenced event batch.

Cumulative fees are charged as the incremental difference from already charged cumulative fees at the order/wallet policy boundary. Report-state fees and group cumulative fees are corroborating views, not separate charges. A lower cumulative charge without an approved correction/refund policy is a conflict. A fee-minimum on every partial fill is incorrect. Original group cumulative quantities must be compatible with preceding historical activity; unknown missing originals require replay.

A working/ack report received after a fill does not regress state. A status with no new execution posts nothing. A new-order reject is actionable only when tied to the correct submitted request/sequence and does not contradict accepted fills. A cancel/status reject cannot terminalize a new order.

If a valid unique late report exposes an execution that was absent from a supposedly complete terminal snapshot, the snapshot was not a valid final proof. Fence immediately; finance records the fact once when validated and reconciliation amends the public result. Never silently suppress it to preserve earlier completion.

### 8.3 Corrections and busts

Preserve existing correction policy ECONOMIC_REVERSAL_PAUSE_V1 and version-two historical/economic projections. A correction refers to a retained current active execution head and version; replacement is a new retained group ID/hash tied by the association. Never infer association from price/time proximity.

| Input/order | Treatment |
|---|---|
| Association-first with replacement absent | Register pending association, fence parent/unsent account work as required, revoke unspent grants; retain old economics |
| Replacement-first | Quarantine replacement; fence affected work; no new original fill/progress/fee posting |
| Complete association plus replacement | One transaction reverses identified active economic postings and installs replacement economics; update E/progress/entry valuation/actual settlement delta exactly once |
| Bust without replacement | One transaction removes active economics; preserve historical H/native terminal facts and retained charges |
| Exact correction duplicate, including new report identity | No second reversal, fee, progress or generation change; return recorded outcome |
| Conflicting correction-ID reuse or stale-head reversal | Quarantine/fence/recover; no additional reversal or head rollback |
| Missing prior original/hash/mapping or exhausted lineage retention | Block readiness/dispatch; recover complete history; never guess prior postings |
| Correction of terminal parent | Update economic outcome/residual; never reopen leaves or create new replacement demand |

Corrected price is not another fill. A bust does not restore native leaves, make a cancelled order live, or imply public liquidity replenishment. Keep any existing live/UNKNOWN/source holds; newly revealed economic deficit does not justify releasing them. Historical native activity and corrected economic progress remain separately inspectable.

Correction reconciliation requires exact dispatch fence ACK, complete lineage/group counterparts, reconciled native reservations and public holds, no account deficit, and valid policies. ACTIVE becomes PAUSE_REQUESTED then PAUSED; explicit resume is required before more grants. Existing CorrectionAccounting.reconcile/resume/token/can_dispatch semantics supply the starting behavior, but the live integrated core must enforce the unified transaction and strict deadline rules here.

Run retention defaults: 65,536 accepted-child tombstones, 65,536 execution/correction identity records and at least the currently configured accounting retained-byte bound (32 MiB by default). Do not evict live-run identities needed for dedup/corrections. Refuse new child authorization at capacity while preserving reserved space for already authorized children’s reports; if report history exceeds its admitted bound, stop and require reconciliation. A long run must raise validated storage or end explicitly, not recycle IDs.

## 9. Gateway boundary, dispatch fences and partial sends

### 9.1 Proposed gateway port

Gateway transport remains an independent module. The following APIs define the boundary without prescribing its socket parser implementation.

| API/effect | Semantics |
|---|---|
| ActivateChild(AuthorizedChild, FrozenCommandSemantics, ActivationId) | Owned, committed intent. Includes existing DispatchToken and a runtime wrapper with run epoch, immutable command hash, parent configuration revision, reservation generation, catalog/definition/capability version, authorization expiry and permitted SessionKey |
| CancelChild(ControlAuthorization, request, ChildId) | Safety control allowed during stop; targets existing native identity and carries no new risk permission |
| QueryChild / ReplayPrivate / FetchAccountRecovery | Explicit bounded recovery controls tied to request/session/incarnation; results return as ordered inputs |
| RequestFence(FenceRequestV1) → asynchronous FenceAck | Scope=run, parent or component; run/boot, generation, affected activations, reason and deadline. Ack names exact classified attempts and per-connection cursors |
| TransportObserved(SendAttempt, TransportOutcome) | Owned observation with exact successful byte ranges and reason; core applies certainty change |
| SessionObserved(SessionFactV1) | Ready/disconnect/gap/reset, current capabilities/limits and recovery cut; does not itself release commitments |

Session module owns frame encoding, sequential writes, directional command sequencing, throttling and reconnect/replay transport. It refuses wrong run/session/segment/instrument and authorization mismatch. The same instrument has one owning segment; segments are not alternative venues.

Core reserves a local session credit/transport intent with the financial wave. Lack of new-order credits blocks the proposal or leaves already committed intents retained until expiry; it cannot consume risk without visible authorization. Reserved control credits and heartbeat/status remain usable while new-order credits are zero.

### 9.2 Dispatch authorization and exact fence semantics

Reuse may_start_child_frame as a representation check; it is not by itself a synchronization protocol. DispatchToken.parent_version is the frozen authorization revision for that child. The reactor compares against the core-installed current token for that activation, not every later ParentProjection.version. Ordinary fill/status updates must not invalidate sibling children of a previously risk-approved wave. A correction, pause, cancel, deadline, account deficit or capability fence explicitly revokes affected activations.

Selected synchronization design: a bounded per-activation atomic permit with token digest and states ENABLED, CLAIMED, REVOKED, RETIRED, owned financially by the core and operationally by the reactor. The core publishes it only after transaction commit. The reactor, immediately before initiating a new frame, verifies the current run/boot/session/expiry/fence and atomically claims the matching ENABLED permit. Revocation and claim have one defined atomic order. No implementation may turn a failed claim into an unconditional send.

A fence revokes every not-yet-claimed permit in its bounded scope and publishes the new scoped generation. Claimed attempts are conservatively treated as possibly started, even if their write callback has not reported bytes yet. Core admits no new activations for that scope while fencing. A stop latch is checked as well; it survives full lanes and prevents admission of further claims as the reactor processes the fence. The requested fence boundary is the completed revocation of its affected permit set; attempts claimed before their revocation are included in its ACK reconciliation. Do not claim that core cancel application instantaneously retracts an already claimed frame.

Dispatch has distinct milestones:

1. **Control applied:** parent becomes PAUSE_REQUESTED/CANCEL_REQUESTED or run STOPPING; grants/jobs lose authority.
2. **Fence requested:** all affected activation permits are revoked or identified as already claimed; generation and requested scope recorded. A cancel API 202 may return after this stage.
3. **Fence acknowledged:** reactor has classified every affected attempt, including queued no-byte attempts and in-flight frames; callbacks/cursors for covered operations are settled or connection is closed with known/unknown classification.
4. **Fence committed:** core validates matching run/boot/generation/scope and applies FenceAck. No later start under any revoked permit can occur. This is a dispatch barrier, not proof that submitted orders cannot fill.

Reserve fixed ACK slots per in-progress fence and coalesce generations only with explicit coverage of the older affected set. FenceAck's existing last_started single optional attempt is insufficient to describe simultaneous sessions by itself; wrap it with per-connection last-started attempt, acknowledged generation, affected scope and zero/partial/full/unknown disposition for **every** unresolved activation. Existing affected_attempts and FenceCursor remain useful. A stale ACK may be journaled but cannot clear a newer fence.

### 9.3 Byte and failure rules

One connection has one current frame writer. A control frame cannot interleave bytes into a new-order frame. An ENABLED but unclaimed child can be withdrawn with zero-byte proof; a CLAIMED child remains reserved until an outcome/fence proves zero or an authoritative private outcome resolves it.

| Transport outcome | Core interpretation |
|---|---|
| REJECTED_BEFORE_SEND | No start under permit; retire activation after attempt/fence check; safe to release unfilled commitment |
| ZERO_BYTES_SENT | Successful range absent; all callbacks settled and no earlier possible attempt; certified not sent |
| PARTIAL_POSSIBLY_SENT | SUBMITTED/UNKNOWN; maximum remaining commitment stays; finish only current frame within deadline or close |
| FRAME_SUBMITTED | Exact full local application byte range; SUBMITTED/UNKNOWN until authoritative private facts |
| TRANSPORT_FAILED_UNKNOWN | UNKNOWN regardless of an apparently zero last callback if earlier bytes/callbacks are unresolved |
| Disconnect | Every possibly submitted unresolved child on that session becomes/remains UNKNOWN; unrelated sessions are separate |

A partial frame may finish under a revoked token because finishing is distinct from starting a new order. It must finish within a fixed default 100 ms partial-write deadline, or the gateway closes that connection and reports exact cursor/uncertainty. No other frame uses the stream until then. Buffer memory remains owned through its final completion callback. Control transport may use another permitted session/control channel only if its protocol supports it; this specification does not invent one.

A full successful local write does not prove peer application acceptance. The Linux send manual explains that local send success does not establish delivery; therefore only authoritative protocol state resolves execution certainty. See [Linux send(2)](https://man7.org/linux/man-pages/man2/send.2.html). Boost.Asio also requires serialized writes and buffer lifetime through completion; these directly motivate the single-frame ownership rule. See [Boost 1.86 async_write](https://www.boost.org/doc/libs/1_86_0/doc/html/boost_asio/reference/async_write/overload1.html).

Never automatically retry a possibly sent NewOrder on reconnect, even with a fresh ChildId. Only a complete replay/status/account recovery establishing absence and non-acceptance permits new demand. A new attempt for certified zero-byte unsent intent is allowed with a fresh AttemptId after revalidation and a fresh permit, using the same accepted child semantics only if the gateway contract supports that unsent state. Otherwise retire it and authorize a fresh child through the full core transaction. Duplicate accepted request semantics must obey the existing gateway protocol; no presumed idempotent resubmission substitutes for reconciliation.

Cancellation/amendment applies to all sessions in the wave. A full native frame plus a partial broker frame is a partially dispatched portfolio: retain every independently fillable risk vector, fence remaining activations, cancel/reconcile submitted children and expose partial dispatch. No rollback of fills or financial reservation is attempted because the desired portfolio was incomplete.

## 10. Disconnect, shutdown and restart

### 10.1 Session recovery

On a session disconnect: record exact incarnation/cursor; fence new children for that session; mark possibly submitted children UNKNOWN; retain financial/source commitments; stop affected grants/jobs; request cancel/status/replay through the session module. Keep other independent segments active only when account integrity, component conflicts and qualification-mode rules allow it.

Reconnect may reuse SessionKey only for the exact accepted-order/sequence domain, with a fresh ConnectionIncarnation. Handshake advertises last semantically applied report sequence, not merely last received bytes. Request contiguous report replay. A SessionReady is session transport readiness, not OMS reconciliation. If replay cannot cover history, require bounded validated recovery snapshot with applied-command sequence, included-report sequence, account revision, accepted child hashes, historical/economic quantities, fees, native terminal/leaves and complete correction lineage.

FinancialPort.recover validates the snapshot against retained engine-owned parent/child mappings. A gateway does not supply authoritative engine parent mappings or mandate progress. Join by exact accepted ChildId/hash/session. Unknown accepted orders are external commitments: fence account dispatch until their ownership/reservation is explicitly reconciled. Snapshot balances are replacement authoritative facts at a cut; never add them to already posted balances. Validate large recovery candidates in continuations of at most 256 retained rows per visit against an immutable staged cut; post-cut reports remain bounded successors. Dispatch remains fenced until a single complete validated installation. Exhaustion restarts/rejects recovery rather than publishing part of the candidate. Reports after the cut apply once in original order; reports at/below it are deduplicated against included history.

A reconnect timeout or “order not found” without complete applied-command/replay coverage is not proof of non-acceptance. Unresolved UNKNOWN remains visible indefinitely or until an explicit administrative run reconciliation; retries are bounded to avoid floods, not to manufacture certainty.

### 10.2 Run lifecycle and clean shutdown

Reuse RunLifecycle CONFIGURED → SYNCHRONIZING → READY → RUNNING → STOPPING → DRAINING → SEALED; FAILED may be entered from any active stage. No automatic transition from FAILED to RUNNING in the same boot/run authorization domain.

READY requires exact admitted artifacts/binary capabilities, financial starting reconciliation, active required receiver/session cuts, writer readiness and mode-specific capture readiness. It is scoped: an unavailable optional segment may refuse parents using it; account integrity failure prevents all new dispatch.

Clean shutdown is an ordered administrative request, never a direct cross-thread socket close:

1. Stop parent admission/release, supersede jobs and revoke activations; retain control and writer paths.
2. Apply requested/acknowledged/committed fences; cancel/status unresolved orders, including broker DAY children.
3. Continue private reports, corrections and public recovery until all native and source commitments resolve or the drain deadline expires.
4. Stop new external generation via the administrative harness when authorized; establish final market/private cuts, then drain queued inputs and producer ownership returns.
5. Join the worker only after leases/results are released; ask the reactor to close and ACK on its own execution thread.
6. Writer drains, checks write/flush/close and hashes artifacts; core compares producer/final-cut watermarks; publish immutable RunResult.

Default shutdown drain deadline is 10 s, manifest-overridable. Timeout yields FAILED/incomplete with explicit unresolved children, attempts, holds, pending inputs/handles and last verified cuts; never SEALED success. There is no forced release of financial risk. A signal handler can set StopLatch and notify the loop; it cannot call reducers, destruct owned sockets or flush journal files.

In CAPTURED_QUALIFICATION, missing capture-ready, stale heartbeat (default 3 s with 1 s heartbeat), spool/capture/writer fault stops new dispatch and fails the measured run; controls continue. CORRECTNESS_ONLY does not require packet capture. OVERHEAD_CONTROL may disable selected trace/capture only in its explicit manifest and cannot claim causal/captured qualification. Offline discovered gaps invalidate evidence retrospectively.

### 10.3 Stop-and-reconcile crash restart

Asynchronous journal enqueue is not crash durability. A crash marks that run incomplete; a journal prefix can omit both accepted orders and their last outcomes. Do not restore an ACTIVE state and automatically re-send its outbox.

Restart begins with a new BootId, closed dispatch, fresh StopLatch domain and reconciliation-only transport. It can read old run records for reconstruction, but old boot/run authorizations never become current. Require this barrier before any new trading run:

- Obtain gateway/broker accepted-order/account truth through the explicit administrative recovery facility; gather old session order identities even if absent from the journal tail.
- Cancel or reset every old accepted child and receive exact acknowledgement plus final economic/correction history; verify source/public fences or authoritative reset/snapshot. A reset may not silently erase economic positions/cash.
- Reconcile finance against complete mappings/history or record unmappable external commitments and stay blocked. Reconstruct keys/progress only from valid frozen mappings, never from guessed parent identity.
- Record old run's final unresolved/reconciled outcome and artifact quality.
- Establish a **new RunId/RunEpoch** and configuration barrier with gateway/broker acceptance of the new run domain, complete initial account snapshots and fresh feed epochs/baselines as required. Old-run frames must be refused by the peer.
- Admit new parents only after the new barrier is committed. Do not silently transfer old active demands or idempotency keys into the new run.

If one gateway cannot attest old-order termination/reset, no new run may assume its funds/inventory free. Operators receive a precise unresolved set; other work and specification authoring are not blocked by that operational fact. Old-run reports can be retained in reconciliation records but cannot post into a new run's account without an explicit authoritative opening adjustment supplied by finance and the new manifest.

## 11. API admission and immutable status

### 11.1 Command admission and idempotency

Reuse CoreCommand/CoreOutcome, ApiContext and project_parent_request; the latter is a pure normalizer, not the idempotency store. API validates 64 KiB body, at most 32 connections, authentication/read-or-trade scope, closed schema and precise string numeric units. It reserves command, outcome and payload credits before enqueue. After enqueue, HTTP disconnect never retracts the command.

The core rechecks run epoch, authenticated client/resource ownership, semantic digest and command preconditions in application order. Idempotency key is (run epoch, client, operation/resource, key). Store canonical original semantic request/header digest, including original If-Match, and committed outcome **atomically** with its mutation/refusal. Matching committed keys return the original result before evaluating current ETag/state/risk. Changed semantics return 409 IDEMPOTENCY_CONFLICT. Client instruction ID is separately unique per client/run; a different key cannot create the same instruction twice.

Maintain 100,000 ordinary active-run mutation keys plus 1,024 reserved safety keys. Never evict keys in the active run. At capacity refuse new ordinary mutations while servicing duplicates and reserved safety controls. Exhausted safety-key capacity still leaves internal stop/cancel management available; an unadmitted external control returns defined overload, never a fictitious successful cancellation. Scope and bound bearer tokens/reply connections without recording secrets.

Submit returns 201 only after parent creation commit. Pause/cancel/definition requests return 202 after their core command/dispatch-request stage is committed, with command ID and status URI. Resume/PATCH return the committed configuration/decision outcome. Queue full before admission returns 503 with retry guidance. Use existing master/API mappings: 400 syntax, 422 unsupported semantics/precision, 412 failed precondition/ETag, 429 rate limit, 409 conflict, 410 expired run/cursor. Missing required If-Match is a stable precondition error. Financial refusal includes its stable code/path. Problem responses follow [RFC 9457](https://www.rfc-editor.org/rfc/rfc9457.html); conditional request semantics follow [RFC 9110](https://www.rfc-editor.org/rfc/rfc9110.html).

Configuration ETag covers only editable configuration representation; fills/jobs/status do not change it. A retry with its original matching idempotency key returns its stored outcome even after the configuration changes. Lost HTTP response requires same key retry or instruction lookup; a client timeout is not a failed execution.

### 11.2 Projection consistency

At each requested snapshot cut the core builds immutable SnapshotProjectionV2: run/epoch/boot/config hashes, applied CoreSeq, last PublicCursor, financial snapshot/revision, ParentProjectionV2 rows, ChildProjectionV2 unresolved rows, grants/jobs/waves, financial reservation summaries, source holds, correction blockers, readiness and artifact quality. Existing SnapshotProjection embeds v1 parent/child types, so introduce the v2 wrapper explicitly; never hide historical/economic fields inside v1 filled.

All rows derive from the same installed root and financial handle. Public batches receive monotone API event sequence in their core commit; cursor and projection agree. Snapshot request returns its cut plus cursor, then events after that cursor reconstruct later public state exactly. Background immutable snapshots can be served for ordinary status with their cut and age; a coherent /v1/snapshot uses an admitted core read command/cut, not a mix of caches.

Projection memory: at most 8 immutable generations and 32 leases; a slow API reader cannot pin unbounded core history. Copy requested rows into API-owned bounded bytes, release the lease, and disconnect/time out slow consumers. Capacity refusal blocks only that read/publication, not financial report application. Preserve core latest snapshot reference and mark freshness explicitly; never show a missing row as no unresolved order.

Retain 10,000 public events and at most 1 MiB pending bytes/subscriber. Events remain ordered; slow SSE subscriber is disconnected with resnapshot indication, not silently conflated lifecycle/fill/correction data. Different-run/expired cursor returns 410 RESNAPSHOT_REQUIRED. SSE heartbeat comments do not advance the cursor. Clients deduplicate repeated events by run-qualified cursor and use Last-Event-ID as specified by the [HTML event-stream standard](https://html.spec.whatwg.org/multipage/server-sent-events.html). Browser bearer authorization uses a fetch-based client where custom headers are needed.

The API exposes lifecycle, cancellation, certainty, historical/economic progress, native leaves, conservative U, correction state, unspent grant age, job reason, source reconciliation and deadline separately. “Cancel requested,” “paused,” “terminal” and “risk released” must not be interchangeable display labels.

## 12. Journals, causality and replay

### 12.1 Proposed format and records

Keep LAB wire v1 and ATJR v1 unchanged. Keep receiver ATJR v2 kind 3 unchanged, including its pending approvals. Proposed **atlas-core-journal/1** uses a new ATJR file version **3**, file kind **4**, with proposed record tags **14 CoreInput**, **15 CoreDecision**, **16 CoreCheckpoint**, and payload schema identities **10, 11, 12**. These numbers are proposed reservations, not released/approved registry facts. It reuses the 92-byte file-header identity shape, checked 40-byte physical envelope overhead, 65,536-byte physical ceiling, CRC32C and contiguous 60,000-byte fragment convention; its version-specific decoder validates its own closed schema and group hash. Maximum logical group is 32 MiB; ordinary per-transition emitted bytes are separately capped at 4 MiB. Old readers must refuse its unsupported version, never reinterpret it.

CoreInput carries full typed input or retained exact bytes with bound content hash, original identities and application timestamps. CoreDecision carries Admission/Commit/outcome/effect sequence, before/after state digests, transaction key, dedup/refusal classification, financial digest/revision and emitted effect references. CoreCheckpoint is an optional optimization at a completed core cut, never a source of automatic live-order resubmission. Producer trace files retain their own OwnerSeq; the core file alone establishes application order. Receiver records embedded/referenced in the core journal preserve exact chosen observations and effect ordering; no second independent replay order is inferred from their producer timestamps.

Required records include:

| Category | Required content |
|---|---|
| Run/binding | Source revision/dirty diff identity, measured binary/build, toolchain, run/boot/epoch, full configuration/catalog/policy/profile hashes, lane/pool limits, clock registry and qualification mode |
| Admission | Input ID/type/version, producer/OwnerSeq, observed first/final byte stamps, applied/effective time, global CoreSeq, service-round/class/cursors when needed for scheduling audit |
| Market | Physical A/B bytes/availability, canonical selection and comparison outcome, complete event/cut, invalidation/restore/recovery lineage, receiver timers and selected trade-volume identities |
| Commands | Authenticated client ID/scope without token, canonical semantic hash/original preconditions, idempotency lookup/outcome, parent config/decision versions |
| Schedule/grants | Fired timer key/generation/scheduled/fired/effective stamps, calendar eligibility, benchmark/forecast version and inputs, entitlement, P/U/G, transfer/return/retry reason |
| Worker | Complete immutable job snapshot/hash, lease/context, Started/Superseded/Released, full selected result, status/universe/coverage/work counts, deadline rejection and ACK |
| Transactions | Pre/post financial and OMS revisions/digests, execution/correction dedup keys, reservation changes, parent contributions, deficits, outbox effects |
| Dispatch | Token/activation/permit identity, scope/generation, attempt/session/incarnation, intended/exact successful byte spans, partial/failure facts, fence requested/ACK/committed and dispositions |
| Private economics | Original sequence and retained complete group/hash, fragmented input associations, native states, postings versus nonposting views, cumulative fees, correction lineage and public fence |
| Projection | Core cut, finance revision, API cursor/event batch and configuration ETag identity |
| End/fault | Queue/pool losses, capture/writer health, late/stale inputs, unresolved commitments, final cuts/writer seal/last verified offset and explicit incompleteness |

Trace DAG edges link command→parent→timer/grant→job→used views→proposal→reservation→child/attempt→private execution/postings/correction→parent progress and public reconciliation. A child may depend on several views and one event may authorize several children. Retain rejected/unsent children and worker results; do not retain only successful paths. No hidden marketlab truth enters decisions. Independent validation datasets may join it later.

Trace timestamps retain local/exchange/virtual classification, boot and clock epoch; unavailable stamps/intervals remain absent with reason. Successful local write is not NIC egress or exchange acknowledgement. Export exact half-open connection stream ranges and packet associations through existing StreamSpan/ByteAssociation semantics. Packet completeness is independent of journal completeness; a clean application drain does not establish full packet capture.

### 12.2 Replay contract

atlas-core-replay opens no sending socket. Inject NullGatewayPort that records/compares would-send, cancel/status/recovery and fence effects; it cannot activate a live transport. Live API mutation admission and worker execution are disabled. Replay consumes recorded commands, private bytes/outcomes, canonical market observations, health/capture changes, exact timer firings and worker results in recorded application order.

Re-run identical reducers, grant arithmetic, proposal revalidation and finance prepare/commit against frozen configuration. Compare every decision classification, ID, CoreSeq, revision, child quantity/state, P/U/G, reservation, corrected postings/fees, outbox intent, public event/cursor and canonical state digest. Optional worker re-execution compares deterministic results/work counts to the recorded result, but the recorded worker-result application remains the decision input. Never use replay wall time, live scheduler timing, present market prices or regenerated random draws.

Timers are replayed as recorded inputs with original arm generation and scheduled/fired/effective stamps; do not poll a host clock for due work. A chosen A/B copy is reproduced/verified from retained bytes and selection record. Recorded work budgets, coverage, truncation and forecast versions are binding inputs. Same config/seeds without application order and worker/timer history is insufficient.

A truncated/corrupt/unsupported journal returns last verified complete logical record/transaction cut and INCOMPLETE status. Never apply a half execution group, half correction or half transaction/checkpoint. A checkpoint includes frozen mappings, active lineage and retained dedup hashes, native/session applied cuts, all live/UNKNOWN/source reservations, P/U/G, job leases, outbox, timer generations and ID counters. Validate its full digest/config identity before installation. No checkpoint grants sending permission. Packet-only reconstruction is explicitly a separate incomplete mode and cannot claim deterministic core replay.

## 13. Shared contract extensions and version discipline

The following concrete extensions are required; none is presently claimed approved. Publish them in a proposed **atlas-core-runtime/1.0.0** closed contract package with explicit imports of the pinned shared package. Where integrating the changed receiver/public projection semantics into the shared package is material, propose **atlas-contracts/4.0.0** rather than silently widening released v1/v2 or treating the receiver's proposed v3 as already approved. Package selection and artifact hashes are explicit in each run. An older consumer refuses unsupported material payloads.

| Contract | Fields/semantics to add | Owner/release requirements |
|---|---|---|
| CoreInputEnvelopeV1 | Existing OwnedEnvelope/LaneDescriptor identity plus input kind, exact retained bytes/hash or typed payload, session/stream association, observation stamps and application/effect context | Shared/core; closed schema, bounded sizes, golden independent consumer |
| CoreApplicationContext / PublicationSequencer | Input identity/admission CoreSeq, monotonically allocated publication/commit CoreSeq and ordered effect ordinal; receiver uses same sequencer for every publication | Core/receiver; material semantic change to MarketGeneration.core_sequence, new binding/capability version and replay compatibility tests |
| OrderedReceiverEffects | Stable order of invalidation/commit/availability/trade effect references and global CoreSeq; complete generation ownership unchanged | Receiver/core; standalone and multiple-owner fixtures |
| JobContextV1 / ResultEnvelopeV1 | Explicit run/boot/config/grant/parent/account/correction/eligibility revisions, snapshot digest, lease/attempt and expiry; no live pointer | Core/planner; both consumers test rejection of omitted/mismatched context |
| FinancialPortV1 | Opaque prepared state, base/new revision, operations and validated contribution/reservation/fence deltas as §7 | Finance/core; independent failure/atomicity and correction fixtures; no second mutable authority |
| GatewayInputV1 / SessionFactV1 | SessionKey, connection incarnation, original report sequence, optional replay original-sequence envelope, exact bytes/hash/stamps, command association; session kind, capabilities hash, limits, applied command/report/account cuts and reason | Gateway/core; LAB v1 bytes unchanged; typed owned adapter with replay namespace tests |
| ActivationEnvelopeV1 / FenceRequestV1 / FenceAckV1 | Existing AuthorizedChild/DispatchToken plus token digest, immutable semantics/version/expiry, per-activation permits; scope/generation and per-connection/attempt send dispositions | Gateway/core; linearization, full/partial/zero/racing-claim fixtures; no representation-only approval |
| SnapshotProjectionV2 / RuntimeStatusV1 | Same-cut v2 parent/child/account data, runtime cut/cursor, immutable reservation/job/wave/readiness summaries, public buffer retention | API/core/finance; explicit versioned HTTP representation and OpenAPI/schema snapshots; preserve old representation or refuse unsupported selection |
| ExternalExecutionFactV1 | Authoritative recovered economic fact outside accepted child bounds, full group/hash/provenance, mapped or unknown ownership, explicit anomaly/deficit; only finance-recovery can adopt it | Finance/shared/core; existing ChildProjectionV2 bounds are not relaxed; external commitments projected separately, never clipped or smuggled into valid-child counters |
| Core journal v1 / ATJR v3 kind 4 | Proposed tags/schema IDs and record/fragment semantics in §12 | Shared/API-data/core; registry reservation, canonical fixtures, exporter/replay and unsupported-version negatives |
| RuntimePolicyV1 | All service quotas, byte/table capacities, retry/expiry/escalation and overload hysteresis, class rotation order, ID producers, execution modes and port versions | Core/config with all consumers; hashed immutable artifact; fail closed on missing fields/policy versions |

Additional retained bounds: 10,000 lifetime parent records; 65,536 compact grant/job history records each; live job/grant count at most 64; 256 active children; up to 64 unresolved waves. Each wave source union is bounded by 12×64 primitive native resources plus one proxy resource (769), at most 49,216 retained holds across 64 parents. At most 128 ordinary risk rows, 32 finite scenario rows and two protected proxy factors per job; every row/vector uses checked types. Reject an unsupported larger universe at admission rather than truncate protection. Idempotency normalized semantics have a separate 64 MiB byte cap inside the startup ledger; byte exhaustion refuses new keys before the 100,000-entry ceiling. These maxima are resource admission limits, not measured throughput.

Snapshot child arrays include active/unresolved child state and bounded summaries; full lifetime history is paginated by stable IDs/cut through /orders and execution queries. No omitted terminal history is presented as absent executions. Snapshot logical serialization cannot exceed the 32 MiB admitted bound; pagination of immutable history does not split the coherent unresolved/account cut.

A financial external fact exceeding Q cannot pass the existing valid-child validator. Quarantine it, stop account dispatch and obtain authoritative recovery; FinancialPort then adopts it through ExternalExecutionFactV1 as actual account exposure with a separate anomalous-commitment projection. The original child’s bounded counters are not falsified. Releasing the original commitment still requires reconciliation against that fact. This is a genuine shared extension, not an assertion that the current correction reducer supports overfills.

No specification title, generator output, consumer probe or green isolated test approves these contracts. Required owner reviews must be recorded with exact source/artifact hashes before capabilities depending on them are promoted. Pending reviews limit deployment/qualification, not writing or testing the proposed contracts.

## 14. Dependency-ordered implementation chunks

Each chunk includes comment/ownership headers, transition fixtures, trace hooks and failure tests alongside functionality. None changes branches, overwrites unrelated work or weakens existing receiver/release gates as a prerequisite.

| Chunk | Deliverable and dependencies | Exit criteria |
|---|---|---|
| **C1 — immediate execution vertical path** | First executable increment: core sequencer/loop, bounded state and journal, ParentSpec immediate admission, one AVAILABLE→IN_PLANNING→COMMITTED grant, a deterministic one-direct-action planner, exact FinancialPort integration using existing accounting economics, atomic reserve/authorize, GatewayPort delivery and complete IOC reports/public-fence reconciliation. One parent and one LAB segment initially; native recovery approval not required for an explicitly separate complete-LAB fixture adapter | A typed submitted parent executes actual risk-checked IOC children against an independent LAB gateway in the port integration harness; identical virtual scenario runs through the same reducers. Partial fills, duplicate fill, terminal remainder and full transaction failure behave exactly as fixtures. No stub ledger, bypass reservation, hard-coded fill or declaration-only exit. Send-disabled replay matches. Network/API readiness remains separately declared |
| **C2 — controls and transmission uncertainty** | C1; orthogonal certainty/cancel fields, activation permits, scoped/global fences, partial/full/zero sends, cancel/status/replay intents, no automatic resubmission | Both cancel/fill orderings, partial send/close, stale fence ACK and stop-latch saturation fixtures pass with retained commitments |
| **C3 — concurrent parents, segments and broker** | C1–C2; full 64/256 tables, component locks, fair per-session queues, account-wide finance, separate broker wallet and DAY commitments; expand planner seam to 12 native actions plus one proxy | Two or more live segment sessions plus broker; independent work progresses during scoped failure; shared origins/inventory/account risk cannot be double-reserved; partial dispatch remains independently risk-safe |
| **C4 — pause/amend/API coherence** | C2–C3; pause/reconcile/PATCH/resume, idempotency, ETags, immutable cut/cursor snapshots and actual HTTP/SSE adapter integration | External client duplicate/lost-response, amend-versus-fill/cancel, slow SSE and snapshot-stream tests pass; no old job authorizes after config change |
| **C5 — scheduled waves and routing seams** | C3–C4; SchedulerPort with immediate/TWAP/static/adaptive release integration, grant liveness/retry, canonical corrected participation, bounded catch-up; consume future implied/allocation worker results | Required cumulative arithmetic and no-look-ahead tests pass; broker DAY commitments cross bins; live grants cannot suppress retries; multiple parents share fair worker without exceeding P+U+G. Detailed optimization/forecast algorithms supplied by their workstreams, with the same core gates |
| **C6 — corrections, disconnect and restart completion** | C2–C5; full retained lineage, atomic correction/refund-policy handling, replay gaps/snapshot reconciliation, clean shutdown/drain and crash stop-and-reconcile barrier | Association/group permutations, duplicate-after-recovery, terminal bust, missing mappings and every restart boundary fixture pass; no restored outbox sends automatically |
| **C7 — native receiver and evidence integration** | C3/C6 plus actual receiver/shared recovery approvals; unified publication sequencing, invalidation/trades, source fences/snapshots, capture health and artifact seal/export | Multiple native owners never reuse CoreSeq; native gap/freshness/recovery and private-before-public fixtures pass. Full engine readiness remains false until applicable binary-specific gates pass |
| **C8 — qualification and bounds** | All chunks and actual other-workstream implementations | Independent oracles, pinned debug/release/ASan/UBSan and native Linux TSan, fuzz/fault suites, actual HTTP+multi-segment+broker combined run, deterministic replay and resource/latency evidence; GCP captured qualification only with real deployment/capture gates |

C1 deliberately delivers execution, not only interfaces. Its narrower active fixture envelope does not remove the final concurrent-parent, broker, amendment, segment or schedule requirements. Runtime tables and APIs use final identity/transaction semantics from C1 so later chunks do not invent an incompatible direct-order shortcut.

## 15. Independent transition fixtures

Maintain hand-authored JSON fixture streams under scenarios/core-oms/ with pinned schema/config/catalog and literal expected steps. Each fixture states initial account/parent/native state, exact ordered inputs, required CoreSeq/effect ordering, expected P/U/G, child lifecycle/cancel/certainty, financial revision/positions/cash/fees, source holds, output intents, public cut/cursor and final digest. Expected transitions are authored independently, not produced by the C++ reducer being tested.

Python Fraction/reference tables implement conservation and simple transition oracles without calling production code, sharing its branching code or importing marketlab matcher logic. Use literal checked byte vectors for wire facts; codec round trips alone are insufficient. Compare intermediate cuts, not only final totals.

### 15.1 Literal progress/grant fixture G-01

Use an exact native progress of 1 per contract, parent T=10 and maximum_wave=6; zero starting holdings. Risk rows allow all specified fills. Execution fees are explicit literals, not assumed real fees.

| Step | Input | P | U | G | Required outcome |
|---|---|---:|---:|---:|---|
| 0 | Admit immediate parent | 0 | 0 | 0 | ACTIVE; no child |
| 1 | Release grant amount 6 | 0 | 0 | 6 | AVAILABLE |
| 2 | Queue/start matching job | 0 | 0 | 6 | IN_PLANNING; no financial reserve yet |
| 3 | Valid proposal selects 4; atomic commit | 0 | 4 | 0 | Grant COMMITTED, consumed=4, returned=2; child authorized and reserved |
| 4 | Original partial fill 2 | 2 | 2 | 0 | Exactly two economic units, fees once |
| 5 | Identical fill under new report sequence | 2 | 2 | 0 | No revision/posting/progress/fee increment |
| 6 | Cancel requested and pending | 2 | 2 | 0 | No release |
| 7 | Definitive cancel with complete cumulative 2 | 2 | 0 | 0 | Child terminal; financial unfilled 2 released; public source hold retained |
| 8 | Private resolved, public fence not reached | 2 | 0 | 0 | Wave pending; no next wave |
| 9 | Required publication fence covered | 2 | 0 | 0 | Wave reconciled; source holds released |
| 10 | Current immediate entitlement, fresh grant 6 | 2 | 0 | 6 | New GrantId; old grant consumed/returned remains 4/2 |

Do not run step 10 if the parent itself was explicitly cancelled; steps 6–7 may be a child/wave repricing cancellation. A separate fixture makes step 6 a parent cancel and asserts terminal residual 8 after step 9, with no step-10 grant.

### 15.2 Required race/accounting fixtures

| Fixture | Independent inputs and assertions |
|---|---|
| D-01 duplicate execution | Deliver the same group twice at one sequence, then as a new report sequence, then in replay after recovery. One posting/progress/fee effect; conflicting same execution hash freezes without another posting |
| R-01 cancel versus fill | Q=5, initial original fill 2. Order A: parent cancel → fill 1 → terminal cancelled cumulative 3. Order B: fill 1 → cancel → same terminal. Both end P=3/U=0, retained fees once and residual 2 after public reconciliation; command-event histories differ as recorded |
| R-02 fill wins cancellation | Q=5, fill all 5 while cancel pending, cancel too-late/rejected. End FILLED, U=0 after complete groups; never claim cancellation prevented the fill |
| R-03 terminal before economic fragments | Terminal cumulative=4 arrives with H=3; no release/terminal publication until missing group's validated completion. Duplicate/late ack cannot regress state |
| X-01 ambiguous transmission | Q=5, valid encoded fixture frame length L>40; successful range [0,40), disconnect. U=5, no automatic NewOrder retry. Status “not found” without complete command cut changes nothing. Only authoritative recovery absence plus fence permits new demand |
| X-02 partial multi-session dispatch | Native child full frame, broker partial frame, third native child unclaimed. Revoke third without release of first two; finance retains independent risk; exact per-connection ACK dispositions are required |
| J-01 stale jobs | Repeat result after parent cancel, PATCH, grant return/reissue, correction generation, deadline equality, new boot, profile/catalog/lineage and mismatched lease. Zero authorizations and one grant disposition in every case |
| J-02 newer book revalidation | Same job, newer compatible capacity/price passes exact checks; invalid lineage, less capacity, price guard violation or analytical-only action rejects. Equality of view version is not mandatory |
| G-02 grant liveness | No-feasible result returns IN_PLANNING→AVAILABLE; old grant blocks new formula release but 1/2/4/8/16 ms then 100 ms timer retries still occur. Repeated timers/superseded results never double-return or consume |
| F-01 reserve failure | Inject finance prepare failure before authorization. No child, reserve, grant consumption, component lock or activation; grant available/returned exactly once |
| F-02 report transaction failure | Valid fill received, finance apply injected failure after preparing OMS but before root install. Previous P/U/grant/positions/fees stay coherent; raw input retained, applied-report cursor not advanced, account fenced. Recovery/retry posts exactly once |
| F-03 partial-fill risk | Independently sent +5 and −5 vectors with account upper risk 4. Net zero final exposure does not make the wave safe: support bound is 5, so reject; a native atomic licensed vector is a separate fixture |
| F-04 wallet/inventory isolation | Ample futures cash cannot fund broker shortage. Two close/sell parents cannot both reserve the same held units; no substitute satisfies CLOSE_INSTRUMENT |
| C-01 futures price correction | Five contracts at 70, fees 5 USD, no futures settlements; replacement 70.01. Positions/progress stay 5, entry notional changes by 50 USD, fixed-mark valuation at 70 worsens by 50, settlement cash delta 0, fees remain 5; no second fill |
| C-02 bust/lineage | Bust the five-contract execution: H=5, E/P=0, terminal native leaves/U=0; original charged fee retained, residual=5, terminal FILLED changes to FAILED_WITH_RESIDUAL. No automatic replacement order |
| C-03 counterpart ordering | Association-first, replacement-first, split fragments and duplicates of each; only complete pair changes economics once. Stale-head/conflicting-ID corrections cannot roll back a newer head |
| B-01 broker cumulative fee | Buy 10 shares at limit 25 USD, step .001, fill 1 then 1 then 8 shares. Under the master fee policy cumulative charges are .01, .01, .05 USD; increments .01, 0, .04. Broker cash debit totals 250.05. Nominal progress .0003/share totals .003 exactly; commitments survive schedule bins |
| L-01 public depletion | Private fills precede public book changes. No re-use of selected source envelope until every configured stream cut covers the fence; absent/opaque origins require whole-component rebase |
| A-01 amendment | PAUSE_REQUESTED with one UNKNOWN child refuses PATCH. After native/public/fence reconciliation, PATCH target below confirmed progress or below spent limit refuses atomically; valid PATCH increments config ETag and explicit resume creates fresh grants/children |
| A-02 idempotency | Concurrent identical keys/lost response/old If-Match return the original outcome; changed body/header conflicts; no extra parent/reservation. Full key/byte table refuses new ordinary keys without evicting old ones |
| S-01 shutdown | Stop while worker holds a snapshot, a frame is partial and a broker child is working. No new activations, all leases/cursors accounted; drained success only if every required cut resolves; 10 s timeout exposes unresolved state and failed seal |
| S-02 crash/restart | Crash before/after authorization, before first byte, mid-frame, after full send but before outcome enqueue, after fill but before journal write, and during correction. New boot never sends old intents; new run barrier requires authoritative old-order resolution and account reconciliation |

B-01 uses exact share/step conversions; no implicit mixing of shares and step counts. C-01's literal margin/gross values must be supplied by its pinned instrument economics; entry notional must not be used as reference gross or cash. Reuse existing correction fixture economics only when the exact catalog/policies match.

## 16. Acceptance and failure-injection matrix

Every required transition row must have a positive path, duplicate/no-op path and invalid/stale path. Enumerate all input permutations compatible with each per-session sequence domain; vary API/control/report ties independently rather than assuming a universal exchange race order.

| Area | Required acceptance tests |
|---|---|
| Sequence/owner | Interleaved two receiver owners, two reports, API, worker and due timers produce one unique global CoreSeq stream; multi-event datagram commits remain contiguous; receiver invalidation precedes use; debug owner checks reject a second SPSC producer |
| Parent/child states | All §4–§5 rows, IOC unfilled/partial/full, DAY expired, new-order/cancel/status rejects, fill-before-ack, terminal completeness, correction of cancelled/terminal parent, tolerated residual reason and exact deadline equality |
| Grant/job | G-01/G-02, partial proposal, retry/park/wake, returned/committed duplicate, worker Started after Result, death/stall/release acknowledgement, context mismatch and all stale versions; no pool reuse under an active lease |
| Queue/pool fairness | Fill each ordinary/safety lane and every byte partition; try_lock contention versus exhaustion, failed ownership transfer, stale handle, slow writer/API/worker. Stop latch remains observable; private reports continue while derived work degrades; ready classes advance within configured work rounds |
| Accounting atomicity | Fail each prepare/validation/allocation/output boundary; no half parent/ledger/reserve/grant state. Actual validated debt/overfill is visible via anomaly/recovery, never clipped; deficit prevents new dispatch |
| Economics/corrections | Duplicate originals/corrections after reconnect/replay, fragmented incomplete groups, native summary plus allocated legs, retained fees, futures empty settlement vector, broker cumulative fees, exact rational progress; incompatible policy/hash/history fails closed |
| Dispatch/control | Inject zero/partial/full/error writes, callback after close, claim-versus-revoke race, stale/partial fence ACK, wrong segment/session, old permit after amend, independent simultaneous sends and missing ACK. No control/new-order byte interleaving |
| Recovery | Missing reports, reordered ReplayBatch originals, replay capacity miss, conflicting duplicate, wrong run/session epoch, reused ports/new incarnation, missing frozen mappings, unknown accepted orders, authoritative absence and account snapshot replacement without double posting |
| Scheduling | Immediate, TWAP 27 example, static VWAP 27 example, multiple parents, 60 bins, zero eligible horizon rejection, halted windows, missed timer coalescing, hard observed participation and corrected volume; no future-volume look-ahead |
| Broker/multiple segments | Concurrent energy/equity plus broker DAY across bins; rates/FX identities remain independent; one segment fails while unrelated component progresses; shared financial authority sees all commitments |
| API/projections | Actual external HTTP/SSE client: duplicate concurrent submit, lost response, malformed precision, stale ETag, amend/fill/cancel, authentication, overload, expired cursor and slow subscriber. Snapshot + later events equals the later same-cut projection |
| Journal/replay | Same inputs yield identical decisions/IDs/projections/digests with sending disabled; record timer/result/transport changes and chosen copies. Every truncated fragment/transaction boundary, unsupported version and corrupted hash reports incomplete at last verified cut |
| Shutdown/evidence | Kill core/worker/reactor/market/writer/collector at specified boundaries; /dev/full-like write/flush/close injection; spool exhaustion, missing seal ACK, capture heartbeat failure and offline gap classification. No false successful seal or packet completeness |

Register meaningful CTest suites (proposed core-oms-transitions, core-grants-jobs, core-financial-atomicity, core-dispatch-fences, core-recovery-replay, core-api-live and core-multi-segment-live). Preserve existing shared/receiver tests. Use pinned linux-debug, linux-release and linux-asan-ubsan; run native Linux x86-64 linux-tsan for ownership/queue/permit changes. An unsupported/emulated sanitizer startup is UNVERIFIED, not a pass. Fuzz bounded core envelopes, group/correction assemblies, recovery joins and journal decoders, with retained regression seeds. Do not build self-confirming tests that copy reducer code.

Qualification reports include source/dirty/binary/build/config hashes, exact commands, pass/fail/timeouts/repeats and all skipped cases. Measure open-loop aggregate 10,000 packet observations/s for 30 minutes, 100,000/s 60-second bursts and a sweep to saturation with admitted recipe/parent/message fan-out. Report queueing, grant age, worker work/coverage, private backlog, fairness delay, first/last child latency, unresolved duration, all-partial risk and artifact loss. Master p99 targets (250 µs direct commit, 1 ms implied publication, 5 ms grant-ready-to-send-call) remain targets; this specification supplies no attained result.

The combined completion scenario uses an actual external client, simultaneous energy/equity sessions and broker, multiple scheduled waves, at least one shared/deeper/substitution result through the planner seam, a pause/amend/resume interaction, a partial-fill/cancel race and an asynchronous fault. Each child’s authorization, financial postings, source reconciliation and observed bytes must be explainable. Additional options/rates/FX/26-leg fixtures use the same OMS/financial ports; no separate special-case ledger is permitted.

## 17. Final dependency and hazard review

This review is of the proposed design, not a qualification verdict.

| Hazard reviewed | Required design closure and remaining verification |
|---|---|
| Circular dependencies | Composition calls pure ports; finance does not call OMS or own a second event loop; gateway/API do not include CoreState; receiver publications request the one core sequencer; marketlab remains independent. Build/header tests must enforce these edges |
| Double financial posting | Original execution/version/hash and correction semantic lineage dedup live in one financial authority; report counters/status/summary/nonposting views cannot post. Snapshot recovery replaces at a cut instead of adding balances; fixture D-01 and C-01–03 verify |
| Duplicate parent progress | Progress is aggregated from one finance-validated contribution set through frozen mappings; native cumulative counters are historical corroboration. Corrections change economic contribution once, not native leaves |
| Premature reservation release | Cancel request, timeout, frame submission, disconnect and parent deadline release nothing by themselves. Zero-byte withdrawal, complete native terminal facts and public source reconciliation are distinct proofs; missing groups/fences remain held |
| Unsafe resubmission | Partial/full/ambiguous transmissions retain UNKNOWN; no automatic NewOrder retry across disconnect/crash. Complete command/replay absence or stop/reset barrier is required before fresh demand; fresh IDs alone are insufficient |
| Stale/oversubscribed authority | Grant transfer is atomic with reserve/child authorization; stale result context and permit are rejected; one wave per parent/component plus account-wide support bounds prevent independent overcommit |
| Half-applied financial failure | Prepare immutable next finance and OMS state, then one nonthrowing root install. Failure before install retains input/old holds; failure after install retries only output, never postings |
| Missing terminal/correction transitions | Explicit tables cover fill-before-ack, pending terminal groups, cancel rejects, late fills, association/group permutations, terminal bust, explicit-resume pause, writer/drain failure and new-boot fencing; tests must exercise every row |
| Receiver order/recovery mismatch | Verified local-sequence behavior requires the proposed global publication allocator/ordered-effects contract. Pending native recovery approvals and incomplete verification stay visible; no readiness is inferred |
| Resource deadlock/starvation | Reserved safety lanes/bytes, independent latches, result/lease ACKs, ordinary-class quotas and bounded continuations preserve service; byte/key/history caps refuse new work without evicting dedup or abandoning commitments |

The unresolved external items are named release reviews, receiver/native acceptance checks and future workstream implementations against these ports. Ordinary runtime choices—ownership, ordering, transaction boundary, grant/job lifecycle, cancellation model, overload/retry policies and stop-and-reconcile restart—are selected here and require no unspecified “coordinate later” design decision.

### Primary technical references

References were consulted for narrow technical behavior; all LAB capacities, deadlines, fairness quotas and APIs above are selected AtlasRoute policies, not guarantees from these sources.

- [Boost 1.86 SPSC queue reference](https://www.boost.org/doc/libs/1_86_0/doc/html/doxygen/classboost_1_1lockfree_1_1spsc__queue.html): single-writer/single-reader queue contract. The repository wrapper and mutex-protected OwnedPool have their own limitations; no blanket wait-free claim is made for the runtime.
- [Boost 1.86 async_write](https://www.boost.org/doc/libs/1_86_0/doc/html/boost_asio/reference/async_write/overload1.html): asynchronous write ownership and serialized stream operations.
- [FIX Trading Community, Order State Changes, EP284](https://www.fixtrading.org/wp-content/uploads/download-manager-files/FIX-Latest-as-of-EP284-Order-State-Changes.pdf): authoritative examples of pending cancel, partial fills and correction races. Used to check state distinctions; AtlasRoute uses LAB wire, not an asserted FIX/iLink implementation.
- [Linux man-pages, send(2)](https://man7.org/linux/man-pages/man2/send.2.html): distinguishes local send results from delivery evidence.
- [RFC 9110](https://www.rfc-editor.org/rfc/rfc9110.html), [RFC 9457](https://www.rfc-editor.org/rfc/rfc9457.html) and [HTML Server-Sent Events](https://html.spec.whatwg.org/multipage/server-sent-events.html): conditional HTTP operations, structured errors and resumable event framing.
