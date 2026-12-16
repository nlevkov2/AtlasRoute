// Core-facing order gateway client facade implementation; see client.hpp.
//
// Ownership and assumptions
//   * Core thread only. Every call is bounded: lane pushes, a try-locked pool copy,
//     reducer steps and dispatch-gate publication; nothing waits on the reactor.
//   * Events are produced in one total order: the reactor's lifecycle lane is drained
//     before its frame lane, each event is translated (raw evidence first), and the
//     owning reducer's outputs follow it. The core journals that dequeue order.
//   * Session readiness gates new orders twice: the dispatch view opens a session only
//     while its reducer is READY_NEW, and the reactor additionally requires the explicit
//     resume directive for the exact incarnation the core reconciled.
//   * A pool copy that loses a try-lock race keeps the event held (unprocessed) for the
//     next call; a release that loses it keeps the handle pending and retries it once per
//     call. Neither spins, drops an event, processes one twice or forgets a slot.
//   * A stale/invalid handle is a definite ownership fault: new dispatch stays closed.
//   * A reducer recovery control that meets a full safety lane is retained (bounded) and
//     retried; overflow or expiry blocks that session's reconciliation (fail closed).
#include <algorithm>
#include <atlas/engine_io/host.hpp>
#include <atlas/order_gateway/client.hpp>

