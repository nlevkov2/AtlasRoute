// Bounded implementation-private committed root of all mutable engine trading state
// (core-oms spec §2.1, §4–§6, §8, §11).
//
// Purpose: CoreState is the single committed root owned by the CoreRuntime thread:
// parents, children, waves, grants, jobs, sessions, activations/fences, idempotency,
// candidate views and public cuts, timers, public events, the committed outbox and the
// opaque FinanceStateHandle supplied by the financial authority. Rows are immutable
// shared values; a transaction clones only the rows it touches into a replacement
// root and installs it with one nonthrowing pointer swap. Readers receive the
// immutable root (or projections built from it) and can never observe a half
// transition.
// Ownership: engine/core. Financial meaning lives behind the finance handle; this root
// stores NO parallel cash, fee or posting book. Source-capacity holds and scheduling
// grants are core-owned and have different units from financial reservations.
// Thread/role: core thread mutates (through CoreTransaction); others read immutably.
// Units/identity: Rational progress in the parent basis; integer native steps;
// nanoseconds in the run clock domain; IDs from one run/boot prefix, never reused.
// Bounds: RuntimePolicyV1 table caps are checked at admission/authorization.
// Replay: digest() is a canonical SHA-256 over every decision-relevant field (candidate
// views, applied report hashes, outbox effects and idempotent outcomes by full content)
// and is compared by replay after each decision. The public event queue is a bounded
// projection output covered only through api_event_seq.
#pragma once
#include <atlas/execution/financial_port.hpp>
#include <atlas/execution/gateway_port.hpp>
#include <atlas/execution/timers.hpp>
#include <deque>
#include <map>
#include <memory>
#include <set>
#include <span>
#include <string>

