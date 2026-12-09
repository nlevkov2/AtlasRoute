// Implementation of the core-owned financial state transitions (see ledger.hpp).
//
// Structure of prepare():
//   1. bind to the exact base handle/revision/run and bounded operation budget;
//   2. copy the immutable base into a private staging state (initial bounded strategy);
//   3. apply each operation: admission operations refuse the WHOLE preparation on failure;
//      external facts that fail validation are rolled back to the pre-operation staging copy
//      and replaced by a quarantine/freeze record (economics, commitments and holds preserved);
//   4. resynchronize commitments with posted history, recompute parent progress and deficits,
//      verify every conservation/retention invariant on the complete candidate;
//   5. advance the financial revision once iff effective financial state changed, and produce
//      the LedgerDelta and digest. The base handle is never touched.
//
// The existing CorrectionAccounting partitions are only ever called on the staging copy.
#include <algorithm>
#include <atlas/execution/ledger.hpp>
#include <sstream>

namespace atlas::execution::ledger {
namespace {
// Admission refusal: aborts preparation with no state.
struct Refuse {
  LedgerError error;
};
// External-fact validation failure: rolls back the operation and records quarantine.
struct Quarantine {
  std::string code, path;
};

// Convert checked arithmetic failure into a deterministic quarantine/refusal code.
template <class T> T must(Result<T> value, const char *path = "/ledger") {
  if (!value)
    throw Quarantine{numeric_error_name(value.error()), path};
  return value.value();
}
// Exact integer rational.
Rational q(std::int64_t value) { return must(Rational::make(value)); }
// Checked unsigned increment for retention counters (no wraparound).
Result<std::uint64_t> checked_add_u64(std::uint64_t a, std::uint64_t b) {
  if (a > UINT64_MAX - b)
    return Result<std::uint64_t>::failure(NumericError::overflow);
  return a + b;
}
// Scale-8 Money coefficient to whole currency units.
Rational money(std::int64_t coefficient) { return must(from_scaled(coefficient, 8)); }
// Typed identity from an opaque wire ID.
template <class T> T typed(const wire::Id &bytes) {
  return must(T::parse(id_hex(bytes)), "/identity");
}
// Throw an admission refusal with a single primary row.
[[noreturn]] void refuse(FinancialRefusal row) { throw Refuse{{row, {row}}}; }
// Throw an admission refusal for a simple code/path with retryability.
[[noreturn]] void refuse(const char *code, const char *path, Retryability retry,
                         std::uint64_t revision, std::string scope = "ACCOUNT") {
  refuse(refusal(code, path, std::move(scope), "", "", Rational{}, Rational{}, retry, revision));
}
// Convert an existing contracts::Check failure into an admission refusal.
void require_admission(const c::Check &check, Retryability retry, std::uint64_t revision) {
  if (!check)
    refuse(refusal(check.error().code, check.error().path, "ACCOUNT", "", "", Rational{},
                   Rational{}, retry, revision));
}
// Convert an existing contracts::Check failure on an external fact into quarantine.
void require_fact(const c::Check &check) {
  if (!check)
    throw Quarantine{check.error().code, check.error().path};
}

// Total progress currently confirmed for a parent across both wallet partitions.
Rational confirmed_progress(const LedgerState &s, ParentId parent, bool historical = false) {
  Rational total;
  for (const auto &[scope, wallet] : s.wallets) {
    (void)scope;
    const auto it = wallet.state().parents.find(parent);
    if (it != wallet.state().parents.end())
      total = must(add(total, historical ? it->second.historical : it->second.confirmed));
  }
  return total;
}
// Remaining venue-fillable and receipt-unposted progress for a parent (the two classes of M).
std::pair<Rational, Rational> remaining_progress(const LedgerState &s, ParentId parent) {
  Rational venue, unposted;
  for (const auto &[id, child] : s.children) {
    (void)id;
    if (child.parent != parent)
      continue;
    venue = must(add(venue, must(multiply(child.progress_per_native, q(child.venue_remaining)))));
    unposted =
        must(add(unposted, must(multiply(child.progress_per_native, q(child.unposted_allowance)))));
  }
  return {venue, unposted};
}
// Aggregate correction state of a parent: the most restrictive across partitions.
std::pair<c::CorrectionState, bool> correction_state(const LedgerState &s, ParentId parent) {
  auto state = c::CorrectionState::none;
  bool resume = false;
  for (const auto &[scope, wallet] : s.wallets) {
    (void)scope;
    const auto it = wallet.state().parents.find(parent);
    if (it == wallet.state().parents.end())
      continue;
    resume = resume || it->second.resume_required;
    const auto rank = [](c::CorrectionState v) {
      switch (v) {
      case c::CorrectionState::pending_group:
        return 3;
      case c::CorrectionState::reconciling:
        return 2;
      case c::CorrectionState::reconciled:
        return 1;
      case c::CorrectionState::none:
        return 0;
      }
      return 0;
    };
    if (rank(it->second.correction_state) > rank(state))
      state = it->second.correction_state;
  }
  return {state, resume};
}

// Selected posting policy or refusal (admission) for an instrument in a wallet.
PostingPolicy policy_for(const LedgerState &s, const InstrumentSpec &spec, c::AccountScope scope,
                         std::uint64_t revision) {
  auto policy = select_posting_policy(*s.catalog, spec, scope);
  if (!policy) {
    auto row = policy.error();
    row.revision = revision;
    refuse(row);
  }
  return policy.value();
}

// Build one independent commitment vector at the child's full remaining maximum.
CommitmentVector commitment_vector(const LedgerState &s, const CommitmentRecord &child) {
  const auto *spec = s.catalog->find(child.instrument);
  if (!spec)
    throw Quarantine{"UNKNOWN_REFERENCE", "/child/instrument"};
  const auto policy = select_posting_policy(*s.catalog, *spec, child.scope);
  if (!policy)
    throw Quarantine{policy.error().code, policy.error().path};
  const auto remaining = remaining_maximum(child);
  const std::int64_t sign = child.side == Side::buy ? 1 : -1;
  CommitmentVector out;
  out.child = child.child;
  out.parent = child.parent;
  out.scope = child.scope;
  out.currency = spec->currency;
  // An atomic native fill moves every flattened leaf by the signed definition ratio; the
  // strategy summary itself is never an additional holding.
  for (const auto &leaf : spec->flattened_exposure)
    out.maximum_change.push_back(
        {leaf.instrument,
         must(checked_mul(must(checked_mul(sign, remaining)), leaf.signed_contract_ratio))});
  // Unpaid fees: charged fees correspond to F(posted historical); the worst remaining charge
  // is at the full remaining maximum because F is monotone.
  out.maximum_unpaid_fee =
      must(remaining_fee_bound(*policy.value().fee, *spec, child.posted_historical, remaining));
  if (policy.value().role == PostingRole::broker_consideration && remaining > 0) {
    // Buy debit at the accepted limit (fills only at or better); a sale's expected proceeds
    // fund nothing, not even its own fee. One minor unit covers cumulative cent rounding.
    if (child.side == Side::buy)
      out.maximum_debit = must(exact_consideration(*spec, remaining, child.limit_price));
    // One minor unit of the settlement currency (USD: 0.01), matching the existing hold.
    out.rounding_allowance =
        must(from_scaled(1, policy.value().currency->posting_scale), "/currency/posting_scale");
    if (child.side == Side::sell) {
      out.covered_sale_instrument = child.instrument;
      out.covered_sale_steps = remaining;
    }
  }
  out.maximum_progress = must(multiply(child.progress_per_native, q(remaining)));
  return out;
}

// Assemble the account-wide risk input from committed state plus optional extra commitments.
RiskInput risk_input(const LedgerState &s, const std::vector<CommitmentVector> &extra = {}) {
  RiskInput in;
  in.catalog = s.catalog.get();
  in.limits = s.limits;
  in.rows = s.rows;
  in.revision = s.revision;
  for (const auto &[scope, wallet] : s.wallets) {
    for (const auto &[instrument, steps] : wallet.state().positions)
      if (steps != 0)
        in.positions[{scope, instrument}] = steps;
    in.wallets.push_back({scope, wallet.state().cash.unit, money(wallet.state().cash.coefficient),
                          money(wallet.state().fees.coefficient)});
  }
  for (const auto &[id, child] : s.children) {
    (void)id;
    if (remaining_maximum(child) > 0)
      in.commitments.push_back(commitment_vector(s, child));
  }
  in.commitments.insert(in.commitments.end(), extra.begin(), extra.end());
  return in;
}

// Count retained identity records plus reserved future-receipt slots (§13.2).
std::pair<std::uint64_t, std::uint64_t> receipt_usage(const LedgerState &s) {
  std::uint64_t retained = 0, reserved = 0;
  std::map<ChildId, std::int64_t> groups;
  for (const auto &[scope, wallet] : s.wallets) {
    (void)scope;
    const auto &st = wallet.state();
    retained += st.executions.size() + st.applied.size() + st.pending.size() +
                st.replacements.size() + st.fragments.size();
    for (const auto &[execution, entry] : st.executions) {
      (void)execution;
      ++groups[typed<ChildId>(entry.original.child_id)];
    }
  }
  for (const auto &[id, child] : s.children) {
    // A resolved child (no remaining commitment) has returned its unused slots once.
    if (remaining_maximum(child) == 0)
      continue;
    const auto used = groups.contains(id) ? groups.at(id) : 0;
    if (child.receipt_slots > used)
      reserved += static_cast<std::uint64_t>(child.receipt_slots - used);
  }
  return {retained, reserved};
}

// Unsigned cash debit posted by one group head: the sum of its rounded settlement rows when
// that sum is negative (a purchase), else zero (credits never count as expenditure).
Rational group_debit(const wire::EconomicGroup &group) {
  std::int64_t posted = 0;
  for (const auto &row : group.settlements.value)
    posted = must(checked_add(posted, row.rounded.amount));
  return posted < 0 ? money(must(checked_mul(posted, -1))) : Rational{};
}

// Lifetime expenditure of a parent per currency: retained charged fees (never refunded) plus,
// unless fees_only, the consumed cash debits of every execution lineage it owns, summed per
// lineage. Each lineage's `consumed` is its cumulative positive incremental debit (see
// update_expenditure), so $100 -> $200 -> $110 consumes $200, $100 -> $200 -> $110 -> $180
// consumes $270, a bust keeps what was already consumed, and a refund, credit or downward
// correction restores nothing.
std::map<CurrencyId, Rational> parent_expenditure(const LedgerState &s, ParentId parent,
                                                  bool fees_only) {
  std::map<CurrencyId, Rational> out;
  for (const auto &[scope, wallet] : s.wallets) {
    (void)scope;
    const auto &st = wallet.state();
    for (const auto &[execution, entry] : st.executions) {
      (void)execution;
      const auto child = st.children.find(typed<ChildId>(entry.original.child_id));
      if (child == st.children.end() || child->second.parent != parent)
        continue;
      auto &slot = out[st.cash.unit];
      slot = must(add(slot, money(entry.charged_fee)));
    }
  }
  if (fees_only)
    return out;
  for (const auto &[execution, mark] : s.expenditure) {
    (void)execution;
    if (mark.parent != parent)
      continue;
    auto &slot = out[mark.currency];
    slot = must(add(slot, mark.consumed));
  }
  return out;
}

// Advance the lineage expenditure marks of one partition to its current heads. Called after
// every staged economic operation; one operation applies at most one head transition per
// lineage (a second correction cannot queue on a lineage until the first replacement is the
// active head), so every head the lineage ever had is observed and every step is accounted.
// Rule: consumed += max(0, new head debit - previous head debit); head_debit = new head debit.
void update_expenditure(LedgerState &s, c::AccountScope scope) {
  const auto &st = s.wallets.at(scope).state();
  for (const auto &[execution, entry] : st.executions) {
    const auto child = st.children.find(typed<ChildId>(entry.original.child_id));
    if (child == st.children.end())
      throw Quarantine{"CHILD_PARENT_MAPPING", "/expenditure/child"};
    // A bust clears the active head (and is terminal), leaving no debit at the head.
    const auto head = entry.active ? group_debit(*entry.active) : Rational{};
    // A new lineage starts with its original as the first head: the original debit is
    // consumed in full, then the transition below accounts for any head already beyond it.
    const auto first = group_debit(entry.original);
    auto [mark, inserted] = s.expenditure.try_emplace(
        execution, ExpenditureMark{child->second.parent, st.cash.unit, first, first});
    // Owner/currency of a lineage are immutable; a change is an integrity fault.
    if (!inserted &&
        (mark->second.parent != child->second.parent || mark->second.currency != st.cash.unit))
      throw Quarantine{"EXECUTION_IDENTITY_CONFLICT", "/expenditure/owner"};
    // Only an upward step from the CURRENT head consumes budget, and only its increment. A
    // downward step (or bust) lowers the head without restoring anything, so a later upward
    // correction consumes again from the lower head. A duplicate leaves the head unchanged.
    if (mark->second.head_debit < head)
      mark->second.consumed =
          must(add(mark->second.consumed, must(subtract(head, mark->second.head_debit))));
    mark->second.head_debit = head;
  }
}

// Retain a quarantine record with bounded, coalescing retention (see FaultRetention).
void retain_quarantine(LedgerState &s, QuarantineRecord record) {
  for (auto &old : s.quarantine)
    if (old.scope == record.scope && old.code == record.code && old.path == record.path &&
        old.input_digest == record.input_digest) {
      old.occurrences = must(checked_add_u64(old.occurrences, 1));
      return;
    }
  if (s.quarantine.size() < s.retention.capacity) {
    s.quarantine.push_back(std::move(record));
    return;
  }
  // Past capacity the fault is still counted and admission stays latched closed.
  s.retention.quarantine_overflow = must(checked_add_u64(s.retention.quarantine_overflow, 1));
  s.retention.exhausted = true;
  s.freeze_reasons.insert("FAULT_RETENTION_EXHAUSTED");
}

// Retain a sticky deficit with bounded, coalescing retention (see FaultRetention).
void retain_sticky_deficit(LedgerState &s, DeficitRow row) {
  std::size_t sticky = 0;
  for (auto &old : s.deficits) {
    if (!old.sticky)
      continue;
    ++sticky;
    if (old == row) {
      old.occurrences = must(checked_add_u64(old.occurrences, 1));
      return;
    }
  }
  if (sticky < s.retention.capacity) {
    s.deficits.push_back(std::move(row));
    return;
  }
  s.retention.deficit_overflow = must(checked_add_u64(s.retention.deficit_overflow, 1));
  s.retention.exhausted = true;
  s.freeze_reasons.insert("FAULT_RETENTION_EXHAUSTED");
}

// Parent posted leaf vector (active heads of its children only, never offset against others).
std::map<PositionKey, std::int64_t> parent_positions(const LedgerState &s, ParentId parent) {
  std::map<PositionKey, std::int64_t> out;
  for (const auto &[scope, wallet] : s.wallets) {
    const auto &st = wallet.state();
    for (const auto &[execution, entry] : st.executions) {
      (void)execution;
      const auto child = st.children.find(typed<ChildId>(entry.original.child_id));
      if (child == st.children.end() || child->second.parent != parent || !entry.active)
        continue;
      for (const auto &p : entry.active->postings.value) {
        auto &slot = out[{scope, typed<InstrumentId>(p.instrument_id)}];
        slot = must(checked_add(slot, p.position_change));
      }
    }
  }
  return out;
}

// Validate a newly posted ORIGINAL group against the catalog fee policy and, for the broker,
// the cumulative cent-rounding settlement policy. Replacement groups are validated by the
// existing correction machinery (fees repeat the referenced group; settlements are reported).
void validate_original_policy(const LedgerState &staged, const CorrectionAccounting &before,
                              c::AccountScope scope, const wire::EconomicGroup &group) {
  const auto child_id = typed<ChildId>(group.child_id);
  const auto commitment = staged.children.find(child_id);
  if (commitment == staged.children.end())
    throw Quarantine{"CHILD_PARENT_MAPPING", "/group/child_id"};
  const auto *spec = staged.catalog->find(commitment->second.instrument);
  if (!spec)
    throw Quarantine{"UNKNOWN_REFERENCE", "/group/instrument_id"};
  const auto policy = select_posting_policy(*staged.catalog, *spec, scope);
  if (!policy)
    throw Quarantine{policy.error().code, policy.error().path};
  // Fee: exactly one cumulative entry in the policy currency equal to F(historical cumulative).
  if (group.cumulative_fees.value.size() != 1 ||
      group.cumulative_fees.value[0].currency_id != policy.value().fee->currency.value())
    throw Quarantine{"FEE_POLICY_MISMATCH", "/group/cumulative_fees"};
  if (group.cumulative_target_quantity > static_cast<std::uint64_t>(INT64_MAX))
    throw Quarantine{"OVERFLOW", "/group/cumulative_target_quantity"};
  const auto expected_fee = must(cumulative_fee_money(
      *policy.value().fee, *spec, static_cast<std::int64_t>(group.cumulative_target_quantity)));
  if (group.cumulative_fees.value[0].amount != expected_fee)
    throw Quarantine{"FEE_POLICY_MISMATCH", "/group/cumulative_fees/amount"};
  if (policy.value().role != PostingRole::broker_consideration)
    return; // futures settlement emptiness is enforced by the existing validator
  // Broker: carry T is the exact unsigned consideration of all EARLIER original groups of
  // this child (historical carry, independent of later busts/price corrections).
  Rational carry;
  for (const auto &[execution, entry] : before.state().executions) {
    (void)execution;
    if (entry.original.child_id != group.child_id ||
        entry.original.cumulative_target_quantity >= group.cumulative_target_quantity)
      continue;
    for (const auto &row : entry.original.settlements.value)
      carry = must(
          add(carry, row.exact < Rational{} ? must(subtract(Rational{}, row.exact)) : row.exact));
  }
  Rational fill;
  for (const auto &posting : group.postings.value)
    fill = must(add(
        fill, must(exact_consideration(*spec, posting.position_change, posting.allocated_price))));
  const auto expected = must(broker_settlement_increment(carry, fill, commitment->second.side,
                                                         policy.value().currency->posting_scale));
  if (group.settlements.value.size() != 1)
    throw Quarantine{"SETTLEMENT_POLICY_MISMATCH", "/group/settlements"};
  const auto &row = group.settlements.value[0];
  if (row.exact != expected.exact_delta ||
      row.rounded.amount != must(to_scaled_exact(expected.posted_delta, 8)) ||
      row.residual != expected.residual_delta)
    throw Quarantine{"SETTLEMENT_POLICY_MISMATCH", "/group/settlements/cumulative_rounding"};
}

// Run-wide identity index: an execution or correction ID can belong to exactly one owner
// across both wallet partitions (ledger-risk §7.1).
void check_owner(const std::map<ExecutionId, ExecutionOwner> &index, ExecutionId id,
                 ExecutionOwner owner) {
  const auto it = index.find(id);
  if (it != index.end() && !(it->second == owner))
    throw Quarantine{"EXECUTION_IDENTITY_CONFLICT", "/execution/owner"};
}

class Stager {
public:
  // Bind staging to the private copy, the base, the key and the delta under construction.
  Stager(LedgerState &next, const LedgerState &base, const LedgerTxnKey &key, LedgerDelta &delta)
      : s_(next), base_(base), key_(key), delta_(delta) {}

