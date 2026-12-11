// Integer token-bucket pacing estimates; see credits.hpp for the policy.
//
// Ownership: one instance per session and class, reactor-thread only. All arithmetic is
// bounded: the balance never exceeds burst × 1e9 (< 2^63 for any u32 burst) and elapsed
// time is clamped to the refill horizon before multiplication.
#include <algorithm>
#include <atlas/order_gateway/credits.hpp>

namespace atlas::order_gateway {

// Construct a bucket at `now`, full (initial session) or empty (resume estimate).
TokenBucket::TokenBucket(std::uint32_t rate, std::uint32_t burst, bool start_full,
                         std::int64_t now) noexcept
    : rate_(rate), burst_(burst),
      nano_tokens_(start_full ? std::int64_t{burst} * kNanoPerToken : 0), last_(now) {}

// Refill in integer nano-tokens with overflow-safe elapsed clamping.
void TokenBucket::refill(std::int64_t now) noexcept {
  if (rate_ <= 0 || burst_ <= 0 || now <= last_)
    return;
  const std::int64_t cap = burst_ * kNanoPerToken;
  // Clamp first: beyond cap/rate (+1) nanoseconds the bucket is full anyway, and the
  // clamp keeps elapsed × rate below cap + rate.
  const std::int64_t elapsed = std::min<std::int64_t>(now - last_, cap / rate_ + 1);
  nano_tokens_ = std::min(cap, nano_tokens_ + elapsed * rate_);
  last_ = now;
}

// Whether a take would succeed now while preserving the reserve.
bool TokenBucket::available(std::int64_t now, std::uint32_t keep_reserve) noexcept {
  refill(now);
  return nano_tokens_ >= (std::int64_t{keep_reserve} + 1) * kNanoPerToken;
}

// Debit exactly one token when available.
bool TokenBucket::take(std::int64_t now, std::uint32_t keep_reserve) noexcept {
  if (!available(now, keep_reserve))
    return false;
  nano_tokens_ -= kNanoPerToken;
  return true;
}

// Earliest instant a take preserving the reserve can succeed.
std::int64_t TokenBucket::next_available(std::int64_t now,
                                         std::uint32_t keep_reserve) const noexcept {
  if (rate_ <= 0 || burst_ <= 0 || std::int64_t{keep_reserve} + 1 > burst_)
    return INT64_MAX;
  const std::int64_t need = (std::int64_t{keep_reserve} + 1) * kNanoPerToken;
  // Project the balance to `now` without mutating it.
  std::int64_t balance = nano_tokens_;
  std::int64_t from = last_;
  if (now > last_) {
    const std::int64_t cap = burst_ * kNanoPerToken;
    const std::int64_t elapsed = std::min<std::int64_t>(now - last_, cap / rate_ + 1);
    balance = std::min(cap, balance + elapsed * rate_);
    from = now;
  }
  if (balance >= need)
    return std::max(now, from);
  // Ceiling division: the first nanosecond at which the deficit is refilled.
  const std::int64_t deficit = need - balance;
  return from + (deficit + rate_ - 1) / rate_;
}

// Zero the balance at `now`: a resumed session's estimate after disconnect.
void TokenBucket::zero(std::int64_t now) noexcept {
  nano_tokens_ = 0;
  last_ = now;
}

} // namespace atlas::order_gateway
