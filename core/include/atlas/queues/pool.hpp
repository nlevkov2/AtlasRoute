// Bounded preallocated byte ownership pool for descriptors that cross SPSC lanes.
// A generation and explicit owner guard every read, transfer and release. Ownership
// methods use try_lock so contention is explicit backpressure, not a blocked core.
//
// The mutex guards slot metadata only (owner, generation, size, pin). Bytes are copied
// into a slot (acquire) and out of it (read) after the lock is dropped, while the slot
// is pinned. A 64 KiB copy therefore never widens the window in which the other
// thread's try_lock fails: the critical section is a metadata check plus, for acquire,
// the free-slot scan. A pinned slot is invisible to every handle operation, so its bytes
// can be neither observed half written nor recycled while they are being read.
//
// The `try_*` forms report why an operation did not happen (`PoolAccess`), so a caller
// can retry momentary contention with `retry_contended` and refuse an invalid handle at
// once. The original optional/bool forms are single attempts kept for existing callers.
// This is buffer ownership only; it supplies no mutable-book reclamation mechanism.
#pragma once
#include <algorithm>
#include <array>
#include <atlas/contracts/common.hpp>
#include <atomic>
#include <cassert>
#include <chrono>
#include <limits>
#include <mutex>
#include <optional>
#include <span>
#include <thread>
#include <type_traits>
namespace atlas::queues {

// Outcome of one pool operation attempt.
enum class PoolAccess : std::uint8_t {
  ok = 0,
  // The other party held the pool mutex, or the slot is pinned by an in-progress fill
  // or read. Momentary: the same call can succeed when it is retried.
  contended = 1,
  // No free slot (acquire only). A resource condition rather than contention.
  exhausted = 2,
  // Invalid arguments or handle: wrong pool, slot, owner, generation or size, an
  // output too small for the slot, or an exhausted generation. Retrying cannot help.
  refused = 3
};

// Result of an operation that yields a handle (acquire, transfer).
struct PoolGrant {
  PoolAccess access = PoolAccess::refused;
  contracts::PoolHandle handle{};
};

// Retry one pool operation while it reports contention, and only then.
//
// `attempt` is called until it returns anything other than `contended`, or until at
// least `min_attempts` calls have been made AND `budget` has elapsed since the first.
// Both bounds are required: the count keeps a coarse clock from ending the loop after
// one try, and the time budget keeps the bound meaningful when the lock holder has been
// descheduled (an emulated host can preempt for milliseconds). The caller yields between
// attempts and never blocks on the mutex. A refusal or exhaustion returns immediately.
template <class Attempt>
PoolAccess retry_contended(Attempt &&attempt, std::chrono::nanoseconds budget,
                           unsigned min_attempts) {
  const auto deadline = std::chrono::steady_clock::now() + budget;
  for (unsigned made = 1;; ++made) {
    const auto result = attempt();
    if (result != PoolAccess::contended)
      return result;
    if (made >= min_attempts && std::chrono::steady_clock::now() >= deadline)
      return result;
    std::this_thread::yield();
  }
}

template <std::size_t Slots, std::size_t Bytes> class OwnedPool {
  struct Slot {
    std::array<std::uint8_t, Bytes> bytes{};
    std::uint64_t generation{1}, owner{};
    std::size_t size{};
    // Set under the mutex while one thread copies bytes in or out without it; cleared
    // by that thread with release ordering once the copy is complete, which publishes
    // the bytes to whoever next observes the slot unpinned under the mutex.
    std::atomic<bool> pinned{false};
  };
  std::array<Slot, Slots> slots_{};
  std::mutex mutex_;
  std::uint32_t id_;
  // Classify a handle under the lock. Every attribute must match, so a stale handle
  // cannot alias reuse; a matching handle on a pinned slot is momentarily contended.
  PoolAccess classify(const contracts::PoolHandle &h) const noexcept {
    if (h.pool != id_ || h.slot >= Slots || h.owner == 0)
      return PoolAccess::refused;
    const auto &s = slots_[h.slot];
    if (s.owner != h.owner || s.generation != h.generation || s.size != h.bytes)
      return PoolAccess::refused;
    return s.pinned.load(std::memory_order_acquire) ? PoolAccess::contended : PoolAccess::ok;
  }

public:
  // Assign a nonzero manifest pool identity; storage is allocated with the pool.
  explicit OwnedPool(std::uint32_t id) : id_(id) { assert(id != 0); }

  // Reserve a free slot of `size` bytes for `owner` under the lock, let `fill` write
  // the bytes after the lock is dropped, then publish the handle.
  //
  // While `fill` runs the slot is owned and pinned, so no other acquire can choose it
  // and no read, transfer or release can see it. `fill` receives exactly `size` bytes
  // and must write all of them. It must be noexcept, enforced at compile time: a throw
  // between pin and unpin would wedge the slot pinned and owned for the rest of the run.
  template <class Fill>
  PoolGrant try_acquire_with(std::uint64_t owner, std::size_t size, Fill &&fill) {
    static_assert(std::is_nothrow_invocable_v<Fill &, std::span<std::uint8_t>>,
                  "a pool fill callback must be noexcept so the slot pin cannot leak");
    if (owner == 0 || size > Bytes)
      return {PoolAccess::refused, {}};
    std::size_t index = Slots;
    std::uint64_t generation = 0;
    {
      std::unique_lock<std::mutex> lock(mutex_, std::try_to_lock);
      if (!lock)
        return {PoolAccess::contended, {}};
      for (std::size_t i = 0; i < Slots; ++i) {
        auto &s = slots_[i];
        if (s.owner == 0 && !s.pinned.load(std::memory_order_relaxed) &&
            s.generation != std::numeric_limits<std::uint64_t>::max()) {
          s.owner = owner;
          s.size = size;
          // Relaxed is sufficient: every reader of the pin holds the same mutex.
          s.pinned.store(true, std::memory_order_relaxed);
          index = i;
          generation = s.generation;
          break;
        }
      }
      if (index == Slots)
        return {PoolAccess::exhausted, {}};
    }
    auto &s = slots_[index];
    fill(std::span<std::uint8_t>(s.bytes.data(), size));
    s.pinned.store(false, std::memory_order_release);
    return {PoolAccess::ok,
            contracts::PoolHandle{id_, static_cast<std::uint32_t>(index), generation, owner, size}};
  }
  // Copy admitted bytes into a free slot, retaining exclusive producer ownership.
  PoolGrant try_acquire(std::uint64_t owner, std::span<const std::uint8_t> bytes) {
    return try_acquire_with(owner, bytes.size(), [&bytes](std::span<std::uint8_t> slot) noexcept {
      std::copy(bytes.begin(), bytes.end(), slot.begin());
    });
  }
  // Single-attempt acquire for callers that do not distinguish contention from a full
  // pool.
  std::optional<contracts::PoolHandle> acquire(std::uint64_t owner,
                                               std::span<const std::uint8_t> bytes) {
    const auto grant = try_acquire(owner, bytes);
    if (grant.access != PoolAccess::ok)
      return std::nullopt;
    return grant.handle;
  }

  // Transfer ownership before publishing the descriptor; the old handle is stale.
  PoolGrant try_transfer(contracts::PoolHandle h, std::uint64_t receiver) {
    if (h.generation >= std::numeric_limits<std::uint64_t>::max() - 1 || receiver == 0 ||
        receiver == h.owner)
      return {PoolAccess::refused, {}};
    std::unique_lock<std::mutex> lock(mutex_, std::try_to_lock);
    if (!lock)
      return {PoolAccess::contended, {}};
    if (const auto access = classify(h); access != PoolAccess::ok)
      return {access, {}};
    slots_[h.slot].owner = receiver;
    ++slots_[h.slot].generation;
    h.owner = receiver;
    ++h.generation;
    return {PoolAccess::ok, h};
  }
  // Single-attempt transfer for existing callers.
  std::optional<contracts::PoolHandle> transfer(contracts::PoolHandle h, std::uint64_t receiver) {
    const auto grant = try_transfer(h, receiver);
    if (grant.access != PoolAccess::ok)
      return std::nullopt;
    return grant.handle;
  }

  // Validate the handle and pin its slot under the lock, then pass the slot's bytes to
  // `visit` after the lock is dropped. The span is valid only during the call: it never
  // outlives the pin, and the slot cannot be released or recycled while pinned. `visit`
  // must be noexcept (compile-time enforced) so the pin cannot leak through a throw.
  template <class Visit> PoolAccess try_read_with(const contracts::PoolHandle &h, Visit &&visit) {
    static_assert(std::is_nothrow_invocable_v<Visit &, std::span<const std::uint8_t>>,
                  "a pool visit callback must be noexcept so the slot pin cannot leak");
    {
      std::unique_lock<std::mutex> lock(mutex_, std::try_to_lock);
      if (!lock)
        return PoolAccess::contended;
      if (const auto access = classify(h); access != PoolAccess::ok)
        return access;
      slots_[h.slot].pinned.store(true, std::memory_order_relaxed);
    }
    auto &s = slots_[h.slot];
    visit(std::span<const std::uint8_t>(s.bytes.data(), s.size));
    s.pinned.store(false, std::memory_order_release);
    return PoolAccess::ok;
  }
  // Copy to receiver-owned storage; never return a span that outlives the pin.
  PoolAccess try_read(const contracts::PoolHandle &h, std::span<std::uint8_t> output) {
    if (output.size() < h.bytes)
      return PoolAccess::refused;
    return try_read_with(h, [&output](std::span<const std::uint8_t> bytes) noexcept {
      std::copy(bytes.begin(), bytes.end(), output.begin());
    });
  }
  // Single-attempt read for existing callers.
  bool read(const contracts::PoolHandle &h, std::span<std::uint8_t> output) {
    return try_read(h, output) == PoolAccess::ok;
  }

  // Explicit receiving-owner release retires the generation; no implicit eviction.
  PoolAccess try_release(const contracts::PoolHandle &h) {
    std::unique_lock<std::mutex> lock(mutex_, std::try_to_lock);
    if (!lock)
      return PoolAccess::contended;
    if (const auto access = classify(h); access != PoolAccess::ok)
      return access;
    auto &s = slots_[h.slot];
    s.owner = 0;
    s.size = 0;
    if (s.generation != std::numeric_limits<std::uint64_t>::max())
      ++s.generation;
    return PoolAccess::ok;
  }
  // Single-attempt release for existing callers.
  bool release(const contracts::PoolHandle &h) { return try_release(h) == PoolAccess::ok; }
};
} // namespace atlas::queues
