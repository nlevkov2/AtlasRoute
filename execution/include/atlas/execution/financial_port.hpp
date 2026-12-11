// FinancialPortV1: the finance-owned opaque state and pure prepare contract consumed
// by the core transaction boundary (core-oms spec §7.2, ledger-risk spec §5–§6).
//
// Purpose: lets CoreRuntime stage every financial consequence of one ordered input
// (mapping binds, wave reservations, original groups, corrections, native-state
// reservation shrink, never-sent withdrawal, correction reconcile/resume, deficits)
// as an immutable PreparedFinance whose next handle is installed ONLY by the core's
// single nonthrowing root swap. There is no second, separately fallible ledger commit.
//
// Ownership: the financial workstream (ledger/risk) owns the implementation, the
// meaning of balances/positions/fees/reservations and financial deduplication. The
// core owns application order, child native facts, parent demand, grants and source
// holds. This header is the reviewed seam; the core never inspects FinanceState.
// Thread/role: all calls run synchronously on the core thread; implementations must
// not call back into the core, open sockets/files or keep mutable shared state.
// Units: progress Rational in the parent basis; native integer steps; Money 1e-8.
// Bounds: ops per prepare are bounded by the caller's transaction budget.
// Failure/replay: prepare refusal leaves the base handle untouched; replay re-runs
// prepare against identical inputs and must obtain identical digests.
#pragma once
#include <atlas/execution/runtime_types.hpp>
#include <memory>
#include <span>

