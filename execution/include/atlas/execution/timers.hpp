// One bounded core-owned timer registry with generations and recorded firings
// (core-oms spec §3.5).
//
// Purpose: arm(key, deadline) returns a stable TimerId and bumps the key's generation;
// cancel(key) invalidates the generation; due(now, limit) yields TimerFired inputs in
// (deadline, arm ordinal, timer id) order without mutating state. Only applying a
// recorded TimerFired input mutates the registry (consume) and the trading state; an
// old/cancelled generation firing is a recorded no-op and early firing is rejected.
// Ownership: core thread only; the registry is a value inside the committed CoreState
// root, so arming/cancelling is staged and installed atomically with its transition.
// Bounds: at most RuntimePolicyV1::timers live timers; arm overflow is reported to the
// caller, which must stop new work rather than drop a safety deadline.
// Replay: firings are inputs with their original generation and stamps; replay never
// polls a host clock for due work.
#pragma once
#include <atlas/execution/runtime_types.hpp>
#include <map>
#include <set>

namespace atlas::execution {

enum class TimerKind : std::uint16_t {
  grant_retry = 1,
  job_deadline = 2,
  child_status = 3,
  wave_lifetime = 4,
  parent_deadline = 5,
  schedule = 6,
  missing_range = 7,
  shutdown_drain = 8,
  fence_deadline = 9,
  grant_expiry = 10
};

struct TimerKey {
  TimerKind kind{};
  std::array<std::uint8_t, 16> entity{};
  auto operator<=>(const TimerKey &) const = default;
};

class TimerRegistry {
public:
  struct Armed {
    TimerId id;
    std::uint64_t generation{}, ordinal{};
    std::int64_t deadline_ns{};
  };
  // Arm or re-arm a key; returns nullopt on capacity exhaustion (caller fails closed).
  std::optional<TimerId> arm(TimerKey key, std::int64_t deadline_ns, std::uint64_t id_prefix,
                             std::size_t capacity);
  // Cancel the key's current generation; later firings of it become recorded no-ops.
  void cancel(TimerKey key);
  // List up to `limit` due firings at `now` in (deadline, ordinal, id) order; pure.
  std::vector<TimerFired> due(std::int64_t now_ns, std::size_t limit) const;
  // Validate a recorded firing; true when it is the current generation and not early.
  bool current(const TimerFired &fired) const;
  // Consume a current firing (removes the armed entry); call only after current().
  void consume(const TimerFired &fired);
  // Read the armed entry of a key, if any.
  std::optional<Armed> find(TimerKey key) const;
  // Number of live timers.
  std::size_t size() const noexcept { return armed_.size(); }
  // Earliest armed deadline, used by the live loop to sleep/poll.
  std::optional<std::int64_t> next_deadline() const;
  // Deterministic digest material: (key, generation, deadline) in key order.
  const std::map<TimerKey, Armed> &entries() const noexcept { return armed_; }

private:
  std::map<TimerKey, Armed> armed_;
  std::map<TimerKey, std::uint64_t> generations_;
  std::set<std::tuple<std::int64_t, std::uint64_t, TimerKey>> order_;
  std::uint64_t next_ordinal_ = 1, next_id_ = 1;
};
} // namespace atlas::execution
