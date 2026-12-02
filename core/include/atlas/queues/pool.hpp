// Bounded preallocated byte ownership pool for descriptors that cross SPSC lanes.
// A generation and explicit owner guard every read, transfer and release. Ownership
// methods use try_lock so contention is explicit backpressure, not a blocked core.
// This is buffer ownership only; it supplies no mutable-book reclamation mechanism.
#pragma once
#include <algorithm>
#include <array>
#include <atlas/contracts/common.hpp>
#include <limits>
#include <mutex>
#include <span>
namespace atlas::queues {
template <std::size_t Slots, std::size_t Bytes> class OwnedPool {
  struct Slot {
    std::array<std::uint8_t, Bytes> bytes{};
    std::uint64_t generation{1}, owner{};
    std::size_t size{};
  };
  std::array<Slot, Slots> slots_{};
  std::mutex mutex_;
  std::uint32_t id_;
  // Check all handle attributes under the lock; stale handles cannot alias reuse.
  bool matches(const contracts::PoolHandle &h) const noexcept {
    return h.pool == id_ && h.slot < Slots && h.owner != 0 && slots_[h.slot].owner == h.owner &&
           slots_[h.slot].generation == h.generation && slots_[h.slot].size == h.bytes;
  }

public:
  // Assign a nonzero manifest pool identity; storage is allocated with the pool.
  explicit OwnedPool(std::uint32_t id) : id_(id) { assert(id != 0); }
  // Copy admitted bytes into a free slot, retaining exclusive producer ownership.
  std::optional<contracts::PoolHandle> acquire(std::uint64_t owner,
                                               std::span<const std::uint8_t> bytes) {
    std::unique_lock<std::mutex> lock(mutex_, std::try_to_lock);
    if (!lock || owner == 0 || bytes.size() > Bytes)
      return std::nullopt;
    for (std::size_t i = 0; i < Slots; ++i)
      if (slots_[i].owner == 0 &&
          slots_[i].generation != std::numeric_limits<std::uint64_t>::max()) {
        auto &s = slots_[i];
        std::copy(bytes.begin(), bytes.end(), s.bytes.begin());
        s.size = bytes.size();
        s.owner = owner;
        return contracts::PoolHandle{id_, static_cast<std::uint32_t>(i), s.generation, owner,
                                     s.size};
      }
    return std::nullopt;
  }
  // Transfer ownership before publishing the descriptor; the old handle is stale.
  std::optional<contracts::PoolHandle> transfer(contracts::PoolHandle h, std::uint64_t receiver) {
    std::unique_lock<std::mutex> lock(mutex_, std::try_to_lock);
    if (!lock || !matches(h) || h.generation >= std::numeric_limits<std::uint64_t>::max() - 1 ||
        receiver == 0 || receiver == h.owner)
      return std::nullopt;
    slots_[h.slot].owner = receiver;
    ++slots_[h.slot].generation;
    h.owner = receiver;
    ++h.generation;
    return h;
  }
  // Copy to receiver-owned storage; never return a span that outlives the lock.
  bool read(const contracts::PoolHandle &h, std::span<std::uint8_t> output) {
    std::unique_lock<std::mutex> lock(mutex_, std::try_to_lock);
    if (!lock || !matches(h) || output.size() < h.bytes)
      return false;
    const auto &s = slots_[h.slot];
    std::copy_n(s.bytes.begin(), s.size, output.begin());
    return true;
  }
  // Explicit receiving-owner release retires the generation; no implicit eviction.
  bool release(const contracts::PoolHandle &h) {
    std::unique_lock<std::mutex> lock(mutex_, std::try_to_lock);
    if (!lock || !matches(h))
      return false;
    auto &s = slots_[h.slot];
    s.owner = 0;
    s.size = 0;
    if (s.generation != std::numeric_limits<std::uint64_t>::max())
      ++s.generation;
    return true;
  }
};
} // namespace atlas::queues
