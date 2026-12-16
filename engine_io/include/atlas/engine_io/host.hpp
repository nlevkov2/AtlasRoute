// Shared engine market/order I/O reactor host.
//
// Purpose and responsibilities
//   Own the engine's single Boost.Asio I/O context, its work guard, the one I/O thread,
//   the bounded service pump, the coalesced wakeup mechanism, the thread identity and the
//   staged stop/retirement protocol. Reactor services (the order gateway today, the
//   market-data receiver after the coordinated G1 extraction) attach to it and receive a
//   borrowed executor; none of them owns a context or thread of its own.
//
// Role in the architecture
//   This is the "shared host extracted from NativeReceiverIo" of
//   docs/specs/order-gateway-client.md §4.2. It is deliberately new code: the receiver's
//   own reactor is unchanged until its owner adopts the borrowed-host construction route,
//   which is an explicit, separately reviewed integration dependency. Until then the
//   gateway is built and tested against this host in harnesses.
//
// Thread ownership and permitted mutation
//   * `start`, `register_service`, `request_stop`, `join` and destruction belong to the
//     cold supervisor thread. `wake` and the read-only accessors may be called from any
//     thread.
//   * Every service hook runs on the host thread only. Hooks are bounded: they never
//     block, never sleep, never run or restart the context recursively, and they return
//     whether they still have work so the pump can schedule a continuation.
//   * `executor()` is a borrowed executor. Holding it grants the right to initiate
//     asynchronous operations and post handlers, never to call run/restart/stop or join.
//
// Turn structure (bounded work, not a real-time promise)
//   One turn services latched stops, then every service's `poll_controls` in round-robin
//   order with a fixed budget, then at most `handlers_per_turn` ready Asio handlers. A
//   continuously nonempty control queue therefore can never starve socket completions.
//   The blocking wait inside a turn is `run_one_for(tick)`; a coalesced wake (one atomic
//   flag, at most one posted no-op handler outstanding) cuts it short. The tick is only a
//   fallback for a missed or coalesced wake; it is never a peer timeout.
//
// Stop protocol (spec §15.4)
//   QUIESCE: each service's `begin_quiesce` runs once; services stop starting new work but
//   keep handling reads, controls and in-progress writes. The host pumps until every
//   service reports `quiesced()` or the quiesce deadline passes.
//   CLOSE: each service's `close_transports` runs once (cancel/close on this thread).
//   RETIRE: the host keeps pumping completions until every service reports
//   `retirement_complete()` or the retirement deadline passes. `io_context::stop` is never
//   used as the first teardown action and is not treated as a completion drain.
//   The result distinguishes a clean retirement from a timed-out one; a timed-out host
//   keeps its context (and any graveyard objects) alive until destruction. Destruction
//   joins the thread, drains ready (canceled) handlers with `poll`, destroys graveyard
//   objects (whose sockets belong to this context), and only then destroys the context;
//   handlers that never completed are destroyed uninvoked and touch no storage.
#pragma once
#include <atomic>
#include <boost/asio/any_io_executor.hpp>
#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace boost::asio {
class io_context;
}

namespace atlas::engine_io {

// A reactor service attached to the host. Every method runs on the host thread.
class Service {
public:
  virtual ~Service() = default;
  // Service bounded control queues and housekeeping. `budget` is the maximum number of
  // control items to process in this turn. Return true when work remains, so the host
  // schedules a prompt continuation instead of waiting for the tick.
  virtual bool poll_controls(std::size_t budget) = 0;
  // Stop starting new business work; in-progress frames, reads and controls continue.
  virtual void begin_quiesce() = 0;
  // Return true once the service has no write in progress that quiescing must wait for.
  virtual bool quiesced() const = 0;
  // Cancel timers/connects/reads/writes and close every transport, retaining evidence.
  virtual void close_transports() = 0;
  // Return true once every asynchronous operation this service started has completed.
  virtual bool retirement_complete() const = 0;
  // Stable name for evidence and diagnostics.
  virtual const char *service_name() const noexcept = 0;
};

// Outcome of the staged host stop.
struct HostStopResult {
  bool started = false;
  bool quiesced = false;     // every service reported quiesced before close
  bool retired = false;      // every service retired all of its operations
  bool deadline_hit = false; // a quiesce or retirement deadline expired
  std::uint64_t turns = 0, max_turn_lateness_ns = 0;
  std::string reason;
};

class EngineIoHost {
public:
  struct Settings {
    // Fallback wait per turn when no wake arrives. At most 1 ms by specification.
    std::chrono::nanoseconds tick{1'000'000};
    // Ready Asio handlers executed per turn after the service pass.
    std::size_t handlers_per_turn = 64;
    // Control items per service per turn.
    std::size_t controls_per_service = 32;
    // Bounded stop phases.
    std::chrono::nanoseconds quiesce_deadline{1'000'000'000};
    std::chrono::nanoseconds retirement_deadline{4'000'000'000};
  };

  // Construct the context and work guard. Nothing runs until `start`.
  explicit EngineIoHost(Settings settings);
  // Construct with default settings.
  EngineIoHost();
  // Stops (if needed) and joins; destroys services' leftover graveyard objects only after
  // a final drain of canceled handlers.
  ~EngineIoHost();
  EngineIoHost(const EngineIoHost &) = delete;
  EngineIoHost &operator=(const EngineIoHost &) = delete;

  // Borrowed executor for socket construction and asynchronous initiation.
  boost::asio::any_io_executor executor() const;
  // Attach a service before `start`. Returns false after start or for a null service.
  bool register_service(Service *service);
  // Start the single host thread. Returns false if already started.
  bool start();
  // Coalesced, allocation-bounded wake: at most one posted no-op is outstanding.
  void wake() noexcept;
  // Request the staged stop. Asynchronous; callable from any thread, idempotent.
  void request_stop() noexcept;
  // Supervisor wait for the host thread to finish its stop, bounded by `timeout`.
  // Returns the stop result once the thread has exited; `started=false` if never run.
  // A timeout returns a result with `reason="JOIN_TIMEOUT"` and leaves the thread running.
  HostStopResult join(std::chrono::nanoseconds timeout);
  // True when called on the host thread.
  bool on_host_thread() const noexcept;
  // True while the host thread is running its loop.
  bool running() const noexcept { return running_.load(std::memory_order_acquire); }
  // Keep an object alive until the context itself is destroyed. Used by services whose
  // operations failed to retire before a deadline: their storage must outlive every
  // handler that may still reference it. Callable from the host or supervisor thread.
  void retain_until_destroyed(std::shared_ptr<void> object);
  // Turn statistics for evidence.
  std::uint64_t turns() const noexcept { return turns_.load(std::memory_order_relaxed); }

private:
  void run();
  bool all(bool (Service::*predicate)() const) const;

  Settings settings_;
  std::unique_ptr<boost::asio::io_context> context_;
  struct Guard;
  std::unique_ptr<Guard> guard_;
  std::vector<Service *> services_;
  std::thread thread_;
  std::atomic<std::thread::id> thread_id_{};
  std::atomic<bool> started_{false}, running_{false}, stop_requested_{false}, finished_{false};
  std::atomic<bool> wake_pending_{false};
  std::atomic<std::uint64_t> turns_{0};
  mutable std::mutex result_mutex_;
  HostStopResult result_;
  std::mutex graveyard_mutex_;
  std::vector<std::shared_ptr<void>> graveyard_;
};

} // namespace atlas::engine_io
