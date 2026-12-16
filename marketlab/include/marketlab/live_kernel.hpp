// Owned live-input scheduling and immutable journal contracts for LAB replay.
// One event owner orders socket observations and timer deadlines against a
// monotonic clock; bounded pending work and preserved late-time facts prevent
// wall-clock changes or replay races from rewriting financial event order.
#pragma once
#include "marketlab/event_kernel.hpp"

#include <boost/asio/io_context.hpp>
#include <boost/asio/steady_timer.hpp>

#include <filesystem>
#include <fstream>
#include <functional>
#include <span>
#include <string>
#include <unordered_map>

namespace marketlab {

// Everything that can change exchange state. Values are part of the journal format.
enum class InputKind : std::uint16_t {
  Open = 1,             // opening book and market start
  Frame = 2,            // one complete gateway frame; source = endpoint
  Disconnect = 3,       // gateway transport lost; source = endpoint
  Tick = 4,             // gateway heartbeat timer; source = endpoint
  Step = 5,             // one background generator step
  Scenario = 6,         // one scripted event; source = its index
  NativeDefinition = 8, // v2 owner-ordered native definition loop, source = incremental channel
  NativeSnapshot = 9,   // v2 owner-ordered native snapshot loop, source = incremental channel
  Seal = 7,             // end of the run: no new orders, working orders ended
};

struct JournalEntry {
  SimTime effective; // logical time it was applied at
  SimTime requested; // ingress observation or timer deadline
  SimTime handled;   // clock when its turn came: handled - requested is the lateness
  InputKind kind;
  std::uint32_t source;
  std::vector<std::uint8_t> bytes;
};

// Applied inputs in their final order, one text line each, between a header and a footer line the
// caller chooses. Enough to replay a live run exactly (spec §9.2).
class InputJournal {
public:
  // Open the applied-input journal and persist its immutable configuration header.
  InputJournal(const std::filesystem::path &file, const std::string &header);
  // Persist original/effective/handled time and redacted bytes in final owner order.
  void append(const JournalEntry &entry);
  // Flush the owned output and refuse incomplete persistent evidence.
  void finish(const std::string &footer); // throws if anything failed to reach the file

  struct Contents {
    std::string header, footer;
    std::vector<JournalEntry> entries;
  };
  // Read a complete bounded framed request or immutable journal representation.
  static Contents read(const std::filesystem::path &file); // throws on a malformed or cut-off file

private:
  std::ofstream out_;
};

// Socket mode of the event kernel (spec §9.2). Network inputs are stamped when observed and timers
// keep their deadlines; both wait in one EventKernel, which orders them by time, then ordinal. An
// input observed before the last committed event takes that event's time instead of preceding it.
// Events run for at most kBatch of them or kRound of clock time before the sockets are polled
// again, so neither side starves the other even when the exchange cannot keep up. Runs on the
// io_context's single thread.
class LiveKernel {
public:
  using Clock = std::function<SimTime()>;
  // Apply the input at logical time `now`. Returns false if it no longer applies, for example a
  // frame whose connection has closed; such inputs are not journaled.
  using Apply =
      std::function<bool(std::span<const std::uint8_t> bytes, SimTime now, SimTime observed)>;
  static constexpr std::size_t kBatch = 256;
  static constexpr SimTime kRound = 2'000'000; // 2 ms

  // `journal` may be null and must outlive the kernel.
  LiveKernel(boost::asio::io_context &io, RunId run, Clock clock, InputJournal *journal = nullptr,
             std::size_t capacity = EventKernel::kDefaultCapacity, std::size_t safety_reserve = 0);

  // Stamp observed input and queue it once at the clamped owner-effective time.
  void admit(InputKind kind, std::uint32_t source, std::vector<std::uint8_t> bytes, Apply apply);
  // Forwarding hold: later frames and disconnects of `source` apply this long after they were
  // observed, never overtaking earlier ones. The journal keeps both times.
  void hold(std::uint32_t source, SimTime delay);
  // Set the current logical owner time for every subsequent event publication.
  void at(SimTime deadline, InputKind kind, std::uint32_t source, Apply apply);
  // Stop admission and cancel owner timers before destroying referenced services.
  void stop(); // nothing further runs

  struct Stats { // timers only; every late one still runs at its logical time
    std::uint64_t timers = 0, late = 0; // late: more than 1 ms past the deadline
    SimTime max_late = 0, last_late = 0;
    std::size_t max_pending = 0; // inputs and timers waiting at once
  };
  // Read bounded owner queue and timer high-water/lateness evidence.
  const Stats &stats() const { return stats_; }
  // Read logical owner time without consulting or changing wall-clock ordering.
  SimTime now() const { return kernel_.now(); }

private:
  struct Pending {
    SimTime requested;
    bool timer;
    std::vector<std::uint8_t> bytes;
    Apply apply;
  };
  // Retain an already admitted event payload and update queue high-water evidence.
  void add(Ordinal ordinal, Pending pending);
  // Return the running causal parent without retaining borrowed event storage.
  std::vector<Ordinal> parents() const;
  // Arrange owner-thread pumping without creating concurrent event reducers.
  void wake();
  // Run a bounded batch before allowing socket observations to progress.
  void pump();
  // Apply one admitted event at its effective time and journal the resolved outcome.
  void run(const Event &event);

  boost::asio::io_context &io_;
  boost::asio::steady_timer timer_;
  EventKernel kernel_;
  Clock clock_;
  InputJournal *journal_;
  std::unordered_map<Ordinal, Pending> pending_;
  struct Hold {
    SimTime delay = 0, last = 0; // `last`: latest effective time given out
  };
  std::unordered_map<std::uint32_t, Hold> holds_;
  std::optional<Ordinal> running_; // becomes the parent of anything scheduled meanwhile
  std::size_t capacity_, safety_reserve_;
  bool posted_ = false, stopped_ = false;
  Stats stats_;
};

} // namespace marketlab
