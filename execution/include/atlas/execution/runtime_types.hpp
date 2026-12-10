// AtlasRoute core runtime contract vocabulary (proposed atlas-core-runtime/1.0.0).
//
// Purpose: owned, closed records exchanged between the single CoreRuntime owner and
// its producers/consumers: run binding and RuntimePolicyV1, the ordered CoreInput
// envelope (API commands, gateway facts, transport outcomes, fence ACKs, timers,
// worker notices, market cut/candidate updates, administrative inputs), committed
// effects (activations, controls, fences, planning jobs, API outcomes, public events)
// and the per-input decision record used by the journal and replay.
//
// Ownership: engine/core/OMS workstream. Shared-boundary review is required before
// promotion into core/include/atlas/contracts/runtime.hpp (spec §2.2, §13); until then
// these declarations live with the runtime and are NOT an approved shared release.
// Thread/role: values are plain owned data; any thread may construct them, only the
// core thread applies them. No record carries a pointer into mutable core state.
// Dependencies: shared execution/dispatch/wire contracts only.
// Units/identity: progress is exact Rational in the parent's frozen basis; native
// quantities are integer steps in the instrument's QuantityDomain; times are signed
// nanoseconds in the run's admitted (local monotonic or virtual) clock domain.
// Bounds: every list is bounded by RuntimePolicyV1 at admission; oversized inputs are
// refused before core admission, never truncated.
// Failure/replay: inputs are journaled in application order; replay re-applies them.
#pragma once
#include <atlas/contracts/dispatch.hpp>
#include <atlas/contracts/execution_v2.hpp>
#include <atlas/wire/codec.hpp>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <variant>
#include <vector>

