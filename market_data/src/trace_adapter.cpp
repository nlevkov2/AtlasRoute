// Canonical receiver journal payload construction and replay reconstruction.
//
// Purpose and responsibilities
//   Implement `ReceiverTraceAdapter`: build the three closed payload variants as
//   canonical JSON, frame them into version-two physical records, and read a complete
//   file back into replay inputs and recorded assertions.
//
// Role in the architecture
//   The only place that knows the payload field spellings. Keeping it in one
//   translation unit means the writer and the reader cannot disagree about a field, and
//   a schema change shows up as one compile error rather than two silent halves.
//
// Ownership and assumptions
//   * Every payload is validated against its trusted closed schema before it is framed,
//     so a malformed row can never be written.
//   * Canonical JSON here means compact UTF-8 with keys sorted by unsigned byte order
//     and no trailing newline. The helpers below emit sorted keys by construction.
//   * Replay reconstructs inputs, not JSON. An inline hex and a raw-span representation
//     of the same bytes replay identically while staying distinguishable in the export,
//     which is why the reader resolves both to bytes.
//   * Outcome rows carry the admission time of the input that caused them as their
//     `emitted_at`, never a fresh host clock reading. That makes the whole record
//     sequence a deterministic function of the recorded inputs, which is what lets
//     replay require an exact match of every logical record instead of a sample.
//   * `JournalSink` writes through a `JournalOutput` (a file in the runner, a failing
//     fake in tests) and treats a refused record, a failed write, flush or close alike:
//     the journal is not whole. `seal_journal` turns a finalization failure into an
//     unsuccessful verdict with INCOMPLETE traces.
#include <algorithm>
#include <atlas/market_data/trace_adapter.hpp>
#include <chrono>
#include <fstream>
#include <iostream>
#include <map>
#include <nlohmann/json.hpp>
#include <utility>