  // Register an engine-owned mandate; identity reuse or an unsupported mandate is refused.
  void apply(const BindParentMapping &op) {
    const auto &p = op.parent;
    if (!p.id.valid() || p.basis.value() == 0 || p.admitted <= Rational{} ||
        s_.parents.contains(p.id))
      refuse("PARENT_VERSION_MISMATCH", "/parent", Retryability::not_retryable, base_.revision);
    if ((p.mandate == c::Mandate::close_instrument ||
         p.mandate == c::Mandate::execute_listed_strategy) &&
        (!p.instrument || !s_.catalog->find(*p.instrument)))
      refuse("INVALID_QUANTITY", "/parent/instrument", Retryability::not_retryable, base_.revision);
    s_.parents.emplace(p.id, p);
  }

  // All-or-nothing reservation of every child in the wave against the complete account.
  void apply(const ReserveWave &op) {
    const auto rev = base_.revision;
    if (!s_.freeze_reasons.empty() || !s_.deficits.empty())
      refuse("RECONCILIATION_REQUIRED", "/account/freeze", Retryability::after_reconciliation, rev);
    for (const auto &[scope, wallet] : s_.wallets) {
      const auto &st = wallet.state();
      // Existing correction pending/recovery fences are conservatively account-wide.
      if (st.recovery_required || st.risk_deficit || !st.pending.empty() ||
          !st.replacements.empty() || !st.fragments.empty())
        refuse("RECONCILIATION_REQUIRED", "/account/corrections",
               Retryability::after_reconciliation, rev, std::string(scope_name(scope)));
    }
    const auto parent_it = s_.parents.find(op.parent);
    if (parent_it == s_.parents.end())
      refuse("PARENT_VERSION_MISMATCH", "/reserve/parent", Retryability::not_retryable, rev);
    const auto &parent = parent_it->second;
    if (correction_state(s_, parent.id).second)
      refuse("RECONCILIATION_REQUIRED", "/reserve/parent/resume_required",
             Retryability::after_reconciliation, rev);
    if (!op.reservation.valid() || !op.wave.valid() || s_.reservations.contains(op.reservation) ||
        op.children.empty() || op.unspent_grants_after < Rational{})
      refuse("STALE_PLAN", "/reserve", Retryability::not_retryable, rev);
    if (s_.children.size() + op.children.size() > 65536)
      refuse("ACCOUNTING_RETENTION_EXHAUSTED", "/reserve/children", Retryability::retryable, rev);
    std::size_t active = 0;
    for (const auto &[id, child] : s_.children) {
      (void)id;
      if (remaining_maximum(child) > 0)
        ++active;
    }
    if (active + op.children.size() > 256)
      refuse("SOURCE_CAPACITY", "/reserve/active_children", Retryability::retryable, rev);

    std::vector<CommitmentRecord> staged;
    std::set<ChildId> seen;
    for (const auto &intent : op.children) {
      if (!intent.child.valid() || s_.children.contains(intent.child) ||
          !seen.insert(intent.child).second)
        refuse("EXECUTION_IDENTITY_CONFLICT", "/reserve/children/child",
               Retryability::not_retryable, rev);
      const auto *spec = s_.catalog->find(intent.instrument);
      if (!spec)
        refuse("INVALID_QUANTITY", "/reserve/children/instrument", Retryability::not_retryable,
               rev);
      const auto policy = policy_for(s_, *spec, intent.scope, rev);
      if (parent.instrument && parent.mandate != c::Mandate::target_exposure &&
          *parent.instrument != intent.instrument)
        refuse("INVALID_QUANTITY", "/reserve/children/instrument_mandate",
               Retryability::not_retryable, rev);
      // Quantity: domain, min/max and legal quantum (no fractional bundles).
      if (intent.quantity <= 0 || intent.quantity < spec->quantity.minimum ||
          intent.quantity > spec->quantity.maximum || spec->quantity.lot_quantum <= 0 ||
          intent.quantity % spec->quantity.lot_quantum != 0)
        refuse(refusal("INVALID_QUANTITY", "/reserve/children/quantity",
                       std::string(scope_name(intent.scope)), spec->source_identifier,
                       "native_steps", q(intent.quantity), q(spec->quantity.maximum),
                       Retryability::not_retryable, rev));
      // Price: an exact legal order-entry tick within product bounds; never rounded here.
      if (intent.limit.unit != intent.instrument)
        refuse("UNIT_MISMATCH", "/reserve/children/limit", Retryability::not_retryable, rev);
      const auto limit = from_scaled(intent.limit.coefficient, spec->pricing.scale);
      if (!limit)
        refuse("INVALID_PRICE", "/reserve/children/limit", Retryability::not_retryable, rev);
      const auto legal = legal_tick(limit.value(), spec->pricing.bands);
      if (!legal || !legal.value() ||
          (spec->pricing.lower && limit.value() < *spec->pricing.lower) ||
          (spec->pricing.upper && limit.value() >= *spec->pricing.upper))
        refuse("INVALID_PRICE", "/reserve/children/limit", Retryability::not_retryable, rev);
      if (std::find(spec->time_in_force.begin(), spec->time_in_force.end(), intent.tif) ==
          spec->time_in_force.end())
        refuse("INVALID_PRICE", "/reserve/children/tif", Retryability::not_retryable, rev);
      if (intent.progress_per_native <= Rational{})
        refuse("UNIT_MISMATCH", "/reserve/children/progress", Retryability::not_retryable, rev);
      // Broker minimum positive order notional at the accepted limit (a later small fill
      // need not meet it; the order does).
      if (policy.role == PostingRole::broker_consideration) {
        const auto notional = exact_consideration(*spec, intent.quantity, limit.value());
        if (!notional || notional.value() < policy.fee->minimum_notional)
          refuse(refusal("INVALID_QUANTITY", "/reserve/children/minimum_notional", "BROKER",
                         spec->source_identifier, "currency",
                         notional ? notional.value() : Rational{}, policy.fee->minimum_notional,
                         Retryability::not_retryable, rev));
      }
      CommitmentRecord child;
      child.child = intent.child;
      child.parent = parent.id;
      child.wave = op.wave;
      child.reservation = op.reservation;
      child.scope = intent.scope;
      child.instrument = intent.instrument;
      child.side = intent.side;
      child.tif = intent.tif;
      child.limit_price = limit.value();
      child.progress_per_native = intent.progress_per_native;
      child.accepted_semantics = intent.accepted_semantics;
      child.original = intent.quantity;
      const auto slots =
          receipt_slots_for(intent.quantity, spec->quantity.lot_quantum, s_.correction_headroom);
      if (!slots)
        refuse("OVERFLOW", "/reserve/receipt_slots", Retryability::not_retryable, rev);
      child.receipt_slots = slots.value();
      require_admission(normalize(child), Retryability::not_retryable, rev);
      staged.push_back(child);
    }

    // CLOSE_INSTRUMENT: every same-direction reduction in the named instrument, across all
    // parents, must fit actual held inventory and cannot cross through zero.
    if (parent.mandate == c::Mandate::close_instrument) {
      for (const auto &child : staged) {
        const auto held = position(child.scope, child.instrument);
        if (held == 0 || (held > 0) != (child.side == Side::sell))
          refuse("CLOSE_INVENTORY_COMMITTED", "/reserve/close/direction",
                 Retryability::not_retryable, rev);
      }
      std::map<PositionKey, std::int64_t> reductions;
      const auto count = [&](const CommitmentRecord &child) {
        const auto held = position(child.scope, child.instrument);
        if (held != 0 && (held > 0) == (child.side == Side::sell)) {
          auto &slot = reductions[{child.scope, child.instrument}];
          slot = must(checked_add(slot, remaining_maximum(child)));
        }
      };
      for (const auto &[id, child] : s_.children) {
        (void)id;
        count(child);
      }
      for (const auto &child : staged)
        count(child);
      for (const auto &[key, amount] : reductions) {
        const auto held = position(key.first, key.second);
        const auto magnitude = held < 0 ? must(checked_mul(held, -1)) : held;
        if (amount > magnitude)
          refuse(refusal("CLOSE_INVENTORY_COMMITTED", "/reserve/close/inventory",
                         std::string(scope_name(key.first)), "", "native_steps", q(amount),
                         q(magnitude), Retryability::retryable, rev));
      }
    }

    // Account-wide envelope over every existing AND proposed independent commitment.
    std::vector<CommitmentVector> proposed;
    for (const auto &child : staged)
      proposed.push_back(commitment_vector(s_, child));
    const auto envelope = evaluate(risk_input(s_, proposed));
    if (!envelope)
      refuse(envelope.error());
    if (!envelope.value().violations.empty())
      throw Refuse{{envelope.value().violations.front(), envelope.value().violations}};

    // Parent conservation C + M + G <= A, with both classes of M and the new children.
    const auto C = confirmed_progress(s_, parent.id);
    auto [venue, unposted] = remaining_progress(s_, parent.id);
    Rational M = must(add(venue, unposted));
    for (const auto &child : proposed)
      M = must(add(M, child.maximum_progress));
    const auto total = must(add(must(add(C, M)), op.unspent_grants_after));
    if (total > parent.admitted)
      refuse(refusal("PARENT_PROGRESS_LIMIT", "/reserve/parent/conservation", "PARENT",
                     parent.id.hex(), "basis:" + std::to_string(parent.basis.value()), total,
                     parent.admitted, Retryability::retryable, rev));
    check_parent_limits(parent, proposed, rev);

    // Future receipt capacity is reserved before authorization (§13.2).
    auto usage = receipt_usage(s_);
    for (const auto &child : staged)
      usage.second += static_cast<std::uint64_t>(child.receipt_slots);
    if (usage.first + usage.second > s_.receipt_capacity)
      refuse(refusal(
          "ACCOUNTING_RETENTION_EXHAUSTED", "/reserve/receipt_slots", "ACCOUNT", "future_receipts",
          "records", q(static_cast<std::int64_t>(usage.first + usage.second)),
          q(static_cast<std::int64_t>(s_.receipt_capacity)), Retryability::retryable, rev));

    // Bind frozen mappings into the staged partitions (existing correction owner semantics).
    for (const auto &child : staged) {
      auto &wallet = s_.wallets.at(child.scope);
      if (!wallet.state().parents.contains(parent.id)) {
        ParentAccounting accounting;
        accounting.id = parent.id;
        accounting.basis = parent.basis;
        accounting.admitted = parent.admitted;
        accounting.deadline_ns = parent.deadline_ns;
        require_admission(wallet.bind_parent(accounting), Retryability::not_retryable, rev);
      }
      const auto *spec = s_.catalog->find(child.instrument);
      FrozenChildMapping mapping;
      mapping.child = child.child;
      mapping.parent = parent.id;
      mapping.instrument = child.instrument;
      mapping.domain = spec->quantity.domain;
      mapping.progress_per_native = child.progress_per_native;
      mapping.native_state = {static_cast<std::uint64_t>(child.original),
                              0,
                              static_cast<std::uint64_t>(child.original),
                              static_cast<std::uint8_t>(wire::GatewayLifecycleCode::accepted_value),
                              std::nullopt,
                              static_cast<std::uint8_t>(wire::CancellationCode::none_value),
                              {spec->currency.value(), 0}};
      mapping.certainty = c::ExecutionCertainty::not_sent;
      mapping.side = child.side;
      mapping.accepted_semantics = child.accepted_semantics;
      mapping.mapping_version = parent.mapping_version;
      require_admission(wallet.bind_child(mapping), Retryability::not_retryable, rev);
      s_.children.emplace(child.child, child);
    }
    ReservationRecord record{op.reservation, parent.id, op.wave, {}, ReservationStatus::live, rev};
    for (const auto &child : staged)
      record.children.push_back(child.child);
    s_.reservations.emplace(op.reservation, record);
    delta_.changed_reservations.push_back(op.reservation);
    ++s_.counters.reservations_committed;
  }

