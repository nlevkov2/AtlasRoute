// Core-owned authoritative financial state and its staged transition engine
// (ledger-risk §§5-10, 13; core-oms §7.2 FinancialPortV1).
//
// Naming/ownership boundary: everything here lives in the INTERNAL namespace
// atlas::execution::ledger. The canonical integration seam (FinanceState, FinancialPort,
// PreparedFinance, FinanceOperation, ...) is owned by the core/OMS workstream in
// execution/include/atlas/execution/financial_port.hpp and is NOT redefined here; the
// production adapter (ledger_financial_port.hpp) implements that contract on top of this
// engine. Keeping distinct names prevents ODR/ambiguity conflicts when both are linked.
//
// Purpose and ownership:
//   LedgerState is the ONE financial authority inside atlas-engine for the single LAB account:
//   wallet balances (FUTURES and BROKER kept separate), signed leaf positions, charged fees,
//   settlement residuals, execution lineage and dedup history, frozen child->parent progress
//   mappings, per-child financial commitments (reservations, receipt-ahead holds, UNKNOWN send
//   uncertainty), deficits and quarantine/freeze causes. It is immutable once published and is
//   referenced by a LedgerHandle stored in the core root.
//
//   LedgerEngine::prepare stages every consequence of an ordered operation list on a PRIVATE
//   copy of the base state and returns a move-only PreparedLedger holding the complete next
//   handle and a LedgerDelta. Nothing is visible until the core adopts `next` in its own
//   nonthrowing root swap together with OMS lifecycle, grants, source holds and outbox; that
//   adoption is the only financial commit. A refused admission returns an error and no state.
//   Valid external facts are never refused for revealing a deficit: they post completely and
//   commit a named deficit. Malformed/conflicting facts commit only a quarantine/freeze record.
//
// Reuse of existing machinery (no second posting reducer):
//   Execution lineage, original/correction/replacement/fragment handling, hashes, retained
//   fees, positions and settlement cash remain the existing CorrectionAccounting semantics.
//   LedgerState holds one CorrectionAccounting value per wallet partition and stages calls on
//   the copied value only; there is no live owner whose mutation precedes an OMS step. Parent
//   progress is derived ONCE here from both partitions' active heads under one revision, so a
//   parent spanning futures and broker has one accounting record (partitions are sub-structures
//   of one immutable state, not independently mutating owners). Grants remain core-owned.
//
// Policies (implemented): FEES_ONLY_NO_SETTLEMENT_V1, RETAIN_CUMULATIVE_CHARGES_V1 (validated
// against the catalog fee policy on every original group), ECONOMIC_REVERSAL_PAUSE_V1,
// BROKER_CUMULATIVE_CONSIDERATION_V1 (cumulative cent rounding validated per original group),
// INDEPENDENT_FILL_INTERVAL_ENVELOPE_V1. Not implemented (refused before authorization or
// quarantined on receipt): option premiums, FX currency postings, QUANTITY_REPLACEMENT_V1,
// multi-currency balance vectors beyond each wallet's single configured currency, account-wide
// multi-session recovery cuts, FIFO analytical cost basis.
//
// Bounds: copying the full state per transaction is the documented initial bounded-correctness
// strategy (ledger-risk §13.1); record/byte retention follows the existing 65,536-record /
// 32 MiB CorrectionAccounting budgets and the future-receipt slot reservation (§13.2).
// Thread ownership: prepare/validate/snapshot are pure functions of immutable handles and may
// run only on the core thread for mutation purposes (they never mutate shared state).
#pragma once
#include <atlas/execution/correction_accounting.hpp>
#include <atlas/execution/financial_policy.hpp>
#include <atlas/execution/reservations.hpp>
#include <atlas/execution/risk.hpp>
#include <set>
#include <variant>