namespace atlas::execution {
namespace c = atlas::contracts;
using c::ClientId;
using c::ConflictId;

struct ActivationIdTag {};
// One committed permission for one child's first new-order frame; never reused.
using ActivationId = OpaqueId<ActivationIdTag>;
struct TimerIdTag {};
// Stable registry identity of one armed timer generation.
using TimerId = OpaqueId<TimerIdTag>;

// Producer identities of the selected role arrangement (spec §3.3). Each producer has
// its own OwnerSeq domain; the core alone allocates CoreSeq.
enum class Producer : std::uint32_t {
  api = 1,
  io_private = 2,
  io_safety = 3,
  worker = 4,
  core_internal = 5,
  timer = 6,
  market = 7,
  admin = 8
};

// Static route of an instrument to its single owning segment/session and wallet.
struct InstrumentRoute {
  InstrumentId instrument;
  SessionKey session;
  QuantityDomain domain{};
  c::AccountScope wallet{};
  std::uint32_t endpoint{};
  std::uint64_t catalog_epoch{}, definition_version{};
};

// Manifest-bound runtime policy. All quotas/deadlines are LAB policy, not measurements.
struct RuntimePolicyV1 {
  RunId run;
  RunEpoch epoch;
  BootId boot;
  HostId host;
  ContentHash config_hash, catalog_hash, profile_hash;
  std::uint64_t id_prefix{};
  std::vector<InstrumentRoute> routes;
  // Public market channels this engine actually receives (core-oms spec: a publication
  // fence is covered by the RELEVANT channels' cuts). A wave's fence watermarks on other
  // channels (for example the LAB source channel the simulator also names next to the
  // native channel) are not waited for. A fence naming none of these channels never
  // reconciles (fail closed). Empty keeps the strict legacy rule: every watermark of the
  // fence must be covered.
  std::vector<ChannelId> public_channels;
  // Table bounds (spec §13 additional retained bounds).
  std::uint32_t lifetime_parents = 10000, live_parents = 64, active_children = 256,
                wave_children = 12, unresolved_waves = 64, live_grants = 64;
  std::uint32_t idempotency_keys = 100000, safety_keys = 1024, public_events = 10000;
  std::uint32_t report_window_frames = 256;
  std::uint64_t report_window_bytes = 1048576;
  std::uint32_t replay_batch_reports = 1024, child_tombstones = 65536;
  std::uint32_t timers = 4096;
  // In-memory CoreDecision retention (diagnostics window). The journal is the durable
  // record replay reads; when the window is full the oldest retained decision is
  // evicted and counted. 0 keeps no decisions in memory.
  std::uint32_t decision_retention = 4096;
  // Deadlines and retries in nanoseconds (spec §5.3, §6.3, §8.1, §10.2).
  std::int64_t job_budget_ns = 10'000'000, grant_expiry_ns = 1'000'000'000;
  std::vector<std::int64_t> retry_ns{1'000'000, 2'000'000, 4'000'000, 8'000'000, 16'000'000};
  std::int64_t liveness_retry_ns = 100'000'000;
  std::uint32_t rapid_attempts = 5;
  std::int64_t status_after_ns = 1'000'000'000, wave_lifetime_ns = 5'000'000'000,
               status_interval_ns = 1'000'000'000;
  std::uint32_t status_attempts = 3;
  std::int64_t missing_range_timeout_ns = 1'000'000'000;
  // Core-side fence ACK deadline. The gateway closes affected connections and reports
  // FENCE_INCOMPLETE at request + 2 s (order-gateway-client §14.3); the core waits that
  // long plus a delivery margin before latching FENCE_ACK_TIMEOUT, so an ordinary slow
  // fence is never escalated to an account fence ahead of the gateway's own verdict.
  std::int64_t fence_ack_timeout_ns = 2'500'000'000;
  std::uint32_t missing_range_attempts = 3;
  std::int64_t shutdown_drain_ns = 10'000'000'000;
  std::uint32_t search_nodes = 10000;
  // Named prior-bin volume profiles for static VWAP; TWAP uses equal bins (default 60,
  // the master schedule_bins bound) unless the parent names a profile for its count.
  std::map<std::string, std::vector<std::uint64_t>> volume_profiles;
  std::uint32_t twap_bins = 60;
  // Overload hysteresis percentages (spec §3.4).
  std::uint32_t optional_replan_stop_pct = 75, admission_refuse_pct = 90, admission_resume_pct = 50;
};

// Run lifecycle (spec §10.2). FAILED never returns to RUNNING in one run/boot domain.
enum class RunLifecycle : std::uint8_t {
  configured = 1,
  synchronizing = 2,
  ready = 3,
  running = 4,
  stopping = 5,
  draining = 6,
  sealed = 7,
  failed = 8
};

// ---------------------------------------------------------------- planner wrappers
// Runtime context frozen into a planning job (spec §6.3 JobContextV1).
struct JobContextV1 {
  RunId run;
  RunEpoch epoch;
  BootId boot;
  ContentHash config_hash, catalog_hash, profile_hash;
  GrantId grant;
  std::uint64_t grant_revision{};
  ParentId parent;
  std::uint64_t parent_config_version{}, parent_decision_version{};
  std::uint64_t account_revision{}, correction_generation{}, eligibility_generation{};
  std::int64_t deadline_ns{};
  std::uint32_t attempt{};
  ContentHash snapshot_digest;
  std::uint64_t lease_generation{};
};
// Worker result envelope echoing job identity, context digest and lease (spec §6.3).
struct PlanningResultEnvelopeV1 {
  JobId job;
  ContentHash context_digest;
  std::uint64_t lease_generation{};
  c::PlanningResult result;
};

// ---------------------------------------------------------------- gateway envelopes
// Committed activation intent for exactly one child frame (spec §9.1, §13).
struct ActivationEnvelopeV1 {
  ActivationId activation;
  c::AuthorizedChild child;
  ContentHash token_digest, command_hash;
  std::uint64_t parent_config_version{}, reservation_generation{};
  std::int64_t not_after_ns{};
  SessionKey session;
  std::uint32_t endpoint{};
  CommandId request;
  wire::NewOrder order;
  std::uint32_t permit_slot{};
  std::uint64_t permit_generation{};
};
// `resume` is the core's explicit permission for a reconciled session incarnation to
// carry new orders again (the gateway's READY_NEW). The core emits it only for a ready
// session with no report gap, no buffered window and no frozen state, at a coverage
// point at or beyond the gateway's reconciliation cut. It is a safety control: it
// carries no risk permission of its own; activations still need their permits.
enum class ControlKind : std::uint8_t {
  cancel = 1,
  status = 2,
  replay = 3,
  account_recovery = 4,
  resume = 5
};
// Safety control intent; carries no new risk permission (spec §9.1).
struct ControlIntent {
  ControlKind kind{};
  CommandId request;
  SessionKey session;
  std::optional<ChildId> child;
  std::uint64_t first_report{}, last_report{};
};
enum class FenceScope : std::uint8_t {
  run = 1,
  parent = 2,
  component = 3,
  session = 4,
  account = 5
};
// Scoped monotone fence request (spec §9.2 FenceRequestV1).
struct FenceRequestV1 {
  RunId run;
  BootId boot;
  std::uint64_t generation{};
  FenceScope scope{};
  std::optional<ParentId> parent;
  std::optional<SessionKey> session;
  std::vector<ActivationId> affected;
  std::string reason;
  std::int64_t deadline_ns{};
};
// Classified per-activation disposition carried by FenceAckV1.
enum class SendDisposition : std::uint8_t {
  revoked_unclaimed = 1,
  zero_bytes = 2,
  partial = 3,
  full = 4,
  unknown = 5
};
struct ActivationDisposition {
  ActivationId activation;
  SendDisposition disposition{};
};
// Exact fence acknowledgement for every affected activation and connection (spec §9.2).
struct FenceAckV1 {
  c::FenceAck base;
  FenceScope scope{};
  std::vector<ActivationDisposition> dispositions;
};

// ---------------------------------------------------------------- inputs
enum class SessionFactKind : std::uint8_t { ready = 1, disconnect = 2, reset = 3 };
// Session readiness/disconnect fact; never by itself releases commitments. `ready` is
// sent when the gateway reports a reconciled incarnation (coverage complete through
// `latest_report_seq`, the last original it delivered); the core answers with a
// `resume` control once its own applied cursor covers that point.
struct SessionFactV1 {
  SessionKey session;
  ConnectionIncarnation incarnation;
  SessionFactKind kind{};
  std::uint64_t latest_report_seq{};
};
// Complete gateway frame with original directional report sequence (spec §8.1).
//
// Coverage contract (gateway/core report sequencing). The LAB server numbers every
// outbound frame (reports, heartbeats, replay wrappers, snapshot chunks) from one wire
// counter but retains and replays only material reports, so original report numbers are
// legitimately sparse. The gateway's session reducer is the authority on transport
// completeness: it delivers each material original exactly once, in original order, and
// only when every position before it is covered (directly observed, or inside a complete
// ReplayBatch interval). `previous_report_seq` states that proof: every position in
// (previous_report_seq, report_seq) is covered and carries no material report. The core
// remains the authority on economic application and applies a frame in order only when
// `previous_report_seq` equals its applied cursor; it never renumbers a report and never
// advances over a position without either a frame or this proof.
// nullopt = no proof (legacy/direct feeds): only report_seq - 1 is accepted as previous.
// `frame` is the complete frame (44-byte header + body) whose wire sequence is
// report_seq, and `frame_hash` is SHA-256 over exactly those bytes.
struct GatewayInputV1 {
  SessionKey session;
  ConnectionIncarnation incarnation;
  std::uint64_t report_seq{};
  wire::Bytes frame;
  ContentHash frame_hash;
  std::optional<std::uint64_t> previous_report_seq;
};
// Observed transport outcome for one activation attempt. The gateway publishes
// outcomes in revisions: a close with a write pending first yields a PROVISIONAL
// TRANSPORT_FAILED_UNKNOWN, then the completion callback yields the final
// zero/partial/full classification at a higher revision. The core applies revisions in
// increasing order only and never releases a commitment on a provisional outcome.
struct TransportObserved {
  ActivationId activation;
  c::SendAttempt attempt;
  c::TransportOutcome outcome;
  std::uint32_t outcome_revision{}; // 0 = unrevisioned single final outcome
  bool provisional = false;
};
// API command as admitted by the API reactor, with normalized semantic digest.
struct ApiCommandInput {
  c::CoreCommand command;
};
// Recorded timer firing; only applying it mutates state (spec §3.5).
struct TimerFired {
  TimerId timer;
  std::uint16_t kind{};
  std::array<std::uint8_t, 16> entity{};
  std::uint64_t generation{};
  std::int64_t deadline_ns{}, fired_ns{};
};
enum class WorkerNoticeKind : std::uint8_t { started = 1, released = 2 };
struct WorkerNotice {
  WorkerNoticeKind kind{};
  JobId job;
  std::uint64_t lease_generation{};
};
// Identity of one current candidate view: its construction. Direct, disseminated,
// depth-one recipe and depth-two composed rows for the same target and side coexist; a
// composed row shares its outer recipe id with the depth-one row and differs in depth.
// `kind` separates a direct row from a disseminated (opaque) row, both recipe-free.
// `composed` is the composition chain (CandidateView::composed_recipes as raw recipe
// values, outer first): two depth-two compositions with the same outer recipe and
// different inner recipes are different constructions and never replace each other.
// Producers building a key without a view (the engine publisher's ticker
// ConstructionKey) must fill `composed` from the same chain, or keys diverge.
struct CandidateKey {
  InstrumentId target;
  Side side{};
  c::OpportunityKind kind{};
  std::uint32_t recipe = 0; // 0 = no recipe
  std::uint32_t composition_depth = 0;
  std::vector<std::uint32_t> composed{}; // empty = no stated chain
  auto operator<=>(const CandidateKey &) const = default;
};
// The key of a view, from its own fields.
CandidateKey candidate_key(const c::CandidateView &view);
// Hash consistent with CandidateKey equality (every field, the chain in order), for
// unordered containers keyed by construction.
struct CandidateKeyHash {
  std::size_t operator()(const CandidateKey &key) const noexcept;
};

// Trusted candidate update from the ticker/implied port plus complete channel cuts.
// Applied in order: `invalidated` (every view depending on each instrument as its
// target, a consumed resource or a source book, e.g. a receiver withdrawal; jobs that
// captured such a view are superseded and older snapshots/views are refused by the
// gate), then `withdrawn` (exactly these constructions), then `candidates` (each
// replaces the view with its key), so a combined update keeps its fresh views.
struct MarketUpdate {
  std::vector<c::CandidateView> candidates;
  std::vector<c::ChannelCut> committed_cuts;
  std::vector<InstrumentId> invalidated;
  std::vector<CandidateKey> withdrawn;
};
enum class AdminKind : std::uint8_t {
  ready = 1,
  start_running = 2,
  shutdown = 3,
  writer_failure = 4,
  prior_child_resolved = 5,
  new_run_barrier = 6,
  stop_latch = 7,
  seal_confirmed = 8
};
// Administrative/internal continuation input; always journaled like external input.
struct AdminInput {
  AdminKind kind{};
  std::vector<std::array<std::uint8_t, 16>> entities;
  std::int64_t deadline_ns{};
  std::string reason;
};
// Post-commit delivery result of one committed effect. Live mode records receipts as
// internal continuation inputs so replay applies the recorded delivery facts instead
// of re-arbitrating transport availability.
struct DeliveredEffect {
  std::uint64_t effect{};
  std::uint8_t result{};       // OutboxResult
  std::uint32_t permit_slot{}; // activation permits
  std::uint64_t permit_generation{};
  std::vector<std::pair<ActivationId, std::uint8_t>> revocations; // fence: RevokeResult
};
struct OutboxReceipt {
  std::vector<DeliveredEffect> delivered;
};
using CoreInputBody =
    std::variant<ApiCommandInput, GatewayInputV1, TransportObserved, FenceAckV1, SessionFactV1,
                 TimerFired, WorkerNotice, PlanningResultEnvelopeV1, MarketUpdate, AdminInput,
                 OutboxReceipt>;
// Ordered admission envelope (spec §3.1, §13 CoreInputEnvelopeV1).
struct CoreInput {
  CommandId id;
  Producer producer{};
  std::uint64_t owner_sequence{};
  std::int64_t first_byte_ns{}, final_byte_ns{}, admitted_ns{};
  CoreInputBody body;
};

// ---------------------------------------------------------------- effects
// Bounded public event (API event sequence is distinct from CoreSeq).
struct PublicEvent {
  std::uint64_t sequence{};
  std::uint64_t cut{};
  std::string kind;
  std::optional<ParentId> parent;
  std::optional<ChildId> child;
  std::string detail;
};
// Planning job handed to the worker: immutable owned snapshot plus context.
struct PlanningJobEffect {
  c::PlanningJob job;
  JobContextV1 context;
  ContentHash context_digest;
};
struct SupersedeJobEffect {
  JobId job;
  std::uint64_t lease_generation{};
};
struct ApiOutcomeEffect {
  c::CoreOutcome outcome;
};
using EffectBody = std::variant<ActivationEnvelopeV1, ControlIntent, FenceRequestV1,
                                PlanningJobEffect, SupersedeJobEffect, ApiOutcomeEffect>;
// Committed effect with its commit sequence and zero-based effect ordinal.
struct Effect {
  std::uint64_t id{};
  std::uint64_t commit{};
  std::uint32_t ordinal{};
  EffectBody body;
};

// Decision classification recorded for every admitted input.
enum class DecisionKind : std::uint8_t {
  committed = 1,
  duplicate = 2,
  refused = 3,
  fault = 4,
  noop = 5
};
// Per-input decision record (spec §12.1 CoreDecision).
struct CoreDecision {
  CommandId input;
  std::uint64_t admission{}, commit{};
  std::int64_t effective_ns{};
  DecisionKind kind{};
  std::string code;
  std::uint64_t finance_revision{};
  ContentHash state_digest;
  std::vector<std::uint64_t> effects;
};

// Stable name for logs/journal of a decision classification.
const char *decision_name(DecisionKind kind) noexcept;
} // namespace atlas::execution