namespace atlas::market_data {
namespace {
using Json = nlohmann::json;

// Render one canonical JSON object with keys sorted by unsigned byte order.
std::string object(std::vector<std::pair<std::string, std::string>> fields) {
  std::sort(fields.begin(), fields.end(),
            [](const auto &a, const auto &b) { return a.first < b.first; });
  std::string out = "{";
  bool first = true;
  for (const auto &[key, value] : fields) {
    if (!first)
      out += ',';
    first = false;
    out += '"';
    out += key;
    out += "\":";
    out += value;
  }
  out += '}';
  return out;
}

// Render a canonical JSON string literal. The value domains here are hashes, canonical
// numbers, stable codes and numeric addresses, so only the two structural characters
// can need escaping.
std::string text(std::string_view value) {
  std::string out = "\"";
  for (const char character : value) {
    if (character == '"' || character == '\\')
      out += '\\';
    out += character;
  }
  out += '"';
  return out;
}

// Render a canonical JSON array from already canonical elements.
std::string array(const std::vector<std::string> &values) {
  std::string out = "[";
  for (std::size_t i = 0; i < values.size(); ++i) {
    if (i != 0)
      out += ',';
    out += values[i];
  }
  out += ']';
  return out;
}

// The receiver core's single monotonic clock instance and its epoch. Every stamp the
// core produces is a reading of this instance, which is why an incomplete reading is
// completed with these values rather than with zeros.
constexpr std::uint32_t kCoreClockId = 3;
constexpr std::uint64_t kCoreClockEpoch = 1;

// Read this process's own monotonic clock.
//

// Render one canonical decimal counter string.
std::string counter(std::uint64_t value) { return text(std::to_string(value)); }

// Render the stable name of a clock domain.
const char *domain_name(contracts::ClockDomain domain) noexcept {
  switch (domain) {
  case contracts::ClockDomain::local_monotonic:
    return "LOCAL_MONOTONIC";
  case contracts::ClockDomain::utc_realtime:
    return "UTC_REALTIME";
  case contracts::ClockDomain::exchange_reported:
    return "EXCHANGE_REPORTED";
  case contracts::ClockDomain::virtual_logical:
    return "VIRTUAL_LOGICAL";
  }
  return "LOCAL_MONOTONIC";
}

// Render one ClockStamp in its shared canonical projection.
//
// An absent optional mapping is omitted rather than written as null, and copied source
// times are never passed off as the core's own applied time.
std::string clock_stamp(const contracts::ClockStamp &stamp, const ReceiverJournalIdentity &on) {
  // A clock reading is only meaningful together with the identity of the clock instance
  // it was read from: its host, its boot, its clock and that clock's epoch. The receiver
  // core reads exactly one such instance, so a stamp handed over with those fields unset
  // is an incomplete reading of that same clock, and the run's identity is attached here
  // rather than written out as a zero identity. A stamp that already names a host, boot,
  // clock or epoch — a time copied from a source clock, for instance — keeps its own, so
  // a foreign reading is never relabelled as the core's.
  const auto host = stamp.host.valid() ? stamp.host : on.host;
  const auto boot = stamp.boot.valid() ? stamp.boot : on.boot;
  const auto clock = stamp.clock_id != 0 ? stamp.clock_id : kCoreClockId;
  const auto epoch = stamp.epoch.value() != 0 ? stamp.epoch.value() : kCoreClockEpoch;
  std::vector<std::pair<std::string, std::string>> fields{
      {"boot_id", text(boot.hex())},       {"clock_epoch", counter(epoch)},
      {"clock_id", std::to_string(clock)}, {"domain", text(domain_name(stamp.domain))},
      {"host_id", text(host.hex())},       {"value_ns", text(std::to_string(stamp.value_ns))}};
  if (stamp.mapping)
    fields.emplace_back("mapping_id", text(stamp.mapping->hex()));
  return object(std::move(fields));
}

// Render one ConnectionRef: the core host/boot that owned the socket, the connection
// incarnation and both numeric endpoints.
std::string connection_ref(const RecoveryConnection &connection,
                           const ReceiverJournalIdentity &on) {
  return object({{"boot_id", text(on.boot.hex())},
                 {"host_id", text(on.host.hex())},
                 {"incarnation", counter(connection.incarnation)},
                 {"local_address", text(connection.local_address)},
                 {"local_port", std::to_string(connection.local_port)},
                 {"peer_address", text(connection.peer_address)},
                 {"peer_port", std::to_string(connection.peer_port)},
                 {"protocol", text("TCP")}});
}

// Render retained bytes in the inline hexadecimal representation.
//
// The raw-span alternative names an artifact and a half-open range instead; both are
// storage for the same logical bytes and replay resolves either to those bytes.
std::string retained_bytes(const std::vector<std::uint8_t> &payload) {
  static constexpr char kDigits[] = "0123456789abcdef";
  std::string hex;
  hex.reserve(payload.size() * 2);
  for (const auto byte : payload) {
    hex += kDigits[byte >> 4];
    hex += kDigits[byte & 0x0f];
  }
  return object(
      {{"hex", text(hex)},
       {"length", std::to_string(payload.size())},
       {"sha256", text(hash_hex(sha256(std::string_view(
                      reinterpret_cast<const char *>(payload.data()), payload.size()))))}});
}

// Decode an inline hexadecimal retained-bytes value.
std::optional<std::vector<std::uint8_t>> from_hex(std::string_view hex) {
  if (hex.size() % 2 != 0)
    return std::nullopt;
  std::vector<std::uint8_t> out;
  out.reserve(hex.size() / 2);
  const auto nibble = [](char character) -> int {
    if (character >= '0' && character <= '9')
      return character - '0';
    if (character >= 'a' && character <= 'f')
      return character - 'a' + 10;
    return -1;
  };
  for (std::size_t i = 0; i < hex.size(); i += 2) {
    const auto high = nibble(hex[i]), low = nibble(hex[i + 1]);
    if (high < 0 || low < 0)
      return std::nullopt;
    out.push_back(static_cast<std::uint8_t>(high * 16 + low));
  }
  return out;
}

// Render the stable registry name of a timer kind.
const char *timer_name(TimerKind kind) noexcept { return timer_kind_name(kind); }

// Parse a timer kind from its registry name.
std::optional<TimerKind> timer_from(std::string_view name) noexcept {
  if (name == "AB_REPAIR")
    return TimerKind::ab_repair;
  if (name == "EVENT_TIMEOUT")
    return TimerKind::event_timeout;
  if (name == "AUX_FRESHNESS")
    return TimerKind::auxiliary_freshness;
  if (name == "RECOVERY_ATTEMPT")
    return TimerKind::recovery_attempt;
  if (name == "RETRY_BACKOFF")
    return TimerKind::retry_backoff;
  if (name == "DRAIN")
    return TimerKind::drain;
  return std::nullopt;
}

// Parse one selection classification from its registry name.
std::optional<SelectionClass> selection_from(std::string_view name) noexcept {
  if (name == "SELECTED")
    return SelectionClass::selected;
  if (name == "EQUIVALENT")
    return SelectionClass::equivalent;
  if (name == "CONFLICT")
    return SelectionClass::conflict;
  if (name == "FUTURE_BUFFERED")
    return SelectionClass::future_buffered;
  if (name == "LATE_UNVERIFIABLE")
    return SelectionClass::late_unverifiable;
  if (name == "COVERED_LATE_EQUIVALENT")
    return SelectionClass::covered_late_equivalent;
  if (name == "COVERED_LATE_UNVERIFIABLE")
    return SelectionClass::covered_late_unverifiable;
  if (name == "AUX_DISCARDED_LATE")
    return SelectionClass::aux_discarded_late;
  return std::nullopt;
}

// Parse one comparison outcome from its registry name.
std::optional<ComparisonClass> comparison_from(std::string_view name) noexcept {
  if (name == "EXACT_EQUAL")
    return ComparisonClass::exact_equal;
  if (name == "DIFFERENT")
    return ComparisonClass::different;
  if (name == "UNAVAILABLE")
    return ComparisonClass::unavailable;
  if (name == "NOT_APPLICABLE")
    return ComparisonClass::not_applicable;
  return std::nullopt;
}

// Render one ChannelCut in its shared canonical projection.
std::string channel_cut(const contracts::ChannelCut &cut) {
  return object({{"channel_epoch", counter(cut.epoch.value())},
                 {"channel_id", std::to_string(cut.channel.value())},
                 {"event_ordinal", counter(cut.event_ordinal)},
                 {"message_ordinal", std::to_string(cut.message_ordinal)},
                 {"packet_sequence", counter(cut.packet.value())}});
}

// Render the stable name of a validity value.
const char *validity_name(contracts::Validity value) noexcept {
  switch (value) {
  case contracts::Validity::valid:
    return "VALID";
  case contracts::Validity::stale:
    return "STALE";
  case contracts::Validity::invalid:
    return "INVALID";
  }
  return "INVALID";
}

// Render the stable name of a synchronization state.
const char *synchronization_name(contracts::SynchronizationState value) noexcept {
  switch (value) {
  case contracts::SynchronizationState::unsynchronized:
    return "UNSYNCHRONIZED";
  case contracts::SynchronizationState::live:
    return "LIVE";
  case contracts::SynchronizationState::gap_detected:
    return "GAP_DETECTED";
  case contracts::SynchronizationState::snapshot_pending:
    return "SNAPSHOT_PENDING";
  case contracts::SynchronizationState::applying_successors:
    return "APPLYING_SUCCESSORS";
  case contracts::SynchronizationState::failed:
    return "FAILED";
  }
  return "UNSYNCHRONIZED";
}

// Render the stable name of a completeness value.
const char *completeness_name(contracts::Completeness value) noexcept {
  switch (value) {
  case contracts::Completeness::complete:
    return "COMPLETE";
  case contracts::Completeness::incomplete:
    return "INCOMPLETE";
  case contracts::Completeness::unknown:
    return "UNKNOWN";
  }
  return "UNKNOWN";
}

// Normalize a reason into the stable code form, defaulting when one is absent.
std::string reason_code(const std::string &reason, const char *fallback) {
  if (reason.empty())
    return text(fallback);
  for (const char character : reason)
    if (!((character >= 'A' && character <= 'Z') || (character >= '0' && character <= '9') ||
          character == '_'))
      return text(fallback);
  return text(reason);
}

} // namespace

// Return the stable spelling used in journals, evidence and tests.
const char *trace_error_name(TraceError error) noexcept {
  switch (error) {
  case TraceError::none:
    return "NONE";
  case TraceError::identity:
    return "IDENTITY";
  case TraceError::payload:
    return "PAYLOAD";
  case TraceError::framing:
    return "FRAMING";
  case TraceError::counter_exhausted:
    return "COUNTER_EXHAUSTED";
  case TraceError::replay_mismatch:
    return "REPLAY_MISMATCH";
  case TraceError::incomplete:
    return "INCOMPLETE";
  }
  return "TRACE_UNKNOWN";
}

// Construct an adapter bound to one run's identities.
Result<std::unique_ptr<ReceiverTraceAdapter>, TraceFault>
ReceiverTraceAdapter::create(ReceiverJournalIdentity identity) {
  using Failure = Result<std::unique_ptr<ReceiverTraceAdapter>, TraceFault>;
  if (!identity.run.valid() || !identity.host.valid() || !identity.boot.valid() ||
      identity.io_producer.value() == 0 || identity.core_producer.value() == 0 ||
      identity.io_producer == identity.core_producer)
    return Failure::failure(
        {TraceError::identity, "run, host, boot and two producers required", 0});
  if (!parse_hash(hash_hex(identity.effective_hash)))
    return Failure::failure({TraceError::identity, "receiver effective hash required", 0});
  auto adapter = std::unique_ptr<ReceiverTraceAdapter>(new ReceiverTraceAdapter());
  adapter->identity_ = identity;
  return adapter;
}

// Return the exact version-two header of the core producer's file.
Result<wire::Bytes, TraceFault> ReceiverTraceAdapter::core_header() const {
  wire::ReceiverJournalHeader header;
  header.run_id = identity_.run.bytes();
  header.host_id = identity_.host.bytes();
  header.boot_id = identity_.boot.bytes();
  header.producer_id = identity_.core_producer.value();
  header.config_hash = identity_.effective_hash.bytes;
  auto encoded = wire::encode(header);
  if (!encoded)
    return Result<wire::Bytes, TraceFault>::failure(
        {TraceError::framing, wire::error_name(encoded.error()), 0});
  return encoded.value();
}

// Return the exact version-two header of the I/O producer's file.
Result<wire::Bytes, TraceFault> ReceiverTraceAdapter::io_header() const {
  wire::ReceiverJournalHeader header;
  header.run_id = identity_.run.bytes();
  header.host_id = identity_.host.bytes();
  header.boot_id = identity_.boot.bytes();
  header.producer_id = identity_.io_producer.value();
  header.config_hash = identity_.effective_hash.bytes;
  auto encoded = wire::encode(header);
  if (!encoded)
    return Result<wire::Bytes, TraceFault>::failure(
        {TraceError::framing, wire::error_name(encoded.error()), 0});
  return encoded.value();
}

// Build and frame one logical record, allocating its owner sequence and identity.
Result<std::vector<wire::Bytes>, TraceFault>
ReceiverTraceAdapter::emit(wire::ReceiverRecordType type, const std::string &payload) {
  using Failure = Result<std::vector<wire::Bytes>, TraceFault>;
  const auto schema = wire::receiver_schema_for(type);
  if (!schema)
    return Failure::failure({TraceError::payload, "unpaired record type", input_ordinal_});
  const wire::Bytes json(payload.begin(), payload.end());
  // Validate against the trusted closed schema before framing, so a malformed row can
  // never reach a journal file.
  auto validated = wire::validate_receiver_journal_json(*schema, json);
  if (!validated)
    return Failure::failure({TraceError::payload,
                             std::string(wire::receiver_record_name(type)) + " payload refused: " +
                                 wire::error_name(validated.error()) + " in " + payload,
                             input_ordinal_});
  if (owner_sequence_ == UINT64_MAX)
    return Failure::failure(
        {TraceError::counter_exhausted, "journal owner sequence exhausted", input_ordinal_});
  ++owner_sequence_;
  auto record_id = CommandId::generated(identity_.core_producer.value(), owner_sequence_);
  if (!record_id)
    return Failure::failure(
        {TraceError::counter_exhausted, "record identity exhausted", input_ordinal_});
  wire::ReceiverJournalRecord record;
  record.owner_sequence = owner_sequence_;
  record.record_id = record_id.value().bytes();
  record.type = type;
  record.schema_kind = *schema;
  record.canonical_json = json;
  // Captured payloads are normalized exactly as `read` normalizes recorded ones, so a
  // comparison sees the same canonical spelling on both sides.
  if (capture_)
    capture_->push_back({type, Json::parse(payload).dump()});
  auto framed = wire::encode_receiver_journal_record(record);
  if (!framed)
    return Failure::failure(
        {TraceError::framing, wire::error_name(framed.error()), input_ordinal_});
  return framed.value();
}

// Record one datagram input and return its physical records.
Result<std::vector<wire::Bytes>, TraceFault>
ReceiverTraceAdapter::record(const DatagramInput &input) {
  using Failure = Result<std::vector<wire::Bytes>, TraceFault>;
  if (input_ordinal_ == UINT64_MAX)
    return Failure::failure({TraceError::counter_exhausted, "input ordinal exhausted", 0});
  ++input_ordinal_;
  auto input_id = CommandId::generated(identity_.core_producer.value(), input_ordinal_);
  if (!input_id)
    return Failure::failure(
        {TraceError::counter_exhausted, "input identity exhausted", input_ordinal_});
  const auto data =
      object({{"bytes", retained_bytes(input.payload)},
              {"channel_epoch", counter(input.epoch.value())},
              {"channel_id", std::to_string(input.channel.value())},
              {"complete", input.complete ? "true" : "false"},
              {"final_byte", clock_stamp(input.applied_at, identity_)},
              {"first_byte", clock_stamp(input.applied_at, identity_)},
              {"ingress_loss_generation", counter(input.ingress_loss_generation)},
              // No kernel receive stamp and no original length are available from the
              // application socket path, so both carry an explicit reason instead of a zero.
              {"kernel_unavailable_reason", text("KERNEL_STAMP_UNAVAILABLE")},
              {"local_address", text("127.0.0.1")},
              {"local_port", std::to_string(1)},
              {"observation_id", text(input.observation.hex())},
              {"original_length_unavailable_reason", text("ORIGINAL_LENGTH_UNAVAILABLE")},
              {"path", text(input.path == contracts::ObservationPath::a ? "A" : "B")},
              {"peer_address", text("127.0.0.1")},
              {"peer_port", std::to_string(1)},
              {"raw_span_id", text(input.raw_span.hex())},
              {"receive_ordinal", counter(input.receive_ordinal)},
              {"socket_generation", counter(input.socket_generation)},
              // UDP has no observed wire first-bit time, so the shared application completion
              // is labelled explicitly rather than presented as NIC ingress.
              {"timestamp_method", text("APPLICATION_DATAGRAM_COMPLETION")}});
  last_applied_ = input.applied_at;
  const auto payload =
      object({{"applied_at", clock_stamp(input.applied_at, identity_)},
              {"data", data},
              {"input_id", text(input_id.value().hex())},
              {"input_ordinal", counter(input_ordinal_)},
              {"kind", text("NATIVE_DATAGRAM")},
              {"receiver_effective_hash", text(hash_hex(identity_.effective_hash))},
              {"run_id", text(identity_.run.hex())},
              {"schema_version", text("atlas-md-receiver-journal/1")}});
  return emit(wire::ReceiverRecordType::receiver_input, payload);
}

// Record one timer firing.
Result<std::vector<wire::Bytes>, TraceFault> ReceiverTraceAdapter::record(const TimerFired &input) {
  using Failure = Result<std::vector<wire::Bytes>, TraceFault>;
  if (input_ordinal_ == UINT64_MAX)
    return Failure::failure({TraceError::counter_exhausted, "input ordinal exhausted", 0});
  ++input_ordinal_;
  auto input_id = CommandId::generated(identity_.core_producer.value(), input_ordinal_);
  if (!input_id)
    return Failure::failure(
        {TraceError::counter_exhausted, "input identity exhausted", input_ordinal_});
  std::vector<std::pair<std::string, std::string>> data{
      {"fired", clock_stamp(input.fired, identity_)},
      {"processing_generation", counter(input.processing_generation)},
      {"scheduled", clock_stamp(input.scheduled, identity_)},
      {"timer_id", text(input.timer.hex())},
      {"timer_kind", text(timer_name(input.kind))}};
  // The drain timer is not scoped to a stream; every other kind is.
  if (input.kind != TimerKind::drain) {
    if (!input.channel || !input.epoch)
      return Failure::failure(
          {TraceError::payload, "a scoped timer requires its stream", input_ordinal_});
    data.emplace_back("channel_id", std::to_string(input.channel->value()));
    data.emplace_back("channel_epoch", counter(input.epoch->value()));
  }
  // Attempt and backoff timers name the recovery attempt they belong to; every other
  // kind is forbidden to carry one.
  const bool attempt_timer =
      input.kind == TimerKind::recovery_attempt || input.kind == TimerKind::retry_backoff;
  if (attempt_timer != input.attempt.has_value())
    return Failure::failure(
        {TraceError::payload, "an attempt id belongs exactly to attempt timers", input_ordinal_});
  if (input.attempt)
    data.emplace_back("attempt_id", text(input.attempt->hex()));
  last_applied_ = input.fired;
  const auto payload =
      object({{"applied_at", clock_stamp(input.fired, identity_)},
              {"data", object(std::move(data))},
              {"input_id", text(input_id.value().hex())},
              {"input_ordinal", counter(input_ordinal_)},
              {"kind", text("TIMER_FIRED")},
              {"receiver_effective_hash", text(hash_hex(identity_.effective_hash))},
              {"run_id", text(identity_.run.hex())},
              {"schema_version", text("atlas-md-receiver-journal/1")}});
  return emit(wire::ReceiverRecordType::receiver_input, payload);
}

// Record one ingress-loss latch publication.
Result<std::vector<wire::Bytes>, TraceFault>
ReceiverTraceAdapter::record(const IngressFault &input) {
  using Failure = Result<std::vector<wire::Bytes>, TraceFault>;
  if (input_ordinal_ == UINT64_MAX)
    return Failure::failure({TraceError::counter_exhausted, "input ordinal exhausted", 0});
  ++input_ordinal_;
  auto input_id = CommandId::generated(identity_.core_producer.value(), input_ordinal_);
  if (!input_id)
    return Failure::failure(
        {TraceError::counter_exhausted, "input identity exhausted", input_ordinal_});
  std::vector<std::pair<std::string, std::string>> data{
      {"lost_observations", counter(std::max<std::uint64_t>(input.lost_observations, 1))},
      {"loss_generation", counter(input.loss_generation)},
      {"observed_at", clock_stamp(input.observed_at, identity_)},
      {"reason", reason_code(input.reason, "INGRESS_LOSS")},
      {"receive_ordinal", counter(std::max<std::uint64_t>(input.receive_ordinal, 1))},
      {"scope", text(input.all_selected ? "ALL_SELECTED" : "STREAM")}};
  if (!input.all_selected) {
    if (!input.channel || !input.epoch)
      return Failure::failure(
          {TraceError::payload, "a stream-scoped loss requires its stream", input_ordinal_});
    data.emplace_back("channel_id", std::to_string(input.channel->value()));
    data.emplace_back("channel_epoch", counter(input.epoch->value()));
  }
  // A header that could not be verified is recorded only when one was actually
  // readable; no sequence is manufactured when it was not.
  if (input.highest_header_observed)
    data.emplace_back("highest_header_observed", counter(*input.highest_header_observed));
  last_applied_ = input.observed_at;
  const auto payload =
      object({{"applied_at", clock_stamp(input.observed_at, identity_)},
              {"data", object(std::move(data))},
              {"input_id", text(input_id.value().hex())},
              {"input_ordinal", counter(input_ordinal_)},
              {"kind", text("INGRESS_FAULT")},
              {"receiver_effective_hash", text(hash_hex(identity_.effective_hash))},
              {"run_id", text(identity_.run.hex())},
              {"schema_version", text("atlas-md-receiver-journal/1")}});
  return emit(wire::ReceiverRecordType::receiver_input, payload);
}

// Record one explicit run barrier.
Result<std::vector<wire::Bytes>, TraceFault> ReceiverTraceAdapter::record(const RunBarrier &input) {
  using Failure = Result<std::vector<wire::Bytes>, TraceFault>;
  if (input_ordinal_ == UINT64_MAX)
    return Failure::failure({TraceError::counter_exhausted, "input ordinal exhausted", 0});
  ++input_ordinal_;
  auto input_id = CommandId::generated(identity_.core_producer.value(), input_ordinal_);
  if (!input_id)
    return Failure::failure(
        {TraceError::counter_exhausted, "input identity exhausted", input_ordinal_});
  // The barrier's own core admission time is recorded, because a START barrier's
  // freshness deadlines are measured from it and replay must measure them identically.
  last_applied_ = input.applied_at;
  const auto payload = object(
      {{"applied_at", clock_stamp(input.applied_at, identity_)},
       {"data", object({{"action", text(input.start ? "START" : "STOP")},
                        {"barrier_id", text(input.barrier.hex())},
                        {"reason", reason_code(input.reason, input.start ? "RUN_BARRIER_START"
                                                                         : "RUN_BARRIER_STOP")}})},
       {"input_id", text(input_id.value().hex())},
       {"input_ordinal", counter(input_ordinal_)},
       {"kind", text("RUN_BARRIER")},
       {"receiver_effective_hash", text(hash_hex(identity_.effective_hash))},
       {"run_id", text(identity_.run.hex())},
       {"schema_version", text("atlas-md-receiver-journal/1")}});
  return emit(wire::ReceiverRecordType::receiver_input, payload);
}

// Record one canonical selection as a deterministic assertion.
Result<std::vector<wire::Bytes>, TraceFault>
ReceiverTraceAdapter::record(const Selection &selection) {
  using Failure = Result<std::vector<wire::Bytes>, TraceFault>;
  if (input_ordinal_ == 0)
    return Failure::failure(
        {TraceError::payload, "a selection must refer to an admitted input", 0});
  std::vector<std::pair<std::string, std::string>> fields{
      {"classification", text(selection_class_name(selection.classification))},
      {"comparison", text(comparison_class_name(selection.comparison))},
      {"input_ordinal", counter(input_ordinal_)},
      {"observation_id", text(selection.observation.hex())},
      {"packet_key", object({{"channel_epoch", counter(selection.packet.reset.value())},
                             {"channel_id", std::to_string(selection.packet.channel.value())},
                             {"packet_sequence", counter(selection.packet.sequence.value())},
                             {"run_id", text(selection.packet.run.hex())}})},
      {"payload_sha256", text(hash_hex(selection.payload_sha256))},
      {"processing_generation", counter(selection.processing_generation)},
      {"receiver_effective_hash", text(hash_hex(identity_.effective_hash))},
      {"run_id", text(identity_.run.hex())},
      {"schema_version", text("atlas-md-receiver-journal/1")}};
  // A compared observation is required exactly for the two byte-comparison outcomes
  // and forbidden otherwise; hash equality alone is never sufficient.
  const bool compares = selection.comparison == ComparisonClass::exact_equal ||
                        selection.comparison == ComparisonClass::different;
  if (compares != selection.compared.has_value())
    return Failure::failure({TraceError::payload,
                             "a compared observation belongs exactly to a byte comparison",
                             input_ordinal_});
  if (selection.compared)
    fields.emplace_back("compared_observation_id", text(selection.compared->hex()));
  // A chosen copy is named only when a canonical selected observation is actually
  // known; a covered first late observation has none to name.
  if (selection.chosen)
    fields.emplace_back("chosen_observation_id", text(selection.chosen->hex()));
  return emit(wire::ReceiverRecordType::receiver_selection, object(std::move(fields)));
}

// Record one availability change or invalidation.
Result<std::vector<wire::Bytes>, TraceFault>
ReceiverTraceAdapter::record(const AvailabilityChange &change, ChannelId channel) {
  std::vector<std::string> instruments;
  for (const auto &instrument : change.instruments)
    instruments.push_back(text(instrument.hex()));
  std::vector<std::pair<std::string, std::string>> data{
      {"available", change.available ? "true" : "false"},
      {"generation", counter(change.generation)},
      {"synchronization", text(synchronization_name(change.synchronization))},
      {"validity", text(validity_name(change.validity))}};
  // An absent last cut is honest startup, not a zero cut.
  if (change.last_cut)
    data.emplace_back("last_cut", channel_cut(*change.last_cut));
  const auto payload =
      object({{"channel_ids", array({std::to_string(channel.value())})},
              {"data", object(std::move(data))},
              {"emitted_at", clock_stamp(last_applied_, identity_)},
              {"input_ordinal", counter(std::max<std::uint64_t>(input_ordinal_, 1))},
              // An invalidation withdraws availability, so its result is never OK.
              {"instrument_ids", array(instruments)},
              {"kind", text(change.available ? "AVAILABILITY" : "INVALIDATION")},
              {"reason", reason_code(change.reason, "INVALIDATION")},
              {"receiver_effective_hash", text(hash_hex(identity_.effective_hash))},
              {"result", text(change.available ? "OK" : "REJECTED")},
              {"run_id", text(identity_.run.hex())},
              {"schema_version", text("atlas-md-receiver-journal/1")},
              {"trace_ids", array({})}});
  return emit(wire::ReceiverRecordType::receiver_outcome, payload);
}

// Record one committed immutable generation.
Result<std::vector<wire::Bytes>, TraceFault>
ReceiverTraceAdapter::record(const MarketGeneration &generation, bool availability_only) {
  // Only the changed views are referenced; a reader refreshes exactly those.
  std::map<std::string, std::pair<std::uint64_t, std::uint64_t>> views;
  for (const auto &view : generation.changed_views) {
    auto &entry = views[view.instrument.hex()];
    if (view.domain == contracts::BookDomain::explicit_book)
      entry.first = view.version;
    else
      entry.second = view.version;
  }
  std::vector<std::string> rows;
  for (const auto &[instrument, versions] : views)
    rows.push_back(
        object({{"explicit_version", counter(std::max<std::uint64_t>(versions.first, 1))},
                {"implied_version", counter(std::max<std::uint64_t>(versions.second, 1))},
                {"instrument_id", text(instrument)}}));
  std::vector<std::pair<std::string, std::string>> data{
      {"core_sequence", counter(generation.core_sequence.value())},
      {"lineage_epoch", counter(generation.lineage_epoch)},
      {"state_sha256", text(hash_hex(generation.state_digest))},
      {"views", array(rows)}};
  // An invalidation published before any complete event establishes no cut. The row says
  // so explicitly, because a zero cut would read as a real cut at channel zero.
  if (generation.cut.channel.value() == 0 || generation.cut.packet.value() == 0)
    data.emplace_back("no_cut_reason", text("NO_COMPLETE_EVENT_COMMITTED"));
  else
    data.emplace_back("cut", channel_cut(generation.cut));
  const auto payload =
      object({{"channel_ids", array({std::to_string(generation.channel.value())})},
              {"data", object(std::move(data))},
              {"emitted_at", clock_stamp(generation.commit_stamp, identity_)},
              {"input_ordinal", counter(std::max<std::uint64_t>(input_ordinal_, 1))},
              {"instrument_ids", array({})},
              {"kind", text("COMMIT")},
              {"reason", text(availability_only ? "AVAILABILITY_CHANGE" : "COMPLETE_EVENT_COMMIT")},
              {"receiver_effective_hash", text(hash_hex(identity_.effective_hash))},
              {"result", text("OK")},
              {"run_id", text(identity_.run.hex())},
              {"schema_version", text("atlas-md-receiver-journal/1")},
              {"trace_ids", array({})}});
  return emit(wire::ReceiverRecordType::receiver_outcome, payload);
}

// Record one recovery request.
Result<std::vector<wire::Bytes>, TraceFault>
ReceiverTraceAdapter::record(const RecoveryRequest &request) {
  std::vector<std::string> scope;
  for (const auto &instrument : request.scope)
    scope.push_back(text(instrument.hex()));
  std::vector<std::pair<std::string, std::string>> data{
      {"attempt_id", text(request.attempt.hex())},
      {"channel_epoch", counter(request.epoch.value())},
      {"channel_id", std::to_string(request.channel.value())},
      // The owner's own admitted mode. An owner that is not in the map has no admitted
      // recovery binding, which is recorded as unknown rather than as a mode it might
      // have had.
      {"mode", text(identity_.recovery_modes.contains(request.channel.value())
                        ? contracts::native_recovery_mode_name(
                              identity_.recovery_modes.at(request.channel.value()))
                        : "LAB_ALRC_NATIVE_CUT_UNKNOWN")},
      {"request_id", text(request.request.hex())},
      {"scope", array(scope)}};
  // An after_cut appears only when a complete recognized cut exists.
  if (request.after_cut)
    data.emplace_back("after_cut", channel_cut(*request.after_cut));
  const auto payload =
      object({{"channel_ids", array({std::to_string(request.channel.value())})},
              {"data", object(std::move(data))},
              {"emitted_at", clock_stamp(last_applied_, identity_)},
              {"input_ordinal", counter(std::max<std::uint64_t>(input_ordinal_, 1))},
              {"instrument_ids", array({})},
              {"kind", text("RECOVERY_REQUEST")},
              {"reason", reason_code(request.reason, "RECOVERY_REQUESTED")},
              {"receiver_effective_hash", text(hash_hex(identity_.effective_hash))},
              // A request stages nothing: no installed state is implied by it.
              {"result", text("STAGED")},
              {"run_id", text(identity_.run.hex())},
              {"schema_version", text("atlas-md-receiver-journal/1")},
              {"trace_ids", array({})}});
  return emit(wire::ReceiverRecordType::receiver_outcome, payload);
}

// Record one complete received ALRC frame as an ALRC_FRAME input.
Result<std::vector<wire::Bytes>, TraceFault>
ReceiverTraceAdapter::record(const RecoveryFrameInput &input) {
  using Failure = Result<std::vector<wire::Bytes>, TraceFault>;
  // A complete RX frame's span is exactly its retained bytes, at most one carrier.
  if (input.stream_end < input.stream_begin ||
      input.stream_end - input.stream_begin != input.bytes.size() || input.bytes.size() > 65536)
    return Failure::failure({TraceError::payload, "ALRC frame span must equal its bytes", 0});
  if (input_ordinal_ == UINT64_MAX)
    return Failure::failure({TraceError::counter_exhausted, "input ordinal exhausted", 0});
  ++input_ordinal_;
  auto input_id = CommandId::generated(identity_.core_producer.value(), input_ordinal_);
  if (!input_id)
    return Failure::failure(
        {TraceError::counter_exhausted, "input identity exhausted", input_ordinal_});
  const auto data = object({{"attempt_id", text(input.attempt.hex())},
                            {"bytes", retained_bytes(input.bytes)},
                            {"channel_epoch", counter(input.epoch.value())},
                            {"channel_id", std::to_string(input.channel.value())},
                            {"connection", connection_ref(input.connection, identity_)},
                            {"final_byte", clock_stamp(input.final_byte, identity_)},
                            {"first_byte", clock_stamp(input.first_byte, identity_)},
                            {"request_id", text(input.request.hex())},
                            {"stream_begin", counter(input.stream_begin)},
                            {"stream_end", counter(input.stream_end)}});
  last_applied_ = input.applied_at;
  const auto payload =
      object({{"applied_at", clock_stamp(input.applied_at, identity_)},
              {"data", data},
              {"input_id", text(input_id.value().hex())},
              {"input_ordinal", counter(input_ordinal_)},
              {"kind", text("ALRC_FRAME")},
              {"receiver_effective_hash", text(hash_hex(identity_.effective_hash))},
              {"run_id", text(identity_.run.hex())},
              {"schema_version", text("atlas-md-receiver-journal/1")}});
  return emit(wire::ReceiverRecordType::receiver_input, payload);
}

// Record one recovery transport outcome as a RECOVERY_TRANSPORT input.
Result<std::vector<wire::Bytes>, TraceFault>
ReceiverTraceAdapter::record(const RecoveryTransportInput &input) {
  using Failure = Result<std::vector<wire::Bytes>, TraceFault>;
  // A span and its bytes appear together and agree exactly; a failure with no bytes is
  // retained without a fabricated range.
  if (input.span) {
    if (input.span->second < input.span->first ||
        input.span->second - input.span->first != input.bytes.size() || input.bytes.size() > 65536)
      return Failure::failure({TraceError::payload, "transport span must equal its bytes", 0});
  } else if (!input.bytes.empty())
    return Failure::failure({TraceError::payload, "transport bytes require a span", 0});
  if (input_ordinal_ == UINT64_MAX)
    return Failure::failure({TraceError::counter_exhausted, "input ordinal exhausted", 0});
  ++input_ordinal_;
  auto input_id = CommandId::generated(identity_.core_producer.value(), input_ordinal_);
  if (!input_id)
    return Failure::failure(
        {TraceError::counter_exhausted, "input identity exhausted", input_ordinal_});
  std::vector<std::pair<std::string, std::string>> data{
      {"attempt_id", text(input.attempt.hex())},
      {"channel_epoch", counter(input.epoch.value())},
      {"channel_id", std::to_string(input.channel.value())},
      {"connection", connection_ref(input.connection, identity_)},
      {"event", text(transport_event_name(input.event))},
      {"observed_at", clock_stamp(input.observed_at, identity_)},
      {"reason", reason_code(input.reason, transport_event_name(input.event))},
      {"request_id", text(input.request.hex())}};
  if (input.span) {
    data.emplace_back("bytes", retained_bytes(input.bytes));
    data.emplace_back("stream_begin", counter(input.span->first));
    data.emplace_back("stream_end", counter(input.span->second));
  }
  last_applied_ = input.observed_at;
  const auto payload =
      object({{"applied_at", clock_stamp(input.observed_at, identity_)},
              {"data", object(std::move(data))},
              {"input_id", text(input_id.value().hex())},
              {"input_ordinal", counter(input_ordinal_)},
              {"kind", text("RECOVERY_TRANSPORT")},
              {"receiver_effective_hash", text(hash_hex(identity_.effective_hash))},
              {"run_id", text(identity_.run.hex())},
              {"schema_version", text("atlas-md-receiver-journal/1")}});
  return emit(wire::ReceiverRecordType::receiver_input, payload);
}

// Record what became of one recovery attempt or candidate as a RECOVERY_RESULT outcome.
Result<std::vector<wire::Bytes>, TraceFault>
ReceiverTraceAdapter::record(const RecoveryResult &result) {
  using Failure = Result<std::vector<wire::Bytes>, TraceFault>;
  const bool ok = result.result == RecoveryResultKind::ok;
  std::vector<std::pair<std::string, std::string>> data{
      {"attempt_id", text(result.attempt.hex())},
      {"processing_generation", counter(std::max<std::uint64_t>(result.processing_generation, 1))},
      {"request_id", text(result.request.hex())}};
  if (ok) {
    // Installation fields are required exactly for OK and forbidden otherwise.
    if (!result.source || !result.snapshot || !result.snapshot_sha256 || !result.snapshot_cut ||
        !result.cut_packet_message_count || !result.final_cut || !result.lineage_epoch ||
        !result.core_sequence || !result.state_sha256)
      return Failure::failure(
          {TraceError::payload, "an OK recovery result needs its installation", input_ordinal_});
    data.emplace_back("core_sequence", counter(*result.core_sequence));
    data.emplace_back("cut_packet_message_count", std::to_string(*result.cut_packet_message_count));
    data.emplace_back("final_cut", channel_cut(*result.final_cut));
    data.emplace_back("lineage_epoch", counter(*result.lineage_epoch));
    data.emplace_back("snapshot_cut", channel_cut(*result.snapshot_cut));
    data.emplace_back("snapshot_id", text(result.snapshot->hex()));
    data.emplace_back("snapshot_sha256", text(hash_hex(*result.snapshot_sha256)));
    data.emplace_back("snapshot_source", text(snapshot_source_name(*result.source)));
    data.emplace_back("state_sha256", text(hash_hex(*result.state_sha256)));
  }
  const auto payload =
      object({{"channel_ids", array({std::to_string(result.channel.value())})},
              {"data", object(std::move(data))},
              {"emitted_at", clock_stamp(last_applied_, identity_)},
              {"input_ordinal", counter(std::max<std::uint64_t>(input_ordinal_, 1))},
              {"instrument_ids", array({})},
              {"kind", text("RECOVERY_RESULT")},
              {"reason", reason_code(result.reason, recovery_result_name(result.result))},
              {"receiver_effective_hash", text(hash_hex(identity_.effective_hash))},
              {"result", text(recovery_result_name(result.result))},
              {"run_id", text(identity_.run.hex())},
              {"schema_version", text("atlas-md-receiver-journal/1")},
              {"trace_ids", array({})}});
  return emit(wire::ReceiverRecordType::receiver_outcome, payload);
}

// Record one auxiliary processing rebase as an AUX_REBASE outcome.
Result<std::vector<wire::Bytes>, TraceFault>
ReceiverTraceAdapter::record(const AuxiliaryRebase &rebase) {
  std::vector<std::pair<std::string, std::string>> data{
      {"abandoned_begin", counter(rebase.abandoned_begin)},
      {"abandoned_end", counter(rebase.abandoned_end)},
      {"channel_epoch", counter(rebase.epoch.value())},
      {"channel_id", std::to_string(rebase.channel.value())},
      {"processing_generation", counter(rebase.processing_generation)}};
  if (rebase.processing_next)
    data.emplace_back("processing_next", counter(*rebase.processing_next));
  const auto payload =
      object({{"channel_ids", array({std::to_string(rebase.channel.value())})},
              {"data", object(std::move(data))},
              {"emitted_at", clock_stamp(last_applied_, identity_)},
              {"input_ordinal", counter(std::max<std::uint64_t>(input_ordinal_, 1))},
              {"instrument_ids", array({})},
              {"kind", text("AUX_REBASE")},
              {"reason", text("AUX_GAP_EXPIRED")},
              {"receiver_effective_hash", text(hash_hex(identity_.effective_hash))},
              {"result", text("OK")},
              {"run_id", text(identity_.run.hex())},
              {"schema_version", text("atlas-md-receiver-journal/1")},
              {"trace_ids", array({})}});
  return emit(wire::ReceiverRecordType::receiver_outcome, payload);
}

// Record every effect of one owner-runtime output in the fixed journal order.
Result<std::vector<wire::Bytes>, TraceFault>
ReceiverTraceAdapter::record_effects(const RuntimeOutput &output, ChannelId owner) {
  using Failure = Result<std::vector<wire::Bytes>, TraceFault>;
  std::vector<wire::Bytes> physical;
  std::optional<TraceFault> refused;
  // Append one logical record's physical records, keeping only the first refusal. Later
  // records are still attempted so the input ordinal accounting stays identical between
  // a live run and its replay; the caller treats any refusal as trace loss.
  const auto take = [&](Result<std::vector<wire::Bytes>, TraceFault> produced) {
    if (!produced) {
      if (!refused)
        refused = produced.error();
      return;
    }
    for (auto &record : produced.value())
      physical.push_back(std::move(record));
  };
  for (const auto &selection : output.reducer.selections)
    take(record(selection));
  for (const auto &change : output.reducer.invalidations)
    take(record(change, owner));
  // Event commits precede availability-only generations: a restoration within one input
  // always follows the commits that made it possible.
  for (const auto &generation : output.reducer.commits)
    take(record(*generation));
  for (const auto &generation : output.reducer.availability_generations)
    take(record(*generation, true));
  for (const auto &rebase : output.reducer.rebases)
    take(record(rebase));
  for (const auto &request : output.attempts)
    take(record(request));
  for (const auto &result : output.results)
    take(record(result));
  if (refused)
    return Failure::failure(*refused);
  return physical;
}

// Record the seal, which is the file's final outcome row.
Result<std::vector<wire::Bytes>, TraceFault>
ReceiverTraceAdapter::record_seal(contracts::Completeness packets, contracts::Completeness traces,
                                  bool success, const std::string &reason) {
  const auto payload =
      object({{"channel_ids", array({std::to_string(1)})},
              {"data", object({{"last_input_ordinal", counter(input_ordinal_)},
                               {"last_verified_owner_sequence", counter(owner_sequence_)},
                               {"packet_completeness", text(completeness_name(packets))},
                               {"trace_completeness", text(completeness_name(traces))}})},
              {"emitted_at", clock_stamp(last_applied_, identity_)},
              {"input_ordinal", counter(std::max<std::uint64_t>(input_ordinal_, 1))},
              {"instrument_ids", array({})},
              {"kind", text("SEAL")},
              {"reason", reason_code(reason, success ? "SEALED" : "SEAL_INCOMPLETE")},
              {"receiver_effective_hash", text(hash_hex(identity_.effective_hash))},
              // Result OK only when the required drains and quality conditions passed.
              {"result", text(success ? "OK" : "INCOMPLETE")},
              {"run_id", text(identity_.run.hex())},
              {"schema_version", text("atlas-md-receiver-journal/1")},
              {"trace_ids", array({})}});
  return emit(wire::ReceiverRecordType::receiver_outcome, payload);
}

// Decide the seal's honest completeness labels; see the header.
SealVerdict decide_seal(contracts::Completeness io_packets, bool io_success,
                        const std::string &io_reason, bool known_receipt_loss, bool journal_active,
                        bool journal_failed) {
  SealVerdict verdict;
  // The reactor can only ever say UNKNOWN or INCOMPLETE; a COMPLETE from it would be a
  // claim no application socket can make, so it is demoted rather than trusted.
  verdict.packets = io_packets == contracts::Completeness::incomplete
                        ? contracts::Completeness::incomplete
                        : contracts::Completeness::unknown;
  verdict.reason = io_reason;
  if (known_receipt_loss && verdict.packets != contracts::Completeness::incomplete) {
    verdict.packets = contracts::Completeness::incomplete;
    verdict.reason = "KNOWN_RECEIPT_GAP";
  }
  verdict.traces = journal_active && !journal_failed ? contracts::Completeness::complete
                                                     : contracts::Completeness::incomplete;
  verdict.success = io_success && !journal_failed;
  return verdict;
}

// Compare recorded and regenerated logical records exactly.
std::optional<std::string> first_record_mismatch(const std::vector<LogicalRecord> &recorded,
                                                 const std::vector<LogicalRecord> &produced) {
  const auto common = std::min(recorded.size(), produced.size());
  for (std::size_t index = 0; index < common; ++index)
    if (recorded[index].type != produced[index].type ||
        recorded[index].payload != produced[index].payload)
      return "record " + std::to_string(index) + " differs: recorded " +
             recorded[index].payload.substr(0, 400) + " replayed " +
             produced[index].payload.substr(0, 400);
  if (produced.size() < recorded.size())
    return "replay is missing record " + std::to_string(produced.size()) + ": " +
           recorded[produced.size()].payload.substr(0, 400);
  if (produced.size() > recorded.size())
    return "replay produced extra record " + std::to_string(recorded.size()) + ": " +
           produced[recorded.size()].payload.substr(0, 400);
  return std::nullopt;
}

// Read one complete version-two journal file back as a replay program.
Result<ReplayProgram, TraceFault> ReceiverTraceAdapter::read(std::span<const std::uint8_t> bytes) {
  using Failure = Result<ReplayProgram, TraceFault>;
  auto header = wire::decode_receiver_journal_header(bytes);
  if (!header)
    return Failure::failure({TraceError::framing, wire::error_name(header.error), 0});
  // The scan itself validates framing, CRC, fragmentation and every payload against the
  // trusted schema, so this reader works from already validated rows.
  const auto scan = wire::export_receiver_journal(bytes);
  ReplayProgram program;
  program.completeness = scan.completeness;
  program.last_verified_offset = scan.last_verified_offset;
  auto run = RunId::parse(id_hex(header.frame->run_id));
  auto host = HostId::parse(id_hex(header.frame->host_id));
  auto boot = BootId::parse(id_hex(header.frame->boot_id));
  auto effective = parse_hash(hash_hex(ContentHash{header.frame->config_hash}));
  if (!run || !host || !boot || !effective)
    return Failure::failure({TraceError::identity, "journal header identities invalid", 0});
  program.identity.run = run.value();
  program.identity.host = host.value();
  program.identity.boot = boot.value();
  program.identity.core_producer = ProducerId(header.frame->producer_id);
  program.identity.io_producer = ProducerId(header.frame->producer_id);
  program.identity.effective_hash = effective.value();
  if (scan.completeness != contracts::Completeness::complete)
    // Trace loss fails replay and causal completeness; it cannot end COMPLETE.
    return Failure::failure({TraceError::incomplete,
                             std::string("journal scan incomplete at offset ") +
                                 std::to_string(scan.last_verified_offset),
                             0});

  try {
    for (const auto &row : scan.rows) {
      const auto parsed = Json::parse(row.canonical_json);
      const auto type = parsed.at("record_type").get<std::uint16_t>();
      const auto &payload = parsed.at("payload");
      // Every logical record is kept verbatim for replay's exact sequence comparison.
      program.records.push_back({static_cast<wire::ReceiverRecordType>(type), payload.dump()});
      const auto ordinal = parse_u64(payload.at("input_ordinal").get<std::string>());
      if (!ordinal)
        return Failure::failure({TraceError::payload, "invalid input ordinal", 0});
      if (type == static_cast<std::uint16_t>(wire::ReceiverRecordType::receiver_input)) {
        ReplayInput input;
        input.input_ordinal = ordinal.value();
        const auto kind = payload.at("kind").get<std::string>();
        const auto &data = payload.at("data");
        // Clock stamps are rebuilt from their recorded host, boot, clock, epoch and
        // domain. The payload already passed its trusted schema, so each field is
        // present and well formed; a parse that still fails leaves the field default
        // rather than substituting another clock's identity.
        const auto stamp = [&](const Json &node) {
          contracts::ClockStamp value;
          if (auto host_id = HostId::parse(node.at("host_id").get<std::string>()))
            value.host = host_id.value();
          if (auto boot_id = BootId::parse(node.at("boot_id").get<std::string>()))
            value.boot = boot_id.value();
          value.clock_id = node.at("clock_id").get<std::uint32_t>();
          if (auto epoch = parse_u64(node.at("clock_epoch").get<std::string>()))
            if (auto typed = ClockEpoch::make(epoch.value()))
              value.epoch = typed.value();
          const auto domain = node.at("domain").get<std::string>();
          value.domain = domain == "VIRTUAL_LOGICAL" ? contracts::ClockDomain::virtual_logical
                                                     : contracts::ClockDomain::local_monotonic;
          value.value_ns = std::stoll(node.at("value_ns").get<std::string>());
          return value;
        };
        // Resolve one RetainedBytes object to its bytes. Only the inline representation
        // is self-contained; a raw artifact reference needs its sealed artifact.
        const auto retained_of = [&](const Json &node) -> std::optional<std::vector<std::uint8_t>> {
          if (!node.contains("hex"))
            return std::nullopt;
          return from_hex(node.at("hex").get<std::string>());
        };
        // Rebuild one ConnectionRef; host and boot are the file's own identity.
        const auto connection_of = [](const Json &node) {
          RecoveryConnection connection;
          connection.incarnation = parse_u64(node.at("incarnation").get<std::string>()).value();
          connection.local_address = node.at("local_address").get<std::string>();
          connection.local_port = node.at("local_port").get<std::uint16_t>();
          connection.peer_address = node.at("peer_address").get<std::string>();
          connection.peer_port = node.at("peer_port").get<std::uint16_t>();
          return connection;
        };
        if (kind == "NATIVE_DATAGRAM") {
          DatagramInput datagram;
          datagram.observation =
              contracts::ObservationId::parse(data.at("observation_id").get<std::string>()).value();
          datagram.raw_span = CommandId::parse(data.at("raw_span_id").get<std::string>()).value();
          datagram.receive_ordinal =
              parse_u64(data.at("receive_ordinal").get<std::string>()).value();
          datagram.channel = ChannelId(data.at("channel_id").get<std::uint32_t>());
          datagram.epoch =
              ChannelEpoch::make(parse_u64(data.at("channel_epoch").get<std::string>()).value())
                  .value();
          datagram.path = data.at("path").get<std::string>() == "A" ? contracts::ObservationPath::a
                                                                    : contracts::ObservationPath::b;
          datagram.socket_generation =
              parse_u64(data.at("socket_generation").get<std::string>()).value();
          datagram.complete = data.at("complete").get<bool>();
          datagram.ingress_loss_generation =
              parse_u64(data.at("ingress_loss_generation").get<std::string>()).value();
          datagram.applied_at = stamp(payload.at("applied_at"));
          // Inline hexadecimal and a raw artifact span are alternative storage for the
          // same logical bytes; replay resolves either to those bytes.
          const auto &retained = data.at("bytes");
          if (retained.contains("hex")) {
            auto decoded = from_hex(retained.at("hex").get<std::string>());
            if (!decoded)
              return Failure::failure(
                  {TraceError::payload, "invalid retained hex", input.input_ordinal});
            datagram.payload = std::move(*decoded);
          } else
            return Failure::failure({TraceError::payload,
                                     "a raw-span retained reference needs its sealed artifact",
                                     input.input_ordinal});
          input.datagram = std::move(datagram);
        } else if (kind == "TIMER_FIRED") {
          TimerFired timer;
          timer.timer = TraceId::parse(data.at("timer_id").get<std::string>()).value();
          const auto parsed_kind = timer_from(data.at("timer_kind").get<std::string>());
          if (!parsed_kind)
            return Failure::failure(
                {TraceError::payload, "unknown timer kind", input.input_ordinal});
          timer.kind = *parsed_kind;
          if (data.contains("channel_id")) {
            timer.channel = ChannelId(data.at("channel_id").get<std::uint32_t>());
            timer.epoch =
                ChannelEpoch::make(parse_u64(data.at("channel_epoch").get<std::string>()).value())
                    .value();
          }
          timer.processing_generation =
              parse_u64(data.at("processing_generation").get<std::string>()).value();
          timer.scheduled = stamp(data.at("scheduled"));
          timer.fired = stamp(data.at("fired"));
          if (data.contains("attempt_id"))
            timer.attempt =
                contracts::AttemptId::parse(data.at("attempt_id").get<std::string>()).value();
          input.timer = timer;
        } else if (kind == "INGRESS_FAULT") {
          IngressFault fault;
          fault.all_selected = data.at("scope").get<std::string>() == "ALL_SELECTED";
          if (data.contains("channel_id")) {
            fault.channel = ChannelId(data.at("channel_id").get<std::uint32_t>());
            fault.epoch =
                ChannelEpoch::make(parse_u64(data.at("channel_epoch").get<std::string>()).value())
                    .value();
          }
          fault.loss_generation = parse_u64(data.at("loss_generation").get<std::string>()).value();
          fault.receive_ordinal = parse_u64(data.at("receive_ordinal").get<std::string>()).value();
          fault.lost_observations =
              parse_u64(data.at("lost_observations").get<std::string>()).value();
          if (data.contains("highest_header_observed"))
            fault.highest_header_observed = static_cast<std::uint32_t>(
                parse_u64(data.at("highest_header_observed").get<std::string>()).value());
          fault.observed_at = stamp(data.at("observed_at"));
          fault.reason = data.at("reason").get<std::string>();
          input.ingress = std::move(fault);
        } else if (kind == "RUN_BARRIER") {
          RunBarrier barrier;
          barrier.barrier = CommandId::parse(data.at("barrier_id").get<std::string>()).value();
          barrier.start = data.at("action").get<std::string>() == "START";
          barrier.reason = data.at("reason").get<std::string>();
          barrier.applied_at = stamp(payload.at("applied_at"));
          input.barrier = std::move(barrier);
        } else if (kind == "ALRC_FRAME") {
          // An ALRC frame is an original replay input in the same core order as every
          // other input; replay delivers it to the owner's recovery orchestration.
          RecoveryFrameInput frame;
          frame.attempt =
              contracts::AttemptId::parse(data.at("attempt_id").get<std::string>()).value();
          frame.request = CommandId::parse(data.at("request_id").get<std::string>()).value();
          frame.channel = ChannelId(data.at("channel_id").get<std::uint32_t>());
          frame.epoch =
              ChannelEpoch::make(parse_u64(data.at("channel_epoch").get<std::string>()).value())
                  .value();
          frame.connection = connection_of(data.at("connection"));
          frame.stream_begin = parse_u64(data.at("stream_begin").get<std::string>()).value();
          frame.stream_end = parse_u64(data.at("stream_end").get<std::string>()).value();
          frame.first_byte = stamp(data.at("first_byte"));
          frame.final_byte = stamp(data.at("final_byte"));
          frame.applied_at = stamp(payload.at("applied_at"));
          auto bytes = retained_of(data.at("bytes"));
          if (!bytes)
            return Failure::failure(
                {TraceError::payload, "ALRC frame bytes unavailable", input.input_ordinal});
          frame.bytes = std::move(*bytes);
          input.frame = std::move(frame);
        } else if (kind == "RECOVERY_TRANSPORT") {
          RecoveryTransportInput transport;
          transport.attempt =
              contracts::AttemptId::parse(data.at("attempt_id").get<std::string>()).value();
          transport.request = CommandId::parse(data.at("request_id").get<std::string>()).value();
          transport.channel = ChannelId(data.at("channel_id").get<std::uint32_t>());
          transport.epoch =
              ChannelEpoch::make(parse_u64(data.at("channel_epoch").get<std::string>()).value())
                  .value();
          transport.connection = connection_of(data.at("connection"));
          const auto event = data.at("event").get<std::string>();
          if (event == "CONNECTED")
            transport.event = TransportEvent::connected;
          else if (event == "SEND_COMPLETE")
            transport.event = TransportEvent::send_complete;
          else if (event == "SEND_FAILED")
            transport.event = TransportEvent::send_failed;
          else if (event == "READ_FAILED")
            transport.event = TransportEvent::read_failed;
          else
            transport.event = TransportEvent::closed;
          transport.observed_at = stamp(data.at("observed_at"));
          transport.reason = data.at("reason").get<std::string>();
          if (data.contains("stream_begin")) {
            transport.span =
                std::make_pair(parse_u64(data.at("stream_begin").get<std::string>()).value(),
                               parse_u64(data.at("stream_end").get<std::string>()).value());
            auto bytes = retained_of(data.at("bytes"));
            if (!bytes)
              return Failure::failure(
                  {TraceError::payload, "transport bytes unavailable", input.input_ordinal});
            transport.bytes = std::move(*bytes);
          }
          input.transport = std::move(transport);
        } else
          return Failure::failure(
              {TraceError::payload, "unknown receiver input kind " + kind, input.input_ordinal});
        program.inputs.push_back(std::move(input));
        continue;
      }
      ReplayAssertion assertion;
      assertion.input_ordinal = ordinal.value();
      if (type == static_cast<std::uint16_t>(wire::ReceiverRecordType::receiver_selection)) {
        Selection selection;
        selection.observation =
            contracts::ObservationId::parse(payload.at("observation_id").get<std::string>())
                .value();
        const auto &key = payload.at("packet_key");
        selection.packet.run = RunId::parse(key.at("run_id").get<std::string>()).value();
        selection.packet.channel = ChannelId(key.at("channel_id").get<std::uint32_t>());
        selection.packet.reset =
            ChannelEpoch::make(parse_u64(key.at("channel_epoch").get<std::string>()).value())
                .value();
        selection.packet.sequence =
            PacketSeq::make(parse_u64(key.at("packet_sequence").get<std::string>()).value())
                .value();
        selection.payload_sha256 =
            parse_hash(payload.at("payload_sha256").get<std::string>()).value();
        const auto classification = selection_from(payload.at("classification").get<std::string>());
        const auto comparison = comparison_from(payload.at("comparison").get<std::string>());
        if (!classification || !comparison)
          return Failure::failure(
              {TraceError::payload, "unknown selection labels", assertion.input_ordinal});
        selection.classification = *classification;
        selection.comparison = *comparison;
        selection.processing_generation =
            parse_u64(payload.at("processing_generation").get<std::string>()).value();
        if (payload.contains("compared_observation_id"))
          selection.compared = contracts::ObservationId::parse(
                                   payload.at("compared_observation_id").get<std::string>())
                                   .value();
        if (payload.contains("chosen_observation_id"))
          selection.chosen = contracts::ObservationId::parse(
                                 payload.at("chosen_observation_id").get<std::string>())
                                 .value();
        assertion.selection = selection;
      } else if (payload.at("kind").get<std::string>() == "COMMIT") {
        const auto &data = payload.at("data");
        assertion.commit_state_digest =
            parse_hash(data.at("state_sha256").get<std::string>()).value();
        assertion.commit_core_sequence =
            parse_u64(data.at("core_sequence").get<std::string>()).value();
        // A commit that established no cut still occupies its place in the commit order
        // and still asserts its state digest; only the cut comparison is absent.
        if (!data.contains("cut")) {
          program.assertions.push_back(std::move(assertion));
          continue;
        }
        const auto &cut = data.at("cut");
        contracts::ChannelCut recorded;
        recorded.channel = ChannelId(cut.at("channel_id").get<std::uint32_t>());
        recorded.epoch =
            ChannelEpoch::make(parse_u64(cut.at("channel_epoch").get<std::string>()).value())
                .value();
        recorded.packet =
            PacketSeq::make(parse_u64(cut.at("packet_sequence").get<std::string>()).value())
                .value();
        recorded.message_ordinal = cut.at("message_ordinal").get<std::uint32_t>();
        recorded.event_ordinal = parse_u64(cut.at("event_ordinal").get<std::string>()).value();
        assertion.commit_cut = recorded;
      } else
        // Other outcome kinds are retained evidence rather than replay assertions.
        continue;
      program.assertions.push_back(std::move(assertion));
    }
  } catch (const Json::exception &) {
    return Failure::failure({TraceError::payload, "malformed exported row", 0});
  }
  return program;
}

namespace {

// The runner's journal destination: one binary file stream.
class FileJournalOutput final : public JournalOutput {
public:
  // Take ownership of an already opened stream.
  explicit FileJournalOutput(std::ofstream file) : file_(std::move(file)) {}
  // Append bytes and report whether the stream accepted them.
  bool write(const std::uint8_t *data, std::size_t size) override {
    file_.write(reinterpret_cast<const char *>(data), static_cast<std::streamsize>(size));
    return static_cast<bool>(file_);
  }
  // Flush buffered bytes; a device error (for example ENOSPC) surfaces here.
  bool flush() override {
    file_.flush();
    return static_cast<bool>(file_);
  }
  // Flush and close; `close` sets failbit when its own final flush fails.
  bool close() override {
    if (!file_.is_open())
      return static_cast<bool>(file_);
    file_.flush();
    const bool flushed = static_cast<bool>(file_);
    file_.close();
    return flushed && static_cast<bool>(file_);
  }

private:
  std::ofstream file_;
};

} // namespace

// Open a journal file; see the header.
std::unique_ptr<JournalOutput> open_journal_file(const std::string &path) {
  std::ofstream file(path, std::ios::binary | std::ios::trunc);
  if (!file)
    return nullptr;
  return std::make_unique<FileJournalOutput>(std::move(file));
}

// Construct an active sink and write the header; see the header.
JournalSink::JournalSink(std::unique_ptr<JournalOutput> output, const wire::Bytes &header)
    : output_(std::move(output)) {
  if (!output_) {
    failed_ = true;
    return;
  }
  write(header);
}

// Append one physical record; see the header.
void JournalSink::write(const wire::Bytes &bytes) {
  if (!output_)
    return;
  if (finished_ || !output_->write(bytes.data(), bytes.size())) {
    failed_ = true;
    return;
  }
  ++records_;
}

// Append one logical record's physical records; see the header.
void JournalSink::append(Result<std::vector<wire::Bytes>, TraceFault> produced) {
  if (!output_)
    return;
  if (!produced) {
    // The refusal is reported once, on the diagnostic stream, so a journal that went
    // incomplete says why rather than only that it did.
    if (!failed_)
      std::cerr << "journal record refused: " << trace_error_name(produced.error().error) << ' '
                << produced.error().detail << '\n';
    failed_ = true;
    return;
  }
  for (const auto &record : produced.value())
    write(record);
}

// Flush and close exactly once; see the header.
bool JournalSink::finish() {
  if (!output_ || finished_)
    return !failed_;
  finished_ = true;
  const bool flushed = output_->flush();
  const bool closed = output_->close();
  if (!flushed || !closed)
    failed_ = true;
  return !failed_;
}

// Write the seal, finish the journal and return the achieved verdict; see the header.
SealVerdict seal_journal(JournalSink &sink, ReceiverTraceAdapter *adapter,
                         const SealVerdict &provisional) {
  if (!sink.active() || !adapter)
    return provisional;
  const bool failed_before = sink.failed();
  sink.append(adapter->record_seal(provisional.packets, provisional.traces, provisional.success,
                                   provisional.reason));
  sink.finish();
  if (!sink.failed())
    return provisional;
  SealVerdict achieved = provisional;
  achieved.traces = contracts::Completeness::incomplete;
  achieved.success = false;
  // An earlier failure already made the provisional verdict unsuccessful with its own
  // reason; only a failure that appeared at finalization needs a new one.
  if (!failed_before && provisional.success)
    achieved.reason = "JOURNAL_FINALIZATION_FAILED";
  return achieved;
}

} // namespace atlas::market_data
