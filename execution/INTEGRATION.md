# Core integration contracts and adapter obligations

This file covers the finance, gateway and receiver seams of the core runtime. The
ledger adapter (`core/src/execution/ledger_financial_port.cpp`), the gateway client and
adapter (`execution/order_gateway/`), the ticker plant (`implied/`) and the receiver
(`market_data/`) are all merged in this tree.

* Every core suite labelled `isolated` still runs against `FakeFinance` and
  `RecordingGateway`, which are test doubles, not adapters.
* `order-gateway-core-integration` drives this runtime through the real gateway Client
  and adapter over loopback to a scripted peer, with `FakeFinance` (§2.7, §2.8).
* The engine host (`engine/`, `atlas-engine`) composes this runtime with the REAL
  `LedgerFinancialPort`, the real gateway Client, the embedded receiver, the receiver
  bridge and the ticker plant (§4, §5). Its live evidence is produced by
  `scenarios/engine-demo/run_demo.py` against `atlas-marketlab`; the suites here prove
  only the reducer rules.

## 1. Financial seam

**The canonical seam is core-owned:** `execution/include/atlas/execution/financial_port.hpp`.

### 1.1 Name collision: being resolved on the ledger side, unverified

When first inspected, the ledger worktree defined its own concrete `FinanceState`,
`FinanceStateHandle`, `FinancialPort` and `FinancialTxnKey`, plus `FinanceOperation`
and its operation structs, `FinancialContext`, `FinancialDelta` and `PreparedFinance`,
all in `atlas::execution`. That made the two headers impossible to use in one
translation unit and an ODR violation to link.

During this review the ledger workstream changed course:

* it moved its engine into `atlas::execution::ledger` (`LedgerState`, `LedgerEngine`,
  `PreparedLedger`, ...);
* it began `ledger_financial_port.hpp/.cpp`, a `LedgerFinancialPort` /
  `LedgerFinanceState` that derives from **this** header and already consumes the
  corrections in §1.2.

That adapter is now merged (`atlas_ledger_financial_port`, tested by
`ledger-financial-port`) and composed with `CoreRuntime` by the engine host. The table
in §1.3 records the obligations as first inspected; the "Ledger at first inspection"
column is historical and the merged adapter wraps those differences.

### 1.2 Core-owned corrections made in this review

| Change | Reason (ledger behaviour) |
|---|---|
| `FinanceState::dispatch_generation()` (pure virtual) | The ledger keeps a correction-driven `dispatch_generation`. Its `WithdrawNeverSent` and `ReconcileCorrection` refuse unless `acknowledged_generation` equals it. The core previously sent its own fence generation, a different counter. |
| `WithdrawNeverSent.{attempt, evidence_kind, acknowledged_generation}` | The ledger requires the attempt and its transport evidence. Both are absent for a permit revoked before any claim, where no attempt ever existed. |
| `ReconcileCorrection.acknowledged_generation` now carries the finance generation | It is sent only when `terminal_guards` holds and there is no account fence, i.e. no commitment of the parent can still start. |
| `ChildCommitment.tif` | The ledger validates TIF against the catalog and keeps DAY/broker commitments. |
| `ReserveWave.unspent_grants_after` | The ledger adds the remaining grant authority to the parent envelope. The core computes it exactly from the planned grant. |
| `scope` on `ApplyOriginalGroup` / `ApplyCorrection` / `ApplyNativeState` | The ledger partitions by wallet. The core sends the child's frozen wallet. |
| New op `ApplyTransport{child, attempt, kind}` | The ledger latches send uncertainty. The core prepares it in the same commit as every **final** possibly-sent transport fact. |
| `FinancialDelta.fenced_parents` | The ledger reports parents whose uncommitted grants the core must revoke. Core maintenance now supersedes their job, returns their grant and marks them deficient in the same commit. |
| `RuntimePolicyV1.fence_ack_timeout_ns = 2.5 s` | See §2. |

### 1.3 Adapter obligations

These obligations fall on the finance adapter or ledger after the collision is removed:

| Core seam | Ledger at first inspection | Obligation |
|---|---|---|
| `prepare(base, key, expected, ops, ctx)`: virtual, ops as a span | Static, ops as a vector | Wrap it. Unwrap the core handle to the ledger handle and re-wrap `next`. |
| `FinancialTxnKey.input` is a 16-byte `CommandId`; `kind` is an enum | `input_id` is `u64`; `operation` is a string | Widen the ledger key, or bind the full id into `semantic_digest`. Never truncate the id silently. |
| `FinanceState::digest()` of the complete state | No state digest. `PreparedFinance::digest` covers only the key and delta. | The ledger adds a canonical state digest. Alternatively the wrapper chains `H(base digest ‖ prepared digest)`, which is deterministic for replay but is not a content digest. |
| `BindChildMapping` + `ReserveWave{children: ChildCommitment}` | Mapping folded into `ReserveWave{children: ChildIntent}` | Merge per child: `semantics` → `accepted_semantics`, `quantity` → `quantity`. Refuse if the two disagree. |
| `ReserveWave.maximum_progress` | Derived by the ledger | Cross-check. A mismatch is a refusal. |
| `ApplyNativeState` (typed native facts) | `ApplyPrivateFrame` (raw frame; the ledger re-decodes) | Core-oms makes the core the only report decoder. **The ledger must accept typed native state**, or the core must start forwarding frames. This is an unresolved spec decision. |
| `ApplyCorrection` with replacement sent as a separate `ApplyOriginalGroup` | `ApplyCorrection{association, optional replacement}` | Pair them inside one prepare, or the ledger classifies a replacement against its pending association. The core already sends them in report order. |
| `AmendParentMapping` | Absent | The ledger needs an amend operation (target/limits, new config version). Until then the adapter must refuse it, so amend of a PAUSED parent is unavailable. |
| `WithdrawNeverSent` without attempt (revoked-unclaimed permit) | Requires a valid attempt | The ledger must accept an attempt-less withdrawal whose evidence is `REVOKED_UNCLAIMED` / `FENCED_BEFORE_DELIVERY`. |
| `delta.duplicate` (all ops already applied; revision unchanged) | Per-op `OperationOutcome::duplicate_noop`; revision advances only if financially changed | Map "every op `duplicate_noop`" → `duplicate`. The core refuses a duplicate that advances the revision (`FINANCE_DUPLICATE_REVISION`). |
| `delta.quarantined` / `delta.account_fence` / `delta.deficits` / `delta.quarantine_code` | `OperationOutcome::quarantined` (+ `OperationResult::code`), `freeze_reasons`, `deficits` | Map them directly. `quarantine_code` is exactly one code: the first quarantined operation's code in operation order, else `REPLACEMENT_BEFORE_ASSOCIATION` for a replacement retained ahead of its association, else empty (T10q-1). |
| `delta.children` / `delta.parents` (absolute economics, progress, fees) | `ChildDelta` (posted/remaining) and `ParentDelta` | Derive per-child progress and fees from `FinancialPort::snapshot(next)`, or the ledger adds them to its delta. |
| `recover(base, ValidatedFinancialRecovery)` | Absent | Both sides lack it: see §4. |
| `snapshot(base)` → `AccountRiskSnapshot` | `account_snapshot(base)` | Direct mapping. |

