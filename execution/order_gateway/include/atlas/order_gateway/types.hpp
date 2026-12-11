// Order gateway client vocabulary: reasons, states, descriptors and admitted limits.
//
// Purpose and responsibilities
//   Define the closed reason codes, session/attempt state enums, ownership-aware enqueue
//   results and the fixed, trivially copyable descriptors that cross the core↔reactor
//   SPSC lanes of the engine-side order gateway client (docs/specs/order-gateway-client.md
//   §§6, 7, 14). No socket, OMS, ledger or risk type appears here.
//
// Role in the architecture
//   Shared vocabulary of the pure library (`atlas::order_gateway`) and the socket adapter
//   (`atlas::order_gateway_io`). Descriptors follow `contracts::LaneDescriptor`: at most
//   256 bytes, no pointer, span, std::function or mutable book reference; large payloads
//   live in generation-checked pools named by `contracts::PoolHandle`.
//
// Ownership
//   Values are plain data. The core thread produces `NewOrderDescriptor` and
//   `ControlDescriptor`; the reactor produces `IoEvent`. Neither side retains a reference
//   into the other's storage.
#pragma once
#include <array>
#include <atlas/contracts/common.hpp>
#include <cstdint>
#include <type_traits>

namespace atlas::order_gateway {

// Fixed LAB gateway framing constants (protocol/lab-v1.json, master §9.6).
inline constexpr std::size_t kHeaderBytes = 44;
inline constexpr std::size_t kMaxFrameBytes = 65536;
// Compiled maxima of this profile (spec §14.1).
inline constexpr std::size_t kMaxSessions = 4;
inline constexpr std::size_t kAttemptsPerSession = 2; // one current + one retiring
inline constexpr std::size_t kMaxAttempts = kMaxSessions * kAttemptsPerSession;
inline constexpr std::size_t kParentSlots = 64;
inline constexpr std::size_t kReadScratchBytes = 8192;
inline constexpr std::size_t kNewLaneCapacity = 1024;
inline constexpr std::size_t kControlLaneCapacity = 256;
inline constexpr std::size_t kEventLaneCapacity = 4096;
inline constexpr std::size_t kLifecycleLaneCapacity = 256;
inline constexpr std::size_t kPendingNewPerSession = 256;
inline constexpr std::size_t kPendingControlPerSession = 64;
inline constexpr std::size_t kRxPoolSlots = 128;
// Registry identity of the reactor's RX pool (the binding file must name this value).
inline constexpr std::uint32_t kRxPoolRegistryId = 0x4f470001;
inline constexpr std::size_t kRxReservedSlots = 16;
inline constexpr std::size_t kPhysicalDuplicateCache = 4096;
inline constexpr std::size_t kFenceAttemptsPerSession = 256;
inline constexpr std::size_t kFramesPerTurn = 16;
inline constexpr std::size_t kFramingBytesPerTurn = 65536;

// Stable failure/disposition reasons (spec §14.4). Numbers are this module's registry;
// OS error category/value and any peer reason are carried separately, never parsed.
enum class Reason : std::uint16_t {
  none = 0,
  route_mismatch = 1,
  config_mismatch = 2,
  capability_mismatch = 3,
  epoch_mismatch = 4,
  protocol_length = 5,
  protocol_version = 6,
  protocol_type = 7,
  protocol_body = 8,
  sequence_gap = 9,
  integrity_conflict = 10,
  unverifiable_duplicate = 11,
  local_backpressure = 12,
  ingress_stalled = 13,
  credit_wait_expired = 14,
  connect_timeout = 15,
  handshake_timeout = 16,
  frame_timeout = 17,
  write_timeout = 18,
  report_timeout = 19,
  snapshot_required = 20,
  recovery_history_missing = 21,
  recovery_exhausted = 22,
  counter_exhausted = 23,
  fence_incomplete = 24,
  drain_incomplete = 25,
  // Additional transport and admission dispositions.
  connect_failed = 26,
  peer_closed = 27,
  read_failed = 28,
  write_failed = 29,
  handshake_refused = 30,
  identity_mismatch = 31,
  heartbeat_expired = 32,
  authorization_stale = 33,
  authorization_expired = 34,
  dispatch_revoked = 35,
  session_not_ready = 36,
  control_stalled = 37,
  shutdown = 38,
  resource_exhausted = 39,
  invalid_request = 40,
  unsupported_profile = 41,
  memory_budget = 42,
  zero_progress = 43,
  reconnect_exhausted = 44,
  session_closed = 45,
  credential_reference = 46,
  // A futures account carried by more than one admitted session needs the account-wide
  // (v3 vector) recovery contract; scalar per-session snapshots must not replace it.
  shared_account_recovery_unavailable = 47,
  // A pool handle the core holds is invalid, stale or doubly released: fail closed.
  ownership_fault = 48
};
// Stable spelling for evidence, journals and tests.
const char *reason_name(Reason reason) noexcept;

// External projection of the orthogonal core session tuple (spec §7.1).
enum class SessionState : std::uint8_t {
  configured = 1,
  connecting = 2,
  handshaking = 3,
  reconciling = 4,
  ready_new = 5,
  quiesced = 6,
  quiesced_recovery = 7,
  snapshot_pending = 8,
  disconnected = 9,
  backoff = 10,
  blocked_reconciliation = 11,
  failed = 12,
  quiesced_shutdown = 13,
  draining = 14,
  closed = 15
};
// Stable spelling of a session state.
const char *session_state_name(SessionState state) noexcept;

// Reactor connection-attempt states (spec §7.2).
enum class AttemptState : std::uint8_t {
  free = 0,
  allocated = 1,
  connect_pending = 2,
  connected = 3,
  handshake_io = 4,
  active_io = 5,
  closing = 6,
  retiring = 7,
  retired = 8
};

// Ownership-aware enqueue result. Only `accepted_to_lane` transfers ownership; it is not
// gateway acceptance and not a transport outcome.
enum class EnqueueResult : std::uint8_t { accepted_to_lane = 1, full = 2, invalid = 3, stale = 4 };

// Typed management controls carried on the safety lane.
enum class ControlKind : std::uint8_t {
  cancel = 1,
  status = 2,
  replay = 3,
  account_snapshot = 4,
  // Reactor directives issued by the core facade (not wire commands).
  start_session = 10,
  resume_new = 11,
  close_session = 12
};

// Control urgency: urgent cancel/status may use the reserved control tokens.
enum class ControlClass : std::uint8_t { urgent = 1, recovery = 2, directive = 3 };

// I/O→core event kinds (spec §6 payload variants).
enum class EventKind : std::uint8_t {
  frame_received = 1,
  transport_progress = 2,
  attempt_closed = 3,
  unsent_disposition = 4,
  transport_outcome = 5,
  session_transition = 6,
  fence_cursor = 7,
  fence_ack = 8,
  health_fault = 9,
  attempt_retired = 10,
  connected = 11,
  handshake_ready = 12,
  shutdown_ack = 13,
  control_outcome = 14
};

// What a frame or outcome event concerns.
enum class FrameRole : std::uint8_t {
  none = 0,
  handshake = 1,
  heartbeat = 2,
  control = 3,
  new_order = 4
};

// IoEvent flag bits.
inline constexpr std::uint32_t kFlagFinal = 1u << 0;
inline constexpr std::uint32_t kFlagStaleIncarnation = 1u << 1;
inline constexpr std::uint32_t kFlagPhysicalGap = 1u << 2;
inline constexpr std::uint32_t kFlagDuplicate = 1u << 3;
inline constexpr std::uint32_t kFlagUnverifiableDuplicate = 1u << 4;
inline constexpr std::uint32_t kFlagPartialTail = 1u << 5;
inline constexpr std::uint32_t kFlagHasTxRange = 1u << 6;
inline constexpr std::uint32_t kFlagFenceAffected = 1u << 7;
inline constexpr std::uint32_t kFlagRetryable = 1u << 8;
inline constexpr std::uint32_t kFlagRestartRequired = 1u << 9;
inline constexpr std::uint32_t kFlagFenceIncomplete = 1u << 10;
inline constexpr std::uint32_t kFlagProvisional = 1u << 11;
inline constexpr std::uint32_t kFlagEvidenceLost = 1u << 12;

// Core→reactor new child intent. Carries exact native NewOrder facts plus the
// authorization context the reactor rechecks at the start claim. No sequence is assigned
// here: sequences are claimed by the reactor when the frame starts (spec §8.2).
struct NewOrderDescriptor {
  std::uint8_t session_slot = 0;
  std::uint8_t parent_slot = 0; // index in the dispatch view's parent table
  std::uint8_t side = 0, order_type = 0, tif = 0;
  std::array<std::uint8_t, 16> request_id{}, child_id{}, instrument_id{}, attempt_id{};
  std::uint64_t catalog_epoch = 0, definition_version = 0, quantity = 0;
  std::int64_t limit_price = 0;
  // DispatchToken projection.
  std::array<std::uint8_t, 16> run{}, boot{}, reservation{};
  std::uint64_t parent_version = 0, dispatch_fence_generation = 0;
  // Fixed validity; queueing, credits and reconnects never extend it.
  std::int64_t not_after_ns = 0;
  std::int64_t enqueued_ns = 0;
  std::uint64_t authorization_revision = 0;
  // Optional core per-activation permit (core gateway_port.hpp ActivationPermitTable).
  // When present the reactor claims it, after the dispatch-view claim and immediately
  // before the first byte; a failed claim makes the attempt unsent (revoked/stale).
  bool has_permit = false;
  std::uint32_t permit_slot = 0;
  std::uint64_t permit_generation = 0;
  std::array<std::uint8_t, 32> permit_digest{};
};

// Core→reactor management control or directive.
struct ControlDescriptor {
  ControlKind kind{};
  ControlClass klass{};
  std::uint8_t session_slot = 0;
  std::uint8_t has_child = 0, has_after = 0;
  std::array<std::uint8_t, 16> request_id{}, child_id{}, attempt_id{};
  std::uint64_t first = 0, last = 0, after = 0; // replay range / snapshot after-seq
  std::uint16_t max_records = 0;
  std::uint64_t incarnation = 0; // resume_new: incarnation the core reconciled
  std::int64_t deadline_ns = 0;
  std::int64_t enqueued_ns = 0;
};

// Reactor→core event. One fixed descriptor per event; frames and retained tails are in
// the RX pool named by `payload`.
struct IoEvent {
  EventKind kind{};
  FrameRole role{};
  std::uint8_t session_slot = 0;
  std::uint8_t outcome_kind = 0; // contracts::TransportOutcomeKind, or 0
  Reason reason = Reason::none;
  std::uint16_t wire_type = 0;
  std::uint32_t flags = 0;
  std::uint32_t outcome_revision = 0;
  std::int32_t os_error = 0;
  std::uint64_t owner_sequence = 0;
  std::uint64_t incarnation = 0;
  std::uint64_t attempt_generation = 0;
  std::array<std::uint8_t, 16> attempt_id{}, request_id{}, child_id{};
  std::uint64_t sequence = 0; // wire sequence (RX) or command sequence (TX)
  std::uint64_t stream_begin = 0, stream_end = 0;
  std::uint64_t intended_begin = 0, intended_end = 0;
  std::uint64_t value = 0, value2 = 0; // kind-specific (fence generation, cursor, state…)
  contracts::PoolHandle payload{};
  std::uint32_t length = 0;
  std::int64_t first_ns = 0, final_ns = 0;
};

static_assert(std::is_trivially_copyable_v<NewOrderDescriptor> &&
              sizeof(NewOrderDescriptor) <= 256);
static_assert(std::is_trivially_copyable_v<ControlDescriptor> && sizeof(ControlDescriptor) <= 256);
static_assert(std::is_trivially_copyable_v<IoEvent> && sizeof(IoEvent) <= 256);

// Fixed deadlines (spec §14.3), nanoseconds. All positive, admitted as checked i64.
struct Deadlines {
  std::int64_t connect_ns = 2'000'000'000;
  std::int64_t handshake_ns = 2'000'000'000;
  std::int64_t incomplete_frame_ns = 2'000'000'000;
  std::int64_t frame_write_ns = 1'000'000'000;
  std::int64_t max_queue_residence_ns = 1'000'000'000;
  std::int64_t control_queue_ns = 1'000'000'000;
  std::int64_t heartbeat_interval_ns = 1'000'000'000;
  std::uint32_t heartbeat_missed_intervals = 3;
  std::int64_t first_report_ns = 3'000'000'000;
  std::int64_t terminal_report_ns = 3'000'000'000;
  std::int64_t recovery_episode_ns = 5'000'000'000;
  std::int64_t read_stall_ns = 1'000'000'000;
  std::int64_t fence_ns = 2'000'000'000;
  std::int64_t shutdown_drain_ns = 5'000'000'000;
  std::uint32_t reconnect_attempts = 3;
  std::int64_t backoff_first_ns = 100'000'000;
  std::int64_t backoff_second_ns = 200'000'000;
};

// Pacing defaults (spec §14.2); lower negotiated Ready limits win.
struct CreditPolicy {
  std::uint32_t new_rate = 1000, new_burst = 200;
  std::uint32_t control_rate = 100, control_burst = 20;
  std::uint32_t urgent_reserve = 8;
};

} // namespace atlas::order_gateway
