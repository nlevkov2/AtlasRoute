// Core-facing, nonblocking order gateway client facade (spec §6).
//
// Purpose and responsibilities
//   The single object the engine core uses to drive segment sessions: admit-and-create,
//   start sessions, enqueue authorized children and safety controls with ownership-aware
//   results, publish authorization views, request stop fences, authorize resume after
//   reconciliation, acknowledge core application, install snapshots, request shutdown and
//   drain owned events in one total order.
//
// Role in the architecture
//   Runs entirely on the core thread. It owns the per-session pure reducers and the
//   dispatch gate's publisher side; the reactor service owns sockets on the host thread.
//   It never posts fills, mutates OMS lifecycle, cash, grants, risk reservations or holds:
//   every `ClientEvent` is a transport/session fact or an original report for the core's
//   authoritative reducers, which journal the dequeue and apply it in total order.
//
// Ownership
//   Every operation named `try_*` is bounded and nonblocking: it never waits for credits,
//   sockets, callbacks, disk, acknowledgements or the other thread. `ClientEvent` values
//   are fully owned: bytes are copied out of the RX pool, then the handle is released.
//
// RX payload ownership (exactly-once)
//   An event's payload is copied once and the event is processed once, immediately after
//   the copy. A copy that loses the pool try-lock keeps the whole event held (unprocessed)
//   for the next call. A release that loses the try-lock keeps the handle in a pending
//   list (one entry per pool slot at most, so it cannot overflow) retried once per call;
//   the slot stays counted as outstanding until the pool frees it. A handle the core does
//   not own (stale/duplicate) is a definite ownership fault: new dispatch closes for good.
//
// Safety-lane capacity
//   Core-requested controls leave a reserved part of the safety lane for resume/connect
//   directives and reducer recovery controls. A reducer recovery control that still finds
//   the lane full is retained (bounded) and retried; on overflow or after the recovery
//   episode bound it blocks the session's reconciliation instead of being dropped.
//   authorize_resume commits the reducer only after its directive entered the lane.
//
// Integration note
//   The core-owned `atlas/execution/gateway_port.hpp` is adapted onto this facade by
//   `core_port.hpp` (CorePortAdapter). Per-activation permits are claimed by the reactor
//   through the optional ActivationPermits interface passed to `create`.
#pragma once
#include <atlas/contracts/execution.hpp>
#include <atlas/order_gateway/config.hpp>
#include <atlas/order_gateway/dispatch_gate.hpp>
#include <atlas/order_gateway/io.hpp>
#include <atlas/order_gateway/session.hpp>
#include <deque>
#include <map>
#include <memory>

namespace atlas::engine_io {
class EngineIoHost;
}