## 2. Gateway seam

The core keeps the per-activation permits that core-oms §9.2 selects. The gateway
client implements a cell-wide `DispatchGate` (view revision plus claim bit, with
parent slots carrying `parent_version` / `reservation` / `dispatch_fence_generation`).
The two compose safely only as follows. The adapter (`core_port` and
`integration/core_gateway_port.hpp`) is the reactor-side owner.

### 2.1 Start claim: both CASes must succeed

1. The reactor calls `DispatchGate::claim(token)`.
2. Immediately before the first byte, it calls `PermitTable::claim(permit, digest)`.
3. If the permit claim fails, the reactor releases the gate claim and emits an unsent
   (`dispatch_revoked`) outcome. The core sees this as `REJECTED_BEFORE_SEND`.

A claimed permit is always reported as possibly started. Either CAS losing to a
revocation prevents the start, so the composition is strictly safer than either model
alone.

### 2.2 Revocation

The core revokes permits when it delivers a fence effect. The adapter must also
publish a revoked view through `Client::request_fence` / `publish_authorization` for
the same scope. For scope mapping:

- `account` maps to `run`, because this is one LAB account.
- `component` maps to the parent mask of every parent with an activation in the
  component, a conservative superset.

### 2.3 Parent version

The gateway compares the token's `parent_version` with the view's. Core-oms §9.2
forbids ordinary fills from invalidating sibling children. So the view must carry the
wave's **authorization** version, `DispatchToken.parent_version` as frozen at
authorization, not the moving `ParentRow.decision_version`. That version changes only
when the core revokes.

### 2.4 Transport outcomes

The gateway publishes revisioned outcomes: a close with a write pending gives a
provisional `TRANSPORT_FAILED_UNKNOWN`, and the completion then gives the final
classification. `TransportObserved` now carries `outcome_revision` and `provisional`.
The core:

- applies revisions in increasing order only;
- treats a stale or equal revision as a journaled no-op (`STALE_TRANSPORT_REVISION`);
- never releases a commitment on a provisional outcome;
- latches finance (`ApplyTransport`) only on final possibly-sent facts.

The adapter maps fields as follows:

- `ClientEvent::{attempt, outcome, outcome_revision, flags & kFlagProvisional}` → `TransportObserved`
- `unsent` → final `REJECTED_BEFORE_SEND`
- `request_id` → `ActivationId`, through a map the adapter keeps from `try_activate`.

### 2.5 Partial writes

`PARTIAL_POSSIBLY_SENT` keeps the full commitment. The child becomes
SUBMITTED/UNKNOWN, finance is latched, and status is escalated by timer.

A later contradicting final `ZERO_BYTES_SENT` is refused: finance refuses the
withdrawal of a latched child. That refusal commits the ordered safety fault (account
fence, quarantine), so the contradiction never releases risk.

### 2.6 Fence completion

The gateway's `FenceAck` plus per-attempt `FenceOutcome` must become a `FenceAckV1`
with a disposition for **every** affected activation:

| Source | Disposition |
|---|---|
| Permit revoke returned `revoked_unclaimed` (the core performed the CAS) | `revoked_unclaimed` |
| `zero_bytes_sent` | `zero_bytes` |
| `partial_possibly_sent` | `partial` |
| `frame_submitted` | `full` |
| `transport_failed_unknown` | `unknown` |

A missing disposition leaves the fence pending, because the core treats an incomplete
ACK as not fenced.

