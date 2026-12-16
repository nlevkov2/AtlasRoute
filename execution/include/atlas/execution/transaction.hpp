// CoreTransaction: stage OMS rows, grants, jobs, holds, outbox, idempotency, events and
// the prepared financial state, then install all of it with one nonthrowing root swap
// (core-oms spec §7.3; ledger-risk spec §6.1).
//
// Purpose: every ordered input is applied inside exactly one CoreTransaction. Staging
// copies the committed root once (rows are shared immutable pointers, so the copy is
// pointer-sized per row) and clones only touched rows.
// Copy-on-write ownership: a touched row is cloned into a freshly allocated, genuinely
// non-const object owned by the transaction's staging tables (shared_ptr<Row>); the
// staged root's map receives a read-only alias (shared_ptr<const Row>) of that same
// object. Mutation always goes through the transaction's non-const owner, so no object
// that was created const is ever modified and staging needs no const_cast. Rows reachable from
// any published root were either allocated by an earlier transaction that has since
// released its mutable owner, or are shared untouched with the base: commit() drops
// every mutable owner, so a published row is immutable for the rest of its life. Financial
// consequences are prepared through FinancialPort against the staged finance handle; chained
// prepares within one transaction are allowed because nothing is visible until commit. Any
// refusal/arithmetic/allocation failure throws Refusal *before* commit and the staged
// root is discarded, leaving the previous OMS, progress, grant, reservation and
// financial state untouched. commit() only moves a shared_ptr (noexcept): adoption of
// the prepared finance handle as part of that root is the ONLY financial commit.
// Ownership: core thread. Finance reviews the interface but never sees CoreState.
// Bounds: outbox/event/table capacity is checked during staging, never at install.
// Replay: identical inputs produce identical staged roots and digests.
#pragma once
#include <atlas/execution/core_state.hpp>
#include <stdexcept>

namespace atlas::execution {

// Pre-commit refusal carrying a stable code; the staged root is discarded.
struct Refusal {
  std::string code, detail;
};
// Throw a Refusal when `condition` is false.
void require(bool condition, const char *code, const char *detail = "");
// Unwrap a checked arithmetic result or refuse with ARITHMETIC.
template <class T> T exact(Result<T> value) {
  if (!value)
    throw Refusal{"ARITHMETIC", numeric_error_name(value.error())};
  return value.value();
}
// Exact helpers over Rational that refuse on overflow.
Rational radd(Rational a, Rational b);
Rational rsub(Rational a, Rational b);
Rational rmul(Rational a, Rational b);
Rational rint(std::int64_t value);

class CoreTransaction {
public:
  // Begin staging one input against the committed root at admission `admission`.
  CoreTransaction(const std::shared_ptr<const CoreState> &base, const RuntimePolicyV1 &policy,
                  const FinancialPort &finance, const CoreInput &input, std::uint64_t admission,
                  std::int64_t effective_ns);
  // Staged root (mutable during staging only).
  CoreState &next() noexcept { return *next_; }
  // Read-only view of the staged root for guard evaluation.
  const CoreState &next() const noexcept { return *next_; }
  const CoreState &base() const noexcept { return *base_; }
  const RuntimePolicyV1 &policy() const noexcept { return policy_; }
  const CoreInput &input() const noexcept { return input_; }
  std::int64_t now() const noexcept { return effective_ns_; }
  std::uint64_t commit_seq() const noexcept { return admission_ + 1; }

  // Read-only row lookup in the staged root.
  const ParentRow *find_parent(const ParentId &id) const;
  const ChildRow *find_child(const ChildId &id) const;
  const WaveRow *find_wave(const WaveId &id) const;
  const GrantRow *find_grant(const GrantId &id) const;
  const JobRow *find_job(const JobId &id) const;
  const SessionRow *find_session(const SessionKey &key) const;
  // Mutable clone of an existing row (cloned once per transaction).
  ParentRow &parent(const ParentId &id);
  ChildRow &child(const ChildId &id);
  WaveRow &wave(const WaveId &id);
  GrantRow &grant(const GrantId &id);
  JobRow &job(const JobId &id);
  SessionRow &session(const SessionKey &key);
  // Insert a brand-new row; refuses on duplicate identity.
  ParentRow &insert(ParentRow row);
  ChildRow &insert(ChildRow row);
  WaveRow &insert(WaveRow row);
  GrantRow &insert(GrantRow row);
  JobRow &insert(JobRow row);

  // Allocate never-reused run-local identities from the manifest prefix per domain.
  ParentId new_parent();
  ChildId new_child();
  GrantId new_grant();
  JobId new_job();
  WaveId new_wave();
  ReservationId new_reservation();
  CommandId new_command();
  ActivationId new_activation();

  // Prepare finance ops against the staged handle; refuses with the finance code.
  const FinancialDelta &finance(std::vector<FinanceOperation> ops);
  // True when at least one finance prepare changed the staged handle.
  bool finance_changed() const noexcept { return finance_changed_; }
  // Parents finance fenced in any prepare of this transaction (applied by maintenance).
  const std::set<ParentId> &finance_fenced() const noexcept { return finance_fenced_; }
  // Most recent staged delta (empty when no prepare ran).
  const FinancialDelta &last_delta() const noexcept { return last_delta_; }

  // Stage a committed effect; returns its effect id.
  std::uint64_t effect(EffectBody body);
  // Stage one public event in this commit.
  void event(std::string kind, std::optional<ParentId> parent, std::optional<ChildId> child,
             std::string detail = {});
  // Arm/cancel a timer in the staged registry; arm overflow refuses.
  void arm(TimerKind kind, const std::array<std::uint8_t, 16> &entity, std::int64_t deadline_ns);
  void disarm(TimerKind kind, const std::array<std::uint8_t, 16> &entity);
  // Effects staged by this transaction, in ordinal order.
  const std::vector<std::uint64_t> &staged_effects() const noexcept { return effects_; }
  // Classification override for duplicates/no-ops that still commit bookkeeping.
  DecisionKind kind = DecisionKind::committed;
  std::string code = "OK";

  // Install the staged root. Nonthrowing: performs only pointer moves and releases the
  // transaction's mutable row owners, after which every row of the root is immutable.
  std::shared_ptr<const CoreState> commit() noexcept;

  // Mutable owners of rows staged by this transaction (copy-on-write tables).
  template <class Id, class Row, class Order = std::less<Id>>
  using Staged = std::map<Id, std::shared_ptr<Row>, Order>;

private:
  std::shared_ptr<const CoreState> base_;
  std::shared_ptr<CoreState> next_;
  const RuntimePolicyV1 &policy_;
  const FinancialPort &finance_;
  const CoreInput &input_;
  std::uint64_t admission_;
  std::int64_t effective_ns_;
  Staged<ParentId, ParentRow> staged_parents_;
  Staged<ChildId, ChildRow> staged_children_;
  Staged<WaveId, WaveRow> staged_waves_;
  Staged<GrantId, GrantRow> staged_grants_;
  Staged<JobId, JobRow> staged_jobs_;
  Staged<SessionKey, SessionRow, SessionOrder> staged_sessions_;
  std::vector<std::uint64_t> effects_;
  std::uint32_t ordinal_{};
  bool finance_changed_ = false;
  std::set<ParentId> finance_fenced_;
  FinancialDelta last_delta_;
  std::uint32_t prepare_count_{};
};
} // namespace atlas::execution