namespace atlas::order_gateway {

// One authorized child intent (owned values; ownership transfers on accepted_to_lane).
struct SubmitRequest {
  std::uint8_t session_slot = 0;
  std::uint8_t parent_slot = 0;
  wire::NewOrder order{};
  contracts::DispatchToken token{};
  contracts::AttemptId attempt;
  std::int64_t not_after_ns = 0; // fixed validity; never extended by queueing/credits
  // Core per-activation permit; when present the reactor claims it before the first byte.
  std::optional<ActivationPermitRef> permit;
};

// One management control (cancel/status/replay/snapshot) with its own authorization.
struct ControlRequest {
  std::uint8_t session_slot = 0;
  ControlKind kind = ControlKind::status;
  wire::Id request_id{};
  std::optional<wire::Id> child_id;
  std::uint64_t first = 0, last = 0;
  std::optional<std::uint64_t> after;
  std::int64_t deadline_ns = 0; // 0 = enqueue + control queue deadline
};

// Fence scope requested by the core after it stopped grants in that scope.
struct FenceScope {
  bool run = false;
  std::uint8_t session_mask = 0;
  std::uint64_t parent_mask = 0;
};

enum class ClientEventKind : std::uint8_t {
  frame_observed = 1,          // raw received frame with physical identity (evidence)
  report = 2,                  // one original report, in original order, exactly once
  transport_outcome = 3,       // SendAttempt + TransportOutcome (revisioned)
  unsent = 4,                  // intent rejected before any operation (no stream range)
  control_outcome = 5,         // management control started/finished/refused
  progress = 6,                // partial TX range of a started frame
  session_transition = 7,      // projected session state change
  reconciliation_complete = 8, // core may call authorize_resume
  recovery_candidate = 9,      // validated account snapshot staged for installation
  fence_ack = 10,              // exact stop cut: contracts::FenceAck + outcomes
  fence_incomplete = 11,       // FENCE_INCOMPLETE: no valid successful FenceAck
  deadline_fired = 12,         // ordered core timer expiry
  fault = 13,                  // protocol/integrity/recovery fault
  health_fault = 14,           // capacity-independent latch observed
  connected = 15,
  attempt_closed = 16, // with retained RX tail evidence when present
  attempt_retired = 17,
  duplicate = 18,   // identical repeat observed (evidence only)
  shutdown_ack = 19 // all reactor operations retired
};

// One fence-affected attempt with its classified outcome.
struct FenceOutcome {
  contracts::AttemptId attempt;
  ChildId child;
  contracts::TransportOutcomeKind kind{};
  std::optional<std::pair<std::uint64_t, std::uint64_t>> successful_range;
  std::uint64_t start_ordinal = 0;
  bool final = false;
};

struct ClientEvent {
  ClientEventKind kind{};
  std::uint8_t session_slot = 0;
  std::uint64_t io_owner_sequence = 0;
  Reason reason = Reason::none;
  std::uint32_t flags = 0;
  SessionState state{}, previous{};
  FrameRole role{};
  ControlKind control{};
  // Request/child of the action. For `report` and `duplicate` events: the identity the
  // original payload names (session.hpp report_identity), for every report type and
  // whatever the core classifies the frame as (stale, duplicate); zero when unnamed.
  wire::Id request_id{}, child_id{};
  // Transport
  std::optional<contracts::SendAttempt> attempt;
  std::optional<contracts::TransportOutcome> outcome;
  std::uint32_t outcome_revision = 0;
  std::uint64_t command_sequence = 0, incarnation = 0;
  std::int32_t os_error = 0;
  // Reports. `frame` is the complete canonical original frame the core decodes;
  // `previous_sequence` is the reducer's coverage proof (see session.hpp).
  std::uint64_t original_sequence = 0, previous_sequence = 0;
  std::uint16_t type = 0;
  bool via_replay = false;
  std::optional<wire::GatewayPayload> payload;
  wire::Bytes body, frame;
  // Raw evidence (frames, tails)
  wire::Bytes raw;
  std::uint64_t stream_begin = 0, stream_end = 0;
  std::int64_t first_ns = 0, final_ns = 0;
  // Fences (generation is set on fence_ack and fence_incomplete alike)
  std::uint64_t fence_generation = 0;
  std::optional<contracts::FenceAck> fence_ack;
  std::vector<FenceOutcome> fence_outcomes;
  // Recovery
  std::string canonical_snapshot;
  wire::RecoveryCut cut{};
  std::int64_t scheduled_ns = 0, fired_ns = 0;
  std::string detail;
};

// Payload-ownership and safety-lane evidence (core thread projection).
struct PayloadAccounting {
  std::size_t pending_releases = 0, deferred_controls = 0;
  bool event_held = false;
  std::uint64_t processed_payloads = 0, contended_reads = 0, contended_releases = 0;
  std::uint64_t ownership_faults = 0, dropped_controls = 0;
};

class Client {
public:
  // Construct from admitted settings and attach to the (not yet started) host. Opens no
  // socket; failure leaves nothing registered that could act.
  static Result<std::unique_ptr<Client>, Reason>
  create(std::shared_ptr<const ClientSettings> settings, engine_io::EngineIoHost &host,
         std::uint64_t request_prefix, ActivationPermits *permits = nullptr);
  ~Client();
  Client(const Client &) = delete;
  Client &operator=(const Client &) = delete;

