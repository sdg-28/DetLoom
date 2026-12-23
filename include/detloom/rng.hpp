#pragma once

#include "detloom/time.hpp"

#include <array>
#include <cstdint>
#include <string_view>

namespace detloom {

// Cross-platform deterministic PRNG (SplitMix64 seeding + Xoshiro256**).
// Guarantees bit-identical sequences across Windows (MinGW/MSVC), Linux (GCC/Clang), and macOS.
class Rng {
public:
    explicit constexpr Rng(uint64_t seed = 0x9e3779b97f4a7c15ULL) {
        uint64_t z = seed;
        for (auto& s : state_) {
            s = splitmix64(z);
        }
    }

    constexpr uint64_t next_u64() {
        const uint64_t result = rotl(state_[1] * 5ULL, 7) * 9ULL;
        const uint64_t t = state_[1] << 17;

        state_[2] ^= state_[0];
        state_[3] ^= state_[1];
        state_[1] ^= state_[2];
        state_[0] ^= state_[3];

        state_[2] ^= t;
        state_[3] = rotl(state_[3], 45);
        return result;
    }

    // Uniform double in [0.0, 1.0) using exact 53-bit mantissa.
    constexpr double next_double() {
        return static_cast<double>(next_u64() >> 11) * (1.0 / 9007199254740992.0);
    }

    constexpr bool chance(double probability) {
        if (probability <= 0.0) return false;
        if (probability >= 1.0) return true;
        return next_double() < probability;
    }

    // Inclusive uniform uint64_t in [min_val, max_val] using rejection sampling (unbiased).
    constexpr uint64_t range_u64(uint64_t min_val, uint64_t max_val) {
        if (min_val >= max_val) return min_val;
        const uint64_t span = max_val - min_val;
        if (span == UINT64_MAX) return next_u64();
        const uint64_t bound = span + 1ULL;
        const uint64_t limit = UINT64_MAX - (UINT64_MAX % bound);
        uint64_t r = next_u64();
        while (r >= limit) {
            r = next_u64();
        }
        return min_val + (r % bound);
    }

    constexpr int64_t range_i64(int64_t min_val, int64_t max_val) {
        if (min_val >= max_val) return min_val;
        const uint64_t span = static_cast<uint64_t>(max_val) - static_cast<uint64_t>(min_val);
        return static_cast<int64_t>(static_cast<uint64_t>(min_val) + range_u64(0, span));
    }

    constexpr Duration duration_range(Duration min_d, Duration max_d) {
        return Duration{range_i64(min_d.ns, max_d.ns)};
    }

    // Derives an independent child RNG stream from a string tag to isolate per-host randomness.
    constexpr Rng fork(std::string_view tag) const {
        uint64_t h = 0xcbf29ce484222325ULL ^ state_[0] ^ rotl(state_[2], 19);
        for (char ch : tag) {
            h ^= static_cast<unsigned char>(ch);
            h *= 0x100000001b3ULL;
        }
        return Rng{splitmix64(h)};
    }

private:
    std::array<uint64_t, 4> state_{};

    static constexpr uint64_t rotl(uint64_t x, int k) {
        return (x << k) | (x >> (64 - k));
    }

    static constexpr uint64_t splitmix64(uint64_t& x) {
        uint64_t z = (x += 0x9e3779b97f4a7c15ULL);
        z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
        z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
        return z ^ (z >> 31);
    }
};

// Platform-independent, integer-exact heavy-tail latency distribution.
// With probability (1 - tail_probability) samples uniformly from [base_min, base_max].
// With probability `tail_probability` (e.g. 0.01 for p99 slow disk / network spike) samples
// from [tail_min, tail_max], optionally skewed toward the tail via integer power multiplication
// (no libm calls, guaranteeing bit-exact results across GCC, Clang, and MSVC).
struct LatencyDistribution {
    Duration base_min = Duration::milliseconds(2);
    Duration base_max = Duration::milliseconds(15);
    double tail_probability = 0.0;
    Duration tail_min = Duration::milliseconds(50);
    Duration tail_max = Duration::milliseconds(200);
    uint8_t tail_skew_power = 1; // 1 = uniform tail, >=2 = skewed toward tail_min (right-skewed spikes up to tail_max)
};

inline constexpr Duration sample_latency_dist(Rng& rng, const LatencyDistribution& dist) {
    if (dist.tail_probability > 0.0 && rng.chance(dist.tail_probability)) {
        if (dist.tail_min >= dist.tail_max || dist.tail_skew_power <= 1) {
            return rng.duration_range(dist.tail_min, dist.tail_max);
        }
        const uint64_t u_span = static_cast<uint64_t>(dist.tail_max.ns) -
                                static_cast<uint64_t>(dist.tail_min.ns);
        const uint64_t num = rng.range_u64(0, 1000000ULL);
        uint64_t acc = num;
        for (uint8_t i = 1; i < dist.tail_skew_power; ++i) {
            acc = (acc * num) / 1000000ULL;
        }
        // Quotient/remainder split prevents uint64_t overflow even for multi-day spans.
        const uint64_t offset = (u_span / 1000000ULL) * acc +
                                ((u_span % 1000000ULL) * acc) / 1000000ULL;
        return Duration{static_cast<int64_t>(static_cast<uint64_t>(dist.tail_min.ns) + offset)};
    }
    return rng.duration_range(dist.base_min, dist.base_max);
}

} // namespace detloom
