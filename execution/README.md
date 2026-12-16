# execution/ — core runtime and OMS

Implements the single-owner core runtime of `docs/specs/core-oms.md`: authoritative
application ordering, the transactional state model, parent/child lifecycles,
execution uncertainty, grants and planning jobs, the proposal gate, dispatch fences
and permits, cancellation races, shutdown, restart barrier, a proposed core journal and
send-disabled deterministic replay.

The module **consumes** two interfaces and owns neither authority behind them:

* `FinancialPort` (`financial_port.hpp`) — the single financial authority (ledger and
  risk workstream). The core never computes positions, cash, fees or risk. It stages
  finance operations and installs the prepared handle only inside its own atomic root
  swap.
* `GatewayPort` (`gateway_port.hpp`) — the order-gateway client workstream. The core
  hands committed activations, controls and fences to the port. It opens no socket.

## Library and targets

| Target | Contents |
|---|---|
| `atlas_core_runtime` (`atlas::core_runtime`) | Every source under `src/`. Links `atlas::execution` (finance-owned correction/recovery contracts) and `atlas::config`. |
| `atlas_core_runtime_header_checks` | Compiles each public header alone as its own translation unit. |
| `core-oms-transitions` | Admission, idempotency, pause/cancel/resume/amend with ETag, deadline equality, R-03, G-01 literal table, R-01 both orderings, public-depletion hold. |
| `core-grants-jobs` | TWAP 27 → [6,13,20,27]; static VWAP {1,3,5,4} → releases [2,6,10,9]. No look-ahead, conservation, stale/duplicate/conflicting results, gate refusals, retry ladder 1/2/4/8/16 ms then 100 ms park and wake, job deadline and lease handover, fair sharing between parents, service-round fairness. |
| `core-financial-atomicity` | F-02 report failure with a separate fault commit and a single re-post, D-01 duplicates, conflicting report numbers, correction pause and explicit resume, C-02 bust after FILLED, external overfill as a deficit, F-01 reserve refusal. |
| `core-dispatch-fences` | Threaded permit claim/revoke race, withdrawal of undelivered activations, fence ACK rules (stale, incomplete, unclaimed, claimed), transport certainty, disconnect and reconnect replay, cancel/fill race. |
| `core-cow-sources-bounds` | Copy-on-write isolation of parent/child/session rows across snapshots and abandoned/refused transactions; whole-wave source admission (shared last lot, valid shared combination, existing holds, int64 overflow, mixed domains, opaque-mode exclusions); bounded decision window with draining and full-journal replay; `ReserveWave` tif/remaining grants; revisioned/provisional transport outcomes; finance `ApplyTransport` latch; finance-fenced parents. |
| `core-receiver-bridge` | Receiver output → `MarketUpdate`: valid-commit cuts only, withdrawal scope expansion, no-op outputs, and the translated update driving the core reducer. |
| `atlas_core_receiver_bridge` | `bridge/`: pure translation of a committed `market_data::OwnerRuntime` output into the core `MarketUpdate` input. Links `atlas::market_data`; the core runtime itself does not. |
| `core-recovery-replay` | Journal round trip, deterministic replay, divergence detection, truncation, corruption and unsupported version, fragmented records, report gap and window bound, ReplayBatch by original numbers, restart barrier, shutdown/drain/seal and drain timeout, journal loss, snapshot coherence against the v2 validators. |

Every suite carries the CTest labels `core;isolated` (`ctest -L isolated`) and uses
`tests/execution/harness.hpp`:

* `FakeFinance` — copy-on-prepare finance double with injected refusals.
* `RecordingGateway` — gateway double with a configurable lane result.

**Passing suites prove core behavior against the interfaces. They do not prove
integrated ledger, risk or gateway behavior.**

Build and run with the pinned toolchain, parallelism at most 2:

```
cmake -S . -B build/core-oms-debug -G Ninja -DCMAKE_TOOLCHAIN_FILE=cmake/linux-toolchain.cmake -DCMAKE_BUILD_TYPE=Debug
cmake --build build/core-oms-debug -j2 --target core-oms-transitions-tests core-grants-jobs-tests \
  core-financial-atomicity-tests core-dispatch-fences-tests core-recovery-replay-tests \
  core-cow-sources-bounds-tests core-receiver-bridge-tests
(cd build/core-oms-debug && ctest -j2 -L isolated)
```

## Architecture

### Sequencing — `CoreRuntime::apply`

1. Allocate the Admission CoreSeq `a`. Effective time is `max(previous, admitted)`.
2. Journal the input.
3. Stage the input in a `CoreTransaction`.
4. Run the reducer, then derived maintenance (parent refresh, grant release, job
   dispatch), then the conservation check.
5. Install with one `noexcept` root swap at Commit CoreSeq `a+1`.
6. Journal the decision, then deliver the committed effects.

If staging refuses:

* Command refusals still commit their idempotency entry and outcome.
* Report, transport and fence-ACK refusals install nothing. Instead they commit a
  separate ordered fault: account fence, quarantine, applied-report cursor held,
  replay requested.

Live delivery results are journaled `OutboxReceipt` continuation inputs. They are
applied before any other input, so replay reproduces them instead of re-deriving them.

### State — `core_state.hpp`

Published tables hold `shared_ptr<const Row>`. On first mutation within a transaction
a row is copied into a fresh, genuinely non-const allocation owned by the
transaction's staging table (`shared_ptr<Row>`). The staged root aliases it read-only,
and `commit()` drops every mutable owner. No object created const is ever modified,
and staging uses no `const_cast`. Older roots keep their own row pointers (snapshot
isolation), untouched rows stay shared, and an abandoned transaction leaves nothing
behind. The finance handle is a root field, so OMS, progress and financial state
always change together.

