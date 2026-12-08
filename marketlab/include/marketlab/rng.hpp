#pragma once
#include <cstdint>

namespace marketlab {

// Version-pinned SplitMix64 stream (spec §9.2/§9.3). Each (seed, stream_id) pair is an
// independent stream, so changing one fault/delay stream never reshuffles the others.
// Golden vectors come from tests/reference/splitmix64.py; do not change this algorithm
// without bumping kRngVersion and regenerating them.
class Rng {
public:
    static constexpr std::uint32_t kRngVersion = 1;

    Rng(std::uint64_t seed, std::uint64_t stream_id) : state_(mix(seed ^ mix(stream_id + 1))) {}

    std::uint64_t next() {
        state_ += kGamma;
        return mix(state_);
    }

    // Unbiased integer in [0, n) by rejection; n must be > 0. No platform distributions.
    std::uint64_t below(std::uint64_t n) {
        const std::uint64_t threshold = (0 - n) % n;
        for (;;) {
            const std::uint64_t r = next();
            if (r >= threshold) return r % n;
        }
    }

    static constexpr std::uint64_t mix(std::uint64_t z) {
        z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
        z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
        return z ^ (z >> 31);
    }

private:
    static constexpr std::uint64_t kGamma = 0x9E3779B97F4A7C15ULL;
    std::uint64_t state_;
};

}  // namespace marketlab