  // Raw private frame: decode once, enforce run/owner identity, delegate to the existing
  // correction owner on the staged partition, then validate fee/settlement policy.
  OperationOutcome apply(const ApplyPrivateFrame &op) {
    const auto decoded = wire::decode_gateway(op.frame);
    if (!decoded || decoded.consumed != op.frame.size())
      throw Quarantine{"PRIVATE_REPORT_INVALID", "/frame"};
    if (decoded.frame->run_id != s_.run.bytes())
      throw Quarantine{"RUN_IDENTITY", "/frame/run_id"};
    auto &wallet = wallet_for(op.scope);
    if (const auto *report = std::get_if<wire::OrderReport>(&decoded.frame->payload)) {
      auto &child = commitment(typed<ChildId>(report->child_id), op.scope);
      require_fact(wallet.consume(op.frame));
      require_fact(observe_native(child, report->state, op.history_complete));
      return OperationOutcome::applied;
    }
    if (const auto *fragment = std::get_if<wire::ExecutionFragment>(&decoded.frame->payload)) {
      const auto child = typed<ChildId>(fragment->child_id);
      commitment(child, op.scope);
      const auto execution = typed<ExecutionId>(fragment->execution_id);
      check_owner(s_.execution_owners, execution, {op.scope, child});
      const bool known = wallet.state().retained_group_hashes.contains(execution);
      return economic(op.scope, [&] { require_fact(wallet.consume(op.frame)); }, known);
    }
    if (const auto *association = std::get_if<wire::Correction>(&decoded.frame->payload)) {
      check_correction_owner(*association, op.scope);
      return economic(op.scope, [&] { require_fact(wallet.consume(op.frame)); }, false);
    }
    return OperationOutcome::no_financial_effect;
  }

