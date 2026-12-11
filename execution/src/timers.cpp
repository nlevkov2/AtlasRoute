// Core-owned bounded timer registry (core-oms spec §3.5). See timers.hpp for the
// ownership, generation and replay contract. Engine/core workstream; core thread only.
#include <atlas/execution/timers.hpp>

namespace atlas::execution {

// Arm/re-arm a key: the previous generation is replaced (its firing becomes a no-op).
std::optional<TimerId> TimerRegistry::arm(TimerKey key, std::int64_t deadline_ns,
                                          std::uint64_t id_prefix, std::size_t capacity) {
  auto existing = armed_.find(key);
  if (existing == armed_.end() && armed_.size() >= capacity)
    return std::nullopt; // overflow: caller stops new work, never drops a safety deadline
  if (existing != armed_.end()) {
    order_.erase({existing->second.deadline_ns, existing->second.ordinal, key});
    armed_.erase(existing);
  }
  auto generation = ++generations_[key];
  auto id = TimerId::generated(id_prefix, next_id_++);
  if (!id)
    return std::nullopt;
  Armed armed{id.value(), generation, next_ordinal_++, deadline_ns};
  armed_.emplace(key, armed);
  order_.insert({deadline_ns, armed.ordinal, key});
  return armed.id;
}

// Cancel the current generation; the generation counter stays advanced.
void TimerRegistry::cancel(TimerKey key) {
  auto existing = armed_.find(key);
  if (existing == armed_.end())
    return;
  order_.erase({existing->second.deadline_ns, existing->second.ordinal, key});
  armed_.erase(existing);
}

// List due firings in (deadline, arm ordinal, id) order without mutating the registry.
std::vector<TimerFired> TimerRegistry::due(std::int64_t now_ns, std::size_t limit) const {
  std::vector<TimerFired> fired;
  for (const auto &[deadline, ordinal, key] : order_) {
    if (deadline > now_ns || fired.size() >= limit)
      break;
    const auto &armed = armed_.at(key);
    fired.push_back(TimerFired{armed.id, static_cast<std::uint16_t>(key.kind), key.entity,
                               armed.generation, armed.deadline_ns, now_ns});
  }
  return fired;
}

// A firing is current when its key still holds the same generation and it is not early.
bool TimerRegistry::current(const TimerFired &fired) const {
  TimerKey key{static_cast<TimerKind>(fired.kind), fired.entity};
  auto existing = armed_.find(key);
  return existing != armed_.end() && existing->second.generation == fired.generation &&
         existing->second.id == fired.timer && fired.fired_ns >= existing->second.deadline_ns;
}

// Remove a consumed current firing.
void TimerRegistry::consume(const TimerFired &fired) {
  cancel(TimerKey{static_cast<TimerKind>(fired.kind), fired.entity});
}

// Look up the armed entry of a key.
std::optional<TimerRegistry::Armed> TimerRegistry::find(TimerKey key) const {
  auto existing = armed_.find(key);
  if (existing == armed_.end())
    return std::nullopt;
  return existing->second;
}

// Earliest armed deadline for live polling.
std::optional<std::int64_t> TimerRegistry::next_deadline() const {
  if (order_.empty())
    return std::nullopt;
  return std::get<0>(*order_.begin());
}
} // namespace atlas::execution
