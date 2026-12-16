// Conservative client-side message pacing (spec §14.2).
//
// Purpose and responsibilities
//   Integer-nanosecond token buckets that estimate the simulator's new-order and control
//   credits so the client does not knowingly send a frame the gateway will refuse. The
//   gateway remains authoritative: a server credit rejection is delivered as a business
//   fact and never retried automatically.
//
// Role and ownership
//   One `TokenBucket` per (session, class), owned exclusively by the reactor's session
//   record; no two sessions share a bucket. Pure and deterministic under an injected
//   clock, so exact boundaries are tested with logical time.
//
// Semantics
//   * Debit once when a frame is claimed, never on partial suffix or duplicate completion.
//   * A fresh session starts at its admitted burst. A resumed session starts at zero,
//     because the server's buckets survive disconnect.
//   * Refill caps at burst and clamps elapsed time before multiplication, so a long idle
//     gap cannot overflow. A clock that steps backwards refills nothing.
//   * `keep_reserve` lets ordinary recovery controls leave the urgent cancel/status reserve
//     untouched: they may take only while more than the reserve remains, whereas urgent
//     controls may take the last token. Because refill adds to one balance, the reserve is
//     replenished first.
#pragma once
#include <cstdint>

namespace atlas::order_gateway {

class TokenBucket {
public:
  static constexpr std::int64_t kNanoPerToken = 1'000'000'000;
  // Construct with rate/burst (both positive, else the bucket never grants) at `now`.
  TokenBucket(std::uint32_t rate, std::uint32_t burst, bool start_full, std::int64_t now) noexcept;
  TokenBucket() noexcept = default;
  // Refill to `now` without spending.
  void refill(std::int64_t now) noexcept;
  // Whether one token could be taken while leaving `keep_reserve` whole tokens.
  bool available(std::int64_t now, std::uint32_t keep_reserve = 0) noexcept;
  // Take one token if available; returns false and changes nothing otherwise.
  bool take(std::int64_t now, std::uint32_t keep_reserve = 0) noexcept;
  // Whole tokens currently held (after the last refill).
  std::int64_t tokens() const noexcept { return nano_tokens_ / kNanoPerToken; }
  // Exact balance in nano-tokens for evidence.
  std::int64_t nano_tokens() const noexcept { return nano_tokens_; }
  // Earliest time at which `take(now, keep_reserve)` can succeed; `now` if already.
  std::int64_t next_available(std::int64_t now, std::uint32_t keep_reserve = 0) const noexcept;
  // Reset to zero balance at `now` (resume estimate).
  void zero(std::int64_t now) noexcept;
  std::uint32_t rate() const noexcept { return static_cast<std::uint32_t>(rate_); }
  std::uint32_t burst() const noexcept { return static_cast<std::uint32_t>(burst_); }

private:
  std::int64_t rate_ = 0, burst_ = 0, nano_tokens_ = 0, last_ = 0;
};

} // namespace atlas::order_gateway