  // Typed original group: same identity/policy checks as the raw-frame path.
  OperationOutcome apply(const ApplyOriginalGroup &op) {
    auto &wallet = wallet_for(op.scope);
    const auto child = typed<ChildId>(op.group.child_id);
    commitment(child, op.scope);
    const auto execution = typed<ExecutionId>(op.group.execution_id);
    check_owner(s_.execution_owners, execution, {op.scope, child});
    const bool known = wallet.state().retained_group_hashes.contains(execution);
    return economic(op.scope, [&] { require_fact(wallet.original(op.group, op.hash)); }, known);
  }

  // Typed correction: replacement (if supplied) is staged first, then the association.
  OperationOutcome apply(const ApplyCorrection &op) {
    auto &wallet = wallet_for(op.scope);
    check_correction_owner(op.association, op.scope);
    if (op.replacement) {
      if (!op.replacement_hash)
        throw Quarantine{"HASH_MISMATCH", "/correction/replacement_hash"};
      check_owner(s_.execution_owners, typed<ExecutionId>(op.replacement->execution_id),
                  {op.scope, typed<ChildId>(op.replacement->child_id)});
    }
    return economic(
        op.scope,
        [&] {
          if (op.replacement)
            require_fact(wallet.replacement(*op.replacement, *op.replacement_hash));
          require_fact(wallet.correction(op.association));
        },
        false);
  }

  // Transport outcome: possibly-sent latches; nothing is released here.
  OperationOutcome apply(const ApplyTransport &op) {
    auto it = s_.children.find(op.child);
    if (it == s_.children.end() || !op.attempt.valid())
      throw Quarantine{"CHILD_PARENT_MAPPING", "/transport/child"};
    require_fact(observe_transport(it->second, op.kind));
    return OperationOutcome::applied;
  }

  // Never-started release: either ledger-observed attempt + current ledger dispatch generation,
  // or a core-certified zero-byte certificate (the core owns dispatch fences in that form).
  void apply(const WithdrawNeverSent &op) {
    auto it = s_.children.find(op.child);
    if (it == s_.children.end())
      refuse("CHILD_PARENT_MAPPING", "/withdraw/child", Retryability::not_retryable,
             base_.revision);
    const bool ledger_evidence = op.attempt.has_value() && op.acknowledged_generation.has_value();
    const bool core_certificate =
        !op.attempt && !op.acknowledged_generation && !op.certificate.empty();
    if (!ledger_evidence && !core_certificate)
      refuse("RECONCILIATION_REQUIRED", "/withdraw/evidence", Retryability::not_retryable,
             base_.revision);
    if (ledger_evidence &&
        (!op.attempt->valid() || *op.acknowledged_generation != s_.dispatch_generation))
      refuse("DISPATCH_FENCED", "/withdraw/generation", Retryability::retryable, base_.revision);
    const bool already = it->second.send == SendState::proven_never_started;
    require_admission(withdraw_never_sent(it->second, op.evidence),
                      Retryability::after_reconciliation, base_.revision);
    if (!already) {
      ++s_.counters.never_sent_releases;
      delta_.changed_reservations.push_back(it->second.reservation);
    }
  }

  // Existing reconcile per partition with that partition's own generation, gated by the
  // ledger-wide acknowledged generation and no outstanding account freeze.
  void apply(const ReconcileCorrection &op) {
    if (!s_.parents.contains(op.parent))
      refuse("PARENT_VERSION_MISMATCH", "/reconcile/parent", Retryability::not_retryable,
             base_.revision);
    if (op.acknowledged_generation != s_.dispatch_generation || !s_.freeze_reasons.empty())
      refuse("RECONCILIATION_REQUIRED", "/reconcile/generation", Retryability::after_reconciliation,
             base_.revision);
    for (auto &[scope, wallet] : s_.wallets) {
      (void)scope;
      if (!wallet.state().parents.contains(op.parent))
        continue;
      require_admission(wallet.reconcile(op.parent, wallet.state().work_generation,
                                         op.live_children_reconciled, op.public_holds_reconciled),
                        Retryability::after_reconciliation, base_.revision);
    }
  }

  // Resume is explicit, strictly pre-deadline, with positive aggregate residual and no
  // outstanding deficit; only partitions that paused for a correction are resumed.
  void apply(const ExplicitResume &op) {
    const auto parent = s_.parents.find(op.parent);
    if (parent == s_.parents.end())
      refuse("PARENT_VERSION_MISMATCH", "/resume/parent", Retryability::not_retryable,
             base_.revision);
    if (op.now_ns >= parent->second.deadline_ns)
      refuse("DEADLINE_REACHED", "/resume/deadline", Retryability::not_retryable, base_.revision);
    if (!s_.deficits.empty() || !s_.freeze_reasons.empty())
      refuse("RECONCILIATION_REQUIRED", "/resume/account", Retryability::after_reconciliation,
             base_.revision);
    if (confirmed_progress(s_, op.parent) >= parent->second.admitted)
      refuse("PARENT_PROGRESS_LIMIT", "/resume/residual", Retryability::not_retryable,
             base_.revision);
    for (auto &[scope, wallet] : s_.wallets) {
      (void)scope;
      const auto it = wallet.state().parents.find(op.parent);
      if (it == wallet.state().parents.end() || !it->second.resume_required)
        continue;
      require_admission(wallet.resume(op.parent, op.now_ns), Retryability::after_reconciliation,
                        base_.revision);
    }
  }

  // Represent an authoritative external fault as a sticky deficit and fence admission.
  // Identical repeats coalesce; distinct rows past capacity latch FAULT_RETENTION_EXHAUSTED.
  void apply(const RecordFaultDeficit &op) {
    retain_sticky_deficit(s_, DeficitRow{op.row, key_.input_id, base_.revision, true, 1});
    ++s_.counters.deficits_recorded;
  }

  // Core-validated native counts. A mismatch between the core's "economics complete" proof
  // and the ledger's posted history is an integrity fault (quarantine), never a release.
  OperationOutcome apply(const ApplyNativeState &op) {
    auto it = s_.children.find(op.child);
    if (it == s_.children.end())
      throw Quarantine{"CHILD_PARENT_MAPPING", "/native/child"};
    auto &child = it->second;
    if (op.maximum_still_fillable < 0 || op.maximum_still_fillable > child.original ||
        (op.terminal && op.maximum_still_fillable != 0))
      throw Quarantine{"PRIVATE_REPORT_STALE", "/native/maximum_still_fillable"};
    if (op.economics_complete && op.native_historical != child.posted_historical)
      throw Quarantine{"NATIVE_ECONOMICS_MISMATCH", "/native/economics_complete"};
    const auto before = child;
    require_fact(
        observe_native_counts(child, op.native_historical, op.terminal, op.economics_complete));
    // Without terminal proof the venue bound is NOT shrunk to maximum_still_fillable: only
    // original - native history remains provable, so the larger commitment is retained.
    return before == child ? OperationOutcome::no_financial_effect : OperationOutcome::applied;
  }

