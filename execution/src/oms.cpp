// Core OMS reducers: parent controls, private report sequencing, economic posting via
// FinancialPort, corrections, rejects, transport certainty, scoped fences, session
// facts and wave/parent reconciliation (core-oms spec §4, §5, §8, §9, §10).
//
// Ownership: OMS owner (engine/core). Economic quantities, fees and progress values are
// taken from finance-derived deltas only; native report counters are corroboration.
// Thread/role: core thread inside one CoreTransaction; no socket/file/clock access.
// Non-obvious invariants are commented inline where they are enforced: conservative
// UNKNOWN commitment (U = Q - H until complete proof), send-fence linearization
// through permits, terminal-before-groups holding, correction pause, non-clipping of
// external overfills and public-depletion holds after private terminal state.
#include "archive_types.hpp"
#include <algorithm>
#include <atlas/execution/grants.hpp>
#include <atlas/execution/oms.hpp>
#include <atlas/execution/planning_coordinator.hpp>

namespace atlas::execution {
namespace {

// Decision code of a commit in which finance quarantined an execution group (T10q-2).
constexpr const char *kExecutionQuarantined = "EXECUTION_QUARANTINED";
// `execution.quarantined` detail when the financial port quarantines without naming a
// reason (FinancialDelta.quarantine_code empty, e.g. another port): never an empty detail.
constexpr const char *kFinanceQuarantineFallback = "FINANCE_QUARANTINE";

// Resolve a wire identity into a typed engine identity; zero/invalid refuses.
template <class T> T from_wire(const wire::Id &bytes) {
  auto parsed = T::parse(id_hex(bytes));
  require(bool(parsed), "INVALID_IDENTITY", "wire identity is not a valid id");
  return parsed.value();
}
// Hash exact bytes into a ContentHash.
ContentHash hash_bytes(std::span<const std::uint8_t> bytes) {
  return sha256({reinterpret_cast<const char *>(bytes.data()), bytes.size()});
}
// Find the static route of an instrument.
const InstrumentRoute *route_of(const RuntimePolicyV1 &policy, const InstrumentId &instrument) {
  for (const auto &route : policy.routes)
    if (route.instrument == instrument)
      return &route;
  return nullptr;
}
// Canonical strong ETag over the editable configuration representation only.
std::string configuration_etag_of(const c::ParentSpec &spec) {
  c::ParentAmendment editable{spec.target, spec.allowed_instruments, spec.schedule, spec.limits};
  auto bytes = archive::encode(editable);
  return "\"" + hash_hex(hash_bytes(bytes)) + "\"";
}
// Resolve schedule bins for TWAP/static VWAP from the manifest-bound policy.
std::vector<std::uint64_t> bins_for(const RuntimePolicyV1 &policy, const c::ScheduleSpec &s) {
  if (s.volume_profile) {
    auto found = policy.volume_profiles.find(*s.volume_profile);
    if (found != policy.volume_profiles.end())
      return found->second;
  }
  if (s.algorithm == c::ScheduleAlgorithm::twap)
    return std::vector<std::uint64_t>(policy.twap_bins, 1);
  return {};
}
// Validate the admitted shape of a parent spec; returns an empty code when valid.
std::string spec_violation(const CoreTransaction &txn, const c::ParentSpec &spec) {
  const auto &policy = txn.policy();
  if (spec.run != policy.run)
    return "RUN_MISMATCH";
  if (spec.client_instruction_id.empty() || spec.client_instruction_id.size() > 128)
    return "INSTRUCTION_ID";
  if (spec.exposure_basis.value() == 0 || spec.target.unit != spec.exposure_basis ||
      spec.target.amount <= Rational{})
    return "TARGET_UNITS";
  if (spec.schedule.maximum_wave.unit != spec.exposure_basis ||
      spec.schedule.maximum_wave.amount <= Rational{})
    return "MAXIMUM_WAVE";
  if (spec.limits.residual_tolerance.amount < Rational{} ||
      spec.limits.residual_tolerance.amount >= spec.target.amount)
    return "RESIDUAL_TOLERANCE";
  if (spec.schedule.deadline.value_ns <= txn.now() ||
      spec.schedule.end.value_ns > spec.schedule.deadline.value_ns ||
      spec.schedule.start.value_ns > spec.schedule.end.value_ns)
    return "SCHEDULE_WINDOW";
  switch (spec.schedule.algorithm) {
  case c::ScheduleAlgorithm::immediate:
    break;
  case c::ScheduleAlgorithm::twap:
  case c::ScheduleAlgorithm::static_vwap: {
    if (spec.schedule.end.value_ns <= spec.schedule.start.value_ns)
      return "ZERO_ELIGIBLE_HORIZON";
    auto bins = bins_for(policy, spec.schedule);
    std::uint64_t total = 0;
    for (auto v : bins)
      total += v;
    if (bins.empty() || bins.size() > 60 || total == 0)
      return "VOLUME_PROFILE";
    break;
  }
  default:
    return "UNSUPPORTED_SCHEDULE";
  }
  if (spec.allowed_instruments.empty())
    return "ALLOWED_SET";
  for (const auto &instrument : spec.allowed_instruments)
    if (!route_of(policy, instrument))
      return "UNROUTED_INSTRUMENT";
  // A closed instrument cannot be satisfied by a substitute; a listed strategy is one
  // named instrument whose signed vector stays intact.
  if (spec.mandate == c::Mandate::close_instrument ||
      spec.mandate == c::Mandate::execute_listed_strategy) {
    if (!spec.instrument || spec.allowed_instruments.size() != 1 ||
        spec.allowed_instruments.front() != *spec.instrument)
      return "MANDATE_INSTRUMENT";
  }
  return {};
}
// Count nonterminal parents.
std::size_t live_parents(const CoreState &state) {
  std::size_t live = 0;
  for (const auto &[id, row] : state.parents)
    live += row->lifecycle != c::ParentLifecycle::terminal;
  return live;
}
// An authoritative report proves the activation's single attempt reached the gateway:
// the permit has nothing left to revoke, so the activation is retired (and its permit
// slot freed after commit) instead of entering later fences' affected sets.
void retire_activation(CoreTransaction &txn, const ActivationId &activation) {
  auto found = txn.next().activations.find(activation);
  if (found != txn.next().activations.end())
    found->second.state = ActivationState::retired;
}
// Withdraw a certified never-sent child: release its financial commitment atomically
// and retire its activation. Only callable with proof that no byte can be sent.
void withdraw_child(CoreTransaction &txn, const ChildId &id, const std::string &evidence,
                    std::optional<c::AttemptId> attempt = std::nullopt,
                    std::optional<c::TransportOutcomeKind> kind = std::nullopt) {
  const auto *existing = txn.find_child(id);
  if (!existing || existing->lifecycle == c::ChildLifecycle::terminal)
    return;
  require(existing->historical == 0 && !existing->native_cumulative.value_or(0),
          "WITHDRAW_AFTER_EXECUTION", "executed child cannot be withdrawn");
  txn.finance({WithdrawNeverSent{id, existing->activation, evidence, attempt, kind,
                                 txn.next().finance->dispatch_generation()}});
  auto &child = txn.child(id);
  child.lifecycle = c::ChildLifecycle::terminal;
  child.certainty = c::ExecutionCertainty::not_sent;
  child.send = SendState::proven_zero;
  child.unresolved = 0;
  child.leaves = 0;
  child.terminal_reason = "NOT_SENT:" + evidence;
  child.financial_released = true;
  auto found = txn.next().activations.find(child.activation);
  if (found != txn.next().activations.end())
    found->second.state = ActivationState::retired;
  txn.disarm(TimerKind::child_status, id.bytes());
  txn.event("child.withdrawn", child.parent, id, evidence);
  refresh_wave(txn, child.wave);
}
// Merge a publication fence into a wave's required vector, keeping per channel/epoch
// the later cut; cuts of different channels/epochs are never compared numerically.
void merge_fence(WaveRow &wave, const std::vector<c::ChannelCut> &cuts) {
  for (const auto &cut : cuts) {
    auto existing = std::find_if(
        wave.required_fence.begin(), wave.required_fence.end(),
        [&](const c::ChannelCut &r) { return r.channel == cut.channel && r.epoch == cut.epoch; });
    if (existing == wave.required_fence.end())
      wave.required_fence.push_back(cut);
    else if (c::covers(cut, *existing))
      *existing = cut;
  }
}
// Convert a wire fence into contract channel cuts.
std::vector<c::ChannelCut> cuts_of(const wire::Fence &fence) {
  std::vector<c::ChannelCut> cuts;
  for (const auto &w : fence.watermarks.value) {
    auto epoch = ChannelEpoch::make(w.channel_epoch);
    auto packet = PacketSeq::make(w.packet_sequence);
    require(bool(epoch) && bool(packet), "FENCE_CUT", "invalid publication fence cut");
    cuts.push_back({ChannelId(w.channel_id), epoch.value(), packet.value(), w.message_ordinal,
                    w.event_ordinal});
  }
  return cuts;
}
// Apply finance-derived child economics and parent contributions from a delta.
void apply_delta(CoreTransaction &txn, const FinancialDelta &delta) {
  for (const auto &economics : delta.children) {
    if (!txn.find_child(economics.child))
      continue;
    auto &child = txn.child(economics.child);
    // Historical native activity never decreases; corrections change only E/progress.
    require(economics.historical >= child.historical && economics.economic >= 0 &&
                economics.economic <= economics.historical,
            "FINANCE_DELTA", "finance child delta violates native history");
    child.historical = economics.historical;
    child.economic = economics.economic;
    child.economic_progress = economics.economic_progress;
    child.historical_progress = economics.historical_progress;
    child.cumulative_fees = economics.cumulative_fees;
  }
  for (const auto &contribution : delta.parents) {
    if (!txn.find_parent(contribution.parent))
      continue;
    auto &parent = txn.parent(contribution.parent);
    if (parent.confirmed != contribution.confirmed || parent.historical != contribution.historical)
      ++parent.decision_version;
    parent.confirmed = contribution.confirmed;
    parent.historical = contribution.historical;
    parent.accounting_revision = contribution.accounting_revision;
  }
  for (const auto &status : delta.corrections) {
    if (!txn.find_parent(status.parent))
      continue;
    auto &parent = txn.parent(status.parent);
    parent.correction_state = status.state;
    parent.resume_required = parent.resume_required || status.resume_required;
  }
}
// ECONOMIC_REVERSAL_PAUSE_V1: a correction pending or applied against an ACTIVE parent
// fences its unsent work and requires pause/reconcile/explicit resume; a cancelling
// or terminal parent keeps its lifecycle and only has its economics/outcome updated.
void correction_fence(CoreTransaction &txn, const ParentId &id) {
  ++txn.next().correction_generation;
  const auto &p = *txn.find_parent(id);
  if (p.lifecycle == c::ParentLifecycle::active) {
    auto &parent = txn.parent(id);
    parent.lifecycle = c::ParentLifecycle::pause_requested;
    parent.control_reason = "CORRECTION";
    parent.resume_required = true;
    parent.since_ns = txn.now();
    revoke_parent_work(txn, id, "CORRECTION", false);
    txn.event("parent.pause_requested", id, std::nullopt, "CORRECTION");
  } else if (p.lifecycle != c::ParentLifecycle::terminal)
    revoke_parent_work(txn, id, "CORRECTION", false);
}
// Remove one committed undelivered activation effect from the retained outbox.
bool drop_outbox_activation(CoreState &state, const ActivationId &activation) {
  auto it = std::find_if(state.outbox.begin(), state.outbox.end(), [&](const Effect &e) {
    const auto *a = std::get_if<ActivationEnvelopeV1>(&e.body);
    return a && a->activation == activation;
  });
  if (it == state.outbox.end())
    return false;
  state.outbox.erase(it);
  return true;
}
} // namespace

// ------------------------------------------------------------------ parent commands
// Create an ACTIVE parent after full admission validation and a finance mapping bind.
std::pair<std::uint16_t, std::string> admit_parent(CoreTransaction &txn,
                                                   const c::CoreCommand &command,
                                                   const c::ParentSpec &spec, ParentId &created) {
  auto &state = txn.next();
  if (state.lifecycle != RunLifecycle::running || state.stop_latched)
    return {503, "RUN_NOT_RUNNING"};
  if (!state.new_run_barrier || !state.prior_run_unresolved.empty())
    return {503, "NEW_RUN_BARRIER_PENDING"};
  if (state.account_fenced)
    return {503, "ACCOUNT_FENCED"};
  if (spec.client != command.authenticated_client)
    return {422, "CLIENT_MISMATCH"};
  if (auto violation = spec_violation(txn, spec); !violation.empty())
    return {422, violation};
  if (state.instructions.contains({spec.client, spec.client_instruction_id}))
    return {409, "DUPLICATE_INSTRUCTION"};
  if (live_parents(state) >= txn.policy().live_parents ||
      state.parents.size() >= txn.policy().lifetime_parents)
    return {503, "PARENT_CAPACITY"};
  auto id = txn.new_parent();
  BindParentMapping bind{id,
                         spec.mandate,
                         spec.direction,
                         spec.instrument,
                         spec.exposure_basis,
                         spec.target.amount,
                         1,
                         spec.limits,
                         spec.schedule.deadline.value_ns};
  try {
    txn.finance({bind});
  } catch (const Refusal &refusal) {
    // Finance refusal leaves the staged root unchanged (no row was inserted yet).
    return {422, "FINANCE_REFUSED:" + refusal.code};
  }
  ParentRow row;
  row.id = id;
  row.client = spec.client;
  row.instruction_id = spec.client_instruction_id;
  row.spec = spec;
  row.etag = configuration_etag_of(spec);
  row.target = spec.target.amount;
  row.atom = rint(1);
  row.start_ns = spec.schedule.start.value_ns;
  row.end_ns = spec.schedule.end.value_ns;
  row.deadline_ns = spec.schedule.deadline.value_ns;
  row.admitted_ns = row.since_ns = txn.now();
  row.bins = bins_for(txn.policy(), spec.schedule);
  txn.insert(std::move(row));
  state.instructions.emplace(std::pair{spec.client, spec.client_instruction_id}, id);
  txn.arm(TimerKind::parent_deadline, id.bytes(), spec.schedule.deadline.value_ns);
  if (spec.schedule.start.value_ns > txn.now())
    txn.arm(TimerKind::schedule, id.bytes(), spec.schedule.start.value_ns);
  txn.event("parent.created", id, std::nullopt, spec.client_instruction_id);
  created = id;
  return {201, "CREATED"};
}

// ACTIVE -> PAUSE_REQUESTED; repeated pause is idempotent; cancelled/terminal conflict.
std::pair<std::uint16_t, std::string> pause_parent(CoreTransaction &txn, const ParentId &id) {
  const auto *p = txn.find_parent(id);
  if (!p)
    return {404, "UNKNOWN_PARENT"};
  if (p->lifecycle == c::ParentLifecycle::pause_requested ||
      p->lifecycle == c::ParentLifecycle::paused)
    return {202, "ALREADY_PAUSING"};
  if (p->lifecycle != c::ParentLifecycle::active)
    return {409, "PARENT_NOT_ACTIVE"};
  auto &parent = txn.parent(id);
  parent.lifecycle = c::ParentLifecycle::pause_requested;
  parent.control_reason = "PAUSE";
  parent.since_ns = txn.now();
  revoke_parent_work(txn, id, "PAUSE", true);
  txn.event("parent.pause_requested", id, std::nullopt, "PAUSE");
  return {202, "PAUSE_REQUESTED"};
}

// Monotone cancel: no future grants/resume; fills ordered before or during it post once.
std::pair<std::uint16_t, std::string> cancel_parent(CoreTransaction &txn, const ParentId &id) {
  const auto *p = txn.find_parent(id);
  if (!p)
    return {404, "UNKNOWN_PARENT"};
  if (p->lifecycle == c::ParentLifecycle::cancel_requested)
    return {202, "ALREADY_CANCELLING"};
  if (p->lifecycle == c::ParentLifecycle::terminal)
    return {409, "PARENT_TERMINAL"};
  auto &parent = txn.parent(id);
  parent.lifecycle = c::ParentLifecycle::cancel_requested;
  parent.explicit_cancel = true;
  parent.control_reason = "CANCEL";
  parent.since_ns = txn.now();
  revoke_parent_work(txn, id, "CANCEL", true);
  txn.event("parent.cancel_requested", id, std::nullopt, "CANCEL");
  return {202, "CANCEL_REQUESTED"};
}

// PAUSED -> ACTIVE only before the deadline, with no live/UNKNOWN child or public hold
// and with correction reconciliation completed through finance.
std::pair<std::uint16_t, std::string> resume_parent(CoreTransaction &txn, const ParentId &id) {
  const auto *p = txn.find_parent(id);
  if (!p)
    return {404, "UNKNOWN_PARENT"};
  if (p->lifecycle != c::ParentLifecycle::paused)
    return {409, "PARENT_NOT_PAUSED"};
  // Deadline equality forbids authorization; resume at the exact deadline is refused.
  if (txn.now() >= p->deadline_ns)
    return {409, "DEADLINE_REACHED"};
  if (!terminal_guards(txn, *p))
    return {409, "UNRESOLVED_COMMITMENTS"};
  if (txn.next().account_fenced)
    return {409, "ACCOUNT_FENCED"};
  std::vector<FinanceOperation> ops;
  if (p->resume_required)
    // terminal_guards() and the account-fence check above prove no commitment of this
    // parent can still start, so the current finance generation is acknowledged.
    ops.push_back(ReconcileCorrection{id, txn.next().finance->dispatch_generation(), true, true});
  ops.push_back(ExplicitResume{id, txn.now()});
  try {
    const auto &delta = txn.finance(std::move(ops));
    apply_delta(txn, delta);
  } catch (const Refusal &refusal) {
    return {409, "RESUME_REFUSED:" + refusal.code};
  }
  auto &parent = txn.parent(id);
  parent.lifecycle = c::ParentLifecycle::active;
  parent.resume_required = false;
  parent.correction_state = c::CorrectionState::none;
  parent.control_reason.clear();
  parent.since_ns = txn.now();
  parent.retry_attempts = 0;
  parent.parked = false;
  ++parent.decision_version;
  txn.event("parent.resumed", id, std::nullopt, "");
  return {200, "RESUMED"};
}

// PATCH a PAUSED parent: exact ETag, no unresolved commitments, target not below
// corrected confirmed progress; the whole amendment validates before any change.
std::pair<std::uint16_t, std::string> amend_parent(CoreTransaction &txn, const ParentId &id,
                                                   const c::ParentAmendment &amendment,
                                                   const std::optional<std::string> &if_match) {
  const auto *p = txn.find_parent(id);
  if (!p)
    return {404, "UNKNOWN_PARENT"};
  if (p->lifecycle != c::ParentLifecycle::paused)
    return {409, "PARENT_NOT_PAUSED"};
  if (!if_match)
    return {412, "IF_MATCH_REQUIRED"};
  if (*if_match != p->etag)
    return {412, "ETAG_MISMATCH"};
  if (!terminal_guards(txn, *p))
    return {409, "UNRESOLVED_COMMITMENTS"};
  auto spec = p->spec;
  if (amendment.target) {
    if (amendment.target->unit != spec.exposure_basis)
      return {422, "TARGET_UNITS"};
    if (amendment.target->amount < p->confirmed)
      return {422, "TARGET_BELOW_PROGRESS"};
    spec.target = *amendment.target;
  }
  if (amendment.allowed_instruments) {
    // Only members of the originally approved equivalence class may be selected.
    for (const auto &instrument : *amendment.allowed_instruments)
      if (std::find(p->spec.allowed_instruments.begin(), p->spec.allowed_instruments.end(),
                    instrument) == p->spec.allowed_instruments.end())
        return {422, "ALLOWED_SET_EXPANSION"};
    spec.allowed_instruments = *amendment.allowed_instruments;
  }
  if (amendment.schedule)
    spec.schedule = *amendment.schedule;
  if (amendment.limits)
    spec.limits = *amendment.limits;
  if (auto violation = spec_violation(txn, spec); !violation.empty())
    return {422, violation};
  try {
    txn.finance(
        {AmendParentMapping{id, spec.target.amount, p->configuration_version + 1, spec.limits}});
  } catch (const Refusal &refusal) {
    return {422, "AMEND_REFUSED:" + refusal.code};
  }
  auto &parent = txn.parent(id);
  parent.spec = spec;
  parent.target = spec.target.amount;
  parent.deadline_ns = spec.schedule.deadline.value_ns;
  parent.start_ns = spec.schedule.start.value_ns;
  parent.end_ns = spec.schedule.end.value_ns;
  parent.bins = bins_for(txn.policy(), spec.schedule);
  parent.etag = configuration_etag_of(spec);
  ++parent.configuration_version;
  ++parent.decision_version;
  txn.arm(TimerKind::parent_deadline, id.bytes(), parent.deadline_ns);
  txn.event("parent.amended", id, std::nullopt, parent.etag);
  return {200, "AMENDED"};
}

// ------------------------------------------------------------------ control helpers
// Revoke all authority that could create a new child for the parent.
void revoke_parent_work(CoreTransaction &txn, const ParentId &id, const std::string &reason,
                        bool cancel_children) {
  const auto &p = *txn.find_parent(id);
  if (p.live_job)
    supersede_job(txn, *p.live_job, reason);
  if (const auto *current = txn.find_parent(id); current->live_grant)
    return_grant(txn, *current->live_grant, reason);
  request_fence(txn, FenceScope::parent, id, std::nullopt, reason);
  if (cancel_children)
    for (const auto &child_id : txn.find_parent(id)->children) {
      const auto *child = txn.find_child(child_id);
      if (child && child->lifecycle != c::ChildLifecycle::terminal &&
          child->send != SendState::unsent && child->send != SendState::proven_zero)
        request_cancel(txn, child_id);
    }
  ++txn.parent(id).decision_version;
}

// Fence unclaimed activations in scope. Undelivered activations never left the core,
// so withdrawing them is proof of zero bytes; delivered ones are revoked through the
// permit table at delivery of the fence effect and classified by the reactor's ACK.
void request_fence(CoreTransaction &txn, FenceScope scope, std::optional<ParentId> parent,
                   std::optional<SessionKey> session, const std::string &reason) {
  auto &state = txn.next();
  std::vector<ActivationId> undelivered, delivered;
  for (const auto &[aid, activation] : state.activations) {
    if (activation.state == ActivationState::retired ||
        activation.state == ActivationState::revoked)
      continue;
    const auto *child = txn.find_child(activation.child);
    // A proven-terminal child cannot send again; fencing it would wait for an ACK
    // about an attempt that no longer exists.
    if (!child || child->lifecycle == c::ChildLifecycle::terminal)
      continue;
    bool in_scope =
        scope == FenceScope::run || scope == FenceScope::account ||
        (scope == FenceScope::parent && parent && child->parent == *parent) ||
        (scope == FenceScope::session && session && same_session(child->session, *session));
    if (!in_scope)
      continue;
    (activation.state == ActivationState::committed ? undelivered : delivered).push_back(aid);
  }
  for (const auto &aid : undelivered) {
    auto child = state.activations.at(aid).child;
    drop_outbox_activation(state, aid);
    withdraw_child(txn, child, "FENCED_BEFORE_DELIVERY");
  }
  if (delivered.empty())
    return;
  require(state.fences.size() < 256, "FENCE_CAPACITY", "fixed fence ACK slots exhausted");
  FenceRequestV1 request;
  request.run = txn.policy().run;
  request.boot = txn.policy().boot;
  request.generation = ++state.fence_generation;
  request.scope = scope;
  request.parent = parent;
  request.session = session;
  request.affected = delivered;
  request.reason = reason;
  request.deadline_ns = exact(checked_add(txn.now(), txn.policy().fence_ack_timeout_ns));
  for (const auto &aid : delivered) {
    auto &activation = state.activations.at(aid);
    activation.state = ActivationState::revoked;
    activation.fence_generation = request.generation;
  }
  if (parent && txn.find_parent(*parent))
    txn.parent(*parent).fence_generation = request.generation;
  std::array<std::uint8_t, 16> entity{};
  for (unsigned i = 0; i < 8; ++i)
    entity[i] = static_cast<std::uint8_t>(request.generation >> (8 * i));
  txn.arm(TimerKind::fence_deadline, entity, request.deadline_ns);
  state.fences.emplace(request.generation, FenceRow{request, FenceState::requested});
  txn.effect(request);
  txn.event("dispatch.fence_requested", parent, std::nullopt, reason);
}

// One current cancel request per child; repeated intents coalesce transport work.
void request_cancel(CoreTransaction &txn, const ChildId &id) {
  const auto *existing = txn.find_child(id);
  if (!existing || existing->lifecycle == c::ChildLifecycle::terminal)
    return; // management no-op for a proven-terminal child
  if (existing->cancellation == c::Cancellation::requested ||
      existing->cancellation == c::Cancellation::pending)
    return;
  auto &child = txn.child(id);
  if (child.cancel_request)
    child.retired_requests.push_back(*child.cancel_request);
  child.cancel_request = txn.new_command();
  child.cancellation = c::Cancellation::requested;
  txn.effect(ControlIntent{ControlKind::cancel, *child.cancel_request, child.session, id, 0, 0});
  txn.event("child.cancel_requested", child.parent, id);
}

// Count the current cancel request and every retired one. request_cancel is the only
// writer of retired_requests, so the count is exact and needs no extra state.
std::size_t cancel_requests_issued(const ChildRow &child) noexcept {
  return child.retired_requests.size() + (child.cancel_request ? 1u : 0u);
}

// Lifetime re-cancel policy (see kLifetimeCancelCeiling). A child the venue reports
// natively terminal, or whose cancel is CONFIRMED, has nothing left to cancel even
// while missing economic groups keep it non-terminal: re-requesting would loop (the
// venue rejects as already terminal, the next status reply re-confirms). Otherwise the
// ceiling bounds the timer's requests in every cancellation state; REQUESTED/PENDING
// are coalesced by request_cancel anyway.
bool lifetime_may_cancel(const ChildRow &child) noexcept {
  if (child.native_terminal || child.cancellation == c::Cancellation::confirmed)
    return false;
  return cancel_requests_issued(child) < kLifetimeCancelCeiling;
}

namespace {
// Shared consequences of a newly REJECTED cancel of a live child, whichever private
// fact carried it (a Reject frame or an OrderReport cancel state): arm the child-status
// escalation so a silent venue reaches the status attempts and BLOCKED_UNKNOWN_CHILD
// instead of leaving the wave re-arming silently, and emit `child.cancel_rejected`
// (detail CANCEL_RETRY_CEILING once the lifetime timer will not retry). The parent's
// CANCEL_REJECTED blocker is derived by refresh_parent in maintain().
void note_cancel_rejected(CoreTransaction &txn, const ChildId &id) {
  const auto &child = *txn.find_child(id);
  const auto parent = child.parent;
  const bool ceiling = cancel_requests_issued(child) >= kLifetimeCancelCeiling;
  txn.arm(TimerKind::child_status, id.bytes(), txn.now() + txn.policy().status_interval_ns);
  txn.event("child.cancel_rejected", parent, id, ceiling ? "CANCEL_RETRY_CEILING" : "");
}
} // namespace

// Latch account-wide dispatch fencing; existing commitments keep being managed.
void fence_account(CoreTransaction &txn, const std::string &reason) {
  auto &state = txn.next();
  state.account_fenced = true;
  state.account_fence_reasons.insert(reason);
  std::vector<ParentId> parents;
  for (const auto &[id, row] : state.parents)
    if (row->live_grant || row->live_job)
      parents.push_back(id);
  for (const auto &id : parents) {
    const auto &p = *txn.find_parent(id);
    if (p.live_job)
      supersede_job(txn, *p.live_job, reason);
    if (const auto *current = txn.find_parent(id); current->live_grant)
      return_grant(txn, *current->live_grant, reason);
  }
  request_fence(txn, FenceScope::account, std::nullopt, std::nullopt, reason);
  txn.event("account.fenced", std::nullopt, std::nullopt, reason);
}

// ------------------------------------------------------------------ private reports
namespace {
// Freeze a session after conflicting content: quarantine and fence its new children.
void freeze_session(CoreTransaction &txn, const SessionKey &key, const std::string &code,
                    const ContentHash &hash) {
  auto &session = txn.session(key);
  if (!session.frozen) {
    session.frozen = true;
    request_fence(txn, FenceScope::session, std::nullopt, key, code);
  }
  txn.next().quarantine.push_back({txn.commit_seq(), code, hash});
  txn.kind = DecisionKind::fault;
  txn.code = code;
}
// Severity of the transaction's decision outcome so far: a FAULT (a frozen session)
// outranks a finance quarantine (EXECUTION_QUARANTINED, kind committed), which outranks
// every other outcome (T10r-2).
int outcome_severity(const CoreTransaction &txn) {
  if (txn.kind == DecisionKind::fault)
    return 2;
  return txn.code == kExecutionQuarantined ? 1 : 0;
}
// Apply one frame step of a multi-frame input (a ReplayBatch original or a buffered frame
// drained after the in-order one) so that a later, less severe frame cannot hide an
// earlier fault or quarantine. Each frame assigns kind/code as if it were alone, so a
// DUPLICATE_FENCE or NON_MATERIAL_FRAME after a quarantining group would otherwise label
// the whole commit a duplicate/no-op. Only the decision label is kept; state is unchanged.
template <class Step> void keep_severest_outcome(CoreTransaction &txn, Step &&step) {
  const auto kind = txn.kind;
  const auto code = txn.code;
  const auto before = outcome_severity(txn);
  step();
  if (outcome_severity(txn) < before) {
    txn.kind = kind;
    txn.code = code;
  }
}
// Outcome of recording one publication fence for one child.
enum class FenceRecord : std::uint8_t {
  changed = 1,   // the wave's required vector or the child's covered history grew
  unchanged = 2, // already known: a benign repeat
  late = 3       // the wave was already reconciled; classified here (event + code)
};
// Record a publication fence received for one child (on its economic group, an
// OrderReport or a standalone PublicationFence) that covers its native cumulative
// `through`: merge the cuts into the child's wave and remember the covered history, so
// the wave reconciles only once EVERY executed child's depletion is fenced (spec §5.3).
// A fence for a child of an already reconciled wave is never silently dropped: a repeat
// of an already covered history is a reported benign duplicate; anything else means the
// wave released its holds before this child's public depletion was proven, which is a
// conflicting fact and quarantines the session.
FenceRecord record_fence(CoreTransaction &txn, const SessionKey &key, const ChildId &id,
                         const wire::Fence &fence, std::int64_t through) {
  const auto *existing = txn.find_child(id);
  if (!existing)
    return FenceRecord::unchanged;
  // Copy what is needed first: staging rows below may replace the child's row.
  const auto parent = existing->parent;
  const auto wave_id = existing->wave;
  const auto historical = existing->historical;
  const auto fenced = existing->fenced_through;
  const auto *wave = txn.find_wave(wave_id);
  if (!wave)
    return FenceRecord::unchanged;
  auto cuts = cuts_of(fence);
  if (wave->state == c::WaveReconciliation::reconciled) {
    const bool covered = historical > 0 && fenced && *fenced >= historical && through <= *fenced;
    txn.event("wave.late_fence", parent, id, covered ? "DUPLICATE" : "CONFLICT");
    if (covered) {
      txn.kind = DecisionKind::duplicate;
      txn.code = "LATE_FENCE_DUPLICATE";
    } else {
      freeze_session(txn, key, "LATE_FENCE_CONFLICT", {});
    }
    return FenceRecord::late;
  }
  const auto before = wave->required_fence;
  merge_fence(txn.wave(wave_id), cuts);
  bool changed = txn.find_wave(wave_id)->required_fence != before;
  // Credit exactly what this fence covers: the caller states it (a report fence covers
  // the report's filled count, which may lag the accounted history).
  if (!fenced || *fenced < through) {
    txn.child(id).fenced_through = through;
    changed = true;
  }
  refresh_wave(txn, wave_id);
  return changed ? FenceRecord::changed : FenceRecord::unchanged;
}
// Apply a validated order report to native facts (no economic posting). A REJECTED
// cancel state ties to a cancel request only as far as the report's fields allow: one
// naming a retired cancel request is a superseded rejection (T10m-2, below).
void apply_order_report(CoreTransaction &txn, const SessionKey &key,
                        const wire::OrderReport &report) {
  auto id = from_wire<ChildId>(report.child_id);
  const auto *existing = txn.find_child(id);
  if (!existing || !same_session(existing->session, key)) {
    freeze_session(txn, key, "UNKNOWN_CHILD", {});
    return;
  }
  const auto &st = report.state;
  if (st.original != static_cast<std::uint64_t>(existing->original) || st.leaves > st.original ||
      st.filled > st.original + st.leaves) {
    auto &child = txn.child(id);
    child.integrity_fault = true;
    freeze_session(txn, key, "REPORT_IDENTITY_CONFLICT", {});
    return;
  }
  auto filled = static_cast<std::int64_t>(st.filled);
  auto known = existing->native_cumulative.value_or(0);
  if (existing->lifecycle == c::ChildLifecycle::terminal) {
    // A child certified never sent (zero bytes, withdrawn) cannot have a venue report:
    // any report naming it is a conflicting fact (spec §5.1 last row), never a no-op.
    if (existing->certainty == c::ExecutionCertainty::not_sent) {
      freeze_session(txn, key, "NOT_SENT_CHILD_REPORTED", {});
      return;
    }
    const auto accounted = std::max(known, existing->historical);
    const bool terminal_report =
        st.lifecycle == static_cast<std::uint8_t>(wire::GatewayLifecycleCode::terminal_value);
    // Terminal children never regress; incompatible new history is quarantined. A
    // terminal report is the definitive final cumulative, so one stating less than the
    // accounted history is also incompatible (late groups only ever fill up to it).
    if (filled > accounted || (terminal_report && filled < accounted)) {
      freeze_session(txn, key, "TERMINAL_HISTORY_CONFLICT", {});
      return;
    }
    // A child proven terminal by a complete fill (its economic group reached leaves 0)
    // still receives its definitive terminal OrderReport. That report is a new,
    // compatible fact, not an old one: it carries the native terminal reason and, when
    // the venue attaches it, a publication fence. Record the fence; never change
    // lifecycle or quantities. A repeat (a later status response restating the same
    // terminal state) that changes nothing is a benign duplicate.
    if (terminal_report) {
      const auto parent = existing->parent;
      bool changed = !existing->terminal_reported;
      if (changed)
        txn.child(id).terminal_reported = true;
      if (report.publication_fence) {
        const auto recorded = record_fence(txn, key, id, *report.publication_fence, filled);
        if (recorded == FenceRecord::late)
          return; // classified by record_fence
        changed = changed || recorded == FenceRecord::changed;
      }
      if (!changed) {
        txn.kind = DecisionKind::duplicate;
        txn.code = "DUPLICATE_TERMINAL_REPORT";
        return;
      }
      txn.code = "TERMINAL_REPORT_CONFIRMED";
      txn.event("child.report", parent, id, "TERMINAL_CONFIRMED");
      return;
    }
    // An older acknowledgement/working report (or a lower cumulative) after terminal
    // proof: verified no-op (core-oms §5.1 TERMINAL / old ack row).
    txn.kind = DecisionKind::duplicate;
    txn.code = "STALE_REPORT";
    return;
  }
  // T10n-5: a child the venue already reported natively terminal (terminal report, or a
  // complete-fill group) but still non-TERMINAL because a group of that history is
  // missing has a fixed final cumulative `known`. A later report stating more, or a
  // later terminal report stating less, contradicts the venue's own terminal fact
  // (core-oms §5.1 "conflicting counter": no speculative mutation, quarantine). Checked
  // before any mutation; integrity_fault keeps the commitment and holds (refresh_child
  // treats the child as UNKNOWN), like REPORT_IDENTITY_CONFLICT above.
  if (existing->native_terminal) {
    const bool terminal_report =
        st.lifecycle == static_cast<std::uint8_t>(wire::GatewayLifecycleCode::terminal_value);
    if (filled > known || (terminal_report && filled < known)) {
      txn.child(id).integrity_fault = true;
      freeze_session(txn, key, "NATIVE_TERMINAL_HISTORY_CONFLICT", {});
      return;
    }
  }
  auto &child = txn.child(id);
  // Native cumulative is corroboration; a lower count is an old report, not a reversal.
  child.native_cumulative = std::max(known, filled);
  child.last_private_ns = txn.now();
  // Once status attempts are exhausted the child_status timer stops re-arming (the
  // firing that used the last attempt re-arms once more; the next one does not), so
  // after this report clears BLOCKED_UNKNOWN_CHILD nothing may be armed. Restart the
  // escalation chain so a later silence, such as a lost status reply after a cancel
  // reject, is detected again. A terminal result below disarms it in refresh_child.
  const bool status_exhausted = child.status_attempts >= txn.policy().status_attempts;
  child.status_attempts = 0;
  if (status_exhausted)
    txn.arm(TimerKind::child_status, id.bytes(), txn.now() + txn.policy().status_after_ns);
  if (child.send == SendState::unsent || child.send == SendState::possibly_started)
    child.send = SendState::frame_submitted; // an authoritative report proves the order arrived
  retire_activation(txn, child.activation);
  auto lifecycle = static_cast<wire::GatewayLifecycleCode>(st.lifecycle);
  if (lifecycle == wire::GatewayLifecycleCode::accepted_value ||
      lifecycle == wire::GatewayLifecycleCode::working_value) {
    child.accepted_seen = true;
    child.lifecycle = c::ChildLifecycle::working;
  } else if (lifecycle == wire::GatewayLifecycleCode::terminal_value) {
    child.native_terminal = true;
    child.accepted_seen = true;
    child.terminal_reported = true;
  }
  auto cancel = static_cast<wire::CancellationCode>(st.cancel_state);
  const auto prior_cancellation = child.cancellation;
  // Request tie of a report-carried REJECTED (T10m-2). The report names the command that
  // elicited it (originating_request), not the cancel its cancel state describes. When
  // that command is one of this child's RETIRED cancel requests, the rejection provably
  // belongs to a superseded cancel: request_cancel issues a new cancel only once the
  // previous one is resolved, so a late report for it must not reject the current
  // outstanding cancel (or overwrite a CONFIRMED one). The current cancellation is left
  // unchanged (no release, no escalation change). A report naming the current cancel,
  // a status/new-order request, an unretained id or nothing is order-level state that
  // cannot be tied more exactly and keeps the rule below (see INTEGRATION.md T10m-2).
  const bool superseded_reject =
      cancel == wire::CancellationCode::rejected_value && report.originating_request &&
      std::find(child.retired_requests.begin(), child.retired_requests.end(),
                from_wire<CommandId>(*report.originating_request)) != child.retired_requests.end();
  if (cancel == wire::CancellationCode::confirmed_value && child.native_terminal)
    child.cancellation = c::Cancellation::confirmed;
  else if (cancel == wire::CancellationCode::rejected_value && !superseded_reject)
    child.cancellation = c::Cancellation::rejected;
  else if (cancel == wire::CancellationCode::pending_value &&
           child.cancellation == c::Cancellation::requested)
    child.cancellation = c::Cancellation::pending;
  // The report itself rejected an outstanding cancel (no Reject frame).
  const bool newly_rejected = child.cancellation == c::Cancellation::rejected &&
                              (prior_cancellation == c::Cancellation::requested ||
                               prior_cancellation == c::Cancellation::pending);
  const auto parent = child.parent;
  if (report.publication_fence)
    (void)record_fence(txn, key, id, *report.publication_fence, filled);
  txn.event("child.report", parent, id, superseded_reject ? "CANCEL_REJECT_SUPERSEDED" : "");
  refresh_child(txn, id);
  // Same escalation and event as a Reject frame for a child still live after the
  // report. No extra status query: this report is the authoritative status.
  if (newly_rejected && txn.find_child(id)->lifecycle != c::ChildLifecycle::terminal)
    note_cancel_rejected(txn, id);
}
// Assemble one execution fragment; returns a complete verified group when available.
std::optional<std::pair<wire::EconomicGroup, ContentHash>>
assemble_fragment(CoreTransaction &txn, const SessionKey &key, const wire::ExecutionFragment &f) {
  auto execution = from_wire<ExecutionId>(f.execution_id);
  auto child = from_wire<ChildId>(f.child_id);
  require(f.fragment_count >= 1 && f.fragment_count <= 64 && f.fragment_index < f.fragment_count,
          "FRAGMENT_BOUNDS", "fragment count/index outside admitted bounds");
  auto &fragments = txn.next().fragments;
  auto it = fragments.find(execution);
  if (it == fragments.end()) {
    require(fragments.size() < 256, "FRAGMENT_CAPACITY", "pending economic groups exhausted");
    FragmentState state{child, f.group_version, ContentHash{f.group_hash},
                        std::vector<std::optional<wire::Bytes>>(f.fragment_count), 0};
    it = fragments.emplace(execution, std::move(state)).first;
  }
  auto &state = it->second;
  // Duplicate fragments must agree on count/index/hash/child/version and bytes.
  if (state.child != child || state.version != f.group_version ||
      state.whole.bytes != f.group_hash || state.parts.size() != f.fragment_count) {
    freeze_session(txn, key, "FRAGMENT_CONFLICT", ContentHash{f.group_hash});
    return std::nullopt;
  }
  auto &slot = state.parts[f.fragment_index];
  if (slot) {
    if (*slot != f.fragment.value)
      freeze_session(txn, key, "FRAGMENT_CONFLICT", ContentHash{f.group_hash});
    return std::nullopt;
  }
  state.bytes += f.fragment.value.size();
  require(state.bytes <= (1u << 20), "GROUP_BYTES", "economic group exceeds 1 MiB");
  slot = f.fragment.value;
  for (const auto &part : state.parts)
    if (!part)
      return std::nullopt;
  wire::Bytes whole;
  for (const auto &part : state.parts)
    whole.insert(whole.end(), part->begin(), part->end());
  auto computed = hash_bytes(whole);
  if (computed.bytes != f.group_hash) {
    freeze_session(txn, key, "GROUP_HASH_MISMATCH", computed);
    fragments.erase(it);
    return std::nullopt;
  }
  auto decoded = wire::decode_group(whole);
  if (!decoded || decoded.consumed != whole.size()) {
    freeze_session(txn, key, "GROUP_DECODE", computed);
    fragments.erase(it);
    return std::nullopt;
  }
  fragments.erase(it);
  return std::pair{std::move(*decoded.frame), computed};
}
// Post one complete economic group through finance and update native/economic state.
// A group beyond the final cumulative of a TERMINAL or natively terminal child is still
// posted, then fails closed (T10c-5, T10n-5).
void apply_group(CoreTransaction &txn, const SessionKey &key, const wire::EconomicGroup &group,
                 const ContentHash &content) {
  auto id = from_wire<ChildId>(group.child_id);
  const auto *existing = txn.find_child(id);
  if (!existing || !same_session(existing->session, key) ||
      from_wire<InstrumentId>(group.instrument_id) != existing->instrument) {
    freeze_session(txn, key, "GROUP_OWNER_MISMATCH", content);
    return;
  }
  // A terminal child's execution is bounded by what was known when it became terminal
  // (its reported cumulative or posted history); a group that raises the history or
  // the native cumulative above that bound contradicts the terminal facts (§5.1). It is
  // still posted (a valid financial fact is never dropped), then handled below. The
  // same bound applies once the venue reported the child natively terminal while a
  // group of that history is still missing (T10n-5): only groups within the reported
  // final cumulative belong to it (§5.1 "late economic group belonging to the terminal
  // cumulative history").
  const bool was_terminal = existing->lifecycle == c::ChildLifecycle::terminal;
  const bool was_native_terminal = !was_terminal && existing->native_terminal;
  const auto terminal_accounted =
      std::max(existing->native_cumulative.value_or(0), existing->historical);
  // Finance posts once by execution identity/version/content and classifies
  // replacement-first groups; a refusal propagates and aborts the whole transaction.
  const auto &delta = txn.finance({ApplyOriginalGroup{id, group, content, existing->wallet}});
  if (delta.duplicate) {
    txn.kind = DecisionKind::duplicate;
    txn.code = "DUPLICATE_EXECUTION";
    return;
  }
  apply_delta(txn, delta);
  if (delta.quarantined) {
    for (const auto &status : delta.corrections)
      correction_fence(txn, status.parent);
    // Finance decides whether a quarantine also fences the account; honor it here too.
    if (delta.account_fence)
      fence_account(txn, "FINANCE_ACCOUNT_FENCE");
    // The event names finance's reason (e.g. EXECUTION_HISTORY_GAP), or the fixed
    // fallback when the port named none. The decision still commits (the fences and
    // finance's retained quarantine are committed state), under its own code, so a
    // quarantining group is never exported as an ordinary OK decision.
    txn.event("execution.quarantined", existing->parent, id,
              delta.quarantine_code.empty() ? std::string(kFinanceQuarantineFallback)
                                            : delta.quarantine_code);
    // Committed explicitly: an earlier frame of the same transaction (e.g. an in-order
    // duplicate fence before this drained group) may have left kind duplicate/noop.
    txn.kind = DecisionKind::committed;
    txn.code = kExecutionQuarantined;
    return;
  }
  auto &child = txn.child(id);
  const auto cumulative = static_cast<std::int64_t>(group.cumulative_target_quantity);
  child.native_cumulative = std::max(child.native_cumulative.value_or(0), cumulative);
  if (group.target_leaves == 0 &&
      group.cumulative_target_quantity >= static_cast<std::uint64_t>(child.original))
    child.native_terminal = true; // a fully filled order cannot fill further
  if (child.lifecycle != c::ChildLifecycle::terminal)
    child.lifecycle = c::ChildLifecycle::working; // a fill can establish working before an ack
  child.accepted_seen = true;
  if (child.send == SendState::unsent || child.send == SendState::possibly_started)
    child.send = SendState::frame_submitted;
  retire_activation(txn, child.activation);
  child.last_private_ns = txn.now();
  txn.wave(child.wave).any_execution = true;
  if ((was_terminal || was_native_terminal) &&
      std::max(child.historical, cumulative) > terminal_accounted) {
    // Execution beyond a terminal child's known cumulative: its wave may already have
    // released source holds and locks, and nothing held this depletion. Fail closed:
    // record a deficit, fence the account and quarantine the session (§5.1 conflicting
    // counter; §5.3 unknown native source). The group's fence is not credited: it
    // cannot prove a depletion the core never held. Restating groups (cumulative and
    // history within the terminal bound) are unaffected.
    // A natively terminal (not yet TERMINAL) child still holds its commitment and its
    // wave cannot have reconciled; integrity_fault keeps it so (refresh_child below
    // treats the child as UNKNOWN instead of completing terminal proof and releasing).
    const auto parent_id = child.parent;
    const auto *wave = txn.find_wave(child.wave);
    if (was_native_terminal)
      child.integrity_fault = true;
    txn.event("wave.late_execution", parent_id, id,
              was_native_terminal                                        ? "AFTER_NATIVE_TERMINAL"
              : wave && wave->state == c::WaveReconciliation::reconciled ? "AFTER_RECONCILED"
                                                                         : "AFTER_TERMINAL");
    txn.parent(parent_id).deficit = true;
    fence_account(txn, "TERMINAL_HISTORY_EXCEEDED");
    freeze_session(txn, key,
                   was_native_terminal ? "LATE_GROUP_AFTER_NATIVE_TERMINAL"
                                       : "LATE_GROUP_AFTER_TERMINAL",
                   content);
  } else if (group.public_fence) {
    // A fence on the group covers this child's native cumulative through this group.
    (void)record_fence(txn, key, id, *group.public_fence, std::max(child.historical, cumulative));
  }
  // External evidence above authority is preserved as a deficit and stops dispatch.
  if (child.historical > child.original) {
    txn.parent(child.parent).deficit = true;
    fence_account(txn, "EXTERNAL_OVERFILL");
  }
  for (const auto &deficit : delta.deficits) {
    txn.parent(child.parent).deficit = true;
    fence_account(txn, deficit);
  }
  if (delta.account_fence)
    fence_account(txn, "FINANCE_ACCOUNT_FENCE");
  txn.event("child.fill", child.parent, id, std::to_string(group.target_quantity));
  refresh_child(txn, id);
  refresh_parent(txn, existing->parent);
}
// Apply a correction association through finance (ECONOMIC_REVERSAL_PAUSE_V1).
void apply_correction(CoreTransaction &txn, const SessionKey &key,
                      const wire::Correction &correction) {
  auto id = from_wire<ChildId>(correction.child_id);
  const auto *existing = txn.find_child(id);
  if (!existing || !same_session(existing->session, key)) {
    freeze_session(txn, key, "CORRECTION_OWNER_MISMATCH", {});
    return;
  }
  const auto &delta = txn.finance({ApplyCorrection{id, correction, existing->wallet}});
  if (delta.duplicate) {
    txn.kind = DecisionKind::duplicate;
    txn.code = "DUPLICATE_CORRECTION";
    return;
  }
  apply_delta(txn, delta);
  for (const auto &status : delta.corrections)
    correction_fence(txn, status.parent);
  for (const auto &deficit : delta.deficits)
    fence_account(txn, deficit);
  if (delta.account_fence)
    fence_account(txn, "FINANCE_ACCOUNT_FENCE");
  txn.event("execution.correction", existing->parent, id);
  refresh_child(txn, id);
  refresh_parent(txn, existing->parent);
}
// A new-order reject terminalizes only when tied to the child's request with no prior
// accepted execution; a cancel reject never terminalizes a live order.
void apply_reject(CoreTransaction &txn, const SessionKey &key, const wire::Reject &reject) {
  if (!reject.child_id) {
    txn.kind = DecisionKind::noop;
    txn.code = "UNSCOPED_REJECT";
    return;
  }
  auto id = from_wire<ChildId>(*reject.child_id);
  const auto *existing = txn.find_child(id);
  if (!existing || !same_session(existing->session, key)) {
    freeze_session(txn, key, "UNKNOWN_CHILD", {});
    return;
  }
  std::optional<CommandId> request;
  if (reject.request_id)
    request = from_wire<CommandId>(*reject.request_id);
  if (request && *request == existing->new_order_request) {
    if (existing->historical != 0 || existing->native_cumulative.value_or(0) != 0 ||
        existing->lifecycle == c::ChildLifecycle::terminal) {
      freeze_session(txn, key, "REJECT_CONTRADICTS_FILLS", {});
      return;
    }
    auto &child = txn.child(id);
    child.native_terminal = true;
    child.native_cumulative = 0;
    child.accepted_seen = false;
    child.send = SendState::frame_submitted;
    retire_activation(txn, child.activation);
    child.terminal_reason = "REJECTED:" + std::to_string(reject.reason);
    txn.event("child.rejected", child.parent, id, reject.detail.value);
    refresh_child(txn, id);
    return;
  }
  if (request && existing->cancel_request && *request == *existing->cancel_request) {
    // A reject of the cancel of a child already proven terminal is a too-late result
    // (core-oms §5.2): the terminal facts stand, so nothing is changed, queried or armed.
    // No status query is needed (T10m-3): lifecycle TERMINAL already requires every unit
    // of the venue's native cumulative to have a validated economic group (refresh_child)
    // or a certified never-sent withdrawal (withdraw_child), so no fill can be missing,
    // and a status reply cannot supply one anyway (a status with no new execution posts
    // nothing, core-oms §8.2). A fence still missing for such a child is owned by the
    // wave-lifetime backstop (BLOCKED FENCE_MISSING, holds kept), not by this incidental
    // reject. A child that is natively terminal but still missing a group is not
    // TERMINAL: it takes the branch below and does get the status query.
    if (existing->lifecycle == c::ChildLifecycle::terminal) {
      txn.kind = DecisionKind::noop;
      txn.code = "CANCEL_REJECT_AFTER_TERMINAL";
      return;
    }
    // A cancel reject is not a new-order reject: the child may remain live/UNKNOWN, so
    // query its status and keep every hold (core-oms §5.2).
    auto &child = txn.child(id);
    child.cancellation = c::Cancellation::rejected;
    child.status_request = txn.new_command();
    txn.effect(ControlIntent{ControlKind::status, *child.status_request, child.session, id, 0, 0});
    note_cancel_rejected(txn, id);
    return;
  }
  txn.kind = DecisionKind::noop;
  txn.code = "UNMATCHED_REJECT";
}
// Synthesize a frame from an embedded original report so the reviewed decoder parses
// its body under the same material v1 rules (header: len, version, type, run, epoch,
// original sequence, endpoint).
std::optional<wire::GatewayFrame> original_frame(const wire::GatewayFrame &outer,
                                                 const wire::OriginalReport &original) {
  wire::Bytes bytes;
  auto put = [&](std::uint64_t value, unsigned width) {
    for (unsigned i = 0; i < width; ++i)
      bytes.push_back(static_cast<std::uint8_t>(value >> (8 * i)));
  };
  put(44 + original.body.value.size(), 4);
  put(1, 2);
  put(original.type, 2);
  bytes.insert(bytes.end(), outer.run_id.begin(), outer.run_id.end());
  put(outer.session_epoch, 8);
  put(original.wire_sequence, 8);
  put(outer.endpoint_id, 4);
  bytes.insert(bytes.end(), original.body.value.begin(), original.body.value.end());
  auto decoded = wire::decode_gateway(bytes);
  if (!decoded || decoded.consumed != bytes.size())
    return std::nullopt;
  return std::move(*decoded.frame);
}
// Dispatch one decoded payload in original report order.
void apply_payload(CoreTransaction &txn, const SessionKey &key, const wire::GatewayFrame &frame);
// Apply one in-order frame (original report numbering) for a session.
void apply_frame(CoreTransaction &txn, const SessionKey &key, std::uint64_t seq,
                 const wire::Bytes &bytes) {
  auto decoded = wire::decode_gateway(bytes);
  if (!decoded || decoded.consumed != bytes.size()) {
    freeze_session(txn, key, "FRAME_DECODE", hash_bytes(bytes));
    return;
  }
  const auto &frame = *decoded.frame;
  if (frame.run_id != txn.policy().run.bytes() || frame.session_epoch != key.epoch.value() ||
      frame.wire_sequence != seq) {
    freeze_session(txn, key, "FRAME_SCOPE", hash_bytes(bytes));
    return;
  }
  apply_payload(txn, key, frame);
}
// Route a payload; heartbeats/acks carry no OMS state.
void apply_payload(CoreTransaction &txn, const SessionKey &key, const wire::GatewayFrame &frame) {
  std::visit(
      [&](const auto &payload) {
        using T = std::decay_t<decltype(payload)>;
        if constexpr (std::is_same_v<T, wire::OrderReport>)
          apply_order_report(txn, key, payload);
        else if constexpr (std::is_same_v<T, wire::ExecutionFragment>) {
          if (auto group = assemble_fragment(txn, key, payload))
            apply_group(txn, key, group->first, group->second);
        } else if constexpr (std::is_same_v<T, wire::Correction>)
          apply_correction(txn, key, payload);
        else if constexpr (std::is_same_v<T, wire::Reject>)
          apply_reject(txn, key, payload);
        else if constexpr (std::is_same_v<T, wire::PublicationFence>) {
          // A standalone fence follows the child's trades (the venue sends one per
          // traded order once terminal), so it covers its whole known cumulative.
          auto id = from_wire<ChildId>(payload.child_id);
          const auto *child = txn.find_child(id);
          if (!child || !same_session(child->session, key)) {
            txn.kind = DecisionKind::noop;
            txn.code = "FENCE_UNKNOWN_CHILD";
          } else if (const auto through =
                         std::max(child->historical, child->native_cumulative.value_or(0));
                     record_fence(txn, key, id, payload.fence, through) == FenceRecord::unchanged) {
            txn.kind = DecisionKind::duplicate;
            txn.code = "DUPLICATE_FENCE";
          }
        } else if constexpr (std::is_same_v<T, wire::RecoveryRequired>) {
          // Replay retention miss: snapshot reconciliation is required, never a skip.
          auto &session = txn.session(key);
          session.gap = true;
          auto request = txn.new_command();
          txn.effect(ControlIntent{ControlKind::account_recovery, request, key, std::nullopt,
                                   session.applied + 1, 0});
          fence_account(txn, "PRIVATE_REPLAY_RETENTION_MISS");
        } else {
          txn.kind = DecisionKind::noop;
          txn.code = "NON_MATERIAL_FRAME";
        }
      },
      frame.payload);
}
// Emit the owed resume control once the applied cursor covers the gateway's
// reconciliation cut with nothing pending: no gap, no buffered window, not frozen.
// The control is the core's acknowledgement of complete reconciliation (gateway
// RECONCILING -> READY_NEW); it is emitted at most once per ready fact.
void maybe_resume(CoreTransaction &txn, const SessionKey &key) {
  const auto *s = txn.find_session(key);
  if (!s || !s->resume_owed || !s->ready || s->frozen || s->gap || !s->window.empty() ||
      s->applied < s->resume_through)
    return;
  auto &session = txn.session(key);
  session.resume_owed = false;
  txn.effect(ControlIntent{ControlKind::resume, txn.new_command(), key, std::nullopt,
                           session.applied, session.applied});
  txn.event("session.resume_authorized", std::nullopt, std::nullopt,
            std::to_string(key.session.value()));
}
// Request missing original reports and arm the bounded missing-range timer.
void request_replay(CoreTransaction &txn, const SessionKey &key, std::uint64_t first,
                    std::uint64_t last) {
  auto &session = txn.session(key);
  session.gap = true;
  session.gap_first = first;
  session.gap_last = last;
  session.replay_request = txn.new_command();
  txn.effect(ControlIntent{ControlKind::replay, *session.replay_request, key, std::nullopt, first,
                           std::min(last, first + txn.policy().replay_batch_reports - 1)});
  std::array<std::uint8_t, 16> entity{};
  for (unsigned i = 0; i < 4; ++i)
    entity[i] = static_cast<std::uint8_t>(key.session.value() >> (8 * i));
  for (unsigned i = 0; i < 4; ++i)
    entity[4 + i] = static_cast<std::uint8_t>(key.endpoint.value() >> (8 * i));
  for (unsigned i = 0; i < 8; ++i)
    entity[8 + i] = static_cast<std::uint8_t>(key.epoch.value() >> (8 * i));
  txn.arm(TimerKind::missing_range, entity, txn.now() + txn.policy().missing_range_timeout_ns);
}
} // namespace

// Sequence a frame by original report number: duplicates are observations, gaps are
// buffered within the bounded window and fence new children on that session.
void apply_gateway_input(CoreTransaction &txn, const GatewayInputV1 &input) {
  const auto &key = input.session;
  bool routed = std::any_of(txn.policy().routes.begin(), txn.policy().routes.end(),
                            [&](const InstrumentRoute &r) { return same_session(r.session, key); });
  require(routed && input.report_seq != 0, "UNKNOWN_SESSION", "frame for an unbound session");
  auto computed = hash_bytes(input.frame);
  const auto *existing = txn.find_session(key);
  if (existing && existing->frozen) {
    txn.next().quarantine.push_back({txn.commit_seq(), "SESSION_FROZEN", computed});
    txn.kind = DecisionKind::noop;
    txn.code = "SESSION_FROZEN";
    return;
  }
  if (computed != input.frame_hash) {
    freeze_session(txn, key, "FRAME_HASH_MISMATCH", computed);
    return;
  }
  auto decoded = wire::decode_gateway(input.frame);
  // A ReplayBatch is expanded by its original numbers; its outer sequence never turns
  // old fills into new activity.
  if (decoded && std::holds_alternative<wire::ReplayBatch>(decoded.frame->payload)) {
    const auto &batch = std::get<wire::ReplayBatch>(decoded.frame->payload);
    for (const auto &original : batch.records.value) {
      auto frame = original_frame(*decoded.frame, original);
      if (!frame) {
        freeze_session(txn, key, "REPLAY_ORIGINAL_DECODE", computed);
        return;
      }
      auto bytes = wire::encode(*frame);
      require(bool(bytes), "REPLAY_ORIGINAL_ENCODE");
      // Embedded originals carry no coverage proof: the strict consecutive rule applies.
      GatewayInputV1 expanded{key,           input.incarnation,         original.wire_sequence,
                              bytes.value(), hash_bytes(bytes.value()), std::nullopt};
      keep_severest_outcome(txn, [&] { apply_gateway_input(txn, expanded); });
      if (txn.find_session(key)->frozen)
        return;
    }
    return;
  }
  // The position this frame may follow: the gateway's coverage proof, or (no proof)
  // strictly the previous number. A proof must name an earlier position.
  const auto previous = input.previous_report_seq.value_or(input.report_seq - 1);
  if (previous >= input.report_seq) {
    freeze_session(txn, key, "COVERAGE_PROOF_INVALID", computed);
    return;
  }
  auto &session = txn.session(key);
  if (input.report_seq <= session.applied) {
    auto seen = session.applied_hashes.find(input.report_seq);
    if (seen != session.applied_hashes.end() && seen->second != computed) {
      freeze_session(txn, key, "CONFLICTING_DUPLICATE_REPORT", computed);
      return;
    }
    txn.kind = DecisionKind::duplicate;
    txn.code = "DUPLICATE_REPORT";
    return;
  }
  // The proof says (previous, report_seq) holds no material report, yet the core applied
  // one there: the two sides disagree about history. Never guess which is right.
  if (previous < session.applied) {
    freeze_session(txn, key, "COVERAGE_CONTRADICTION", computed);
    return;
  }
  if (previous > session.applied) {
    // Coverage between the applied cursor and `previous` is not established: buffer
    // (bounded), fence new children on the session and request the missing interval.
    auto buffered = session.window.find(input.report_seq);
    if (buffered != session.window.end()) {
      if (buffered->second.hash != computed)
        freeze_session(txn, key, "CONFLICTING_DUPLICATE_REPORT", computed);
      else {
        txn.kind = DecisionKind::duplicate;
        txn.code = "DUPLICATE_BUFFERED_REPORT";
      }
      return;
    }
    if (session.window.size() >= txn.policy().report_window_frames ||
        session.window_bytes + input.frame.size() > txn.policy().report_window_bytes) {
      freeze_session(txn, key, "REPORT_WINDOW_EXHAUSTED", computed);
      fence_account(txn, "REPORT_WINDOW_EXHAUSTED");
      return;
    }
    session.window.emplace(input.report_seq, PendingReport{computed, input.frame, previous});
    session.window_bytes += input.frame.size();
    if (!session.gap) {
      request_fence(txn, FenceScope::session, std::nullopt, key, "REPORT_GAP");
      request_replay(txn, key, session.applied + 1, input.report_seq - 1);
    }
    txn.code = "BUFFERED";
    return;
  }
  // In order (previous == applied): apply, then drain buffered frames whose proof now
  // chains from the advanced cursor. Inside a ReplayBatch this frame may follow others.
  keep_severest_outcome(txn, [&] { apply_frame(txn, key, input.report_seq, input.frame); });
  if (txn.find_session(key)->frozen)
    return;
  {
    auto &s = txn.session(key);
    s.applied = input.report_seq;
    s.applied_hashes.emplace(input.report_seq, computed);
    s.failed_report.reset();
  }
  while (true) {
    const auto *s = txn.find_session(key);
    // Buffered frames are keyed by report_seq; the lowest one is the only candidate
    // successor because proofs are strictly increasing along the chain.
    auto next = s->window.begin();
    if (next == s->window.end() || next->second.previous > s->applied)
      break;
    if (next->second.previous < s->applied) {
      freeze_session(txn, key, "COVERAGE_CONTRADICTION", next->second.hash);
      return;
    }
    auto pending = next->second;
    auto seq = next->first;
    {
      auto &m = txn.session(key);
      m.window.erase(seq);
      m.window_bytes -= pending.frame.size();
    }
    keep_severest_outcome(txn, [&] { apply_frame(txn, key, seq, pending.frame); });
    if (txn.find_session(key)->frozen)
      return;
    auto &m = txn.session(key);
    m.applied = seq;
    m.applied_hashes.emplace(seq, pending.hash);
  }
  const auto *s = txn.find_session(key);
  if (s->gap && s->window.empty() && s->applied >= s->gap_last) {
    auto &m = txn.session(key);
    m.gap = false;
    m.replay_attempts = 0;
  }
  maybe_resume(txn, key);
}

// Interpret one observed transport outcome; only proof of zero bytes releases risk.
void apply_transport(CoreTransaction &txn, const TransportObserved &observed) {
  auto found = txn.next().activations.find(observed.activation);
  require(found != txn.next().activations.end() && found->second.child == observed.attempt.child,
          "UNKNOWN_ACTIVATION", "transport outcome for an unknown activation");
  auto checked = c::validate(observed.outcome, observed.attempt);
  require(bool(checked), "TRANSPORT_OUTCOME_INVALID", "outcome inconsistent with attempt range");
  auto id = observed.attempt.child;
  const auto &child = *txn.find_child(id);
  using K = c::TransportOutcomeKind;
  // Revisioned outcomes apply in increasing order; an equal or older revision (a late
  // provisional after the final, or a duplicate) is journaled but changes nothing.
  if (observed.outcome_revision != 0) {
    if (observed.outcome_revision <= child.transport_revision) {
      txn.kind = DecisionKind::noop;
      txn.code = "STALE_TRANSPORT_REVISION";
      return;
    }
    txn.child(id).transport_revision = observed.outcome_revision;
  }
  auto kind = observed.outcome.kind;
  // A provisional outcome is never zero-byte proof: treat it as possibly sent.
  if (observed.provisional && (kind == K::rejected_before_send || kind == K::zero_bytes_sent))
    kind = K::transport_failed_unknown;
  // Final possibly-sent facts latch finance's send uncertainty in the same commit, so
  // finance can refuse a later never-sent withdrawal independently of the core.
  if (!observed.provisional && kind != K::rejected_before_send && kind != K::zero_bytes_sent &&
      child.lifecycle != c::ChildLifecycle::terminal &&
      txn.finance({ApplyTransport{id, observed.attempt.id, kind}}).account_fence)
    fence_account(txn, "FINANCE_ACCOUNT_FENCE");
  switch (kind) {
  case K::rejected_before_send:
  case K::zero_bytes_sent:
    // Certified no start under the permit and no earlier possible attempt: the single
    // attempt of this activation sent nothing, so its commitment may be released.
    if (child.lifecycle == c::ChildLifecycle::terminal) {
      txn.kind = DecisionKind::noop;
      txn.code = "ALREADY_RESOLVED";
      return;
    }
    if (child.send == SendState::frame_submitted || child.accepted_seen || child.historical > 0) {
      freeze_session(txn, child.session, "TRANSPORT_CONTRADICTS_REPORTS", {});
      return;
    }
    withdraw_child(txn, id,
                   kind == K::rejected_before_send ? "REJECTED_BEFORE_SEND" : "ZERO_BYTES_SENT",
                   observed.attempt.id, kind);
    break;
  case K::partial_possibly_sent:
  case K::transport_failed_unknown: {
    auto &mutable_child = txn.child(id);
    if (mutable_child.send != SendState::frame_submitted)
      mutable_child.send = SendState::possibly_started;
    if (mutable_child.lifecycle == c::ChildLifecycle::authorized ||
        mutable_child.lifecycle == c::ChildLifecycle::queued)
      mutable_child.lifecycle = c::ChildLifecycle::submitted;
    if (mutable_child.lifecycle != c::ChildLifecycle::terminal)
      mutable_child.certainty = c::ExecutionCertainty::unknown;
    txn.event("child.transport_unknown", mutable_child.parent, id, observed.outcome.reason);
    refresh_child(txn, id);
    break;
  }
  case K::frame_submitted: {
    auto &mutable_child = txn.child(id);
    mutable_child.send = SendState::frame_submitted;
    if (mutable_child.lifecycle == c::ChildLifecycle::authorized ||
        mutable_child.lifecycle == c::ChildLifecycle::queued)
      mutable_child.lifecycle = c::ChildLifecycle::submitted;
    // A complete local write is not execution acknowledgement: stays UNKNOWN.
    if (mutable_child.lifecycle == c::ChildLifecycle::submitted)
      mutable_child.certainty = c::ExecutionCertainty::unknown;
    txn.arm(TimerKind::child_status, id.bytes(), txn.now() + txn.policy().status_after_ns);
    refresh_child(txn, id);
    break;
  }
  }
}

// Commit an exact fence ACK covering every affected activation of its generation.
void apply_fence_ack(CoreTransaction &txn, const FenceAckV1 &ack) {
  auto &state = txn.next();
  auto found = state.fences.find(ack.base.generation);
  if (found == state.fences.end() || ack.base.run != txn.policy().run ||
      ack.base.boot != txn.policy().boot) {
    txn.kind = DecisionKind::noop;
    txn.code = "STALE_FENCE_ACK"; // journaled, but cannot clear any fence
    return;
  }
  if (found->second.state == FenceState::acknowledged) {
    txn.kind = DecisionKind::duplicate;
    txn.code = "DUPLICATE_FENCE_ACK";
    return;
  }
  auto request = found->second.request;
  std::map<ActivationId, SendDisposition> dispositions;
  for (const auto &d : ack.dispositions)
    dispositions[d.activation] = d.disposition;
  for (const auto &aid : request.affected)
    if (!dispositions.contains(aid)) {
      txn.kind = DecisionKind::noop;
      txn.code = "INCOMPLETE_FENCE_ACK"; // missing ACK never means fenced
      return;
    }
  found->second.state = FenceState::acknowledged;
  std::array<std::uint8_t, 16> entity{};
  for (unsigned i = 0; i < 8; ++i)
    entity[i] = static_cast<std::uint8_t>(request.generation >> (8 * i));
  txn.disarm(TimerKind::fence_deadline, entity);
  std::set<ParentId> parents;
  for (const auto &aid : request.affected) {
    auto &activation = state.activations.at(aid);
    auto child_id = activation.child;
    const auto &child = *txn.find_child(child_id);
    parents.insert(child.parent);
    auto disposition = dispositions.at(aid);
    activation.state = ActivationState::retired;
    if (disposition == SendDisposition::revoked_unclaimed ||
        disposition == SendDisposition::zero_bytes) {
      if (child.lifecycle != c::ChildLifecycle::terminal &&
          child.send != SendState::frame_submitted && !child.accepted_seen && child.historical == 0)
        withdraw_child(txn, child_id, "FENCE_ACK_ZERO_BYTES");
      continue;
    }
    // Claimed attempts are possibly started even if their callback reported nothing.
    auto &mutable_child = txn.child(child_id);
    if (disposition == SendDisposition::full)
      mutable_child.send = SendState::frame_submitted;
    else if (mutable_child.send != SendState::frame_submitted)
      mutable_child.send = SendState::possibly_started;
    if (mutable_child.lifecycle == c::ChildLifecycle::authorized ||
        mutable_child.lifecycle == c::ChildLifecycle::queued)
      mutable_child.lifecycle = c::ChildLifecycle::submitted;
    if (mutable_child.lifecycle != c::ChildLifecycle::terminal)
      mutable_child.certainty = c::ExecutionCertainty::unknown;
    const auto &parent = *txn.find_parent(mutable_child.parent);
    if (parent.lifecycle != c::ParentLifecycle::active || state.stop_latched ||
        request.scope == FenceScope::session)
      request_cancel(txn, child_id);
    else
      txn.arm(TimerKind::child_status, child_id.bytes(), txn.now() + txn.policy().status_after_ns);
    refresh_child(txn, child_id);
  }
  txn.event("dispatch.fence_committed", request.parent, std::nullopt, request.reason);
}

// Session readiness is transport readiness only; disconnect makes possibly submitted
// children UNKNOWN while retaining every commitment.
void apply_session_fact(CoreTransaction &txn, const SessionFactV1 &fact) {
  auto &session = txn.session(fact.session);
  if (fact.kind == SessionFactKind::ready) {
    session.ready = true;
    session.incarnation = fact.incarnation;
    // Resume is owed for this reconciled incarnation; it is emitted only once the applied
    // cursor covers everything the gateway delivered (immediately in the normal case).
    session.resume_owed = true;
    session.resume_through = fact.latest_report_seq;
    if (fact.latest_report_seq > session.applied)
      request_replay(txn, fact.session, session.applied + 1, fact.latest_report_seq);
    txn.event("session.ready", std::nullopt, std::nullopt,
              std::to_string(fact.session.session.value()));
    maybe_resume(txn, fact.session);
    return;
  }
  session.ready = false;
  session.resume_owed = false; // a new incarnation must reconcile and earn its own resume
  request_fence(txn, FenceScope::session, std::nullopt, fact.session, "DISCONNECT");
  std::vector<ChildId> affected;
  for (const auto &[id, row] : txn.next().children)
    if (same_session(row->session, fact.session) && row->lifecycle != c::ChildLifecycle::terminal &&
        row->send != SendState::unsent && row->send != SendState::proven_zero)
      affected.push_back(id);
  for (const auto &id : affected) {
    auto &child = txn.child(id);
    child.certainty = c::ExecutionCertainty::unknown;
    child.status_request = txn.new_command();
    txn.effect(ControlIntent{ControlKind::status, *child.status_request, child.session, id, 0, 0});
    refresh_child(txn, id);
  }
  txn.event("session.disconnected", std::nullopt, std::nullopt,
            std::to_string(fact.session.session.value()));
}

// Apply recorded post-commit delivery facts for activations, controls and fences.
void apply_receipt(CoreTransaction &txn, const OutboxReceipt &receipt) {
  auto &state = txn.next();
  for (const auto &delivered : receipt.delivered) {
    auto it = std::find_if(state.outbox.begin(), state.outbox.end(),
                           [&](const Effect &e) { return e.id == delivered.effect; });
    if (it == state.outbox.end())
      continue; // already settled (for example withdrawn by a fence)
    auto result = static_cast<OutboxResult>(delivered.result);
    if (result == OutboxResult::full)
      continue; // retained in the committed outbox for a later service visit
    if (auto *activation = std::get_if<ActivationEnvelopeV1>(&it->body)) {
      auto aid = activation->activation;
      auto child_id = activation->child.child.id;
      state.outbox.erase(it);
      auto row = state.activations.find(aid);
      if (row == state.activations.end())
        continue;
      if (result == OutboxResult::accepted_to_lane) {
        row->second.state = ActivationState::delivered;
        row->second.permit_slot = delivered.permit_slot;
        row->second.permit_generation = delivered.permit_generation;
        row->second.permit_published = true;
        const auto *child = txn.find_child(child_id);
        if (child && child->lifecycle == c::ChildLifecycle::authorized)
          txn.child(child_id).lifecycle = c::ChildLifecycle::queued;
      } else {
        // INVALID/STALE refusal left caller ownership and emitted no socket byte.
        row->second.state = ActivationState::retired;
        withdraw_child(txn, child_id, "OUTBOX_REFUSED");
      }
      continue;
    }
    if (auto *fence = std::get_if<FenceRequestV1>(&it->body)) {
      // Record permits proven unclaimed vs already claimed at revocation time.
      for (const auto &[aid, revoke] : delivered.revocations) {
        auto row = state.activations.find(aid);
        if (row == state.activations.end())
          continue;
        if (static_cast<RevokeResult>(revoke) == RevokeResult::already_claimed) {
          const auto *child = txn.find_child(row->second.child);
          if (child && child->send == SendState::unsent)
            txn.child(row->second.child).send = SendState::possibly_started;
        }
      }
      (void)fence;
    }
    state.outbox.erase(it);
  }
}

// Install trusted candidate views and public cuts; reconcile waves whose fences are
// now covered and wake parked grants on material improvement. An invalidated instrument
// removes every view that depends on it (target, consumed resource or source book), not
// only views targeting it: a recipe or composed row of M01 consuming M02 is stale the
// moment M02's book is withdrawn.
void apply_market_update(CoreTransaction &txn, const MarketUpdate &update) {
  auto &state = txn.next();
  ++state.market_generation;
  std::set<InstrumentId> changed;
  // Canonical (sorted, unique) invalidation set; the bridge already emits it so, but the
  // input is not trusted to.
  std::vector<InstrumentId> invalidated(update.invalidated.begin(), update.invalidated.end());
  std::sort(invalidated.begin(), invalidated.end());
  invalidated.erase(std::unique(invalidated.begin(), invalidated.end()), invalidated.end());
  // Withdrawals first: a combined update replaces stale views with the fresh candidates
  // it carries instead of deleting them.
  for (const auto &instrument : invalidated) {
    state.source_withdrawals.insert_or_assign(instrument, state.market_generation);
    changed.insert(instrument);
  }
  (void)erase_dependent_views(state, invalidated);
  for (const auto &key : update.withdrawn) {
    state.candidates.erase(key);
    state.candidate_generations.erase(key);
    changed.insert(key.target);
  }
  for (const auto &candidate : update.candidates) {
    auto key = candidate_key(candidate);
    state.candidates[key] = std::make_shared<const c::CandidateView>(candidate);
    // Installed after this update's invalidations, so `source_refusal` treats it fresh.
    state.candidate_generations[key] = state.market_generation;
    changed.insert(candidate.target);
  }
  for (const auto &cut : update.committed_cuts) {
    auto key = std::pair{cut.channel.value(), cut.epoch.value()};
    auto existing = state.public_cuts.find(key);
    if (existing == state.public_cuts.end() || c::covers(cut, existing->second))
      state.public_cuts[key] = cut;
  }
  // Invalidation supersedes dependent queued/running jobs before any plan can run: a job
  // is stale when any captured action depends on an invalidated instrument (target,
  // consumed resource or source book) or is a withdrawn construction.
  std::vector<JobId> stale;
  for (const auto &[id, job] : state.jobs)
    if ((job->state == c::JobState::queued || job->state == c::JobState::running) && job->actions)
      for (const auto &action : *job->actions)
        if (view_references_any(action, invalidated) ||
            std::find(update.withdrawn.begin(), update.withdrawn.end(), candidate_key(action)) !=
                update.withdrawn.end()) {
          stale.push_back(id);
          break;
        }
  for (const auto &id : stale)
    supersede_job(txn, id, "SOURCE_INVALIDATED");
  // A changed, present view of an allowed instrument releases a zero-fill hold.
  std::vector<ParentId> refreshed;
  for (const auto &[id, parent] : state.parents)
    if (parent->awaiting_fresh_view)
      for (const auto &instrument : parent->spec.allowed_instruments)
        if (changed.contains(instrument) && has_target_view(state, instrument)) {
          refreshed.push_back(id);
          break;
        }
  for (const auto &id : refreshed)
    txn.parent(id).awaiting_fresh_view = false;
  // Material improvement wakes parked AVAILABLE grants (debounced to this input).
  std::vector<ParentId> wake;
  for (const auto &[id, parent] : state.parents)
    if (parent->live_grant && parent->retry_attempts > 0)
      for (const auto &instrument : parent->spec.allowed_instruments)
        if (changed.contains(instrument) && has_target_view(state, instrument)) {
          wake.push_back(id);
          break;
        }
  for (const auto &id : wake) {
    auto &parent = txn.parent(id);
    parent.retry_attempts = 0;
    parent.parked = false;
    auto &grant = txn.grant(*parent.live_grant);
    if (grant.grant.state == c::GrantState::available) {
      grant.next_retry_ns = txn.now();
      txn.disarm(TimerKind::grant_retry, grant.grant.id.bytes());
    }
  }
  std::vector<WaveId> waves;
  for (const auto &[id, wave] : state.waves)
    if (wave->state != c::WaveReconciliation::reconciled)
      waves.push_back(id);
  for (const auto &id : waves)
    refresh_wave(txn, id);
}

// ------------------------------------------------------------------ derived refresh
// Recompute U and lifecycle. U = Q - H while anything may still fill or history is
// incomplete (conservative UNKNOWN hold); U = 0 only with complete terminal facts.
void refresh_child(CoreTransaction &txn, const ChildId &id) {
  const auto *existing = txn.find_child(id);
  if (!existing)
    return;
  if (existing->lifecycle == c::ChildLifecycle::terminal && existing->unresolved == 0)
    return;
  auto &child = txn.child(id);
  auto open = std::max<std::int64_t>(0, child.original - child.historical);
  if (child.integrity_fault) {
    child.unresolved = open;
    child.certainty = c::ExecutionCertainty::unknown;
    return;
  }
  if (child.native_terminal) {
    // Terminal proof is complete only when every unit of native cumulative history has
    // a validated economic group; otherwise keep the commitment (spec §5.1, R-03).
    bool complete = child.native_cumulative.value_or(0) <= child.historical;
    if (!complete) {
      child.unresolved = open;
      child.certainty = c::ExecutionCertainty::unknown;
      return;
    }
    if (!child.financial_released) {
      if (txn.finance({ApplyNativeState{id, child.historical, 0, true, true, child.wallet}})
              .account_fence)
        fence_account(txn, "FINANCE_ACCOUNT_FENCE");
      child.financial_released = true;
    }
    child.lifecycle = c::ChildLifecycle::terminal;
    child.certainty = c::ExecutionCertainty::known;
    child.leaves = 0;
    child.unresolved = 0;
    // Terminal proof ends the activation: its permit is retired after commit and it
    // never enters a later fence's affected set.
    if (auto found = txn.next().activations.find(child.activation);
        found != txn.next().activations.end())
      found->second.state = ActivationState::retired;
    if (!child.terminal_reason)
      child.terminal_reason = child.historical >= child.original ? "FILLED"
                              : child.tif == TimeInForce::day    ? "CANCELLED_OR_EXPIRED"
                                                                 : "IOC_REMAINDER_CANCELLED";
    txn.disarm(TimerKind::child_status, id.bytes());
    txn.event("child.terminal", child.parent, id, *child.terminal_reason);
    refresh_wave(txn, child.wave);
    return;
  }
  child.unresolved = open;
  child.leaves = std::max<std::int64_t>(0, child.original - child.native_cumulative.value_or(0));
  if (child.lifecycle == c::ChildLifecycle::working) {
    const auto *session = txn.find_session(child.session);
    bool connected = session && session->ready && !session->frozen;
    child.certainty =
        child.accepted_seen && connected && child.native_cumulative.value_or(0) <= child.historical
            ? c::ExecutionCertainty::known
            : c::ExecutionCertainty::unknown;
  }
}

// True once every child of the wave is privately resolved (terminal with complete
// economics and send resolution) and none has a pending economic-group fragment.
bool wave_private_resolved(const CoreTransaction &txn, const WaveRow &wave) {
  for (const auto &child_id : wave.children) {
    const auto *child = txn.find_child(child_id);
    if (!child || child_unresolved(*child))
      return false;
  }
  for (const auto &[execution, fragment] : txn.next().fragments)
    if (std::find(wave.children.begin(), wave.children.end(), fragment.child) !=
        wave.children.end())
      return false;
  return true;
}

// Advance wave reconciliation: private terminal state alone never proves public
// depletion; source holds/locks release only on covered fences or proof of no
// consumption, never on elapsed time.
void refresh_wave(CoreTransaction &txn, const WaveId &id) {
  const auto *existing = txn.find_wave(id);
  if (!existing || existing->state == c::WaveReconciliation::reconciled)
    return;
  if (!wave_private_resolved(txn, *existing))
    return;
  // Every executed child must have delivered a fence covering its accounted history.
  // The union of the fences received so far can already be covered while a later
  // child's fence (and so its public depletion) is still in flight.
  bool fenced = true;
  for (const auto &child_id : existing->children) {
    const auto *child = txn.find_child(child_id);
    if (child && child->historical > 0 &&
        (!child->fenced_through || *child->fenced_through < child->historical))
      fenced = false;
  }
  auto &wave = txn.wave(id);
  bool covered = !wave.any_execution;
  if (!covered && fenced && !wave.required_fence.empty()) {
    // Only watermarks on subscribed public channels are required (all of them when the
    // policy names no channel); a fence with no relevant watermark stays pending.
    const auto &subscribed = txn.policy().public_channels;
    bool relevant = false;
    covered = true;
    for (const auto &required : wave.required_fence) {
      if (!subscribed.empty() &&
          std::find(subscribed.begin(), subscribed.end(), required.channel) == subscribed.end())
        continue;
      relevant = true;
      auto cut = txn.next().public_cuts.find({required.channel.value(), required.epoch.value()});
      if (cut == txn.next().public_cuts.end() || !c::covers(cut->second, required))
        covered = false;
    }
    covered = covered && relevant;
  }
  if (!covered) {
    if (wave.state == c::WaveReconciliation::open)
      txn.event("wave.private_resolved", wave.parent, std::nullopt, "");
    if (wave.state != c::WaveReconciliation::blocked)
      wave.state = c::WaveReconciliation::private_resolved_public_pending;
    return;
  }
  wave.state = c::WaveReconciliation::reconciled;
  wave.blocked_reason.clear();
  for (const auto &conflict : wave.components) {
    auto lock = txn.next().component_locks.find(conflict);
    if (lock != txn.next().component_locks.end() && lock->second == id)
      txn.next().component_locks.erase(lock);
  }
  txn.disarm(TimerKind::wave_lifetime, id.bytes());
  auto &parent = txn.parent(wave.parent);
  if (parent.open_wave == id)
    parent.open_wave.reset();
  ++parent.decision_version;
  if (!wave.any_execution)
    parent.awaiting_fresh_view = true;
  txn.event("wave.reconciled", wave.parent, std::nullopt, wave.any_execution ? "" : "NO_EXECUTION");
}

// Wave lifetime timer (core-oms §5.3 reconcile timeout; the caller has already
// requested cancels of live children). While any child is unresolved or has a pending
// fragment, the child escalation path (status attempts, BLOCKED_UNKNOWN_CHILD) owns the
// wave and the timer is re-armed for another lifetime, so a fence that never follows
// the eventual resolution still reaches this backstop. Once privately resolved, an
// unreconciled wave becomes BLOCKED with an explicit reason and `wave.blocked` event:
// FENCE_MISSING (an executed child's fence never covered its history) or
// FENCE_NOT_COVERED (fences present, committed public cuts do not cover them). Source
// holds and component locks stay held (never released on elapsed time) and the parent
// keeps its reconciliation blocker and shows WAVE_BLOCKED:<reason>; only a later
// covering reconciliation in refresh_wave clears it. Before classifying, the wave is
// re-evaluated by refresh_wave: a wave whose resolution arrived through a path that did
// not itself refresh it (for example a pending duplicate fragment completing after the
// covering cut) reconciles here instead of being BLOCKED as FENCE_NOT_COVERED while a
// committed cut already covers it. The spec's authoritative snapshot/rebase request is
// not issued: no public-snapshot request path into the receiver exists yet
// (documented in INTEGRATION.md).
void expire_wave(CoreTransaction &txn, const WaveId &id) {
  const auto *before = txn.find_wave(id);
  if (!before || before->state == c::WaveReconciliation::reconciled ||
      before->state == c::WaveReconciliation::blocked)
    return;
  // Reconcile from committed facts first; the parent is refreshed by maintain().
  refresh_wave(txn, id);
  const auto *existing = txn.find_wave(id);
  if (!existing || existing->state == c::WaveReconciliation::reconciled)
    return;
  if (!wave_private_resolved(txn, *existing)) {
    txn.arm(TimerKind::wave_lifetime, id.bytes(), txn.now() + txn.policy().wave_lifetime_ns);
    return;
  }
  bool unfenced = false;
  for (const auto &child_id : existing->children) {
    const auto *child = txn.find_child(child_id);
    if (child && child->historical > 0 &&
        (!child->fenced_through || *child->fenced_through < child->historical))
      unfenced = true;
  }
  const std::string reason = unfenced ? "FENCE_MISSING" : "FENCE_NOT_COVERED";
  const auto parent = existing->parent;
  auto &wave = txn.wave(id);
  wave.state = c::WaveReconciliation::blocked;
  wave.blocked_reason = reason;
  txn.event("wave.blocked", parent, std::nullopt, reason);
  refresh_parent(txn, parent);
}

// Every §4.2 terminal guard: no live/UNKNOWN child, no unprocessed group, no
// unresolved fence, no pending correction counterpart, holds reconciled, no authority.
bool terminal_guards(const CoreTransaction &txn, const ParentRow &parent) {
  if (parent.live_grant || parent.live_job)
    return false;
  if (parent.correction_state == c::CorrectionState::pending_group)
    return false;
  for (const auto &id : parent.children) {
    const auto *child = txn.find_child(id);
    if (!child || child_unresolved(*child))
      return false;
    for (const auto &[execution, fragment] : txn.next().fragments)
      if (fragment.child == id)
        return false;
  }
  if (parent.open_wave) {
    const auto *wave = txn.find_wave(*parent.open_wave);
    if (wave && wave->state != c::WaveReconciliation::reconciled)
      return false;
  }
  for (const auto &[generation, fence] : txn.next().fences)
    if (fence.state == FenceState::requested && fence.request.parent == parent.id)
      return false;
  return true;
}

// Primary condition by precedence; all blockers stay retained as reason codes.
c::OperationalCondition primary_condition(const ParentRow &parent) noexcept {
  if (parent.blockers.contains(Blocker::unknown_child))
    return c::OperationalCondition::blocked_unknown_child;
  // A live child whose cancel was rejected awaits status/reconciliation; its specific
  // reason (CANCEL_REJECTED, or AWAITING_FILL_GROUP for a venue-proven terminal child)
  // is carried by the projection's reason text.
  if (parent.blockers.contains(Blocker::cancel_rejected) ||
      parent.blockers.contains(Blocker::reconciliation))
    return c::OperationalCondition::waiting_for_reconciliation;
  if (parent.blockers.contains(Blocker::risk))
    return c::OperationalCondition::blocked_risk;
  if (parent.blockers.contains(Blocker::deadline))
    return c::OperationalCondition::deadline_reached;
  if (parent.blockers.contains(Blocker::data))
    return c::OperationalCondition::waiting_for_data;
  return c::OperationalCondition::ready;
}

// Recompute blockers, PAUSED/TERMINAL transitions and corrected outcomes.
void refresh_parent(CoreTransaction &txn, const ParentId &id) {
  const auto *existing = txn.find_parent(id);
  if (!existing)
    return;
  std::set<Blocker> blockers;
  bool unknown = false, cancel_rejected = false;
  for (const auto &child_id : existing->children) {
    const auto *child = txn.find_child(child_id);
    if (child && child->lifecycle != c::ChildLifecycle::terminal &&
        child->certainty == c::ExecutionCertainty::unknown)
      unknown = true;
    if (child && child->status_attempts >= txn.policy().status_attempts)
      unknown = true;
    // A still-live child whose latest cancel the venue rejected. This includes a
    // venue-proven terminal child awaiting a missing group: the blocker set feeds
    // primary_condition, which is recorded in digested API outcomes, so it is kept
    // as is; the projection's reason text tells the two cases apart (T10m-1).
    if (child && child->lifecycle != c::ChildLifecycle::terminal &&
        child->cancellation == c::Cancellation::rejected)
      cancel_rejected = true;
  }
  if (unknown)
    blockers.insert(Blocker::unknown_child);
  if (cancel_rejected)
    blockers.insert(Blocker::cancel_rejected);
  if (existing->open_wave || existing->correction_state == c::CorrectionState::pending_group ||
      existing->correction_state == c::CorrectionState::reconciling)
    blockers.insert(Blocker::reconciliation);
  if (existing->deficit || txn.next().account_fenced)
    blockers.insert(Blocker::risk);
  if (existing->deadline_passed)
    blockers.insert(Blocker::deadline);
  if (existing->blockers.contains(Blocker::data))
    blockers.insert(Blocker::data);
  auto residual = std::max(Rational{}, rsub(existing->target, existing->confirmed));
  bool guards = terminal_guards(txn, *existing);
  std::optional<c::TerminalOutcome> outcome;
  std::string reason;
  bool pause = false;
  switch (existing->lifecycle) {
  case c::ParentLifecycle::terminal:
    // A bust after FILLED reveals a residual: outcome changes, lifecycle stays terminal.
    if (existing->outcome == c::TerminalOutcome::filled && residual > Rational{}) {
      auto &parent = txn.parent(id);
      parent.outcome = c::TerminalOutcome::failed_with_residual;
      parent.terminal_reason = "CORRECTED_RESIDUAL";
      parent.resume_required = true;
      ++parent.decision_version;
      txn.event("parent.outcome_corrected", id, std::nullopt, "FAILED_WITH_RESIDUAL");
    }
    if (existing->blockers != blockers)
      txn.parent(id).blockers = blockers;
    return;
  case c::ParentLifecycle::active:
    if (guards && residual == Rational{})
      outcome = c::TerminalOutcome::filled, reason = "FILLED";
    else if (guards && existing->deadline_passed)
      outcome = existing->spec.completion == c::CompletionPolicy::fail_with_residual
                    ? c::TerminalOutcome::failed_with_residual
                    : c::TerminalOutcome::cancelled_with_residual,
      reason = "DEADLINE_REACHED";
    else if (guards && residual <= existing->spec.limits.residual_tolerance.amount)
      outcome = c::TerminalOutcome::cancelled_with_residual, reason = "TARGET_WITHIN_TOLERANCE";
    else if (guards && existing->failure)
      outcome = c::TerminalOutcome::failed_with_residual, reason = "PARENT_FAILURE";
    break;
  case c::ParentLifecycle::pause_requested:
    pause = guards;
    break;
  case c::ParentLifecycle::cancel_requested:
    if (guards)
      outcome = residual == Rational{} ? c::TerminalOutcome::filled
                : existing->failure    ? c::TerminalOutcome::failed_with_residual
                                       : c::TerminalOutcome::cancelled_with_residual,
      reason = residual == Rational{} ? "FILLED" : "CANCELLED";
    break;
  case c::ParentLifecycle::paused:
    break;
  }
  auto &parent = txn.parent(id);
  parent.blockers = blockers;
  if (pause) {
    parent.lifecycle = c::ParentLifecycle::paused;
    parent.since_ns = txn.now();
    ++parent.decision_version;
    txn.event("parent.paused", id, std::nullopt, parent.control_reason);
  }
  if (outcome) {
    parent.lifecycle = c::ParentLifecycle::terminal;
    parent.outcome = outcome;
    parent.terminal_reason = reason;
    parent.since_ns = txn.now();
    ++parent.decision_version;
    txn.disarm(TimerKind::parent_deadline, id.bytes());
    txn.disarm(TimerKind::schedule, id.bytes());
    txn.event("parent.terminal", id, std::nullopt, reason);
  }
}
} // namespace atlas::execution