namespace atlas::execution::ledger {

// Transaction identity supplied by the core (core-oms §7.2).
struct LedgerTxnKey {
  RunId run;
  BootId boot;
  std::uint64_t input_id{}, core_seq{};
  std::string operation;
  ContentHash semantic_digest;
};
// Engine-owned admitted mandate and its lifetime/usage limits. Money caps are keyed by their
// own currency and apply across both wallets as budgets (never as funding sources).
struct ParentMandate {
  ParentId id;
  BasisId basis;
  c::Mandate mandate{};
  Side direction{};
  std::optional<InstrumentId> instrument; // named instrument for close/listed-strategy mandates
  Rational admitted;
  std::int64_t deadline_ns = INT64_MAX;
  std::optional<Money> lifetime_fee_cap, lifetime_cash_cap, margin_cap, gross_cap;
  std::uint64_t mapping_version = 1;
  bool operator==(const ParentMandate &) const = default;
};
// One concrete native child the core intends to authorize in a wave.
struct ChildIntent {
  ChildId child;
  c::AccountScope scope{};
  InstrumentId instrument;
  Side side{};
  TimeInForce tif{};
  OrderLimit limit;        // order-entry coefficient at the instrument pricing scale
  std::int64_t quantity{}; // native target steps
  Rational progress_per_native;
  ContentHash accepted_semantics;
};

struct BindParentMapping {
  ParentMandate parent;
};
// All-or-nothing account-wide reservation of a wave. `unspent_grants_after` is the core's
// remaining AVAILABLE/IN_PLANNING grant authority for the parent after consuming this wave.
struct ReserveWave {
  ReservationId reservation;
  ParentId parent;
  WaveId wave;
  std::vector<ChildIntent> children;
  Rational unspent_grants_after;
};
// One complete LAB private-report frame (order report, execution fragment or correction).
// `history_complete` is the gateway/OMS proof that no report gap precedes it.
struct ApplyPrivateFrame {
  c::AccountScope scope{};
  wire::Bytes frame;
  bool history_complete = true;
};
// Typed original group (already assembled) with its complete-carrier content hash.
struct ApplyOriginalGroup {
  c::AccountScope scope{};
  wire::EconomicGroup group;
  wire::Hash hash{};
};
// Correction association plus optional complete replacement group.
struct ApplyCorrection {
  c::AccountScope scope{};
  wire::Correction association;
  std::optional<wire::EconomicGroup> replacement;
  std::optional<wire::Hash> replacement_hash;
};
// I/O owner's send outcome for an attempt of `child`.
struct ApplyTransport {
  ChildId child;
  c::AttemptId attempt;
  c::TransportOutcomeKind kind{};
};
// Release a child proven never started. Two evidence forms are accepted:
//   * ledger-observed attempt + the current ledger dispatch generation (both present), or
//   * core-certified zero-byte withdrawal (canonical WithdrawNeverSent): attempt and
//     generation absent, `certificate` non-empty. The core owns transport certainty and
//     dispatch fences in that form; the ledger still refuses any child with venue/posted
//     history or a recorded possibly-started attempt.
struct WithdrawNeverSent {
  ChildId child;
  std::optional<c::AttemptId> attempt;
  c::TransportOutcomeKind evidence{};
  std::optional<std::uint64_t> acknowledged_generation;
  std::string certificate;
};
// Core-validated native order counts (canonical ApplyNativeState). `native_historical` is the
// venue's cumulative filled native steps; `economics_complete` is the core's explicit proof
// that every such step has a validated posted economic group and no report gap precedes it.
// A terminal state without that proof keeps the conservative unposted allowance.
struct ApplyNativeState {
  ChildId child;
  std::int64_t native_historical{}, maximum_still_fillable{};
  bool terminal = false, economics_complete = false;
};
// Accepted configuration amendment of a PAUSED parent: target/limits only. A target below
// C+M or a lifetime budget below consumed expenditure is refused (ledger-risk §9.2, §15).
struct AmendParent {
  ParentId parent;
  Rational admitted;
  std::optional<Money> lifetime_fee_cap, lifetime_cash_cap, margin_cap, gross_cap;
  std::uint64_t mapping_version{};
};
// Existing correction reconcile, using the ledger-wide dispatch generation.
struct ReconcileCorrection {
  ParentId parent;
  std::uint64_t acknowledged_generation{};
  bool live_children_reconciled = false, public_holds_reconciled = false;
};
// Explicit resume; strictly before deadline (core-oms §7.2 tightens equality to refusal).
struct ExplicitResume {
  ParentId parent;
  std::int64_t now_ns{};
};
// Authoritative external fault that must be represented as a sticky deficit.
struct RecordFaultDeficit {
  FinancialRefusal row;
};
using LedgerOperation =
    std::variant<BindParentMapping, ReserveWave, ApplyPrivateFrame, ApplyOriginalGroup,
                 ApplyCorrection, ApplyTransport, WithdrawNeverSent, ReconcileCorrection,
                 ExplicitResume, RecordFaultDeficit, ApplyNativeState, AmendParent>;

struct LedgerContext {
  ContentHash configuration;
  std::int64_t effective_clock_ns{};
  std::size_t byte_budget = 4u * 1024u * 1024u; // core-oms ordinary transition output bound
  std::size_t max_operations = 64;
  // Test-only fault injection: refuse after this many operations were staged (LR-10).
  std::optional<std::size_t> inject_failure_after;
};
// Default context bound to a configuration and effective clock (all budgets at defaults).
inline LedgerContext ledger_context(ContentHash configuration, std::int64_t clock_ns = 0) {
  LedgerContext context;
  context.configuration = configuration;
  context.effective_clock_ns = clock_ns;
  return context;
}

struct DeficitRow {
  FinancialRefusal row;
  std::uint64_t originating_input{}, revision{};
  bool sticky = false; // RecordFaultDeficit rows persist until explicit recovery
  // Repeated identical sticky faults coalesce into one retained row (bounded retention).
  std::uint64_t occurrences = 1;
  // Identity for coalescing/persistence: occurrence counts and provenance are excluded.
  bool operator==(const DeficitRow &other) const {
    return row.code == other.row.code && row.row == other.row.row && row.scope == other.row.scope &&
           row.requested_or_worst == other.row.requested_or_worst && sticky == other.sticky;
  }
};
struct QuarantineRecord {
  std::uint64_t input_id{}; // first input that produced this (scope, code, path, digest)
  c::AccountScope scope{};
  std::string code, path;
  ContentHash input_digest;
  std::uint64_t occurrences = 1; // identical repeats coalesce instead of growing the table
};
// Bounded fault retention (finding: quarantine/sticky deficits must not grow without limit).
// Distinct records are retained up to `capacity`; identical repeats only bump occurrences.
// Past capacity, further distinct faults are COUNTED (never silently dropped from the
// totals), FAULT_RETENTION_EXHAUSTED is latched as a freeze reason and admission stays closed
// until explicit recovery. Financial effects of valid facts are never discarded: quarantined
// facts never had effects (they are rolled back), and valid facts keep posting while frozen.
struct FaultRetention {
  std::size_t capacity = 256; // per table: quarantine records, sticky deficit rows
  std::uint64_t quarantine_overflow{}, deficit_overflow{};
  bool exhausted = false;
  bool operator==(const FaultRetention &) const = default;
};
// Lifetime cash expenditure of one original execution lineage (ledger-risk §9.2). `consumed`
// is the cumulative sum of positive incremental debits over the lineage's head sequence:
// the original debit, plus every upward step measured from the head current at that time.
// A downward correction, bust or credit only lowers `head_debit` and never reduces
// `consumed`, so it never replenishes the parent's lifetime cash budget; a later upward
// correction then consumes its full increment again from that lower head. Example:
// $100 -> $200 -> $110 -> $180 consumes 100 + 100 + 0 + 70 = $270 (not the $200 maximum).
struct ExpenditureMark {
  ParentId parent;
  CurrencyId currency;
  Rational consumed;   // whole currency units, >= 0, monotonically non-decreasing
  Rational head_debit; // debit of the current head; zero once the lineage is busted
  bool operator==(const ExpenditureMark &) const = default;
};
struct ExecutionOwner {
  c::AccountScope scope{};
  ChildId child;
  bool operator==(const ExecutionOwner &) const = default;
};
// Committed-event counters (gauges are derived in snapshots). Refusals are counted by the
// core because a refused prepare commits nothing.
struct FinancialCounters {
  std::uint64_t originals_posted{}, economic_duplicates{}, identity_conflicts{}, quarantines{},
      corrections_applied{}, never_sent_releases{}, terminal_releases{}, reservations_committed{},
      deficits_recorded{};
  bool operator==(const FinancialCounters &) const = default;
};

struct LedgerState {
  RunId run;
  ContentHash configuration;
  std::shared_ptr<const Catalog> catalog;
  AccountLimits limits;
  std::uint64_t revision = 1, dispatch_generation = 1;
  std::uint64_t receipt_capacity = 65536;
  std::int64_t correction_headroom = 8;
  std::map<c::AccountScope, CorrectionAccounting> wallets;
  std::map<ParentId, ParentMandate> parents;
  std::map<ChildId, CommitmentRecord> children;
  std::map<ReservationId, ReservationRecord> reservations;
  std::map<ExecutionId, ExecutionOwner> execution_owners;
  std::map<CommandId, ExecutionOwner> correction_owners;
  std::vector<LinearRiskRow> rows;
  std::vector<DeficitRow> deficits;
  std::vector<QuarantineRecord> quarantine;
  std::set<std::string> freeze_reasons; // closed internal code vocabulary (bounded)
  FaultRetention retention;
  std::map<ExecutionId, ExpenditureMark> expenditure;
  FinancialCounters counters;
};
using LedgerHandle = std::shared_ptr<const LedgerState>;

struct PositionDelta {
  c::AccountScope scope{};
  InstrumentId instrument;
  std::int64_t before{}, after{};
};
struct CashDelta {
  c::AccountScope scope{};
  CurrencyId currency;
  std::int64_t cash_before{}, cash_after{}, fees_before{}, fees_after{}; // Money coefficients
};
struct ChildDelta {
  ChildId child;
  std::int64_t posted_before{}, posted_after{}, remaining_before{}, remaining_after{};
};
struct ParentDelta {
  ParentId parent;
  Rational confirmed_before, confirmed_after, historical_after, remaining_after;
  c::CorrectionState correction_state{};
  bool resume_required = false;
};
enum class OperationOutcome : std::uint8_t {
  applied = 1,
  duplicate_noop = 2,
  quarantined = 3,
  no_financial_effect = 4
};
struct OperationResult {
  std::size_t index{};
  OperationOutcome outcome{};
  std::string code; // quarantine reason or empty
};
// Proposed changes for staging OMS state (core-oms §7.2 describe()).
struct LedgerDelta {
  std::uint64_t base_revision{}, new_revision{}, base_generation{}, new_generation{};
  std::vector<OperationResult> operations;
  std::vector<PositionDelta> positions;
  std::vector<CashDelta> cash;
  std::vector<ChildDelta> children;
  std::vector<ParentDelta> parents;
  std::vector<ReservationId> changed_reservations;
  std::vector<ParentId> fenced_parents; // core must revoke their uncommitted grants
  std::vector<DeficitRow> deficits;
  std::vector<std::string> freeze_reasons;
  bool financial_changed = false;
};

// Move-only prepared transition; committing it is the core's root swap of `next()`.
class PreparedLedger {
public:
  PreparedLedger(PreparedLedger &&) noexcept = default;
  PreparedLedger &operator=(PreparedLedger &&) noexcept = default;
  PreparedLedger(const PreparedLedger &) = delete;
  PreparedLedger &operator=(const PreparedLedger &) = delete;
  // The transaction key this preparation is bound to.
  const LedgerTxnKey &key() const noexcept { return key_; }
  // The immutable base handle the preparation was staged from.
  const LedgerHandle &base() const noexcept { return base_; }
  // The complete next state to adopt in the core root swap.
  const LedgerHandle &next() const noexcept { return next_; }
  // Semantic digest over key, revisions and delta summary.
  const ContentHash &digest() const noexcept { return digest_; }

private:
  friend class LedgerEngine;
  PreparedLedger() = default;
  LedgerTxnKey key_;
  LedgerHandle base_, next_;
  LedgerDelta delta_;
  ContentHash digest_;
};

struct WalletProjection {
  c::AccountScope scope{};
  CurrencyId currency;
  Rational recorded_cash, charged_fees, held_debit, held_unpaid_fees, rounding_allowance,
      held_margin, margin_upper, gross_upper, available, active_residual;
};
struct ChildFinancialProjection {
  CommitmentRecord commitment;
  Rational unposted_progress, venue_progress;
  bool financial_complete = false;
};
struct ParentFinancialProjection {
  ParentId parent;
  Rational admitted, confirmed, historical, venue_fillable_progress, unposted_progress, residual,
      excess;
  // Lifetime consumption per currency: charged fees and the per-lineage cumulative positive
  // incremental cash debits (never summed across currencies; credits, refunds, downward
  // corrections and busts never reduce them).
  std::map<CurrencyId, Rational> lifetime_fees, lifetime_cash_debits;
  c::CorrectionState correction_state{};
  bool resume_required = false;
};
struct FinanceSnapshot {
  RunId run;
  std::uint64_t revision{}, dispatch_generation{};
  std::vector<std::string_view> policies;
  std::vector<WalletProjection> wallets;
  std::map<PositionKey, std::int64_t> positions;
  std::vector<ParentFinancialProjection> parents;
  std::vector<ChildFinancialProjection> children;
  std::vector<ReservationRecord> reservations;
  std::vector<DeficitRow> deficits;
  std::vector<QuarantineRecord> quarantine;
  std::vector<std::string> freeze_reasons;
  FaultRetention retention;
  FinancialCounters counters;
  std::uint64_t receipt_slots_reserved{}, retained_records{}, receipt_capacity{};
  std::uint64_t unknown_children{}, pending_corrections{}, unposted_children{};
  bool admission_open = false;
};

class LedgerEngine {
public:
  // Build the immutable initial state: separate futures/broker wallets with their configured
  // starting cash and seeded native holdings, the legacy per-wallet limits and scenario rows.
  static Result<LedgerHandle, LedgerError>
  initial(RunId run, ContentHash configuration, std::shared_ptr<const Catalog> catalog,
          AccountLimits limits, Money futures_cash, Money broker_cash,
          std::map<InstrumentId, std::int64_t> futures_positions,
          std::map<InstrumentId, std::int64_t> broker_positions,
          std::vector<LinearRiskRow> rows = {});
  // Stage `ops` in order on a private copy of `base`. Pure: no externally visible mutation.
  static Result<PreparedLedger, LedgerError> prepare(const LedgerHandle &base, LedgerTxnKey key,
                                                     std::uint64_t expected_revision,
                                                     std::vector<LedgerOperation> ops,
                                                     LedgerContext context);
  // Check the preparation still binds to `base` (identity, revision, digest) before adoption.
  static c::Check validate(const PreparedLedger &prepared, const LedgerHandle &base);
  // Return the proposed changes for staging OMS state; never publishes anything.
  static const LedgerDelta &describe(const PreparedLedger &prepared) noexcept;
  // Owned immutable projection of both wallets, positions, commitments and readiness.
  static FinanceSnapshot snapshot(const LedgerHandle &base);
  // Canonical digest of the COMPLETE state content (not its history): equal states have
  // equal digests in every process; used by the canonical FinanceState::digest().
  static ContentHash digest(const LedgerState &state);
  // Planner-facing account snapshot in the existing shared contract shape.
  static c::AccountRiskSnapshot account_snapshot(const LedgerHandle &base);
  // Pure Risk.evaluate: current account plus every existing commitment plus `proposed`.
  static Result<RiskEnvelope, LedgerError> evaluate(const LedgerHandle &base,
                                                    const std::vector<ChildIntent> &proposed);
};
} // namespace atlas::execution::ledger
