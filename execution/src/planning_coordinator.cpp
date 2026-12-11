// Planning job dispatch, worker leases, supersession and the proposal acceptance gate
// (core-oms spec §6.3, §7.1, §5.3, §9.1). Engine/core owner; core thread inside one
// CoreTransaction. Worker output is advisory: every quantity, progress amount, source
// capacity, price guard and limit is recomputed here from the core's own immutable
// snapshot and current committed state before finance prepares the reservation.
#include "archive_types.hpp"
#include <algorithm>
#include <atlas/execution/grants.hpp>
#include <atlas/execution/oms.hpp>
#include <atlas/execution/planning_coordinator.hpp>

namespace atlas::execution {

// Digest of the canonical context encoding.
ContentHash context_digest(const JobContextV1 &context) {
  auto bytes = archive::encode(context);
  return sha256({reinterpret_cast<const char *>(bytes.data()), bytes.size()});
}

namespace {
// Find the static route of an instrument.
const InstrumentRoute *route_for(const RuntimePolicyV1 &policy, const InstrumentId &instrument) {
  for (const auto &route : policy.routes)
    if (route.instrument == instrument)
      return &route;
  return nullptr;
}
// Count children that are still unresolved (active table occupancy).
std::size_t active_children(const CoreState &state) {
  std::size_t count = 0;
  for (const auto &[id, child] : state.children)
    count += child_unresolved(*child);
  return count;
}
// Count unresolved waves.
std::size_t open_waves(const CoreState &state) {
  std::size_t count = 0;
  for (const auto &[id, wave] : state.waves)
    count += wave->state != c::WaveReconciliation::reconciled;
  return count;
}
// Lots of one primitive resource already held by unreconciled waves (checked sum), and
// whether any of those holds belongs to an opaque-origin component.
struct Held {
  std::int64_t lots{};
  bool opaque{};
};
Result<Held> held_lots(const CoreState &state, const c::PrimitiveResourceKey &key) {
  Held held;
  for (const auto &[id, wave] : state.waves)
    if (wave->state != c::WaveReconciliation::reconciled)
      for (const auto &hold : wave->holds)
        if (hold.resource == key) {
          auto sum = checked_add(held.lots, c::native_steps(hold.quantity));
          if (!sum)
            return Result<Held>::failure(sum.error());
          held.lots = sum.value();
          held.opaque = held.opaque || hold.opaque_component;
        }
  return held;
}
// Conservative public capacity of one primitive resource from the CURRENT candidate
// views: each view implies capacity >= lots_per_bundle * maximum_bundles (its bundle
// count is floor(capacity / lots_per_bundle)), so the maximum over every current view
// that consumes the key is a lower bound on the true capacity. nullopt when no current
// view consumes the key (the resource is no longer observable, so it is not usable).
Result<std::optional<std::int64_t>> resource_capacity(const CoreState &state,
                                                      const c::PrimitiveResourceKey &key) {
  std::optional<std::int64_t> capacity;
  for (const auto &[instrument, view] : state.candidates)
    for (const auto &use : view->consumption)
      if (use.key == key) {
        auto implied =
            checked_mul(c::native_steps(use.lots_per_bundle), view->maximum_bundles.value());
        if (!implied)
          return Result<std::optional<std::int64_t>>::failure(implied.error());
        capacity = std::max(capacity.value_or(0), implied.value());
      }
  return capacity;
}
// Price guard for the instrument (buy: limit <= guard; sell: limit >= guard).
bool within_guard(const c::ParentSpec &spec, const OrderLimit &limit, Side side) {
  for (const auto &guard : spec.limits.price_guards)
    if (guard.unit == limit.unit) {
      if (side == Side::buy && limit.coefficient > guard.coefficient)
        return false;
      if (side == Side::sell && limit.coefficient < guard.coefficient)
        return false;
    }
  return true;
}
// Native quantity of `steps` in the action's own quantity domain.
c::NativeQuantity same_domain(const c::NativeQuantity &like, std::int64_t steps) {
  return std::visit(
      [&](const auto &value) -> c::NativeQuantity {
        using T = std::decay_t<decltype(value)>;
        return exact(T::make(steps));
      },
      like);
}
// Command semantic hash of an accepted child order.
ContentHash command_hash(const wire::NewOrder &order) {
  archive::Writer w;
  for (auto b : order.request_id)
    w.put(b, 1);
  for (auto b : order.child_id)
    w.put(b, 1);
  for (auto b : order.instrument_id)
    w.put(b, 1);
  w.put(order.catalog_epoch, 8);
  w.put(order.definition_version, 8);
  w.put(order.side, 1);
  w.put(order.order_type, 1);
  w.put(order.tif, 1);
  w.put(order.quantity, 8);
  w.put(static_cast<std::uint64_t>(order.limit_price), 8);
  return sha256({reinterpret_cast<const char *>(w.out.data()), w.out.size()});
}
// Release the single physical worker lease if it belongs to this job.
void release_lease(CoreTransaction &txn, const JobId &id) {
  auto &state = txn.next();
  if (state.worker_lease == id)
    state.worker_lease.reset();
  if (txn.find_job(id))
    txn.job(id).physically_released = true;
}
} // namespace

// Freeze an immutable owned snapshot for the oldest eligible AVAILABLE grant.
void dispatch_jobs(CoreTransaction &txn) {
  auto &state = txn.next();
  // A replacement lease starts only after the old physical lease is released.
  if (state.worker_lease || state.lifecycle != RunLifecycle::running || state.account_fenced ||
      state.stop_latched)
    return;
  std::optional<GrantId> selected;
  for (const auto &[id, row] : state.grants) {
    const auto &g = row->grant;
    if (g.state != c::GrantState::available || row->next_retry_ns > txn.now() ||
        txn.now() >= g.expiry.value_ns)
      continue;
    const auto *parent = txn.find_parent(g.parent);
    if (!parent || parent->lifecycle != c::ParentLifecycle::active || parent->live_job ||
        parent->open_wave || txn.now() >= parent->deadline_ns)
      continue;
    // Grant ids are allocated monotonically, so map order is oldest-first.
    selected = id;
    break;
  }
  if (!selected)
    return;
  const auto &grant = *txn.find_grant(*selected);
  const auto &parent = *txn.find_parent(grant.grant.parent);
  auto actions = std::make_shared<std::vector<c::CandidateView>>();
  std::vector<c::ResourceVersion> resources;
  // Every current construction of every allowed instrument (direct, recipe and composed
  // rows coexist), in key order.
  std::vector<std::shared_ptr<const c::CandidateView>> offered;
  for (const auto &instrument : parent.spec.allowed_instruments)
    for (auto &view : target_views(state, instrument))
      offered.push_back(std::move(view));
  for (const auto &found : offered) {
    const auto &candidate = *found;
    // A view outside the parent's price guards would make the gate refuse the whole
    // wave (PRICE_GUARD) on every retry; it is not offered to the planner at all.
    if (candidate.side != parent.spec.direction ||
        candidate.actionability == c::Actionability::analytical_only ||
        !within_guard(parent.spec, candidate.limit, candidate.side))
      continue;
    actions->push_back(candidate);
    for (const auto &use : candidate.consumption) {
      // Advisory remaining capacity for the worker; any arithmetic failure or opaque
      // hold advertises zero. The acceptance gate recomputes everything exactly.
      auto capacity = resource_capacity(state, use.key);
      auto held = held_lots(state, use.key);
      std::int64_t available = 0;
      if (capacity && held && capacity.value() && !held.value().opaque)
        available = std::max<std::int64_t>(0, *capacity.value() - held.value().lots);
      c::BookViewRef view =
          candidate.sources.empty() ? c::BookViewRef{} : candidate.sources.front();
      resources.push_back({use.key, view, same_domain(use.lots_per_bundle, available)});
    }
  }
  if (actions->empty()) {
    txn.parent(parent.id).blockers.insert(Blocker::data);
    return;
  }
  auto job_id = txn.new_job();
  JobContextV1 context;
  context.run = txn.policy().run;
  context.epoch = txn.policy().epoch;
  context.boot = txn.policy().boot;
  context.config_hash = txn.policy().config_hash;
  context.catalog_hash = txn.policy().catalog_hash;
  context.profile_hash = txn.policy().profile_hash;
  context.grant = grant.grant.id;
  context.grant_revision = grant.revision + 1;
  context.parent = parent.id;
  context.parent_config_version = parent.configuration_version;
  context.parent_decision_version = parent.decision_version;
  context.account_revision = state.finance ? state.finance->revision() : 0;
  context.correction_generation = state.correction_generation;
  context.eligibility_generation = state.market_generation;
  // Default deadline: min(parent deadline, grant expiry, admission + 10 ms budget).
  context.deadline_ns = std::min(
      {parent.deadline_ns, grant.grant.expiry.value_ns, txn.now() + txn.policy().job_budget_ns});
  context.attempt = grant.attempts + 1;
  context.lease_generation = ++state.worker_lease_generation;
  c::PlanningJob job;
  job.id = job_id;
  job.state = c::JobState::queued;
  job.parent = parent.id;
  job.parent_version = parent.decision_version;
  job.run = txn.policy().run;
  job.config_hash = txn.policy().config_hash;
  job.grant = grant.grant;
  job.actions = *actions;
  job.resources = resources;
  // Risk rows, scenario risk and account balances are left empty: the planner sees only
  // the account revision, and finance is authoritative at reservation (ReserveWave
  // refuses anything the account or risk limits cannot carry).
  job.account.revision = context.account_revision;
  job.now = parent.spec.schedule.start;
  job.now.value_ns = txn.now();
  job.deadline = parent.spec.schedule.deadline;
  job.deadline.value_ns = context.deadline_ns;
  job.budget.nodes = txn.policy().search_nodes;
  job.retry_cause = grant.last_reason;
  auto snapshot = archive::encode(job.actions);
  context.snapshot_digest =
      sha256({reinterpret_cast<const char *>(snapshot.data()), snapshot.size()});
  auto digest = context_digest(context);
  JobRow row;
  row.id = job_id;
  row.parent = parent.id;
  row.grant = grant.grant.id;
  row.context = context;
  row.context_digest = digest;
  row.actions = actions;
  txn.insert(std::move(row));
  auto &g = txn.grant(grant.grant.id);
  g.grant.state = c::GrantState::in_planning;
  g.job = job_id;
  ++g.revision;
  auto &p = txn.parent(parent.id);
  p.live_job = job_id;
  p.blockers.erase(Blocker::data);
  state.worker_lease = job_id;
  txn.arm(TimerKind::job_deadline, job_id.bytes(), context.deadline_ns);
  txn.effect(PlanningJobEffect{std::move(job), context, digest});
  txn.event("job.queued", parent.id, std::nullopt, "");
}

// Started moves QUEUED->RUNNING only for the current lease; Released retires a lease.
void apply_worker_notice(CoreTransaction &txn, const WorkerNotice &notice) {
  const auto *job = txn.find_job(notice.job);
  if (!job || job->context.lease_generation != notice.lease_generation) {
    txn.kind = DecisionKind::noop;
    txn.code = "STALE_WORKER_NOTICE";
    return;
  }
  if (notice.kind == WorkerNoticeKind::released) {
    release_lease(txn, notice.job);
    txn.code = "LEASE_RELEASED";
    return;
  }
  // A result may precede its Started notice; a later Started is then stale.
  if (job->state != c::JobState::queued) {
    txn.kind = DecisionKind::noop;
    txn.code = "STALE_STARTED";
    return;
  }
  txn.job(notice.job).state = c::JobState::running;
}

// Supersede immediately; the old result loses authority but buffers stay leased until
// the worker releases them (no unbounded queue of retired snapshots).
void supersede_job(CoreTransaction &txn, const JobId &id, const std::string &cause) {
  const auto *existing = txn.find_job(id);
  if (!existing ||
      (existing->state != c::JobState::queued && existing->state != c::JobState::running))
    return;
  auto &job = txn.job(id);
  job.state = c::JobState::superseded;
  job.stale_cause = cause;
  txn.disarm(TimerKind::job_deadline, id.bytes());
  auto &parent = txn.parent(job.parent);
  if (parent.live_job == id)
    parent.live_job.reset();
  const auto *grant = txn.find_grant(job.grant);
  if (grant && grant->grant.state == c::GrantState::in_planning && grant->job == id) {
    auto &g = txn.grant(job.grant);
    g.grant.state = c::GrantState::available;
    g.job.reset();
    ++g.revision;
  }
  if (!job.physically_released)
    txn.effect(SupersedeJobEffect{id, job.context.lease_generation});
  txn.event("job.superseded", job.parent, std::nullopt, cause);
}

namespace {
struct Candidate {
  const c::CandidateView *snapshot;
  const c::CandidateView *current;
  std::int64_t bundles;
};
// Aggregate gate (spec §5.3, §7.1 step 4). Distinct selected actions may consume the
// same primitive resource (for example a strategy leg and an outright at one price
// level), so capacity is checked on the SUM over the whole proposal plus every existing
// unreconciled hold, never per action. All arithmetic is checked; any failure refuses
// the entire proposal before finance preparation, so no subset is ever authorized.
// Source-mode rules (opaque-origin exclusion):
//   * one primitive resource may not be consumed in two native quantity domains;
//   * an opaque-origin action fences its whole conflict component: it must be the only
//     selected action in that component, and no other selected action may consume any
//     resource it consumes;
//   * a resource already held by an unreconciled opaque component is unavailable, and an
//     opaque action may not consume a resource that has any existing hold, because the
//     venue could draw on either envelope.
// Returns an empty code when the proposal fits.
std::string aggregate_sources(const CoreState &state, const std::vector<Candidate> &selected) {
  struct Use {
    std::int64_t lots{};
    std::size_t domain{};
    bool opaque{}, transparent{};
  };
  std::map<c::PrimitiveResourceKey, Use> uses;
  std::map<ConflictId, std::pair<std::size_t, bool>> components; // actions, any opaque
  for (const auto &candidate : selected) {
    const auto &action = *candidate.snapshot;
    auto &component = components[action.conflict];
    ++component.first;
    component.second = component.second || action.opaque_origins;
    for (const auto &use : action.consumption) {
      auto lots = checked_mul(c::native_steps(use.lots_per_bundle), candidate.bundles);
      if (!lots || lots.value() <= 0)
        return "RESOURCE_ARITHMETIC";
      auto [entry, first] = uses.try_emplace(use.key);
      if (first)
        entry->second.domain = use.lots_per_bundle.index();
      else if (entry->second.domain != use.lots_per_bundle.index())
        return "RESOURCE_DOMAIN_MISMATCH";
      auto sum = checked_add(entry->second.lots, lots.value());
      if (!sum)
        return "RESOURCE_ARITHMETIC";
      entry->second.lots = sum.value();
      (action.opaque_origins ? entry->second.opaque : entry->second.transparent) = true;
    }
  }
  for (const auto &[conflict, component] : components)
    if (component.second && component.first > 1)
      return "OPAQUE_SOURCE_CONFLICT";
  for (const auto &[key, use] : uses) {
    if (use.opaque && use.transparent)
      return "OPAQUE_SOURCE_CONFLICT";
    auto held = held_lots(state, key);
    auto capacity = resource_capacity(state, key);
    if (!held || !capacity)
      return "RESOURCE_ARITHMETIC";
    if (held.value().opaque || (use.opaque && held.value().lots > 0))
      return "OPAQUE_SOURCE_HELD";
    if (!capacity.value())
      return "VIEW_REVALIDATION_FAILED";
    auto total = checked_add(held.value().lots, use.lots);
    if (!total)
      return "RESOURCE_ARITHMETIC";
    if (total.value() > *capacity.value())
      return "SOURCE_CAPACITY_EXCEEDED";
  }
  return {};
}

// Run gate steps 1–7 of spec §7.1; returns an empty code when the proposal passes.
std::string gate(CoreTransaction &txn, const JobRow &job, const PlanningResultEnvelopeV1 &envelope,
                 std::vector<Candidate> &selected, Rational &progress) {
  const auto &state = txn.next();
  const auto &result = envelope.result;
  const auto *parent = txn.find_parent(job.parent);
  const auto *grant = txn.find_grant(job.grant);
  // 1. Context/lease/versions current; parent ACTIVE; no fence/correction change.
  if (envelope.context_digest != job.context_digest || result.job != job.id ||
      result.parent != job.parent || result.config_hash != txn.policy().config_hash ||
      envelope.lease_generation != job.context.lease_generation)
    return "STALE_JOB";
  if (!parent || parent->lifecycle != c::ParentLifecycle::active ||
      parent->configuration_version != job.context.parent_config_version ||
      parent->decision_version != job.context.parent_decision_version ||
      state.correction_generation != job.context.correction_generation)
    return "STALE_JOB";
  if (!grant || grant->grant.state != c::GrantState::in_planning || grant->job != job.id ||
      grant->revision != job.context.grant_revision)
    return "STALE_JOB";
  if (state.account_fenced || state.stop_latched || state.lifecycle != RunLifecycle::running)
    return "DISPATCH_FENCED";
  // 2. Strictly before parent deadline, grant expiry and job deadline (equality refuses).
  if (txn.now() >= parent->deadline_ns || txn.now() >= grant->grant.expiry.value_ns ||
      txn.now() >= job.context.deadline_ns)
    return "DEADLINE_REACHED";
  if (result.status != c::SearchStatus::optimal_in_stated_universe &&
      result.status != c::SearchStatus::feasible_budget_limit)
    return "NO_FEASIBLE";
  if (result.selected.empty())
    return "NO_FEASIBLE";
  if (result.proxy)
    return "PROXY_UNSUPPORTED_IN_SNAPSHOT";
  if (result.selected.size() > txn.policy().wave_children)
    return "WAVE_CHILDREN";
  // 3–5. Integral bundles of snapshotted ordinals; exact revalidation against current
  // candidate views (newer books may be accepted only with unchanged lineage and equal
  // or better price/capacity).
  std::set<std::uint32_t> ordinals;
  for (const auto &choice : result.selected) {
    if (choice.action_ordinal >= job.actions->size() ||
        !ordinals.insert(choice.action_ordinal).second)
      return "INVALID_ACTION";
    const auto &snap = (*job.actions)[choice.action_ordinal];
    auto bundles = choice.bundles.value();
    if (bundles <= 0 || bundles > snap.maximum_bundles.value())
      return "INVALID_QUANTITY";
    // The child's native quantity is quantum x bundles; it must be exactly representable.
    if (auto native = checked_mul(c::native_steps(snap.target_quantum), bundles);
        !native || native.value() <= 0)
      return "RESOURCE_ARITHMETIC";
    if (snap.actionability == c::Actionability::analytical_only)
      return "ANALYTICAL_ONLY";
    // Progress is summed in the parent's exposure basis; a view priced in another basis
    // cannot contribute (no implicit conversion between bases).
    if (snap.delivered_progress.unit != parent->spec.exposure_basis)
      return "PROGRESS_BASIS_MISMATCH";
    if (std::find(parent->spec.allowed_instruments.begin(), parent->spec.allowed_instruments.end(),
                  snap.target) == parent->spec.allowed_instruments.end())
      return "INSTRUMENT_NOT_ALLOWED";
    // The same construction must still be current (key = target, side, kind, recipe,
    // composition depth and chain); another construction of the target is a different
    // view.
    auto current = state.candidates.find(candidate_key(snap));
    if (current == state.candidates.end())
      return "VIEW_REVALIDATION_FAILED";
    const auto &now = *current->second;
    if (now.side != snap.side || now.conflict != snap.conflict ||
        now.target_quantum != snap.target_quantum ||
        now.delivered_progress != snap.delivered_progress ||
        now.opaque_origins != snap.opaque_origins ||
        now.actionability == c::Actionability::analytical_only)
      return "VIEW_REVALIDATION_FAILED";
    // Lineage/resource identity must be unchanged; capacity may be equal or larger.
    if (now.consumption.size() != snap.consumption.size())
      return "VIEW_REVALIDATION_FAILED";
    for (std::size_t i = 0; i < now.consumption.size(); ++i)
      if (!(now.consumption[i].key == snap.consumption[i].key) ||
          now.consumption[i].lots_per_bundle != snap.consumption[i].lots_per_bundle)
        return "VIEW_REVALIDATION_FAILED";
    bool worse = snap.side == Side::buy ? now.limit.coefficient > snap.limit.coefficient
                                        : now.limit.coefficient < snap.limit.coefficient;
    if (worse || now.limit.unit != snap.limit.unit)
      return "VIEW_REVALIDATION_FAILED";
    if (!within_guard(parent->spec, snap.limit, snap.side))
      return "PRICE_GUARD";
    // Per-resource capacity is checked once for the whole wave below (aggregate gate).
    if (bundles > now.maximum_bundles.value())
      return "VIEW_REVALIDATION_FAILED";
    // Public sources: nothing the action depends on (target, consumed resources, source
    // books) may have been invalidated since the job froze its snapshot or since the
    // current view was installed, and no source book may be dirty or unavailable. This
    // holds even if erasure/supersession missed a stale view.
    if (auto code = source_refusal(state, snap, job.context.eligibility_generation, std::nullopt);
        !code.empty())
      return code;
    // A view without a recorded install generation counts as older than any withdrawal.
    const auto installed = state.candidate_generations.find(current->first);
    const std::uint64_t installed_at =
        installed == state.candidate_generations.end() ? 0 : installed->second;
    if (auto code = source_refusal(state, now, job.context.eligibility_generation, installed_at);
        !code.empty())
      return code;
    auto route = route_for(txn.policy(), snap.target);
    if (!route)
      return "UNROUTED_INSTRUMENT";
    const auto *session = txn.find_session(route->session);
    if (!session || !session->ready || session->frozen || session->gap)
      return "SESSION_NOT_READY";
    // Recompute exact progress from trusted snapshot data, never the worker summary.
    progress = radd(progress, rmul(snap.delivered_progress.amount, rint(bundles)));
    selected.push_back({&snap, current->second.get(), bundles});
  }
  // 4. Aggregate primitive-source consumption of the whole wave against existing holds.
  if (auto code = aggregate_sources(state, selected); !code.empty())
    return code;
  // 4/6. Component locks and one wave per parent; grant conservation.
  if (parent->open_wave)
    return "COMPONENT_BUSY";
  for (const auto &candidate : selected)
    if (state.component_locks.contains(candidate.snapshot->conflict))
      return "COMPONENT_BUSY";
  if (progress <= Rational{} || progress > grant_remainder(grant->grant))
    return "GRANT_EXCEEDED";
  auto used = radd(radd(parent->confirmed, unresolved_progress(state, *parent)), progress);
  if (used > parent->target)
    return "TARGET_EXCEEDED";
  // 7. Table and output capacity before any staging.
  if (active_children(state) + selected.size() > txn.policy().active_children ||
      open_waves(state) >= txn.policy().unresolved_waves ||
      state.children.size() + selected.size() > txn.policy().child_tombstones)
    return "OUTPUT_CAPACITY";
  return {};
}
} // namespace

// Evaluate a worker result exactly once and either authorize a wave atomically or
// return the grant with a stable reason and bounded retry.
void apply_worker_result(CoreTransaction &txn, const PlanningResultEnvelopeV1 &envelope) {
  const auto *job = txn.find_job(envelope.job);
  if (!job) {
    txn.kind = DecisionKind::fault;
    txn.code = "UNKNOWN_JOB";
    return;
  }
  auto result_bytes = archive::encode(envelope.result);
  auto result_digest =
      sha256({reinterpret_cast<const char *>(result_bytes.data()), result_bytes.size()});
  // The result proves the worker finished with this job's buffers.
  if (envelope.lease_generation == job->context.lease_generation)
    release_lease(txn, envelope.job);
  if (job->state == c::JobState::completed) {
    if (job->result_digest != result_digest) {
      txn.kind = DecisionKind::fault;
      txn.code = "CONFLICTING_RESULT";
      fence_account(txn, "CONFLICTING_WORKER_RESULT");
      return;
    }
    txn.kind = DecisionKind::duplicate;
    txn.code = "DUPLICATE_RESULT";
    return;
  }
  if (job->state == c::JobState::superseded) {
    txn.kind = DecisionKind::noop;
    txn.code = "STALE_JOB:" + job->stale_cause;
    return;
  }
  JobRow snapshot = *job;
  {
    auto &mutable_job = txn.job(envelope.job);
    mutable_job.state = c::JobState::completed;
    mutable_job.result_seen = true;
    mutable_job.result_digest = result_digest;
  }
  txn.disarm(TimerKind::job_deadline, envelope.job.bytes());
  {
    auto &parent = txn.parent(snapshot.parent);
    if (parent.live_job == snapshot.id)
      parent.live_job.reset();
  }
  std::vector<Candidate> selected;
  Rational progress;
  std::string refusal;
  try {
    refusal = gate(txn, snapshot, envelope, selected, progress);
  } catch (const Refusal &arithmetic) {
    // Exact progress arithmetic overflowed while summing the proposal: refuse the whole
    // proposal (grant retried) instead of aborting the input's bookkeeping.
    refusal = arithmetic.code;
  }
  if (!refusal.empty()) {
    retry_grant(txn, snapshot.grant, refusal);
    txn.code = refusal;
    txn.event("proposal.refused", snapshot.parent, std::nullopt, refusal);
    return;
  }
  const auto &parent = *txn.find_parent(snapshot.parent);
  auto wave_id = txn.new_wave();
  auto reservation = txn.new_reservation();
  // Construct every child and frozen mapping before preparing finance (step 7).
  std::vector<ChildRow> children;
  std::vector<FinanceOperation> ops;
  // Remaining grant authority after this wave. A parent has one live grant, the one this
  // job planned against; the gate proved progress <= its remainder, so this is >= 0.
  ReserveWave reserve{
      reservation, parent.id,
      wave_id,     {},
      progress,    rsub(grant_remainder(txn.find_grant(snapshot.grant)->grant), progress)};
  std::vector<c::SourceHold> holds;
  std::vector<ConflictId> components;
  for (const auto &candidate : selected) {
    const auto &action = *candidate.snapshot;
    const auto *route = route_for(txn.policy(), action.target);
    ChildRow child;
    child.id = txn.new_child();
    child.parent = parent.id;
    child.wave = wave_id;
    child.instrument = action.target;
    child.side = action.side;
    // Broker children are DAY commitments that survive schedule bins; exchange
    // children from the direct planner are IOC.
    child.tif = route->wallet == c::AccountScope::broker ? TimeInForce::day : TimeInForce::ioc;
    child.limit = action.limit;
    child.session = route->session;
    child.endpoint = route->endpoint;
    child.domain = route->domain;
    child.wallet = route->wallet;
    child.original = exact(checked_mul(c::native_steps(action.target_quantum), candidate.bundles));
    child.unresolved = child.original;
    child.leaves = child.original;
    child.progress_per_native = exact(
        divide(action.delivered_progress.amount, rint(c::native_steps(action.target_quantum))));
    child.economic_progress = child.historical_progress = Rational{};
    child.cumulative_fees = {0, CurrencyId{}};
    child.new_order_request = txn.new_command();
    child.activation = txn.new_activation();
    child.reservation = reservation;
    child.authorized_ns = txn.now();
    wire::NewOrder order;
    order.request_id = child.new_order_request.bytes();
    order.child_id = child.id.bytes();
    order.instrument_id = child.instrument.bytes();
    order.catalog_epoch = route->catalog_epoch;
    order.definition_version = route->definition_version;
    order.side = child.side == Side::buy ? 1 : 2;
    order.order_type = 1;
    order.tif = child.tif == TimeInForce::ioc ? 1 : 2;
    order.quantity = static_cast<std::uint64_t>(child.original);
    order.limit_price = child.limit.coefficient;
    child.semantics = command_hash(order);
    ops.push_back(BindChildMapping{child.id, parent.id, wave_id, child.instrument, child.domain,
                                   child.wallet, child.side, child.original, child.limit,
                                   child.progress_per_native, child.semantics, 1});
    reserve.children.push_back({child.id, child.instrument, child.wallet, child.side,
                                child.original, child.limit, child.progress_per_native, child.tif});
    for (const auto &use : action.consumption)
      holds.push_back(
          {use.key,
           same_domain(use.lots_per_bundle,
                       exact(checked_mul(c::native_steps(use.lots_per_bundle), candidate.bundles))),
           action.conflict, action.opaque_origins});
    if (std::find(components.begin(), components.end(), action.conflict) == components.end())
      components.push_back(action.conflict);
    children.push_back(std::move(child));
  }
  ops.push_back(reserve);
  std::sort(components.begin(), components.end());
  // 8. Prepare finance. Refusal: no child, reservation, consumed grant or activation.
  try {
    txn.finance(std::move(ops));
  } catch (const Refusal &refusal) {
    retry_grant(txn, snapshot.grant, "FINANCE_REFUSED");
    txn.code = "FINANCE_REFUSED:" + refusal.code;
    txn.event("proposal.refused", snapshot.parent, std::nullopt, txn.code);
    return;
  }
  commit_grant(txn, snapshot.grant, progress);
  WaveRow wave;
  wave.id = wave_id;
  wave.parent = parent.id;
  wave.reservation = reservation;
  wave.holds = holds;
  wave.components = components;
  wave.authorized_ns = txn.now();
  wave.opaque = std::any_of(selected.begin(), selected.end(),
                            [](const Candidate &c) { return c.snapshot->opaque_origins; });
  for (const auto &child : children)
    wave.children.push_back(child.id);
  txn.insert(std::move(wave));
  // Component locks are acquired in sorted ConflictId order within this transaction.
  for (const auto &conflict : components)
    txn.next().component_locks[conflict] = wave_id;
  auto &p = txn.parent(parent.id);
  p.open_wave = wave_id;
  ++p.decision_version;
  for (auto &child : children) {
    p.children.push_back(child.id);
    const auto *route = route_for(txn.policy(), child.instrument);
    ActivationEnvelopeV1 activation;
    activation.activation = child.activation;
    activation.child.child.id = child.id;
    activation.child.child.parent = child.parent;
    activation.child.child.wave = child.wave;
    activation.child.child.instrument = child.instrument;
    activation.child.child.quantity_domain = child.domain;
    activation.child.child.original = child.original;
    activation.child.child.leaves = child.original;
    activation.child.child.maximum_still_fillable = child.original;
    activation.child.child.lifecycle = c::ChildLifecycle::authorized;
    activation.child.child.cancellation = c::Cancellation::none;
    activation.child.child.certainty = c::ExecutionCertainty::not_sent;
    activation.child.child.session = child.session;
    activation.child.limit = child.limit;
    activation.child.tif = child.tif;
    activation.child.token = {txn.policy().run, txn.policy().boot, p.decision_version, reservation,
                              txn.next().fence_generation};
    activation.command_hash = child.semantics;
    auto token = archive::encode(activation.child.token.reservation);
    token.insert(token.end(), child.semantics.bytes.begin(), child.semantics.bytes.end());
    activation.token_digest = sha256({reinterpret_cast<const char *>(token.data()), token.size()});
    activation.parent_config_version = p.configuration_version;
    activation.reservation_generation = 1;
    // Authorization cannot outlive the parent deadline or the wave lifetime.
    activation.not_after_ns = std::min(p.deadline_ns, txn.now() + txn.policy().wave_lifetime_ns);
    activation.session = child.session;
    activation.endpoint = route->endpoint;
    activation.request = child.new_order_request;
    activation.order.request_id = child.new_order_request.bytes();
    activation.order.child_id = child.id.bytes();
    activation.order.instrument_id = child.instrument.bytes();
    activation.order.catalog_epoch = route->catalog_epoch;
    activation.order.definition_version = route->definition_version;
    activation.order.side = child.side == Side::buy ? 1 : 2;
    activation.order.order_type = 1;
    activation.order.tif = child.tif == TimeInForce::ioc ? 1 : 2;
    activation.order.quantity = static_cast<std::uint64_t>(child.original);
    activation.order.limit_price = child.limit.coefficient;
    ActivationRow row;
    row.id = child.activation;
    row.child = child.id;
    row.digest = activation.token_digest;
    row.not_after_ns = activation.not_after_ns;
    txn.next().activations.emplace(row.id, row);
    txn.arm(TimerKind::child_status, child.id.bytes(), txn.now() + txn.policy().status_after_ns);
    auto child_id = child.id;
    txn.insert(std::move(child));
    txn.effect(std::move(activation));
    txn.event("child.authorized", parent.id, child_id, "");
  }
  txn.arm(TimerKind::wave_lifetime, wave_id.bytes(), txn.now() + txn.policy().wave_lifetime_ns);
  txn.code = "AUTHORIZED";
  txn.event("wave.authorized", parent.id, std::nullopt, std::to_string(selected.size()));
}
} // namespace atlas::execution
