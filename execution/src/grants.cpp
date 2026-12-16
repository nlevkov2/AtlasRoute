// Exact grant conservation and transitions (core-oms spec §6.1–§6.2; master §8.8).
// Engine/core scheduler owner; core thread inside one CoreTransaction. Grant release
// uses cumulative entitlement so repeated timers never release the same budget twice;
// existing AVAILABLE grants wake on retry/liveness timers even when their existence
// makes the new-authority formula zero (spec §6.3 G-02).
#include <atlas/execution/grants.hpp>
#include <atlas/execution/oms.hpp>

namespace atlas::execution {

// amount - consumed - returned, exactly.
Rational grant_remainder(const c::Grant &grant) {
  return rsub(rsub(grant.amount.amount, grant.consumed.amount), grant.returned.amount);
}

namespace {
// Count live (AVAILABLE/IN_PLANNING) grants across all parents.
std::size_t live_grants(const CoreState &state) {
  std::size_t live = 0;
  for (const auto &[id, row] : state.parents)
    live += row->live_grant.has_value();
  return live;
}
} // namespace

// Create one AVAILABLE grant per eligible parent from cumulative entitlement.
void release_grants(CoreTransaction &txn, const SchedulerPort &scheduler) {
  auto &state = txn.next();
  // New authority is suppressed while the run is not RUNNING or account dispatch is
  // fenced; existing commitments are still managed by the reducers.
  if (state.lifecycle != RunLifecycle::running || state.account_fenced || state.stop_latched)
    return;
  std::vector<ParentId> eligible;
  for (const auto &[id, row] : state.parents)
    if (row->lifecycle == c::ParentLifecycle::active && !row->live_grant && !row->open_wave &&
        !row->deadline_passed && !row->deficit && !row->awaiting_fresh_view &&
        row->correction_state == c::CorrectionState::none && txn.now() < row->deadline_ns &&
        txn.now() >= row->start_ns)
      eligible.push_back(id);
  for (const auto &id : eligible) {
    if (live_grants(state) >= txn.policy().live_grants)
      return;
    const auto &p = *txn.find_parent(id);
    ScheduleInput input;
    input.schedule = p.spec.schedule;
    input.target = p.target;
    input.confirmed = p.confirmed;
    input.unresolved = unresolved_progress(state, p);
    input.unspent = unspent_grant(state, p);
    input.now_ns = txn.now();
    input.atom = p.atom;
    input.volume_bins = p.bins;
    auto decision = scheduler.evaluate(input);
    if (!decision) {
      txn.parent(id).blockers.insert(Blocker::data);
      continue;
    }
    if (decision.value().next_timer_ns)
      txn.arm(TimerKind::schedule, id.bytes(), *decision.value().next_timer_ns);
    // Positive residual within admitted tolerance stops further releases (spec §4.2).
    auto residual = rsub(p.target, p.confirmed);
    if (residual <= p.spec.limits.residual_tolerance.amount && residual > Rational{} &&
        input.unresolved == Rational{})
      continue;
    auto authority = decision.value().new_authority;
    if (authority <= Rational{})
      continue;
    GrantRow row;
    row.grant.id = txn.new_grant();
    row.grant.parent = id;
    row.grant.parent_version = p.decision_version + 1;
    row.grant.config_version = p.configuration_version;
    row.grant.state = c::GrantState::available;
    row.grant.amount = {authority, p.spec.exposure_basis};
    row.grant.consumed = {Rational{}, p.spec.exposure_basis};
    row.grant.returned = {Rational{}, p.spec.exposure_basis};
    row.grant.expiry = p.spec.schedule.deadline;
    row.grant.expiry.value_ns = std::min(p.deadline_ns, txn.now() + txn.policy().grant_expiry_ns);
    auto grant_id = row.grant.id;
    auto expiry = row.grant.expiry.value_ns;
    txn.insert(std::move(row));
    auto &parent = txn.parent(id);
    parent.live_grant = grant_id;
    parent.grants.push_back(grant_id);
    ++parent.decision_version; // grant ownership changed: active plans are invalidated
    parent.retry_attempts = 0;
    parent.parked = false;
    parent.blockers.erase(Blocker::data);
    txn.arm(TimerKind::grant_expiry, grant_id.bytes(), expiry);
    txn.event("grant.created", id, std::nullopt, decision.value().reason);
  }
}

// Return the live remainder exactly once; a COMMITTED/RETURNED grant is a no-op.
void return_grant(CoreTransaction &txn, const GrantId &id, const std::string &reason) {
  const auto *existing = txn.find_grant(id);
  if (!existing || (existing->grant.state != c::GrantState::available &&
                    existing->grant.state != c::GrantState::in_planning))
    return;
  auto &g = txn.grant(id);
  g.grant.returned.amount = radd(g.grant.returned.amount, grant_remainder(g.grant));
  g.grant.state = c::GrantState::returned;
  g.last_reason = reason;
  ++g.revision;
  txn.disarm(TimerKind::grant_retry, id.bytes());
  txn.disarm(TimerKind::grant_expiry, id.bytes());
  auto &parent = txn.parent(g.grant.parent);
  if (parent.live_grant == id)
    parent.live_grant.reset();
  ++parent.decision_version;
  txn.event("grant.returned", g.grant.parent, std::nullopt, reason);
}

// Transfer the authorized progress and return the balance in the same transaction.
void commit_grant(CoreTransaction &txn, const GrantId &id, Rational consumed) {
  auto &g = txn.grant(id);
  require(g.grant.state == c::GrantState::in_planning, "GRANT_STATE", "grant not in planning");
  auto remainder = grant_remainder(g.grant);
  require(consumed > Rational{} && consumed <= remainder, "GRANT_CONSERVATION",
          "consumption exceeds live remainder");
  g.grant.consumed.amount = radd(g.grant.consumed.amount, consumed);
  g.grant.returned.amount = radd(g.grant.returned.amount, rsub(remainder, consumed));
  g.grant.state = c::GrantState::committed;
  g.job.reset();
  ++g.revision;
  txn.disarm(TimerKind::grant_retry, id.bytes());
  txn.disarm(TimerKind::grant_expiry, id.bytes());
  auto &parent = txn.parent(g.grant.parent);
  if (parent.live_grant == id)
    parent.live_grant.reset();
  ++parent.decision_version;
}

// Return IN_PLANNING authority to AVAILABLE with the bounded retry ladder.
void retry_grant(CoreTransaction &txn, const GrantId &id, const std::string &reason) {
  const auto *existing = txn.find_grant(id);
  if (!existing || existing->grant.state == c::GrantState::committed ||
      existing->grant.state == c::GrantState::returned)
    return;
  auto &g = txn.grant(id);
  g.grant.state = c::GrantState::available;
  g.job.reset();
  g.last_reason = reason;
  ++g.revision;
  ++g.attempts;
  auto &parent = txn.parent(g.grant.parent);
  parent.live_job.reset();
  ++parent.retry_attempts;
  const auto &ladder = txn.policy().retry_ns;
  std::int64_t delay;
  // At most `rapid_attempts` rapid retries per improvement generation, then park on
  // the liveness timer; a material improvement resets the ladder (apply_market_update).
  if (parent.retry_attempts <= txn.policy().rapid_attempts && !ladder.empty())
    delay = ladder[std::min<std::size_t>(parent.retry_attempts - 1, ladder.size() - 1)];
  else {
    delay = txn.policy().liveness_retry_ns;
    parent.parked = true;
  }
  g.next_retry_ns = txn.now() + delay;
  txn.arm(TimerKind::grant_retry, id.bytes(), g.next_retry_ns);
  txn.event("grant.retry", g.grant.parent, std::nullopt, reason);
}

// Verify P+U+G<=T and amount = consumed + returned + remainder for every grant.
std::string conservation_violation(const CoreState &state, const ParentRow &parent) {
  for (const auto &id : parent.grants) {
    auto found = state.grants.find(id);
    if (found == state.grants.end())
      return "GRANT_MISSING";
    const auto &g = found->second->grant;
    auto remainder = grant_remainder(g);
    if (g.consumed.amount < Rational{} || g.returned.amount < Rational{} || remainder < Rational{})
      return "GRANT_CONSERVATION";
    if ((g.state == c::GrantState::committed || g.state == c::GrantState::returned) &&
        remainder != Rational{})
      return "GRANT_CONSERVATION";
  }
  // Deficits revealed by verified external facts are published, never clipped.
  if (parent.deficit)
    return {};
  auto used = radd(radd(parent.confirmed, unresolved_progress(state, parent)),
                   unspent_grant(state, parent));
  if (used > parent.target && parent.lifecycle != c::ParentLifecycle::terminal)
    return "PROGRESS_CONSERVATION";
  return {};
}
} // namespace atlas::execution
