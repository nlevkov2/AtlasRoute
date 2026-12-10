# Ledger, position accounting, reservations and risk — implementation record

Specification: [ledger-risk.md](../specs/ledger-risk.md). Core interface: [core-oms.md §7.2](../specs/core-oms.md) `FinancialPortV1`.

Status: **implemented and unit/oracle tested in isolation; not integrated** with a running core/OMS, gateway, planner or ticker plant.
- The adapter is compiled and tested against the canonical core-owned `financial_port.hpp`, but the sibling `CoreRuntime` is not linked or run.
- No integrated, socket, replay or qualification result is claimed.

## Seam and naming boundary

The canonical integration seam belongs to the core/OMS workstream: `execution/include/atlas/execution/financial_port.hpp`. It defines:
- `FinanceState` and `FinancialPort`;
- `PreparedFinance`, `FinancialDelta` and the `FinanceOperation` variant.

This workstream never copies or redefines those types. Ledger internals live in the namespace `atlas::execution::ledger`, under distinct names:
- `LedgerState`, `LedgerHandle` and `LedgerEngine`;
- `PreparedLedger`, `LedgerDelta`, `LedgerOperation`, `LedgerError` and `CommitmentRecord`.

Both sets of headers can therefore be linked into one program without ODR or lookup conflicts.

`LedgerFinancialPort` / `LedgerFinanceState` (`core/include/atlas/execution/ledger_financial_port.hpp`) is the production adapter. It derives from the canonical classes and builds only when the canonical header is available:
- **After integration:** in-tree, at `execution/include`.
- **Before integration:** through an explicit compatibility configuration, `-DATLAS_CANONICAL_FINANCIAL_PORT_INCLUDE=<dir>`.

Without either, the standalone build does not change. Compatibility was last checked against the sibling header version with md5 `24f1f1c1fb84baac5723c1ad35205df7`. The header was still being edited during this work.

### Adapter obligations

| Obligation | Implementation |
|---|---|
| Revision/base binding | `prepare` refuses a stale `expected_revision` (`STALE_PLAN`), a foreign state (`FINANCE_STATE_FOREIGN`) and context `config/catalog/profile` hashes that differ from those bound at `initial()` (`RUN_IDENTITY`). The byte budget is passed to the engine's preflight (`CAPACITY_EXCEEDED`). |
| Digest | `FinanceState::digest()` covers the canonical **state content**: wallet partitions, lineage, commitments, reservations, owners, expenditure marks, deficits, quarantine, retention and counters. Equal states have equal digests in every process; identical replayed inputs give identical digests (tested). |
| Validation | `validate` checks the implementation type, `base_revision`, prepared/next digest and revision, the base digest and transaction key recorded in the next state's provenance, that the revision advances by at most one, and a recomputed content digest. A duplicate must be the base handle itself, at an unchanged revision. |
| Transaction preparation | Canonical operations are translated, then staged by `LedgerEngine::prepare` on a private copy. `BindChildMapping` must be joined by a `ReserveWave` in the same transition, and every shared field is cross-checked. `maximum_progress` must equal the exact sum of the child maxima, and `unspent_grants_after` enters the parent's C+M+G ≤ A check. Any inconsistency refuses the whole preparation. |
| Projections | The canonical `FinancialDelta` holds: absolute `ChildEconomics` (historical, economic, progress, retained fees); `ParentContribution` (confirmed, historical); `ReservationSummary` (remaining maximum progress and whether it is resolved); `CorrectionStatus`; new or repeated deficit codes; `fenced_parents`; and the `duplicate`, `quarantined` and `account_fence` flags. A replacement group retained ahead of its association posts nothing and is reported `quarantined`, but it does **not** set `account_fence`: it is ordinary correction sequencing, and the parent is already fenced by its `pending_group` correction state. `account_fence` is set only by an integrity quarantine (for example `FEE_POLICY_MISMATCH` or an identity conflict), a new or repeated deficit, or a newly latched freeze reason. `fenced_parents` lists parents whose uncommitted authority is withdrawn. That covers a correction that newly requires explicit resume, and a new or repeated PARENT-scoped deficit (lifetime budget, progress excess, or a parent fault deficit). `snapshot()` returns the planner `AccountRiskSnapshot`, with the two wallets kept separate. |
| Recovery | **Fails closed** with `ACCOUNT_RECOVERY_UNAVAILABLE` (not retryable), keeping every commitment, hold and fence. See "Missing producer contracts". |

