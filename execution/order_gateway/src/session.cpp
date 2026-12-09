// Core-side session reducer implementation; see session.hpp for the contract.
//
// Ownership and assumptions
//   * Core thread only. Inputs arrive in the core's recorded dequeue order, and every
//     output is an owned value; no span into reactor storage is retained.
//   * Coverage is kept in wire-position space. Sparse replay is legitimate: nonretained
//     heartbeats, replay wrappers and snapshot chunks occupy numbers, so a complete
//     replay of [a, b] covers every position in [a, b] even though it returns only the
//     retained material reports. Records need not be adjacent.
//   * A ReplayBatch or snapshot chunk is processed for synchronization even while
//     economic delivery waits on a gap; that never delivers a report out of order and
//     never advances core-applied coverage.
//   * Integrity history is bounded and never evicted. At capacity the reducer blocks
//     rather than forgetting an identity and later claiming duplicate safety.
#include <algorithm>
#include <atlas/order_gateway/session.hpp>

namespace atlas::order_gateway {
namespace {

constexpr std::size_t kMaxCoverageIntervals = 4096;
constexpr std::size_t kMaxTrackedChildren = 256;

// Type tag of a decoded payload, matching the registered wire type numbers.
std::uint16_t type_of(const wire::GatewayPayload &payload) {
  return static_cast<std::uint16_t>(payload.index() + 1);
}

// Write one little-endian integer into `out`.
template <class T> void put(wire::Bytes &out, T value) {
  for (std::size_t i = 0; i < sizeof(T); ++i)
    out.push_back(static_cast<std::uint8_t>(static_cast<std::uint64_t>(value) >> (8 * i)));
}

// Hash of an identity key, used to bound and compare semantic identities.
wire::Hash identity_key(std::uint8_t kind, std::span<const std::uint8_t> fields) {
  std::string text;
  text.push_back(static_cast<char>(kind));
  text.append(reinterpret_cast<const char *>(fields.data()), fields.size());
  return atlas::sha256(text).bytes;
}

// Copy the child/request identity a report payload names into a report output.
void set_identity(SessionOutput &out, const wire::GatewayPayload &payload) {
  const auto identity = report_identity(payload);
  out.child_id = identity.child;
  out.request_id = identity.request;
  out.has_child = identity.child != wire::Id{};
}

// Concatenate identity fields into a byte vector.
wire::Bytes fields(std::initializer_list<std::span<const std::uint8_t>> parts) {
  wire::Bytes out;
  for (auto part : parts)
    out.insert(out.end(), part.begin(), part.end());
  return out;
}

} // namespace

// Identity fields of the report payload alternatives that name a child or request.
ReportIdentity report_identity(const wire::GatewayPayload &payload) noexcept {
  ReportIdentity out;
  std::visit(
      [&out](const auto &m) {
        using M = std::decay_t<decltype(m)>;
        if constexpr (std::is_same_v<M, wire::OrderReport>) {
          out.child = m.child_id;
          if (m.originating_request)
            out.request = *m.originating_request;
        } else if constexpr (std::is_same_v<M, wire::ExecutionFragment> ||
                             std::is_same_v<M, wire::Correction> ||
                             std::is_same_v<M, wire::PublicationFence>) {
          out.child = m.child_id;
        } else if constexpr (std::is_same_v<M, wire::Reject>) {
          if (m.child_id)
            out.child = *m.child_id;
          if (m.request_id)
            out.request = *m.request_id;
        }
      },
      payload);
  return out;
}

// Retained report types: Reject, OrderReport, ExecutionFragment, Correction,
// RecoveryRequired, PublicationFence, UDSAcknowledgement, RFQAcknowledgement.
bool is_original_report_type(std::uint16_t type) noexcept {
  return type >= 8 && type <= 20 && type != 12 && type != 20 && type != 15 && type != 17 &&
         type != 19;
}

// Canonical original representation shared by direct frames and replay entries.
wire::Hash original_digest(std::uint16_t type, std::span<const std::uint8_t> body) {
  std::string text;
  text.reserve(body.size() + 2);
  text.push_back(static_cast<char>(type & 0xff));
  text.push_back(static_cast<char>(type >> 8));
  text.append(reinterpret_cast<const char *>(body.data()), body.size());
  return atlas::sha256(text).bytes;
}

// Validate a SessionReady against admitted identities, limits and the local frontier.
Reason validate_ready(const SessionSettings &session, const Deadlines &deadlines,
                      const wire::GatewayFrame &frame, std::uint64_t local_assigned_frontier) {
  const auto *ready = std::get_if<wire::SessionReady>(&frame.payload);
  if (!ready)
    return Reason::protocol_type;
  if (frame.wire_sequence != 0 || frame.run_id != session.run_id ||
      frame.endpoint_id != session.endpoint)
    return Reason::identity_mismatch;
  // Ready returns the established epoch; any other positive epoch is FAILED_IDENTITY.
  if (frame.session_epoch != session.expected_epoch)
    return Reason::epoch_mismatch;
  if (ready->session_id != session.session_id || ready->account_id != session.account_id)
    return Reason::identity_mismatch;
  if (ready->catalog_epoch != session.catalog_epoch)
    return Reason::config_mismatch;
  if (ready->capabilities_hash != session.capability_hash)
    return Reason::capability_mismatch;
  const auto &limits = ready->limits;
  if (limits.heartbeat_interval_ns != static_cast<std::uint64_t>(deadlines.heartbeat_interval_ns) ||
      limits.missed_intervals != deadlines.heartbeat_missed_intervals || limits.new_rate == 0 ||
      limits.new_burst == 0 || limits.control_rate == 0 || limits.control_burst == 0 ||
      limits.command_capacity == 0 || limits.retained_reports == 0 ||
      limits.replay_max_records == 0 || limits.max_frame_bytes < kHeaderBytes ||
      limits.max_frame_bytes > kMaxFrameBytes)
    return Reason::config_mismatch;
  // The server's expected next command cannot exceed what this client could have sent.
  // It is not an acceptance watermark; a value below the frontier means some starts were
  // not processed and must be reconciled (not cured by renumbering).
  if (ready->next_command_seq == 0 || ready->next_command_seq > local_assigned_frontier + 1)
    return Reason::identity_mismatch;
  return Reason::none;
}

// Bind to immutable admitted settings.
SessionReducer::SessionReducer(const SessionSettings &session, const ClientSettings &client,
                               std::uint64_t request_prefix)
    : session_(session), client_(client), request_prefix_(request_prefix) {
  original_digests_.reserve(1024);
}

// Allocate a fresh, never-reused request identity for a proposed control.
wire::Id SessionReducer::next_request() {
  // The counter's top byte carries the session slot, keeping sessions' spaces disjoint.
  const auto counter = (std::uint64_t{session_.slot} + 1) << 56 | ++request_counter_;
  return CommandId::generated(request_prefix_, counter).value().bytes();
}

// Record and publish a projected state change.
void SessionReducer::transition(SessionState next, Reason reason) {
  if (next == state_ && reason == state_reason_)
    return;
  SessionOutput out;
  out.kind = OutputKind::transition;
  out.previous = state_;
  out.state = next;
  out.reason = reason;
  state_ = next;
  state_reason_ = reason;
  emit(std::move(out));
}

// Publish a fault; fatal faults move the session to FAILED.
void SessionReducer::fault(Reason reason, std::string detail, bool fatal) {
  SessionOutput out;
  out.kind = OutputKind::fault;
  out.reason = reason;
  out.detail = std::move(detail);
  out.state = fatal ? SessionState::failed : state_;
  emit(std::move(out));
  if (fatal) {
    replay_.reset();
    snapshot_.reset();
    transition(SessionState::failed, reason);
  }
}

// Insert [first, last] into the merged coverage interval set.
void SessionReducer::cover(std::uint64_t first, std::uint64_t last) {
  if (first == 0 || last < first)
    return;
  auto it = std::lower_bound(covered_.begin(), covered_.end(), std::pair{first, std::uint64_t{0}});
  // Step back if the previous interval touches or overlaps.
  if (it != covered_.begin() && std::prev(it)->second + 1 >= first)
    --it;
  std::uint64_t lo = first, hi = last;
  auto end = it;
  while (end != covered_.end() && end->first <= (hi == UINT64_MAX ? hi : hi + 1)) {
    lo = std::min(lo, end->first);
    hi = std::max(hi, end->second);
    ++end;
  }
  it = covered_.erase(it, end);
  covered_.insert(it, {lo, hi});
  if (covered_.size() > kMaxCoverageIntervals)
    start_snapshot(0, Reason::resource_exhausted);
}

// Whether one position is covered.
bool SessionReducer::covered(std::uint64_t sequence) const noexcept {
  if (sequence <= coverage_floor_)
    return true;
  auto it = std::upper_bound(covered_.begin(), covered_.end(), std::pair{sequence, UINT64_MAX});
  return it != covered_.begin() && std::prev(it)->second >= sequence;
}

// Largest k such that every position in [1, k] is covered.
std::uint64_t SessionReducer::covered_prefix() const noexcept {
  std::uint64_t prefix = coverage_floor_;
  for (const auto &[first, last] : covered_) {
    if (first > prefix + 1)
      break;
    prefix = std::max(prefix, last);
  }
  return prefix;
}

// Complete canonical frame of an original report: the exact 44-byte LAB header the
// server used (version 1, the original type, run, session epoch, the ORIGINAL wire
// sequence and endpoint) followed by the exact body bytes. For a direct report these are
// byte-for-byte the frame received (every header field is validated on receipt); for a
// replayed original they are the frame the server first sent, which is also exactly what
// the core reconstructs from an embedded original. Nothing is re-encoded.
std::optional<wire::Bytes>
SessionReducer::original_frame(std::uint64_t sequence, std::uint16_t type,
                               std::span<const std::uint8_t> body) const {
  if (body.size() + kHeaderBytes > kMaxFrameBytes)
    return std::nullopt;
  wire::Bytes frame;
  frame.reserve(kHeaderBytes + body.size());
  put<std::uint32_t>(frame, static_cast<std::uint32_t>(kHeaderBytes + body.size()));
  put<std::uint16_t>(frame, 1);
  put<std::uint16_t>(frame, type);
  frame.insert(frame.end(), session_.run_id.begin(), session_.run_id.end());
  put<std::uint64_t>(frame, epoch_);
  put<std::uint64_t>(frame, sequence);
  put<std::uint32_t>(frame, session_.endpoint);
  frame.insert(frame.end(), body.begin(), body.end());
  return frame;
}

// Decode a canonical original (direct or replayed) through the strict codec.
std::optional<wire::GatewayPayload>
SessionReducer::decode_original(std::uint64_t sequence, std::uint16_t type,
                                std::span<const std::uint8_t> body) const {
  const auto frame = original_frame(sequence, type, body);
  if (!frame)
    return std::nullopt;
  const auto decoded = wire::decode_gateway(*frame);
  if (!decoded || decoded.consumed != frame->size() || type_of(decoded.frame->payload) != type)
    return std::nullopt;
  return decoded.frame->payload;
}

// Integrity-check and buffer one original report for ordered, exactly-once delivery.
bool SessionReducer::accept_original(std::uint64_t sequence, std::uint16_t type,
                                     std::span<const std::uint8_t> body, bool via_replay) {
  // Already included by an installed snapshot cut: evidence only.
  if (sequence <= coverage_floor_)
    return true;
  const auto digest = original_digest(type, body);
  if (auto known = original_digests_.find(sequence); known != original_digests_.end()) {
    if (known->second != digest) {
      fault(Reason::integrity_conflict, "original sequence repeated with different content", true);
      return false;
    }
    SessionOutput out;
    out.kind = OutputKind::duplicate_observed;
    out.original_sequence = sequence;
    out.type = type;
    out.via_replay = via_replay;
    // Same verified content as the delivered original, so it names the same child.
    if (const auto payload = decode_original(sequence, type, body))
      set_identity(out, *payload);
    emit(std::move(out));
    return true;
  }
  if (sequence <= delivered_through_) {
    // A position already passed without a retained digest cannot be verified.
    fault(Reason::unverifiable_duplicate, "report below delivery cursor without history", false);
    start_snapshot(0, Reason::unverifiable_duplicate);
    return false;
  }
  if (!is_original_report_type(type)) {
    fault(Reason::protocol_type, "unregistered original report type", true);
    return false;
  }
  auto payload = decode_original(sequence, type, body);
  if (!payload) {
    fault(Reason::protocol_body, "original report body failed strict decoding", true);
    return false;
  }
  // Semantic identities: equal ID with different content is a fault even across seqs.
  std::vector<wire::Hash> keys;
  std::visit(
      [&](const auto &m) {
        using M = std::decay_t<decltype(m)>;
        if constexpr (std::is_same_v<M, wire::OrderReport>)
          keys.push_back(identity_key(1, m.report_id));
        else if constexpr (std::is_same_v<M, wire::ExecutionFragment>) {
          keys.push_back(identity_key(1, m.report_id));
          std::array<std::uint8_t, 6> tail{};
          for (int i = 0; i < 4; ++i)
            tail[static_cast<std::size_t>(i)] =
                static_cast<std::uint8_t>(m.group_version >> (8 * i));
          tail[4] = static_cast<std::uint8_t>(m.fragment_index);
          tail[5] = static_cast<std::uint8_t>(m.fragment_index >> 8);
          keys.push_back(identity_key(2, fields({m.execution_id, tail})));
        } else if constexpr (std::is_same_v<M, wire::Correction>) {
          keys.push_back(identity_key(1, m.report_id));
          keys.push_back(identity_key(3, m.correction_id));
        }
      },
      *payload);
  for (const auto &key : keys)
    if (auto found = identity_digests_.find(key);
        found != identity_digests_.end() && found->second != digest) {
      fault(Reason::integrity_conflict, "report identity reused with different content", true);
      return false;
    }
  // Bounded retained history: stop rather than evict.
  if (original_digests_.size() >= client_.retained_report_digests ||
      identity_digests_.size() + keys.size() > 2ull * client_.retained_report_digests) {
    fault(Reason::resource_exhausted, "integrity history capacity reached", false);
    transition(SessionState::blocked_reconciliation, Reason::resource_exhausted);
    return false;
  }
  // Bounded successors: overflow drops this observation with explicit loss evidence
  // and a covering recovery requirement (it was never recorded as delivered).
  if (buffered_.size() >= client_.successor_frames ||
      buffered_bytes_ + body.size() > client_.successor_bytes) {
    fault(Reason::local_backpressure, "out-of-order successor bound exceeded", false);
    start_snapshot(0, Reason::local_backpressure);
    return false;
  }
  original_digests_.emplace(sequence, digest);
  for (const auto &key : keys)
    identity_digests_.emplace(key, digest);
  buffered_bytes_ += body.size();
  buffered_.emplace(sequence, Buffered{type, wire::Bytes(body.begin(), body.end()), via_replay});
  return true;
}

// Deliver buffered originals in sequence order up to the covered prefix.
void SessionReducer::deliver_ready_reports() {
  const auto prefix = covered_prefix();
  while (!buffered_.empty() && buffered_.begin()->first <= prefix) {
    auto node = buffered_.extract(buffered_.begin());
    auto &report = node.mapped();
    buffered_bytes_ -= report.body.size();
    SessionOutput out;
    out.kind = OutputKind::report;
    out.original_sequence = node.key();
    // Coverage proof for the core: everything in (previous, original) is covered and
    // non-material, since a covered material report would have been delivered first.
    out.previous_sequence = delivered_through_;
    out.type = report.type;
    out.via_replay = report.via_replay;
    out.payload = decode_original(node.key(), report.type, report.body);
    if (out.payload)
      set_identity(out, *out.payload);
    // Accepted originals were strictly decoded from exactly this frame, so it fits.
    out.frame = original_frame(node.key(), report.type, report.body).value_or(wire::Bytes{});
    out.body = std::move(report.body);
    delivered_through_ = node.key();
    if (out.payload)
      track_report(*out.payload);
    emit(std::move(out));
  }
}

// Arm/disarm per-child report deadlines from delivered report facts.
void SessionReducer::track_report(const wire::GatewayPayload &payload) {
  if (const auto *report = std::get_if<wire::OrderReport>(&payload)) {
    const bool terminal = report->state.lifecycle ==
                          static_cast<std::uint8_t>(wire::GatewayLifecycleCode::terminal_value);
    auto it = children_.find(report->child_id);
    if (it == children_.end()) {
      // Lifecycle facts and frames travel on separate lanes, so a report can be applied
      // before the write-completion outcome of its own NewOrder. Remember it so the later
      // submission does not arm a spurious first-report deadline.
      if (terminal) {
        recent_terminal_.push_back(report->child_id);
        if (recent_terminal_.size() > kMaxTrackedChildren)
          recent_terminal_.pop_front();
      } else if (children_.size() < kMaxTrackedChildren) {
        children_[report->child_id] =
            ChildDeadline{0, now_ + client_.deadlines.terminal_report_ns, true};
      }
      return;
    }
    if (terminal) {
      children_.erase(it);
      recent_terminal_.push_back(report->child_id);
      if (recent_terminal_.size() > kMaxTrackedChildren)
        recent_terminal_.pop_front();
      return;
    }
    // First qualifying response observed; the terminal deadline starts at the first
    // accepted observation and duplicates never reset it.
    it->second.first_due = 0;
    if (!it->second.accepted) {
      it->second.accepted = true;
      it->second.terminal_due = now_ + client_.deadlines.terminal_report_ns;
    }
  } else if (const auto *reject = std::get_if<wire::Reject>(&payload)) {
    if (reject->child_id)
      children_.erase(*reject->child_id);
  }
}

// Request replay for the first uncovered interval, one active request per session.
void SessionReducer::maybe_request_replay(std::int64_t now) {
  if (replay_ || snapshot_ || !established_ || shutting_down_ || state_ == SessionState::failed ||
      state_ == SessionState::blocked_reconciliation || state_ == SessionState::disconnected ||
      state_ == SessionState::backoff)
    return;
  const auto upper = std::max(report_target_, highest_seen_);
  const auto prefix = covered_prefix();
  if (prefix >= upper)
    return;
  const auto first = prefix + 1;
  auto last = upper;
  auto next = std::upper_bound(covered_.begin(), covered_.end(), std::pair{first, UINT64_MAX});
  if (next != covered_.end() && next->first - 1 < last)
    last = next->first - 1;
  if (episode_deadline_ == 0)
    episode_deadline_ = now + client_.deadlines.recovery_episode_ns;
  replay_ = Replay{next_request(), first, last};
  if (state_ == SessionState::ready_new)
    transition(SessionState::quiesced_recovery, Reason::sequence_gap);
  SessionOutput out;
  out.kind = OutputKind::propose_control;
  out.control = ControlKind::replay;
  out.request_id = replay_->request;
  out.first = first;
  out.last = last;
  out.max_records = 1024;
  emit(std::move(out));
}

// Whether two recovery cuts name the identical session, epoch, command frontier,
// report inclusion and account revision. Every field is identity: a cut that differs in
// any of them describes a different account state.
bool same_recovery_cut(const wire::RecoveryCut &a, const wire::RecoveryCut &b) noexcept {
  return a.session_id == b.session_id && a.session_epoch == b.session_epoch &&
         a.applied_command_seq == b.applied_command_seq &&
         a.included_report_seq == b.included_report_seq && a.account_revision == b.account_revision;
}

// Whether a scalar (single-session) snapshot may replace this session's account. A
// shared account needs one account-wide vector cut (spec §12.3), which no admitted
// profile provides yet.
bool SessionReducer::scalar_snapshot_permitted() const noexcept {
  return !session_.account_shared || session_.account_vector_recovery;
}

// Begin one bounded account-snapshot episode.
void SessionReducer::start_snapshot(std::int64_t now, Reason why) {
  if (snapshot_ || state_ == SessionState::failed)
    return;
  if (!scalar_snapshot_permitted()) {
    // Fail closed: never request (and so never install) a scalar replacement of a
    // shared account. Commitments stay retained; report receipt continues.
    if (state_ != SessionState::blocked_reconciliation) {
      replay_.reset();
      resume_pending_ = false;
      fault(Reason::shared_account_recovery_unavailable,
            "account snapshot needed but the account spans sessions and account-wide "
            "vector recovery is unavailable",
            false);
      transition(SessionState::blocked_reconciliation, Reason::shared_account_recovery_unavailable);
    }
    return;
  }
  replay_.reset();
  if (episode_deadline_ == 0 && now != 0)
    episode_deadline_ = now + client_.deadlines.recovery_episode_ns;
  snapshot_ = Snapshot{};
  snapshot_->request = next_request();
  snapshot_->assembly.emplace(client_.recovery_chunks, client_.recovery_bytes);
  transition(SessionState::snapshot_pending, why);
  SessionOutput out;
  out.kind = OutputKind::propose_control;
  out.control = ControlKind::account_snapshot;
  out.request_id = snapshot_->request;
  emit(std::move(out));
}

// Core-requested snapshot episode.
void SessionReducer::request_snapshot(std::int64_t now) {
  if (episode_deadline_ == 0)
    episode_deadline_ = now + client_.deadlines.recovery_episode_ns;
  start_snapshot(now, Reason::snapshot_required);
}

// Whether the session is in a state where completeness can permit resume.
bool SessionReducer::recovering_state() const noexcept {
  return state_ == SessionState::reconciling || state_ == SessionState::quiesced_recovery ||
         state_ == SessionState::quiesced;
}

// Emit reconciliation_complete once coverage, delivery and core application agree.
void SessionReducer::check_complete(std::int64_t) {
  if (!established_ || !recovering_state() || replay_ || snapshot_ || resume_pending_)
    return;
  const auto upper = std::max(report_target_, highest_seen_);
  if (covered_prefix() < upper || !buffered_.empty() || core_applied_ < delivered_through_)
    return;
  resume_pending_ = true;
  episode_deadline_ = 0;
  SessionOutput out;
  out.kind = OutputKind::reconciliation_complete;
  out.state = state_;
  out.original_sequence = core_applied_;
  emit(std::move(out));
}

// Start barrier: the session leaves CONFIGURED.
void SessionReducer::on_start(std::int64_t) {
  if (state_ == SessionState::configured)
    transition(SessionState::connecting, Reason::none);
}

// TCP connected on a fresh incarnation: handshake follows; no child frame can start.
void SessionReducer::on_connected(std::uint64_t incarnation, std::int64_t) {
  if (state_ == SessionState::failed || shutting_down_)
    return;
  incarnation_ = incarnation;
  physical_anchored_ = false;
  physical_high_ = 0;
  transition(SessionState::handshaking, Reason::none);
}

// Validate Ready, freeze the report target and start reconciliation.
void SessionReducer::on_ready(const wire::GatewayFrame &frame, std::uint64_t incarnation,
                              std::uint64_t local_frontier, std::int64_t now) {
  const auto verdict = validate_ready(session_, client_.deadlines, frame, local_frontier);
  if (verdict != Reason::none) {
    fault(verdict, "SessionReady failed identity/limit validation", true);
    return;
  }
  const auto &ready = std::get<wire::SessionReady>(frame.payload);
  // A report target below what was already delivered means the peer lost history.
  if (ready.latest_report_seq < delivered_through_) {
    fault(Reason::identity_mismatch, "Ready report target below delivered history", true);
    return;
  }
  established_ = true;
  epoch_ = frame.session_epoch;
  incarnation_ = incarnation;
  physical_anchored_ = false;
  physical_high_ = 0;
  ready_next_command_ = ready.next_command_seq;
  report_target_ = ready.latest_report_seq;
  resume_pending_ = false;
  transition(SessionState::reconciling, Reason::none);
  maybe_request_replay(now);
  check_complete(now);
}

// Handshake refusal at sequence zero: configuration/credential problems never retry blindly.
void SessionReducer::on_refused(const wire::GatewayFrame &, std::int64_t) {
  fault(Reason::handshake_refused, "gateway refused the handshake", true);
}

// The current attempt closed; preserve identities and commitments, choose next state.
void SessionReducer::on_closed(Reason reason, bool retryable, bool restart_required, bool exhausted,
                               std::uint64_t incarnation, std::int64_t) {
  if (incarnation != 0 && incarnation != incarnation_ && incarnation_ != 0)
    return; // an old attempt's close never changes the current session state
  // Outstanding requests rode the closed connection; they are re-proposed after resume.
  // The recovery episode deadline is deliberately kept: reconnects never renew it.
  replay_.reset();
  snapshot_.reset();
  resume_pending_ = false;
  physical_anchored_ = false;
  if (shutting_down_) {
    transition(SessionState::draining, reason);
    return;
  }
  if (state_ == SessionState::failed)
    return;
  if (restart_required)
    transition(SessionState::failed, reason);
  else if (exhausted)
    transition(SessionState::blocked_reconciliation, Reason::reconnect_exhausted);
  else if (retryable)
    transition(SessionState::backoff, reason);
  else
    transition(SessionState::disconnected, reason);
}

// Process one established positive frame through all three cursors.
void SessionReducer::on_frame(const wire::GatewayFrame &frame, std::span<const std::uint8_t> bytes,
                              std::uint64_t incarnation, std::uint32_t flags, std::int64_t now) {
  now_ = std::max(now_, now);
  if (state_ == SessionState::failed)
    return;
  if (!established_ || frame.session_epoch != epoch_ || frame.wire_sequence == 0 ||
      frame.run_id != session_.run_id || frame.endpoint_id != session_.endpoint) {
    fault(Reason::identity_mismatch, "frame identity outside the established session", true);
    return;
  }
  const auto sequence = frame.wire_sequence;
  const bool current = incarnation == incarnation_ && (flags & kFlagStaleIncarnation) == 0;
  // Physical receipt belongs to the current incarnation only; raw offsets and holes never
  // cross incarnations. The first positive frame anchors a resumed connection.
  if (current) {
    if (!physical_anchored_) {
      physical_anchored_ = true;
      physical_high_ = sequence;
    } else if (sequence > physical_high_ + 1) {
      if (state_ == SessionState::ready_new)
        transition(SessionState::quiesced_recovery, Reason::sequence_gap);
      physical_high_ = sequence;
    } else {
      physical_high_ = std::max(physical_high_, sequence);
    }
  }
  highest_seen_ = std::max(highest_seen_, sequence);
  const auto type = type_of(frame.payload);
  if (bytes.size() < kHeaderBytes) {
    fault(Reason::protocol_length, "frame shorter than header", true);
    return;
  }
  const auto body = bytes.subspan(kHeaderBytes);
  if (is_original_report_type(type)) {
    if (!accept_original(sequence, type, body, false))
      return;
    // The direct observation proves this position.
    cover(sequence, sequence);
    // Current-request recovery directives are acted on only from direct delivery; a
    // replayed old RecoveryRequired/Reject is a diagnostic of its original request.
    if (const auto *required = std::get_if<wire::RecoveryRequired>(&frame.payload)) {
      if (replay_ && required->request_id == replay_->request)
        start_snapshot(now, Reason::snapshot_required);
      else if (snapshot_ && required->request_id == snapshot_->request) {
        fault(Reason::recovery_history_missing, "account snapshot refused by gateway", false);
        snapshot_.reset();
        transition(SessionState::blocked_reconciliation, Reason::recovery_history_missing);
      }
    } else if (const auto *reject = std::get_if<wire::Reject>(&frame.payload)) {
      // An empty replay is answered with an ordinary rejection; it cannot prove an empty
      // interval, so account recovery is required (never parse the English detail).
      if (replay_ && reject->request_id && *reject->request_id == replay_->request)
        start_snapshot(now, Reason::snapshot_required);
      else if (snapshot_ && reject->request_id && *reject->request_id == snapshot_->request) {
        fault(Reason::recovery_history_missing, "account snapshot request rejected", false);
        snapshot_.reset();
        transition(SessionState::blocked_reconciliation, Reason::recovery_history_missing);
      }
    }
  } else if (std::holds_alternative<wire::Heartbeat>(frame.payload)) {
    cover(sequence, sequence);
  } else if (const auto *batch = std::get_if<wire::ReplayBatch>(&frame.payload)) {
    // The wrapper's own position is proven by its observation; it never waits for a
    // replay of itself.
    cover(sequence, sequence);
    handle_replay(*batch, now);
  } else if (const auto *chunk = std::get_if<wire::RecoverySnapshotChunk>(&frame.payload)) {
    cover(sequence, sequence);
    handle_snapshot_chunk(*chunk, now);
  } else {
    fault(Reason::protocol_type, "client-to-gateway or handshake type at positive sequence", true);
    return;
  }
  if (state_ == SessionState::failed)
    return;
  deliver_ready_reports();
  maybe_request_replay(now);
  check_complete(now);
}

// Validate and apply one replay page for the active request.
void SessionReducer::handle_replay(const wire::ReplayBatch &batch, std::int64_t now) {
  if (!replay_ || batch.request_id != replay_->request)
    return; // unsolicited or superseded: evidence only, never restarts a request
  const auto first = replay_->first, last = replay_->frozen_last;
  bool valid = batch.first_original_seq == first && batch.last_original_seq == last;
  std::uint64_t previous = 0;
  for (const auto &record : batch.records.value) {
    if (record.wire_sequence < first || record.wire_sequence > last ||
        record.wire_sequence <= previous || !is_original_report_type(record.type))
      valid = false;
    previous = record.wire_sequence;
  }
  if (!valid) {
    fault(Reason::protocol_body, "replay batch range/order/type invalid", false);
    start_snapshot(now, Reason::recovery_history_missing);
    return;
  }
  for (const auto &record : batch.records.value)
    if (!accept_original(record.wire_sequence, record.type, record.body.value, true))
      return;
  if (batch.complete) {
    // Exhaustive enumeration of retained material reports in [first, last].
    cover(first, last);
    replay_.reset();
    return;
  }
  if (batch.records.value.empty()) {
    // complete=false with no records proves nothing: ambiguous completeness.
    start_snapshot(now, Reason::recovery_history_missing);
    return;
  }
  const auto through = batch.records.value.back().wire_sequence;
  cover(first, through);
  if (through >= last) {
    replay_.reset();
    return;
  }
  // Next page: same frozen upper cut, fresh request ID, same episode deadline.
  replay_ = Replay{next_request(), through + 1, last};
  SessionOutput out;
  out.kind = OutputKind::propose_control;
  out.control = ControlKind::replay;
  out.request_id = replay_->request;
  out.first = replay_->first;
  out.last = last;
  out.max_records = 1024;
  emit(std::move(out));
}

// Stage one account-snapshot chunk; publish a candidate only when complete and valid.
void SessionReducer::handle_snapshot_chunk(const wire::RecoverySnapshotChunk &chunk, std::int64_t) {
  if (!snapshot_ || chunk.request_id != snapshot_->request || snapshot_->staged)
    return;
  if (chunk.cut.session_id != session_.session_id || chunk.cut.session_epoch != epoch_) {
    fault(Reason::identity_mismatch, "snapshot cut names another session", false);
    snapshot_.reset();
    transition(SessionState::blocked_reconciliation, Reason::recovery_history_missing);
    return;
  }
  if ((snapshot_->snapshot_id && *snapshot_->snapshot_id != chunk.snapshot_id) ||
      (snapshot_->cut && !same_recovery_cut(*snapshot_->cut, chunk.cut))) {
    fault(Reason::integrity_conflict, "snapshot chunk metadata differs from earlier chunks", true);
    return;
  }
  snapshot_->snapshot_id = chunk.snapshot_id;
  snapshot_->cut = chunk.cut;
  wire::Bytes metadata(chunk.snapshot_id.begin(), chunk.snapshot_id.end());
  put<std::uint64_t>(metadata, chunk.cut.session_epoch);
  put<std::uint64_t>(metadata, chunk.cut.applied_command_seq);
  put<std::uint64_t>(metadata, chunk.cut.included_report_seq);
  put<std::uint64_t>(metadata, chunk.cut.account_revision);
  const auto added =
      snapshot_->assembly->add(chunk.snapshot_id, chunk.chunk_index, chunk.chunk_count,
                               chunk.total_hash, chunk.content.value, metadata);
  if (!added) {
    if (added.error() == wire::Error::capacity) {
      fault(Reason::resource_exhausted, "snapshot exceeds admitted recovery bound", false);
      snapshot_.reset();
      transition(SessionState::blocked_reconciliation, Reason::resource_exhausted);
    } else {
      fault(Reason::integrity_conflict, "conflicting or invalid snapshot chunk", true);
    }
    return;
  }
  auto aggregate = snapshot_->assembly->complete();
  if (!aggregate) {
    if (aggregate.error() == wire::Error::need_more)
      return; // wait for more chunks; there is no gateway SnapshotComplete to await
    fault(Reason::integrity_conflict, "snapshot aggregate hash mismatch", true);
    return;
  }
  auto canonical = wire::validate_account_snapshot(aggregate.value(), session_.run_id, chunk.cut);
  if (!canonical) {
    fault(Reason::recovery_history_missing, "account snapshot failed validation", false);
    snapshot_.reset();
    transition(SessionState::blocked_reconciliation, Reason::recovery_history_missing);
    return;
  }
  snapshot_->staged = true;
  SessionOutput out;
  out.kind = OutputKind::recovery_candidate;
  out.canonical_snapshot = std::move(canonical.value());
  out.cut = chunk.cut;
  out.snapshot_id = chunk.snapshot_id;
  emit(std::move(out));
}

// Arm the first-report deadline from full submission.
void SessionReducer::on_submitted(const wire::Id &child, std::int64_t now) {
  now_ = std::max(now_, now);
  if (std::find(recent_terminal_.begin(), recent_terminal_.end(), child) != recent_terminal_.end())
    return;
  if (children_.size() >= kMaxTrackedChildren && !children_.count(child)) {
    fault(Reason::resource_exhausted, "report deadline table full", false);
    return;
  }
  auto &entry = children_[child];
  if (entry.first_due == 0 && !entry.accepted)
    entry.first_due = now + client_.deadlines.first_report_ns;
}

// Core applied delivered reports up to `original_sequence`.
bool SessionReducer::ack_applied(std::uint64_t original_sequence) {
  if (original_sequence > delivered_through_ || original_sequence < core_applied_)
    return false;
  core_applied_ = original_sequence;
  check_complete(0);
  return true;
}

// Whether an explicit core resume would be accepted now (no state change). The facade
// checks this before committing the resume directive to the safety lane, so a full lane
// leaves the reducer exactly as it was.
bool SessionReducer::resume_permitted() const noexcept {
  if (!resume_pending_ || !recovering_state())
    return false;
  const auto upper = std::max(report_target_, highest_seen_);
  return covered_prefix() >= upper && buffered_.empty() && core_applied_ >= delivered_through_ &&
         !replay_ && !snapshot_;
}

// Explicit core permission to open new orders after reconciliation.
bool SessionReducer::authorize_resume(std::int64_t) {
  if (!resume_permitted())
    return false;
  resume_pending_ = false;
  transition(SessionState::ready_new, Reason::none);
  return true;
}

// Install the staged snapshot at the core's single atomic cut. The core's cut must equal
// the staged candidate's complete RecoveryCut; any mismatch is refused with no state
// change, so the valid staged candidate stays available for a correct installation.
bool SessionReducer::install_snapshot(const wire::RecoveryCut &cut, std::int64_t now) {
  if (!snapshot_ || !snapshot_->staged || !snapshot_->cut ||
      !same_recovery_cut(*snapshot_->cut, cut) || !scalar_snapshot_permitted())
    return false;
  coverage_floor_ = std::max(coverage_floor_, cut.included_report_seq);
  // Buffered reports at or below the cut were included: evidence only. Successors above
  // it apply once in original order.
  while (!buffered_.empty() && buffered_.begin()->first <= cut.included_report_seq) {
    buffered_bytes_ -= buffered_.begin()->second.body.size();
    buffered_.erase(buffered_.begin());
  }
  delivered_through_ = std::max(delivered_through_, cut.included_report_seq);
  core_applied_ = std::max(core_applied_, cut.included_report_seq);
  report_target_ = std::max(report_target_, cut.included_report_seq);
  snapshot_.reset();
  transition(SessionState::reconciling, Reason::none);
  deliver_ready_reports();
  maybe_request_replay(now);
  check_complete(now);
  return true;
}

// A recovery control the reducer proposed could not be delivered within its bounded
// retry: the request it waits for will never arrive, so stop waiting and block (fail
// closed) instead of leaving the episode to look merely slow.
void SessionReducer::control_undeliverable(Reason reason, std::int64_t) {
  if (state_ == SessionState::failed || shutting_down_)
    return;
  replay_.reset();
  snapshot_.reset();
  resume_pending_ = false;
  episode_deadline_ = 0;
  fault(reason, "recovery control could not be enqueued on the safety lane", false);
  transition(SessionState::blocked_reconciliation, reason);
}

// Begin shutdown: no new starts; management continues.
void SessionReducer::begin_shutdown(std::int64_t) {
  shutting_down_ = true;
  resume_pending_ = false;
  if (state_ != SessionState::failed)
    transition(SessionState::quiesced_shutdown, Reason::shutdown);
}

// Final close after retirement accounting.
void SessionReducer::on_closed_final(std::int64_t) {
  transition(SessionState::closed, state_reason_);
}

// Evaluate ordered core timers; deadlines never extend on progress.
void SessionReducer::tick(std::int64_t now) {
  now_ = std::max(now_, now);
  if (episode_deadline_ != 0 && now >= episode_deadline_ &&
      (replay_ || snapshot_ || recovering_state())) {
    SessionOutput fired;
    fired.kind = OutputKind::deadline_fired;
    fired.reason = Reason::recovery_exhausted;
    fired.scheduled_ns = episode_deadline_;
    fired.fired_ns = now;
    emit(std::move(fired));
    episode_deadline_ = 0;
    replay_.reset();
    snapshot_.reset();
    resume_pending_ = false;
    transition(SessionState::blocked_reconciliation, Reason::recovery_exhausted);
  }
  for (auto &[child, entry] : children_) {
    for (auto *due : {&entry.first_due, &entry.terminal_due}) {
      if (*due <= 0 || now < *due)
        continue;
      SessionOutput fired;
      fired.kind = OutputKind::deadline_fired;
      fired.reason = Reason::report_timeout;
      fired.child_id = child;
      fired.has_child = true;
      fired.scheduled_ns = *due;
      fired.fired_ns = now;
      emit(std::move(fired));
      // One firing per deadline; the status request reduces uncertainty, never resolves it.
      SessionOutput status;
      status.kind = OutputKind::propose_control;
      status.control = ControlKind::status;
      status.request_id = next_request();
      status.child_id = child;
      status.has_child = true;
      emit(std::move(status));
      *due = 0;
    }
  }
}

// Hand the accumulated outputs to the facade.
std::vector<SessionOutput> SessionReducer::drain() {
  std::vector<SessionOutput> out;
  out.swap(outputs_);
  return out;
}

} // namespace atlas::order_gateway
