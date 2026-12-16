// Planning worker thread: bounded job/result lanes around a pluggable PlannerPort.
//
// Purpose and responsibilities
//   The core hands immutable owned `PlanningJobEffect`s to this worker through a bounded
//   SPSC job lane. The worker thread, for each job in order:
//     1. publishes a `WorkerNotice{started}` (the core moves the job QUEUED -> RUNNING);
//     2. runs `PlannerPort::choose` over the copied job with a per-job cancellation flag
//        that the core sets when it supersedes the job;
//     3. publishes the `PlanningResultEnvelopeV1` echoing job id, context digest and lease;
//     4. publishes `WorkerNotice{released}` so the core frees the single physical lease.
//   A job already superseded before it starts is not computed: only the released notice
//   is published. Results are advisory: the core revalidates every proposal against the
//   current committed state before authorizing anything.
//
// Pluggability
//   The planner is created by a factory supplied to the host. The default factory makes
//   the core's `DirectActionPlanner`; `"planner": "denomination"` selects the planning
//   workstream's DenominationPlanner (planner/), and any other PlannerPort plugs in the
//   same way.
//
// Threads and bounds
//   One worker thread. Lanes are SPSC: core -> worker (jobs, supersessions) and worker ->
//   core (outputs). A full output lane makes the worker wait (bounded spin with yield)
//   rather than drop a result, so the lease is always eventually released; the core
//   drains the output lane every turn. Planner work itself is bounded by the planner's
//   counted nodes (`RuntimePolicyV1::search_nodes`).
#pragma once
#include <atlas/core/catalog.hpp>
#include <atlas/engine/lanes.hpp>
#include <atlas/execution/planner_port.hpp>
#include <atlas/execution/runtime_types.hpp>
#include <atlas/planner/denomination_planner.hpp>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <variant>

namespace atlas::engine {

using PlannerFactory = std::function<std::unique_ptr<execution::PlannerPort>()>;
// Factory for the core's deterministic C1 one-direct-action planner.
PlannerFactory direct_planner_factory();
// Factory for the planning workstream's DenominationPlanner, bound to the fee and guard
// economics of every catalog instrument that has them (an action on an instrument
// without a binding is excluded by the planner) and to the catalog's exposure bases.
// Fails when no instrument yields economics.
Result<PlannerFactory, std::string> denomination_planner_factory(const CatalogData &catalog);

// The planner's own explanation of one computed job, published just before its result
// when the planner provides one (the DenominationPlanner's `plan` diagnostics: retained
// alternatives with exact progress and Money friction, per-action notes, deferrals).
struct PlannerDecision {
  JobId job;
  std::uint64_t lease_generation = 0;
  planner::PlanDiagnostics diagnostics;
};

// One worker output in publication order.
using WorkerOutput =
    std::variant<execution::WorkerNotice, execution::PlanningResultEnvelopeV1, PlannerDecision>;

class PlannerWorker {
public:
  PlannerWorker(PlannerFactory factory, std::size_t job_capacity, std::size_t output_capacity);
  ~PlannerWorker();
  PlannerWorker(const PlannerWorker &) = delete;
  PlannerWorker &operator=(const PlannerWorker &) = delete;

  // Start the worker thread.
  void start();
  // Ask the worker to finish its current job and exit; joins the thread.
  void stop();
  // Core: hand over one job; false when the job lane is full (the core retains it).
  bool submit(execution::PlanningJobEffect job);
  // Core: signal that a job lost authority (cancels it if running, skips it if queued).
  bool supersede(const execution::SupersedeJobEffect &supersession);
  // Core: drain one worker output, or nullopt.
  std::optional<WorkerOutput> poll() { return outputs_.try_pop(); }
  // Jobs computed and outputs published (evidence).
  std::uint64_t computed() const noexcept { return computed_.load(std::memory_order_relaxed); }

private:
  // Worker thread body.
  void run();
  // Publish one output, waiting (bounded by stop) while the output lane is full.
  void publish(WorkerOutput output);
  PlannerFactory factory_;
  SpscLane<execution::PlanningJobEffect> jobs_;
  SpscLane<execution::SupersedeJobEffect> supersessions_;
  SpscLane<WorkerOutput> outputs_;
  std::thread thread_;
  std::atomic<bool> stop_{false};
  std::atomic<bool> cancelled_{false};
  std::atomic<std::uint64_t> computed_{0};
  // Superseded job ids seen by the worker (bounded by the job lane's capacity window).
  std::vector<JobId> superseded_;
  // Job currently inside choose(); a supersession naming it raises the cancel flag.
  std::mutex current_mutex_;
  std::optional<JobId> current_;
};

} // namespace atlas::engine