### Interface notes for core review

- Some canonical inputs are trusted as the core's own proof: the `ApplyNativeState.economics_complete` flag, and withdrawals where the permit was revoked before any claim (no attempt). The ledger still refuses any child with posted or native history, or with a recorded possibly-started attempt. It quarantines `economics_complete` when it disagrees with posted history (`NATIVE_ECONOMICS_MISMATCH`).
- `ReconcileCorrection` and attempt-based `WithdrawNeverSent` must echo the finance `dispatch_generation()` exactly.
- Price guards and residual tolerance in `ParentLimits` are enforced by the core/planner, not here. Participation caps are refused (`UNSUPPORTED_FINANCIAL_POLICY`).
- A pure duplicate returns the base handle. That transition's duplicate counter is recorded only in the core decision record.

## Files and ownership

| File | Responsibility |
|---|---|
| `core/include/atlas/execution/ledger.hpp`, `core/src/execution/ledger.cpp` | `LedgerState`, the one immutable financial authority, and `LedgerEngine::{initial, prepare, validate, describe, snapshot, account_snapshot, evaluate, digest}` |
| `core/include/atlas/execution/ledger_financial_port.hpp`, `core/src/execution/ledger_financial_port.cpp` | Production `FinancialPortV1` adapter (target `atlas::ledger_financial_port`, built only with the canonical header) |
| `core/include/atlas/execution/financial_policy.hpp`, `.cpp` | Implemented posting-policy selection, cumulative fee `F(q)`, exact and affine fee bounds, broker cumulative cent settlement, refusal vocabulary |
| `core/include/atlas/execution/risk.hpp`, `.cpp` | Pure account envelope: independent-fill support bounds, interval margin/gross, wallet cash/fee/allowance, inventory, covered sales, legacy per-wallet caps |
| `core/include/atlas/execution/reservations.hpp`, `.cpp` | Per-child commitment counters, receipt-ahead holds, send uncertainty, never-sent release, conservation, future-receipt slots |
| `core/include/atlas/execution/liquidity.hpp`, `.cpp` | Pure primitive capacity, all-or-none conflict locks, the liquidity hold lifecycle, public-depletion coverage proof. The core stores the values |
| `tests/execution/ledger_risk.cpp` | 36 Boost cases (`ledger-risk` CTest) |
| `tests/execution/ledger_financial_port.cpp` | 7 canonical-seam compatibility cases (`ledger-financial-port` CTest, canonical configuration only) |
| `tests/execution/ledger_risk_probe.cpp`, `tests/reference/test_ledger_risk.py` | Production probe and an independent `Fraction`/exhaustive oracle (`ledger-risk-reference` CTest, 8 checks) |

## Transaction model

`prepare` copies the immutable base, stages every operation privately, and returns the complete next state plus a delta. The core installs it in its own root swap; that swap is the only financial commit.

- **Admission operations** refuse the whole preparation on failure. These are: bind/amend parent, reserve wave, withdraw never-sent, reconcile, resume.
- **External facts** that fail validation are rolled back to the staging copy taken before the operation. Only a quarantine record and a freeze reason are committed. These are: private frame, original group, correction, transport, native state.
- **Valid facts that reveal a breach** post completely and commit a named deficit.
- **Revision and generation:** the financial revision advances at most once per transition, and only when economics, commitments, reservations, parents or expenditure marks changed. A correction fence advances the dispatch generation.

Existing `CorrectionAccounting` semantics are reused per wallet partition, always on the staged copy. Parent progress is derived once from both partitions under one revision. Grants remain core-owned.

## Fixes recorded in this revision