namespace atlas::order_gateway {
namespace {

// Typed identity from wire bytes; an all-zero ID yields an invalid (default) identity.
template <class Id> Id typed(const std::array<std::uint8_t, 16> &bytes) {
  auto parsed = Id::parse(id_hex(bytes));
  return parsed ? parsed.value() : Id{};
}

// Connection incarnation counter from a raw value (zero stays uninitialized).
ConnectionIncarnation incarnation_of(std::uint64_t value) {
  auto made = ConnectionIncarnation::make(value);
  return made ? made.value() : ConnectionIncarnation{};
}

} // namespace

// Construct the facade, its gate, reducers and the reactor service.
Result<std::unique_ptr<Client>, Reason>
Client::create(std::shared_ptr<const ClientSettings> settings, engine_io::EngineIoHost &host,
               std::uint64_t request_prefix, ActivationPermits *permits) {
  using Out = Result<std::unique_ptr<Client>, Reason>;
  if (!settings || request_prefix == 0)
    return Out::failure(Reason::config_mismatch);
  std::unique_ptr<Client> client(new Client());
  client->settings_ = settings;
  client->host_ = &host;
  client->gate_ = std::make_unique<DispatchGate>();
  auto io = OrderGatewayIo::create(settings, host, *client->gate_, permits);
  if (!io)
    return Out::failure(io.error());
  client->io_ = std::move(io.value());
  // One pending release per pool slot at most: reserving it means no allocation later.
  client->pending_releases_.reserve(kRxPoolSlots);
  for (const auto &session : settings->sessions)
    client->reducers_.push_back(
        std::make_unique<SessionReducer>(session, *client->settings_, request_prefix));
  return client;
}

// The reactor handle transfers its state to the host graveyard on destruction.
Client::~Client() = default;

// Enqueue connect directives; readiness is reported asynchronously. A session whose
// directive did not enter the lane stays CONFIGURED (the core may call again); it is
// never projected as connecting while the reactor knows nothing about it.
bool Client::start_sessions(std::int64_t now) {
  bool all = true;
  for (std::size_t k = 0; k < reducers_.size(); ++k) {
    if (reducers_[k]->state() != SessionState::configured)
      continue; // already started: a retry only starts the ones that were refused
    ControlDescriptor start;
    start.kind = ControlKind::start_session;
    start.klass = ControlClass::directive;
    start.session_slot = static_cast<std::uint8_t>(k);
    start.enqueued_ns = now;
    if (!io_->push_control(start)) {
      all = false;
      continue;
    }
    reducers_[k]->on_start(now);
    drain_reducer(static_cast<std::uint8_t>(k), now);
  }
  return all;
}

// Ownership-aware child enqueue with the cheap repeated routing/identity checks.
EnqueueResult Client::try_submit(const SubmitRequest &request, std::int64_t now) {
  if (request.session_slot >= reducers_.size() || request.parent_slot >= kParentSlots ||
      !request.attempt.valid())
    return EnqueueResult::invalid;
  const auto &session = settings_->sessions[request.session_slot];
  if (request.token.run.bytes() != settings_->run_id ||
      request.token.boot.bytes() != settings_->boot_id)
    return EnqueueResult::stale; // old run/boot tokens never become current
  if (request.not_after_ns <= now || shutting_down_)
    return EnqueueResult::stale;
  if (!reducers_[request.session_slot]->new_orders_permitted())
    return EnqueueResult::stale;
  if (pending_new_[request.session_slot] >= kPendingNewPerSession ||
      pending_attempts_.size() >= kNewLaneCapacity)
    return EnqueueResult::full;
  NewOrderDescriptor d;
  d.session_slot = request.session_slot;
  d.parent_slot = request.parent_slot;
  d.side = request.order.side;
  d.order_type = request.order.order_type;
  d.tif = request.order.tif;
  d.request_id = request.order.request_id;
  d.child_id = request.order.child_id;
  d.instrument_id = request.order.instrument_id;
  d.attempt_id = request.attempt.bytes();
  d.catalog_epoch = request.order.catalog_epoch;
  d.definition_version = request.order.definition_version;
  d.quantity = request.order.quantity;
  d.limit_price = request.order.limit_price;
  d.run = request.token.run.bytes();
  d.boot = request.token.boot.bytes();
  d.reservation = request.token.reservation.bytes();
  d.parent_version = request.token.parent_version;
  d.dispatch_fence_generation = request.token.dispatch_fence_generation;
  // Fixed validity, never longer than the admitted maximum queue residence.
  d.not_after_ns =
      std::min(request.not_after_ns, now + settings_->deadlines.max_queue_residence_ns);
  d.enqueued_ns = now;
  d.authorization_revision = gate_->revision();
  if (request.permit) {
    d.has_permit = true;
    d.permit_slot = request.permit->slot;
    d.permit_generation = request.permit->generation;
    d.permit_digest = request.permit->digest;
  }
  if (check_order_route(session, *settings_->catalog, d) != Reason::none)
    return EnqueueResult::invalid;
  if (pending_attempts_.count(d.attempt_id))
    return EnqueueResult::invalid; // an attempt identity is used once
  if (!io_->push_new(d))
    return EnqueueResult::full;
  ++pending_new_[request.session_slot];
  pending_attempts_.emplace(d.attempt_id, request.session_slot);
  return EnqueueResult::accepted_to_lane;
}

// Management controls use reserved capacity and their own authority.
EnqueueResult Client::try_control(const ControlRequest &request, std::int64_t now) {
  if (request.session_slot >= reducers_.size())
    return EnqueueResult::invalid;
  ControlDescriptor d;
  d.kind = request.kind;
  d.session_slot = request.session_slot;
  d.request_id = request.request_id;
  d.enqueued_ns = now;
  d.deadline_ns = request.deadline_ns;
  switch (request.kind) {
  case ControlKind::cancel:
    if (!request.child_id)
      return EnqueueResult::invalid;
    d.klass = ControlClass::urgent;
    break;
  case ControlKind::status:
    d.klass = ControlClass::urgent;
    break;
  case ControlKind::replay:
    if (request.first == 0 || request.last < request.first)
      return EnqueueResult::invalid;
    d.klass = ControlClass::recovery;
    d.first = request.first;
    d.last = request.last;
    d.max_records = 1024;
    break;
  case ControlKind::account_snapshot:
    d.klass = ControlClass::recovery;
    break;
  default:
    return EnqueueResult::invalid;
  }
  if (request.child_id) {
    d.child_id = *request.child_id;
    d.has_child = 1;
  }
  if (request.after) {
    d.after = *request.after;
    d.has_after = 1;
  }
  if (request.request_id == wire::Id{})
    return EnqueueResult::invalid;
  // Core-requested controls never consume the reserve kept for directives and reducer
  // recovery controls, so a status flood cannot strand a resume or a replay request.
  if (io_->control_lane_free() <= kReservedSafetySlots)
    return EnqueueResult::full;
  return io_->push_control(d) ? EnqueueResult::accepted_to_lane : EnqueueResult::full;
}

// Store the core's view and publish the effective one.
std::optional<std::uint64_t> Client::publish_authorization(const AuthorizationView &view) {
  core_view_ = view;
  core_view_set_ = true;
  republish();
  return gate_->revision();
}

// Effective view: core scopes AND session readiness AND no latched fault.
void Client::republish() {
  if (!core_view_set_ || shutting_down_ || ownership_fault_ || io_->latch().new_starts_blocked) {
    gate_->revoke_all();
    published_open_ = {};
    return;
  }
  auto effective = core_view_;
  for (std::size_t k = 0; k < kMaxSessions; ++k) {
    effective.session_open[k] =
        k < reducers_.size() && core_view_.session_open[k] && reducers_[k]->new_orders_permitted();
    published_open_[k] = effective.session_open[k];
  }
  if (!gate_->publish(effective))
    gate_->revoke_all(); // revision exhaustion fails closed
}

// Revoke first (the gate), then raise the capacity-independent fence latch.
std::uint64_t Client::request_fence(const FenceScope &scope) {
  ++fence_generation_;
  if (scope.run) {
    core_view_.run_open = false;
  }
  for (std::size_t k = 0; k < kMaxSessions; ++k)
    if (scope.session_mask >> k & 1u)
      core_view_.session_open[k] = false;
  for (std::size_t k = 0; k < kParentSlots; ++k)
    if (scope.parent_mask >> k & 1u)
      core_view_.parents[k].open = false;
  republish(); // with no core view yet this is already the all-closed fallback
  // Any claim that won the gate before this publication is an in-flight attempt the
  // acknowledgement must list; a claim that lost cannot begin an operation.
  io_->request_fence(
      FenceRequest{fence_generation_, scope.run, scope.session_mask, scope.parent_mask});
  return fence_generation_;
}

// Explicit core resume after reconciliation. Order matters: check the reducer without
// changing it, enqueue the directive, and only then commit the reducer and republish.
// A full lane therefore returns false with the session still gated (the core retries);
// a successful resume is never reported while its directive was dropped.
bool Client::authorize_resume(std::uint8_t slot, std::int64_t now) {
  if (slot >= reducers_.size() || shutting_down_)
    return false;
  auto &reducer = *reducers_[slot];
  if (!reducer.resume_permitted())
    return false;
  ControlDescriptor resume;
  resume.kind = ControlKind::resume_new;
  resume.klass = ControlClass::directive;
  resume.session_slot = slot;
  resume.incarnation = reducer.current_incarnation();
  resume.enqueued_ns = now;
  if (!io_->push_control(resume))
    return false;
  // Same thread, no intervening input: the precondition checked above still holds.
  reducer.authorize_resume(now);
  drain_reducer(slot, now);
  republish();
  return true;
}

// Core application acknowledgement; advances Connect's last_report_applied.
bool Client::ack_applied(std::uint8_t slot, std::uint64_t original_sequence) {
  if (slot >= reducers_.size() || !reducers_[slot]->ack_applied(original_sequence))
    return false;
  io_->set_core_applied(slot, original_sequence);
  drain_reducer(slot, 0);
  return true;
}

// Snapshot installed by the core at its single atomic cut.
bool Client::install_snapshot(std::uint8_t slot, const wire::RecoveryCut &cut, std::int64_t now) {
  if (slot >= reducers_.size() || !reducers_[slot]->install_snapshot(cut, now))
    return false;
  io_->set_core_applied(slot, reducers_[slot]->core_applied());
  drain_reducer(slot, now);
  return true;
}

// Close new dispatch everywhere and latch the reactor's quiesce.
void Client::request_shutdown(std::int64_t now) {
  shutting_down_ = true;
  gate_->revoke_all();
  published_open_ = {};
  io_->request_shutdown();
  for (std::size_t k = 0; k < reducers_.size(); ++k) {
    reducers_[k]->begin_shutdown(now);
    drain_reducer(static_cast<std::uint8_t>(k), now);
  }
}

// Current projected state of a session.
SessionState Client::session_state(std::uint8_t slot) const {
  return slot < reducers_.size() ? reducers_[slot]->state() : SessionState::closed;
}

// Route a reducer-proposed management control onto the safety lane.
void Client::route_control(std::uint8_t slot, const SessionOutput &proposal, std::int64_t now) {
  ControlDescriptor d;
  d.kind = proposal.control;
  d.klass = proposal.control == ControlKind::status ? ControlClass::urgent : ControlClass::recovery;
  d.session_slot = slot;
  d.request_id = proposal.request_id;
  d.child_id = proposal.child_id;
  d.has_child = proposal.has_child ? 1 : 0;
  d.first = proposal.first;
  d.last = proposal.last;
  d.max_records = proposal.max_records;
  d.enqueued_ns = now;
  // Keep FIFO order behind any control already waiting for lane capacity.
  if (deferred_controls_.empty() && io_->push_control(d))
    return;
  if (deferred_controls_.size() < kDeferredControls) {
    deferred_controls_.push_back(d);
    return;
  }
  // Retention is full: the reducer's request will never be answered, so it must stop
  // waiting and block rather than appear to be recovering.
  ++stats_.dropped_controls;
  ClientEvent fault;
  fault.kind = ClientEventKind::fault;
  fault.session_slot = slot;
  fault.reason = Reason::local_backpressure;
  fault.detail = "safety lane and control retention full: recovery control dropped";
  ready_.push_back(std::move(fault));
  if (d.klass == ControlClass::recovery) {
    reducers_[slot]->control_undeliverable(Reason::local_backpressure, now);
    drain_reducer(slot, now);
  }
}

// Retry retained recovery controls in FIFO order (bounded by the retention size). A
// control retained longer than the recovery-episode bound is dropped and blocks its
// session; one whose session closed is dropped because the reducer re-proposes after
// the next Ready.
void Client::retry_deferred_controls(std::int64_t now) {
  while (!deferred_controls_.empty()) {
    auto d = deferred_controls_.front();
    if (now - d.enqueued_ns >= settings_->deadlines.recovery_episode_ns) {
      deferred_controls_.pop_front();
      ++stats_.dropped_controls;
      ClientEvent fault;
      fault.kind = ClientEventKind::fault;
      fault.session_slot = d.session_slot;
      fault.reason = Reason::local_backpressure;
      fault.detail = "retained recovery control expired before the safety lane drained";
      ready_.push_back(std::move(fault));
      if (d.klass == ControlClass::recovery) {
        reducers_[d.session_slot]->control_undeliverable(Reason::local_backpressure, now);
        drain_reducer(d.session_slot, now);
      }
      continue;
    }
    if (!io_->push_control(d))
      return; // still full: keep order, retry on the next call
    deferred_controls_.pop_front();
  }
}

// Retry every pending payload release once (bounded by the pool size).
void Client::retry_releases() {
  for (std::size_t n = pending_releases_.size(); n != 0; --n) {
    const auto handle = pending_releases_.front();
    pending_releases_.erase(pending_releases_.begin());
    release_or_retain(handle);
  }
}

// Release a copied payload; a lost try-lock keeps the handle (and its slot) pending.
void Client::release_or_retain(const contracts::PoolHandle &handle) {
  switch (io_->release_payload(handle)) {
  case PayloadAccess::ok:
    return;
  case PayloadAccess::contended:
    ++stats_.contended_releases;
    pending_releases_.push_back(handle); // capacity reserved for every pool slot
    return;
  case PayloadAccess::stale:
    ownership_fault(kMaxSessions, "payload release refused: handle not owned by the core");
    return;
  }
}

// Record a definite ownership fault and close new dispatch permanently.
void Client::ownership_fault(std::uint8_t slot, const char *detail) {
  ++stats_.ownership_faults;
  ownership_fault_ = true;
  ClientEvent fault;
  fault.kind = ClientEventKind::health_fault;
  fault.session_slot = slot;
  fault.reason = Reason::ownership_fault;
  fault.detail = detail;
  ready_.push_back(std::move(fault));
  republish();
}

// Payload-ownership evidence.
PayloadAccounting Client::payload_accounting() const {
  auto out = stats_;
  out.pending_releases = pending_releases_.size();
  out.deferred_controls = deferred_controls_.size();
  out.event_held = held_.has_value();
  return out;
}

// Convert reducer outputs into events and actions.
void Client::drain_reducer(std::uint8_t slot, std::int64_t now) {
  bool readiness_changed = false;
  for (auto &out : reducers_[slot]->drain()) {
    ClientEvent e;
    e.session_slot = slot;
    e.reason = out.reason;
    e.state = out.state;
    e.previous = out.previous;
    e.detail = std::move(out.detail);
    switch (out.kind) {
    case OutputKind::report:
      e.kind = ClientEventKind::report;
      e.original_sequence = out.original_sequence;
      e.previous_sequence = out.previous_sequence;
      e.type = out.type;
      e.via_replay = out.via_replay;
      e.payload = std::move(out.payload);
      e.body = std::move(out.body);
      e.frame = std::move(out.frame);
      // The child/request the original names, whatever the core later classifies it as.
      e.child_id = out.child_id;
      e.request_id = out.request_id;
      break;
    case OutputKind::propose_control:
      route_control(slot, out, now);
      continue;
    case OutputKind::transition:
      e.kind = ClientEventKind::session_transition;
      readiness_changed = readiness_changed || out.state == SessionState::ready_new ||
                          out.previous == SessionState::ready_new;
      break;
    case OutputKind::recovery_candidate:
      e.kind = ClientEventKind::recovery_candidate;
      e.canonical_snapshot = std::move(out.canonical_snapshot);
      e.cut = out.cut;
      break;
    case OutputKind::fault:
      e.kind = ClientEventKind::fault;
      break;
    case OutputKind::deadline_fired:
      e.kind = ClientEventKind::deadline_fired;
      e.child_id = out.child_id;
      e.scheduled_ns = out.scheduled_ns;
      e.fired_ns = out.fired_ns;
      break;
    case OutputKind::reconciliation_complete:
      e.kind = ClientEventKind::reconciliation_complete;
      e.original_sequence = out.original_sequence;
      break;
    case OutputKind::duplicate_observed:
      e.kind = ClientEventKind::duplicate;
      e.original_sequence = out.original_sequence;
      e.type = out.type;
      e.via_replay = out.via_replay;
      e.child_id = out.child_id;
      e.request_id = out.request_id;
      break;
    }
    ready_.push_back(std::move(e));
  }
  if (readiness_changed)
    republish();
}

// Translate one reactor event (payload already copied and released).
void Client::process(const IoEvent &io, wire::Bytes payload, std::int64_t now) {
  const auto slot = io.session_slot;
  if (slot >= reducers_.size() && io.kind != EventKind::fence_ack &&
      io.kind != EventKind::shutdown_ack)
    return;
  const auto &session = settings_->sessions[std::min<std::size_t>(slot, reducers_.size() - 1)];
  ClientEvent e;
  e.session_slot = slot;
  e.io_owner_sequence = io.owner_sequence;
  e.reason = io.reason;
  e.flags = io.flags;
  e.role = io.role;
  e.request_id = io.request_id;
  e.child_id = io.child_id;
  e.incarnation = io.incarnation;
  e.command_sequence = io.sequence;
  e.os_error = io.os_error;
  e.stream_begin = io.stream_begin;
  e.stream_end = io.stream_end;
  e.first_ns = io.first_ns;
  e.final_ns = io.final_ns;
  // Attribute the event to its SendAttempt (progress events carry no outcome).
  const auto attribute = [&]() {
    contracts::SendAttempt attempt;
    attempt.id = typed<contracts::AttemptId>(io.attempt_id);
    attempt.child = typed<ChildId>(io.child_id);
    attempt.session = session.key;
    attempt.connection = incarnation_of(io.incarnation);
    attempt.intended_begin = io.intended_begin;
    attempt.intended_end = io.intended_end;
    return attempt;
  };
  // Build the shared SendAttempt/TransportOutcome pair for scheduled attempts.
  const auto transport = [&]() {
    const auto attempt = attribute();
    contracts::TransportOutcome outcome;
    outcome.attempt = attempt.id;
    outcome.kind = static_cast<contracts::TransportOutcomeKind>(io.outcome_kind);
    if (io.flags & kFlagHasTxRange)
      outcome.successful_range = std::pair{io.stream_begin, io.stream_end};
    outcome.byte_cursor = io.value;
    outcome.reason = reason_name(io.reason);
    e.attempt = attempt;
    e.outcome = outcome;
    e.outcome_revision = io.outcome_revision;
  };
  // Retire the core-side pending accounting for an attempt the reactor has disposed of.
  const auto settle_pending = [&](const std::array<std::uint8_t, 16> &attempt) {
    if (auto it = pending_attempts_.find(attempt); it != pending_attempts_.end()) {
      if (pending_new_[it->second] > 0)
        --pending_new_[it->second];
      pending_attempts_.erase(it);
    }
  };
  switch (io.kind) {
  case EventKind::frame_received: {
    e.kind = ClientEventKind::frame_observed;
    e.command_sequence = io.sequence;
    e.type = io.wire_type;
    e.raw = payload;
    const auto decoded = wire::decode_gateway(payload);
    ready_.push_back(std::move(e));
    if (!decoded) {
      ClientEvent fault;
      fault.kind = ClientEventKind::fault;
      fault.session_slot = slot;
      fault.reason = Reason::protocol_body;
      fault.detail = "published frame failed to decode on the core side";
      ready_.push_back(std::move(fault));
      break;
    }
    if (io.role == FrameRole::handshake &&
        std::holds_alternative<wire::Reject>(decoded.frame->payload))
      reducers_[slot]->on_refused(*decoded.frame, now);
    else
      reducers_[slot]->on_frame(*decoded.frame, payload, io.incarnation, io.flags, now);
    drain_reducer(slot, now);
    return;
  }
  case EventKind::handshake_ready: {
    e.kind = ClientEventKind::frame_observed;
    e.type = 2;
    e.raw = payload;
    ready_.push_back(std::move(e));
    const auto decoded = wire::decode_gateway(payload);
    if (decoded)
      reducers_[slot]->on_ready(*decoded.frame, io.incarnation, io.value, now);
    drain_reducer(slot, now);
    return;
  }
  case EventKind::connected:
    e.kind = ClientEventKind::connected;
    ready_.push_back(std::move(e));
    reducers_[slot]->on_connected(io.incarnation, now);
    drain_reducer(slot, now);
    return;
  case EventKind::attempt_closed: {
    e.kind = ClientEventKind::attempt_closed;
    e.raw = std::move(payload);
    ready_.push_back(std::move(e));
    // Retained recovery controls rode the closed incarnation; the reducer re-proposes.
    if (io.incarnation == reducers_[slot]->current_incarnation())
      std::erase_if(deferred_controls_,
                    [&](const ControlDescriptor &d) { return d.session_slot == slot; });
    const bool restart = io.flags & kFlagRestartRequired;
    const bool retry = io.flags & kFlagRetryable;
    // Both flags together encode reconnect-episode exhaustion.
    reducers_[slot]->on_closed(io.reason, retry && !restart, restart && !retry, restart && retry,
                               io.incarnation, now);
    drain_reducer(slot, now);
    republish();
    return;
  }
  case EventKind::attempt_retired:
    e.kind = ClientEventKind::attempt_retired;
    break;
  case EventKind::transport_progress:
    e.kind = ClientEventKind::progress;
    settle_pending(io.attempt_id);
    e.attempt = attribute(); // so consumers can bind the started range to its attempt
    break;
  case EventKind::transport_outcome:
    settle_pending(io.attempt_id);
    if (io.flags & kFlagFenceAffected) {
      // Part of a fence acknowledgement under construction.
      FenceOutcome outcome;
      outcome.attempt = typed<contracts::AttemptId>(io.attempt_id);
      outcome.child = typed<ChildId>(io.child_id);
      outcome.kind = static_cast<contracts::TransportOutcomeKind>(io.outcome_kind);
      if (io.flags & kFlagHasTxRange)
        outcome.successful_range = std::pair{io.stream_begin, io.stream_end};
      outcome.start_ordinal = io.value2;
      outcome.final = io.flags & kFlagFinal;
      building_outcomes_.push_back(outcome);
      if (!building_ack_)
        building_ack_ = contracts::FenceAck{};
      building_ack_->affected_attempts.push_back(outcome.attempt);
      return;
    }
    e.kind = ClientEventKind::transport_outcome;
    transport();
    if ((io.flags & kFlagFinal) && io.role == FrameRole::new_order &&
        e.outcome->kind == contracts::TransportOutcomeKind::frame_submitted) {
      reducers_[slot]->on_submitted(io.child_id, now);
    }
    ready_.push_back(std::move(e));
    drain_reducer(slot, now);
    return;
  case EventKind::unsent_disposition:
    settle_pending(io.attempt_id);
    e.kind = ClientEventKind::unsent;
    transport(); // REJECTED_BEFORE_SEND with no range, attributed to its attempt
    break;
  case EventKind::control_outcome:
    e.kind = ClientEventKind::control_outcome;
    e.control = static_cast<ControlKind>(io.wire_type);
    if (io.intended_end > io.intended_begin)
      transport();
    break;
  case EventKind::fence_cursor: {
    if (!building_ack_)
      building_ack_ = contracts::FenceAck{};
    building_ack_->connections.push_back(
        contracts::FenceCursor{session.key, incarnation_of(io.incarnation), io.value2});
    return;
  }
  case EventKind::fence_ack: {
    auto ack = building_ack_.value_or(contracts::FenceAck{});
    building_ack_.reset();
    ack.run = typed<RunId>(settings_->run_id);
    ack.boot = typed<BootId>(settings_->boot_id);
    ack.generation = io.value;
    if (io.sequence != 0)
      ack.last_started = typed<contracts::AttemptId>(io.attempt_id);
    // FENCE_INCOMPLETE never yields a valid successful acknowledgement.
    const bool incomplete = (io.flags & kFlagFenceIncomplete) != 0;
    e.fence_generation = io.value;
    e.kind = incomplete ? ClientEventKind::fence_incomplete : ClientEventKind::fence_ack;
    if (!incomplete)
      e.fence_ack = std::move(ack);
    e.fence_outcomes = std::move(building_outcomes_);
    building_outcomes_.clear();
    break;
  }
  case EventKind::health_fault:
    e.kind = ClientEventKind::health_fault;
    break;
  case EventKind::shutdown_ack:
    e.kind = ClientEventKind::shutdown_ack;
    for (std::size_t k = 0; k < reducers_.size(); ++k) {
      reducers_[k]->on_closed_final(now);
      drain_reducer(static_cast<std::uint8_t>(k), now);
    }
    break;
  case EventKind::session_transition:
    return;
  }
  ready_.push_back(std::move(e));
}

// Drain one event in total order: queued translations, then the reactor's lanes.
bool Client::try_pop_event(ClientEvent &event, std::int64_t now) {
  // Capacity-independent latch first: a lost transport fact closes new dispatch now.
  const auto latch = io_->latch();
  if (latch.fault_generation != latch_seen_) {
    latch_seen_ = latch.fault_generation;
    ClientEvent fault;
    fault.kind = ClientEventKind::health_fault;
    fault.reason = Reason::resource_exhausted;
    fault.detail = "reactor fault latch advanced; new starts blocked";
    ready_.push_back(std::move(fault));
    republish();
  }
  retry_releases();
  retry_deferred_controls(now);
  for (std::size_t k = 0; k < reducers_.size(); ++k) {
    reducers_[k]->tick(now);
    drain_reducer(static_cast<std::uint8_t>(k), now);
  }
  // Translate at most a few reactor events per call so the caller's loop stays bounded.
  for (int step = 0; step < 4 && ready_.empty(); ++step) {
    IoEvent io;
    if (held_) {
      io = *held_;
      held_.reset();
    } else if (!io_->pop_event(io)) {
      break;
    }
    wire::Bytes payload;
    if (io.length != 0) {
      const auto read = io_->read_payload(io.payload, payload);
      if (read == PayloadAccess::contended) {
        ++stats_.contended_reads;
        held_ = io; // not yet processed: retry the copy on the next call; never spin
        break;
      }
      if (read == PayloadAccess::stale) {
        // Nothing was copied, so nothing can be released or trusted. Events whose
        // meaning is the payload are not processed; others proceed marked evidence-lost.
        ownership_fault(io.session_slot, "event payload handle not owned by the core");
        if (io.kind == EventKind::frame_received || io.kind == EventKind::handshake_ready)
          continue;
        io.flags |= kFlagEvidenceLost;
        payload.clear();
      } else {
        // Copied: the event is processed exactly once below, whatever the release does.
        ++stats_.processed_payloads;
        release_or_retain(io.payload);
      }
    }
    process(io, std::move(payload), now);
  }
  if (ready_.empty())
    return false;
  event = std::move(ready_.front());
  ready_.pop_front();
  return true;
}

} // namespace atlas::order_gateway
