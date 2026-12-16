// Planning worker thread. See planner_worker.hpp.
// Ownership: engine host workstream. Worker thread for run(); core thread for the rest.
#include <algorithm>
#include <atlas/engine/planner_worker.hpp>
#include <chrono>

namespace atlas::engine {
namespace ex = atlas::execution;

// Default factory: the core's deterministic one-direct-action planner.
PlannerFactory direct_planner_factory() {
  return [] { return std::make_unique<ex::DirectActionPlanner>(); };
}

// The configuration is built once; each worker start gets its own planner instance.
Result<PlannerFactory, std::string> denomination_planner_factory(const CatalogData &catalog) {
  using R = Result<PlannerFactory, std::string>;
  auto config = std::make_shared<planner::DenominationPlannerConfig>();
  for (const auto &instrument : catalog.instruments)
    if (auto economics = planner::economics_from_catalog(catalog, instrument.id))
      config->instruments.push_back(std::move(economics.value()));
  if (config->instruments.empty())
    return R::failure("PLANNER_CONFIG: no catalog instrument has planner economics");
  config->bases = catalog.bases;
  return R(
      PlannerFactory([config] { return std::make_unique<planner::DenominationPlanner>(*config); }));
}

PlannerWorker::PlannerWorker(PlannerFactory factory, std::size_t job_capacity,
                             std::size_t output_capacity)
    : factory_(std::move(factory)), jobs_(job_capacity), supersessions_(job_capacity * 4),
      outputs_(output_capacity) {}

PlannerWorker::~PlannerWorker() { stop(); }

void PlannerWorker::start() {
  if (!thread_.joinable())
    thread_ = std::thread([this] { run(); });
}

void PlannerWorker::stop() {
  stop_.store(true, std::memory_order_release);
  cancelled_.store(true, std::memory_order_release);
  if (thread_.joinable())
    thread_.join();
}

bool PlannerWorker::submit(ex::PlanningJobEffect job) { return jobs_.try_push(std::move(job)); }

bool PlannerWorker::supersede(const ex::SupersedeJobEffect &supersession) {
  {
    // A running job is cancelled at once (choose() polls the flag every 64 nodes).
    std::lock_guard lock(current_mutex_);
    if (current_ && *current_ == supersession.job)
      cancelled_.store(true, std::memory_order_release);
  }
  return supersessions_.try_push(supersession);
}

// Publish one output; a full lane waits for the core to drain rather than losing it.
void PlannerWorker::publish(WorkerOutput output) {
  while (!outputs_.try_push(output)) {
    if (stop_.load(std::memory_order_acquire))
      return;
    std::this_thread::sleep_for(std::chrono::microseconds(200));
  }
}

// Worker loop: started notice, bounded choice, result, released notice.
void PlannerWorker::run() {
  auto planner = factory_();
  while (!stop_.load(std::memory_order_acquire)) {
    while (auto superseded = supersessions_.try_pop())
      superseded_.push_back(superseded->job);
    // Keep only a bounded recent window of superseded identities.
    if (superseded_.size() > 4 * jobs_.capacity())
      superseded_.erase(superseded_.begin(),
                        superseded_.begin() +
                            static_cast<std::ptrdiff_t>(superseded_.size() - 4 * jobs_.capacity()));
    auto job = jobs_.try_pop();
    if (!job) {
      std::this_thread::sleep_for(std::chrono::microseconds(200));
      continue;
    }
    const auto lease = job->context.lease_generation;
    const auto skipped =
        std::find(superseded_.begin(), superseded_.end(), job->job.id) != superseded_.end();
    if (!skipped) {
      publish(ex::WorkerNotice{ex::WorkerNoticeKind::started, job->job.id, lease});
      {
        std::lock_guard lock(current_mutex_);
        current_ = job->job.id;
        cancelled_.store(false, std::memory_order_release);
      }
      ex::PlanningResultEnvelopeV1 envelope;
      envelope.job = job->job.id;
      envelope.context_digest = job->context_digest;
      envelope.lease_generation = lease;
      // A planner that explains itself publishes its diagnostics first; `plan` returns
      // exactly the `choose` result alongside them, so the core sees the same choice.
      if (const auto *explained =
              dynamic_cast<const planner::DenominationPlanner *>(planner.get())) {
        auto diagnostics = explained->plan(job->job, cancelled_);
        envelope.result = diagnostics.result;
        publish(PlannerDecision{job->job.id, lease, std::move(diagnostics)});
      } else
        envelope.result = planner->choose(job->job, cancelled_);
      {
        std::lock_guard lock(current_mutex_);
        current_.reset();
      }
      publish(std::move(envelope));
      computed_.fetch_add(1, std::memory_order_relaxed);
    }
    publish(ex::WorkerNotice{ex::WorkerNoticeKind::released, job->job.id, lease});
  }
}

} // namespace atlas::engine
