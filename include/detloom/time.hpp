#pragma once

#include <compare>
#include <limits>
#include <cstdint>
#include <string>

namespace detloom {

namespace detail {
constexpr int64_t add_ns(int64_t a, int64_t b) noexcept {
    constexpr auto hi = std::numeric_limits<int64_t>::max();
    constexpr auto lo = std::numeric_limits<int64_t>::min();
    if (b > 0 && a > hi - b) return hi;
    if (b < 0 && a < lo - b) return lo;
    return a + b;
}
} // namespace detail

// Deterministic nanosecond duration and virtual time point.
// Pure 64-bit integer arithmetic avoids floating-point drift across platforms.
struct Duration {
    int64_t ns = 0;

    constexpr Duration() = default;
    constexpr explicit Duration(int64_t nanoseconds) : ns(nanoseconds) {}

    static constexpr Duration zero() { return Duration{0}; }
    static constexpr Duration nanoseconds(int64_t v) { return Duration{v}; }
    static constexpr Duration microseconds(int64_t v) { return Duration{v * 1'000LL}; }
    static constexpr Duration milliseconds(int64_t v) { return Duration{v * 1'000'000LL}; }
    static constexpr Duration seconds(int64_t v) { return Duration{v * 1'000'000'000LL}; }

    constexpr double to_ms() const { return static_cast<double>(ns) / 1'000'000.0; }
    constexpr double to_sec() const { return static_cast<double>(ns) / 1'000'000'000.0; }

    constexpr Duration operator+(Duration rhs) const { return Duration{detail::add_ns(ns, rhs.ns)}; }
    constexpr Duration operator-(Duration rhs) const { return Duration{ns - rhs.ns}; }
    constexpr Duration operator-() const { return Duration{-ns}; }
    constexpr Duration operator*(int64_t k) const { return Duration{ns * k}; }

    constexpr bool operator==(const Duration& rhs) const = default;
    constexpr auto operator<=>(const Duration& rhs) const = default;
};

struct TimePoint {
    int64_t ns = 0;

    constexpr TimePoint() = default;
    constexpr explicit TimePoint(int64_t nanoseconds) : ns(nanoseconds) {}

    static constexpr TimePoint epoch() { return TimePoint{0}; }

    constexpr TimePoint operator+(Duration d) const { return TimePoint{detail::add_ns(ns, d.ns)}; }
    constexpr TimePoint operator-(Duration d) const { return TimePoint{ns - d.ns}; }
    constexpr Duration operator-(TimePoint rhs) const { return Duration{ns - rhs.ns}; }

    constexpr bool operator==(const TimePoint& rhs) const = default;
    constexpr auto operator<=>(const TimePoint& rhs) const = default;
};

constexpr TimePoint operator+(Duration d, TimePoint t) {
    return t + d;
}

// Per-host virtual clock model supporting offset, anchored linear drift (ppm), and clock jumps.
struct ClockModel {
    Duration offset = Duration::zero();
    // Linear drift in parts-per-million relative to true simulation time (e.g. +500 = +0.05% fast).
    int64_t drift_ppm = 0;
    int64_t anchor_sim_ns = 0;
    int64_t anchor_local_ns = 0;

    constexpr TimePoint to_local(TimePoint sim_now) const {
        const int64_t elapsed_ns = sim_now.ns - anchor_sim_ns;
        const int64_t secs = elapsed_ns / 1'000'000'000LL;
        const int64_t rem_ns = elapsed_ns % 1'000'000'000LL;
        const int64_t drift_ns = secs * drift_ppm * 1'000LL + (rem_ns * drift_ppm) / 1'000'000LL;
        return TimePoint{anchor_local_ns + elapsed_ns + drift_ns + offset.ns};
    }

    constexpr void jump(Duration delta) {
        offset = offset + delta;
    }

    // Smoothly changes drift slope at `sim_now` without causing a discontinuous clock jump.
    constexpr void set_drift(TimePoint sim_now, int64_t new_drift_ppm) {
        anchor_local_ns = to_local(sim_now).ns;
        anchor_sim_ns = sim_now.ns;
        offset = Duration::zero();
        drift_ppm = new_drift_ppm;
    }
};

namespace literals {

constexpr Duration operator""_ns(unsigned long long v) { return Duration::nanoseconds(static_cast<int64_t>(v)); }
constexpr Duration operator""_us(unsigned long long v) { return Duration::microseconds(static_cast<int64_t>(v)); }
constexpr Duration operator""_ms(unsigned long long v) { return Duration::milliseconds(static_cast<int64_t>(v)); }
constexpr Duration operator""_s(unsigned long long v) { return Duration::seconds(static_cast<int64_t>(v)); }

} // namespace literals

} // namespace detloom
