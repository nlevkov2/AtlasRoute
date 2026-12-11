// Gateway journal inputs (proposed `GatewayJournalInput/1`) and a bounded recorder.
//
// Purpose and responsibilities (spec §15.3)
//   Turn everything the core observes from or decides about the gateway into owned,
//   closed journal records: raw received frames and retained partial tails (with exact
//   stream ranges and SHA-256), connect/close/progress/outcome/unsent transport facts,
//   authorization publications, fence requests and acknowledgements (complete or
//   FENCE_INCOMPLETE), core timer firings, replay/recovery coverage, snapshot candidates
//   and installation decisions, readiness transitions, fault latches and shutdown. Each
//   record carries the recorder's own monotone sequence, the reactor's owner sequence,
//   run/boot/configuration/session/attempt identities, payload hash, active time and
//   outcome. Records are kept in a fixed ring for a writer to drain; nothing here
//   performs I/O.
//
// Not yet registered (explicit external dependency)
//   The shared journal/export dispatcher has no checked file-kind/stage registration for
//   gateway records, and the spec forbids guessing a free number. Records therefore carry
//   `kGatewayJournalSchema` as a string identity and no numeric file kind; `to_json_line`
//   is a canonical diagnostic encoding, not an ATJR record. Registration plus a
//   compatibility fixture belongs to the trace/journal owners (G6).
//
// Evidence policy
//   Only bytes the client *received* are retained raw. Client-sent frames are described
//   by stream ranges and outcomes only, so handshake credentials (sent in Connect) never
//   enter a record. Raw retention can be disabled (hash and length only), in which case
//   records say so (`raw_redacted`).
//
// Threads and bounds
//   Core thread only (it observes ClientEvents in dequeue order). The ring is bounded by
//   a record count fixed at construction (default 16,384, the existing per-producer
//   trace limit); each retained raw payload is at most one frame. A full
//   ring never blocks: the record is dropped, `dropped()` counts it and `overflowed()`
//   latches, so the owner can apply its mode-dependent stop.
#pragma once
#include <atlas/order_gateway/client.hpp>
#include <deque>

namespace atlas::order_gateway {

inline constexpr std::string_view kGatewayJournalSchema = "atlas-gateway-journal-input/1";

enum class JournalKind : std::uint8_t {
  raw_frame = 1,
  raw_tail = 2,
  connected = 3,
  closed = 4,
  retired = 5,
  progress = 6,
  outcome = 7,
  unsent = 8,
  control_outcome = 9,
  authorization = 10,
  fence_request = 11,
  fence_ack = 12,
  fence_incomplete = 13,
  timer = 14,
  coverage = 15,
  snapshot_candidate = 16,
  snapshot_install = 17,
  readiness = 18,
  fault = 19,
  shutdown = 20,
  report = 21,
  duplicate = 22
};
// Stable spelling of a journal kind.
const char *journal_kind_name(JournalKind kind) noexcept;

// One owned journal record.
struct JournalRecord {
  JournalKind kind{};
  std::uint64_t sequence = 0;          // recorder-assigned, monotone, gap-free
  std::uint64_t io_owner_sequence = 0; // reactor producer sequence (0 = core-originated)
  wire::Id run{}, boot{};
  wire::Hash config_hash{};
  std::uint8_t session_slot = 0;
  wire::Id session_id{};
  std::uint64_t incarnation = 0;
  std::array<std::uint8_t, 16> attempt{}, child{}, request{};
  std::int64_t active_ns = 0;
  Reason reason = Reason::none;
  std::uint32_t flags = 0;
  std::uint64_t sequence_number = 0; // wire/original/command sequence where applicable
  std::uint64_t stream_begin = 0, stream_end = 0;
  std::uint8_t outcome_kind = 0;
  std::uint64_t generation = 0; // fence generation / authorization revision
  SessionState state{}, previous{};
  ContentHash payload_hash{};
  std::uint64_t payload_length = 0;
  wire::Bytes raw; // received bytes only; empty when redacted
  bool raw_redacted = false;
  std::string detail;
};

class JournalRecorder {
public:
  enum class RawPolicy : std::uint8_t { retain = 1, hash_only = 2 };

  explicit JournalRecorder(const ClientSettings &settings, std::size_t capacity = 16'384,
                           RawPolicy policy = RawPolicy::retain);

  // Record one dequeued ClientEvent (core order). Kinds with no journal meaning are skipped.
  void on_event(const ClientEvent &event, std::int64_t now);
  // Core decisions the client does not echo as events.
  void on_authorization(std::uint64_t revision, const AuthorizationView &view, std::int64_t now);
  void on_fence_request(std::uint64_t generation, const FenceScope &scope, std::int64_t now);
  void on_snapshot_install(std::uint8_t slot, const wire::RecoveryCut &cut, bool accepted,
                           std::int64_t now);

  // Move up to `max` oldest records into `out`; returns how many were moved.
  std::size_t drain(std::vector<JournalRecord> &out, std::size_t max);
  std::size_t size() const noexcept { return ring_.size(); }
  std::uint64_t dropped() const noexcept { return dropped_; }
  bool overflowed() const noexcept { return dropped_ != 0; }

  // Canonical diagnostic JSON line (sorted keys, no whitespace, lowercase hex).
  static std::string to_json_line(const JournalRecord &record);

private:
  JournalRecord base(JournalKind kind, std::uint8_t slot, std::int64_t now) const;
  void push(JournalRecord record);
  void attach_raw(JournalRecord &record, const wire::Bytes &bytes) const;

  const ClientSettings &settings_;
  std::size_t capacity_;
  RawPolicy policy_;
  std::deque<JournalRecord> ring_;
  std::uint64_t next_sequence_ = 0, dropped_ = 0;
};

} // namespace atlas::order_gateway
