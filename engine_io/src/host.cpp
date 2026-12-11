// Shared engine I/O reactor host implementation.
//
// Purpose and responsibilities
//   Implement `EngineIoHost`: one io_context, one thread, bounded turns, coalesced wakes
//   and the staged QUIESCE → CLOSE → RETIRE stop. See host.hpp for the full contract.
//
// Ownership and assumptions
//   * Only the host thread runs the context. Services' hooks are invoked only from
//     `run()`, so they need no locking against each other.
//   * Wakes are coalesced through `wake_pending_`: the first waker posts one no-op handler
//     and later wakers see the flag already set. The handler clears the flag before the
//     service pass runs, so a wake raised during that pass posts a fresh handler and is
//     never lost.
//   * The destructor never frees a service's graveyard object while a handler that may
//     reference it can still run: the context is drained of ready (canceled) handlers by
//     `poll()` first, then the context is destroyed, and only then the graveyard.
#include <atlas/engine_io/host.hpp>
#include <boost/asio/executor_work_guard.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/post.hpp>
#include <condition_variable>

namespace atlas::engine_io {

// Work guard wrapper kept out of the header so its type stays private.
struct EngineIoHost::Guard {
  boost::asio::executor_work_guard<boost::asio::io_context::executor_type> guard;
  std::mutex mutex;
  std::condition_variable finished;
  // Construct a guard holding the context's outstanding work open.
  explicit Guard(boost::asio::io_context &context) : guard(context.get_executor()) {}
};

namespace {
// Read the monotonic clock in nanoseconds for turn-lateness evidence.
std::int64_t now_ns() {
  return std::chrono::duration_cast<std::chrono::nanoseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}
} // namespace

// Construct the context and its work guard; nothing runs until start().
EngineIoHost::EngineIoHost(Settings settings)
    : settings_(settings), context_(std::make_unique<boost::asio::io_context>(1)),
      guard_(std::make_unique<Guard>(*context_)) {
  if (settings_.tick <= std::chrono::nanoseconds::zero() ||
      settings_.tick > std::chrono::milliseconds(1))
    settings_.tick = std::chrono::milliseconds(1);
  if (settings_.handlers_per_turn == 0)
    settings_.handlers_per_turn = 1;
  if (settings_.controls_per_service == 0)
    settings_.controls_per_service = 1;
}

// Construct with the specification's default settings.
EngineIoHost::EngineIoHost() : EngineIoHost(Settings{}) {}

// Stop and join if needed, then drain canceled handlers before destroying storage.
EngineIoHost::~EngineIoHost() {
  request_stop();
  if (thread_.joinable())
    thread_.join();
  // Ready handlers for canceled operations still reference service storage; execute them
  // (they observe a closed/retiring state and only account evidence) before destroying
  // the context. A handler whose operation never completes is destroyed with the context
  // without being invoked, which touches no service storage.
  context_->restart();
  for (int round = 0; round < 1024 && context_->poll() != 0; ++round) {
  }
  // Graveyard objects own sockets registered with this context, so they are destroyed
  // after the drain (no handler can run any more: the thread is joined) but before the
  // context, whose services their destructors deregister from. Handlers still pending in
  // the context hold only raw references and are destroyed without being invoked.
  {
    std::lock_guard<std::mutex> lock(graveyard_mutex_);
    graveyard_.clear();
  }
  guard_.reset();
  context_.reset();
}

// Hand out the borrowed executor; it confers no run/stop/join rights.
boost::asio::any_io_executor EngineIoHost::executor() const { return context_->get_executor(); }

// Attach one service before the host thread starts.
bool EngineIoHost::register_service(Service *service) {
  if (!service || started_.load(std::memory_order_acquire))
    return false;
  services_.push_back(service);
  return true;
}

// Start the single host thread exactly once.
bool EngineIoHost::start() {
  bool expected = false;
  if (!started_.compare_exchange_strong(expected, true))
    return false;
  running_.store(true, std::memory_order_release);
  thread_ = std::thread([this] { run(); });
  return true;
}

// Coalesce wakes into at most one outstanding posted no-op handler.
void EngineIoHost::wake() noexcept {
  if (wake_pending_.exchange(true, std::memory_order_acq_rel))
    return;
  // The handler only clears the flag; its purpose is to cut run_one_for short.
  boost::asio::post(*context_, [this] { wake_pending_.store(false, std::memory_order_release); });
}

// Request the staged stop; the host thread performs every phase itself.
void EngineIoHost::request_stop() noexcept {
  stop_requested_.store(true, std::memory_order_release);
  if (started_.load(std::memory_order_acquire))
    wake();
}

// True when the caller is the host thread.
bool EngineIoHost::on_host_thread() const noexcept {
  return thread_id_.load(std::memory_order_acquire) == std::this_thread::get_id();
}

// Keep a service object alive until the context has been destroyed.
void EngineIoHost::retain_until_destroyed(std::shared_ptr<void> object) {
  std::lock_guard<std::mutex> lock(graveyard_mutex_);
  graveyard_.push_back(std::move(object));
}

// Check one predicate across every registered service.
bool EngineIoHost::all(bool (Service::*predicate)() const) const {
  for (const auto *service : services_)
    if (!(service->*predicate)())
      return false;
  return true;
}

// Supervisor's bounded wait for the host to complete its stop.
HostStopResult EngineIoHost::join(std::chrono::nanoseconds timeout) {
  if (!started_.load(std::memory_order_acquire))
    return HostStopResult{};
  {
    std::unique_lock<std::mutex> lock(guard_->mutex);
    if (!guard_->finished.wait_for(lock, timeout,
                                   [this] { return finished_.load(std::memory_order_acquire); })) {
      std::lock_guard<std::mutex> result_lock(result_mutex_);
      HostStopResult pending = result_;
      pending.started = true;
      pending.reason = "JOIN_TIMEOUT";
      return pending;
    }
  }
  if (thread_.joinable())
    thread_.join();
  std::lock_guard<std::mutex> lock(result_mutex_);
  return result_;
}

// The host loop: bounded turns until the staged stop completes.
void EngineIoHost::run() {
  thread_id_.store(std::this_thread::get_id(), std::memory_order_release);
  enum class Phase { running, quiescing, retiring } phase = Phase::running;
  std::int64_t phase_deadline = 0;
  HostStopResult result;
  result.started = true;
  std::size_t first_service = 0;
  bool more_controls = false;
  std::int64_t expected_turn_end = now_ns();
  for (;;) {
    const auto turn_start = now_ns();
    // Lateness is measured against the tick-bounded expectation of the previous turn; it
    // is scheduling evidence, not a deadline.
    if (turn_start > expected_turn_end)
      result.max_turn_lateness_ns = std::max<std::uint64_t>(
          result.max_turn_lateness_ns, static_cast<std::uint64_t>(turn_start - expected_turn_end));
    // 1. Latched stop transitions.
    if (phase == Phase::running && stop_requested_.load(std::memory_order_acquire)) {
      for (auto *service : services_)
        service->begin_quiesce();
      phase = Phase::quiescing;
      phase_deadline = turn_start + settings_.quiesce_deadline.count();
    }
    if (phase == Phase::quiescing && (all(&Service::quiesced) || turn_start >= phase_deadline)) {
      result.quiesced = all(&Service::quiesced);
      if (!result.quiesced)
        result.deadline_hit = true;
      for (auto *service : services_)
        service->close_transports();
      phase = Phase::retiring;
      phase_deadline = turn_start + settings_.retirement_deadline.count();
    }
    if (phase == Phase::retiring) {
      if (all(&Service::retirement_complete)) {
        result.retired = true;
        result.reason = result.deadline_hit ? "RETIRED_AFTER_QUIESCE_DEADLINE" : "RETIRED";
        break;
      }
      if (turn_start >= phase_deadline) {
        result.deadline_hit = true;
        result.reason = "RETIREMENT_DEADLINE";
        break;
      }
    }
    // 2. Bounded control service, round-robin starting point so no service is always last.
    more_controls = false;
    for (std::size_t k = 0; k < services_.size(); ++k) {
      auto *service = services_[(first_service + k) % services_.size()];
      more_controls = service->poll_controls(settings_.controls_per_service) || more_controls;
    }
    if (!services_.empty())
      first_service = (first_service + 1) % services_.size();
    // 3. Ready handlers, bounded. Wait for the first one only when no control work
    // remains; otherwise poll so continuing controls cannot starve completions and
    // completions cannot starve controls.
    std::size_t executed = 0;
    if (more_controls)
      executed = context_->poll_one();
    else
      executed = context_->run_one_for(settings_.tick);
    while (executed != 0 && executed < settings_.handlers_per_turn && context_->poll_one() != 0)
      ++executed;
    turns_.fetch_add(1, std::memory_order_relaxed);
    expected_turn_end = now_ns() + settings_.tick.count();
  }
  result.turns = turns_.load(std::memory_order_relaxed);
  {
    std::lock_guard<std::mutex> lock(result_mutex_);
    result_ = result;
  }
  running_.store(false, std::memory_order_release);
  {
    std::lock_guard<std::mutex> lock(guard_->mutex);
    finished_.store(true, std::memory_order_release);
  }
  guard_->finished.notify_all();
}

} // namespace atlas::engine_io
