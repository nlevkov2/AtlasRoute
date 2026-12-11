// Implementation of the FinancialPortV1 production adapter (see ledger_financial_port.hpp).
//
// The adapter owns no financial rule: every balance, fee, reservation, risk and correction
// decision is made by ledger::LedgerEngine on a private copy. This file only translates the
// canonical vocabulary, enforces seam-level identity/consistency checks that the internal
// engine cannot see (bind/reserve pairing, context hashes, canonical child fields), and maps
// results back. Any translation inconsistency refuses the WHOLE preparation (fail closed).
#include <algorithm>
#include <atlas/execution/ledger_financial_port.hpp>
#include <sstream>

namespace atlas::execution {
namespace {
using R = Result<PreparedFinance, FinancialError>;

// Seam-level refusal raised while translating canonical operations.
struct Translation {
  FinancialError error;
};
// Throw a non-retryable seam refusal.
[[noreturn]] void reject(std::string code, std::string path, std::string detail) {
  throw Translation{{std::move(code), std::move(path), std::move(detail), false}};
}
// Map an internal structured refusal to the canonical stable code/path/detail form.
FinancialError canonical_error(const ledger::LedgerError &error) {
  const auto &row = error.primary;
  std::ostringstream detail;
  detail << "scope=" << row.scope << ";row=" << row.row << ";unit=" << row.unit
         << ";requested=" << row.requested_or_worst << ";available=" << row.available_or_limit
         << ";revision=" << row.revision << ";rows=" << error.rows.size();
  return {row.code, row.path, detail.str(), row.retryability == ledger::Retryability::retryable};
}
// A canonical Money limit is "absent" when it names no currency (default-constructed).
std::optional<Money> cap(const Money &value) {
  if (value.unit.value() == 0)
    return std::nullopt;
  return value;
}
// Participation limits are not implemented by the ledger: refuse before authorization
// rather than silently ignore them. Price guards and residual tolerance are enforced by the
// core/planner (core-oms planning_coordinator) and are not financial postings.
void require_supported_limits(const c::ParentLimits &limits, const char *path) {
  if (limits.participation_cap != Rational{})
    reject("UNSUPPORTED_FINANCIAL_POLICY", path, "participation limits are not implemented");
}
// Exact product of an integer step count and a rational per-step progress.
Rational progress_of(std::int64_t steps, const Rational &per_native) {
  const auto count = Rational::make(steps);
  if (!count)
    reject("OVERFLOW", "/reserve/children/maximum_quantity", "step count");
  const auto value = multiply(count.value(), per_native);
  if (!value)
    reject("OVERFLOW", "/reserve/maximum_progress", "progress product");
  return value.value();
}
// Exact sum helper for seam checks.
Rational plus(const Rational &a, const Rational &b) {
  const auto value = add(a, b);
  if (!value)
    reject("OVERFLOW", "/reserve/maximum_progress", "progress sum");
  return value.value();
}

// Translates one canonical operation list into internal operations.
class Translator {
public:
  // Bind to the internal base state (for catalog/child lookups only; never mutated).
  explicit Translator(const ledger::LedgerState &base) : base_(base) {}