1. **Seam conflict.** The internal namespace and adapter described above.
2. **Lifetime cash budget replenishment.** Each original execution lineage has an `ExpenditureMark` holding `consumed` (cumulative positive incremental debits) and `head_debit` (the debit of the current head; zero after a bust).
   - On every head transition: `consumed += max(0, new head debit − head_debit)`, then `head_debit = new head debit`. The original consumes its full debit.
   - Parent lifetime cash is retained fees plus the sum of `consumed` over the parent's lineages. Two earlier rules were wrong. max(original, current head) let a downward correction restore capacity. A per-lineage debit high-water mark under-counted re-upward chains.
   - $100 → $200 → $110 consumes $200 of lifetime cash (plus fees). $100 → $200 → $110 → $180 consumes 100 + 100 + 0 + 70 = $270; the high-water rule reported $200. A bust after $100 → $200 keeps $200. Busts, downward corrections, credits and duplicates never replenish it.
   - Each staged operation applies at most one head transition per lineage, so every step is observed. A second correction cannot queue on a lineage until the first replacement is the active head.
   - Both fields are in the canonical state digest. Its tag is now `atlas-ledger-state/2`, so no digest recorded under `/1` can match a `/2` state.
   - Amendments cannot lower a budget below consumed expenditure.
   - An authoritative correction that breaches a budget posts in full and is named as a `PARENT_EXPENDITURE_LIMIT` (or `FEE_LIMIT`) deficit.
3. **Premature liquidity-hold retirement.** A hold now tracks its live remainder and its consumed steps separately. `held_steps` protects both.
   - The live remainder is released only by an explicit terminal **and** complete-history proof.
   - Consumed steps are released only when the union of every consumed fill's publication watermarks is covered: per channel/epoch, using the exact message ordinal, on an available generation.
   - A fill with no watermark makes the union permanently incomplete.
   - A fill observed after complete terminal history was asserted is refused as contradictory.
   - The no-match release requires complete terminal history with zero consumption.
4. **Unbounded fault retention.** Quarantine records and sticky deficit rows coalesce identical repeats (an `occurrences` count). Distinct records are retained up to `FaultRetention::capacity` (256 per table).
   - Further distinct faults are counted in the `*_overflow` fields rather than retained, so totals stay exact.
   - They latch `FAULT_RETENTION_EXHAUSTED`, which keeps admission closed.
   - Valid authoritative facts keep posting while frozen. Quarantined facts never had effects.
   - Freeze reasons come from the closed internal code set. The expenditure and owner maps are bounded one-to-one by retained executions (the 65,536-record correction budget).

## Policy status

| Policy | Status |
|---|---|
| `FEES_ONLY_NO_SETTLEMENT_V1`, `RETAIN_CUMULATIVE_CHARGES_V1`, `ECONOMIC_REVERSAL_PAUSE_V1` | Existing and preserved. Original-group cumulative fees are checked against the catalog fee policy |
| `BROKER_CUMULATIVE_CONSIDERATION_V1` | Validated per original group (`R(T+v)-R(T)`, signed residual) |
| `INDEPENDENT_FILL_INTERVAL_ENVELOPE_V1` | Proposed decision (§15.1); implemented |
| Parent lifetime fee/cash budgets (cumulative positive incremental debits, never replenished), parent margin/gross attribution | Proposed decisions (§9.2); implemented when the mandate carries caps |
| Parent target amendment | Implemented only before any wallet partition has bound the parent. After binding it is refused (`UNSUPPORTED_FINANCIAL_POLICY`), because the existing `CorrectionAccounting` treats `admitted` as immutable. Limit-only amendments are supported |
| CLOSE_INSTRUMENT close rights | Simplified: all same-direction reductions across parents must fit held inventory and cannot reverse direction |
| `LAB_PREMIUM_UPFRONT_V1` (options), `LAB_FX_CURRENCY_POSTINGS_V1` | **Not implemented.** Refused with `UNSUPPORTED_FINANCIAL_POLICY` before authorization |
| `QUANTITY_REPLACEMENT_V1` | **Not implemented.** Quantity-changing replacements are quarantined by the existing validator, and old economics and holds are preserved |
| Multi-currency balance vectors | **Not implemented.** Each wallet has its single configured currency. There is no conversion or cross-wallet funding |
| Participation limits, proxy tracking/transient tolerance (§12), option stress, FX vertex bounds | **Not implemented.** Participation caps are refused at bind/amend. Options and FX are refused before authorization |
| Account recovery join | **Not implemented.** `recover()` fails closed |

