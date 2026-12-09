# Core integration contracts and adapter obligations

This file covers the finance, gateway and receiver seams of the core runtime and
compares each one with the sibling implementations as they exist today:

- ledger-risk: `worktrees/ledger-risk/core/include/atlas/execution/`
- gateway: `worktrees/gateway/execution/order_gateway/`
- ticker plant: `worktrees/ticker/implied/`

None of those trees is compiled, linked or copied into this module. Every test labelled
`isolated` runs against `FakeFinance` and `RecordingGateway`, which are test doubles, not
adapters.

The one exception is the gateway seam. The gateway worktree's
`order-gateway-core-integration` suite compiles this runtime from a core-oms checkout and
drives it through the real gateway Client and adapter (§2.7, §2.8). Finance in that suite
is still `FakeFinance`. No integrated finance or receiver behaviour is claimed.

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

That tree was still changing while it was inspected. It is not built, linked or
tested here, so integrated finance behaviour remains **unverified**. The core-owned
contract below is the version the adapter must compile against. The remaining rows of
§1.3 are what it must still satisfy.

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

| Core seam | Ledger today | Obligation |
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
| `delta.quarantined` / `delta.account_fence` / `delta.deficits` | `OperationOutcome::quarantined`, `freeze_reasons`, `deficits` | Map them directly. |
| `delta.children` / `delta.parents` (absolute economics, progress, fees) | `ChildDelta` (posted/remaining) and `ParentDelta` | Derive per-child progress and fees from `FinancialPort::snapshot(next)`, or the ledger adds them to its delta. |
| `recover(base, ValidatedFinancialRecovery)` | Absent | Both sides lack it: see §4. |
| `snapshot(base)` → `AccountRiskSnapshot` | `account_snapshot(base)` | Direct mapping. |

## 2. Gateway seam

The core keeps the per-activation permits that core-oms §9.2 selects. The gateway
client implements a cell-wide `DispatchGate` (view revision plus claim bit, with
parent slots carrying `parent_version` / `reservation` / `dispatch_fence_generation`).
The two compose safely only as follows. The adapter is the reactor-side owner and does
not exist yet.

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

The boundary is exercised end to end by `order-gateway-core-integration` in the gateway
worktree. It runs this runtime and these reducers with the real Client, the real adapter
and `integration/core_gateway_port.hpp`, over loopback to a scripted peer, with
`FakeFinance` as the finance port.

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

Still missing:

- **Candidate views.** These come from valuation, e.g. the ticker plant's `implied/`.
  The receiver does not produce `CandidateView`s, so the bridge carries none.
- **Unified CoreSeq.** The `PublicationSequencer` receiver API change (core-oms §3.2)
  belongs to the receiver owner.
- **Cross-vector ordering.** An ordered publication list across `ReducerOutput`'s
  vectors is also a receiver change. Without it, one receiver output is applied as one
  core input, with invalidation winning inside it.
- **Embedding.** Running `OwnerRuntime` on the core thread needs a host (§4).

## 4. Absent runtime components (not complete)

| Component | State |
|---|---|
| Runnable engine host / `atlas-engine` executable (core thread, SPSC lanes, reactor wiring, timer polling, journal writer thread) | **Absent.** `CoreRuntime` is driven only by tests. |
| Account-recovery reducer | **Absent.** The core emits `account_recovery` control intents and fences the account. Nothing consumes a `RecoveryCandidate`, and `FinancialPort::recover` is never called. The ledger has no `recover` either. |
| Journal registration | **Absent.** atlas-core-journal/1 (ATJR v3, kind 4, tags 14/15/16, schemas 10/11) is proposed, not registered. `TransportObserved` and `ChildRow` gained fields, so any journal written before this review is not compatible. |
| Production finance adapter | **In progress in the ledger worktree** (`LedgerFinancialPort`). Not built or verified here. Its `recover()` is documented as fail-closed. |
| Production gateway adapter | **Implemented in the gateway worktree** (`core_port` + `integration/core_gateway_port.hpp`). It is exercised against this runtime by the gateway's `order-gateway-core-integration` suite, with FakeFinance as the finance port. The engine host that wires it to a real ledger adapter is still absent. |
| Candidate producer, HTTP/SSE API adapter, adaptive VWAP | **Absent.** These belong to other workstreams. |