  // Amend a parent's target/limits. Identity, basis, mandate and instrument are immutable;
  // the target cannot drop below C+M and budgets cannot drop below consumed expenditure.
  void apply(const AmendParent &op) {
    const auto rev = base_.revision;
    auto it = s_.parents.find(op.parent);
    if (it == s_.parents.end() || op.mapping_version <= it->second.mapping_version ||
        op.admitted <= Rational{})
      refuse("PARENT_VERSION_MISMATCH", "/amend/parent", Retryability::not_retryable, rev);
    const auto C = confirmed_progress(s_, op.parent);
    const auto [venue, unposted] = remaining_progress(s_, op.parent);
    const auto floor = must(add(C, must(add(venue, unposted))));
    if (op.admitted < floor)
      refuse(refusal("PARENT_PROGRESS_LIMIT", "/amend/target", "PARENT", op.parent.hex(),
                     "basis:" + std::to_string(it->second.basis.value()), floor, op.admitted,
                     Retryability::not_retryable, rev));
    const auto below = [&](const std::optional<Money> &cap, bool fees_only, const char *code) {
      if (!cap)
        return;
      auto spent = parent_expenditure(s_, op.parent, fees_only);
      if (spent[cap->unit] > money(cap->coefficient))
        refuse(refusal(code, "/amend/budget", "PARENT", op.parent.hex(),
                       "currency:" + std::to_string(cap->unit.value()), spent[cap->unit],
                       money(cap->coefficient), Retryability::not_retryable, rev));
    };
    below(op.lifetime_fee_cap, true, "FEE_LIMIT");
    below(op.lifetime_cash_cap, false, "PARENT_EXPENDITURE_LIMIT");
    // The existing CorrectionAccounting partitions treat `admitted` as immutable once they
    // have bound the parent (restore() refuses a changed target). Until that reducer gains a
    // reviewed amend transition, a target change after binding fails closed; limit-only
    // amendments (budgets/caps live only in this ledger) remain supported.
    if (op.admitted != it->second.admitted)
      for (const auto &[scope, wallet] : s_.wallets)
        if (wallet.state().parents.contains(op.parent))
          refuse(refusal("UNSUPPORTED_FINANCIAL_POLICY", "/amend/target_after_binding", "PARENT",
                         op.parent.hex(), std::string(scope_name(scope)), op.admitted,
                         it->second.admitted, Retryability::not_retryable, rev));
    auto &parent = it->second;
    parent.admitted = op.admitted;
    parent.lifetime_fee_cap = op.lifetime_fee_cap;
    parent.lifetime_cash_cap = op.lifetime_cash_cap;
    parent.margin_cap = op.margin_cap;
    parent.gross_cap = op.gross_cap;
    parent.mapping_version = op.mapping_version;
  }

private:
  // Resolve the staged partition for a wallet scope.
  CorrectionAccounting &wallet_for(c::AccountScope scope) {
    const auto it = s_.wallets.find(scope);
    if (it == s_.wallets.end())
      throw Quarantine{"SETTLEMENT_POLICY_MISMATCH", "/frame/scope"};
    return it->second;
  }
  // A private fact must name a child the engine authorized in that same wallet.
  CommitmentRecord &commitment(ChildId child, c::AccountScope scope) {
    const auto it = s_.children.find(child);
    if (it == s_.children.end() || it->second.scope != scope)
      throw Quarantine{"CHILD_PARENT_MAPPING", "/child_id"};
    return it->second;
  }
  // Correction identities are bound run-wide to one wallet/child owner before delegation.
  void check_correction_owner(const wire::Correction &association, c::AccountScope scope) {
    const auto child = typed<ChildId>(association.child_id);
    commitment(child, scope);
    const auto id = typed<CommandId>(association.correction_id);
    const auto it = s_.correction_owners.find(id);
    if (it != s_.correction_owners.end() && !(it->second == ExecutionOwner{scope, child}))
      throw Quarantine{"CORRECTION_IDENTITY_CONFLICT", "/correction/owner"};
  }
  // Signed net position of an instrument in a wallet from the staged partition.
  std::int64_t position(c::AccountScope scope, InstrumentId instrument) const {
    const auto wallet = s_.wallets.find(scope);
    if (wallet == s_.wallets.end())
      return 0;
    const auto it = wallet->second.state().positions.find(instrument);
    return it == wallet->second.state().positions.end() ? 0 : it->second;
  }
  // Parent lifetime fee/cash budgets and margin/gross attribution envelopes (§9.2 proposed).
  void check_parent_limits(const ParentMandate &parent,
                           const std::vector<CommitmentVector> &proposed, std::uint64_t rev) {
    std::vector<CommitmentVector> mine;
    for (const auto &[id, child] : s_.children) {
      (void)id;
      if (child.parent == parent.id && remaining_maximum(child) > 0)
        mine.push_back(commitment_vector(s_, child));
    }
    for (const auto &child : proposed)
      mine.push_back(child);
    const auto budget = [&](const std::optional<Money> &cap, bool fees_only, const char *code) {
      if (!cap)
        return;
      auto spent = parent_expenditure(s_, parent.id, fees_only);
      Rational total = spent[cap->unit];
      for (const auto &child : mine)
        if (child.currency == cap->unit) {
          total = must(add(total, child.maximum_unpaid_fee));
          if (!fees_only)
            total = must(add(must(add(total, child.maximum_debit)), child.rounding_allowance));
        }
      if (total > money(cap->coefficient))
        refuse(refusal(code, "/reserve/parent/budget", "PARENT", parent.id.hex(),
                       "currency:" + std::to_string(cap->unit.value()), total,
                       money(cap->coefficient), Retryability::retryable, rev));
    };
    budget(parent.lifetime_fee_cap, true, "FEE_LIMIT");
    budget(parent.lifetime_cash_cap, false, "PARENT_EXPENDITURE_LIMIT");
    if (!parent.margin_cap && !parent.gross_cap)
      return;
    // Parent activity envelope: its own posted contribution plus its remaining children,
    // with no offset against other parents (conservative attribution, §9.2).
    RiskInput in;
    in.catalog = s_.catalog.get();
    in.positions = parent_positions(s_, parent.id);
    in.commitments = mine;
    in.limits = s_.limits;
    const auto envelope = evaluate(in);
    if (!envelope)
      refuse(envelope.error());
    for (const auto &wallet : envelope.value().wallets) {
      if (parent.margin_cap && wallet.currency == parent.margin_cap->unit &&
          wallet.margin_upper > money(parent.margin_cap->coefficient))
        refuse(refusal("MARGIN_LIMIT", "/reserve/parent/margin", "PARENT", parent.id.hex(),
                       "currency", wallet.margin_upper, money(parent.margin_cap->coefficient),
                       Retryability::retryable, rev));
      if (parent.gross_cap && wallet.currency == parent.gross_cap->unit &&
          wallet.gross_upper > money(parent.gross_cap->coefficient))
        refuse(refusal("GROSS_LIMIT", "/reserve/parent/gross", "PARENT", parent.id.hex(),
                       "currency", wallet.gross_upper, money(parent.gross_cap->coefficient),
                       Retryability::retryable, rev));
    }
  }
  // Run an economic-fact delegation, then index new identities and validate new originals.
  template <class F>
  OperationOutcome economic(c::AccountScope scope, F &&delegate, bool already_retained) {
    const auto before = s_.wallets.at(scope); // staged partition before this operation
    delegate();
    update_expenditure(s_, scope);
    const auto &after = s_.wallets.at(scope).state();
    bool posted = false;
    for (const auto &[execution, entry] : after.executions) {
      if (before.state().executions.contains(execution))
        continue;
      validate_original_policy(s_, before, scope, entry.original);
      s_.execution_owners[execution] = {scope, typed<ChildId>(entry.original.child_id)};
      ++s_.counters.originals_posted;
      posted = true;
    }
    for (const auto &[execution, hash] : after.retained_group_hashes) {
      (void)hash;
      if (!s_.execution_owners.contains(execution)) {
        // A newly retained replacement head: bind it to the corrected child's owner.
        for (const auto &[origin, entry] : after.executions) {
          (void)origin;
          if (entry.active && typed<ExecutionId>(entry.active->execution_id) == execution)
            s_.execution_owners[execution] = {scope, typed<ChildId>(entry.active->child_id)};
        }
      }
    }
    for (const auto &[execution, group] : after.replacements)
      s_.execution_owners.try_emplace(execution,
                                      ExecutionOwner{scope, typed<ChildId>(group.group.child_id)});
    for (const auto &[id, applied] : after.applied)
      if (!before.state().applied.contains(id)) {
        s_.correction_owners[id] = {scope, typed<ChildId>(applied.association.child_id)};
        ++s_.counters.corrections_applied;
      }
    for (const auto &[id, pending] : after.pending)
      s_.correction_owners.try_emplace(id, ExecutionOwner{scope, typed<ChildId>(pending.child_id)});
    // A duplicate of a retained identity changes no economics, counters or revision.
    if (!posted && after.revision == before.state().revision &&
        after.work_generation == before.state().work_generation &&
        after.fragments.size() == before.state().fragments.size()) {
      if (already_retained || after.applied.size() == before.state().applied.size()) {
        ++s_.counters.economic_duplicates;
        return OperationOutcome::duplicate_noop;
      }
    }
    return OperationOutcome::applied;
  }

