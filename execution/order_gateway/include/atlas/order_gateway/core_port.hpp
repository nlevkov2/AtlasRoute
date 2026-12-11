// Adapter from the core-owned gateway port (core-oms gateway_port.hpp) onto the Client.
//
// Purpose and responsibilities
//   The core hands committed effects to the transport through `GatewayPort`
//   (try_activate / try_control / request_fence) and consumes gateway facts as ordered
//   core inputs (GatewayInputV1, TransportObserved, FenceAckV1, SessionFactV1). This
//   adapter implements those semantics over the gateway's Client facade:
//     * try_activate binds one committed activation to exactly one new-order attempt.
//       The attempt identity is the activation identity, the descriptor carries the
//       core's permit {slot, generation, token digest}, and the dispatch view opens a
//       parent slot for exactly the activation's (parent, DispatchToken) tuple. The
//       reactor requires the view claim AND the core permit claim immediately before the
//       first byte; the core's revocation CAS therefore linearizes against the send.
//     * request_fence maps the core's scope onto a gateway fence whose parent mask
//       always includes every affected activation's slot, so every started affected
//       attempt is listed by the reactor. The acknowledgement is rebuilt per core fence
//       generation with one disposition per affected activation.
//     * translate() turns ClientEvents into core inputs in dequeue order.
//
// Report sequencing (coverage contract; core runtime_types.hpp GatewayInputV1)
//   A report becomes GatewayInputV1{report_seq = original sequence, frame = the complete
//   canonical original frame, frame_hash = SHA-256 of exactly those bytes,
//   previous_report_seq = the reducer's coverage proof}. Heartbeats, replay wrappers and
//   snapshot chunks are never forwarded and never renumber anything: they are covered
//   positions inside a proof. The gateway owns replay; the core never asks the gateway to
//   redeliver an original it already delivered, so a core `replay` control is refused
//   (`invalid`) and a core-side gap stays fail-closed (missing-range timer, no resume).
//
// Transport outcomes
//   Every transport_outcome keeps its `outcome_revision`; a non-final revision is
//   `provisional`. `unsent` is a final REJECTED_BEFORE_SEND. The core applies revisions in
//   increasing order and never releases a commitment on a provisional outcome, so a later
//   certified final ZERO_BYTES_SENT still releases one.
//
// Readiness and resume
//   reconciliation_complete -> SessionFactV1{ready, latest_report_seq = delivered cursor}.
//   The core answers with a `resume` control once it has applied through that point; the
//   adapter executes it as Client::authorize_resume (the gateway's READY_NEW). A full
//   safety lane is `full` (the core retains and retries); a session no longer waiting for
//   resume is `stale`. failed -> reset, attempt_closed -> disconnect.
//
// Disposition rules (FenceAckV1)
//   1. The reactor listed the attempt in the acknowledgement: its classified outcome
//      (a listed attempt that is not final is UNKNOWN).
//   2. Otherwise a final outcome this adapter already observed for the activation. Such
//      a settled activation adds nothing to the gateway fence's scope (it has no write in
//      flight and its old view slot may already carry another token), so a fence whose
//      affected activations are all settled can acknowledge with no connection cursors.
//   3. Otherwise, an activation never reported as started is REVOKED_UNCLAIMED. This is
//      exact because a successful permit claim is always followed by a write whose
//      record lies in the fence's parent mask, and an evicted record makes the gateway
//      acknowledgement FENCE_INCOMPLETE (which never yields a FenceAckV1).
//   4. Started-but-not-final, or unknown to the adapter: UNKNOWN (never optimistic).
//   A FENCE_INCOMPLETE gateway acknowledgement produces `FenceIncomplete` diagnostics and
//   no FenceAckV1: the core's own fence-deadline timer remains authoritative.
//
// Why mirror records
//   The core's records live in the core runtime's (not yet promoted) runtime_types.hpp,
//   which this worktree does not build. The records below mirror their fields one to one
//   using the shared contract types; `integration/core_gateway_port.hpp` converts to the
//   real core types and implements `execution::GatewayPort` in the integrated tree.
//
// Threads and bounds
//   Core thread only (it drives the Client). Live activations, parent slots, pending
//   fences and the remembered final dispositions are all bounded; exhaustion refuses new
//   activations (`full`) rather than forgetting what a fence may still need.
#pragma once
#include <atlas/order_gateway/client.hpp>
#include <deque>
#include <functional>
#include <map>
#include <variant>

