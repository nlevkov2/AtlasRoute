#pragma once
#include <cstdint>

namespace marketlab {

// PCG32 (XSH-RR 64/32), the algorithm the run manifest pins as PCG32 version 1 (spec §9.2, §9.3).
// `seed` and `stream` are a manifest stream's. Substream 0 is that stream itself. Other substreams
// give each instrument, channel or purpose independent draws, so changing one never reshuffles
// another; their seed and sequence are this simulator's own derivation. `stream` is below 256.
// Golden vectors come from tests/reference/pcg32.py.
class Rng {
public:
  Rng(std::uint64_t seed, std::uint64_t stream, std::uint64_t substream = 0)
      : increment_((substream << 8 | stream) << 1 | 1) {
    if (substream != 0)
      seed = mix(seed ^ mix(substream));
    state_ = (increment_ + seed) * kMultiplier + increment_;
  }

  std::uint32_t next() {
    const std::uint64_t old = state_;
    state_ = old * kMultiplier + increment_;
    const auto word = static_cast<std::uint32_t>(((old >> 18) ^ old) >> 27);
    const auto turn = static_cast<std::uint32_t>(old >> 59);
    return (word >> turn) | (word << ((32 - turn) & 31));
  }

  // Unbiased integer in [0, n) by rejection; n must be > 0. One output per try up to 2^32, then two
  // (high word first). No platform distributions.
  std::uint64_t below(std::uint64_t n) {
    if (n >> 32 == 0) {
      const auto bound = static_cast<std::uint32_t>(n);
      const std::uint32_t threshold = (0 - bound) % bound;
      for (;;)
        if (const std::uint32_t r = next(); r >= threshold)
          return r % bound;
    }
    const std::uint64_t threshold = (0 - n) % n;
    for (;;) {
      const std::uint64_t high = next();
      if (const std::uint64_t r = high << 32 | next(); r >= threshold)
        return r % n;
    }
  }

private:
  static constexpr std::uint64_t kMultiplier = 6364136223846793005ULL;
  static constexpr std::uint64_t mix(std::uint64_t z) { // SplitMix64 finalizer
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
    return z ^ (z >> 31);
  }

  std::uint64_t increment_, state_;
};

} // namespace marketlab