The gateway's `FENCE_INCOMPLETE` yields no `FenceAckV1`. The core waits
`fence_ack_timeout_ns` (2.5 s: the gateway's 2 s deadline plus a delivery margin),
then latches the `FENCE_ACK_TIMEOUT` account fence. Before this review the core used
1 s, which would have account-fenced ordinary fences the gateway was still entitled to
complete.

### 2.7 Report sequencing: the coverage contract

The LAB server numbers every outbound frame from one wire counter: reports, heartbeats,
replay wrappers and snapshot chunks. It retains and replays only material reports, so
original report numbers are legitimately sparse. A strict "next = applied + 1" rule can
never close a hole that a heartbeat occupied, and renumbering or fabricating filler
reports is forbidden.

The ownership split:

- **The gateway session reducer owns transport completeness.** A position is covered when
  its frame was observed directly, or when it lies inside a complete `ReplayBatch`
  interval. The reducer delivers each material original exactly once, in original order,
  and only when every position before it is covered.
- **The core owns economic application.**

`GatewayInputV1` carries:

- `report_seq`: the original sequence. It is never renumbered.
- `frame`: the complete canonical original frame. That is the 44-byte header with the
  original wire sequence, run, epoch and endpoint, followed by the exact body bytes.
  - For a direct report, these are byte-for-byte the received frame.
  - For a replayed original, they are the frame first emitted, which is also exactly what
    `original_frame()` reconstructs.
- `frame_hash`: SHA-256 over exactly `frame`.
- `previous_report_seq`: the reducer's coverage proof. Every position in
  `(previous, report_seq)` is covered and holds no material report.

The core applies a frame in order only when `previous == applied`.

| Condition | Core action |
|---|---|
| `previous >= report_seq` | Freeze the session: `COVERAGE_PROOF_INVALID` |
| `previous < applied < report_seq` | Freeze the session: `COVERAGE_CONTRADICTION` (history disagrees) |
| `previous > applied` | Buffer within the window, `REPORT_GAP` session fence, replay request, no economics. Buffered frames drain when their proof chains from the advanced cursor. |
| `previous` absent | Legacy strict rule: `previous = report_seq - 1` |

The gateway never redelivers an original it has already delivered. The adapter therefore
refuses a core `replay` control (`invalid`), and a core-side gap stays fail-closed: the
missing-range timer, no resume, and finally the account fence. After a snapshot install
the reducer's cursor jumps to the cut, so the first proof names the cut. A core without
account recovery sees `previous > applied` and refuses, which keeps shared-account and
snapshot recovery explicitly unsupported.

### 2.8 Session facts, readiness and resume (implemented)

- `reconciliation_complete` maps to `SessionFactV1{ready, incarnation, latest_report_seq = delivered cursor}`.
  The gateway is still RECONCILING at this point and carries no new orders.
- The core sets `ready` and owes a resume. It emits `ControlIntent{resume}` once:
  - its applied cursor covers `latest_report_seq`, and
  - there is no gap, no buffered window and no freeze.

  In the normal case that is at once, in the same commit.
- The adapter executes `resume` as `Client::authorize_resume(slot)`, which moves the
  gateway to READY_NEW.
  - A full safety lane returns `full`. The core keeps the control in its outbox and
    retries it.
  - A session that is no longer waiting for resume returns `stale`.
- The READY_NEW transition itself produces no further core input.
- Mapping of other gateway events:
  - `attempt_closed` maps to `disconnect`. The core clears ready and the owed resume.
  - `failed` maps to `reset`.
  - Every reconnect therefore has to reconcile again and earn a new resume.
- After each commit the host calls `Client::ack_applied(slot, applied)`.
  Connect's `last_report_applied` carries this cursor.

Transport outcome mapping (§2.4):

- `transport_outcome` maps to `TransportObserved{outcome_revision, provisional = !final}`.
- `unsent` maps to a final `REJECTED_BEFORE_SEND`.

The boundary is exercised end to end by `order-gateway-core-integration`. It runs this
runtime and these reducers with the real Client, the real adapter and
`integration/core_gateway_port.hpp`, over loopback to a scripted peer, with
`FakeFinance` as the finance port. The engine host performs the same wiring with the
real ledger adapter and calls `ack_applied` after every commit; the adapter clock and the
core's admission clock are the same steady clock, as `not_after_ns` requires.

### 2.9 Descriptor limits

`NewOrderDescriptor` has 64 parent slots and 4 sessions, and the adapter owns the
`ParentId` → slot mapping for each parent's lifetime. The core bounds live parents at
64 (`RuntimePolicyV1.live_parents`), which matches.

## 3. Receiver seam

`atlas_core_receiver_bridge` (`execution/bridge/`) is implemented and tested in
isolation. It translates a committed `market_data::OwnerRuntime` output into a core
`MarketUpdate`:

- cuts come only from VALID committed generations;
- withdrawals invalidate named instruments, or the whole channel scope;
- receiver-local `core_sequence` is ignored.

Candidate views come from the ticker plant: the engine host projects every live parent
through `implied::project_for_parent` and publishes the result as separate `MarketUpdate`
inputs (withdrawals first, then installations; see §5 F2).

Still missing:

- **Unified CoreSeq.** The `PublicationSequencer` receiver API change (core-oms §3.2)
  belongs to the receiver owner.
- **Cross-vector ordering.** An ordered publication list across `ReducerOutput`'s
  vectors is also a receiver change. Without it, one receiver output is applied as one
  core input, with invalidation winning inside it.
- **Embedding.** Done by the engine host (`engine/src/market_feed.cpp`).

## 4. Absent runtime components (not complete)

| Component | State |
|---|---|
| Runnable engine host / `atlas-engine` executable (core thread, SPSC lanes, reactor wiring, timer polling, journal writer thread) | **Implemented** in `engine/` (engine/runtime-host). |
| Account-recovery reducer | **Absent.** The core emits `account_recovery` control intents and fences the account. Nothing consumes a `RecoveryCandidate`, and `FinancialPort::recover` is never called. The ledger has no `recover` either. |
| Journal registration | **Absent.** atlas-core-journal/1 (ATJR v6, kind 4, tags 14/15/16, schemas 13/11) is proposed, not registered. `TransportObserved`, `ChildRow`, `CandidateView` and `CandidateKey` gained fields (v4); decision digests use state digest layout 3 (v5), then layout 4 (v6). v3, v4 and v5 journals are refused (`UNSUPPORTED_VERSION`). |
| Production finance adapter | **Merged** (`LedgerFinancialPort`), composed by the engine host. Its `recover()` is fail-closed. |
| Production gateway adapter | **Merged** (`core_port` + `integration/core_gateway_port.hpp`), composed by the engine host with the real ledger adapter. |
| Candidate producer | **Ticker plant**, composed by the engine host (`engine/src/candidates.cpp`). |
| HTTP/SSE API adapter, adaptive VWAP | **Absent.** These belong to other workstreams. |

## 5. Core changes made for the engine host (engine/runtime-host)

Each change is minimal and covered by a core-harness case with an independently stated
expectation.

| Id | Change | Test |
|---|---|---|
| F1 | `RuntimePolicyV1.public_channels`: a wave's publication fence requires only the watermarks on subscribed public channels. The simulator's fence names both the LAB source channel and the native channel (independent epochs) while the receiver publishes native cuts only, so a filled wave previously stayed `PRIVATE_RESOLVED_PUBLIC_PENDING` forever (parent never FILLED, locks held, no next wave, drain timeout). A fence naming none of the subscribed channels never reconciles (fail closed). Empty keeps the strict rule (every watermark). The host sets the receiver's selected native owners. | `core-oms-transitions`: `fence_requires_only_subscribed_channels`, `fence_without_subscribed_channel_stays_pending`, `fence_without_policy_requires_every_watermark` |
| F2 | `apply_market_update` applies `invalidated` before `candidates`, so one update that withdraws and re-installs a target keeps the fresh view. Candidates are still keyed by target only: the host publishes exactly one DIRECT row per target (one parent per target) and sends withdrawals as a separate input. Superseded by R1 (construction keys). | `core-oms-transitions`: `combined_update_keeps_fresh_candidate` |
| F3 | `delta.account_fence` is honored on the quarantine path of `apply_group`, in `apply_correction`, on the `ApplyTransport` latch and on the terminal `ApplyNativeState` release (it was honored only on the ordinary group path). The adapter-side split of quarantine kinds belongs to the ledger workstream. | `core-dispatch-fences`: `finance_account_fence_honored_on_transport_and_native_state` (new `FakeFinance::account_fence_next` knob) |
| F6 | The acceptance gate refuses a selected view whose `delivered_progress` basis differs from the parent's exposure basis (`PROGRESS_BASIS_MISMATCH`) before summing progress. | `core-oms-transitions`: `progress_basis_mismatch_refused` |
| F7 | A wave that reconciles with no execution (an unfilled IOC) sets `ParentRow.awaiting_fresh_view`; `release_grants` issues no new grant until a market update changes a present candidate of one of the parent's allowed instruments. A cut-only update does not release it. | `core-oms-transitions`: `zero_fill_wave_waits_for_fresh_view` |
| P1 | `DirectActionPlanner` capacity: repeated resource rows of one key (one per candidate consuming it) describe one capacity, so the smallest advertised availability is used, never the sum; repeated uses of one key within an action add their per-bundle requirement before dividing. | `core-grants-jobs`: `direct_planner_capacity_per_key` |
| P2 | `DirectActionPlanner` reports the selection's total predicted friction (per-bundle friction x bundles, overflow-checked; overflow makes the job infeasible). | `core-grants-jobs`: `direct_planner_friction_is_total` |
| P3 | `dispatch_jobs` does not offer a candidate whose limit violates the parent's price guard, so the gate no longer refuses the whole wave (`PRICE_GUARD`) on every retry; the gate check stays as defence. | `core-grants-jobs`: `dispatch_skips_guard_violating_candidate` |
| P4 | Documented, not filled: `PlanningJob.risk`, `scenario_risk` and account balances stay empty beyond the account revision; finance is authoritative at reservation (`ReserveWave` refuses what account or risk limits cannot carry). | (comment in `dispatch_jobs`) |
| R1 | Candidates are keyed by construction: `CandidateKey{target, side, kind, recipe id (0 = none), composition depth}` (`kind` added to the lead's four-tuple so a direct and a disseminated row, both recipe-free at depth 0, cannot collide). Direct, depth-one recipe and depth-two composed rows of one target and side coexist. `MarketUpdate.withdrawn` removes exactly the named constructions; `invalidated` still removes every view of a target (receiver withdrawals); order is invalidated, withdrawn, then candidates (invalidate before insert). Dispatch offers every current construction of each allowed instrument; the gate revalidates the planned construction by its own key; a withdrawn key supersedes jobs that captured it. `MarketUpdate` gains a journaled field (`withdrawn`). | `core-grants-jobs`: `constructions_coexist_and_withdraw_individually`, `dispatch_offers_every_construction`, `plan_survives_new_construction_of_same_target`, `withdrawn_construction_supersedes_dependent_job`; `core-oms-transitions`: `combined_update_keeps_fresh_candidate` (extended to key-level withdrawal) |
| T10-F1 | Source invalidation (review T7c F1). `MarketUpdate.invalidated` removes every view that depends on an invalidated instrument as its target, a consumed resource (`consumption[].key.instrument`) or a source book (`sources[].instrument`), not only views targeting it: a depth-one M01 recipe row consuming M02 was kept, its job was not superseded, and a late worker result passed the gate with resource capacity still read from the stale view. Jobs whose captured actions depend on an invalidated instrument are superseded (`SOURCE_INVALIDATED`). `CoreState.source_withdrawals` records the market generation of each instrument's latest invalidation and `candidate_generations` each view's install generation; the gate refuses an action (snapshot or current view) depending on an instrument invalidated after the job's `eligibility_generation` or after the view's install (`SOURCE_INVALIDATED`), and one whose source book is not VALID or is UNAVAILABLE (`SOURCE_UNAVAILABLE`), even if a view survived. Invalidate-before-insert is kept: a view installed by the invalidating update itself is fresh. The view check is install-time based: it compares the instrument's latest invalidation generation with the generation at which the core installed the view, not with the source books' own receiver cuts. | `core-grants-jobs`: `recipe_and_composed_rows_authorize_without_invalidation`, `source_invalidation_erases_recipe_row`, `source_invalidation_erases_composed_row`, `target_invalidation_keeps_independent_views`, `republished_row_after_invalidation_authorizes`, `gate_refuses_unavailable_source_book`, `source_refusal_rule` |
| T10-F9 | `CandidateKey.composed` (`std::vector<std::uint32_t>`, recipe values outer first) from the new `CandidateView.composed_recipes` (`std::vector<RecipeId>`, shared contract, empty unless stated): two depth-two compositions sharing an outer recipe no longer collide. `CandidateKeyHash` hashes every key field. `validate(CandidateView)` checks a stated chain (local row, one nonzero recipe per level, outer first). An empty chain keeps the R1 identity in the core key. (Validation tightened by T10b-4: depth >= 2 rows must state the chain.) | `core-grants-jobs`: `compositions_sharing_outer_recipe_are_distinct`; `shared-contracts`: `direct_candidates_have_no_fabricated_recipe_identity` (chain cases) |
| T10-F7 | A compatible terminal OrderReport for a child already terminal by a complete fill is applied (`TERMINAL_REPORT_CONFIRMED`, committed, `child.report` event): its publication fence merges into an unreconciled wave and the wave is re-evaluated; lifecycle and quantities never change. It was classified `STALE_REPORT` (duplicate) and its fence dropped. The demo impact was small: marketlab sends a separate type-14 PublicationFence per traded terminal order (`marketlab/src/gateway.cpp` `Gateway::fence`, `marketlab/tests/gateway_test.cpp`), which supplied the fence; only a venue that attaches the fence to the terminal report alone would have left the wave pending. Older non-terminal reports after terminal proof remain `STALE_REPORT`; T10b narrowed the confirmation (below). Gateway report and duplicate events now carry the child/request their payload names (`order_gateway::report_identity`). | `core-oms-transitions`: `terminal_report_after_fill_is_applied_not_stale`; `order-gateway-session`: `report_outputs_carry_payload_identity`; `order-gateway-transport`: live report event child |
| T10b-1 | Per-child wave fences (review T7d, demo evidence `release-f85a6c6/denomination`: a 3-child wave reconciled at export seq 99 before child 3's type-14 fence arrived at 101-105). `ChildRow.fenced_through` records the native cumulative covered by the latest fence received for the child (execution-group fence, OrderReport fence, standalone PublicationFence); `refresh_wave` requires `fenced_through >= historical` for every child with execution before the union can cover the wave, so the wave stays PRIVATE_RESOLVED_PUBLIC_PENDING. (Corrected by T10c-1: at T10b the wave-lifetime timer only requested cancels and nothing set BLOCKED, so a missing fence held the wave pending forever; T10c-1 adds the BLOCKED backstop.) A child with zero execution needs no fence. A fence for a child of an already reconciled wave emits `wave.late_fence`: a repeat of an already covered history is `LATE_FENCE_DUPLICATE` (duplicate); anything else (e.g. a fence naming an unexecuted child) means holds were released before its depletion was proven and quarantines the session (`LATE_FENCE_CONFLICT`). A repeated standalone fence is `DUPLICATE_FENCE`; one naming an unknown child is a `FENCE_UNKNOWN_CHILD` no-op. That no-op also covers a known child named on a different session (T10b requires the fence's session to equal the child's session; before T10b such a fence was merged into the child's wave). See T10c-4 for the epoch-change consequence. | `core-oms-transitions`: `wave_waits_for_every_executed_child_fence`, `unexecuted_child_needs_no_fence` |
| T10b-2 | Journal ATJR file version 3 -> 4 and input schema 10 -> 13 (12 stays reserved for the checkpoint) for the T10 payload fields; v3 journals are refused with `UNSUPPORTED_VERSION`. The state digest starts with a layout tag (`kStateDigestLayout = 2`) and covers `source_withdrawals`, `candidate_generations` and the new ChildRow fields. | `core-recovery-replay`: `journal_v5_carries_chain_and_refuses_older` (renamed by T10c-3) |
| T10b-3 | `TERMINAL_REPORT_CONFIRMED` narrowed: a report naming a child certified NOT_SENT quarantines (`NOT_SENT_CHILD_REPORTED`); a terminal report below the accounted history quarantines (`TERMINAL_HISTORY_CONFLICT`, the terminal report is the definitive cumulative); a terminal report that changes nothing (`ChildRow.terminal_reported` already set and no new fence coverage) is a benign `DUPLICATE_TERMINAL_REPORT` without a second `child.report` event. | `core-oms-transitions`: `terminal_report_repeats_and_lower_counts`, `report_for_not_sent_child_quarantines`, `terminal_report_after_fill_is_applied_not_stale` |
| T10b-4 | Chain rule: `composed_recipes` is empty for `composition_depth <= 1`; for depth >= 2 the row is local, the chain has `composition_depth` nonzero entries and its first equals `recipe` (required, not optional). | `shared-contracts`: `direct_candidates_have_no_fabricated_recipe_identity` |
| T10c-1 | Wave-lifetime backstop (core-oms §5.3 reconcile timeout; review T7e). At wave-lifetime expiry the timer still requests cancels of live children; then `expire_wave`: while any child is unresolved or has a pending fragment, the timer is re-armed for another lifetime (the child escalation path, status attempts then `BLOCKED_UNKNOWN_CHILD`, owns that wave); once privately resolved, an unreconciled wave becomes `BLOCKED` with `WaveRow.blocked_reason` and event `wave.blocked`: `FENCE_MISSING` (an executed child's `fenced_through` is below its history) or `FENCE_NOT_COVERED` (fences present, committed cuts do not cover them). Source holds and component locks stay held, the parent keeps `open_wave` and its reconciliation blocker (so it cannot reach terminal), and the parent projection reason is `WAVE_BLOCKED:<reason>` with reconciliation `BLOCKED`. Elapsed time never clears it; a later fence plus covering cut reconciles from BLOCKED (`refresh_wave`) and clears the reason. **Not implemented:** the spec's authoritative snapshot/rebase request on BLOCKED (no public-snapshot request path into the receiver exists); an operator sees the blocked wave and reason instead. | `core-oms-transitions`: `lifetime_expiry_blocks_unfenced_wave_and_keeps_holds`, `lifetime_expiry_rearms_while_children_live`; `core-recovery-replay`: `demo_mirrored_journal_replays_deterministically` |
| T10c-2 | `record_fence` credits exactly the `through` its caller states: a fence on a non-terminal OrderReport covers that report's `filled`, which can lag the accounted history (an old working report). It stored `max(through, historical)`, crediting such a fence with the whole history. Group fences still cover `max(historical, group cumulative)`; standalone fences `max(historical, native cumulative)` (the venue sends them once terminal, after the child's trades). | `core-oms-transitions`: `report_fence_credits_only_its_filled_count`, `fence_on_early_group_does_not_cover_later_groups`, `standalone_fence_with_pending_fragment_covers_native` |
| T10c-3 | State digest layout 3 (`kStateDigestLayout = 3`): every table is count-prefixed (parents, children, waves, grants, jobs included) and the digest now covers `market_generation`, `public_cuts`, `fragments`, `quarantine`, `fence_generation`, `instructions`, `safety_keys_used`, the timer id counter, `prior_run_unresolved`, `drain_deadline_ns`, idempotency safety flags, session incarnation/window/gap/replay/failed-report fields and `WaveRow.blocked_reason`. Journal ATJR file version 4 -> 5 (record layouts and schemas 13/11 unchanged): decisions embed the state digest, so a v4 journal would replay as a false divergence at its first decision; v4 is refused with `UNSUPPORTED_VERSION` instead. | `core-recovery-replay`: `digest_layout3_covers_every_decision_table` (renamed by T10d-1), `journal_v5_carries_chain_and_refuses_older` (renamed by T10d-1) |
| T10d-1 | State digest layout 4 (`kStateDigestLayout = 4`; review T7f). Layout 3 omitted `CoreState.candidates` (view content: prices, quantities, capacity, sources, which decide gate outcomes and planning snapshots) and `SessionRow.applied_hashes` (decides `DUPLICATE_REPORT` versus a conflicting report), hashed outbox effects by id only and idempotency outcomes by HTTP status only. Layout 4 hashes each current view by key and full content, each session's applied position hashes, every outbox effect by id, commit, ordinal and full body (activation envelope, control, fence, planning job snapshot, supersession, API outcome), every idempotency key component (layout 3 hashed only the key string) and the full recorded `CoreOutcome` of each entry, and each armed timer's id and arm ordinal (firing order at equal deadlines). Digest-only archive field lists were added for those records (none is a journal payload). The bounded public event queue is not hashed by content (projection output; covered through `api_event_seq`). Journal ATJR file version 5 -> 6 (record layouts and schemas unchanged); v5 is refused with `UNSUPPORTED_VERSION`. The T10c-3 test was renamed `digest_changes_with_each_layout3_field` to match what it proves. | `core-recovery-replay`: `digest_layout4_hashes_view_hash_effect_outcome`, `digest_changes_with_each_layout3_field`, `journal_v6_carries_chain_and_refuses_older` |
| T10d-2 | Wave-lifetime re-arm no longer re-cancels a child whose cancel the venue REJECTED. The timer re-arms every lifetime while a child is unresolved and called `request_cancel` on every live child, so a rejected child got a new cancel request (and one more `retired_requests` entry) every 5 s without bound. The reject already issues a status query and the child-status escalation owns the child; holds and locks stay held. Explicit cancel and deadline revocation still request a cancel. | `core-oms-transitions`: `lifetime_rearm_does_not_recancel_rejected_cancel` (superseded by T10e-1; test renamed `lifetime_recancel_of_rejected_cancel_is_bounded`) |
| T10d-3 | `expire_wave` first re-evaluates the wave with `refresh_wave`, so a wave that is privately resolved, fenced and covered by a committed cut but was never refreshed (for example a redelivered execution pending as a fragment when the covering cut arrived, completing as `DUPLICATE_EXECUTION`) reconciles at expiry instead of being `BLOCKED` as `FENCE_NOT_COVERED`. | `core-oms-transitions`: `lifetime_expiry_reconciles_wave_with_covering_cut` |
| T10e-1 | Bounded lifetime re-cancel of a REJECTED cancel (review T7h; corrects T10d-2). T10d-2 skipped every child whose cancellation was REJECTED, including a reject of an earlier explicit cancel or deadline revocation, so a live DAY child whose one cancel was rejected (for example transiently) was never cancelled again. Core-oms §5.2 allows REJECTED -> REQUESTED: the wave-lifetime timer now re-requests a rejected cancel while the child has fewer than `kLifetimeCancelCeiling` (3, `oms.hpp`) cancel requests in total, counted as the current request plus `retired_requests` (`cancel_requests_issued`; `request_cancel` is its only writer, so no state field was added). The lifetime timer therefore adds at most 2 retired requests per child. Past the ceiling it issues nothing more; the last reject's event is `child.cancel_rejected` with detail `CANCEL_RETRY_CEILING`; holds, locks and the open wave stay; the child-status escalation owns the child. Explicit operator cancels, deadline revocation and stop still request a cancel without this ceiling (one request per bounded external event). (Extended by T10g-1: the ceiling applies in every cancellation state and a natively terminal or CONFIRMED child is never re-cancelled by the timer.) | `core-oms-transitions`: `lifetime_recancel_of_rejected_cancel_is_bounded`, `lifetime_recancels_child_after_explicit_cancel_rejected` |
| T10e-2 | A stuck rejected-cancel child is visible (review T7h). A cancel reject issued a status query but armed no `child_status` timer, and status attempts exhausted earlier (timer no longer armed) then reset by a late report left none armed either, so a lost status reply escalated nothing while the wave re-armed silently. Now: (a) a cancel reject of a live child arms `child_status` at `now + status_interval_ns` (T10g-2 extends this to a rejection carried by an OrderReport and makes a reject for a terminal child a no-op); (b) an authoritative OrderReport that resets exhausted status attempts re-arms `child_status` at `now + status_after_ns` (a terminal result disarms it in `refresh_child`); (c) `refresh_parent` derives `Blocker::cancel_rejected` (value 6) for any live child whose cancellation is REJECTED; the parent projection reason is `CANCEL_REJECTED` (after `WAVE_BLOCKED:<reason>`, ahead of control reasons such as `CANCEL`) and the primary condition is `WAITING_FOR_RECONCILIATION` unless `BLOCKED_UNKNOWN_CHILD` applies. The reject's own status query is not counted as a status attempt (attempts are not reset either). Blockers are not digested, and `ChildRow` gained no field, so the state digest layout (4) and journal ATJR version (6) are unchanged; journals recorded before T10e that fire a lifetime timer over a rejected-cancel child, or a reject/late report that now arms a timer, replay to a different digest (reported as divergence, fail closed). | `core-oms-transitions`: `cancel_reject_after_status_reset_rearms_status_escalation`, `lifetime_recancel_of_rejected_cancel_is_bounded` |
| T10g-1 | Lifetime cancel never loops on a natively terminal child (review T7l). A broker DAY child reported natively terminal with its cancel CONFIRMED while an economic group is missing stays non-terminal (`refresh_child` keeps the commitment), so its wave stays open and, before T10g, the lifetime timer requested a new cancel every lifetime; the broker rejected it as already terminal (marketlab `broker.cpp`) and the next status reply re-confirmed it, indefinitely. `lifetime_may_cancel` now returns false for a child with `native_terminal` or cancellation CONFIRMED, and applies `kLifetimeCancelCeiling` in every other cancellation state (REQUESTED/PENDING are coalesced by `request_cancel` anyway). Explicit operator cancel, deadline revocation and stop still call `request_cancel` unconditionally (unchanged; tested past the ceiling). | `core-oms-transitions`: `lifetime_never_recancels_native_terminal_confirmed_child`, `explicit_cancel_after_ceiling_still_cancels`, `shutdown_after_ceiling_still_cancels` |
| T10g-2 | Cancel rejection paths aligned (review T7l). (a) An OrderReport whose cancel state newly rejects an outstanding (REQUESTED/PENDING) cancel now has the same consequences as a Reject frame when the child is still live after the report: `child.cancel_rejected` event (same `CANCEL_RETRY_CEILING` detail rule) and `child_status` armed at `now + status_interval_ns` (shared helper `note_cancel_rejected`). It sends no extra status query (the report is the status). A repeated REJECTED report is not a new rejection. (b) A Reject frame for the current cancel of a child already proven terminal is a `CANCEL_REJECT_AFTER_TERMINAL` no-op decision: cancellation, status request, controls, events and timers are unchanged (before T10g it set REJECTED, sent a status query and emitted the event). (c) The Reject-frame handler no longer calls `refresh_parent`; `maintain()` refreshes every non-terminal parent in the same transaction and, for a live child, `refresh_parent` only recomputes blockers (no event), so no event order changes. Digest layout 4 and ATJR v6 unchanged (no digested or encoded field changed). | `core-oms-transitions`: `order_report_cancel_rejection_matches_reject_frame`, `cancel_reject_for_terminal_child_is_noop`; `core-recovery-replay`: `cancel_reject_escalation_replays_deterministically` (journals status exhaustion, the report re-arm, Reject-frame and OrderReport cancel rejections up to the ceiling, lifetimes past it and the reconciling terminal report; replay matches every decision digest) |
| T10m-1 | Parent reason during the "already terminal" race (review T7l-2 nit 1). A cancel reject for a child that is natively terminal but still missing an economic group (non-terminal only because its history is incomplete) set the parent reason `CANCEL_REJECTED`, although the venue had already proven the order terminal and there is nothing left to cancel. `reason_of` (projection) now returns `AWAITING_FILL_GROUP` when every live child with a REJECTED cancel is `native_terminal` without an integrity fault; any rejected child the venue may still be working (not natively terminal, or integrity-faulted) keeps `CANCEL_REJECTED` (precedence refined by T10n-2: a working sibling falls through to the control reason). Only the reason text changed: `refresh_parent` still derives `Blocker::cancel_rejected` for every live rejected child, because the blocker set feeds `primary_condition`, which is recorded in digested API outcomes (idempotency entries and `ApiOutcomeEffect`). The condition in the race is `BLOCKED_UNKNOWN_CHILD` (the child is UNKNOWN until its group arrives) before and after this change. The reject in this state still sends its status query (the child is not TERMINAL; §5.2 "child may remain live/UNKNOWN"). No digested or journaled field changed. | `core-oms-transitions`: `terminal_race_cancel_reject_shows_awaiting_fill_group`, `stuck_cancel_reject_keeps_cancel_rejected_reason`; `core-recovery-replay`: `t10m_cancel_reject_paths_replay_deterministically` |
| T10m-2 | Request tie of a report-carried REJECTED cancel (review T7l-2 nit 2). An OrderReport carries `originating_request` (the command that elicited it: new order, cancel or status) and `original_command_seq` (marketlab: the order's new-order command sequence), but no field naming the cancel its `cancel_state` describes. It can be tied exactly in one case only: when `originating_request` names one of the child's `retired_requests` (an earlier cancel), the rejection belongs to that superseded cancel, because `request_cancel` issues a new cancel only after the previous one is resolved. Such a report now leaves the current cancellation unchanged (an outstanding REQUESTED/PENDING cancel stays outstanding, a CONFIRMED one is not overwritten), emits no `child.cancel_rejected`, arms nothing, and its `child.report` event carries detail `CANCEL_REJECT_SUPERSEDED`; its other native facts apply as usual. Before T10m it rejected the current cancel (consuming a lifetime retry and arming the escalation). **Limitation (unchanged behaviour, pinned):** a REJECTED state on a report naming the current cancel, a status request, the new order, an id the core no longer retains (only the latest `status_request` is kept) or nothing is order-level state; the venue may have processed the status before the current cancel, so the fields cannot say which cancel was rejected. It is applied to the current outstanding cancel (the conservative reading: escalation armed, lifetime retry within the ceiling, holds kept). A Reject frame is tied exactly by `request_id` as before (a retired request is `UNMATCHED_REJECT`). marketlab never sends a REJECTED cancel state (its cancel rejections are Reject frames carrying the cancel's request id), so no recorded marketlab journal contains the changed input; same-binary replay is unaffected. Digest layout 4 and ATJR v6 unchanged (no field added or re-encoded). | `core-oms-transitions`: `report_cancel_reject_naming_retired_cancel_is_superseded`, `superseded_report_reject_keeps_confirmed_cancel`, `untied_report_cancel_reject_applies_to_current_cancel`; `core-recovery-replay`: `t10m_cancel_reject_paths_replay_deterministically` |
| T10m-3 | Status query after a late cancel reject of a TERMINAL child (review T7l-2 nit 4): decided not required, behaviour unchanged (T10g-2b `CANCEL_REJECT_AFTER_TERMINAL` no-op). Lifecycle TERMINAL is reached only with every unit of the venue's native cumulative backed by a validated economic group (`refresh_child`) or by a certified never-sent withdrawal (`withdraw_child`), so no fill can be missing; core-oms §5.2 prescribes status/replay escalation only while a child "may remain live/UNKNOWN", calls a cancel for a proven-terminal child an idempotent no-op, and §8.2 states a status with no new execution posts nothing (a status reply cannot supply a missing group). A fence still missing for that child is owned by the wave-lifetime backstop (T10c-1: BLOCKED `FENCE_MISSING`, holds and locks kept, a later fence plus covering cut reconciles), not by an incidental reject. The query that matters is kept: a natively terminal child still missing a group is not TERMINAL, so its cancel reject sends the status query (T10m-1). | `core-oms-transitions`: `late_cancel_reject_of_terminal_child_queries_nothing`, `cancel_reject_for_terminal_child_is_noop`; `core-recovery-replay`: `t10m_cancel_reject_paths_replay_deterministically` |
| T10n-2 | Parent reason precedence around AWAITING_FILL_GROUP (review T7t). T10m-1 returned `AWAITING_FILL_GROUP` even while a sibling child was still working with an outstanding REQUESTED/PENDING cancel; without the race child that parent would show its control reason (`CANCEL`). `reason_of` now classifies the parent's live children (`classify_cancel_rejections`, projection only), most actionable first: (1) any child with a REJECTED cancel that is not venue-proven terminal (not `native_terminal`, or integrity-faulted) gives `CANCEL_REJECTED`; (2) otherwise any other live child that is not venue-proven terminal (working with or without an outstanding cancel, or not yet sent) means work is in flight, and the parent shows what it would show without the race child (control reason such as `CANCEL`, else `BLOCKED`); (3) otherwise every live child is venue-proven terminal and the parent shows `AWAITING_FILL_GROUP`. A blocker with no rejected live child found shows `CANCEL_REJECTED`. The blocker set and `primary_condition` (digested through API outcomes) are unchanged. | `core-oms-transitions`: `awaiting_fill_group_waits_for_in_flight_siblings`, `stuck_cancel_reject_keeps_cancel_rejected_reason` (updated), `integrity_faulted_venue_terminal_child_keeps_cancel_rejected` |
| T10n-4 | A TERMINAL child lists no pending request (review T7t finding 5b, pre-existing). When a complete fill races a cancel, `ChildRow.cancellation` stays REQUESTED/PENDING (the venue's reject is the `CANCEL_REJECT_AFTER_TERMINAL` no-op, T10g-2b) and `project_child` still listed the cancel request in `pending_requests` for the TERMINAL child (the status request already had the terminal check). `project_child` now omits the cancel request once the child is TERMINAL; `ChildRow` is unchanged. `ChildProjectionV2` is not digested or journaled: it is built only by `project_child` for `project_parent`/`project_snapshot` (`CoreRuntime::snapshot()`, which the engine host does not call), while the digested `CoreOutcome` carries a separately built v1 `ParentProjection` without children (`core_runtime.cpp` `finish`). | `core-oms-transitions`: `terminal_child_lists_no_pending_cancel` |
| T10n-5 | Native-terminal history bound (review T7t finding 5a, pre-existing). `native_terminal` never clears, and T10b-3/T10c-5 bounded the history only once lifecycle was TERMINAL. A child the venue reported natively terminal (terminal report, or a complete-fill group) while a group of that history is still missing stays non-TERMINAL, and a later report or group stating MORE than that reported final cumulative was accepted silently: `native_cumulative` was raised, the child waited for more groups and could later complete terminal proof against a history the venue's own terminal report denied. Economically this was fail-safe (the commitment U = Q - H and the wave's holds stayed until terminal proof, and the group was posted), but it was an undetected conflicting counter (core-oms §5.1 "Any / conflicting identity/counter: no speculative mutation, quarantine"; only groups "belonging to the terminal cumulative history" are valid late groups). Now, for a natively terminal non-TERMINAL child: (a) an OrderReport stating `filled` above `native_cumulative`, or a terminal OrderReport stating less, is not applied: `integrity_fault` is set and the session is quarantined as `NATIVE_TERMINAL_HISTORY_CONFLICT` (checked before any mutation, like `REPORT_IDENTITY_CONFLICT`); (b) a group raising history or native cumulative above `max(native_cumulative, historical)` is posted (never dropped), then fails closed as T10c-5 does: parent deficit, account fence `TERMINAL_HISTORY_EXCEEDED`, session quarantine `LATE_GROUP_AFTER_NATIVE_TERMINAL`, event `wave.late_execution` detail `AFTER_NATIVE_TERMINAL`, fence not credited, plus `integrity_fault` so `refresh_child` keeps the child UNKNOWN with its commitment instead of completing terminal proof and releasing. Restating reports, older lower non-terminal reports and groups within the reported cumulative are unaffected. Only existing fields are written (`integrity_fault`, `quarantine`, session `frozen`, deficit/account fence): digest layout 4 and ATJR v6 unchanged. The resulting state differs only for an input contradicting the venue's own terminal fact, which marketlab never sends (its groups precede the terminal report and a terminal order never fills again), so recorded scenario journals are unaffected. **Remaining limitation:** the FIRST terminal report of a child stating less than a cumulative already known from an earlier group or report is still absorbed (`native_cumulative = max`), because the child is not yet natively terminal when it arrives; a later restatement is then caught by (a). | `core-oms-transitions`: `report_contradicting_native_terminal_cumulative_quarantines`, `group_beyond_native_terminal_cumulative_fails_closed`; `core-recovery-replay`: `t10n_native_terminal_conflicts_replay_deterministically` |
| T10c-4 | Session/epoch consequence of the T10b fence-session rule: a standalone fence, report or group is attributed only on the child's own session key (run, endpoint, segment, session, epoch). If the gateway reconnects under a new session epoch while a wave is unreconciled and the venue sends the child's type-14 fence on the new epoch, the fence is the `FENCE_UNKNOWN_CHILD` no-op (an OrderReport or group naming the child on the wrong session quarantines as `UNKNOWN_CHILD` / `GROUP_OWNER_MISMATCH`). The wave then reaches the T10c-1 backstop (`BLOCKED`, `FENCE_MISSING`) with holds kept, rather than being reconciled on a fence the core cannot attribute. Cross-epoch mapping/rebase (spec §5.3) is not implemented. | `core-oms-transitions`: `standalone_fence_duplicate_and_unknown_codes` |
| T10c-5 | Late groups (spec §5.1 conflicting counter, §5.3 unknown native source). `apply_group` had no terminal check. A group for a child already terminal that raises its history or native cumulative above what was known at terminal (`max(native_cumulative, historical)`) is posted through finance (a valid financial fact is never dropped), then fails closed: parent deficit, account fence `TERMINAL_HISTORY_EXCEEDED`, session quarantine `LATE_GROUP_AFTER_TERMINAL`, event `wave.late_execution` (`AFTER_RECONCILED` when the wave had already released its holds, else `AFTER_TERMINAL`); the group's fence is not credited. Groups within the terminal bound (the reported cumulative arriving after the terminal report) are unaffected. | `core-oms-transitions`: `group_after_reconciled_terminal_child_fails_closed`, `standalone_fence_with_pending_fragment_covers_native`, `late_fence_on_terminal_status_reply` |
| T10q-1 | Quarantine reason on `execution.quarantined` (review T7z F1). `FinancialDelta` carried only booleans, `LedgerFinancialPort::project` dropped the ledger's per-operation code and `apply_group` emitted `execution.quarantined` with an empty detail, so the export could not say why finance refused a fact. `FinancialDelta.quarantine_code` now carries one deterministic code (the first quarantined operation's ledger code in operation order, e.g. `EXECUTION_HISTORY_GAP` for a posted history above the original order; `REPLACEMENT_BEFORE_ASSOCIATION` for a replacement-first group, which is not an integrity fault; empty when not quarantined), and the event's detail is that code. FakeFinance never quarantines, so the branch is covered with the production adapter. `FinancialDelta` is never journaled or digested; the public event queue is not hashed by content: ATJR v6 and digest layout 4 unchanged. | `ledger-financial-port`: `overfilled_history_quarantine_carries_the_ledger_code`, `wrong_cumulative_fee_is_integrity_quarantine_and_fences_account`, `replacement_first_is_quarantined_then_completed`; `core-ledger-quarantine` (core + real LedgerFinancialPort, not isolated): `overfill_group_commits_execution_quarantined_with_ledger_reason` |
| T10q-2 | Distinct decision code for a finance-quarantined group (review T7z F2). The quarantining decision committed with the default code `OK`, indistinguishable in the export from an ordinary post. `apply_group`'s quarantined branch now sets `EXECUTION_QUARANTINED`; the kind stays `COMMITTED` (the account/correction fences and finance's retained quarantine are committed state), so gateway-event child attribution is unchanged. Decision codes are free-form `CoreDecision.code` strings (no closed enum in any contract or schema); the record layout is unchanged (ATJR v6, digest layout 4), but a journal recorded before this change replays such a decision as a code mismatch with the new binary, as for any reducer change. | `core-ledger-quarantine`: `overfill_group_commits_execution_quarantined_with_ledger_reason` |
| T10r-2 | Decision outcome precedence within one transaction (review T7aa nit). A ReplayBatch or a buffered drain applies several frames in one transaction and each frame assigned kind/code as if alone, so a benign later frame (e.g. a drained repeat PublicationFence, DUPLICATE_FENCE kind duplicate) relabelled a commit that had quarantined an execution group (EXECUTION_QUARANTINED) as a duplicate. `keep_severest_outcome` wraps the in-order frame, each drained frame and each ReplayBatch original: severity FAULT > EXECUTION_QUARANTINED > anything else, and a step that would lower it restores the earlier kind/code. Only the decision label changes (state, events and effects are as before); a single-frame input is unaffected, and a FAULT could already not be overwritten because a frozen session stops both loops. Journal record layout unchanged (ATJR v6, digest layout 4); a journal recorded before this change with such a multi-frame input would replay as a code mismatch. | `core-ledger-quarantine`: `later_benign_frame_keeps_execution_quarantined_code` |
| T10r-3 | Quarantine detail fallback. A financial port that quarantines without naming a reason (`FinancialDelta.quarantine_code` empty) gives `execution.quarantined` the fixed detail `FINANCE_QUARANTINE`, never an empty one. | `core-ledger-quarantine`: `unnamed_quarantine_gets_fixed_detail` (real ledger behind a forwarding port that clears the code) |
| T11f-F2 | The quarantined branch of `apply_group` sets `kind = committed` as well as `EXECUTION_QUARANTINED`, so a drained quarantining group after an in-order duplicate frame (which left kind duplicate) cannot export a DUPLICATE/NOOP decision with the quarantine code. | `core-ledger-quarantine`: `drained_quarantine_after_duplicate_fence_is_committed`, `replay_batch_buffered_original_keeps_execution_quarantined_code` (ReplayBatch path of T10r-2) |
| T11f-F3 (known, deferred) | Not fixed: in a multi-frame transaction (drain or ReplayBatch) a later benign frame still relabels EARLIER ordinary committed work (e.g. an applied fill followed by a drained DUPLICATE_FENCE exports kind duplicate); `keep_severest_outcome` protects only FAULT and EXECUTION_QUARANTINED. The state commits correctly; only the decision label understates it. Review T7ab, deferred. | none |

F5 (capacity as the maximum over current views) is addressed host-side: every ticker
row that disappears or changes is published as an invalidation before any fresh row.

