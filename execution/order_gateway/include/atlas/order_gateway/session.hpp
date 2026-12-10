// Core-side pure session reducer for one segment session (spec §§7.1, 8, 11, 12).
//
// Purpose and responsibilities
//   Validate the handshake, maintain the three separate inbound cursors (physical wire
//   receipt, original-report coverage, core-applied coverage), verify duplicate/replay
//   integrity, order original reports for exactly-once delivery to the core, run bounded
//   replay paging and account-snapshot staging, arm first/terminal report deadlines, and
//   project the orthogonal session tuple onto the externally visible SessionState.
//
// Role in the architecture
//   One reducer per session, owned by the core thread inside the client facade. It never
//   calls OMS, ledger, risk or socket code: it consumes validated observations and emits
//   owned outputs (report deliveries, proposed controls, transitions, candidates, faults,
//   deadline firings). The core adapter routes deliveries to the authoritative OMS and
//   accounting reducers and acknowledges application with `ack_applied`.
//
// Cursor semantics
//   * Physical receipt: per incarnation, the highest positive wire sequence observed and
//     the holes behind it. The first positive frame of a resumed connection anchors it.
//   * Original-report coverage: an interval set of wire positions proven accounted for:
//     a directly observed frame proves its own position (report or not); a complete
//     ReplayBatch proves its whole requested interval, including positions occupied by
//     nonretained heartbeats or wrappers whose bytes were never received.
//   * Delivery/core-applied: reports are delivered in original order up to the covered
//     prefix; `ack_applied` advances the core-applied cursor that Connect advertises.
//   * Core hand-off (coverage contract with the core OMS): each delivered report carries
//     its complete canonical frame (44-byte header with the ORIGINAL wire sequence, the
//     session's run/epoch/endpoint, then the exact body bytes) and the coverage proof
//     `previous_sequence` = the delivery cursor before it. Every position strictly
//     between the two is covered and holds no material report, because any material
//     report at a covered position is buffered and delivered first. After a snapshot
//     install the cursor jumps to the cut, so the proof never spans included history.
//
// Failure policy
//   Integrity conflicts (same sequence or report identity with different canonical
//   content) are FAILED. Unprovable duplicates, empty/ambiguous replay, eviction and
//   successor-buffer overflow escalate to account snapshot; snapshot failure or the 5 s
//   episode deadline yields BLOCKED_RECONCILIATION. Nothing here releases commitments,
//   infers fills or authorizes a resend.
#pragma once
#include <atlas/order_gateway/config.hpp>
#include <atlas/wire/codec.hpp>
#include <deque>
#include <map>
#include <optional>
#include <span>
#include <unordered_map>
#include <vector>

namespace atlas::order_gateway {

// Report payload types the simulator retains for replay (types ≥ 8 except 12 and 20).
bool is_original_report_type(std::uint16_t type) noexcept;

// Validate a SessionReady against the admitted session identity and local frontier.
// Returns Reason::none or the precise failure.
Reason validate_ready(const SessionSettings &session, const Deadlines &deadlines,
                      const wire::GatewayFrame &frame, std::uint64_t local_assigned_frontier);

// Canonical original digest: SHA-256 over LE u16 type followed by the exact body bytes.
wire::Hash original_digest(std::uint16_t type, std::span<const std::uint8_t> body);

// Kinds of reducer outputs.
enum class OutputKind : std::uint8_t {
  report = 1,                  // deliver one original report to the core, exactly once
  propose_control = 2,         // a replay/status/snapshot control the client should enqueue
  transition = 3,              // projected state changed
  recovery_candidate = 4,      // complete, validated account snapshot staged for installation
  fault = 5,                   // integrity/protocol/recovery fault with scope
  deadline_fired = 6,          // ordered core timer expiry
  reconciliation_complete = 7, // coverage complete; core may authorize resume
  duplicate_observed = 8       // identical repeat observed (evidence only)
};

struct SessionOutput {
  OutputKind kind{};
  Reason reason = Reason::none;
  SessionState state{}, previous{};
  // report
  std::uint64_t original_sequence = 0;
  std::uint64_t previous_sequence = 0; // coverage proof: (previous, original) is non-material
  std::uint16_t type = 0;
  bool via_replay = false;
  wire::Bytes body;
  wire::Bytes frame; // complete canonical frame of the original (direct or replayed)
  std::optional<wire::GatewayPayload> payload;
  // control proposal; for report and duplicate_observed outputs the identity the
  // original payload names (report_identity), zero when it names none
  ControlKind control{};
  wire::Id request_id{}, child_id{};
  bool has_child = false;
  std::uint64_t first = 0, last = 0;
  std::uint16_t max_records = 0;
  // recovery candidate
  std::string canonical_snapshot;
  wire::RecoveryCut cut{};
  wire::Id snapshot_id{};
  // deadline
  std::int64_t scheduled_ns = 0, fired_ns = 0;
  std::string detail;
};

// Whether two recovery cuts are identical in every identity field.
bool same_recovery_cut(const wire::RecoveryCut &a, const wire::RecoveryCut &b) noexcept;

// Child order and originating request named by one original report payload; a zero id
// means the payload names none. This is the identity the core resolves the frame to (it
// keys children by the report's own ChildId), so observability can attribute every
// delivered or duplicate original, including frames the core classifies as stale.
struct ReportIdentity {
  wire::Id child{}, request{};
};
// OrderReport: child + originating_request; ExecutionFragment, Correction,
// PublicationFence: child; Reject: optional request + optional child; others: none.
ReportIdentity report_identity(const wire::GatewayPayload &payload) noexcept;

class SessionReducer {
public:
  // Bind to immutable admitted settings; `request_prefix` makes request IDs run-unique.
  SessionReducer(const SessionSettings &session, const ClientSettings &client,
                 std::uint64_t request_prefix);