namespace atlas::execution {

// Total order over SessionKey for table lookup (SessionKey has no comparison).
struct SessionOrder {
  // Compare run, endpoint, segment, session and epoch lexicographically.
  bool operator()(const SessionKey &a, const SessionKey &b) const noexcept;
};
// Equality of every SessionKey component.
bool same_session(const SessionKey &a, const SessionKey &b) noexcept;

enum class Blocker : std::uint8_t {
  unknown_child = 1,
  reconciliation = 2,
  risk = 3,
  deadline = 4,
  data = 5,
  // A live child's latest cancel was rejected by the venue (core-oms §5.2); derived in
  // refresh_parent and shown as the parent reason CANCEL_REJECTED, or AWAITING_FILL_GROUP
  // when every such child is already venue-proven terminal (projection only; the blocker
  // and primary condition are the same either way). Not digested.
  cancel_rejected = 6
};

struct ParentRow {
  ParentId id;
  ClientId client;
  std::string instruction_id;
  c::ParentSpec spec;
  std::string etag;
  std::uint64_t decision_version = 1, configuration_version = 1, accounting_revision = 0;
  c::ParentLifecycle lifecycle = c::ParentLifecycle::active;
  std::optional<c::TerminalOutcome> outcome;
  std::string terminal_reason, control_reason;
  Rational target, confirmed, historical, atom;
  std::int64_t start_ns{}, end_ns{}, deadline_ns{}, admitted_ns{}, since_ns{};
  std::optional<GrantId> live_grant;
  std::optional<JobId> live_job;
  std::optional<WaveId> open_wave;
  std::vector<ChildId> children;
  std::vector<GrantId> grants;
  c::CorrectionState correction_state = c::CorrectionState::none;
  bool resume_required = false, deficit = false, deadline_passed = false;
  bool explicit_cancel = false, failure = false;
  std::uint64_t fence_generation{};
  std::uint32_t retry_attempts{};
  bool parked = false;
  // A wave of this parent reconciled with no execution (for example an unfilled IOC):
  // no new grant is released until a market update changes the candidate view of one of
  // its allowed instruments, so a zero-fill wave cannot be retried against the same view.
  bool awaiting_fresh_view = false;
  std::set<Blocker> blockers;
  std::vector<std::uint64_t> bins; // schedule bins resolved at admission
};

enum class SendState : std::uint8_t {
  unsent = 1,
  possibly_started = 2,
  frame_submitted = 3,
  proven_zero = 4
};

struct ChildRow {
  ChildId id;
  ParentId parent;
  WaveId wave;
  InstrumentId instrument;
  Side side{};
  TimeInForce tif{};
  OrderLimit limit;
  SessionKey session;
  std::uint32_t endpoint{};
  QuantityDomain domain{};
  c::AccountScope wallet{};
  std::int64_t original{}, historical{}, economic{}, leaves{}, unresolved{};
  c::ChildLifecycle lifecycle = c::ChildLifecycle::authorized;
  c::Cancellation cancellation = c::Cancellation::none;
  c::ExecutionCertainty certainty = c::ExecutionCertainty::not_sent;
  std::optional<std::string> terminal_reason;
  ActivationId activation;
  CommandId new_order_request;
  std::optional<CommandId> cancel_request, status_request;
  // Superseded cancel requests, oldest first (request_cancel is the only writer).
  std::vector<CommandId> retired_requests;
  Rational progress_per_native, economic_progress, historical_progress;
  Money cumulative_fees;
  ContentHash semantics;
  std::uint64_t mapping_version = 1;
  ReservationId reservation;
  SendState send = SendState::unsent;
  std::optional<std::int64_t> native_cumulative; // latest authoritative native cumulative
  bool native_terminal = false, accepted_seen = false, integrity_fault = false;
  bool financial_released = false;
  std::uint32_t status_attempts{};
  std::int64_t authorized_ns{}, last_private_ns{};
  std::uint32_t transport_revision{}; // highest applied gateway outcome revision
  // Native cumulative covered by the latest publication fence received for this child
  // (on its economic group, an OrderReport or a standalone PublicationFence). Its wave
  // reconciles only when every executed child's accounted history is covered.
  std::optional<std::int64_t> fenced_through;
  // A terminal OrderReport has been applied (later identical ones are duplicates).
  bool terminal_reported = false;
};

struct WaveRow {
  WaveId id;
  ParentId parent;
  ReservationId reservation;
  std::vector<ChildId> children;
  std::vector<c::SourceHold> holds;
  std::vector<ConflictId> components;
  c::WaveReconciliation state = c::WaveReconciliation::open;
  std::vector<c::ChannelCut> required_fence;
  bool any_execution = false, opaque = false;
  std::int64_t authorized_ns{};
  // Why the wave is BLOCKED (empty otherwise): FENCE_MISSING or FENCE_NOT_COVERED at
  // lifetime expiry after private resolution.
  std::string blocked_reason;
};

struct GrantRow {
  c::Grant grant;
  std::uint64_t revision = 1;
  std::optional<JobId> job;
  std::string last_reason;
  std::uint32_t attempts{};
  std::int64_t next_retry_ns{};
};

struct JobRow {
  JobId id;
  ParentId parent;
  GrantId grant;
  c::JobState state = c::JobState::queued;
  JobContextV1 context;
  ContentHash context_digest;
  std::shared_ptr<const std::vector<c::CandidateView>> actions;
  std::string stale_cause;
  bool physically_released = false, result_seen = false;
  ContentHash result_digest;
};

// A frame buffered beyond the applied cursor, with the coverage proof it arrived with
// (`previous` = the position it may follow; report_seq - 1 for unproven input).
struct PendingReport {
  ContentHash hash;
  wire::Bytes frame;
  std::uint64_t previous{};
};

struct SessionRow {
  SessionKey key;
  std::optional<ConnectionIncarnation> incarnation;
  bool ready = false, frozen = false, gap = false;
  // A ready fact arrived and its resume control has not been emitted yet (waiting for
  // the applied cursor to reach `resume_through` with no gap/window/freeze).
  bool resume_owed = false;
  std::uint64_t resume_through{};
  std::uint64_t applied{};
  std::map<std::uint64_t, PendingReport> window;
  std::uint64_t window_bytes{};
  std::map<std::uint64_t, ContentHash> applied_hashes;
  std::uint64_t gap_first{}, gap_last{};
  std::uint32_t replay_attempts{};
  std::optional<CommandId> replay_request;
  std::optional<std::uint64_t> failed_report; // financial failure blocks later economics
};

enum class ActivationState : std::uint8_t {
  committed = 1,
  delivered = 2,
  revoked = 3,
  retired = 4
};
struct ActivationRow {
  ActivationId id;
  ChildId child;
  std::uint32_t permit_slot{};
  std::uint64_t permit_generation{};
  bool permit_published = false;
  ActivationState state = ActivationState::committed;
  ContentHash digest;
  std::int64_t not_after_ns{};
  std::uint64_t fence_generation{};
};

enum class FenceState : std::uint8_t { requested = 1, acknowledged = 2 };
struct FenceRow {
  FenceRequestV1 request;
  FenceState state = FenceState::requested;
};

struct IdempotencyKey {
  std::uint64_t epoch{};
  ClientId client;
  std::uint8_t operation{};
  std::string resource, key;
  auto operator<=>(const IdempotencyKey &) const = default;
};
struct IdempotencyEntry {
  ContentHash semantics;
  c::CoreOutcome outcome;
  bool safety = false;
};

struct FragmentState {
  ChildId child;
  std::uint32_t version{};
  ContentHash whole;
  std::vector<std::optional<wire::Bytes>> parts;
  std::uint64_t bytes{};
};

struct IdCounters {
  std::uint64_t parent = 1, child = 1, grant = 1, job = 1, wave = 1, reservation = 1, command = 1,
                activation = 1, effect = 1, timer = 1;
};

struct QuarantineRecord {
  std::uint64_t core_seq{};
  std::string code;
  ContentHash frame_hash;
};

struct CoreState {
  RunLifecycle lifecycle = RunLifecycle::configured;
  std::uint64_t last_core_seq{};
  std::int64_t effective_ns{};
  std::uint64_t api_event_seq{};
  IdCounters ids;
  FinanceStateHandle finance;
  std::map<ParentId, std::shared_ptr<const ParentRow>> parents;
  std::map<ChildId, std::shared_ptr<const ChildRow>> children;
  std::map<WaveId, std::shared_ptr<const WaveRow>> waves;
  std::map<GrantId, std::shared_ptr<const GrantRow>> grants;
  std::map<JobId, std::shared_ptr<const JobRow>> jobs;
  std::map<SessionKey, std::shared_ptr<const SessionRow>, SessionOrder> sessions;
  std::map<ActivationId, ActivationRow> activations;
  std::map<std::uint64_t, FenceRow> fences;
  std::uint64_t fence_generation{};
  std::map<ConflictId, WaveId> component_locks;
  std::map<IdempotencyKey, IdempotencyEntry> idempotency;
  std::uint32_t safety_keys_used{};
  std::map<std::pair<ClientId, std::string>, ParentId> instructions;
  // Current views by construction (target first, so one target's views are contiguous).
  std::map<CandidateKey, std::shared_ptr<const c::CandidateView>> candidates;
  // Market generation at which the current view of each key was installed (same keys
  // as `candidates`).
  std::map<CandidateKey, std::uint64_t> candidate_generations;
  std::uint64_t market_generation{};
  // Market generation of the latest receiver invalidation of each instrument. A view or
  // job snapshot older than it may not authorize a child that depends on the instrument.
  // Bounded by the routed/received instrument universe (one entry per instrument).
  std::map<InstrumentId, std::uint64_t> source_withdrawals;
  std::map<std::pair<std::uint32_t, std::uint64_t>, c::ChannelCut> public_cuts;
  std::map<ExecutionId, FragmentState> fragments;
  TimerRegistry timers;
  std::deque<PublicEvent> events;
  std::vector<Effect> outbox;
  std::vector<QuarantineRecord> quarantine;
  bool stop_latched = false, writer_failed = false, account_fenced = false;
  std::set<std::string> account_fence_reasons;
  std::set<ChildId> prior_run_unresolved;
  bool new_run_barrier = true;
  std::uint64_t worker_lease_generation{};
  std::optional<JobId> worker_lease; // physical lease of the single worker
  std::int64_t drain_deadline_ns{};
  std::uint64_t correction_generation{};
};

// Layout version of `digest` (see its first hashed field).
inline constexpr std::uint16_t kStateDigestLayout = 4;
// Canonical decision digest of a committed root (finance contributes its own digest).
ContentHash digest(const CoreState &state);
// Every current candidate view of `target` (all constructions), in key order.
std::vector<std::shared_ptr<const c::CandidateView>> target_views(const CoreState &state,
                                                                  const InstrumentId &target);
// Whether any current candidate view names `target`.
bool has_target_view(const CoreState &state, const InstrumentId &target);
// Whether `view` names any of the sorted, unique `instruments` as target, consumed
// primitive resource or source book.
bool view_references_any(const c::CandidateView &view, std::span<const InstrumentId> instruments);
// Drop every candidate view depending on any of the sorted, unique `instruments`;
// returns the erased keys in key order.
std::vector<CandidateKey> erase_dependent_views(CoreState &state,
                                                std::span<const InstrumentId> instruments);
// Public-source refusal of one action view ("SOURCE_INVALIDATED" when an instrument it
// depends on was invalidated after `captured_generation` or after `installed_generation`,
// "SOURCE_UNAVAILABLE" for a dirty/unavailable source book), or empty when usable.
std::string source_refusal(const CoreState &state, const c::CandidateView &view,
                           std::uint64_t captured_generation,
                           std::optional<std::uint64_t> installed_generation);
// Exact unresolved progress U of a parent: sum of child U times frozen progress/step.
Rational unresolved_progress(const CoreState &state, const ParentRow &parent);
// Live unspent grant authority G of a parent.
Rational unspent_grant(const CoreState &state, const ParentRow &parent);
// True when a child can still fill or is uncertain (spec §4.2 terminal guards).
bool child_unresolved(const ChildRow &child) noexcept;
} // namespace atlas::execution