  // Enqueue bounded connect controls for every session. Readiness arrives as events.
  bool start_sessions(std::int64_t now);
  // Enqueue one authorized child. Only accepted_to_lane transfers ownership; it is not
  // gateway acceptance. FULL/INVALID/STALE emit no bytes.
  EnqueueResult try_submit(const SubmitRequest &request, std::int64_t now);
  // Enqueue one management control on the reserved safety lane.
  EnqueueResult try_control(const ControlRequest &request, std::int64_t now);
  // Publish the core's authorization view; sessions open only when also READY_NEW.
  std::optional<std::uint64_t> publish_authorization(const AuthorizationView &view);
  // Revoke and request an exact stop cut; returns the fence generation.
  std::uint64_t request_fence(const FenceScope &scope);
  // Explicit core permission to resume new orders on a reconciled session.
  bool authorize_resume(std::uint8_t slot, std::int64_t now);
  // Confirm core application of delivered reports through `original_sequence`.
  bool ack_applied(std::uint8_t slot, std::uint64_t original_sequence);
  // Core installed the staged account snapshot at `cut`.
  bool install_snapshot(std::uint8_t slot, const wire::RecoveryCut &cut, std::int64_t now);
  // Asynchronous shutdown: new dispatch stops everywhere; management continues until the
  // supervisor stops the host. The final `shutdown_ack` event reports retirement.
  void request_shutdown(std::int64_t now);
  // Drain one owned event in the facade's total order; false when none is ready.
  bool try_pop_event(ClientEvent &event, std::int64_t now);

  // Projections.
  SessionState session_state(std::uint8_t slot) const;
  const SessionReducer &reducer(std::uint8_t slot) const { return *reducers_.at(slot); }
  IoLatch latch() const { return io_->latch(); }
  IoAccounting accounting() const { return io_->accounting(); }
  PayloadAccounting payload_accounting() const;
  // Test-only access to the reactor's pool contention injection.
  IoFaultInjection &contention_injection_for_test() { return io_->contention_injection_for_test(); }
  std::size_t session_count() const noexcept { return reducers_.size(); }

private:
  Client() = default;
  void process(const IoEvent &event, wire::Bytes payload, std::int64_t now);
  void drain_reducer(std::uint8_t slot, std::int64_t now);
  void republish();
  void route_control(std::uint8_t slot, const SessionOutput &proposal, std::int64_t now);
  void retry_deferred_controls(std::int64_t now);
  void retry_releases();
  void release_or_retain(const contracts::PoolHandle &handle);
  void ownership_fault(std::uint8_t slot, const char *detail);

  // Bounded retention for reducer recovery controls that met a full safety lane, and the
  // part of the lane core-requested controls may not use.
  static constexpr std::size_t kDeferredControls = 16, kReservedSafetySlots = 8;

  std::shared_ptr<const ClientSettings> settings_;
  engine_io::EngineIoHost *host_ = nullptr;
  std::unique_ptr<DispatchGate> gate_;
  std::unique_ptr<OrderGatewayIo> io_;
  std::vector<std::unique_ptr<SessionReducer>> reducers_;
  std::deque<ClientEvent> ready_;
  std::optional<IoEvent> held_; // unprocessed event whose payload copy lost the try-lock
  std::vector<contracts::PoolHandle> pending_releases_; // copied, release lost the try-lock
  std::deque<ControlDescriptor> deferred_controls_;
  PayloadAccounting stats_;
  bool ownership_fault_ = false;
  AuthorizationView core_view_{};
  bool core_view_set_ = false, shutting_down_ = false;
  std::array<bool, kMaxSessions> published_open_{};
  std::uint64_t fence_generation_ = 0, latch_seen_ = 0;
  std::array<std::size_t, kMaxSessions> pending_new_{};
  std::map<wire::Id, std::uint8_t> pending_attempts_;
  // Fence acknowledgement under construction.
  std::optional<contracts::FenceAck> building_ack_;
  std::vector<FenceOutcome> building_outcomes_;
};

} // namespace atlas::order_gateway
