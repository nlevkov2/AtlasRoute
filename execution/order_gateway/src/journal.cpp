// Gateway journal recorder implementation; see journal.hpp for the contract.
//
// Ownership and assumptions
//   * Core thread only; the recorder never reads a clock (callers pass core active time)
//     and never performs I/O.
//   * Mapping is total over the ClientEvent kinds that carry evidence; purely derived
//     projections (reconciliation_complete, health latch echoes) are still recorded so a
//     replay can compare decisions, but no record invents a fact the event lacks.
//   * JSON is private to this file and used only for the diagnostic line encoding.
#include <atlas/order_gateway/journal.hpp>
#include <nlohmann/json.hpp>

namespace atlas::order_gateway {

// Stable spelling for diagnostics and the JSON line.
const char *journal_kind_name(JournalKind kind) noexcept {
  switch (kind) {
  case JournalKind::raw_frame:
    return "RAW_FRAME";
  case JournalKind::raw_tail:
    return "RAW_TAIL";
  case JournalKind::connected:
    return "CONNECTED";
  case JournalKind::closed:
    return "CLOSED";
  case JournalKind::retired:
    return "RETIRED";
  case JournalKind::progress:
    return "PROGRESS";
  case JournalKind::outcome:
    return "OUTCOME";
  case JournalKind::unsent:
    return "UNSENT";
  case JournalKind::control_outcome:
    return "CONTROL_OUTCOME";
  case JournalKind::authorization:
    return "AUTHORIZATION";
  case JournalKind::fence_request:
    return "FENCE_REQUEST";
  case JournalKind::fence_ack:
    return "FENCE_ACK";
  case JournalKind::fence_incomplete:
    return "FENCE_INCOMPLETE";
  case JournalKind::timer:
    return "TIMER";
  case JournalKind::coverage:
    return "COVERAGE";
  case JournalKind::snapshot_candidate:
    return "SNAPSHOT_CANDIDATE";
  case JournalKind::snapshot_install:
    return "SNAPSHOT_INSTALL";
  case JournalKind::readiness:
    return "READINESS";
  case JournalKind::fault:
    return "FAULT";
  case JournalKind::shutdown:
    return "SHUTDOWN";
  case JournalKind::report:
    return "REPORT";
  case JournalKind::duplicate:
    return "DUPLICATE";
  }
  return "UNKNOWN";
}

// Bind to immutable settings; the ring holds at most `capacity` records.
JournalRecorder::JournalRecorder(const ClientSettings &settings, std::size_t capacity,
                                 RawPolicy policy)
    : settings_(settings), capacity_(capacity == 0 ? 1 : capacity), policy_(policy) {}

// Common identity fields of a record.
JournalRecord JournalRecorder::base(JournalKind kind, std::uint8_t slot, std::int64_t now) const {
  JournalRecord r;
  r.kind = kind;
  r.run = settings_.run_id;
  r.boot = settings_.boot_id;
  r.session_slot = slot;
  r.active_ns = now;
  if (slot < settings_.sessions.size()) {
    r.session_id = settings_.sessions[slot].session_id;
    r.config_hash = settings_.sessions[slot].config_hash;
  }
  return r;
}

// Hash (always) and retain (by policy) received bytes.
void JournalRecorder::attach_raw(JournalRecord &record, const wire::Bytes &bytes) const {
  record.payload_length = bytes.size();
  record.payload_hash =
      sha256(std::string_view(reinterpret_cast<const char *>(bytes.data()), bytes.size()));
  if (policy_ == RawPolicy::retain)
    record.raw = bytes;
  else
    record.raw_redacted = !bytes.empty();
}

// Append, or drop and latch when full (never blocks the core).
void JournalRecorder::push(JournalRecord record) {
  if (ring_.size() >= capacity_) {
    ++dropped_;
    return;
  }
  record.sequence = ++next_sequence_;
  ring_.push_back(std::move(record));
}

// Map one ClientEvent to its journal record.
void JournalRecorder::on_event(const ClientEvent &e, std::int64_t now) {
  const auto kind = [&]() -> std::optional<JournalKind> {
    switch (e.kind) {
    case ClientEventKind::frame_observed:
      return JournalKind::raw_frame;
    case ClientEventKind::report:
      return JournalKind::report;
    case ClientEventKind::transport_outcome:
      return JournalKind::outcome;
    case ClientEventKind::unsent:
      return JournalKind::unsent;
    case ClientEventKind::control_outcome:
      return JournalKind::control_outcome;
    case ClientEventKind::progress:
      return JournalKind::progress;
    case ClientEventKind::session_transition:
      return JournalKind::readiness;
    case ClientEventKind::reconciliation_complete:
      return JournalKind::coverage;
    case ClientEventKind::recovery_candidate:
      return JournalKind::snapshot_candidate;
    case ClientEventKind::fence_ack:
      return JournalKind::fence_ack;
    case ClientEventKind::fence_incomplete:
      return JournalKind::fence_incomplete;
    case ClientEventKind::deadline_fired:
      return JournalKind::timer;
    case ClientEventKind::fault:
    case ClientEventKind::health_fault:
      return JournalKind::fault;
    case ClientEventKind::connected:
      return JournalKind::connected;
    case ClientEventKind::attempt_closed:
      return e.raw.empty() ? JournalKind::closed : JournalKind::raw_tail;
    case ClientEventKind::attempt_retired:
      return JournalKind::retired;
    case ClientEventKind::duplicate:
      return JournalKind::duplicate;
    case ClientEventKind::shutdown_ack:
      return JournalKind::shutdown;
    }
    return std::nullopt;
  }();
  if (!kind)
    return;
  auto r = base(*kind, e.session_slot, now);
  r.io_owner_sequence = e.io_owner_sequence;
  r.incarnation = e.incarnation;
  r.reason = e.reason;
  r.flags = e.flags;
  r.state = e.state;
  r.previous = e.previous;
  r.request = e.request_id;
  r.child = e.child_id;
  r.stream_begin = e.stream_begin;
  r.stream_end = e.stream_end;
  r.detail = e.detail;
  r.sequence_number = e.kind == ClientEventKind::report || e.kind == ClientEventKind::duplicate ||
                              e.kind == ClientEventKind::reconciliation_complete
                          ? e.original_sequence
                          : e.command_sequence;
  if (e.attempt) {
    r.attempt = e.attempt->id.bytes();
    r.child = e.attempt->child.bytes();
  }
  if (e.outcome) {
    r.outcome_kind = static_cast<std::uint8_t>(e.outcome->kind);
    if (e.outcome->successful_range) {
      r.stream_begin = e.outcome->successful_range->first;
      r.stream_end = e.outcome->successful_range->second;
    }
  }
  switch (e.kind) {
  case ClientEventKind::frame_observed:
  case ClientEventKind::attempt_closed:
    attach_raw(r, e.raw);
    break;
  case ClientEventKind::report:
    attach_raw(r, e.body); // canonical original representation
    break;
  case ClientEventKind::recovery_candidate: {
    const wire::Bytes canonical(e.canonical_snapshot.begin(), e.canonical_snapshot.end());
    r.payload_length = canonical.size();
    r.payload_hash = sha256(e.canonical_snapshot);
    r.sequence_number = e.cut.included_report_seq;
    r.generation = e.cut.account_revision;
    break;
  }
  case ClientEventKind::fence_ack:
  case ClientEventKind::fence_incomplete:
    r.generation = e.fence_generation;
    r.payload_length = e.fence_outcomes.size();
    break;
  case ClientEventKind::deadline_fired:
    r.stream_begin = static_cast<std::uint64_t>(e.scheduled_ns);
    r.stream_end = static_cast<std::uint64_t>(e.fired_ns);
    break;
  default:
    break;
  }
  push(std::move(r));
}

// Authorization publication (core decision; the client does not echo it).
void JournalRecorder::on_authorization(std::uint64_t revision, const AuthorizationView &view,
                                       std::int64_t now) {
  auto r = base(JournalKind::authorization, kMaxSessions, now);
  r.generation = revision;
  for (std::size_t k = 0; k < kMaxSessions; ++k)
    r.flags |= view.session_open[k] ? (1u << k) : 0u;
  r.flags |= view.run_open ? (1u << 8) : 0u;
  r.flags |= view.account_open ? (1u << 9) : 0u;
  std::uint64_t parents = 0;
  for (std::size_t k = 0; k < kParentSlots; ++k)
    parents |= view.parents[k].open ? (std::uint64_t{1} << k) : 0u;
  r.stream_begin = parents; // open parent-slot mask
  push(std::move(r));
}

// Fence request (core decision).
void JournalRecorder::on_fence_request(std::uint64_t generation, const FenceScope &scope,
                                       std::int64_t now) {
  auto r = base(JournalKind::fence_request, kMaxSessions, now);
  r.generation = generation;
  r.flags = scope.session_mask | (scope.run ? (1u << 8) : 0u);
  r.stream_begin = scope.parent_mask;
  push(std::move(r));
}

// Snapshot installation decision at the core's cut.
void JournalRecorder::on_snapshot_install(std::uint8_t slot, const wire::RecoveryCut &cut,
                                          bool accepted, std::int64_t now) {
  auto r = base(JournalKind::snapshot_install, slot, now);
  r.sequence_number = cut.included_report_seq;
  r.generation = cut.account_revision;
  r.stream_begin = cut.applied_command_seq;
  r.stream_end = cut.session_epoch;
  r.reason = accepted ? Reason::none : Reason::identity_mismatch;
  push(std::move(r));
}

// Hand the oldest records to a writer.
std::size_t JournalRecorder::drain(std::vector<JournalRecord> &out, std::size_t max) {
  std::size_t moved = 0;
  while (moved < max && !ring_.empty()) {
    out.push_back(std::move(ring_.front()));
    ring_.pop_front();
    ++moved;
  }
  return moved;
}

// Canonical diagnostic encoding (nlohmann objects sort keys; dump() is compact).
std::string JournalRecorder::to_json_line(const JournalRecord &r) {
  nlohmann::json j = {{"schema", std::string(kGatewayJournalSchema)},
                      {"kind", journal_kind_name(r.kind)},
                      {"sequence", std::to_string(r.sequence)},
                      {"io_owner_sequence", std::to_string(r.io_owner_sequence)},
                      {"run_id", id_hex(r.run)},
                      {"boot_id", id_hex(r.boot)},
                      {"config_hash", hash_hex(ContentHash{r.config_hash})},
                      {"session_slot", r.session_slot},
                      {"session_id", id_hex(r.session_id)},
                      {"incarnation", std::to_string(r.incarnation)},
                      {"attempt_id", id_hex(r.attempt)},
                      {"child_id", id_hex(r.child)},
                      {"request_id", id_hex(r.request)},
                      {"active_ns", std::to_string(r.active_ns)},
                      {"reason", reason_name(r.reason)},
                      {"flags", r.flags},
                      {"sequence_number", std::to_string(r.sequence_number)},
                      {"stream_begin", std::to_string(r.stream_begin)},
                      {"stream_end", std::to_string(r.stream_end)},
                      {"outcome_kind", r.outcome_kind},
                      {"generation", std::to_string(r.generation)},
                      {"state", session_state_name(r.state)},
                      {"payload_sha256", hash_hex(r.payload_hash)},
                      {"payload_length", std::to_string(r.payload_length)},
                      {"raw_redacted", r.raw_redacted},
                      {"detail", r.detail}};
  return j.dump();
}

} // namespace atlas::order_gateway