namespace atlas::order_gateway::core_port {

using ActivationKey = std::array<std::uint8_t, 16>;

// Numeric values equal execution::OutboxResult / ControlKind / FenceScope / SendDisposition.
enum class PortResult : std::uint8_t { accepted_to_lane = 1, full = 2, invalid = 3, stale = 4 };
enum class PortControlKind : std::uint8_t {
  cancel = 1,
  status = 2,
  replay = 3,
  account_recovery = 4,
  resume = 5
};
enum class PortFenceScope : std::uint8_t {
  run = 1,
  parent = 2,
  component = 3,
  session = 4,
  account = 5
};
enum class PortDisposition : std::uint8_t {
  revoked_unclaimed = 1,
  zero_bytes = 2,
  partial = 3,
  full = 4,
  unknown = 5
};
enum class PortSessionFactKind : std::uint8_t { ready = 1, disconnect = 2, reset = 3 };

// Mirror of ActivationEnvelopeV1 (fields used by transport).
struct Activation {
  ActivationKey activation{};
  ParentId parent;
  ChildId child;
  contracts::DispatchToken token;
  ContentHash token_digest;
  std::int64_t not_after_ns = 0;
  SessionKey session;
  std::uint32_t endpoint = 0;
  wire::Id request{};
  wire::NewOrder order{};
  std::uint32_t permit_slot = 0;
  std::uint64_t permit_generation = 0;
};
// Mirror of ControlIntent.
struct Control {
  PortControlKind kind{};
  wire::Id request{};
  SessionKey session;
  std::optional<wire::Id> child;
  std::uint64_t first_report = 0, last_report = 0;
};
// Mirror of FenceRequestV1.
struct Fence {
  RunId run;
  BootId boot;
  std::uint64_t generation = 0;
  PortFenceScope scope{};
  std::optional<ParentId> parent;
  std::optional<SessionKey> session;
  std::vector<ActivationKey> affected;
  std::string reason;
  std::int64_t deadline_ns = 0;
};
struct Disposition {
  ActivationKey activation{};
  PortDisposition disposition{};
};
// Mirror of FenceAckV1.
struct FenceAck {
  contracts::FenceAck base;
  PortFenceScope scope{};
  std::vector<Disposition> dispositions;
};
// Mirror of TransportObserved (revision 0 = unrevisioned single final outcome).
struct TransportObserved {
  ActivationKey activation{};
  contracts::SendAttempt attempt;
  contracts::TransportOutcome outcome;
  std::uint32_t outcome_revision = 0;
  bool provisional = false;
};
// Mirror of SessionFactV1.
struct SessionFact {
  SessionKey session;
  ConnectionIncarnation incarnation;
  PortSessionFactKind kind{};
  std::uint64_t latest_report_seq = 0;
};
// Mirror of GatewayInputV1: the complete canonical original frame (direct or replayed),
// its exact hash and the reducer's coverage proof.
struct GatewayInput {
  SessionKey session;
  ConnectionIncarnation incarnation;
  std::uint64_t report_seq = 0;
  wire::Bytes frame;
  ContentHash frame_hash;
  std::optional<std::uint64_t> previous_report_seq;
};
// Diagnostic only: the gateway could not produce an exact cut for this core fence.
struct FenceIncomplete {
  std::uint64_t generation = 0;
  Reason reason = Reason::fence_incomplete;
};
using CoreInput =
    std::variant<GatewayInput, TransportObserved, FenceAck, SessionFact, FenceIncomplete>;

class CorePortAdapter {
public:
  static constexpr std::size_t kMaxLiveActivations = 1024, kRememberedFinal = 4096,
                               kMaxPendingFences = 256, kMaxParentFenceMemory = 1024;

  // `client` and `settings` outlive the adapter; `clock` returns core active time.
  CorePortAdapter(Client &client, const ClientSettings &settings,
                  std::function<std::int64_t()> clock);

  // GatewayPort::try_activate. ACCEPTED_TO_LANE is not gateway acceptance.
  PortResult try_activate(const Activation &activation);
  // GatewayPort::try_control. Carries no new-order permission.
  PortResult try_control(const Control &control);
  // GatewayPort::request_fence. Never refused because an ordinary lane is full.
  PortResult request_fence(const Fence &fence);
  // Translate one Client event into zero or more ordered core inputs.
  void translate(const ClientEvent &event, std::vector<CoreInput> &out);

  // Projections for evidence and tests.
  std::size_t live_activations() const noexcept { return live_.size(); }
  std::size_t pending_fences() const noexcept { return fences_.size(); }
  std::size_t open_parent_slots() const noexcept;
  std::optional<std::uint8_t> parent_slot_of(const ActivationKey &activation) const;

private:
  enum class Phase : std::uint8_t { queued, started, final };
  struct Live {
    std::uint8_t session = 0, parent_slot = 0;
    ChildId child;
    Phase phase = Phase::queued;
    PortDisposition final_disposition = PortDisposition::unknown;
  };
  struct ParentSlot {
    bool used = false, fenced = false;
    ParentId parent;
    contracts::DispatchToken token;
    std::uint32_t live = 0;
  };
  struct PendingFence {
    Fence request;
    std::uint64_t gateway_generation = 0;
  };

  std::optional<std::uint8_t> session_slot(const SessionKey &key, std::uint32_t endpoint) const;
  std::optional<std::uint8_t> acquire_parent_slot(const ParentId &parent,
                                                  const contracts::DispatchToken &token);
  void release_parent_slot(std::uint8_t slot);
  void publish_view();
  void settle(const ActivationKey &activation, PortDisposition disposition);
  PortDisposition disposition_for(const ActivationKey &activation,
                                  const std::map<ActivationKey, FenceOutcome> &listed) const;
  static PortDisposition classify(contracts::TransportOutcomeKind kind, bool final);

  Client &client_;
  const ClientSettings &settings_;
  std::function<std::int64_t()> clock_;
  std::map<ActivationKey, Live> live_;
  std::map<ActivationKey, PortDisposition> remembered_;
  std::deque<ActivationKey> remembered_order_;
  std::array<ParentSlot, kParentSlots> parents_{};
  std::deque<PendingFence> fences_;
  // Fence generation each scope was last fenced at; an activation planned before it
  // (token generation below it) is stale and never reopens that scope.
  std::uint64_t run_fenced_ = 0;
  std::array<std::uint64_t, kMaxSessions> session_fenced_{};
  // Scopes a fence closed in the view until a later-planned activation reopens them.
  bool run_closed_ = false;
  std::array<bool, kMaxSessions> session_closed_{};
  std::map<ParentId, std::uint64_t> parent_fenced_;
};

} // namespace atlas::order_gateway::core_port
