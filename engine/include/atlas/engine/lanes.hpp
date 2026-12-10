// Bounded hand-off lanes between the engine host's threads.
//
// Purpose and responsibilities
//   The engine host runs exactly one core thread (the sole caller of CoreRuntime, the
//   receiver owner runtimes, the ticker plant and the gateway Client), one planning worker
//   thread, one command-reader thread and one journal-writer thread. Values cross between
//   them only through the fixed-capacity lanes declared here:
//     * SpscLane<T>: a single-producer/single-consumer ring of owned values with a
//       capacity fixed at construction. Used for planning jobs (core -> worker), planning
//       results and worker notices (worker -> core) and parsed operator commands
//       (command reader -> core).
//   A full lane is reported to the producer (try_push returns false); nothing blocks,
//   allocates per element after construction, or drops silently. Each producer decides
//   what a full lane means for it (the core retains a job and retries; the command
//   reader reports the command as refused).
//
// Concurrency
//   head_ is written only by the consumer and tail_ only by the producer. The producer
//   publishes a slot with a release store of tail_ after the element is written; the
//   consumer acquires tail_ before reading it, and publishes the slot back with a
//   release store of head_ after the element is moved out. One slot is kept empty so that
//   head_ == tail_ unambiguously means empty.
#pragma once
#include <atomic>
#include <cstddef>
#include <optional>
#include <vector>

namespace atlas::engine {

template <class T> class SpscLane {
public:
  // Reserve `capacity` usable slots (one extra slot distinguishes full from empty).
  explicit SpscLane(std::size_t capacity) : slots_(capacity + 1) {}
  SpscLane(const SpscLane &) = delete;
  SpscLane &operator=(const SpscLane &) = delete;

  // Producer only: move `value` into the ring; false when the ring is full.
  bool try_push(T value) {
    const auto tail = tail_.load(std::memory_order_relaxed);
    const auto next = (tail + 1) % slots_.size();
    if (next == head_.load(std::memory_order_acquire))
      return false;
    slots_[tail] = std::move(value);
    tail_.store(next, std::memory_order_release);
    return true;
  }

  // Consumer only: move the oldest value out, or nullopt when the ring is empty.
  std::optional<T> try_pop() {
    const auto head = head_.load(std::memory_order_relaxed);
    if (head == tail_.load(std::memory_order_acquire))
      return std::nullopt;
    std::optional<T> out(std::move(slots_[head]));
    slots_[head] = T{};
    head_.store((head + 1) % slots_.size(), std::memory_order_release);
    return out;
  }

  // Approximate occupancy for evidence; exact only when both sides are quiescent.
  std::size_t size() const noexcept {
    const auto head = head_.load(std::memory_order_acquire);
    const auto tail = tail_.load(std::memory_order_acquire);
    return (tail + slots_.size() - head) % slots_.size();
  }
  // Usable capacity fixed at construction.
  std::size_t capacity() const noexcept { return slots_.size() - 1; }

private:
  std::vector<T> slots_;
  std::atomic<std::size_t> head_{0}, tail_{0};
};

} // namespace atlas::engine