  // --- transport facts (from reactor events, in core dequeue order) -------------------
  void on_start(std::int64_t now);
  void on_connected(std::uint64_t incarnation, std::int64_t now);
  // Ready frame plus the reactor's locally assigned command frontier at that moment.
  void on_ready(const wire::GatewayFrame &frame, std::uint64_t incarnation,
                std::uint64_t local_frontier, std::int64_t now);
  // Sequence-zero refusal: not an order reject.
  void on_refused(const wire::GatewayFrame &frame, std::int64_t now);
  // Attempt closed. `restart_required` = no blind retry; `exhausted` = episode exhausted.
  void on_closed(Reason reason, bool retryable, bool restart_required, bool exhausted,
                 std::uint64_t incarnation, std::int64_t now);
  // One established positive frame. `bytes` is the complete frame.
  void on_frame(const wire::GatewayFrame &frame, std::span<const std::uint8_t> bytes,
                std::uint64_t incarnation, std::uint32_t flags, std::int64_t now);
  // A NewOrder frame was fully submitted: arm the first-report deadline.
  void on_submitted(const wire::Id &child, std::int64_t now);

  // --- core facts --------------------------------------------------------------------
  // The core applied every delivered report up to `original_sequence`.
  bool ack_applied(std::uint64_t original_sequence);
  // Whether authorize_resume would succeed now; never changes state.
  bool resume_permitted() const noexcept;
  // Explicit core permission to resume new orders after reconciliation.
  bool authorize_resume(std::int64_t now);
  // A proposed recovery control was dropped after bounded retry: block reconciliation.
  void control_undeliverable(Reason reason, std::int64_t now);
  // Core installed the staged snapshot atomically at `cut`.
  bool install_snapshot(const wire::RecoveryCut &cut, std::int64_t now);
  // Core asks the reducer to start an account snapshot episode (e.g. shared-account fence).
  void request_snapshot(std::int64_t now);
  // Shutdown phases.
  void begin_shutdown(std::int64_t now);
  void on_closed_final(std::int64_t now);
  // Ordered timer evaluation at core active time.
  void tick(std::int64_t now);