namespace atlas::execution {

// Finance-defined immutable state. The core only reads revision, digest and the
// finance dispatch generation.
class FinanceState {
public:
  virtual ~FinanceState() = default;
  // Monotone financial revision of this immutable state.
  virtual std::uint64_t revision() const noexcept = 0;
  // Canonical digest of the complete financial state, used in decisions, checkpoints
  // and replay comparison. Equal states must have equal digests across processes.
  virtual ContentHash digest() const noexcept = 0;
  // Finance-owned dispatch generation: advanced by finance when a correction makes
  // unsent work stamped with the older generation invalid. The core echoes it in
  // WithdrawNeverSent/ReconcileCorrection only when it holds the matching proof (see
  // those operations). Implementations without such a gate return a constant.
  virtual std::uint64_t dispatch_generation() const noexcept = 0;
};
using FinanceStateHandle = std::shared_ptr<const FinanceState>;

enum class FinanceOpKind : std::uint8_t {
  bind_parent = 1,
  bind_child = 2,
  reserve_wave = 3,
  apply_original_group = 4,
  apply_correction = 5,
  apply_native_state = 6,
  withdraw_never_sent = 7,
  reconcile_reservations = 8,
  reconcile_correction = 9,
  explicit_resume = 10,
  record_fault_deficit = 11,
  amend_parent = 12,
  apply_transport = 13
};

// Exact transaction key (spec §7.2 FinancialTxnKey).
struct FinancialTxnKey {
  RunId run;
  BootId boot;
  CommandId input;
  std::uint64_t commit_step{};
  FinanceOpKind kind{};
  ContentHash semantic;
};

// Immutable mandate/config mapping of an engine-owned parent.
struct BindParentMapping {
  ParentId parent;
  c::Mandate mandate{};
  Side direction{};
  std::optional<InstrumentId> instrument;
  BasisId basis;
  Rational target;
  std::uint64_t config_version{};
  c::ParentLimits limits;
  std::int64_t deadline_ns{};
};
// Accepted configuration amendment of a PAUSED parent (target/limits only).
struct AmendParentMapping {
  ParentId parent;
  Rational target;
  std::uint64_t config_version{};
  c::ParentLimits limits;
};
// Frozen child mapping (spec §4.1 FrozenChildMapping); cannot overwrite an accepted child.
struct BindChildMapping {
  ChildId child;
  ParentId parent;
  WaveId wave;
  InstrumentId instrument;
  QuantityDomain domain{};
  c::AccountScope wallet{};
  Side side{};
  std::int64_t quantity{};
  OrderLimit limit;
  Rational progress_per_native;
  ContentHash accepted_semantics;
  std::uint64_t mapping_version{};
};
// One child's maximum independently fillable commitment inside a wave reservation.
struct ChildCommitment {
  ChildId child;
  InstrumentId instrument;
  c::AccountScope wallet{};
  Side side{};
  std::int64_t maximum_quantity{};
  OrderLimit limit;
  Rational progress_per_native;
  // Native time in force: finance validates it against the catalog and keeps DAY
  // (broker) commitments across schedule bins.
  TimeInForce tif{};
};
// All-or-nothing account-wide wave reservation (spec §7.2 ReserveWave).
struct ReserveWave {
  ReservationId reservation;
  ParentId parent;
  WaveId wave;
  std::vector<ChildCommitment> children;
  Rational maximum_progress;
  // Parent's remaining AVAILABLE/IN_PLANNING grant authority after this wave consumes
  // its progress (exact, >= 0): finance includes it in the parent progress envelope.
  Rational unspent_grants_after;
};
// Complete economic group with retained hash (spec §8.2). Finance classifies it from
// its retained correction lineage: an original posts once; a replacement whose
// association is absent is quarantined (delta.quarantined) and a replacement whose
// association is pending completes that correction atomically.
struct ApplyOriginalGroup {
  ChildId child;
  wire::EconomicGroup group;
  ContentHash content;
  c::AccountScope scope{}; // wallet partition of the child's frozen mapping
};
// Correction association. A replacement group is delivered separately as an
// ApplyOriginalGroup (finance classifies it against the pending association).
struct ApplyCorrection {
  ChildId child;
  wire::Correction association;
  c::AccountScope scope{};
};
// Validated native order state; finance may shrink the reservation only with proof.
// The core is the only private-report decoder: finance receives typed facts, never a
// raw gateway frame to re-decode.
struct ApplyNativeState {
  ChildId child;
  std::int64_t historical{};
  std::int64_t maximum_still_fillable{};
  bool terminal{};
  bool economics_complete{};
  c::AccountScope scope{};
};
// Certified zero-byte withdrawal: no byte/capability remains outstanding. `attempt`
// and `evidence_kind` are present when a transport outcome is the proof; both are
// absent for a permit revoked before any claim (no attempt ever existed).
// `acknowledged_generation` is the finance dispatch generation of the base state:
// a per-child zero-byte proof is valid whatever the generation, because no work of
// this child can start afterwards.
struct WithdrawNeverSent {
  ChildId child;
  ActivationId activation;
  std::string evidence;
  std::optional<c::AttemptId> attempt;
  std::optional<c::TransportOutcomeKind> evidence_kind;
  std::uint64_t acknowledged_generation{};
};
// Final (non-provisional) transport observation of a child's attempt that may have
// put bytes on the wire. Finance latches send uncertainty; it releases nothing.
struct ApplyTransport {
  ChildId child;
  c::AttemptId attempt;
  c::TransportOutcomeKind kind{};
};
// Correction reconciliation (existing CorrectionAccounting.reconcile semantics).
// `acknowledged_generation` is the finance dispatch generation of the base state; the
// core sends it only after its own guards prove that no commitment of the parent is
// unresolved and no account fence is open, i.e. nothing stamped with an older
// generation can still start.
struct ReconcileCorrection {
  ParentId parent;
  std::uint64_t acknowledged_generation{};
  bool live_children_reconciled{};
  bool public_holds_reconciled{};
};
// Explicit resume; equality with the deadline is refused (spec §7.2).
struct ExplicitResume {
  ParentId parent;
  std::int64_t now_ns{};
};
// Authoritative external facts revealing a deficit; never authorizes new risk.
struct RecordFaultDeficit {
  std::optional<ParentId> parent;
  std::string code;
};
using FinanceOperation =
    std::variant<BindParentMapping, AmendParentMapping, BindChildMapping, ReserveWave,
                 ApplyOriginalGroup, ApplyCorrection, ApplyNativeState, WithdrawNeverSent,
                 ReconcileCorrection, ExplicitResume, RecordFaultDeficit, ApplyTransport>;

// Context supplied with every prepare (spec §7.2 FinancialContext).
struct FinancialContext {
  ContentHash config_hash, catalog_hash, profile_hash;
  std::int64_t effective_ns{};
  std::uint64_t transaction_byte_budget = 4u << 20;
};

// Per-child economics derived once by finance (absolute values after the operation).
struct ChildEconomics {
  ChildId child;
  std::int64_t historical{}, economic{};
  Rational economic_progress, historical_progress;
  Money cumulative_fees;
  bool changed{};
};
// Per-parent finance-validated contribution totals.
struct ParentContribution {
  ParentId parent;
  Rational confirmed, historical;
  std::uint64_t accounting_revision{};
};
struct ReservationSummary {
  ReservationId reservation;
  ParentId parent;
  Rational maximum_progress;
  bool released{};
};
struct CorrectionStatus {
  ParentId parent;
  c::CorrectionState state{};
  bool resume_required{};
  bool fence_unsent{};
};
// Proposed contributions/reservations/deficits/fence scope (spec §7.2 FinancialDelta).
struct FinancialDelta {
  std::vector<ChildEconomics> children;
  std::vector<ParentContribution> parents;
  std::vector<ReservationSummary> reservations;
  std::vector<CorrectionStatus> corrections;
  std::vector<std::string> deficits;
  // Parents whose uncommitted authority finance withdraws (risk breach/deficit): the
  // core marks them deficient, supersedes their job and returns their grant in the SAME
  // commit. Committed activations stay under their existing reservations.
  std::vector<ParentId> fenced_parents;
  // Every op was an already-applied identity: the prepared result must carry the
  // unchanged base revision (the core refuses a duplicate that advances it).
  bool duplicate{};
  bool quarantined{};
  bool account_fence{};
  // Reason of a quarantine, empty unless `quarantined`: exactly one code, so the value is
  // deterministic and bounded. An integrity quarantine (the fact was rolled back) carries
  // the finance refusal code of its FIRST quarantined operation in operation order (for
  // example EXECUTION_HISTORY_GAP for history above the original order); a replacement
  // retained ahead of its association, which posts nothing and is not an integrity fault,
  // carries kReplacementBeforeAssociation. The core uses it as the detail of its
  // `execution.quarantined` event.
  std::string quarantine_code;
};
// quarantine_code of a replacement group retained ahead of its correction association
// (core-oms "Replacement-first": quarantine the replacement, post nothing).
inline constexpr const char *kReplacementBeforeAssociation = "REPLACEMENT_BEFORE_ASSOCIATION";
// Immutable staged financial result. Move-only: one identity commits at most once.
struct PreparedFinance {
  FinancialTxnKey key;
  std::uint64_t base_revision{}, new_revision{};
  FinanceStateHandle next;
  ContentHash digest;
  FinancialDelta delta;
  PreparedFinance() = default;
  PreparedFinance(PreparedFinance &&) noexcept = default;
  PreparedFinance &operator=(PreparedFinance &&) noexcept = default;
  PreparedFinance(const PreparedFinance &) = delete;
  PreparedFinance &operator=(const PreparedFinance &) = delete;
};
// Stable financial refusal code/path.
struct FinancialError {
  std::string code, path, detail;
  bool retryable{};
};
// Validated gateway account recovery joined by finance (spec §10.1).
struct ValidatedFinancialRecovery {
  SessionKey session;
  wire::RecoveryCut cut{};
  wire::Bytes canonical;
};

class FinancialPort {
public:
  virtual ~FinancialPort() = default;
  // Stage ops from one immutable base; no externally visible mutation or callback.
  virtual Result<PreparedFinance, FinancialError>
  prepare(const FinanceStateHandle &base, const FinancialTxnKey &key,
          std::uint64_t expected_revision, std::span<const FinanceOperation> ops,
          const FinancialContext &context) const = 0;
  // Check key, base revision/hash, bounds and digest before core installation.
  virtual c::Check validate(const PreparedFinance &prepared,
                            const FinanceStateHandle &base) const = 0;
  // Owned immutable account view of both wallets at one revision.
  virtual c::AccountRiskSnapshot snapshot(const FinanceStateHandle &base) const = 0;
  // Validate complete gateway recovery joined to engine mappings; no additive repost.
  virtual Result<PreparedFinance, FinancialError>
  recover(const FinanceStateHandle &base, const ValidatedFinancialRecovery &recovery) const = 0;
  // Return the proposed delta of a prepared result; never publishes it.
  virtual const FinancialDelta &describe(const PreparedFinance &prepared) const = 0;
};

// Stable spelling of a finance operation kind for journal/trace records.
const char *finance_op_name(FinanceOpKind kind) noexcept;
// Map an operation alternative to its kind for transaction keys.
FinanceOpKind finance_op_kind(const FinanceOperation &op) noexcept;
} // namespace atlas::execution