  // Translate every op in order; BindChildMapping must precede its ReserveWave.
  std::vector<ledger::LedgerOperation> run(std::span<const FinanceOperation> ops) {
    for (const auto &op : ops)
      std::visit([&](const auto &value) { translate(value); }, op);
    if (!binds_.empty())
      reject("CHILD_MAPPING_WITHOUT_RESERVATION", "/bind_child",
             "every frozen child mapping must be reserved in the same transition");
    return std::move(out_);
  }

private:
  // Engine-owned mandate with lifetime/usage caps from the canonical limits.
  void translate(const BindParentMapping &op) {
    require_supported_limits(op.limits, "/bind_parent/limits/participation");
    ledger::ParentMandate p;
    p.id = op.parent;
    p.basis = op.basis;
    p.mandate = op.mandate;
    p.direction = op.direction;
    p.instrument = op.instrument;
    p.admitted = op.target;
    p.deadline_ns = op.deadline_ns;
    p.lifetime_fee_cap = cap(op.limits.lifetime_fees);
    p.lifetime_cash_cap = cap(op.limits.cash);
    p.margin_cap = cap(op.limits.margin);
    p.gross_cap = cap(op.limits.gross);
    p.mapping_version = op.config_version;
    out_.push_back(ledger::BindParentMapping{p});
  }
  // Paused-parent amendment: target/limits only.
  void translate(const AmendParentMapping &op) {
    require_supported_limits(op.limits, "/amend_parent/limits/participation");
    out_.push_back(ledger::AmendParent{op.parent, op.target, cap(op.limits.lifetime_fees),
                                       cap(op.limits.cash), cap(op.limits.margin),
                                       cap(op.limits.gross), op.config_version});
  }
  // Frozen child mapping: retained until its wave reservation joins it.
  void translate(const BindChildMapping &op) {
    if (binds_.contains(op.child) || base_.children.contains(op.child))
      reject("EXECUTION_IDENTITY_CONFLICT", "/bind_child/child", "child mapping already bound");
    binds_.emplace(op.child, op);
  }
  // Join every child commitment with its frozen mapping and cross-check every shared field;
  // the wave progress must equal the exact sum of child maxima (one reservation, one M).
  void translate(const ReserveWave &op) {
    ledger::ReserveWave wave{op.reservation, op.parent, op.wave, {}, op.unspent_grants_after};
    Rational total;
    for (const auto &child : op.children) {
      const auto found = binds_.find(child.child);
      if (found == binds_.end())
        reject("CHILD_PARENT_MAPPING", "/reserve/children/child", "child has no frozen mapping");
      const auto bind = found->second;
      binds_.erase(found);
      if (bind.parent != op.parent || bind.wave != op.wave || bind.instrument != child.instrument ||
          bind.wallet != child.wallet || bind.side != child.side ||
          bind.quantity != child.maximum_quantity || !(bind.limit == child.limit) ||
          bind.progress_per_native != child.progress_per_native)
        reject("CHILD_MAPPING_MISMATCH", "/reserve/children",
               "commitment disagrees with its frozen mapping");
      const auto *spec = base_.catalog->find(child.instrument);
      if (spec && spec->quantity.domain != bind.domain)
        reject("UNIT_MISMATCH", "/bind_child/domain", "quantity domain differs from catalog");
      total = plus(total, progress_of(child.maximum_quantity, child.progress_per_native));
      wave.children.push_back({child.child, child.wallet, child.instrument, child.side, child.tif,
                               child.limit, child.maximum_quantity, child.progress_per_native,
                               bind.accepted_semantics});
    }
    if (total != op.maximum_progress)
      reject("RESERVATION_PROGRESS_MISMATCH", "/reserve/maximum_progress",
             "wave progress must equal the exact sum of child maxima");
    out_.push_back(std::move(wave));
  }
  // Complete group; the canonical child must be the group's own child identity.
  void translate(const ApplyOriginalGroup &op) {
    if (op.group.child_id != op.child.bytes())
      reject("CHILD_PARENT_MAPPING", "/original_group/child", "group names another child");
    out_.push_back(ledger::ApplyOriginalGroup{op.scope, op.group, op.content.bytes});
  }
  // Association only; a replacement arrives as its own ApplyOriginalGroup.
  void translate(const ApplyCorrection &op) {
    if (op.association.child_id != op.child.bytes())
      reject("CHILD_PARENT_MAPPING", "/correction/child", "association names another child");
    out_.push_back(ledger::ApplyCorrection{op.scope, op.association, std::nullopt, std::nullopt});
  }
  // Core-validated native counts in the child's own wallet.
  void translate(const ApplyNativeState &op) {
    const auto child = base_.children.find(op.child);
    if (child != base_.children.end() && child->second.scope != op.scope)
      reject("CHILD_PARENT_MAPPING", "/native_state/scope", "child belongs to another wallet");
    out_.push_back(ledger::ApplyNativeState{op.child, op.historical, op.maximum_still_fillable,
                                            op.terminal, op.economics_complete});
  }
  // Zero-byte withdrawal: transport proof (attempt + kind) or permit revoked before claim.
  void translate(const WithdrawNeverSent &op) {
    if (op.evidence.empty() || op.attempt.has_value() != op.evidence_kind.has_value())
      reject("RECONCILIATION_REQUIRED", "/withdraw/evidence", "incomplete zero-byte evidence");
    const auto certificate = op.activation.hex() + ":" + op.evidence;
    if (op.attempt)
      out_.push_back(ledger::WithdrawNeverSent{op.child, op.attempt, *op.evidence_kind,
                                               op.acknowledged_generation, certificate});
    else // no attempt ever existed: equivalent to rejected before any send
      out_.push_back(ledger::WithdrawNeverSent{op.child, std::nullopt,
                                               c::TransportOutcomeKind::rejected_before_send,
                                               std::nullopt, certificate});
  }
  // Final transport observation: latches send uncertainty only.
  void translate(const ApplyTransport &op) {
    out_.push_back(ledger::ApplyTransport{op.child, op.attempt, op.kind});
  }
  // Existing correction reconcile at the finance dispatch generation echoed by the core.
  void translate(const ReconcileCorrection &op) {
    out_.push_back(ledger::ReconcileCorrection{op.parent, op.acknowledged_generation,
                                               op.live_children_reconciled,
                                               op.public_holds_reconciled});
  }
  // Explicit resume strictly before the deadline.
  void translate(const ExplicitResume &op) {
    out_.push_back(ledger::ExplicitResume{op.parent, op.now_ns});
  }
  // Authoritative external fault as a sticky (bounded, coalescing) deficit row.
  void translate(const RecordFaultDeficit &op) {
    if (op.code.empty())
      reject("SCHEMA_TYPE", "/fault_deficit/code", "fault deficit needs a stable code");
    out_.push_back(ledger::RecordFaultDeficit{
        ledger::refusal(op.code, "/core/fault_deficit", op.parent ? "PARENT" : "ACCOUNT",
                        op.parent ? op.parent->hex() : std::string{}, "", Rational{}, Rational{},
                        ledger::Retryability::after_reconciliation, base_.revision)});
  }

