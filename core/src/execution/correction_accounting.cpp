// Engine correction owner for immutable wire economic groups and frozen mandates.
// Complete facts rebuild recorded positions/settlement cash and economic progress
// atomically. Missing counterparts retain old economics, fence dispatch and require
// recovery/reconciliation. No futures notional or fixed-mark P&L becomes cash.
#include <algorithm>
#include <atlas/contracts/financial.hpp>
#include <atlas/execution/correction_accounting.hpp>
#include <set>

namespace atlas::execution {
namespace {
struct Invalid {
  ValidationError error;
};
// Emit stable owner-boundary failures without installing a partially changed state.
void require(bool condition, const char *code, const char *path) {
  if (!condition)
    throw Invalid{{code, path, "invalid correction accounting input"}};
}
// Preserve checked arithmetic failure codes in the correction boundary.
template <class T> T exact(Result<T> result) {
  if (!result)
    throw Invalid{{numeric_error_name(result.error()), "/accounting", "exact arithmetic failed"}};
  return result.value();
}
// Resolve opaque wire identities into the engine's explicit typed ownership domains.
template <class T> T id(const wire::Id &value) { return exact(T::parse(id_hex(value))); }
// Hash complete original wire bytes, independent of outer delivery/report sequences.
wire::Hash group_hash(const wire::EconomicGroup &group) {
  const auto bytes = wire::encode(group);
  require(bool(bytes), "EXECUTION_GROUP_INVALID", "/group");
  return sha256({reinterpret_cast<const char *>(bytes.value().data()), bytes.value().size()}).bytes;
}
// Exclude physical report identity while retaining every correction semantic field.
wire::Hash association_hash(RunId run, c::AccountScope scope, wire::Correction correction) {
  correction.report_id = correction.correction_id;
  const auto bytes = wire::encode(wire::GatewayFrame{run.bytes(), 1, 1, 1, correction});
  require(bool(bytes), "CORRECTION_IDENTITY", "/correction");
  std::string source = scope == c::AccountScope::futures ? "FUTURES" : "BROKER";
  source.append(reinterpret_cast<const char *>(bytes.value().data()), bytes.value().size());
  return sha256(source).bytes;
}
// Money/gross calculations use absolute native exposure without undefined signed negation.
std::int64_t absolute(std::int64_t value) {
  return value < 0 ? exact(checked_mul(value, -1)) : value;
}
} // namespace

// Pin authoritative wallet state and require the explicit material v2 catalog boundary.
CorrectionAccounting::CorrectionAccounting(RunId run, ContentHash configuration,
                                           c::AccountScope scope, Money cash,
                                           std::map<InstrumentId, std::int64_t> positions,
                                           std::shared_ptr<const Catalog> catalog,
                                           AccountLimits limits, std::size_t record_capacity,
                                           std::size_t retained_bytes)
    : catalog_(std::move(catalog)), limits_(std::move(limits)), capacity_(record_capacity),
      bytes_(retained_bytes) {
  if (!catalog_ || catalog_->definitions().contract_version != 2 || !run.valid() ||
      !parse_hash(hash_hex(configuration)) || cash.unit.value() == 0 || !capacity_ || !bytes_)
    throw std::invalid_argument("v2 accounting requires immutable run/catalog/policy identity");
  state_.run = run;
  state_.configuration = configuration;
  state_.scope = scope;
  state_.initial_cash = state_.cash = cash;
  state_.fees = state_.held_margin = state_.reference_gross = {0, cash.unit};
  state_.initial_positions = state_.positions = std::move(positions);
  if (limits_.margin_cap.unit != cash.unit || limits_.fee_cap.unit != cash.unit ||
      limits_.gross_cap.unit != cash.unit)
    throw std::invalid_argument("account risk limits use another wallet currency");
  rebuild(state_);
}
// Bind an engine-owned admitted mandate before any execution can claim progress.
c::Check CorrectionAccounting::bind_parent(ParentAccounting parent) {
  try {
    require(parent.id.valid() && parent.basis.value() != 0 && parent.admitted > Rational{} &&
                !state_.parents.contains(parent.id),
            "PARENT_MAPPING", "/parents");
    auto next = state_;
    parent.residual = parent.admitted;
    next.parents.emplace(parent.id, parent);
    capacity(next);
    state_ = std::move(next);
    return true;
  } catch (const Invalid &e) {
    return c::Check::failure(e.error);
  }
}
// Gateway native child identity cannot substitute a fabricated engine parent or mandate.
c::Check CorrectionAccounting::bind_child(FrozenChildMapping child) {
  try {
    require(child.child.valid() && state_.parents.contains(child.parent) &&
                catalog_->find(child.instrument) && child.progress_per_native > Rational{} &&
                child.domain == catalog_->find(child.instrument)->quantity.domain &&
                child.native_state.original > 0 && child.mapping_version > 0 &&
                bool(parse_hash(hash_hex(child.accepted_semantics))) &&
                (child.side == Side::buy || child.side == Side::sell) &&
                !state_.children.contains(child.child),
            "CHILD_PARENT_MAPPING", "/children");
    require(!child.native_state.terminal_reason || child.native_state.leaves == 0, "LIFECYCLE",
            "/children/leaves");
    auto next = state_;
    next.children.emplace(child.child, std::move(child));
    capacity(next);
    state_ = std::move(next);
    return true;
  } catch (const Invalid &e) {
    return c::Check::failure(e.error);
  }
}
// Only explicitly available/in-planning grants are uncommitted authority, never live child holds.
c::Check CorrectionAccounting::bind_grant(c::Grant grant) {
  try {
    const auto parent = state_.parents.find(grant.parent);
    require(grant.id.valid() && parent != state_.parents.end() &&
                !state_.grants.contains(grant.id) && grant.amount.unit == parent->second.basis &&
                grant.consumed.unit == grant.amount.unit &&
                grant.returned.unit == grant.amount.unit && grant.amount.amount >= Rational{} &&
                grant.consumed.amount >= Rational{} && grant.returned.amount >= Rational{} &&
                exact(add(grant.consumed.amount, grant.returned.amount)) <= grant.amount.amount,
            "GRANT_CONSERVATION", "/grants");
    require(parent->second.lifecycle == c::ParentLifecycle::active &&
                !parent->second.resume_required && !state_.recovery_required &&
                !state_.risk_deficit && state_.pending.empty() && state_.replacements.empty() &&
                state_.fragments.empty(),
            "CORRECTION_RESUME_REQUIRED", "/grants");
    auto next = state_;
    next.grants.emplace(grant.id, grant);
    if (grant.state == c::GrantState::available || grant.state == c::GrantState::in_planning)
      next.parents.at(grant.parent).unspent_grants =
          exact(add(next.parents.at(grant.parent).unspent_grants,
                    exact(subtract(grant.amount.amount,
                                   exact(add(grant.consumed.amount, grant.returned.amount))))));
    const auto &p = next.parents.at(grant.parent);
    require(exact(add(exact(add(p.confirmed, p.maximum_still_fillable)), p.unspent_grants)) <=
                p.admitted,
            "GRANT_CONSERVATION", "/grants");
    capacity(next);
    state_ = std::move(next);
    return true;
  } catch (const Invalid &e) {
    return c::Check::failure(e.error);
  }
}
// Validate immutable ownership, financial units and the exact source content hash.
void CorrectionAccounting::validate_group(const AccountingRecovery &state,
                                          const wire::EconomicGroup &group, wire::Hash hash) const {
  require(group_hash(group) == hash, "HASH_MISMATCH", "/group/content_sha256");
  const auto child = state.children.find(id<ChildId>(group.child_id));
  require(child != state.children.end() && state.parents.contains(child->second.parent),
          "CHILD_PARENT_MAPPING", "/group/child_id");
  require(id<InstrumentId>(group.instrument_id) == child->second.instrument &&
              group.target_quantity > 0 &&
              group.target_quantity <= child->second.native_state.original &&
              group.target_quantity <= INT64_MAX,
          "EXECUTION_OWNER_OR_QUANTITY", "/group");
  if (state.scope == c::AccountScope::futures)
    require(group.settlements.value.empty(), "SETTLEMENT_POLICY_MISMATCH", "/group/settlements");
  std::map<InstrumentId, std::int64_t> positions;
  std::map<InstrumentId, Rational> price_values, price_quantities;
  Rational broker_consideration;
  for (const auto &posting : group.postings.value) {
    const auto instrument_id = id<InstrumentId>(posting.instrument_id);
    const auto *spec = catalog_->find(instrument_id);
    require(spec && posting.position_change != 0, "EXECUTION_POSTING", "/group/postings");
    require((!spec->pricing.lower || posting.allocated_price >= *spec->pricing.lower) &&
                (!spec->pricing.upper || posting.allocated_price < *spec->pricing.upper),
            "ALLOCATION_BOUNDS", "/group/postings/price");
    require(bool(to_scaled_exact(posting.allocated_price, spec->pricing.allocation_scale)),
            "ALLOCATION_PRECISION", "/group/postings/price");
    positions[instrument_id] =
        exact(checked_add(positions[instrument_id], posting.position_change));
    const auto policy = std::find_if(
        catalog_->definitions().allocations.begin(), catalog_->definitions().allocations.end(),
        [&](const auto &a) { return a.id.value() == posting.policy_id; });
    require(policy != catalog_->definitions().allocations.end(), "UNKNOWN_REFERENCE",
            "/group/postings/policy_id");
    require(c::allocation_applies_to(*catalog_, child->second.instrument,
                                     AllocationPolicyId(posting.policy_id)),
            "ALLOCATION_POLICY_BINDING", "/group/postings/policy_id");
    const auto legal = legal_tick(posting.allocated_price, spec->pricing.bands);
    require((legal && legal.value()) || policy->allow_private_off_tick, "ALLOCATION_PRECISION",
            "/group/postings/price");
    const auto quantity = exact(Rational::make(absolute(posting.position_change)));
    price_values[instrument_id] =
        exact(add(price_values[instrument_id], exact(multiply(posting.allocated_price, quantity))));
    price_quantities[instrument_id] = exact(add(price_quantities[instrument_id], quantity));
    if (state.scope == c::AccountScope::broker) {
      auto cash =
          exact(multiply(posting.allocated_price, exact(Rational::make(posting.position_change))));
      cash = exact(multiply(cash, spec->quantity.step));
      cash = exact(multiply(cash, spec->multiplier));
      broker_consideration = exact(subtract(broker_consideration, cash));
    }
  }
  const auto *target = catalog_->find(child->second.instrument);
  const auto &front = target->flattened_exposure.front();
  const auto sign =
      __int128(positions[front.instrument]) * front.signed_contract_ratio < 0 ? -1 : 1;
  require(sign == (child->second.side == Side::buy ? 1 : -1), "EXECUTION_OWNER_SIDE",
          "/group/postings");
  for (const auto &leaf : target->flattened_exposure) {
    require(positions[leaf.instrument] ==
                exact(checked_mul(static_cast<std::int64_t>(group.target_quantity) * sign,
                                  leaf.signed_contract_ratio)),
            "EXECUTION_POSTING", "/group/postings");
    positions.erase(leaf.instrument);
  }
  for (const auto &[key, quantity] : positions) {
    (void)key;
    require(quantity == 0, "EXECUTION_POSTING", "/group/postings");
  }
  const auto price_of = [&](InstrumentId source) {
    require(price_quantities.contains(source), "ALLOCATION_ECONOMICS", "/group/postings");
    return exact(divide(price_values.at(source), price_quantities.at(source)));
  };
  if (target->legs.empty())
    require(price_of(target->id) == group.target_price, "ALLOCATION_ECONOMICS",
            "/group/target_price");
  else {
    const auto quote =
        std::find_if(catalog_->definitions().quotes.begin(), catalog_->definitions().quotes.end(),
                     [&](const auto &q) { return q.id == target->quote_policy; });
    require(quote != catalog_->definitions().quotes.end(), "UNKNOWN_REFERENCE",
            "/group/quote_policy");
    const auto *average = std::get_if<AverageQuote>(&quote->parameters);
    const auto *relative = std::get_if<SettlementRelativeQuote>(&quote->parameters);
    const AffineQuote *affine = std::get_if<AffineQuote>(&quote->parameters);
    if (relative)
      affine = &relative->affine;
    if (const auto *mixed = std::get_if<MixedTickQuote>(&quote->parameters))
      affine = &mixed->affine;
    std::vector<Rational> weights, prices;
    Rational constant, divisor;
    if (average) {
      divisor = average->divisor;
      for (auto source : average->sources) {
        weights.push_back(exact(Rational::make(1)));
        prices.push_back(price_of(source));
      }
    } else {
      require(affine != nullptr, "UNSUPPORTED_POLICY", "/group/quote_policy");
      constant = affine->constant;
      divisor = affine->divisor;
      weights = affine->weights;
      for (std::size_t n = 0; n < affine->sources.size(); ++n) {
        auto price = price_of(affine->sources[n]);
        if (relative) {
          const auto anchor = std::find_if(
              catalog_->definitions().anchors.begin(), catalog_->definitions().anchors.end(),
              [&](const auto &a) { return a.id == relative->anchors[n]; });
          require(anchor != catalog_->definitions().anchors.end(), "UNKNOWN_REFERENCE",
                  "/group/anchors");
          price = exact(subtract(price, anchor->value));
        }
        prices.push_back(price);
      }
    }
    require(exact(c::evaluate_affine(constant, divisor, weights, prices)) == group.target_price,
            "ALLOCATION_ECONOMICS", "/group/target_price");
  }
  if (state.scope == c::AccountScope::broker) {
    Rational actual;
    for (const auto &s : group.settlements.value)
      actual = exact(add(actual, s.exact));
    require(actual == broker_consideration, "SETTLEMENT_POLICY_MISMATCH", "/group/settlements");
  }
  for (const auto &s : group.settlements.value)
    require(s.currency_id == state.cash.unit.value() && s.rounded.currency_id == s.currency_id &&
                exact(subtract(s.exact, exact(from_scaled(s.rounded.amount, 8)))) == s.residual,
            "SETTLEMENT_POLICY_MISMATCH", "/group/settlements");
  for (const auto &fee : group.cumulative_fees.value)
    require(fee.currency_id == state.cash.unit.value() && fee.amount >= 0, "FEE_POLICY_MISMATCH",
            "/group/cumulative_fees");
}
// Derive the complete ledger from active heads and actual recorded settlement vectors.
void CorrectionAccounting::rebuild(AccountingRecovery &state) const {
  state.positions = state.initial_positions;
  state.cash = state.initial_cash;
  state.fees.coefficient = 0;
  state.held_margin.coefficient = state.reference_gross.coefficient = 0;
  state.risk_deficit = false;
  for (auto &[id, parent] : state.parents) {
    (void)id;
    parent.confirmed = parent.historical = Rational{};
  }
  for (auto &[id, child] : state.children) {
    (void)id;
    child.historical_quantity = child.economic_quantity = 0;
  }
  std::map<ChildId, std::int64_t> charged, max_fees;
  std::map<ChildId, std::uint64_t> history_cuts;
  for (const auto &[origin, entry] : state.executions) {
    require(id<ExecutionId>(entry.original.execution_id) == origin, "EXECUTION_LINEAGE",
            "/executions/origin");
    validate_group(state, entry.original, entry.original_hash);
    auto &child = state.children.at(id<ChildId>(entry.original.child_id));
    auto &parent = state.parents.at(child.parent);
    require(UINT64_MAX - child.historical_quantity >= entry.original.target_quantity, "OVERFLOW",
            "/children/historical");
    child.historical_quantity += entry.original.target_quantity;
    parent.historical =
        exact(add(parent.historical, exact(multiply(child.progress_per_native,
                                                    exact(Rational::make(static_cast<std::int64_t>(
                                                        entry.original.target_quantity)))))));
    require(entry.charged_fee >= 0, "FEE_POLICY_MISMATCH", "/executions/charged_fee");
    state.fees.coefficient = exact(checked_add(state.fees.coefficient, entry.charged_fee));
    charged[child.child] = exact(checked_add(charged[child.child], entry.charged_fee));
    std::int64_t cumulative = 0;
    for (const auto &fee : entry.original.cumulative_fees.value)
      cumulative = exact(checked_add(cumulative, fee.amount));
    max_fees[child.child] = std::max(max_fees[child.child], cumulative);
    history_cuts[child.child] =
        std::max(history_cuts[child.child], entry.original.cumulative_target_quantity);
    if (!entry.active)
      continue;
    require(bool(entry.active_hash), "EXECUTION_LINEAGE", "/executions/active_hash");
    validate_group(state, *entry.active, *entry.active_hash);
    child.economic_quantity += entry.active->target_quantity;
    parent.confirmed =
        exact(add(parent.confirmed, exact(multiply(child.progress_per_native,
                                                   exact(Rational::make(static_cast<std::int64_t>(
                                                       entry.active->target_quantity)))))));
    for (const auto &p : entry.active->postings.value) {
      const auto instrument = id<InstrumentId>(p.instrument_id);
      state.positions[instrument] =
          exact(checked_add(state.positions[instrument], p.position_change));
    }
    for (const auto &s : entry.active->settlements.value)
      state.cash.coefficient = exact(checked_add(state.cash.coefficient, s.rounded.amount));
  }
  for (const auto &[id, child] : state.children)
    require(charged[id] == max_fees[id] && history_cuts[id] == child.historical_quantity,
            "RECOVERY_HISTORY_MISSING", "/children/history");
  state.cash.coefficient = exact(checked_add(state.cash.coefficient, -state.fees.coefficient));
  for (auto &[id, parent] : state.parents) {
    (void)id;
    parent.residual = std::max(Rational{}, exact(subtract(parent.admitted, parent.confirmed)));
    parent.accounting_revision = state.revision;
    if (parent.lifecycle == c::ParentLifecycle::terminal && parent.residual > Rational{} &&
        parent.outcome == c::TerminalOutcome::filled)
      parent.outcome = c::TerminalOutcome::failed_with_residual;
    if (exact(add(exact(add(parent.confirmed, parent.maximum_still_fillable)),
                  parent.unspent_grants)) > parent.admitted)
      state.risk_deficit = true;
  }
  for (auto it = state.positions.begin(); it != state.positions.end();) {
    if (!it->second) {
      it = state.positions.erase(it);
      continue;
    }
    const auto *spec = catalog_->find(it->first);
    require(spec != nullptr, "UNKNOWN_REFERENCE", "/positions");
    const auto lots = absolute(it->second);
    if (state.scope == c::AccountScope::futures)
      state.held_margin.coefficient =
          exact(checked_add(state.held_margin.coefficient,
                            exact(checked_mul(lots, spec->admission.margin.coefficient))));
    else if (it->second < 0)
      state.risk_deficit = true;
    const auto anchor =
        std::find_if(catalog_->definitions().anchors.begin(), catalog_->definitions().anchors.end(),
                     [&](const auto &a) { return a.id == spec->admission.reference; });
    require(anchor != catalog_->definitions().anchors.end(), "UNKNOWN_REFERENCE",
            "/positions/reference");
    const auto value =
        exact(multiply(exact(multiply(anchor->value, spec->multiplier)), spec->quantity.step));
    const auto gross =
        exact(to_scaled_exact(value < Rational{} ? exact(subtract(Rational{}, value)) : value, 8));
    state.reference_gross.coefficient =
        exact(checked_add(state.reference_gross.coefficient, exact(checked_mul(lots, gross))));
    for (const auto &row : spec->admission.stress_rows)
      if (exact(multiply(exact(Rational::make(lots)), row.coefficient)) > row.limit)
        state.risk_deficit = true;
    ++it;
  }
  if (state.cash.coefficient < state.held_margin.coefficient ||
      state.held_margin.coefficient > limits_.margin_cap.coefficient ||
      state.reference_gross.coefficient > limits_.gross_cap.coefficient ||
      state.fees.coefficient > limits_.fee_cap.coefficient)
    state.risk_deficit = true;
}
// Bounds are conservative serialized-retention bounds and never permit history eviction.
void CorrectionAccounting::capacity(const AccountingRecovery &state) const {
  require(state.children.size() <= capacity_ && state.parents.size() <= 64 &&
              state.retained_group_hashes.size() <= capacity_ && state.grants.size() <= capacity_ &&
              state.executions.size() + state.applied.size() + state.pending.size() +
                      state.replacements.size() + state.fragments.size() <=
                  capacity_,
          "ACCOUNTING_RETENTION_EXHAUSTED", "/accounting/retention");
  std::uint64_t bytes = state.retained_group_hashes.size() * 64 + state.grants.size() * 512 + 4096 +
                        state.children.size() * 1024 + state.parents.size() * 1024 +
                        state.applied.size() * 1024 + state.pending.size() * 1024;
  for (const auto &[id, entry] : state.executions) {
    (void)id;
    bytes += 16 * wire::encode(entry.original).value().size();
    if (entry.active)
      bytes += 16 * wire::encode(*entry.active).value().size();
  }
  for (const auto &[id, group] : state.replacements) {
    (void)id;
    const auto encoded = wire::encode(group.group);
    require(bool(encoded), "EXECUTION_GROUP_INVALID", "/accounting/replacements");
    bytes += 16 * encoded.value().size();
  }
  for (const auto &[id, fragment] : state.fragments) {
    (void)id;
    bytes += 1024;
    for (const auto &part : fragment.parts)
      if (part)
        bytes += part->size();
  }
  require(bytes <= bytes_, "ACCOUNTING_RETENTION_EXHAUSTED", "/accounting/retained_bytes");
}
// Entering pending/reconciling state invalidates queued unsent work without releasing live holds.
void CorrectionAccounting::fence(AccountingRecovery &state, ParentId id,
                                 c::CorrectionState condition) const {
  auto &parent = state.parents.at(id);
  parent.correction_state = condition;
  parent.resume_required = true;
  if (parent.lifecycle == c::ParentLifecycle::active)
    parent.lifecycle = c::ParentLifecycle::pause_requested;
  for (auto &[id, grant] : state.grants) {
    (void)id;
    if (grant.parent != parent.id ||
        (grant.state != c::GrantState::available && grant.state != c::GrantState::in_planning))
      continue;
    const auto returned = exact(
        subtract(grant.amount.amount, exact(add(grant.consumed.amount, grant.returned.amount))));
    grant.returned.amount = exact(add(grant.returned.amount, returned));
    grant.state = c::GrantState::returned;
    parent.unspent_grants = exact(subtract(parent.unspent_grants, returned));
  }
  require(state.work_generation != UINT64_MAX, "OVERFLOW", "/work_generation");
  ++state.work_generation;
}
// Original fills are distinct historical activity; replacement groups never take this path.
c::Check CorrectionAccounting::original(const wire::EconomicGroup &group, wire::Hash hash) {
  try {
    validate_group(state_, group, hash);
    const auto execution = id<ExecutionId>(group.execution_id);
    if (const auto known = state_.retained_group_hashes.find(execution);
        known != state_.retained_group_hashes.end()) {
      require(known->second == hash, "EXECUTION_IDENTITY_CONFLICT", "/group");
      return true;
    }
    require(!state_.replacements.contains(execution), "PENDING_CORRECTION_GROUP", "/group");
    const auto &child = state_.children.at(id<ChildId>(group.child_id));
    if (group.cumulative_target_quantity <= child.historical_quantity)
      return replacement(group, hash);
    require(UINT64_MAX - child.historical_quantity >= group.target_quantity &&
                group.cumulative_target_quantity ==
                    child.historical_quantity + group.target_quantity,
            "EXECUTION_HISTORY_GAP", "/group/cumulative_target_quantity");
    for (const auto &[key, pending] : state_.pending) {
      (void)key;
      require(pending.replacement_execution != group.execution_id, "PENDING_CORRECTION_GROUP",
              "/group");
    }
    auto next = state_;
    std::int64_t prior_fees = 0;
    for (const auto &[id, entry] : next.executions) {
      (void)id;
      if (entry.original.child_id == group.child_id)
        prior_fees = exact(checked_add(prior_fees, entry.charged_fee));
    }
    std::int64_t cumulative = 0;
    for (const auto &fee : group.cumulative_fees.value)
      cumulative = exact(checked_add(cumulative, fee.amount));
    require(cumulative >= prior_fees, "FEE_POLICY_MISMATCH", "/group/cumulative_fees");
    next.executions.emplace(execution,
                            AccountingEntry{group, hash, group, hash, cumulative - prior_fees, {}});
    next.retained_group_hashes.emplace(execution, hash);
    require(next.revision != UINT64_MAX, "OVERFLOW", "/accounting_revision");
    ++next.revision;
    rebuild(next);
    capacity(next);
    state_ = std::move(next);
    return true;
  } catch (const Invalid &e) {
    state_.recovery_required = true;
    return c::Check::failure(e.error);
  }
}
// Group-first delivery is quarantined and fences work without temporarily posting a second fill.
c::Check CorrectionAccounting::replacement(const wire::EconomicGroup &group, wire::Hash hash) {
  try {
    validate_group(state_, group, hash);
    const auto execution = id<ExecutionId>(group.execution_id);
    if (const auto known = state_.retained_group_hashes.find(execution);
        known != state_.retained_group_hashes.end()) {
      require(known->second == hash, "EXECUTION_IDENTITY_CONFLICT", "/replacement");
      return true;
    }
    if (const auto known = state_.replacements.find(execution);
        known != state_.replacements.end()) {
      require(known->second.hash == hash, "EXECUTION_IDENTITY_CONFLICT", "/replacement");
      return true;
    }
    auto next = state_;
    next.replacements.emplace(execution, ReplacementGroup{group, hash});
    fence(next, next.children.at(id<ChildId>(group.child_id)).parent,
          c::CorrectionState::pending_group);
    for (auto it = next.pending.begin(); it != next.pending.end(); ++it)
      if (it->second.replacement_execution == group.execution_id) {
        const auto association = it->second;
        apply(next, association);
        break;
      }
    capacity(next);
    state_ = std::move(next);
    return true;
  } catch (const Invalid &e) {
    state_.recovery_required = true;
    return c::Check::failure(e.error);
  }
}
// Complete associations apply one effective-head transition and one account revision.
void CorrectionAccounting::apply(AccountingRecovery &state,
                                 const wire::Correction &association) const {
  auto entry = std::find_if(state.executions.begin(), state.executions.end(), [&](const auto &v) {
    return v.second.active && v.second.active->execution_id == association.prior_execution_id;
  });
  require(entry != state.executions.end() &&
              entry->second.active->group_version == association.prior_group_version &&
              entry->second.active->child_id == association.child_id,
          "CORRECTION_STALE_HEAD", "/correction/prior_execution_id");
  const auto prior = *entry->second.active;
  const auto prior_hash = *entry->second.active_hash;
  std::optional<wire::Hash> replacement_hash;
  if (association.replacement_execution) {
    const auto replacement =
        state.replacements.find(id<ExecutionId>(*association.replacement_execution));
    require(replacement != state.replacements.end(), "PENDING_CORRECTION_GROUP",
            "/correction/replacement");
    const auto &group = replacement->second.group;
    require(group.child_id == prior.child_id && group.instrument_id == prior.instrument_id &&
                group.target_quantity == prior.target_quantity &&
                group.cumulative_target_quantity == prior.cumulative_target_quantity &&
                group.target_leaves == prior.target_leaves,
            "CORRECTION_OWNER_OR_QUANTITY", "/correction/replacement");
    std::map<wire::Id, __int128> delta;
    for (const auto &p : prior.postings.value)
      delta[p.instrument_id] -= p.position_change;
    for (const auto &p : group.postings.value)
      delta[p.instrument_id] += p.position_change;
    for (const auto &[id, quantity] : delta) {
      (void)id;
      require(quantity == 0, "CORRECTION_POSITION_VECTOR", "/correction/replacement");
    }
    require(group.cumulative_fees.value.size() == prior.cumulative_fees.value.size(),
            "FEE_POLICY_MISMATCH", "/correction");
    for (std::size_t n = 0; n < prior.cumulative_fees.value.size(); ++n)
      require(group.cumulative_fees.value[n].amount == prior.cumulative_fees.value[n].amount &&
                  group.cumulative_fees.value[n].currency_id ==
                      prior.cumulative_fees.value[n].currency_id,
              "FEE_POLICY_MISMATCH", "/correction");
    entry->second.active = group;
    entry->second.active_hash = replacement->second.hash;
    replacement_hash = replacement->second.hash;
    state.retained_group_hashes.emplace(id<ExecutionId>(group.execution_id),
                                        replacement->second.hash);
    state.replacements.erase(replacement);
  } else {
    entry->second.active.reset();
    entry->second.active_hash.reset();
  }
  const auto correction_id = id<CommandId>(association.correction_id);
  entry->second.corrections.push_back(association.correction_id);
  state.applied.emplace(correction_id,
                        AppliedCorrection{association,
                                          association_hash(state.run, state.scope, association),
                                          prior_hash, replacement_hash});
  state.pending.erase(correction_id);
  require(state.revision != UINT64_MAX, "OVERFLOW", "/accounting_revision");
  ++state.revision;
  fence(state, state.children.at(id<ChildId>(association.child_id)).parent,
        c::CorrectionState::reconciling);
  rebuild(state);
}
// Dedup completed semantics before requiring the prior execution to remain the active head.
c::Check CorrectionAccounting::correction(const wire::Correction &association) {
  try {
    const auto digest = association_hash(state_.run, state_.scope, association);
    const auto correction_id = id<CommandId>(association.correction_id);
    if (const auto known = state_.applied.find(correction_id); known != state_.applied.end()) {
      require(known->second.semantic_hash == digest, "CORRECTION_IDENTITY_CONFLICT", "/correction");
      return true;
    }
    if (const auto known = state_.pending.find(correction_id); known != state_.pending.end()) {
      require(association_hash(state_.run, state_.scope, known->second) == digest,
              "CORRECTION_IDENTITY_CONFLICT", "/correction");
      return true;
    }
    for (const auto &[key, pending] : state_.pending) {
      (void)key;
      require(pending.prior_execution_id != association.prior_execution_id &&
                  (!association.replacement_execution ||
                   pending.replacement_execution != association.replacement_execution),
              "CORRECTION_HEAD_PENDING", "/correction");
    }
    const auto child = state_.children.find(id<ChildId>(association.child_id));
    require(child != state_.children.end(), "CHILD_PARENT_MAPPING", "/correction/child_id");
    const auto prior =
        std::find_if(state_.executions.begin(), state_.executions.end(), [&](const auto &entry) {
          return entry.second.active &&
                 entry.second.active->execution_id == association.prior_execution_id &&
                 entry.second.active->group_version == association.prior_group_version;
        });
    require(prior != state_.executions.end(), "CORRECTION_STALE_HEAD",
            "/correction/prior_execution_id");
    require(prior->second.active->child_id == association.child_id, "CORRECTION_OWNER_OR_QUANTITY",
            "/correction/child_id");
    if (association.replacement_execution)
      require(!state_.retained_group_hashes.contains(
                  id<ExecutionId>(*association.replacement_execution)),
              "EXECUTION_IDENTITY_CONFLICT", "/correction/replacement");
    auto next = state_;
    if (association.replacement_execution &&
        !next.replacements.contains(id<ExecutionId>(*association.replacement_execution))) {
      next.pending.emplace(correction_id, association);
      fence(next, child->second.parent, c::CorrectionState::pending_group);
    } else
      apply(next, association);
    capacity(next);
    state_ = std::move(next);
    return true;
  } catch (const Invalid &e) {
    state_.recovery_required = true;
    return c::Check::failure(e.error);
  }
}
// Decode only the unchanged LAB private carrier; no native market decoder is implied.
c::Check CorrectionAccounting::consume(std::span<const std::uint8_t> bytes) {
  try {
    const auto decoded = wire::decode_gateway(bytes);
    require(bool(decoded) && decoded.consumed == bytes.size(), "PRIVATE_REPORT_INVALID", "/frame");
    require(decoded.frame->run_id == state_.run.bytes(), "RUN_IDENTITY", "/frame/run_id");
    if (const auto *association = std::get_if<wire::Correction>(&decoded.frame->payload)) {
      const auto child = state_.children.find(id<ChildId>(association->child_id));
      require(child != state_.children.end() &&
                  catalog_->find(child->second.instrument)->endpoint.value() ==
                      decoded.frame->endpoint_id,
              "CHILD_PARENT_MAPPING", "/correction/endpoint");
      return correction(*association);
    }
    if (const auto *report = std::get_if<wire::OrderReport>(&decoded.frame->payload)) {
      const auto child = state_.children.find(id<ChildId>(report->child_id));
      require(child != state_.children.end(), "CHILD_PARENT_MAPPING", "/report/child_id");
      const auto *spec = catalog_->find(child->second.instrument);
      require(spec->endpoint.value() == decoded.frame->endpoint_id &&
                  report->state.original == child->second.native_state.original &&
                  report->state.filled >= child->second.historical_quantity &&
                  (!child->second.native_state.terminal_reason ||
                   report->state.terminal_reason.has_value()),
              "PRIVATE_REPORT_STALE", "/report/state");
      auto next = state_;
      next.children.at(child->first).native_state = report->state;
      state_ = std::move(next);
      return true;
    }
    const auto *fragment = std::get_if<wire::ExecutionFragment>(&decoded.frame->payload);
    if (!fragment)
      return true;
    const auto child = state_.children.find(id<ChildId>(fragment->child_id));
    require(child != state_.children.end() &&
                catalog_->find(child->second.instrument)->endpoint.value() ==
                    decoded.frame->endpoint_id,
            "CHILD_PARENT_MAPPING", "/fragment/child_id");
    const auto execution = id<ExecutionId>(fragment->execution_id);
    const auto known = state_.retained_group_hashes.find(execution);
    const bool retained = known != state_.retained_group_hashes.end();
    if (retained) {
      require(known->second == fragment->group_hash, "EXECUTION_IDENTITY_CONFLICT",
              "/fragment/group_hash");
      if (fragment->fragment_count == 1 && fragment->fragment_index == 0) {
        const auto group = wire::decode_group(fragment->fragment.value);
        require(bool(group) && group.consumed == fragment->fragment.value.size() &&
                    group.frame->execution_id == fragment->execution_id &&
                    group.frame->child_id == fragment->child_id &&
                    group.frame->group_version == fragment->group_version,
                "EXECUTION_GROUP_INVALID", "/fragment/content");
        validate_group(state_, *group.frame, known->second);
        return true;
      }
    }
    require(fragment->fragment_count > 0 && fragment->fragment_count <= 64 &&
                fragment->fragment_index < fragment->fragment_count,
            "FRAGMENT_BOUND", "/fragment");
    auto next = state_;
    const auto [at, inserted] = next.fragments.try_emplace(
        execution,
        FragmentRecord{fragment->child_id, fragment->group_version, fragment->group_hash,
                       std::vector<std::optional<wire::Bytes>>(fragment->fragment_count)});
    auto &record = at->second;
    require(record.child == fragment->child_id && record.version == fragment->group_version &&
                record.hash == fragment->group_hash &&
                record.parts.size() == fragment->fragment_count,
            "FRAGMENT_IDENTITY_CONFLICT", "/fragment");
    auto &part = record.parts[fragment->fragment_index];
    if (part)
      require(*part == fragment->fragment.value, "FRAGMENT_IDENTITY_CONFLICT", "/fragment/content");
    else
      part = fragment->fragment.value;
    if (inserted && !retained && child->second.native_state.terminal_reason &&
        child->second.historical_quantity)
      fence(next, child->second.parent, c::CorrectionState::pending_group);
    capacity(next);
    if (std::any_of(record.parts.begin(), record.parts.end(),
                    [](const auto &part) { return !part; })) {
      state_ = std::move(next);
      return true;
    }
    wire::Bytes body;
    for (const auto &part : record.parts)
      body.insert(body.end(), part->begin(), part->end());
    const auto group = wire::decode_group(body);
    require(bool(group) && group.consumed == body.size() &&
                group.frame->execution_id == fragment->execution_id &&
                group.frame->child_id == fragment->child_id &&
                group.frame->group_version == fragment->group_version,
            "EXECUTION_GROUP_INVALID", "/fragment/content");
    validate_group(next, *group.frame, fragment->group_hash);
    next.fragments.erase(execution);
    state_ = std::move(next);
    if (retained)
      return true;
    const bool replacement_group =
        group.frame->cumulative_target_quantity <=
            state_.children.at(id<ChildId>(group.frame->child_id)).historical_quantity ||
        std::any_of(state_.pending.begin(), state_.pending.end(), [&](const auto &a) {
          return a.second.replacement_execution == group.frame->execution_id;
        });
    return replacement_group ? replacement(*group.frame, fragment->group_hash)
                             : original(*group.frame, fragment->group_hash);
  } catch (const Invalid &e) {
    state_.recovery_required = true;
    return c::Check::failure(e.error);
  }
}

// Reconciliation observes real owner acknowledgements and never clears live reservations
// implicitly.
c::Check CorrectionAccounting::reconcile(ParentId parent, std::uint64_t generation, bool live,
                                         bool public_holds) {
  try {
    require(state_.parents.contains(parent) && !state_.recovery_required && !state_.risk_deficit &&
                state_.pending.empty() && state_.replacements.empty() && state_.fragments.empty() &&
                generation == state_.work_generation && live && public_holds,
            "CORRECTION_RECONCILIATION", "/parent");
    auto &p = state_.parents.at(parent);
    p.correction_state = c::CorrectionState::reconciled;
    if (p.lifecycle == c::ParentLifecycle::pause_requested)
      p.lifecycle = c::ParentLifecycle::paused;
    return true;
  } catch (const Invalid &e) {
    return c::Check::failure(e.error);
  }
}
// A terminal or cancel-requested instruction cannot become replacement demand through resume.
c::Check CorrectionAccounting::resume(ParentId parent, std::int64_t now) {
  try {
    require(state_.parents.contains(parent), "PARENT_MAPPING", "/parent");
    auto &p = state_.parents.at(parent);
    require(!state_.recovery_required && !state_.risk_deficit && state_.pending.empty() &&
                state_.replacements.empty() && state_.fragments.empty() &&
                p.lifecycle == c::ParentLifecycle::paused &&
                p.correction_state == c::CorrectionState::reconciled && now <= p.deadline_ns &&
                p.residual > Rational{},
            "CORRECTION_RESUME_REQUIRED", "/parent");
    p.resume_required = false;
    p.lifecycle = c::ParentLifecycle::active;
    return true;
  } catch (const Invalid &e) {
    return c::Check::failure(e.error);
  }
}
// Dispatch checks the same revision/generation fence used to invalidate planning proposals.
bool CorrectionAccounting::can_dispatch(ParentId parent, WorkToken token) const {
  const auto p = state_.parents.find(parent);
  for (const auto &[id, child] : state_.children) {
    (void)id;
    if (child.native_state.terminal_reason &&
        child.native_state.filled != child.historical_quantity)
      return false;
  }
  return p != state_.parents.end() && !state_.recovery_required && !state_.risk_deficit &&
         state_.pending.empty() && state_.replacements.empty() && state_.fragments.empty() &&
         p->second.lifecycle == c::ParentLifecycle::active && !p->second.resume_required &&
         token.accounting_revision == state_.revision && token.generation == state_.work_generation;
}
// Tokens are explicit owner-version stamps, never a new quantity authorization.
WorkToken CorrectionAccounting::token() const { return {state_.revision, state_.work_generation}; }
// Copy a complete owned v2 checkpoint for persistence/recovery validation.
AccountingRecovery CorrectionAccounting::checkpoint() const { return state_; }
// Verify identities, policies, mappings, current economics and dedup history before recovery
// install.
c::Check CorrectionAccounting::restore(const AccountingRecovery &checkpoint) {
  try {
    require(checkpoint.format_version == 2 && checkpoint.run == state_.run &&
                checkpoint.configuration == state_.configuration &&
                checkpoint.scope == state_.scope &&
                checkpoint.correction_policy == "ECONOMIC_REVERSAL_PAUSE_V1" &&
                checkpoint.fee_policy == "RETAIN_CUMULATIVE_CHARGES_V1" &&
                checkpoint.futures_cash_policy == "FEES_ONLY_NO_SETTLEMENT_V1",
            "RECOVERY_IDENTITY_OR_POLICY", "/checkpoint");
    require(checkpoint.initial_cash == state_.initial_cash &&
                checkpoint.initial_positions == state_.initial_positions &&
                checkpoint.cash.unit == state_.initial_cash.unit &&
                checkpoint.fees.unit == state_.initial_cash.unit &&
                checkpoint.held_margin.unit == state_.initial_cash.unit &&
                checkpoint.reference_gross.unit == state_.initial_cash.unit,
            "RECOVERY_IDENTITY_OR_POLICY", "/checkpoint/initial_account");
    for (const auto &[child, mapping] : checkpoint.children) {
      const auto known = state_.children.find(child);
      require(known != state_.children.end() && known->second.parent == mapping.parent &&
                  known->second.instrument == mapping.instrument &&
                  known->second.domain == mapping.domain && known->second.side == mapping.side &&
                  known->second.accepted_semantics == mapping.accepted_semantics &&
                  known->second.mapping_version == mapping.mapping_version &&
                  known->second.progress_per_native == mapping.progress_per_native,
              "CHILD_PARENT_MAPPING", "/checkpoint/children");
    }
    for (const auto &[parent, mapping] : checkpoint.parents) {
      const auto known = state_.parents.find(parent);
      require(known != state_.parents.end() && known->second.admitted == mapping.admitted &&
                  known->second.basis == mapping.basis,
              "PARENT_MAPPING", "/checkpoint/parents");
    }
    auto rebuilt = checkpoint;
    for (const auto &[execution, group] : rebuilt.replacements) {
      require(execution == id<ExecutionId>(group.group.execution_id), "RECOVERY_HISTORY_MISSING",
              "/checkpoint/replacements");
      validate_group(rebuilt, group.group, group.hash);
    }
    for (const auto &[correction, association] : rebuilt.pending) {
      require(correction == id<CommandId>(association.correction_id) &&
                  association.replacement_execution.has_value(),
              "RECOVERY_HISTORY_MISSING", "/checkpoint/pending");
    }
    rebuild(rebuilt);
    capacity(rebuilt);
    require(rebuilt.cash == checkpoint.cash && rebuilt.positions == checkpoint.positions &&
                rebuilt.fees == checkpoint.fees && rebuilt.held_margin == checkpoint.held_margin &&
                rebuilt.reference_gross == checkpoint.reference_gross,
            "RECOVERY_LEDGER_MISMATCH", "/checkpoint");
    for (const auto &[id, parent] : rebuilt.parents)
      require(parent.confirmed == checkpoint.parents.at(id).confirmed &&
                  parent.historical == checkpoint.parents.at(id).historical &&
                  parent.residual == checkpoint.parents.at(id).residual,
              "RECOVERY_PROGRESS_MISMATCH", "/checkpoint/parents");
    for (const auto &[execution, fragment] : rebuilt.fragments) {
      (void)execution;
      require(rebuilt.children.contains(id<ChildId>(fragment.child)) && fragment.version > 0 &&
                  !fragment.parts.empty() && fragment.parts.size() <= 64,
              "RECOVERY_HISTORY_MISSING", "/checkpoint/fragments");
      for (const auto &part : fragment.parts)
        if (part)
          require(part->size() <= 60000, "FRAGMENT_BOUND", "/checkpoint/fragments");
    }
    for (const auto &[child, mapping] : rebuilt.children)
      require(!mapping.native_state.terminal_reason ||
                  mapping.native_state.filled == mapping.historical_quantity,
              "RECOVERY_HISTORY_MISSING", "/checkpoint/children");
    for (const auto &[id, correction] : rebuilt.applied) {
      require(id == execution::id<CommandId>(correction.association.correction_id) &&
                  correction.semantic_hash ==
                      association_hash(rebuilt.run, rebuilt.scope, correction.association),
              "CORRECTION_IDENTITY_CONFLICT", "/checkpoint/corrections");
      const auto prior = rebuilt.retained_group_hashes.find(
          execution::id<ExecutionId>(correction.association.prior_execution_id));
      require(prior != rebuilt.retained_group_hashes.end() &&
                  prior->second == correction.prior_hash,
              "RECOVERY_HISTORY_MISSING", "/checkpoint/corrections");
    }
    for (const auto &[child, mapping] : rebuilt.children) {
      const auto &expected = checkpoint.children.at(child);
      require(mapping.historical_quantity == expected.historical_quantity &&
                  mapping.economic_quantity == expected.economic_quantity,
              "RECOVERY_PROGRESS_MISMATCH", "/checkpoint/children");
    }
    const auto generation = std::max(state_.work_generation, rebuilt.work_generation);
    require(generation != UINT64_MAX, "OVERFLOW", "/checkpoint/work_generation");
    rebuilt.work_generation = generation + 1;
    state_ = std::move(rebuilt);
    return true;
  } catch (const Invalid &e) {
    state_.recovery_required = true;
    return c::Check::failure(e.error);
  }
}
// Contain strict arithmetic/ledger validation failures at the recovery boundary.
c::Check CorrectionAccounting::rebuild_recovery(AccountingRecovery &candidate) const {
  try {
    rebuild(candidate);
    capacity(candidate);
    return true;
  } catch (const Invalid &error) {
    return c::Check::failure(error.error);
  }
}

// Expose actual corrected ledger and readiness, keeping valuation a separately requested view.
const AccountingRecovery &CorrectionAccounting::state() const { return state_; }
// Fixed-mark analytical valuation never changes the settlement ledger or account revision.
Result<Rational, ValidationError>
CorrectionAccounting::valuation(const std::map<InstrumentId, Rational> &marks) const {
  try {
    Rational result;
    for (const auto &[id, entry] : state_.executions) {
      (void)id;
      if (!entry.active)
        continue;
      for (const auto &posting : entry.active->postings.value) {
        const auto instrument = execution::id<InstrumentId>(posting.instrument_id);
        const auto mark = marks.find(instrument);
        require(mark != marks.end(), "VALUATION_MARK_UNAVAILABLE", "/valuation");
        const auto *spec = catalog_->find(instrument);
        auto contribution = exact(subtract(mark->second, posting.allocated_price));
        contribution = exact(multiply(contribution, spec->multiplier));
        contribution = exact(multiply(contribution, spec->quantity.step));
        contribution =
            exact(multiply(contribution, exact(Rational::make(posting.position_change))));
        result = exact(add(result, contribution));
      }
    }
    return result;
  } catch (const Invalid &e) {
    return Result<Rational, ValidationError>::failure(e.error);
  }
}
} // namespace atlas::execution
