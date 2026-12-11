// Coherent v2 projections derived from ONE committed CoreState root (core-oms spec
// §11.2). Engine/core with the API owner. Pure functions over immutable rows: every
// progress, residual and fee value comes from finance-derived row fields installed in
// the same root, so no projection combines two cuts.
#include <atlas/execution/core_state.hpp>
#include <atlas/execution/oms.hpp>
#include <atlas/execution/projection.hpp>

namespace atlas::execution {
namespace {
// Progress value in the parent's exposure basis.
Progress progress_of(const ParentRow &parent, const Rational &amount) {
  return {amount, parent.spec.exposure_basis};
}
// Clock stamp carrying a core logical time on the parent's admitted clock identity.
c::ClockStamp stamp_of(const ParentRow &parent, std::int64_t ns) {
  auto stamp = parent.spec.schedule.start;
  stamp.value_ns = ns;
  return stamp;
}
// Aggregate wave reconciliation: the parent's open wave, otherwise reconciled.
c::WaveReconciliation reconciliation_of(const CoreState &state, const ParentRow &parent) {
  if (!parent.open_wave)
    return c::WaveReconciliation::reconciled;
  auto found = state.waves.find(*parent.open_wave);
  return found == state.waves.end() ? c::WaveReconciliation::reconciled : found->second->state;
}
// What a parent's cancel_rejected blocker means for its reason text (T10m-1, T10n-2).
enum class CancelRejectReason : std::uint8_t {
  stuck = 1,              // CANCEL_REJECTED: a rejected child may still be live at the venue
  in_flight = 2,          // fall through: another live child may still be working
  awaiting_fill_group = 3 // AWAITING_FILL_GROUP: only venue-terminal children remain
};
// Classify the parent's live children for its reason text. A child is venue-proven
// terminal when native_terminal is set without an integrity fault: it stays non-terminal
// only because an economic group of its reported cumulative is still missing, so a
// rejected cancel ("order already terminal", marketlab's normal race) has nothing left to
// cancel. Precedence, most actionable first:
//   1. any rejected child that is NOT venue-proven terminal is a genuinely stuck cancel
//      (stuck), whatever its siblings do;
//   2. otherwise, any other live child that is not venue-proven terminal (working, with
//      or without an outstanding REQUESTED/PENDING cancel, or not yet sent) means work is
//      still in flight, so the parent shows what it would show without the race child
//      (its control reason such as CANCEL, else BLOCKED) rather than a waiting reason;
//   3. otherwise every live child is venue-proven terminal and at least one has the
//      rejected cancel: the parent only awaits fill groups (awaiting_fill_group).
// A blocker with no rejected live child found is reported as stuck (fail visible).
CancelRejectReason classify_cancel_rejections(const CoreState &state, const ParentRow &parent) {
  bool proven_rejected = false, in_flight = false;
  for (const auto &id : parent.children) {
    auto found = state.children.find(id);
    if (found == state.children.end())
      continue;
    const auto &child = *found->second;
    if (child.lifecycle == c::ChildLifecycle::terminal)
      continue;
    // An integrity fault keeps the child UNKNOWN whatever the venue said: never proven.
    const bool venue_terminal = child.native_terminal && !child.integrity_fault;
    const bool rejected = child.cancellation == c::Cancellation::rejected;
    if (rejected && !venue_terminal)
      return CancelRejectReason::stuck;
    if (rejected)
      proven_rejected = true;
    else if (!venue_terminal)
      in_flight = true;
  }
  if (!proven_rejected)
    return CancelRejectReason::stuck;
  return in_flight ? CancelRejectReason::in_flight : CancelRejectReason::awaiting_fill_group;
}
// Stable reason text for the parent's lifecycle and blockers; a BLOCKED open wave
// names its reason (WAVE_BLOCKED:<reason>), then a live child whose cancel the venue
// rejected (CANCEL_REJECTED), ahead of control reasons such as PAUSE/CANCEL. When every
// rejected child is already venue-proven terminal the reason is AWAITING_FILL_GROUP if
// nothing else is in flight, else the reason the parent would show without them (see
// classify_cancel_rejections). Only the text differs: the cancel_rejected blocker, and so
// primary_condition (recorded in digested API outcomes), is unchanged.
std::string reason_of(const CoreState &state, const ParentRow &parent) {
  if (parent.lifecycle == c::ParentLifecycle::terminal)
    return parent.terminal_reason;
  if (parent.open_wave)
    if (auto found = state.waves.find(*parent.open_wave);
        found != state.waves.end() && found->second->state == c::WaveReconciliation::blocked)
      return "WAVE_BLOCKED:" + found->second->blocked_reason;
  if (parent.blockers.contains(Blocker::cancel_rejected)) {
    switch (classify_cancel_rejections(state, parent)) {
    case CancelRejectReason::stuck:
      return "CANCEL_REJECTED";
    case CancelRejectReason::awaiting_fill_group:
      return "AWAITING_FILL_GROUP";
    case CancelRejectReason::in_flight:
      break; // the remaining rules below, as without the venue-terminal child
    }
  }
  if (!parent.control_reason.empty())
    return parent.control_reason;
  return parent.blockers.empty() ? "READY" : "BLOCKED";
}
} // namespace

// Child row: historical vs economic native quantities, finance-derived progress/fees,
// still-fillable bound, pending requests (none once TERMINAL) and wave reconciliation.
c::ChildProjectionV2 project_child(const CoreState &state, const ParentRow &parent,
                                   const ChildRow &child) {
  c::ChildProjectionV2 row;
  row.id = child.id;
  row.parent = child.parent;
  row.wave = child.wave;
  row.instrument = child.instrument;
  row.quantity_domain = child.domain;
  row.original = child.original;
  row.historical_filled = child.historical;
  row.economic_filled = child.economic;
  row.leaves = child.lifecycle == c::ChildLifecycle::terminal ? 0 : child.leaves;
  // Maximum still fillable is the conservative hold U = Q - H (zero once terminal).
  row.maximum_still_fillable = child.unresolved;
  row.economic_progress = progress_of(parent, child.economic_progress);
  row.accounting_revision = parent.accounting_revision;
  row.cumulative_fees = child.cumulative_fees;
  row.lifecycle = child.lifecycle;
  row.terminal_reason = child.terminal_reason;
  if (child.lifecycle == c::ChildLifecycle::terminal && !row.terminal_reason)
    row.terminal_reason = "TERMINAL";
  row.cancellation = child.cancellation;
  row.certainty = child.certainty;
  // A TERMINAL child has nothing pending: a cancel left REQUESTED/PENDING when its
  // complete fill raced the cancel (the venue's reject is the CANCEL_REJECT_AFTER_TERMINAL
  // no-op, which leaves the cancellation as it was) is no longer outstanding. Projection
  // only: ChildRow.cancellation keeps its value (T10n-4).
  if (child.cancel_request && child.lifecycle != c::ChildLifecycle::terminal &&
      (child.cancellation == c::Cancellation::requested ||
       child.cancellation == c::Cancellation::pending))
    row.pending_requests.push_back(*child.cancel_request);
  if (child.status_request && child.lifecycle != c::ChildLifecycle::terminal)
    row.pending_requests.push_back(*child.status_request);
  row.session = child.session;
  auto wave = state.waves.find(child.wave);
  row.reconciliation =
      wave == state.waves.end() ? c::WaveReconciliation::reconciled : wave->second->state;
  return row;
}

// Parent row with corrected confirmed progress, still-fillable, unspent grants and
// residual computed from one root.
c::ParentProjectionV2 project_parent(const CoreState &state, const RuntimePolicyV1 &policy,
                                     const ParentRow &parent) {
  c::ParentProjectionV2 row;
  row.id = parent.id;
  row.version = parent.decision_version;
  row.configuration_version = parent.configuration_version;
  row.accounting_revision = parent.accounting_revision;
  if (auto cut = CoreSeq::make(std::max<std::uint64_t>(1, state.last_core_seq)))
    row.cut = cut.value();
  row.last_public_cursor.run = policy.run;
  row.last_public_cursor.epoch = policy.epoch;
  if (state.api_event_seq)
    if (auto seq = ApiEventSeq::make(state.api_event_seq))
      row.last_public_cursor.sequence = seq.value();
  row.lifecycle = parent.lifecycle;
  row.condition = primary_condition(parent);
  row.reason = reason_of(state, parent);
  row.since = stamp_of(parent, parent.since_ns);
  row.outcome = parent.outcome;
  row.admitted = progress_of(parent, parent.target);
  row.confirmed = progress_of(parent, parent.confirmed);
  row.maximum_still_fillable = progress_of(parent, unresolved_progress(state, parent));
  row.unspent_grants = progress_of(parent, unspent_grant(state, parent));
  // Residual = max(0, T - confirmed); an unrepresentable difference (overflow) reports
  // the whole target rather than inventing progress.
  auto difference = subtract(parent.target, parent.confirmed);
  auto residual = difference ? difference.value() : parent.target;
  row.residual = progress_of(parent, residual < Rational{} ? Rational{} : residual);
  row.historical_executed_progress = progress_of(parent, parent.historical);
  row.reconciliation = reconciliation_of(state, parent);
  row.correction_state = parent.correction_state;
  row.correction_resume_required = parent.resume_required;
  bool fees_set = false;
  for (const auto &id : parent.children) {
    auto found = state.children.find(id);
    if (found == state.children.end())
      continue;
    const auto &child = *found->second;
    row.children.push_back(project_child(state, parent, child));
    // Lifetime expenditure sums fees of one currency; mixed currencies keep the first
    // and are reported by finance's account snapshot instead.
    if (!fees_set) {
      row.lifetime_expenditure = child.cumulative_fees;
      fees_set = true;
    } else if (row.lifetime_expenditure.unit == child.cumulative_fees.unit)
      row.lifetime_expenditure.coefficient += child.cumulative_fees.coefficient;
  }
  for (const auto &id : parent.grants)
    if (auto found = state.grants.find(id); found != state.grants.end())
      row.grants.push_back(found->second->grant);
  return row;
}

// Snapshot at the current committed cut; unresolved children only.
SnapshotProjectionV2 project_snapshot(const CoreState &state, const RuntimePolicyV1 &policy,
                                      const FinancialPort &finance) {
  SnapshotProjectionV2 snapshot;
  snapshot.run = policy.run;
  snapshot.epoch = policy.epoch;
  snapshot.boot = policy.boot;
  snapshot.config_hash = policy.config_hash;
  snapshot.cut = state.last_core_seq;
  snapshot.last_public_cursor.run = policy.run;
  snapshot.last_public_cursor.epoch = policy.epoch;
  if (state.api_event_seq)
    if (auto seq = ApiEventSeq::make(state.api_event_seq))
      snapshot.last_public_cursor.sequence = seq.value();
  snapshot.finance_revision = state.finance ? state.finance->revision() : 0;
  if (state.finance)
    snapshot.account = finance.snapshot(state.finance);
  snapshot.lifecycle = state.lifecycle;
  for (const auto &[id, parent] : state.parents)
    snapshot.parents.push_back(project_parent(state, policy, *parent));
  for (const auto &[id, child] : state.children)
    if (child_unresolved(*child)) {
      auto parent = state.parents.find(child->parent);
      if (parent != state.parents.end())
        snapshot.unresolved_children.push_back(project_child(state, *parent->second, *child));
    }
  for (const auto &[id, grant] : state.grants)
    if (grant->grant.state == c::GrantState::available ||
        grant->grant.state == c::GrantState::in_planning)
      snapshot.live_grants.push_back(grant->grant);
  for (const auto &[id, job] : state.jobs)
    if (job->state == c::JobState::queued || job->state == c::JobState::running)
      snapshot.jobs.push_back({id, job->parent, job->grant, job->state, job->stale_cause});
  for (const auto &[id, wave] : state.waves)
    if (wave->state != c::WaveReconciliation::reconciled)
      snapshot.waves.push_back(
          {id, wave->parent, wave->state, wave->children.size(), wave->holds.size()});
  if (state.account_fenced)
    for (const auto &reason : state.account_fence_reasons)
      snapshot.readiness.push_back("ACCOUNT_FENCED:" + reason);
  if (!state.new_run_barrier || !state.prior_run_unresolved.empty())
    snapshot.readiness.push_back("NEW_RUN_BARRIER_PENDING");
  for (const auto &[key, session] : state.sessions) {
    if (session->frozen)
      snapshot.readiness.push_back("SESSION_FROZEN:" + std::to_string(key.session.value()));
    else if (session->gap)
      snapshot.readiness.push_back("PRIVATE_GAP:" + std::to_string(key.session.value()));
    else if (!session->ready)
      snapshot.readiness.push_back("SESSION_NOT_READY:" + std::to_string(key.session.value()));
  }
  return snapshot;
}
} // namespace atlas::execution