  const ledger::LedgerState &base_;
  std::map<ChildId, BindChildMapping> binds_;
  std::vector<ledger::LedgerOperation> out_;
};

// Charged cumulative fees per child across both partitions (scale-8 coefficients).
std::map<ChildId, Money> child_fees(const ledger::LedgerState &s) {
  std::map<ChildId, Money> out;
  for (const auto &[scope, wallet] : s.wallets) {
    (void)scope;
    const auto &st = wallet.state();
    for (const auto &[execution, entry] : st.executions) {
      (void)execution;
      const auto child = ChildId::parse(id_hex(entry.original.child_id));
      if (!child)
        continue;
      auto &slot = out.try_emplace(child.value(), Money{0, st.cash.unit}).first->second;
      const auto sum = checked_add(slot.coefficient, entry.charged_fee);
      if (!sum)
        reject("OVERFLOW", "/delta/children/fees", "fee sum");
      slot.coefficient = sum.value();
    }
  }
  return out;
}
// Absolute economics of one child from its partition mapping, or nullopt if unbound.
std::optional<ChildEconomics> economics(const ledger::LedgerState &s, const ChildId &id,
                                        const std::map<ChildId, Money> &fees) {
  const auto child = s.children.find(id);
  if (child == s.children.end())
    return std::nullopt;
  const auto &mappings = s.wallets.at(child->second.scope).state().children;
  const auto mapping = mappings.find(id);
  if (mapping == mappings.end())
    return std::nullopt;
  const auto historical = static_cast<std::int64_t>(mapping->second.historical_quantity);
  const auto economic = static_cast<std::int64_t>(mapping->second.economic_quantity);
  ChildEconomics out;
  out.child = id;
  out.historical = historical;
  out.economic = economic;
  out.economic_progress = progress_of(economic, child->second.progress_per_native);
  out.historical_progress = progress_of(historical, child->second.progress_per_native);
  const auto fee = fees.find(id);
  out.cumulative_fees = fee == fees.end()
                            ? Money{0, s.wallets.at(child->second.scope).state().cash.unit}
                            : fee->second;
  out.changed = true;
  return out;
}
// Remaining maximum progress of a reservation and whether it is financially resolved.
ReservationSummary summary(const ledger::LedgerState &s, const ledger::ReservationRecord &r) {
  ReservationSummary out{
      r.id, r.parent, {}, r.status == ledger::ReservationStatus::financially_resolved};
  for (const auto &child : r.children) {
    const auto &record = s.children.at(child);
    out.maximum_progress = plus(out.maximum_progress, progress_of(ledger::remaining_maximum(record),
                                                                  record.progress_per_native));
  }
  return out;
}
// Projection of the canonical delta from the two internal states and the internal delta.
// quarantined covers both integrity quarantines and replacements awaiting association, and
// quarantine_code names which (the first integrity code, else the replacement wait);
// account_fence is set only for integrity quarantines, deficits and new freeze reasons;
// fenced_parents carries the ledger's per-parent authority withdrawals.
FinancialDelta project(const ledger::LedgerHandle &base_handle,
                       const ledger::LedgerHandle &next_handle,
                       const ledger::LedgerDelta &internal) {
  const auto &base = *base_handle;
  const auto &next = *next_handle;
  FinancialDelta out;
  out.duplicate = !internal.operations.empty() &&
                  std::all_of(internal.operations.begin(), internal.operations.end(), [](auto &o) {
                    return o.outcome == ledger::OperationOutcome::duplicate_noop;
                  });
  // A real integrity quarantine (fee policy mismatch, identity conflict, stale head...): the
  // fact was rolled back and the account must be fenced until explicit recovery. The
  // ledger records operations in operation-index order, so the first quarantined one is a
  // deterministic single reason.
  const auto first_quarantine =
      std::find_if(internal.operations.begin(), internal.operations.end(),
                   [](auto &o) { return o.outcome == ledger::OperationOutcome::quarantined; });
  const bool integrity_quarantine = first_quarantine != internal.operations.end();
  // A legitimate replacement retained ahead of its association posts nothing and is reported
  // as canonical "quarantined" (contract), but it is ordinary correction sequencing: the
  // parent is already fenced by its pending_group correction state, so no account fence.
  bool pending_replacement = false;
  for (const auto &[scope, wallet] : next.wallets)
    for (const auto &[execution, group] : wallet.state().replacements) {
      (void)group;
      if (!base.wallets.at(scope).state().replacements.contains(execution))
        pending_replacement = true;
    }
  out.quarantined = integrity_quarantine || pending_replacement;
  // One reason per delta: the integrity code wins over the (non-fault) replacement wait.
  if (integrity_quarantine)
    out.quarantine_code = first_quarantine->code;
  else if (pending_replacement)
    out.quarantine_code = kReplacementBeforeAssociation;
  // Parents whose uncommitted authority finance withdraws (correction fence or parent
  // breach/deficit), as computed by the ledger for this transition.
  out.fenced_parents = internal.fenced_parents;
  const auto fees_before = child_fees(base), fees_after = child_fees(next);
  for (const auto &[id, child] : next.children) {
    (void)child;
    const auto after = economics(next, id, fees_after);
    const auto before = economics(base, id, fees_before);
    if (after &&
        (!before || before->historical != after->historical ||
         before->economic != after->economic || before->cumulative_fees != after->cumulative_fees))
      out.children.push_back(*after);
  }
  const auto base_view = ledger::LedgerEngine::snapshot(base_handle);
  const auto next_view = ledger::LedgerEngine::snapshot(next_handle);
  for (const auto &p : next_view.parents) {
    const auto old = std::find_if(base_view.parents.begin(), base_view.parents.end(),
                                  [&](const auto &b) { return b.parent == p.parent; });
    const bool existed = old != base_view.parents.end();
    if (!existed || old->confirmed != p.confirmed || old->historical != p.historical)
      out.parents.push_back({p.parent, p.confirmed, p.historical, next.revision});
    if (!existed || old->correction_state != p.correction_state ||
        old->resume_required != p.resume_required)
      if (existed || p.correction_state != c::CorrectionState::none || p.resume_required)
        out.corrections.push_back(
            {p.parent, p.correction_state, p.resume_required, p.resume_required});
  }
  for (const auto &[id, record] : next.reservations) {
    const auto now = summary(next, record);
    const auto old = base.reservations.find(id);
    if (old == base.reservations.end()) {
      out.reservations.push_back(now);
      continue;
    }
    const auto then = summary(base, old->second);
    if (then.maximum_progress != now.maximum_progress || then.released != now.released)
      out.reservations.push_back(now);
  }
  // New deficits, and repeats of a coalesced sticky fault, are reported for account fencing.
  for (const auto &row : next.deficits) {
    const auto old = std::find(base.deficits.begin(), base.deficits.end(), row);
    if (old == base.deficits.end() || old->occurrences != row.occurrences)
      out.deficits.push_back(row.row.code);
  }
  const bool new_freeze =
      std::any_of(next.freeze_reasons.begin(), next.freeze_reasons.end(),
                  [&](const auto &reason) { return !base.freeze_reasons.contains(reason); });
  // Account fence: integrity quarantine, any new deficit, or a newly latched freeze reason.
  out.account_fence = integrity_quarantine || !out.deficits.empty() || new_freeze;
  return out;
}
// Field-wise transaction key equality (the canonical key has no operator==).
bool same_key(const FinancialTxnKey &a, const FinancialTxnKey &b) {
  return a.run == b.run && a.boot == b.boot && a.input == b.input &&
         a.commit_step == b.commit_step && a.kind == b.kind && a.semantic == b.semantic;
}
} // namespace

// Wrap an internal state and compute its canonical content digest once.
LedgerFinanceState::LedgerFinanceState(ledger::LedgerHandle state, LedgerPortBinding binding,
                                       std::optional<Provenance> provenance)
    : state_(std::move(state)), binding_(binding), provenance_(std::move(provenance)),
      digest_(ledger::LedgerEngine::digest(*state_)) {}
// Monotone financial revision.
std::uint64_t LedgerFinanceState::revision() const noexcept { return state_->revision; }
// Canonical content digest computed at construction.
ContentHash LedgerFinanceState::digest() const noexcept { return digest_; }
// Ledger dispatch generation (correction fences).
std::uint64_t LedgerFinanceState::dispatch_generation() const noexcept {
  return state_->dispatch_generation;
}

// Initial canonical handle: the internal two-wallet state bound to the run hashes.
Result<FinanceStateHandle, FinancialError>
LedgerFinancialPort::initial(RunId run, LedgerPortBinding binding,
                             std::shared_ptr<const Catalog> catalog, AccountLimits limits,
                             Money futures_cash, Money broker_cash,
                             std::map<InstrumentId, std::int64_t> futures_positions,
                             std::map<InstrumentId, std::int64_t> broker_positions,
                             std::vector<ledger::LinearRiskRow> rows) {
  using H = Result<FinanceStateHandle, FinancialError>;
  auto made = ledger::LedgerEngine::initial(run, binding.config_hash, std::move(catalog), limits,
                                            futures_cash, broker_cash, std::move(futures_positions),
                                            std::move(broker_positions), std::move(rows));
  if (!made)
    return H::failure(canonical_error(made.error()));
  return FinanceStateHandle(
      std::make_shared<LedgerFinanceState>(made.value(), binding, std::nullopt));
}

// Downcast a canonical handle to this implementation (nullptr for a foreign state).
const LedgerFinanceState *LedgerFinancialPort::inspect(const FinanceStateHandle &handle) noexcept {
  return dynamic_cast<const LedgerFinanceState *>(handle.get());
}

// Bind, translate, stage through the internal engine, then wrap and project.
R LedgerFinancialPort::prepare(const FinanceStateHandle &base, const FinancialTxnKey &key,
                               std::uint64_t expected_revision,
                               std::span<const FinanceOperation> ops,
                               const FinancialContext &context) const {
  const auto *from = inspect(base);
  if (!from)
    return R::failure(
        {"FINANCE_STATE_FOREIGN", "/base", "base is not a ledger finance state", false});
  const auto &binding = from->binding();
  if (!(context.config_hash == binding.config_hash) ||
      !(context.catalog_hash == binding.catalog_hash) ||
      !(context.profile_hash == binding.profile_hash))
    return R::failure(
        {"RUN_IDENTITY", "/context", "context hashes differ from the bound run", false});
  if (expected_revision != from->revision())
    return R::failure({"STALE_PLAN", "/expected_revision", "base revision changed", true});
  std::vector<ledger::LedgerOperation> internal;
  try {
    internal = Translator(from->ledger()).run(ops);
  } catch (const Translation &refused) {
    return R::failure(refused.error);
  }
  ledger::LedgerTxnKey ledger_key{key.run,
                                  key.boot,
                                  key.commit_step,
                                  key.commit_step,
                                  "kind:" + std::to_string(static_cast<int>(key.kind)) +
                                      ":input:" + key.input.hex(),
                                  key.semantic};
  auto ledger_context = ledger::ledger_context(from->ledger().configuration, context.effective_ns);
  if (context.transaction_byte_budget > SIZE_MAX)
    return R::failure({"CAPACITY_EXCEEDED", "/context/byte_budget", "budget too large", false});
  ledger_context.byte_budget = static_cast<std::size_t>(context.transaction_byte_budget);
  auto staged =
      ledger::LedgerEngine::prepare(from->handle(), std::move(ledger_key), expected_revision,
                                    std::move(internal), ledger_context);
  if (!staged)
    return R::failure(canonical_error(staged.error()));
  const auto &next_state = *staged.value().next();
  FinancialDelta delta;
  try {
    delta = project(from->handle(), staged.value().next(),
                    ledger::LedgerEngine::describe(staged.value()));
  } catch (const Translation &refused) {
    return R::failure(refused.error);
  }
  PreparedFinance out;
  out.key = key;
  out.base_revision = from->revision();
  // A pure duplicate, or a transition with identical state content, keeps the base handle
  // and revision (the core refuses a duplicate that advances the revision). Duplicate
  // counters are recorded by the core's decision record, not by a new finance state.
  if (delta.duplicate || ledger::LedgerEngine::digest(next_state) == from->digest()) {
    if (next_state.revision != from->revision() && !delta.duplicate)
      return R::failure({"FINANCE_REVISION", "/prepared", "revision moved without change", false});
    out.new_revision = out.base_revision;
    out.next = base;
    out.digest = from->digest();
    out.delta = std::move(delta);
    return R(std::move(out));
  }
  auto next = std::make_shared<LedgerFinanceState>(
      staged.value().next(), binding, LedgerFinanceState::Provenance{from->digest(), key});
  out.new_revision = next->revision();
  out.digest = next->digest();
  out.next = std::move(next);
  out.delta = std::move(delta);
  return R(std::move(out));
}

// The preparation must extend exactly `base`: same implementation, revision, base digest,
// key and an untampered next-state digest. A duplicate must be the base itself.
c::Check LedgerFinancialPort::validate(const PreparedFinance &prepared,
                                       const FinanceStateHandle &base) const {
  const auto *from = inspect(base);
  const auto *next = inspect(prepared.next);
  if (!from || !next)
    return c::invalid("FINANCE_STATE_FOREIGN", "/prepared", "not a ledger finance state");
  if (prepared.base_revision != from->revision())
    return c::invalid("STALE_PREPARED", "/prepared/base_revision", "base revision changed");
  if (prepared.new_revision != next->revision() || !(prepared.digest == next->digest()))
    return c::invalid("HASH_MISMATCH", "/prepared/digest", "prepared digest/revision mismatch");
  if (prepared.next == base)
    return prepared.new_revision == prepared.base_revision
               ? c::Check(true)
               : c::invalid("FINANCE_REVISION", "/prepared", "unchanged state advanced revision");
  const auto &provenance = next->provenance();
  if (!provenance || !(provenance->base_digest == from->digest()))
    return c::invalid("STALE_PREPARED", "/prepared/base", "prepared from another base state");
  if (!same_key(provenance->key, prepared.key))
    return c::invalid("KEY_MISMATCH", "/prepared/key", "prepared under another transaction key");
  if (prepared.new_revision < prepared.base_revision ||
      prepared.new_revision > prepared.base_revision + 1)
    return c::invalid("FINANCE_REVISION", "/prepared/new_revision", "revision must advance once");
  if (!(ledger::LedgerEngine::digest(next->ledger()) == next->digest()))
    return c::invalid("HASH_MISMATCH", "/prepared/next", "next state content digest mismatch");
  return true;
}

// Existing shared planner contract: separate wallet balances, never summed.
c::AccountRiskSnapshot LedgerFinancialPort::snapshot(const FinanceStateHandle &base) const {
  const auto *from = inspect(base);
  return from ? ledger::LedgerEngine::account_snapshot(from->handle()) : c::AccountRiskSnapshot{};
}

// Fail closed. A joined account recovery needs producer contracts that do not exist yet:
// (1) the session -> wallet partition routing in the finance context (only the core's
// RuntimePolicyV1 routes know it); (2) an account-wide multi-session consistent cut joining
// the futures and broker sessions at one point (ledger-risk §16.2); (3) a reviewed recovery
// payload schema for ValidatedFinancialRecovery::canonical that carries both wallets'
// balances, fees, positions, open-order native states and execution lineage for comparison;
// and (4) a quarantine/deficit clearing transition with its evidence rules. Refusing keeps
// every commitment, hold and fence intact; nothing is reposted.
R LedgerFinancialPort::recover(const FinanceStateHandle &base,
                               const ValidatedFinancialRecovery &recovery) const {
  (void)recovery;
  if (!inspect(base))
    return R::failure(
        {"FINANCE_STATE_FOREIGN", "/base", "base is not a ledger finance state", false});
  return R::failure({"ACCOUNT_RECOVERY_UNAVAILABLE", "/recover",
                     "missing producer contracts: session->wallet routing, account-wide "
                     "multi-session cut (ledger-risk 16.2), reviewed recovery payload schema, "
                     "quarantine/deficit clearing transition",
                     false});
}

// The canonical delta of a prepared result.
const FinancialDelta &LedgerFinancialPort::describe(const PreparedFinance &prepared) const {
  return prepared.delta;
}
} // namespace atlas::execution
