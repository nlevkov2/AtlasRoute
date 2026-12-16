// CoreRuntime: authoritative application order, admission arbitration, transactional
// reducer application and post-commit effect orchestration (core-oms spec §2.1, §3,
// §7.3, §10, §11.1, §12). Engine/core workstream; core thread only.
//
// Sequencing: every admitted input gets Admission CoreSeq a; a committed input also
// uses Commit CoreSeq a+1, so all steps of one input are contiguous and no other input
// interleaves. A refused input still records its admission and outcome. Live delivery
// receipts are continuation inputs applied (and journaled) immediately after their
// commit, before any other external input.
#include "archive_types.hpp"
#include <algorithm>
#include <atlas/execution/core_runtime.hpp>

namespace atlas::execution {

// Bind the initial committed root: lifecycle CONFIGURED, finance handle installed.
CoreRuntime::CoreRuntime(RuntimeBinding binding, const FinancialPort &finance, GatewayPort &gateway,
                         PermitTable *permits, JournalSink *journal, RuntimeMode mode)
    : policy_(std::move(binding.policy)), finance_(finance), gateway_(gateway), permits_(permits),
      journal_(journal), mode_(mode), scheduler_(&default_scheduler_) {
  if (!policy_.run.valid() || !policy_.boot.valid() || policy_.id_prefix == 0 ||
      !binding.initial_finance)
    throw std::invalid_argument("core runtime requires run/boot identity, id prefix and finance");
  auto root = std::make_shared<CoreState>();
  root->finance = binding.initial_finance;
  root->prior_run_unresolved = std::move(binding.prior_run_unresolved);
  root->new_run_barrier = binding.new_run_barrier;
  root_ = std::move(root);
}

// Read the committed root under a short lock; the root itself is immutable.
std::shared_ptr<const CoreState> CoreRuntime::root() const {
  std::lock_guard lock(root_mutex_);
  return root_;
}

// Build a coherent snapshot from one committed root.
SnapshotProjectionV2 CoreRuntime::snapshot() const {
  auto state = root();
  return project_snapshot(*state, policy_, finance_);
}

// Due firings at `now`, in deterministic registry order.
std::vector<TimerFired> CoreRuntime::due_timers(std::int64_t now_ns, std::size_t limit) const {
  return root()->timers.due(now_ns, limit);
}

// Deterministic internal input identity (core_internal producer domain).
CoreInput CoreRuntime::internal(CoreInputBody body, std::int64_t admitted_ns) {
  CoreInput input;
  input.id = CommandId::generated((policy_.id_prefix << 8) | 10, ++internal_owner_seq_).value();
  input.producer = Producer::core_internal;
  input.owner_sequence = internal_owner_seq_;
  input.admitted_ns = input.first_byte_ns = input.final_byte_ns = admitted_ns;
  input.body = std::move(body);
  return input;
}

// Apply one input and, in live mode, every continuation it produced.
CoreDecision CoreRuntime::apply(const CoreInput &input) {
  auto decision = apply_one(input);
  while (!continuations_.empty()) {
    auto next = std::move(continuations_.front());
    continuations_.pop_front();
    apply_one(next);
  }
  return decision;
}

namespace {
// Inputs whose refusal must commit a separate ordered safety fault (spec §7.3).
bool economic_input(const CoreInput &input) {
  return std::holds_alternative<GatewayInputV1>(input.body) ||
         std::holds_alternative<TransportObserved>(input.body) ||
         std::holds_alternative<FenceAckV1>(input.body);
}
} // namespace

// Admission, staging, validation, nonthrowing install, journal and delivery.
CoreDecision CoreRuntime::apply_one(const CoreInput &input) {
  auto base = root();
  auto admission = std::max(base->last_core_seq, sequence_) + 1;
  sequence_ = admission;
  // Effective logical time never moves backwards; late inputs do not rewrite history.
  auto effective = std::max(base->effective_ns, input.admitted_ns);
  if (journal_ && !journal_->input(admission, input))
    journal_lost_ = true;
  CoreDecision decision;
  decision.input = input.id;
  decision.admission = admission;
  decision.effective_ns = effective;
  std::vector<std::uint64_t> effects;
  std::string refusal;
  try {
    CoreTransaction txn(base, policy_, finance_, input, admission, effective);
    // Material journal loss stops new admission/dispatch (spec §3.3).
    if (journal_lost_ && !txn.next().account_fence_reasons.contains("JOURNAL_LOSS"))
      fence_account(txn, "JOURNAL_LOSS");
    reduce(txn, input);
    maintain(txn);
    for (const auto &[id, parent] : txn.next().parents)
      if (auto violation = conservation_violation(txn.next(), *parent); !violation.empty())
        throw Refusal{violation, "conservation invariant violated"};
    decision.kind = txn.kind;
    decision.code = txn.code;
    decision.commit = txn.commit_seq();
    effects = txn.staged_effects();
    auto committed = txn.commit();
    {
      std::lock_guard lock(root_mutex_);
      root_ = std::move(committed);
    }
    sequence_ = decision.commit;
  } catch (const Refusal &r) {
    refusal = r.code;
  } catch (const std::bad_alloc &) {
    refusal = "ALLOCATION";
  } catch (const std::exception &e) {
    refusal = std::string("INTERNAL:") + e.what();
  }
  if (!refusal.empty()) {
    if (economic_input(input)) {
      // No partial OMS/progress/financial mutation was installed; a separate ordered
      // fault commit fences the account and retains the raw input for reconciliation.
      decision = commit_fault(input, refusal, admission, effective);
      auto state = root();
      for (const auto &e : state->outbox)
        if (e.commit == decision.commit)
          effects.push_back(e.id);
    } else {
      decision.kind = DecisionKind::refused;
      decision.code = refusal;
      if (const auto *command = std::get_if<ApiCommandInput>(&input.body)) {
        // Unadmitted command: defined overload error, no idempotency entry.
        c::CoreOutcome outcome;
        outcome.command = input.id;
        outcome.http_status = 503;
        outcome.code = refusal;
        outcomes_.push_back(outcome);
        (void)command;
      }
    }
  }
  auto state = root();
  decision.finance_revision = state->finance ? state->finance->revision() : 0;
  decision.state_digest = digest(*state);
  decision.effects = effects;
  if (journal_ && !journal_->decision(decision))
    journal_lost_ = true;
  retain(decision);
  if (decision.commit) {
    if (auto receipt = deliver(effects))
      continuations_.push_back(internal(std::move(*receipt), effective));
    // Retire published permits whose activation the committed root has retired.
    if (permits_)
      for (auto it = published_.begin(); it != published_.end();) {
        auto row = state->activations.find(it->first);
        if (row == state->activations.end() || row->second.state == ActivationState::retired) {
          permits_->retire(it->second);
          it = published_.erase(it);
        } else
          ++it;
      }
  }
  return decision;
}

// Bounded decision window. Exhaustion policy: drop the oldest retained decision and
// count it. Nothing authoritative is lost: the journal (written above, before the
// window) holds every decision and is what replay compares against. Admission never
// blocks on an undrained diagnostics window.
void CoreRuntime::retain(const CoreDecision &decision) {
  ++decisions_total_;
  if (policy_.decision_retention == 0) {
    ++decisions_evicted_;
    return;
  }
  while (decisions_.size() >= policy_.decision_retention) {
    decisions_.pop_front();
    ++decisions_evicted_;
  }
  decisions_.push_back(decision);
}

// Hand the retained window to the caller, leaving it empty.
std::vector<CoreDecision> CoreRuntime::take_decisions() {
  std::vector<CoreDecision> out(std::make_move_iterator(decisions_.begin()),
                                std::make_move_iterator(decisions_.end()));
  decisions_.clear();
  return out;
}

// Commit the ordered safety fault for a refused economic/transport input.
CoreDecision CoreRuntime::commit_fault(const CoreInput &input, const std::string &code,
                                       std::uint64_t admission, std::int64_t effective) {
  CoreDecision decision;
  decision.input = input.id;
  decision.admission = admission;
  decision.effective_ns = effective;
  decision.kind = DecisionKind::fault;
  decision.code = code;
  try {
    CoreTransaction txn(root(), policy_, finance_, input, admission, effective);
    ContentHash hash;
    if (const auto *gateway = std::get_if<GatewayInputV1>(&input.body)) {
      hash = gateway->frame_hash;
      // The transport cursor may advance, but the semantic applied-report cursor does
      // not: later same-session economics stay buffered behind this ordered record.
      auto &session = txn.session(gateway->session);
      session.failed_report = gateway->report_seq;
      auto request = txn.new_command();
      txn.effect(ControlIntent{ControlKind::replay, request, gateway->session, std::nullopt,
                               gateway->report_seq, gateway->report_seq});
    }
    txn.next().quarantine.push_back({txn.commit_seq(), code, hash});
    fence_account(txn, "REPORT_TRANSACTION_FAILED");
    txn.event("core.fault", std::nullopt, std::nullopt, code);
    decision.commit = txn.commit_seq();
    auto committed = txn.commit();
    std::lock_guard lock(root_mutex_);
    root_ = std::move(committed);
    sequence_ = decision.commit;
  } catch (...) {
    // Even the fault could not be staged: no commit; the run must stop and reconcile.
    decision.code = "FAULT_UNRECORDABLE:" + code;
    decision.commit = 0;
  }
  return decision;
}

// Route an input to its reducer.
void CoreRuntime::reduce(CoreTransaction &txn, const CoreInput &input) {
  std::visit(
      [&](const auto &body) {
        using T = std::decay_t<decltype(body)>;
        if constexpr (std::is_same_v<T, ApiCommandInput>)
          reduce_command(txn, body.command);
        else if constexpr (std::is_same_v<T, GatewayInputV1>)
          apply_gateway_input(txn, body);
        else if constexpr (std::is_same_v<T, TransportObserved>)
          apply_transport(txn, body);
        else if constexpr (std::is_same_v<T, FenceAckV1>)
          apply_fence_ack(txn, body);
        else if constexpr (std::is_same_v<T, SessionFactV1>)
          apply_session_fact(txn, body);
        else if constexpr (std::is_same_v<T, TimerFired>)
          reduce_timer(txn, body);
        else if constexpr (std::is_same_v<T, WorkerNotice>)
          apply_worker_notice(txn, body);
        else if constexpr (std::is_same_v<T, PlanningResultEnvelopeV1>)
          apply_worker_result(txn, body);
        else if constexpr (std::is_same_v<T, MarketUpdate>)
          apply_market_update(txn, body);
        else if constexpr (std::is_same_v<T, AdminInput>)
          reduce_admin(txn, body);
        else
          apply_receipt(txn, body);
      },
      input.body);
}

namespace {
// Idempotency semantic digest: canonical semantic request plus original If-Match.
ContentHash semantics_of(const c::CoreCommand &command) {
  std::string material(command.semantic_digest.bytes.begin(), command.semantic_digest.bytes.end());
  material +=
      command.original_if_match ? "\x01" + *command.original_if_match : std::string("\x00", 1);
  return sha256(material);
}
// Pause/cancel are safety controls with reserved key capacity.
bool safety_operation(c::CoreOperation operation) {
  return operation == c::CoreOperation::pause_parent ||
         operation == c::CoreOperation::cancel_parent;
}
} // namespace

// Apply one API command: idempotency lookup first, then the mutation or refusal and
// its outcome, stored atomically in the same transaction.
void CoreRuntime::reduce_command(CoreTransaction &txn, const c::CoreCommand &command) {
  auto &state = txn.next();
  c::CoreOutcome outcome;
  outcome.command = txn.input().id;
  outcome.cut = CoreSeq::make(txn.commit_seq()).value();
  // Emit the outcome (and optional idempotency entry) at the end of this command.
  auto finish = [&](std::uint16_t status, std::string code, bool store,
                    const std::optional<IdempotencyKey> &key, std::optional<ParentId> parent) {
    outcome.http_status = status;
    outcome.code = std::move(code);
    outcome.cursor.run = policy_.run;
    outcome.cursor.epoch = policy_.epoch;
    if (state.api_event_seq)
      outcome.cursor.sequence = ApiEventSeq::make(state.api_event_seq).value();
    if (parent && txn.find_parent(*parent)) {
      const auto &p = *txn.find_parent(*parent);
      c::ParentProjection projection;
      projection.id = p.id;
      projection.version = p.decision_version;
      projection.configuration_version = p.configuration_version;
      projection.cut = outcome.cut;
      projection.lifecycle = p.lifecycle;
      projection.condition = primary_condition(p);
      projection.outcome = p.outcome;
      projection.reason = p.etag;
      outcome.parent = projection;
    }
    if (store && key) {
      state.idempotency[*key] =
          IdempotencyEntry{semantics_of(command), outcome, safety_operation(command.operation)};
      if (safety_operation(command.operation))
        ++state.safety_keys_used;
    }
    if (status >= 400)
      txn.kind = DecisionKind::refused;
    txn.code = outcome.code;
    txn.effect(ApiOutcomeEffect{outcome});
  };
  if (command.run_epoch != policy_.epoch) {
    finish(410, "RUN_EPOCH_EXPIRED", false, std::nullopt, std::nullopt);
    return;
  }
  if (command.operation == c::CoreOperation::read_snapshot ||
      command.operation == c::CoreOperation::read_projection) {
    finish(200, "SNAPSHOT_CUT", false, std::nullopt, command.resource);
    return;
  }
  if (command.idempotency_key.empty()) {
    finish(400, "IDEMPOTENCY_KEY_REQUIRED", false, std::nullopt, std::nullopt);
    return;
  }
  IdempotencyKey key{policy_.epoch.value(), command.authenticated_client,
                     static_cast<std::uint8_t>(command.operation),
                     command.resource ? command.resource->hex() : std::string("parents"),
                     command.idempotency_key};
  if (auto found = state.idempotency.find(key); found != state.idempotency.end()) {
    // A matching committed key returns its original outcome before any current
    // ETag/state/risk evaluation; changed semantics conflict.
    if (found->second.semantics == semantics_of(command)) {
      txn.kind = DecisionKind::duplicate;
      txn.code = "IDEMPOTENT_REPLAY";
      txn.effect(ApiOutcomeEffect{found->second.outcome});
      return;
    }
    finish(409, "IDEMPOTENCY_CONFLICT", false, std::nullopt, std::nullopt);
    return;
  }
  bool safety = safety_operation(command.operation);
  auto ordinary_used = state.idempotency.size() - state.safety_keys_used;
  if ((!safety && ordinary_used >= policy_.idempotency_keys) ||
      (safety && state.safety_keys_used >= policy_.safety_keys)) {
    finish(503, "IDEMPOTENCY_CAPACITY", false, std::nullopt, std::nullopt);
    return;
  }
  std::pair<std::uint16_t, std::string> result{422, "UNSUPPORTED_OPERATION"};
  std::optional<ParentId> parent = command.resource;
  switch (command.operation) {
  case c::CoreOperation::submit_parent:
    if (const auto *spec = std::get_if<c::ParentSpec>(&command.body)) {
      ParentId created;
      result = admit_parent(txn, command, *spec, created);
      if (created.valid())
        parent = created;
    } else
      result = {400, "BODY_SHAPE"};
    break;
  case c::CoreOperation::pause_parent:
    result = parent ? pause_parent(txn, *parent)
                    : std::pair<std::uint16_t, std::string>{400, "RESOURCE_REQUIRED"};
    break;
  case c::CoreOperation::cancel_parent:
    result = parent ? cancel_parent(txn, *parent)
                    : std::pair<std::uint16_t, std::string>{400, "RESOURCE_REQUIRED"};
    break;
  case c::CoreOperation::resume_parent:
    result = parent ? resume_parent(txn, *parent)
                    : std::pair<std::uint16_t, std::string>{400, "RESOURCE_REQUIRED"};
    break;
  case c::CoreOperation::amend_paused_parent:
    if (const auto *amendment = std::get_if<c::ParentAmendment>(&command.body); amendment && parent)
      result = amend_parent(txn, *parent, *amendment, command.original_if_match);
    else
      result = {400, "BODY_SHAPE"};
    break;
  default:
    // UDS/RFQ capabilities are not supported by this runtime; refuse explicitly.
    result = {422, "UNSUPPORTED_CAPABILITY"};
    break;
  }
  // Retryable capacity/run-state refusals are not stored so a retry can succeed.
  finish(result.first, result.second, result.first != 503, key, parent);
}

namespace {
// Decode a typed id from timer entity bytes.
template <class T> std::optional<T> entity_id(const std::array<std::uint8_t, 16> &bytes) {
  auto parsed = T::parse(id_hex(bytes));
  if (!parsed)
    return std::nullopt;
  return parsed.value();
}
} // namespace

// Apply a recorded timer firing; stale/cancelled/early generations are no-ops.
void CoreRuntime::reduce_timer(CoreTransaction &txn, const TimerFired &fired) {
  auto &state = txn.next();
  if (!state.timers.current(fired)) {
    txn.kind = DecisionKind::noop;
    txn.code = "STALE_TIMER";
    return;
  }
  state.timers.consume(fired);
  switch (static_cast<TimerKind>(fired.kind)) {
  case TimerKind::grant_retry:
  case TimerKind::schedule:
    // Eligibility is re-evaluated by maintain(): retries wake existing AVAILABLE grants
    // even when the new-grant formula is zero.
    if (auto id = entity_id<GrantId>(fired.entity); id && txn.find_grant(*id))
      txn.grant(*id).next_retry_ns = txn.now();
    break;
  case TimerKind::grant_expiry:
    if (auto id = entity_id<GrantId>(fired.entity);
        id && txn.find_grant(*id) && txn.find_grant(*id)->grant.state == c::GrantState::available)
      return_grant(txn, *id, "EXPIRED");
    break;
  case TimerKind::job_deadline:
    if (auto id = entity_id<JobId>(fired.entity)) {
      const auto *job = txn.find_job(*id);
      if (job && (job->state == c::JobState::queued || job->state == c::JobState::running)) {
        auto grant = job->grant;
        supersede_job(txn, *id, "DEADLINE");
        retry_grant(txn, grant, "JOB_DEADLINE");
      }
    }
    break;
  case TimerKind::child_status:
    if (auto id = entity_id<ChildId>(fired.entity)) {
      const auto *child = txn.find_child(*id);
      if (child && child->lifecycle != c::ChildLifecycle::terminal &&
          child->send != SendState::unsent && child->send != SendState::proven_zero) {
        auto &mutable_child = txn.child(*id);
        // Escalation never abandons the child, releases holds or frees its parent.
        if (mutable_child.status_attempts < policy_.status_attempts) {
          ++mutable_child.status_attempts;
          mutable_child.status_request = txn.new_command();
          txn.effect(ControlIntent{ControlKind::status, *mutable_child.status_request,
                                   mutable_child.session, *id, 0, 0});
          txn.arm(TimerKind::child_status, id->bytes(), txn.now() + policy_.status_interval_ns);
        }
        refresh_parent(txn, mutable_child.parent);
      } else if (child && child->lifecycle != c::ChildLifecycle::terminal)
        txn.arm(TimerKind::child_status, id->bytes(), txn.now() + policy_.status_interval_ns);
    }
    break;
  case TimerKind::wave_lifetime:
    // Lifetime expiry: cancel anything still live, then apply the reconcile-timeout
    // backstop (re-arm while unresolved, else BLOCKED with holds kept; spec §5.3).
    // A child whose cancel the venue REJECTED (from this timer, an explicit cancel or a
    // deadline revocation) is re-requested (§5.2 REJECTED -> REQUESTED), but only while
    // it has fewer than kLifetimeCancelCeiling cancel requests: the timer re-arms every
    // lifetime while a child is unresolved, so an unbounded retry would grow its retired
    // requests forever. A natively terminal or cancel-CONFIRMED child (non-terminal only
    // because economic groups are missing) is never re-cancelled. Past the ceiling the
    // reject's status query and the child-status escalation (status attempts, then
    // BLOCKED_UNKNOWN_CHILD) own it, the parent shows CANCEL_REJECTED (AWAITING_FILL_GROUP
    // once the venue proves the child terminal and nothing else is in flight; see
    // projection.cpp) and its holds stay in place (fail closed).
    if (auto id = entity_id<WaveId>(fired.entity); id && txn.find_wave(*id)) {
      const auto children = txn.find_wave(*id)->children;
      for (const auto &child : children)
        if (const auto *row = txn.find_child(child); row && lifetime_may_cancel(*row))
          request_cancel(txn, child);
      expire_wave(txn, *id);
    }
    break;
  case TimerKind::parent_deadline:
    if (auto id = entity_id<ParentId>(fired.entity); id && txn.find_parent(*id)) {
      const auto &p = *txn.find_parent(*id);
      if (p.lifecycle != c::ParentLifecycle::terminal) {
        txn.parent(*id).deadline_passed = true;
        revoke_parent_work(txn, *id, "DEADLINE", true);
        txn.event("parent.deadline", *id, std::nullopt, "");
      }
    }
    break;
  case TimerKind::missing_range: {
    for (const auto &[key, session] : state.sessions) {
      if (!session->gap)
        continue;
      auto &s = txn.session(key);
      if (++s.replay_attempts < policy_.missing_range_attempts) {
        s.replay_request = txn.new_command();
        txn.effect(ControlIntent{ControlKind::replay, *s.replay_request, key, std::nullopt,
                                 s.applied + 1, s.gap_last});
        txn.arm(TimerKind::missing_range, fired.entity,
                txn.now() + policy_.missing_range_timeout_ns);
      } else
        fence_account(txn, "PRIVATE_GAP_UNRESOLVED");
    }
    break;
  }
  case TimerKind::shutdown_drain:
    if (state.lifecycle == RunLifecycle::stopping || state.lifecycle == RunLifecycle::draining) {
      // Timeout yields FAILED/incomplete with unresolved state visible; no forced release.
      state.lifecycle = RunLifecycle::failed;
      txn.event("run.failed", std::nullopt, std::nullopt, "SHUTDOWN_DRAIN_TIMEOUT");
    }
    break;
  case TimerKind::fence_deadline:
    txn.event("dispatch.fence_incomplete", std::nullopt, std::nullopt, "");
    fence_account(txn, "FENCE_ACK_TIMEOUT");
    break;
  }
}

// Run lifecycle, stop/shutdown, writer health and restart barrier inputs.
void CoreRuntime::reduce_admin(CoreTransaction &txn, const AdminInput &admin) {
  auto &state = txn.next();
  auto stop_all = [&](const std::string &reason) {
    std::vector<ParentId> parents;
    for (const auto &[id, row] : state.parents)
      if (row->lifecycle != c::ParentLifecycle::terminal)
        parents.push_back(id);
    for (const auto &id : parents) {
      const auto &p = *txn.find_parent(id);
      if (p.live_job)
        supersede_job(txn, *p.live_job, reason);
      if (const auto *current = txn.find_parent(id); current->live_grant)
        return_grant(txn, *current->live_grant, reason);
    }
    request_fence(txn, FenceScope::run, std::nullopt, std::nullopt, reason);
    // Cancel/status every unresolved order, including broker DAY children.
    std::vector<ChildId> live;
    for (const auto &[id, child] : state.children)
      if (child->lifecycle != c::ChildLifecycle::terminal && child->send != SendState::unsent &&
          child->send != SendState::proven_zero)
        live.push_back(id);
    for (const auto &id : live)
      request_cancel(txn, id);
  };
  switch (admin.kind) {
  case AdminKind::ready:
    if ((state.lifecycle != RunLifecycle::configured &&
         state.lifecycle != RunLifecycle::synchronizing) ||
        !state.new_run_barrier || !state.prior_run_unresolved.empty()) {
      txn.kind = DecisionKind::refused;
      txn.code = "NOT_READY";
      return;
    }
    state.lifecycle = RunLifecycle::ready;
    break;
  case AdminKind::start_running:
    if (state.lifecycle != RunLifecycle::ready) {
      txn.kind = DecisionKind::refused;
      txn.code = "NOT_READY";
      return;
    }
    state.lifecycle = RunLifecycle::running;
    break;
  case AdminKind::shutdown:
  case AdminKind::stop_latch:
    if (admin.kind == AdminKind::stop_latch)
      state.stop_latched = true;
    if (state.lifecycle == RunLifecycle::running || state.lifecycle == RunLifecycle::ready ||
        state.lifecycle == RunLifecycle::configured ||
        state.lifecycle == RunLifecycle::synchronizing) {
      state.lifecycle = RunLifecycle::stopping;
      state.drain_deadline_ns =
          admin.deadline_ns ? admin.deadline_ns : txn.now() + policy_.shutdown_drain_ns;
      txn.arm(TimerKind::shutdown_drain, {}, state.drain_deadline_ns);
      stop_all("SHUTDOWN");
      txn.event("run.stopping", std::nullopt, std::nullopt, admin.reason);
    }
    break;
  case AdminKind::writer_failure:
    state.writer_failed = true;
    fence_account(txn, "WRITER_FAILURE");
    break;
  case AdminKind::prior_child_resolved:
    for (const auto &bytes : admin.entities)
      if (auto id = entity_id<ChildId>(bytes))
        state.prior_run_unresolved.erase(*id);
    break;
  case AdminKind::new_run_barrier:
    if (!state.prior_run_unresolved.empty()) {
      txn.kind = DecisionKind::refused;
      txn.code = "PRIOR_RUN_UNRESOLVED";
      return;
    }
    state.new_run_barrier = true;
    break;
  case AdminKind::seal_confirmed:
    if (state.lifecycle != RunLifecycle::draining) {
      txn.kind = DecisionKind::refused;
      txn.code = "NOT_DRAINED";
      return;
    }
    // A missing seal ACK never means sealed; a writer failure can never seal success.
    state.lifecycle = state.writer_failed ? RunLifecycle::failed : RunLifecycle::sealed;
    txn.disarm(TimerKind::shutdown_drain, {});
    break;
  }
}

// Derived maintenance shared by every input, inside the same transaction.
void CoreRuntime::maintain(CoreTransaction &txn) {
  auto &state = txn.next();
  // Finance-fenced parents lose uncommitted authority before grant release can run, so
  // no grant is released or job dispatched for them in this or any later commit.
  for (const auto &id : txn.finance_fenced()) {
    const auto *p = txn.find_parent(id);
    if (!p || p->lifecycle == c::ParentLifecycle::terminal)
      continue;
    if (p->live_job)
      supersede_job(txn, *p->live_job, "FINANCE_FENCED");
    if (const auto *current = txn.find_parent(id); current->live_grant)
      return_grant(txn, *current->live_grant, "FINANCE_FENCED");
    auto &parent = txn.parent(id);
    parent.deficit = true;
    parent.blockers.insert(Blocker::risk);
  }
  std::vector<ParentId> parents;
  for (const auto &[id, row] : state.parents)
    if (row->lifecycle != c::ParentLifecycle::terminal)
      parents.push_back(id);
  for (const auto &id : parents)
    refresh_parent(txn, id);
  if (state.lifecycle == RunLifecycle::stopping) {
    bool resolved = !state.worker_lease;
    for (const auto &[id, child] : state.children)
      resolved = resolved && !child_unresolved(*child);
    for (const auto &[id, wave] : state.waves)
      resolved = resolved && wave->state == c::WaveReconciliation::reconciled;
    for (const auto &[generation, fence] : state.fences)
      resolved = resolved && fence.state == FenceState::acknowledged;
    if (resolved) {
      state.lifecycle = RunLifecycle::draining;
      txn.event("run.draining", std::nullopt, std::nullopt, "");
    }
  }
  release_grants(txn, *scheduler_);
  dispatch_jobs(txn);
}

// Deliver committed effects. Live mode publishes permits immediately before handing an
// activation to transport and returns a receipt; replay only records would-send.
std::optional<OutboxReceipt> CoreRuntime::deliver(const std::vector<std::uint64_t> &effects) {
  auto state = root();
  OutboxReceipt receipt;
  for (auto id : effects) {
    auto it = std::find_if(state->outbox.begin(), state->outbox.end(),
                           [&](const Effect &e) { return e.id == id; });
    if (it == state->outbox.end())
      continue;
    DeliveredEffect delivered;
    delivered.effect = id;
    std::visit(
        [&](const auto &body) {
          using T = std::decay_t<decltype(body)>;
          if constexpr (std::is_same_v<T, ActivationEnvelopeV1>) {
            auto envelope = body;
            if (mode_ == RuntimeMode::live && permits_) {
              auto permit = permits_->publish(envelope.token_digest);
              if (!permit) {
                // Permit exhaustion fails closed: the intent stays core-owned.
                delivered.result = static_cast<std::uint8_t>(OutboxResult::full);
                return;
              }
              envelope.permit_slot = permit->slot;
              envelope.permit_generation = permit->generation;
              auto result = gateway_.try_activate(envelope);
              delivered.result = static_cast<std::uint8_t>(result);
              if (result == OutboxResult::accepted_to_lane) {
                delivered.permit_slot = permit->slot;
                delivered.permit_generation = permit->generation;
                published_[envelope.activation] = *permit;
              } else
                permits_->retire(*permit);
            } else
              delivered.result = static_cast<std::uint8_t>(gateway_.try_activate(envelope));
          } else if constexpr (std::is_same_v<T, ControlIntent>) {
            delivered.result = static_cast<std::uint8_t>(gateway_.try_control(body));
          } else if constexpr (std::is_same_v<T, FenceRequestV1>) {
            // Revocation and claim linearize on each permit word; claimed attempts are
            // reported as possibly started and must appear in the reactor's ACK.
            if (mode_ == RuntimeMode::live && permits_)
              for (const auto &aid : body.affected) {
                auto row = state->activations.find(aid);
                if (row == state->activations.end() || !row->second.permit_published)
                  continue;
                auto result =
                    permits_->revoke({row->second.permit_slot, row->second.permit_generation});
                delivered.revocations.push_back({aid, static_cast<std::uint8_t>(result)});
              }
            delivered.result = static_cast<std::uint8_t>(gateway_.request_fence(body));
          } else if constexpr (std::is_same_v<T, PlanningJobEffect>) {
            jobs_.push_back(body);
            delivered.result = static_cast<std::uint8_t>(OutboxResult::accepted_to_lane);
          } else if constexpr (std::is_same_v<T, SupersedeJobEffect>) {
            supersessions_.push_back(body);
            delivered.result = static_cast<std::uint8_t>(OutboxResult::accepted_to_lane);
          } else {
            outcomes_.push_back(body.outcome);
            delivered.result = static_cast<std::uint8_t>(OutboxResult::accepted_to_lane);
          }
        },
        it->body);
    receipt.delivered.push_back(std::move(delivered));
  }
  if (mode_ != RuntimeMode::live || receipt.delivered.empty())
    return std::nullopt;
  return receipt;
}

// Re-deliver retained activations that a full lane or exhausted permits kept back.
void CoreRuntime::retry_outbox(std::int64_t now_ns) {
  auto state = root();
  std::vector<std::uint64_t> pending;
  for (const auto &e : state->outbox)
    if (std::holds_alternative<ActivationEnvelopeV1>(e.body) ||
        std::holds_alternative<ControlIntent>(e.body) ||
        std::holds_alternative<FenceRequestV1>(e.body))
      pending.push_back(e.id);
  if (pending.empty())
    return;
  if (auto receipt = deliver(pending))
    apply(internal(std::move(*receipt), now_ns));
}

// Drain delivered planning jobs, supersession signals and API outcomes (owner lanes).
std::vector<PlanningJobEffect> CoreRuntime::take_jobs() { return std::exchange(jobs_, {}); }
std::vector<SupersedeJobEffect> CoreRuntime::take_supersessions() {
  return std::exchange(supersessions_, {});
}
std::vector<c::CoreOutcome> CoreRuntime::take_outcomes() { return std::exchange(outcomes_, {}); }

// One bounded service round: quotas per class, per-lane consecutive caps and persisted
// rotation cursors so a continuously ready class is visited every round.
std::vector<ServiceScheduler::Visit> ServiceScheduler::plan(const std::vector<Lane> &ready) {
  struct Quota {
    Class cls;
    std::size_t total, per_lane;
  };
  static constexpr Quota quotas[] = {{Class::safety, 8, 8},      {Class::private_reports, 32, 4},
                                     {Class::timers, 8, 8},      {Class::market, 32, 4},
                                     {Class::api, 8, 8},         {Class::worker, 4, 4},
                                     {Class::continuation, 8, 8}};
  std::vector<Visit> visits;
  for (const auto &quota : quotas) {
    std::vector<Lane> lanes;
    for (const auto &lane : ready)
      if (lane.cls == quota.cls && lane.ready > 0)
        lanes.push_back(lane);
    if (lanes.empty())
      continue;
    std::sort(lanes.begin(), lanes.end(), [](const Lane &a, const Lane &b) { return a.id < b.id; });
    auto &cursor = cursor_[quota.cls];
    // Start at the first lane whose id is >= the persisted cursor (never reset to 0).
    std::size_t start = 0;
    while (start < lanes.size() && lanes[start].id < cursor)
      ++start;
    if (start == lanes.size())
      start = 0;
    std::size_t budget = quota.total;
    std::vector<std::size_t> remaining;
    for (const auto &lane : lanes)
      remaining.push_back(lane.ready);
    std::map<std::uint32_t, std::size_t> taken;
    std::size_t index = start, last = start;
    bool progress = true;
    while (budget > 0 && progress) {
      progress = false;
      for (std::size_t n = 0; n < lanes.size() && budget > 0; ++n) {
        auto i = (index + n) % lanes.size();
        auto take = std::min({remaining[i], quota.per_lane, budget});
        if (take == 0)
          continue;
        remaining[i] -= take;
        budget -= take;
        taken[lanes[i].id] += take;
        last = i;
        progress = true;
      }
      // Safety/timer/api classes may drain FIFO within a lane up to the class quota.
      if (quota.per_lane == quota.total)
        break;
    }
    for (std::size_t n = 0; n < lanes.size(); ++n) {
      auto i = (start + n) % lanes.size();
      if (auto t = taken.find(lanes[i].id); t != taken.end())
        visits.push_back({quota.cls, lanes[i].id, t->second});
    }
    cursor = lanes[(last + 1) % lanes.size()].id;
  }
  return visits;
}
} // namespace atlas::execution
