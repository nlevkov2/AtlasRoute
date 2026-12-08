#pragma once
#include <array>
#include <cstdint>
#include <functional>
#include <limits>
#include <stdexcept>
#include <unordered_set>
#include <vector>

namespace marketlab {

using SimTime = std::int64_t;   // simulation nanoseconds since run start
using Ordinal = std::uint64_t;  // stable insertion ordinal, unique within a run
using RunId = std::array<std::uint8_t, 16>;

struct Event {
    SimTime time;
    Ordinal ordinal;
    std::uint16_t type;
    std::uint32_t source;
    std::vector<Ordinal> parents;  // causal parents (spec §9.2)
    std::uint64_t payload;         // caller-owned handle; the kernel never interprets it
};

// `sequence` is the final application order; replay reproduces it exactly.
struct CommittedEvent {
    std::uint64_t sequence;
    Event event;
};

// Fails the run (capacity excess, scheduling into the past); never drops events silently.
class KernelError : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

// Deterministic discrete-event kernel, virtual-clock mode (spec §9.2).
// Order: (time, insertion ordinal). One owner thread; not thread-safe.
// shortcut: socket mode (wall-clock mapping, fair ingress draining, overdue tracking) not built yet;
// admit_external() already gives late inputs the required clamped effective time.
class EventKernel {
public:
    using Handler = std::function<void(const Event&, EventKernel&)>;
    static constexpr std::size_t kDefaultCapacity = 262'144;  // spec §9.3 initial heap bound

    explicit EventKernel(RunId run_id, std::size_t capacity = kDefaultCapacity);

    // Schedule at absolute time t >= now(). Returns the event's ordinal.
    Ordinal schedule(SimTime t, std::uint16_t type, std::uint32_t source,
                     std::uint64_t payload = 0, std::vector<Ordinal> parents = {});

    // Late inputs never precede committed events: effective time = max(observed, now()).
    Ordinal admit_external(SimTime observed, std::uint16_t type, std::uint32_t source,
                           std::uint64_t payload = 0, std::vector<Ordinal> parents = {});

    // Cancel a pending event. Returns false if it already ran, was cancelled, or never existed.
    bool cancel(Ordinal ordinal);

    // Drop cancelled entries from the heap. Call only at deterministic barriers.
    void compact();

    // Commit the next live event: advance now(), log it, then call the handler.
    // Returns false when no live event remains.
    bool step(const Handler& handler);

    // Step while the next live event is at or before `until`. Returns events committed.
    std::uint64_t run(const Handler& handler,
                      SimTime until = std::numeric_limits<SimTime>::max());

    SimTime now() const { return now_; }
    const RunId& run_id() const { return run_id_; }
    std::size_t pending() const { return live_.size(); }
    std::size_t heap_entries() const { return heap_.size(); }  // includes uncompacted cancels
    const std::vector<CommittedEvent>& log() const { return log_; }

private:
    bool drop_cancelled_top();  // returns true if a live event is on top

    RunId run_id_;
    std::size_t capacity_;
    SimTime now_ = 0;
    Ordinal next_ordinal_ = 0;
    bool in_handler_ = false;
    std::vector<Event> heap_;
    std::unordered_set<Ordinal> live_;
    std::vector<CommittedEvent> log_;
};

}  // namespace marketlab