  LedgerState &s_;
  const LedgerState &base_;
  const LedgerTxnKey &key_;
  LedgerDelta &delta_;
};

// Synchronize commitments with posted history and release receipt slots of resolved children.
void synchronize(LedgerState &s) {
  for (auto &[id, child] : s.children) {
    const auto &st = s.wallets.at(child.scope).state();
    const auto mapping = st.children.find(id);
    if (mapping == st.children.end())
      throw Quarantine{"CHILD_PARENT_MAPPING", "/children"};
    const auto posted = static_cast<std::int64_t>(mapping->second.historical_quantity);
    const bool was_live = remaining_maximum(child) > 0;
    require_fact(observe_posted(child, posted));
    if (was_live && remaining_maximum(child) == 0 && child.send != SendState::proven_never_started)
      ++s.counters.terminal_releases;
  }
  for (auto &[id, reservation] : s.reservations) {
    (void)id;
    const bool live =
        std::any_of(reservation.children.begin(), reservation.children.end(),
                    [&](const auto &child) { return remaining_maximum(s.children.at(child)) > 0; });
    reservation.status = live ? ReservationStatus::live : ReservationStatus::financially_resolved;
  }
}

// Recompute non-sticky deficits from actual facts plus current commitments; sticky fault rows
// persist. Valid facts that reveal a breach are already posted; this only names the breach.
void recompute_deficits(LedgerState &s, std::uint64_t input, std::uint64_t revision) {
  std::vector<DeficitRow> next;
  for (const auto &row : s.deficits)
    if (row.sticky)
      next.push_back(row);
  const auto keep = [&](FinancialRefusal row) {
    row.revision = revision;
    DeficitRow candidate{row, input, revision, false};
    // Preserve the originating transition of a breach that persists unchanged.
    for (const auto &old : s.deficits)
      if (!old.sticky && old == candidate) {
        candidate.originating_input = old.originating_input;
        candidate.revision = old.revision;
      }
    next.push_back(candidate);
  };
  const auto envelope = ledger::evaluate(risk_input(s));
  if (!envelope)
    keep(envelope.error());
  else
    for (const auto &row : envelope.value().violations)
      keep(row);
  for (const auto &[scope, wallet] : s.wallets)
    for (const auto &[instrument, steps] : wallet.state().positions)
      if (scope == c::AccountScope::broker && steps < 0)
        keep(refusal("UNCOVERED_SELL", "/deficit/inventory", "BROKER", instrument.hex(),
                     "native_steps", q(steps), Rational{}, Retryability::after_reconciliation,
                     revision));
  for (const auto &[id, parent] : s.parents) {
    // A valid fact (e.g. an upward price correction) may push actual lifetime consumption
    // past a parent budget: it is posted, and the breach is named here, never clipped.
    const auto breach = [&](const std::optional<Money> &cap, bool fees_only, const char *code) {
      if (!cap)
        return;
      auto spent = parent_expenditure(s, id, fees_only);
      if (spent[cap->unit] > money(cap->coefficient))
        keep(refusal(code, "/deficit/parent/lifetime_budget", "PARENT", id.hex(),
                     "currency:" + std::to_string(cap->unit.value()), spent[cap->unit],
                     money(cap->coefficient), Retryability::after_reconciliation, revision));
    };
    breach(parent.lifetime_fee_cap, true, "FEE_LIMIT");
    breach(parent.lifetime_cash_cap, false, "PARENT_EXPENDITURE_LIMIT");
    const auto C = confirmed_progress(s, id);
    if (C > parent.admitted)
      keep(refusal("PARENT_PROGRESS_LIMIT", "/deficit/parent/excess_progress", "PARENT", id.hex(),
                   "basis:" + std::to_string(parent.basis.value()), C, parent.admitted,
                   Retryability::after_reconciliation, revision));
  }
  s.deficits = std::move(next);
}

// Verify every installed invariant of the complete candidate before it can be adopted.
void verify(const LedgerState &s) {
  for (const auto &[id, child] : s.children) {
    (void)id;
    require_fact(conservation(child));
    if (!s.reservations.contains(child.reservation))
      throw Quarantine{"RESERVATION_ORPHAN", "/children/reservation"};
  }
  for (const auto &[id, reservation] : s.reservations) {
    (void)id;
    for (const auto &child : reservation.children)
      if (!s.children.contains(child) || s.children.at(child).reservation != reservation.id)
        throw Quarantine{"RESERVATION_ORPHAN", "/reservations/children"};
  }
}

// Canonical digest text: key, revisions and a delta summary in stable order.
ContentHash digest_of(const LedgerTxnKey &key, const LedgerDelta &delta) {
  std::ostringstream text;
  text << key.run.hex() << '|' << key.boot.hex() << '|' << key.input_id << '|' << key.core_seq
       << '|' << key.operation << '|' << hash_hex(key.semantic_digest) << '|' << delta.base_revision
       << '>' << delta.new_revision << '|' << delta.base_generation << '>' << delta.new_generation
       << '|' << delta.financial_changed;
  for (const auto &op : delta.operations)
    text << "|op" << op.index << ':' << static_cast<int>(op.outcome) << ':' << op.code;
  for (const auto &p : delta.positions)
    text << "|p" << static_cast<int>(p.scope) << p.instrument.hex() << ':' << p.before << '>'
         << p.after;
  for (const auto &cash : delta.cash)
    text << "|c" << static_cast<int>(cash.scope) << ':' << cash.cash_before << '>'
         << cash.cash_after << ':' << cash.fees_before << '>' << cash.fees_after;
  for (const auto &child : delta.children)
    text << "|k" << child.child.hex() << ':' << child.posted_after << ':' << child.remaining_after;
  for (const auto &r : delta.changed_reservations)
    text << "|r" << r.hex();
  for (const auto &d : delta.deficits)
    text << "|d" << d.row.code << ':' << d.row.row << ':' << d.row.requested_or_worst;
  return sha256(text.str());
}

// Derive positions/cash/child/parent changes between base and next for describe(). A parent
// is fenced (its uncommitted authority withdrawn) when a correction newly requires explicit
// resume or when this transition names a new or repeated PARENT-scoped deficit for it.
void fill_delta(const LedgerState &base, const LedgerState &next, LedgerDelta &delta) {
  for (const auto &[scope, wallet] : next.wallets) {
    const auto &before = base.wallets.at(scope).state();
    const auto &after = wallet.state();
    std::set<InstrumentId> instruments;
    for (const auto &[i, v] : before.positions) {
      (void)v;
      instruments.insert(i);
    }
    for (const auto &[i, v] : after.positions) {
      (void)v;
      instruments.insert(i);
    }
    for (const auto &i : instruments) {
      const auto b = before.positions.contains(i) ? before.positions.at(i) : 0;
      const auto a = after.positions.contains(i) ? after.positions.at(i) : 0;
      if (a != b)
        delta.positions.push_back({scope, i, b, a});
    }
    if (before.cash != after.cash || before.fees != after.fees)
      delta.cash.push_back({scope, after.cash.unit, before.cash.coefficient, after.cash.coefficient,
                            before.fees.coefficient, after.fees.coefficient});
  }
  for (const auto &[id, child] : next.children) {
    const auto old = base.children.find(id);
    const auto posted_before = old == base.children.end() ? 0 : old->second.posted_historical;
    const auto remaining_before = old == base.children.end() ? 0 : remaining_maximum(old->second);
    if (old == base.children.end() || !(old->second == child))
      delta.children.push_back(
          {id, posted_before, child.posted_historical, remaining_before, remaining_maximum(child)});
  }
  for (const auto &[id, parent] : next.parents) {
    (void)parent;
    const auto before = confirmed_progress(base, id), after = confirmed_progress(next, id);
    const auto [venue, unposted] = remaining_progress(next, id);
    const auto [state, resume] = correction_state(next, id);
    const auto [old_state, old_resume] = correction_state(base, id);
    if (before != after || state != old_state || resume != old_resume ||
        remaining_progress(base, id) != std::pair{venue, unposted})
      delta.parents.push_back({id, before, after, confirmed_progress(next, id, true),
                               must(add(venue, unposted)), state, resume});
    if (resume && !old_resume)
      delta.fenced_parents.push_back(id);
  }
  // Parent budget/progress breaches and parent-scoped fault deficits name the parent by its
  // hex identity in the row. Only rows this transition introduced (or re-counted) fence, so
  // a breach that merely persists does not re-fence on every later transition.
  for (const auto &row : next.deficits) {
    if (row.row.scope != "PARENT")
      continue;
    const auto old = std::find(base.deficits.begin(), base.deficits.end(), row);
    if (old != base.deficits.end() && old->occurrences == row.occurrences)
      continue;
    for (const auto &[id, parent] : next.parents) {
      (void)parent;
      if (id.hex() == row.row.row &&
          std::find(delta.fenced_parents.begin(), delta.fenced_parents.end(), id) ==
              delta.fenced_parents.end())
        delta.fenced_parents.push_back(id);
    }
  }
  delta.deficits = next.deficits;
  delta.freeze_reasons.assign(next.freeze_reasons.begin(), next.freeze_reasons.end());
}

// Effective financial state changed iff economics, commitments or reservations changed.
bool financial_changed(const LedgerState &base, const LedgerState &next) {
  for (const auto &[scope, wallet] : next.wallets)
    if (wallet.state().revision != base.wallets.at(scope).state().revision)
      return true;
  return next.children != base.children || next.reservations != base.reservations ||
         next.parents != base.parents || next.expenditure != base.expenditure;
}
} // namespace

// Initial state: two wallets in their configured currencies, seeded holdings only as given.
Result<LedgerHandle, LedgerError>
LedgerEngine::initial(RunId run, ContentHash configuration, std::shared_ptr<const Catalog> catalog,
                      AccountLimits limits, Money futures_cash, Money broker_cash,
                      std::map<InstrumentId, std::int64_t> futures_positions,
                      std::map<InstrumentId, std::int64_t> broker_positions,
                      std::vector<LinearRiskRow> rows) {
  using R = Result<LedgerHandle, LedgerError>;
  const auto fail = [](std::string code, std::string path) {
    const auto row = refusal(std::move(code), std::move(path), "ACCOUNT", "", "", Rational{},
                             Rational{}, Retryability::not_retryable, 0);
    return R::failure({row, {row}});
  };
  if (!catalog || !run.valid())
    return fail("UNSUPPORTED_FINANCIAL_POLICY", "/initial");
  try {
    auto state = std::make_shared<LedgerState>();
    state->run = run;
    state->configuration = configuration;
    state->catalog = catalog;
    state->limits = limits;
    state->rows = std::move(rows);
    // The broker wallet's legacy limits are re-keyed to its own currency; the futures margin
    // cap never becomes a second independently spendable broker cap.
    auto broker_limits = limits;
    broker_limits.margin_cap = {0, broker_cash.unit};
    broker_limits.fee_cap.unit = broker_cash.unit;
    broker_limits.gross_cap.unit = broker_cash.unit;
    state->wallets.emplace(c::AccountScope::futures,
                           CorrectionAccounting(run, configuration, c::AccountScope::futures,
                                                futures_cash, std::move(futures_positions), catalog,
                                                limits));
    state->wallets.emplace(c::AccountScope::broker,
                           CorrectionAccounting(run, configuration, c::AccountScope::broker,
                                                broker_cash, std::move(broker_positions), catalog,
                                                broker_limits));
    return LedgerHandle(std::move(state));
  } catch (const std::exception &) {
    return fail("UNSUPPORTED_FINANCIAL_POLICY", "/initial/wallets");
  } catch (const Quarantine &q) {
    return fail(q.code, q.path);
  }
}

// See the file header: stage on a private copy, quarantine bad facts, refuse bad admissions.
Result<PreparedLedger, LedgerError>
LedgerEngine::prepare(const LedgerHandle &base, LedgerTxnKey key, std::uint64_t expected_revision,
                      std::vector<LedgerOperation> ops, LedgerContext context) {
  using R = Result<PreparedLedger, LedgerError>;
  const auto fail = [&](std::string code, std::string path, Retryability retry) {
    const auto row = refusal(std::move(code), std::move(path), "ACCOUNT", "", "", Rational{},
                             Rational{}, retry, base ? base->revision : 0);
    return R::failure({row, {row}});
  };
  if (!base)
    return fail("STALE_PLAN", "/base", Retryability::not_retryable);
  if (key.run != base->run || !(context.configuration == base->configuration))
    return fail("RUN_IDENTITY", "/key/run", Retryability::not_retryable);
  if (expected_revision != base->revision)
    return fail("STALE_PLAN", "/expected_revision", Retryability::retryable);
  if (ops.empty() || ops.size() > context.max_operations)
    return fail("CAPACITY_EXCEEDED", "/operations", Retryability::not_retryable);
  // Preflight the transaction byte budget before staging anything (no allocation-driven
  // discovery of capacity): raw frames plus a fixed per-operation descriptor allowance.
  std::size_t bytes = 0;
  for (const auto &op : ops) {
    bytes += 1024;
    if (const auto *frame = std::get_if<ApplyPrivateFrame>(&op))
      bytes += frame->frame.size();
  }
  if (bytes > context.byte_budget)
    return fail("CAPACITY_EXCEEDED", "/transaction/byte_budget", Retryability::retryable);

  auto next = std::make_shared<LedgerState>(*base);
  PreparedLedger prepared;
  prepared.key_ = key;
  prepared.base_ = base;
  auto &delta = prepared.delta_;
  delta.base_revision = base->revision;
  delta.base_generation = base->dispatch_generation;
  Stager stager(*next, *base, prepared.key_, delta);
  try {
    for (std::size_t index = 0; index < ops.size(); ++index) {
      if (context.inject_failure_after && index >= *context.inject_failure_after)
        return fail("INJECTED_FAULT", "/test/inject_failure_after", Retryability::retryable);
      const bool fact = std::holds_alternative<ApplyPrivateFrame>(ops[index]) ||
                        std::holds_alternative<ApplyOriginalGroup>(ops[index]) ||
                        std::holds_alternative<ApplyCorrection>(ops[index]) ||
                        std::holds_alternative<ApplyTransport>(ops[index]) ||
                        std::holds_alternative<ApplyNativeState>(ops[index]);
      if (!fact) {
        std::visit(
            [&](const auto &op) {
              if constexpr (std::is_void_v<decltype(stager.apply(op))>)
                stager.apply(op);
              else
                (void)stager.apply(op);
            },
            ops[index]);
        delta.operations.push_back({index, OperationOutcome::applied, {}});
        continue;
      }
      // External fact: keep a rollback copy so a rejected fact leaves prior economics,
      // commitments and holds exactly as they were, then commits only the quarantine.
      LedgerState rollback = *next;
      try {
        OperationOutcome outcome = OperationOutcome::applied;
        std::visit(
            [&](const auto &op) {
              if constexpr (std::is_void_v<decltype(stager.apply(op))>)
                stager.apply(op);
              else
                outcome = stager.apply(op);
            },
            ops[index]);
        synchronize(*next);
        delta.operations.push_back({index, outcome, {}});
      } catch (const Quarantine &problem) {
        *next = std::move(rollback);
        // Identity of the rejected fact for coalescing identical repeats: raw frame bytes,
        // the typed group's carrier hash, or the association/child identity.
        std::string digest_source;
        if (const auto *frame = std::get_if<ApplyPrivateFrame>(&ops[index]))
          digest_source.assign(frame->frame.begin(), frame->frame.end());
        else if (const auto *group = std::get_if<ApplyOriginalGroup>(&ops[index]))
          digest_source = "group:" + hash_hex(ContentHash{group->hash});
        else if (const auto *fix = std::get_if<ApplyCorrection>(&ops[index]))
          digest_source =
              "correction:" + id_hex(fix->association.correction_id) + ":" +
              (fix->replacement_hash ? hash_hex(ContentHash{*fix->replacement_hash}) : "");
        else if (const auto *native = std::get_if<ApplyNativeState>(&ops[index]))
          digest_source =
              "native:" + native->child.hex() + ":" + std::to_string(native->native_historical) +
              ":" + std::to_string(native->terminal) + std::to_string(native->economics_complete);
        else if (const auto *transport = std::get_if<ApplyTransport>(&ops[index]))
          digest_source = "transport:" + transport->child.hex();
        const auto scope = std::visit(
            [](const auto &op) {
              if constexpr (requires { op.scope; })
                return op.scope;
              else
                return c::AccountScope::futures;
            },
            ops[index]);
        retain_quarantine(
            *next, {key.input_id, scope, problem.code, problem.path, sha256(digest_source), 1});
        next->freeze_reasons.insert(problem.code);
        ++next->counters.quarantines;
        if (problem.code == "EXECUTION_IDENTITY_CONFLICT" ||
            problem.code == "CORRECTION_IDENTITY_CONFLICT")
          ++next->counters.identity_conflicts;
        delta.operations.push_back({index, OperationOutcome::quarantined, problem.code});
      }
    }
    synchronize(*next);
    recompute_deficits(*next, key.input_id, base->revision);
    verify(*next);
  } catch (const Refuse &refused) {
    return R::failure(refused.error);
  } catch (const Quarantine &problem) {
    // An invariant failure on the complete candidate is an integrity fault: refuse the whole
    // transition rather than publish a mixed state.
    return fail(problem.code, problem.path, Retryability::after_reconciliation);
  }
  // Any partition generation change (pending/reconciling fence) advances the ledger dispatch
  // generation once; unsent work stamped with the old generation is then invalid.
  for (const auto &[scope, wallet] : next->wallets)
    if (wallet.state().work_generation != base->wallets.at(scope).state().work_generation) {
      if (next->dispatch_generation == UINT64_MAX)
        return fail("OVERFLOW", "/dispatch_generation", Retryability::not_retryable);
      next->dispatch_generation = base->dispatch_generation + 1;
    }
  delta.financial_changed = financial_changed(*base, *next);
  if (delta.financial_changed) {
    if (base->revision == UINT64_MAX)
      return fail("OVERFLOW", "/revision", Retryability::not_retryable);
    next->revision = base->revision + 1;
  }
  delta.new_revision = next->revision;
  delta.new_generation = next->dispatch_generation;
  try {
    fill_delta(*base, *next, delta);
  } catch (const Quarantine &problem) {
    return fail(problem.code, problem.path, Retryability::not_retryable);
  }
  prepared.digest_ = digest_of(prepared.key_, delta);
  prepared.next_ = std::move(next);
  return R(std::move(prepared));
}

// Validation binds the preparation to the exact base object and revision it was staged from.
c::Check LedgerEngine::validate(const PreparedLedger &prepared, const LedgerHandle &base) {
  if (!prepared.next_ || !base || prepared.base_.get() != base.get())
    return c::invalid("STALE_PLAN", "/prepared/base", "preparation is bound to another base");
  if (prepared.delta_.base_revision != base->revision ||
      prepared.delta_.new_revision != prepared.next_->revision)
    return c::invalid("STALE_PLAN", "/prepared/revision", "revision changed since preparation");
  if (!(digest_of(prepared.key_, prepared.delta_) == prepared.digest_))
    return c::invalid("HASH_MISMATCH", "/prepared/digest", "prepared digest mismatch");
  return true;
}

// describe() exposes the staged delta only; it never publishes state.
const LedgerDelta &LedgerEngine::describe(const PreparedLedger &prepared) noexcept {
  return prepared.delta_;
}

namespace {
// Stable text form of an exact rational for digests.
std::string rtext(const Rational &value) {
  return std::to_string(value.numerator()) + "/" + std::to_string(value.denominator());
}
// Stable text form of an optional Money cap.
std::string mtext(const std::optional<Money> &value) {
  return value ? std::to_string(value->coefficient) + "@" + std::to_string(value->unit.value())
               : std::string("-");
}
// Hex of a 32-byte wire hash.
std::string htext(const wire::Hash &value) { return hash_hex(ContentHash{value}); }
} // namespace

// Canonical digest: every field that can influence a later financial decision, in std::map
// key order with explicit separators. Static configuration (catalog, rows, limits) is bound
// through run/configuration identity rather than re-serialized.
ContentHash LedgerEngine::digest(const LedgerState &s) {
  std::ostringstream t;
  t << "atlas-ledger-state/2|" << s.run.hex() << '|' << hash_hex(s.configuration) << '|'
    << s.revision << '|' << s.dispatch_generation << '|' << s.receipt_capacity << '|'
    << s.correction_headroom;
  for (const auto &[scope, wallet] : s.wallets) {
    const auto &w = wallet.state();
    t << "|W" << static_cast<int>(scope) << ':' << w.cash.coefficient << ':' << w.fees.coefficient
      << ':' << w.held_margin.coefficient << ':' << w.reference_gross.coefficient << ':'
      << w.revision << ':' << w.work_generation << ':' << w.recovery_required << w.risk_deficit;
    for (const auto &[i, v] : w.positions)
      t << "|P" << i.hex() << ':' << v;
    for (const auto &[id, p] : w.parents)
      t << "|A" << id.hex() << ':' << rtext(p.admitted) << ':' << rtext(p.confirmed) << ':'
        << rtext(p.historical) << ':' << static_cast<int>(p.lifecycle) << ':'
        << static_cast<int>(p.correction_state) << ':' << p.resume_required << ':' << p.deadline_ns;
    for (const auto &[id, m] : w.children)
      t << "|M" << id.hex() << ':' << m.historical_quantity << ':' << m.economic_quantity << ':'
        << static_cast<int>(m.certainty) << ':' << m.native_state.filled << ':'
        << m.native_state.leaves << ':' << static_cast<int>(m.native_state.lifecycle) << ':'
        << m.mapping_version;
    for (const auto &[id, e] : w.executions) {
      t << "|E" << id.hex() << ':' << htext(e.original_hash) << ':'
        << (e.active_hash ? htext(*e.active_hash) : std::string("-")) << ':' << e.charged_fee;
      for (const auto &fix : e.corrections)
        t << ',' << id_hex(fix);
    }
    for (const auto &[id, hash] : w.retained_group_hashes)
      t << "|H" << id.hex() << ':' << htext(hash);
    for (const auto &[id, a] : w.applied)
      t << "|C" << id.hex() << ':' << htext(a.semantic_hash);
    for (const auto &[id, p] : w.pending)
      t << "|Q" << id.hex() << ':' << id_hex(p.prior_execution_id);
    for (const auto &[id, g] : w.replacements)
      t << "|R" << id.hex() << ':' << htext(g.hash);
    for (const auto &[id, f] : w.fragments) {
      t << "|F" << id.hex() << ':' << htext(f.hash);
      for (const auto &part : f.parts)
        t << (part ? '1' : '0');
    }
  }
  for (const auto &[id, p] : s.parents)
    t << "|p" << id.hex() << ':' << p.basis.value() << ':' << static_cast<int>(p.mandate) << ':'
      << static_cast<int>(p.direction) << ':' << (p.instrument ? p.instrument->hex() : "-") << ':'
      << rtext(p.admitted) << ':' << p.deadline_ns << ':' << mtext(p.lifetime_fee_cap) << ':'
      << mtext(p.lifetime_cash_cap) << ':' << mtext(p.margin_cap) << ':' << mtext(p.gross_cap)
      << ':' << p.mapping_version;
  for (const auto &[id, k] : s.children)
    t << "|k" << id.hex() << ':' << k.parent.hex() << ':' << k.wave.hex() << ':'
      << k.reservation.hex() << ':' << static_cast<int>(k.scope) << ':' << k.instrument.hex() << ':'
      << static_cast<int>(k.side) << ':' << static_cast<int>(k.tif) << ':' << rtext(k.limit_price)
      << ':' << rtext(k.progress_per_native) << ':' << hash_hex(k.accepted_semantics) << ':'
      << k.original << ':' << k.reported_filled << ':' << k.native_historical << ':'
      << k.posted_historical << ':' << k.definitively_unfilled << ':' << k.venue_remaining << ':'
      << k.unposted_allowance << ':' << k.terminal << k.history_trusted << ':'
      << static_cast<int>(k.send) << ':' << static_cast<int>(k.certainty) << ':' << k.receipt_slots;
  for (const auto &[id, r] : s.reservations) {
    t << "|r" << id.hex() << ':' << r.parent.hex() << ':' << r.wave.hex() << ':'
      << static_cast<int>(r.status) << ':' << r.committed_revision;
    for (const auto &child : r.children)
      t << ',' << child.hex();
  }
  for (const auto &[id, o] : s.execution_owners)
    t << "|o" << id.hex() << ':' << static_cast<int>(o.scope) << ':' << o.child.hex();
  for (const auto &[id, o] : s.correction_owners)
    t << "|c" << id.hex() << ':' << static_cast<int>(o.scope) << ':' << o.child.hex();
  // Both the monotone consumed total and the current head debit decide future budget use.
  for (const auto &[id, m] : s.expenditure)
    t << "|x" << id.hex() << ':' << m.parent.hex() << ':' << m.currency.value() << ':'
      << rtext(m.consumed) << ':' << rtext(m.head_debit);
  for (const auto &d : s.deficits)
    t << "|d" << d.row.code << ':' << d.row.path << ':' << d.row.scope << ':' << d.row.row << ':'
      << d.row.requested_or_worst << ':' << d.row.available_or_limit << ':' << d.sticky << ':'
      << d.occurrences << ':' << d.originating_input;
  for (const auto &q : s.quarantine)
    t << "|q" << q.input_id << ':' << static_cast<int>(q.scope) << ':' << q.code << ':' << q.path
      << ':' << hash_hex(q.input_digest) << ':' << q.occurrences;
  for (const auto &reason : s.freeze_reasons)
    t << "|z" << reason;
  t << "|retention:" << s.retention.capacity << ':' << s.retention.quarantine_overflow << ':'
    << s.retention.deficit_overflow << ':' << s.retention.exhausted;
  const auto &n = s.counters;
  t << "|counters:" << n.originals_posted << ':' << n.economic_duplicates << ':'
    << n.identity_conflicts << ':' << n.quarantines << ':' << n.corrections_applied << ':'
    << n.never_sent_releases << ':' << n.terminal_releases << ':' << n.reservations_committed << ':'
    << n.deficits_recorded;
  return sha256(t.str());
}

// Read-only projection from one immutable handle (one coherent cut).
FinanceSnapshot LedgerEngine::snapshot(const LedgerHandle &base) {
  FinanceSnapshot out;
  if (!base)
    return out;
  const auto &s = *base;
  out.run = s.run;
  out.revision = s.revision;
  out.dispatch_generation = s.dispatch_generation;
  out.policies = implemented_policies();
  out.counters = s.counters;
  out.deficits = s.deficits;
  out.quarantine = s.quarantine;
  out.retention = s.retention;
  out.freeze_reasons.assign(s.freeze_reasons.begin(), s.freeze_reasons.end());
  out.receipt_capacity = s.receipt_capacity;
  try {
    const auto usage = receipt_usage(s);
    out.retained_records = usage.first;
    out.receipt_slots_reserved = usage.second;
    const auto envelope = ledger::evaluate(risk_input(s));
    for (const auto &[scope, wallet] : s.wallets) {
      for (const auto &[instrument, steps] : wallet.state().positions)
        if (steps)
          out.positions[{scope, instrument}] = steps;
      WalletProjection w;
      w.scope = scope;
      w.currency = wallet.state().cash.unit;
      w.recorded_cash = money(wallet.state().cash.coefficient);
      w.charged_fees = money(wallet.state().fees.coefficient);
      if (envelope)
        for (const auto &e : envelope.value().wallets)
          if (e.scope == scope && e.currency == w.currency) {
            w.held_debit = e.debit;
            w.held_unpaid_fees = e.unpaid_fees;
            w.rounding_allowance = e.allowance;
            w.held_margin = e.held_margin;
            w.margin_upper = e.margin_upper;
            w.gross_upper = e.gross_upper;
            w.available = e.available;
          }
      // Active settlement residuals: exact-minus-posted of active heads; not spendable cash.
      for (const auto &[execution, entry] : wallet.state().executions) {
        (void)execution;
        if (entry.active)
          for (const auto &row : entry.active->settlements.value)
            w.active_residual = must(add(w.active_residual, row.residual));
      }
      out.wallets.push_back(w);
      out.pending_corrections += wallet.state().pending.size() + wallet.state().replacements.size();
    }
    for (const auto &[id, parent] : s.parents) {
      const auto C = confirmed_progress(s, id);
      const auto [venue, unposted] = remaining_progress(s, id);
      const auto [state, resume] = correction_state(s, id);
      const auto residual = C < parent.admitted ? must(subtract(parent.admitted, C)) : Rational{};
      const auto excess = C > parent.admitted ? must(subtract(C, parent.admitted)) : Rational{};
      out.parents.push_back({id,
                             parent.admitted,
                             C,
                             confirmed_progress(s, id, true),
                             venue,
                             unposted,
                             residual,
                             excess,
                             parent_expenditure(s, id, true),
                             {},
                             state,
                             resume});
      // Cash-only lifetime debits: total expenditure minus the retained fee component.
      auto total = parent_expenditure(s, id, false);
      for (auto &[currency, amount] : total) {
        const auto fees = out.parents.back().lifetime_fees[currency];
        out.parents.back().lifetime_cash_debits[currency] = must(subtract(amount, fees));
      }
    }
    for (const auto &[id, child] : s.children) {
      (void)id;
      out.children.push_back(
          {child, must(multiply(child.progress_per_native, q(child.unposted_allowance))),
           must(multiply(child.progress_per_native, q(child.venue_remaining))),
           child.unposted_allowance == 0});
      if (child.certainty == c::ExecutionCertainty::unknown)
        ++out.unknown_children;
      if (child.unposted_allowance > 0)
        ++out.unposted_children;
    }
    for (const auto &[id, reservation] : s.reservations) {
      (void)id;
      out.reservations.push_back(reservation);
    }
  } catch (const Quarantine &) {
    out.freeze_reasons.push_back("SNAPSHOT_EVALUATION_FAILED");
  }
  bool corrections_clear = true;
  for (const auto &[scope, wallet] : s.wallets) {
    (void)scope;
    const auto &st = wallet.state();
    corrections_clear = corrections_clear && !st.recovery_required && !st.risk_deficit &&
                        st.pending.empty() && st.replacements.empty() && st.fragments.empty();
  }
  out.admission_open = corrections_clear && out.freeze_reasons.empty() && out.deficits.empty();
  return out;
}

// Existing shared planner contract: separate wallet cash balances, never summed.
c::AccountRiskSnapshot LedgerEngine::account_snapshot(const LedgerHandle &base) {
  c::AccountRiskSnapshot out;
  if (!base)
    return out;
  out.revision = base->revision;
  for (const auto &[scope, wallet] : base->wallets) {
    out.cash_accounts.push_back({scope, {wallet.state().cash}});
    if (scope == c::AccountScope::futures)
      out.native_account.futures_cash = wallet.state().cash;
    else
      out.native_account.broker_cash = wallet.state().cash;
    for (const auto &[instrument, steps] : wallet.state().positions) {
      const auto *spec = base->catalog->find(instrument);
      if (spec && steps)
        out.native_account.positions.push_back({instrument, spec->quantity.domain, steps});
    }
  }
  return out;
}

// Pure Risk.evaluate for planners/revalidation: never stages or reserves anything.
Result<RiskEnvelope, LedgerError> LedgerEngine::evaluate(const LedgerHandle &base,
                                                         const std::vector<ChildIntent> &proposed) {
  using R = Result<RiskEnvelope, LedgerError>;
  if (!base) {
    const auto row = refusal("STALE_PLAN", "/base", "ACCOUNT", "", "", Rational{}, Rational{},
                             Retryability::not_retryable, 0);
    return R::failure({row, {row}});
  }
  try {
    std::vector<CommitmentVector> extra;
    for (const auto &intent : proposed) {
      const auto *spec = base->catalog->find(intent.instrument);
      if (!spec)
        refuse("INVALID_QUANTITY", "/evaluate/instrument", Retryability::not_retryable,
               base->revision);
      policy_for(*base, *spec, intent.scope, base->revision);
      const auto limit = from_scaled(intent.limit.coefficient, spec->pricing.scale);
      if (!limit)
        refuse("INVALID_PRICE", "/evaluate/limit", Retryability::not_retryable, base->revision);
      CommitmentRecord child;
      child.child = intent.child;
      child.scope = intent.scope;
      child.instrument = intent.instrument;
      child.side = intent.side;
      child.limit_price = limit.value();
      child.progress_per_native = intent.progress_per_native;
      child.original = intent.quantity;
      if (!normalize(child))
        refuse("INVALID_QUANTITY", "/evaluate/quantity", Retryability::not_retryable,
               base->revision);
      extra.push_back(commitment_vector(*base, child));
    }
    const auto envelope = ledger::evaluate(risk_input(*base, extra));
    if (!envelope)
      return R::failure({envelope.error(), {envelope.error()}});
    return envelope.value();
  } catch (const Refuse &refused) {
    return R::failure(refused.error);
  } catch (const Quarantine &problem) {
    const auto row = refusal(problem.code, problem.path, "ACCOUNT", "", "", Rational{}, Rational{},
                             Retryability::not_retryable, base->revision);
    return R::failure({row, {row}});
  }
}
} // namespace atlas::execution::ledger