Legacy `AccountLimits` keep their per-wallet meaning and are never summed across wallets.

## Missing producer contracts (recovery)

`recover()` needs the following before it can do more than refuse:
1. Session → wallet partition routing in the finance context. Today only the core's `RuntimePolicyV1` routes carry it.
2. An account-wide multi-session consistent cut that joins the futures and broker sessions at one point (§16.2).
3. A reviewed payload schema for `ValidatedFinancialRecovery::canonical`, carrying both wallets':
   - balances, fees and positions;
   - open-order native states;
   - execution lineage, for comparison.
4. A quarantine/deficit clearing transition, with its evidence rules.

Until these exist, freezes are permanent for the run.

## Refusal/fault codes used

Existing codes are reused where they apply. The following codes are new to this module. They need registry/schema registration at integration, mapped to the wire `risk_refused` / `capacity_exceeded` envelope:

| Group | Codes |
|---|---|
| Risk and limits | `INSUFFICIENT_WALLET_CASH`, `FEE_LIMIT`, `MARGIN_LIMIT`, `STRESS_LIMIT`, `GROSS_LIMIT`, `INVENTORY_LIMIT`, `UNCOVERED_SELL`, `CLOSE_INVENTORY_COMMITTED`, `PARENT_PROGRESS_LIMIT`, `PARENT_EXPENDITURE_LIMIT` |
| Policy | `UNSUPPORTED_FINANCIAL_POLICY`, `SETTLEMENT_POLICY_MISMATCH`, `FEE_POLICY_MISMATCH` |
| Order validity and staleness | `INVALID_QUANTITY`, `INVALID_PRICE`, `STALE_PLAN`, `PARENT_VERSION_MISMATCH`, `DISPATCH_FENCED`, `DEADLINE_REACHED` |
| Reconciliation and capacity | `RECONCILIATION_REQUIRED`, `CAPACITY_EXCEEDED`, `RESERVATION_ORPHAN`, `CHILD_CONSERVATION` |
| Integrity and retention | `NATIVE_ECONOMICS_MISMATCH`, `FAULT_RETENTION_EXHAUSTED` |
| Seam/adapter | `CHILD_MAPPING_WITHOUT_RESERVATION`, `CHILD_MAPPING_MISMATCH`, `RESERVATION_PROGRESS_MISMATCH`, `FINANCE_STATE_FOREIGN`, `RUN_IDENTITY`, `KEY_MISMATCH`, `ACCOUNT_RECOVERY_UNAVAILABLE` |
| Liquidity helpers | `HOLD_RETIRED`, `HOLD_CONSUMPTION`, `HOLD_HISTORY_CONTRADICTION` |
| Test only | `INJECTED_FAULT` (context hook) |

## Instrumentation

**`FinanceSnapshot`** exposes:
- Per wallet: recorded cash, charged fees, held debit, held unpaid fees, rounding allowance, held margin, margin envelope, gross envelope, available capacity and active residual.
- Positions.
- Per parent: progress, correction state, and lifetime fees and cash debits per currency.
- Child commitments and reservations.
- Faults: deficits (with occurrences), quarantine (with occurrences), fault-retention overflow, and freeze reasons.
- Policy IDs, retained records and reserved receipt slots.
- Readiness: UNKNOWN, unposted and pending-correction counts, and admission readiness.

**`FinancialCounters`** count committed events. Refusal counts are recorded by the core, because a refused prepare commits nothing.

## Known limits and integration dependencies

- **Source holds:** primitive source holds and conflict locks are core-owned (core-oms §7.2). The liquidity module supplies only pure value types and decisions. The core must:
  - feed each hold its fill watermarks, terminal state and complete-history proof;
  - store the hold.
- **Account-wide fences:** a parent budget breach and a parent progress excess are recorded as deficits, which fence account-wide admission. This is a conservative choice and needs review if a narrower, per-parent fence is wanted.
- **Freezes and corrections:** no quarantine-clearing or recovery transition exists, so freezes persist for the run. Amending a parent target after a correction-accounting partition has bound it needs a reviewed `CorrectionAccounting` extension.
- **State copy cost:** the full state is copied per transaction (the initial bounded strategy). The adapter also projects two snapshots and one content digest per transition. None of this is benchmarked.