### Bounded retention

* **Decisions.** `CoreRuntime::decisions()` is a window of at most
  `RuntimePolicyV1::decision_retention` entries (default 4096).
  * When it is full, the oldest decision is evicted and counted in
    `decisions_evicted()`.
  * `take_decisions()` drains the window explicitly.
  * The journal, written before the window, keeps every decision and is what replay
    compares against. Admission never blocks on an undrained window, and `0` keeps
    nothing in memory.
* **Host queues.** The `take_jobs()`, `take_supersessions()` and `take_outcomes()`
  queues are still drained by the host. Jobs and supersessions are bounded by the
  single worker lease. API outcomes have no cap, so a host that never drains them
  grows them (see INTEGRATION.md §4).

### Whole-wave source admission

The proposal gate sums each primitive resource's consumption over **all** selected
actions, plus existing unreconciled holds, using checked int64 arithmetic. It compares
that sum with the conservative capacity implied by the current views: the maximum of
`lots_per_bundle × maximum_bundles` over the current views consuming that resource.
The gate also refuses:

* mixed native domains on one resource;
* an opaque-origin action sharing its component or resources;
* a resource held by an opaque component.

Any refusal rejects the whole proposal before finance preparation.

### Children

Lifecycle, cancellation and certainty are orthogonal fields.

* `U = Q − H` while anything may still fill, or while native cumulative history exceeds
  the validated economic history.
* `U` reaches zero only with complete terminal facts (terminal-before-groups holds the
  commitment).
* An activation is retired on its first authoritative report or on terminal proof, which
  frees its permit slot.

### Waves

A wave's private terminal state never proves public depletion. A wave that executed
reconciles only when committed public `ChannelCut`s cover every required
publication-fence cut (`contracts::covers`).

### Permits

`ActivationPermitTable` keeps one atomic word per slot: generation and state
(ENABLED / CLAIMED / REVOKED / RETIRED). Claim and revoke are single CAS operations, so
they linearize.

* An activation still in the committed outbox never left the core. A fence withdraws it
  immediately with proof of zero bytes.
* A delivered activation is revoked when its fence is delivered. It is resolved only by
  an exact `FenceAckV1` covering every affected activation. A missing or stale ACK never
  means fenced.

### Journal — `core_journal.hpp`

Proposed **atlas-core-journal/1**: ATJR file version 6, kind 4, tags 14/15 (16
reserved), schemas 13 (input) / 11 (decision). These numbers are proposed, **not
registered**. Version 3 / input schema 10 journals predate the composed-chain candidate
fields; version 4 and 5 journals carry decision digests of state digest layouts 2 and 3.
All are refused with `UNSUPPORTED_VERSION` (an older journal would otherwise replay as
a false digest divergence).

* Header: the same 92-byte shape as ATJR.
* Records: 40-byte record envelope, 65,536-byte physical ceiling, CRC32C.
* Large records: 60,000-byte fragments under tag 10, with a whole-body SHA-256.

Payloads use the private canonical archive in `src/archive*.hpp`: explicit
little-endian encoding, strict bounds, reduced rationals and closed variants. The
reader returns only whole verified records and reports INCOMPLETE at the last verified
cut.

## Integration contracts

See [INTEGRATION.md](INTEGRATION.md) for the finance, gateway and receiver seams
compared with the sibling implementations, the core-owned seam corrections made in
review, and the exact adapter obligations. In short:

* **Finance.** `financial_port.hpp` is the canonical core-owned seam. The merged
  `LedgerFinancialPort` implements it and the engine host composes it with this runtime.
* **Gateway.** Per-activation permits compose with the gateway's `DispatchGate` only
  if both CASes must succeed. The merged adapter (`core_port`,
  `integration/core_gateway_port.hpp`) maps the core's resume control to
  `authorize_resume`.
* **Receiver.** Cuts and withdrawals are bridged; candidate views come from the ticker
  plant through the engine host. Unified CoreSeq is not done.
* **Path layout.** The gateway plans `execution/order_gateway/` inside this directory.
  This module builds `src/`, `include/` and `bridge/` only, so the paths do not
  collide, but the owners still need to agree on the layout.

## Not implemented here (dependencies)

| Area | Status |
|---|---|
| Production ledger/risk | Owned by the ledger workstream behind `FinancialPort`. `FinancialPort::recover` (gateway account recovery join) is not yet driven by a core reducer: the core emits `account_recovery` control intents and fences the account. |
| Receiver integration (C7) | Partial. `atlas_core_receiver_bridge` translates committed receiver output (cuts, withdrawals) and the engine host embeds `OwnerRuntime`. Still missing: the PublicationSequencer API change and an ordered publication list (receiver owner). |
| Account-recovery reducer | Absent. Nothing consumes a recovery candidate, and `FinancialPort::recover` is never called. |
| Production adapters | Finance (`LedgerFinancialPort`) and gateway (`core_port`) are merged and composed by `engine/`. |
| HTTP/SSE API adapter | Commands enter as typed `ApiCommandInput`. Outcomes leave as `ApiOutcomeEffect`. |
| Adaptive VWAP | Refused with `ADAPTIVE_VWAP_REQUIRES_SCHEDULING_WORKSTREAM`. |
| Threaded engine host and executables | `atlas-engine` is built by `engine/`. `atlas-core-replay` is not built. |
| Hand-authored JSON fixtures under `scenarios/core-oms/` and the Python oracle | Not written. G-01/R-01 are encoded as literal expectations in C++ instead. |
