// CoreRuntime: the single owner of authoritative application order, admission and
// effect orchestration (core-oms spec §2.1, §3.1, §3.4, §7.3, §10, §11.1, §12).
//
// Purpose: apply(input) allocates the Admission CoreSeq, derives effective logical
// time max(previous, admitted), routes the input to its reducer inside one
// CoreTransaction, performs derived maintenance (parent refresh, grant release, job
// dispatch) in the same transaction, commits with one root swap at Commit CoreSeq
// (admission + 1), journals Admission/Decision, then delivers committed effects to the
// gateway port / worker / API queues. Live delivery receipts are queued as internal
// continuation inputs and applied (and journaled) like any other input, so replay
// reproduces the recorded delivery facts. Pre-commit failures leave the root intact;
// report-transaction failures additionally commit a separate ordered safety fault.
// ServiceScheduler implements the deterministic bounded fairness cycle of §3.4 over
// the ready lane heads supplied by the host.
// Ownership: engine/core. Thread/role: every method runs on the core thread only,
// except root()/snapshot(), which read an immutable committed root.
// Bounds: continuation inputs are bounded by the effects of one commit; the in-memory
// decision window holds at most policy.decision_retention entries (drop-oldest with an
// eviction counter; the journal keeps every decision).
// Replay: Mode::replay disables live delivery receipts and timer polling and uses a
// NullGatewayPort; recorded internal inputs drive identical reducers.
#pragma once
#include <atlas/execution/core_journal.hpp>
#include <atlas/execution/grants.hpp>
#include <atlas/execution/oms.hpp>
#include <atlas/execution/planning_coordinator.hpp>
#include <atlas/execution/projection.hpp>
#include <deque>
#include <mutex>

namespace atlas::execution {

enum class RuntimeMode : std::uint8_t { live = 1, replay = 2 };

struct RuntimeBinding {
  RuntimePolicyV1 policy;
  FinanceStateHandle initial_finance;
  // Stop-and-reconcile restart: old-run children that must be resolved before READY.
  std::set<ChildId> prior_run_unresolved;
  bool new_run_barrier = true;
};

class CoreRuntime {
public:
  // Bind policy, finance authority, transport port and optional permit table/journal.
  CoreRuntime(RuntimeBinding binding, const FinancialPort &finance, GatewayPort &gateway,
              PermitTable *permits, JournalSink *journal, RuntimeMode mode = RuntimeMode::live);
  // Apply one ordered input and its live continuations; returns the input's decision.
  CoreDecision apply(const CoreInput &input);
  // Due timer firings at `now` (live mode); the caller applies them as inputs.
  std::vector<TimerFired> due_timers(std::int64_t now_ns, std::size_t limit) const;
  // Immutable committed root.
  std::shared_ptr<const CoreState> root() const;
  // Coherent snapshot at the current committed cut.
  SnapshotProjectionV2 snapshot() const;
  // Most recent decisions in application order (including continuation inputs), at
  // most policy.decision_retention of them. Older decisions were either drained with
  // take_decisions() or evicted (counted by decisions_evicted()); both remain in the
  // journal, which is the authoritative record replay compares against.
  const std::deque<CoreDecision> &decisions() const noexcept { return decisions_; }
  // Drain the retained decisions in application order (explicit bounded consumption).
  std::vector<CoreDecision> take_decisions();
  // Decisions dropped from the window because it was full before being drained.
  std::uint64_t decisions_evicted() const noexcept { return decisions_evicted_; }
  // Every decision ever produced by this runtime (retained + drained + evicted).
  std::uint64_t decisions_total() const noexcept { return decisions_total_; }
  // Drain planning jobs handed to the worker lane.
  std::vector<PlanningJobEffect> take_jobs();
  // Drain job supersession signals for the worker.
  std::vector<SupersedeJobEffect> take_supersessions();
  // Drain API outcomes produced by committed commands.
  std::vector<c::CoreOutcome> take_outcomes();
  // Build the canonical internal input identity for a continuation.
  CoreInput internal(CoreInputBody body, std::int64_t admitted_ns);
  // Re-attempt delivery of retained outbox effects (e.g. after a full lane).
  void retry_outbox(std::int64_t now_ns);
  const RuntimePolicyV1 &policy() const noexcept { return policy_; }
  RuntimeMode mode() const noexcept { return mode_; }
  // Inject a scheduler implementation (default ReleaseScheduler).
  void set_scheduler(const SchedulerPort *scheduler) noexcept { scheduler_ = scheduler; }

private:
  // Apply exactly one input (no continuation draining).
  CoreDecision apply_one(const CoreInput &input);
  // Route an input body to its reducer inside the transaction.
  void reduce(CoreTransaction &txn, const CoreInput &input);
  // Apply an API command including idempotency lookup and atomic outcome storage.
  void reduce_command(CoreTransaction &txn, const c::CoreCommand &command);
  // Apply a recorded timer firing.
  void reduce_timer(CoreTransaction &txn, const TimerFired &fired);
  // Apply administrative lifecycle inputs.
  void reduce_admin(CoreTransaction &txn, const AdminInput &admin);
  // Shared derived maintenance after every reducer.
  void maintain(CoreTransaction &txn);
  // Commit a safety fault transaction after a refused report transaction.
  CoreDecision commit_fault(const CoreInput &input, const std::string &code,
                            std::uint64_t admission, std::int64_t effective_ns);
  // Deliver committed effects of one decision; returns a receipt for live mode.
  std::optional<OutboxReceipt> deliver(const std::vector<std::uint64_t> &effects);

  RuntimePolicyV1 policy_;
  const FinancialPort &finance_;
  GatewayPort &gateway_;
  PermitTable *permits_;
  JournalSink *journal_;
  RuntimeMode mode_;
  const SchedulerPort *scheduler_;
  ReleaseScheduler default_scheduler_;
  mutable std::mutex root_mutex_;
  std::shared_ptr<const CoreState> root_;
  // Retain one decision in the bounded window, evicting the oldest when full.
  void retain(const CoreDecision &decision);
  std::deque<CoreDecision> decisions_;
  std::uint64_t decisions_evicted_{}, decisions_total_{};
  std::deque<CoreInput> continuations_;
  std::vector<PlanningJobEffect> jobs_;
  std::vector<SupersedeJobEffect> supersessions_;
  std::vector<c::CoreOutcome> outcomes_;
  std::uint64_t internal_owner_seq_{};
  std::uint64_t sequence_{}; // last allocated CoreSeq (admission or commit)
  std::map<ActivationId, PermitTable::Permit> published_; // live permits to retire
  bool journal_lost_ = false;
};

// Deterministic bounded fairness over ready lane classes (spec §3.4). Cursors persist
// across rounds; a continuously ready class is visited every round.
class ServiceScheduler {
public:
  enum class Class : std::uint8_t {
    safety = 0,
    private_reports = 1,
    timers = 2,
    market = 3,
    api = 4,
    worker = 5,
    continuation = 6
  };
  struct Lane {
    Class cls{};
    std::uint32_t id{};
    std::size_t ready{};
  };
  struct Visit {
    Class cls{};
    std::uint32_t lane{};
    std::size_t take{};
  };
  // Plan one round over a snapshot of ready lanes; arrivals after it wait a round.
  std::vector<Visit> plan(const std::vector<Lane> &ready);

private:
  std::map<Class, std::uint32_t> cursor_;
};
} // namespace atlas::execution
