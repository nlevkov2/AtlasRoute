// Fixed descriptor lanes over Boost.Lockfree SPSC. Each lane belongs to exactly one
// producer and one consumer; reactor roles must use separate instances. Capacity
// bounds descriptors, while separately budgeted pools retain large owned buffers.
// Debug registration refuses a second owner rather than silently using MPSC.
#pragma once
#include <atomic>
#include <boost/lockfree/spsc_queue.hpp>
#include <cassert>
#include <cstddef>
#include <mutex>
#include <thread>
#include <type_traits>
namespace atlas::queues {
template <class T, std::size_t Capacity> class SpscQueue {
  static_assert(Capacity > 0);
  static_assert(std::is_trivially_copyable_v<T> && sizeof(T) <= 256,
                "SPSC slots hold bounded trivial descriptors; retain payloads in pools");
  boost::lockfree::spsc_queue<T, boost::lockfree::capacity<Capacity>> queue_;
#ifndef NDEBUG
  std::mutex registration_;
  std::thread::id producer_, consumer_;
  // Serialize registration only in debug; normal transfers remain Boost operations.
  bool owner(std::thread::id &registered) {
    std::lock_guard<std::mutex> lock(registration_);
    if (registered == std::thread::id{})
      registered = std::this_thread::get_id();
    return registered == std::this_thread::get_id();
  }
#endif
public:
  // Try one owned copy; false means full or incorrect debug producer ownership.
  bool try_push(const T &value) {
#ifndef NDEBUG
    if (!owner(producer_))
      return false;
#endif
    return queue_.push(value);
  }
  // Try one FIFO transfer; false means empty or incorrect debug consumer ownership.
  bool try_pop(T &value) {
#ifndef NDEBUG
    if (!owner(consumer_))
      return false;
#endif
    return queue_.pop(value);
  }
  // Inspect producer-side free slots for health reporting, never for admission races.
  std::size_t write_available() const noexcept { return queue_.write_available(); }
};
// The independent monotone fault flag survives ordinary and safety lane exhaustion.
class StopLatch {
  std::atomic<bool> requested_{false};

public:
  // Request stop once; only a new run authorization domain creates a fresh latch.
  void request() noexcept { requested_.store(true, std::memory_order_release); }
  // I/O checks this before starting each new child frame, alongside its dispatch token.
  // Reserved cancel/status handling remains available under current control authorization.
  bool requested() const noexcept { return requested_.load(std::memory_order_acquire); }
};
} // namespace atlas::queues