  // --- outputs and projections -------------------------------------------------------
  std::vector<SessionOutput> drain();
  SessionState state() const noexcept { return state_; }
  Reason state_reason() const noexcept { return state_reason_; }
  // True only in READY_NEW: the facade then opens this session in the dispatch view.
  bool new_orders_permitted() const noexcept { return state_ == SessionState::ready_new; }
  std::uint64_t core_applied() const noexcept { return core_applied_; }
  std::uint64_t delivered_through() const noexcept { return delivered_through_; }
  std::uint64_t covered_prefix() const noexcept;
  std::uint64_t report_target() const noexcept { return report_target_; }
  std::uint64_t current_incarnation() const noexcept { return incarnation_; }
  bool replay_active() const noexcept { return replay_.has_value(); }
  bool snapshot_active() const noexcept { return snapshot_.has_value(); }
  // The complete cut of a staged (validated, not yet installed) snapshot candidate.
  std::optional<wire::RecoveryCut> staged_cut() const {
    return snapshot_ && snapshot_->staged ? snapshot_->cut : std::nullopt;
  }
  std::size_t buffered_successors() const noexcept { return buffered_.size(); }
  const std::vector<std::pair<std::uint64_t, std::uint64_t>> &coverage() const noexcept {
    return covered_;
  }

private:
  struct Buffered {
    std::uint16_t type = 0;
    wire::Bytes body;
    bool via_replay = false;
  };
  struct Replay {
    wire::Id request{};
    std::uint64_t first = 0, frozen_last = 0;
  };
  struct Snapshot {
    wire::Id request{};
    std::optional<wire::ChunkAssembly> assembly;
    std::optional<wire::Id> snapshot_id;
    std::optional<wire::RecoveryCut> cut;
    bool staged = false;
  };
  struct ChildDeadline {
    std::int64_t first_due = 0, terminal_due = 0;
    bool accepted = false;
  };

  void transition(SessionState next, Reason reason);
  void fault(Reason reason, std::string detail, bool fatal);
  void emit(SessionOutput output) { outputs_.push_back(std::move(output)); }
  wire::Id next_request();
  void cover(std::uint64_t first, std::uint64_t last);
  bool covered(std::uint64_t sequence) const noexcept;
  // Accept one original report (direct or replayed) after integrity checks.
  bool accept_original(std::uint64_t sequence, std::uint16_t type,
                       std::span<const std::uint8_t> body, bool via_replay);
  void deliver_ready_reports();
  void maybe_request_replay(std::int64_t now);
  void start_snapshot(std::int64_t now, Reason why);
  void check_complete(std::int64_t now);
  void handle_replay(const wire::ReplayBatch &batch, std::int64_t now);
  void handle_snapshot_chunk(const wire::RecoverySnapshotChunk &chunk, std::int64_t now);
  void track_report(const wire::GatewayPayload &payload);
  bool recovering_state() const noexcept;
  bool scalar_snapshot_permitted() const noexcept;
  std::optional<wire::GatewayPayload> decode_original(std::uint64_t sequence, std::uint16_t type,
                                                      std::span<const std::uint8_t> body) const;
  // Complete canonical frame of an original report, or nullopt when it cannot fit.
  std::optional<wire::Bytes> original_frame(std::uint64_t sequence, std::uint16_t type,
                                            std::span<const std::uint8_t> body) const;

  const SessionSettings &session_;
  const ClientSettings &client_;
  std::uint64_t request_prefix_, request_counter_ = 0;
  SessionState state_ = SessionState::configured;
  Reason state_reason_ = Reason::none;
  std::uint64_t incarnation_ = 0, epoch_ = 0;
  std::int64_t now_ = 0; // latest ordered core active time observed
  bool established_ = false, shutting_down_ = false, resume_pending_ = false;
  std::uint64_t ready_next_command_ = 0, report_target_ = 0;
  // Physical receipt on the current incarnation.
  std::uint64_t physical_high_ = 0;
  bool physical_anchored_ = false;
  std::uint64_t highest_seen_ = 0;
  // Coverage interval set (merged, sorted, bounded).
  std::vector<std::pair<std::uint64_t, std::uint64_t>> covered_;
  std::uint64_t coverage_floor_ = 0; // positions ≤ floor are covered by an installed snapshot
  // Integrity: original digests by sequence and semantic identity digests.
  std::unordered_map<std::uint64_t, wire::Hash> original_digests_;
  std::map<wire::Hash, wire::Hash> identity_digests_;
  std::map<std::uint64_t, Buffered> buffered_;
  std::uint64_t buffered_bytes_ = 0;
  std::uint64_t delivered_through_ = 0, core_applied_ = 0;
  std::optional<Replay> replay_;
  std::optional<Snapshot> snapshot_;
  std::int64_t episode_deadline_ = 0;
  std::map<wire::Id, ChildDeadline> children_;
  std::deque<wire::Id> recent_terminal_; // bounded; children whose terminal report applied
  std::vector<SessionOutput> outputs_;
};

} // namespace atlas::order_gateway
