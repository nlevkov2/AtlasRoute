// Parent/child/wave/session reducers of the core OMS (core-oms spec §4, §5, §8, §9, §10).
//
// Purpose: pure transition functions applied inside one CoreTransaction: parent
// admission and controls (pause/cancel/resume/PATCH), private report sequencing per
// SessionKey with a bounded out-of-order window, economic group assembly and posting
// through FinancialPort, corrections, new-order/cancel rejects, transport outcomes,
// scoped dispatch fences and their exact acknowledgements, session disconnect/ready,
// wave/public-depletion reconciliation and parent terminal guards.
// Ownership: OMS owner (engine/core workstream). Economic meaning is finance's; these
// reducers stage native facts and consume finance-derived deltas only.
// Thread/role: core thread, inside a transaction; no socket, file or clock access.
// Invariants: lifecycle/cancellation/certainty are orthogonal; U is never reduced by
// a request, timeout, disconnect or local write; terminal children never regress;
// external facts exceeding authority are preserved and fenced, never clipped.
// Replay: deterministic over (root, input); no unordered iteration ties.
#pragma once
#include <atlas/execution/planner_port.hpp>
#include <atlas/execution/transaction.hpp>

namespace atlas::execution {

// ---- parent commands (API admission already applied idempotency/run checks)
// Create an ACTIVE parent from a validated spec; returns the HTTP status and code.
std::pair<std::uint16_t, std::string> admit_parent(CoreTransaction &txn,
                                                   const c::CoreCommand &command,
                                                   const c::ParentSpec &spec, ParentId &created);
// PAUSE_REQUESTED: revoke unspent work, fence unsent activations, cancel commitments.
std::pair<std::uint16_t, std::string> pause_parent(CoreTransaction &txn, const ParentId &id);
// CANCEL_REQUESTED monotonically from ACTIVE/PAUSE_REQUESTED/PAUSED.
std::pair<std::uint16_t, std::string> cancel_parent(CoreTransaction &txn, const ParentId &id);
// PAUSED -> ACTIVE after reconciliation and strict pre-deadline checks.
std::pair<std::uint16_t, std::string> resume_parent(CoreTransaction &txn, const ParentId &id);
// Apply a validated PATCH to a PAUSED parent with exact configuration ETag.
std::pair<std::uint16_t, std::string> amend_parent(CoreTransaction &txn, const ParentId &id,
                                                   const c::ParentAmendment &amendment,
                                                   const std::optional<std::string> &if_match);

// ---- shared control helpers
// Return live grants, supersede jobs, fence unsent activations and request cancels.
void revoke_parent_work(CoreTransaction &txn, const ParentId &id, const std::string &reason,
                        bool cancel_children);
// Request a scoped fence over unclaimed activations; withdraw undelivered ones now.
void request_fence(CoreTransaction &txn, FenceScope scope, std::optional<ParentId> parent,
                   std::optional<SessionKey> session, const std::string &reason);
// Request cancellation of a possibly live child (coalesced per child).
void request_cancel(CoreTransaction &txn, const ChildId &id);
// Ceiling on the cancel requests (current plus retired, from any origin) a child may
// have for the wave-lifetime timer to request another cancel, in any cancellation
// state (core-oms §5.2 allows REJECTED -> REQUESTED). The lifetime timer re-arms every
// lifetime while a child is unresolved, so without a ceiling a venue that keeps
// rejecting would grow the child's retired requests without bound. 3 = the original
// cancel plus at most two lifetime retries. Past it the child stays live with every
// hold and lock kept, the parent shows CANCEL_REJECTED (AWAITING_FILL_GROUP once the
// venue proves the child terminal and nothing else is in flight) and the child-status
// escalation owns it (fail closed). Explicit operator/deadline/stop cancels are not limited by it
// (each is one request per bounded external event).
inline constexpr std::size_t kLifetimeCancelCeiling = 3;
// Cancel requests ever allocated for a child: its current request plus retired ones
// (retired_requests holds superseded cancel requests only).
std::size_t cancel_requests_issued(const ChildRow &child) noexcept;
// True when the wave-lifetime timer may (re)request cancellation of `child`: never once
// the venue reported it natively terminal or its cancel CONFIRMED (missing economic
// groups can keep such a child non-terminal), else while fewer than
// kLifetimeCancelCeiling cancel requests were issued.
bool lifetime_may_cancel(const ChildRow &child) noexcept;
// Latch an account-wide dispatch fence with a stable reason.
void fence_account(CoreTransaction &txn, const std::string &reason);

// ---- private inputs
// Sequence a gateway frame per SessionKey and apply in original report order.
void apply_gateway_input(CoreTransaction &txn, const GatewayInputV1 &input);
// Apply an observed transport outcome to child certainty/commitment.
void apply_transport(CoreTransaction &txn, const TransportObserved &observed);
// Commit an exact fence acknowledgement; stale generations are recorded no-ops.
void apply_fence_ack(CoreTransaction &txn, const FenceAckV1 &ack);
// Apply session readiness/disconnect facts.
void apply_session_fact(CoreTransaction &txn, const SessionFactV1 &fact);
// Apply post-commit delivery receipts (activation queued, permits revoked).
void apply_receipt(CoreTransaction &txn, const OutboxReceipt &receipt);
// Apply trusted candidate views and complete public channel cuts.
void apply_market_update(CoreTransaction &txn, const MarketUpdate &update);

// ---- derived refresh
// Recompute one child's U/lifecycle and release proven-unneeded financial commitment.
void refresh_child(CoreTransaction &txn, const ChildId &id);
// Advance a wave's private/public reconciliation and release holds/locks when proven.
void refresh_wave(CoreTransaction &txn, const WaveId &id);
// True once every wave child is privately resolved and no fragment is pending.
bool wave_private_resolved(const CoreTransaction &txn, const WaveRow &wave);
// Wave lifetime expiry: re-arm while children are unresolved, else mark an unreconciled
// wave BLOCKED with its reason, keeping holds and locks (spec §5.3 reconcile timeout).
void expire_wave(CoreTransaction &txn, const WaveId &id);
// Recompute a parent's terminal/paused transitions, outcome and operational blockers.
void refresh_parent(CoreTransaction &txn, const ParentId &id);
// True when every §4.2 terminal guard holds for the parent.
bool terminal_guards(const CoreTransaction &txn, const ParentRow &parent);
// Primary display condition from the retained blocker set (spec §4.2 precedence).
c::OperationalCondition primary_condition(const ParentRow &parent) noexcept;
} // namespace atlas::execution
