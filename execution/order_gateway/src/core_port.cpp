// Core gateway-port adapter implementation; see core_port.hpp for the contract.
//
// Ownership and assumptions
//   * Core thread only. The adapter owns only bookkeeping that binds core activations to
//     gateway attempts (attempt identity == activation identity), the parent-slot table
//     of the dispatch view and the pending core fences. It never mutates OMS, ledger or
//     risk state and never claims or revokes permits: the core revokes, the reactor claims.
//   * The dispatch view the adapter publishes opens a parent slot for exactly one
//     (parent, DispatchToken) tuple. Two activations of one parent with different tokens
//     occupy different slots, so the view never loosens a token to fit a newer one.
//   * Fenced slots never reopen; a newer token after a fence takes a fresh slot.
#include <algorithm>
#include <atlas/order_gateway/core_port.hpp>

namespace atlas::order_gateway::core_port {
namespace {

// Typed identity from 16 wire bytes; all-zero yields an invalid identity.
template <class Id> std::optional<Id> typed(const std::array<std::uint8_t, 16> &bytes) {
  auto parsed = Id::parse(id_hex(bytes));
  if (!parsed)
    return std::nullopt;
  return parsed.value();
}

// Whether two session keys name the same session incarnation of identity.
bool same_session(const SessionKey &a, const SessionKey &b) {
  return a.run == b.run && a.endpoint == b.endpoint && a.segment == b.segment &&
         a.session == b.session && a.epoch == b.epoch;
}

// Whether two dispatch tokens are identical (the master's exact-token start rule).
bool same_token(const contracts::DispatchToken &a, const contracts::DispatchToken &b) {
  return a.run == b.run && a.boot == b.boot && a.parent_version == b.parent_version &&
         a.reservation == b.reservation &&
         a.dispatch_fence_generation == b.dispatch_fence_generation;
}

// Map a gateway EnqueueResult onto the core's OutboxResult values.
PortResult port_result(EnqueueResult result) {
  switch (result) {
  case EnqueueResult::accepted_to_lane:
    return PortResult::accepted_to_lane;
  case EnqueueResult::full:
    return PortResult::full;
  case EnqueueResult::stale:
    return PortResult::stale;
  default:
    return PortResult::invalid;
  }
}

} // namespace

// Bind to the client; nothing is published until the first activation.
CorePortAdapter::CorePortAdapter(Client &client, const ClientSettings &settings,
                                 std::function<std::int64_t()> clock)
    : client_(client), settings_(settings), clock_(std::move(clock)) {}

// Session slot owning `key` on `endpoint`, if any.
std::optional<std::uint8_t> CorePortAdapter::session_slot(const SessionKey &key,
                                                          std::uint32_t endpoint) const {
  for (const auto &session : settings_.sessions)
    if (same_session(session.key, key) && (endpoint == 0 || session.endpoint == endpoint))
      return session.slot;
  return std::nullopt;
}

// Find or allocate the open slot carrying exactly (parent, token).
std::optional<std::uint8_t>
CorePortAdapter::acquire_parent_slot(const ParentId &parent,
                                     const contracts::DispatchToken &token) {
  std::optional<std::uint8_t> free;
  for (std::size_t k = 0; k < parents_.size(); ++k) {
    auto &slot = parents_[k];
    if (slot.used && !slot.fenced && slot.parent == parent && same_token(slot.token, token)) {
      ++slot.live;
      return static_cast<std::uint8_t>(k);
    }
    if (!slot.used && !free)
      free = static_cast<std::uint8_t>(k);
  }
  if (!free)
    return std::nullopt;
  auto &slot = parents_[*free];
  slot = ParentSlot{true, false, parent, token, 1};
  return free;
}

// Drop one live reference; an unreferenced slot is freed (fenced or not).
void CorePortAdapter::release_parent_slot(std::uint8_t index) {
  auto &slot = parents_[index];
  if (slot.live > 0)
    --slot.live;
  if (slot.live == 0)
    slot = ParentSlot{};
}

// Number of slots currently open in the published view.
std::size_t CorePortAdapter::open_parent_slots() const noexcept {
  return static_cast<std::size_t>(std::count_if(parents_.begin(), parents_.end(),
                                                [](const auto &s) { return s.used && !s.fenced; }));
}

// Parent slot bound to a live activation.
std::optional<std::uint8_t> CorePortAdapter::parent_slot_of(const ActivationKey &activation) const {
  auto it = live_.find(activation);
  if (it == live_.end())
    return std::nullopt;
  return it->second.parent_slot;
}

// Publish the adapter's view: run/account and sessions open unless closed by a fence
// that no later-planned activation has superseded (the client further ANDs each session
// with its reducer's READY_NEW); parents exactly per unfenced slot.
void CorePortAdapter::publish_view() {
  AuthorizationView view;
  view.run = settings_.run_id;
  view.boot = settings_.boot_id;
  view.run_open = view.account_open = !run_closed_;
  for (std::size_t k = 0; k < settings_.sessions.size() && k < kMaxSessions; ++k)
    view.session_open[k] = !session_closed_[k];
  for (std::size_t k = 0; k < parents_.size(); ++k) {
    const auto &slot = parents_[k];
    if (!slot.used || slot.fenced)
      continue;
    view.parents[k].open = true;
    view.parents[k].parent_version = slot.token.parent_version;
    view.parents[k].reservation = slot.token.reservation.bytes();
    view.parents[k].dispatch_fence_generation = slot.token.dispatch_fence_generation;
  }
  client_.publish_authorization(view);
}

// Bind one committed activation to one attempt and hand it to the lane.
PortResult CorePortAdapter::try_activate(const Activation &a) {
  const auto now = clock_();
  if (a.token.run.bytes() != settings_.run_id || a.token.boot.bytes() != settings_.boot_id)
    return PortResult::stale;
  if (a.not_after_ns <= now)
    return PortResult::stale;
  const auto slot = session_slot(a.session, a.endpoint);
  if (!slot)
    return PortResult::invalid;
  // Planned before a fence that covers it: never reopen the fenced scope.
  const auto generation = a.token.dispatch_fence_generation;
  if (generation < run_fenced_ || generation < session_fenced_[*slot])
    return PortResult::stale;
  if (auto it = parent_fenced_.find(a.parent);
      it != parent_fenced_.end() && generation < it->second)
    return PortResult::stale;
  if (a.order.child_id != a.child.bytes())
    return PortResult::invalid; // the frame must carry exactly the authorized child
  auto attempt = typed<contracts::AttemptId>(a.activation);
  if (!attempt)
    return PortResult::invalid;
  if (live_.count(a.activation) || remembered_.count(a.activation))
    return PortResult::invalid; // an activation is used exactly once
  if (live_.size() >= kMaxLiveActivations)
    return PortResult::full;
  const bool had_slot = std::any_of(parents_.begin(), parents_.end(), [&](const auto &s) {
    return s.used && !s.fenced && s.parent == a.parent && same_token(s.token, a.token);
  });
  const auto parent_slot = acquire_parent_slot(a.parent, a.token);
  if (!parent_slot)
    return PortResult::full;
  // An activation planned at or after a fence reopens the scope that fence closed; the
  // fenced slots themselves stay closed, so older activations cannot start through it.
  const bool reopen = run_closed_ || session_closed_[*slot];
  run_closed_ = false;
  session_closed_[*slot] = false;
  if (!had_slot || reopen)
    publish_view(); // open the exact scope before the descriptor can reach the reactor

  SubmitRequest request;
  request.session_slot = *slot;
  request.parent_slot = *parent_slot;
  request.order = a.order;
  request.token = a.token;
  request.attempt = *attempt;
  request.not_after_ns = a.not_after_ns;
  request.permit = ActivationPermitRef{a.permit_slot, a.permit_generation, a.token_digest.bytes};
  const auto result = port_result(client_.try_submit(request, now));
  if (result != PortResult::accepted_to_lane) {
    // Not transferred: the core keeps the intent (and retires its permit).
    release_parent_slot(*parent_slot);
    if (!had_slot)
      publish_view();
    return result;
  }
  live_.emplace(a.activation, Live{*slot, *parent_slot, a.child, Phase::queued});
  return result;
}

// Map one core safety control onto the reserved safety lane.
PortResult CorePortAdapter::try_control(const Control &control) {
  const auto slot = session_slot(control.session, 0);
  if (!slot)
    return PortResult::invalid;
  ControlRequest request;
  request.session_slot = *slot;
  request.request_id = control.request;
  request.child_id = control.child;
  request.deadline_ns = 0;
  switch (control.kind) {
  case PortControlKind::cancel:
    request.kind = ControlKind::cancel;
    break;
  case PortControlKind::status:
    request.kind = ControlKind::status;
    break;
  case PortControlKind::replay:
    // The gateway reducer owns replay and redelivers nothing it already delivered; a
    // core-side gap therefore cannot be filled here and must stay fail-closed in the core.
    return PortResult::invalid;
  case PortControlKind::resume: {
    // The core's acknowledgement of complete reconciliation: open READY_NEW for the
    // reconciled incarnation. A refusal while the reducer still waits for exactly this
    // resume can only be the full safety lane (retry); otherwise the moment has passed.
    if (client_.authorize_resume(*slot, clock_()))
      return PortResult::accepted_to_lane;
    return client_.reducer(*slot).resume_permitted() ? PortResult::full : PortResult::stale;
  }
  case PortControlKind::account_recovery:
    // A scalar account snapshot of a shared account is refused by the reducer as well;
    // refusing here keeps the core from believing a request is in flight.
    if (settings_.sessions[*slot].account_shared &&
        !settings_.sessions[*slot].account_vector_recovery)
      return PortResult::invalid;
    request.kind = ControlKind::account_snapshot;
    break;
  default:
    return PortResult::invalid;
  }
  return port_result(client_.try_control(request, clock_()));
}

// Translate a core fence into one gateway fence covering every affected activation.
PortResult CorePortAdapter::request_fence(const Fence &fence) {
  if (fence.run.bytes() != settings_.run_id || fence.boot.bytes() != settings_.boot_id)
    return PortResult::stale;
  if (fences_.size() >= kMaxPendingFences)
    return PortResult::full; // the core bounds its own fence table at the same size
  FenceScope scope;
  switch (fence.scope) {
  case PortFenceScope::run:
  case PortFenceScope::account: // the configured futures account spans the run
    scope.run = true;
    run_fenced_ = std::max(run_fenced_, fence.generation);
    break;
  case PortFenceScope::session:
    if (!fence.session)
      return PortResult::invalid;
    if (auto slot = session_slot(*fence.session, 0)) {
      scope.session_mask = static_cast<std::uint8_t>(1u << *slot);
      session_fenced_[*slot] = std::max(session_fenced_[*slot], fence.generation);
    }
    break;
  case PortFenceScope::parent:
    if (!fence.parent)
      return PortResult::invalid;
    for (std::size_t k = 0; k < parents_.size(); ++k)
      if (parents_[k].used && parents_[k].parent == *fence.parent)
        scope.parent_mask |= std::uint64_t{1} << k;
    if (parent_fenced_.size() >= kMaxParentFenceMemory && !parent_fenced_.count(*fence.parent))
      parent_fenced_.erase(
          std::min_element(parent_fenced_.begin(), parent_fenced_.end(),
                           [](const auto &x, const auto &y) { return x.second < y.second; }));
    parent_fenced_[*fence.parent] = std::max(parent_fenced_[*fence.parent], fence.generation);
    break;
  case PortFenceScope::component:
    break; // covered by the affected activations' slots below
  default:
    return PortResult::invalid;
  }
  // Every affected activation's slot is in scope, so each started one is listed by the
  // reactor and each queued one is removed before the acknowledgement.
  for (const auto &aid : fence.affected)
    if (auto it = live_.find(aid); it != live_.end())
      scope.parent_mask |= std::uint64_t{1} << it->second.parent_slot;
  // Slots holding live activations of a fenced session are fenced too (defense in depth
  // behind the core's permit revocation). This may also stop an unaffected activation
  // sharing that slot; it then reports REJECTED_BEFORE_SEND, never a send.
  for (const auto &[aid, live] : live_)
    if (scope.session_mask >> live.session & 1u)
      scope.parent_mask |= std::uint64_t{1} << live.parent_slot;
  for (std::size_t k = 0; k < parents_.size(); ++k)
    if (parents_[k].used && (scope.run || (scope.parent_mask >> k & 1u)))
      parents_[k].fenced = true;
  if (scope.run)
    run_closed_ = true;
  for (std::size_t k = 0; k < kMaxSessions; ++k)
    if (scope.session_mask >> k & 1u)
      session_closed_[k] = true;
  // The client revokes the view first, then raises the reactor's fence latch.
  const auto gateway_generation = client_.request_fence(scope);
  fences_.push_back(PendingFence{fence, gateway_generation});
  return PortResult::accepted_to_lane;
}

// Record an activation's final disposition and release its live bookkeeping.
void CorePortAdapter::settle(const ActivationKey &activation, PortDisposition disposition) {
  auto it = live_.find(activation);
  if (it == live_.end())
    return;
  release_parent_slot(it->second.parent_slot);
  live_.erase(it);
  if (remembered_order_.size() >= kRememberedFinal) {
    remembered_.erase(remembered_order_.front());
    remembered_order_.pop_front();
  }
  remembered_[activation] = disposition;
  remembered_order_.push_back(activation);
}

// Classify a transport outcome as a fence disposition.
PortDisposition CorePortAdapter::classify(contracts::TransportOutcomeKind kind, bool final) {
  if (!final)
    return PortDisposition::unknown;
  switch (kind) {
  case contracts::TransportOutcomeKind::rejected_before_send:
    return PortDisposition::revoked_unclaimed;
  case contracts::TransportOutcomeKind::zero_bytes_sent:
    return PortDisposition::zero_bytes;
  case contracts::TransportOutcomeKind::partial_possibly_sent:
    return PortDisposition::partial;
  case contracts::TransportOutcomeKind::frame_submitted:
    return PortDisposition::full;
  default:
    return PortDisposition::unknown;
  }
}

// Disposition of one affected activation (rules in core_port.hpp).
PortDisposition
CorePortAdapter::disposition_for(const ActivationKey &activation,
                                 const std::map<ActivationKey, FenceOutcome> &listed) const {
  if (auto it = listed.find(activation); it != listed.end())
    return classify(it->second.kind, it->second.final);
  if (auto it = remembered_.find(activation); it != remembered_.end())
    return it->second;
  if (auto it = live_.find(activation); it != live_.end()) {
    if (it->second.phase == Phase::final)
      return it->second.final_disposition;
    if (it->second.phase == Phase::queued)
      return PortDisposition::revoked_unclaimed;
  }
  return PortDisposition::unknown;
}

// Translate one ClientEvent into ordered core inputs.
void CorePortAdapter::translate(const ClientEvent &e, std::vector<CoreInput> &out) {
  const auto slot = e.session_slot;
  const auto *session = slot < settings_.sessions.size() ? &settings_.sessions[slot] : nullptr;
  const auto incarnation = [&] {
    auto made = ConnectionIncarnation::make(e.incarnation);
    return made ? made.value() : ConnectionIncarnation{};
  };
  // The reducer's current incarnation (session transitions carry no incarnation).
  const auto reducer_incarnation = [&] {
    auto made = ConnectionIncarnation::make(client_.reducer(slot).current_incarnation());
    return made ? made.value() : ConnectionIncarnation{};
  };
  switch (e.kind) {
  case ClientEventKind::report:
    if (session) {
      GatewayInput input;
      input.session = session->key;
      input.incarnation = incarnation();
      input.report_seq = e.original_sequence;
      input.frame = e.frame; // complete frame: the core decodes and scope-checks it itself
      input.frame_hash = atlas::sha256(
          std::string_view(reinterpret_cast<const char *>(e.frame.data()), e.frame.size()));
      input.previous_report_seq = e.previous_sequence;
      out.push_back(std::move(input));
    }
    return;
  case ClientEventKind::progress:
    if (e.attempt)
      if (auto it = live_.find(e.attempt->id.bytes());
          it != live_.end() && it->second.phase == Phase::queued)
        it->second.phase = Phase::started;
    return;
  case ClientEventKind::transport_outcome:
  case ClientEventKind::unsent: {
    if (!e.attempt || !e.outcome)
      return;
    const auto key = e.attempt->id.bytes();
    if (!live_.count(key) && !remembered_.count(key))
      return; // not an activation of this adapter (e.g. a direct Client submission)
    const bool final = e.kind == ClientEventKind::unsent || (e.flags & kFlagFinal) != 0;
    // Revision order and provisional status reach the core unchanged: it drops stale or
    // equal revisions and never releases a commitment on a provisional outcome.
    out.push_back(TransportObserved{key, *e.attempt, *e.outcome, e.outcome_revision, !final});
    if (auto it = live_.find(key); it != live_.end()) {
      if (final)
        settle(key, classify(e.outcome->kind, true));
      else
        it->second.phase = Phase::started;
    }
    return;
  }
  case ClientEventKind::fence_ack:
  case ClientEventKind::fence_incomplete: {
    // The reactor coalesces fences to the highest generation: this acknowledgement
    // covers every pending core fence handed over at or below its generation.
    const bool complete = e.kind == ClientEventKind::fence_ack && e.fence_ack;
    const auto generation = e.fence_generation;
    std::map<ActivationKey, FenceOutcome> listed;
    for (const auto &outcome : e.fence_outcomes) {
      listed[outcome.attempt.bytes()] = outcome;
      // A final outcome reported only through a fence still settles the activation.
      if (outcome.final)
        if (auto it = live_.find(outcome.attempt.bytes()); it != live_.end()) {
          it->second.phase = Phase::final;
          it->second.final_disposition = classify(outcome.kind, true);
        }
    }
    while (!fences_.empty() && fences_.front().gateway_generation <= generation) {
      auto pending = std::move(fences_.front());
      fences_.pop_front();
      if (!complete) {
        // No exact cut: never a FenceAckV1. The core's fence-deadline timer decides.
        out.push_back(FenceIncomplete{pending.request.generation, Reason::fence_incomplete});
        continue;
      }
      FenceAck ack;
      ack.base = *e.fence_ack;
      ack.base.generation = pending.request.generation;
      ack.base.affected_attempts.clear();
      ack.base.last_started.reset();
      ack.scope = pending.request.scope;
      std::uint64_t last_ordinal = 0;
      for (const auto &aid : pending.request.affected) {
        ack.dispositions.push_back(Disposition{aid, disposition_for(aid, listed)});
        if (auto it = listed.find(aid); it != listed.end()) {
          ack.base.affected_attempts.push_back(it->second.attempt);
          if (it->second.start_ordinal > last_ordinal) {
            last_ordinal = it->second.start_ordinal;
            ack.base.last_started = it->second.attempt;
          }
        }
      }
      out.push_back(std::move(ack));
    }
    // Activations whose final outcome arrived only through the fence settle now.
    for (const auto &[key, outcome] : listed)
      if (auto it = live_.find(key); it != live_.end() && it->second.phase == Phase::final)
        settle(key, it->second.final_disposition);
    return;
  }
  case ClientEventKind::reconciliation_complete:
    // Coverage, delivery and core application agree: the core decides on resume.
    if (session)
      out.push_back(SessionFact{session->key, reducer_incarnation(), PortSessionFactKind::ready,
                                client_.reducer(slot).delivered_through()});
    return;
  case ClientEventKind::session_transition:
    // READY_NEW is the effect of the core's own resume control: no further core input.
    if (session && e.state == SessionState::failed)
      out.push_back(SessionFact{session->key, reducer_incarnation(), PortSessionFactKind::reset,
                                client_.reducer(slot).delivered_through()});
    return;
  case ClientEventKind::attempt_closed:
    if (session)
      out.push_back(SessionFact{session->key, incarnation(), PortSessionFactKind::disconnect,
                                client_.reducer(slot).delivered_through()});
    return;
  default:
    return;
  }
}

} // namespace atlas::order_gateway::core_port
