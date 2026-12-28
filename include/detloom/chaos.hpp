#pragma once

#include "detloom/rng.hpp"
#include "detloom/time.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace detloom {

class Sim;

enum class FaultAction : uint8_t {
    CrashHost,
    RestartHost,
    Partition,
    PartitionOneway,
    Heal,
    HealAll,
    ClockJump,
    SetClockDrift,
    PauseHost,
    PartitionGroup
};

inline constexpr std::string_view to_string(FaultAction a) {
    switch (a) {
        case FaultAction::CrashHost:       return "crash_host";
        case FaultAction::RestartHost:     return "restart_host";
        case FaultAction::Partition:       return "partition";
        case FaultAction::PartitionOneway: return "partition_oneway";
        case FaultAction::Heal:            return "heal";
        case FaultAction::HealAll:         return "heal_all";
        case FaultAction::ClockJump:       return "clock_jump";
        case FaultAction::SetClockDrift:   return "set_clock_drift";
        case FaultAction::PauseHost:       return "pause_host";
        case FaultAction::PartitionGroup:  return "partition_group";
    }
    return "unknown";
}

struct FaultEvent {
    TimePoint at = TimePoint::epoch();
    FaultAction action = FaultAction::CrashHost;
    std::string target_a;
    std::string target_b;
    // Parameter meaning by action:
    // - ClockJump / PauseHost: nanoseconds
    // - SetClockDrift: ppm
    // - PartitionGroup: bitmask (bit 0 = oneway, bit 1 = keep_existing;
    //   when bit 1 is 0, sim.heal_all() is called globally before applying the split)
    int64_t param = 0;

    std::string describe() const;
};

// Deterministic JSON persistence schema (version 1):
// {
//   "version": 1,
//   "events": [
//     { "at_ns":   <non-negative integer, nanoseconds>,
//       "action":  "<FaultAction name matching to_string(FaultAction)>",
//       "target_a": "<string>",
//       "target_b": "<string>",
//       "param":   <int64 integer, may be negative> }
//   ]
// }
// Field order in the serialized output is fixed; the parser accepts any field
// order but rejects unknown fields, duplicates, and type mismatches.
struct FaultSchedule {
    std::vector<FaultEvent> events;

    void sort();
    void apply(Sim& sim) const;
    std::string summary() const;
    bool empty() const noexcept { return events.empty(); }
    size_t size() const noexcept { return events.size(); }

    // Serializes this schedule to deterministic, locale-independent JSON (fixed
    // 2-space indentation, trailing newline, UTF-8 strings with proper escaping).
    std::string to_json() const;

    // Strictly parses a schedule from JSON. Returns nullopt and fills `error`
    // (when non-null) with a readable message on any malformed, truncated,
    // trailing-garbage, unknown/missing-field, type-mismatched, out-of-range,
    // wrong-version, or illegal-escaped input. The parser itself does not throw
    // on such input; the only exception it may propagate is std::bad_alloc
    // when memory allocation fails.
    static std::optional<FaultSchedule> from_json(std::string_view json,
                                                  std::string* error = nullptr);
};

// Writes the schedule to `path` as deterministic JSON. Returns false and fills
// `error` when the file cannot be opened or written.
bool save_fault_schedule(const std::string& path, const FaultSchedule& schedule,
                         std::string* error = nullptr);

// Reads a schedule from `path`. Returns nullopt and fills `error` when the file
// cannot be opened/read or its contents fail FaultSchedule::from_json.
std::optional<FaultSchedule> load_fault_schedule(const std::string& path,
                                                  std::string* error = nullptr);

struct ChaosConfig {
    Duration start_after = Duration::milliseconds(50);
    Duration horizon = Duration::seconds(10);
    size_t num_events = 20;
    double crash_weight = 0.28;
    double partition_weight = 0.34;
    double oneway_partition_ratio = 0.30; // Share of partitions that are asymmetric (one-way)
    double heal_weight = 0.20;
    double clock_jump_weight = 0.18;
    double pause_weight = 0.0; // Opt-in gray-failure GC/SIGSTOP pause injection
    double group_partition_weight = 0.0; // Opt-in Jepsen-style atomic quorum/group partition splits
    Duration min_restart_delay = Duration::milliseconds(80);
    Duration max_restart_delay = Duration::milliseconds(500);
    Duration min_pause_duration = Duration::milliseconds(80);
    Duration max_pause_duration = Duration::milliseconds(350);
    Duration max_clock_jump = Duration::milliseconds(400);
};

// Deterministically generates a realistic sequence of crashes, restarts, partitions,
// heals, and clock jumps across `hosts`.
FaultSchedule generate_fault_schedule(Rng& rng, const std::vector<std::string>& hosts,
                                      const ChaosConfig& cfg = {});

struct ShrinkResult {
    size_t original_event_count = 0;
    size_t minimal_event_count = 0;
    size_t trials_run = 0;
    FaultSchedule minimal_schedule;
    std::string violation_reason;
    TimePoint failed_at = TimePoint::epoch();
    uint64_t trace_fingerprint = 0;
    bool shrunk = false;
};

template <typename T>
struct DdminResult {
    std::vector<T> minimal;
    size_t original_count = 0;
    size_t trials_run = 0;
    bool shrunk = false;
};

// Generic Zeller Delta Debugging (ddmin) minimizer over any vector<T>.
// `still_fails(candidate)` must return true iff `candidate` reproduces the target failure.
// Guarantees 1-minimality on exit.
template <typename T, typename Pred>
DdminResult<T> ddmin_shrink(const std::vector<T>& failing_input,
                            Pred&& still_fails,
                            bool try_empty = true) {
    DdminResult<T> res;
    res.original_count = failing_input.size();
    std::vector<T> current = failing_input;

    if (try_empty) {
        ++res.trials_run;
        std::vector<T> empty_cand;
        if (still_fails(empty_cand)) {
            res.minimal.clear();
            res.shrunk = (res.original_count > 0);
            return res;
        }
    }

    size_t n = 2;
    while (current.size() >= 2) {
        const size_t chunk_size = (current.size() + n - 1) / n;
        bool reduced = false;

        // 1. Try each individual chunk (aggressive reduction).
        for (size_t i = 0; i < current.size(); i += chunk_size) {
            const size_t end = std::min(i + chunk_size, current.size());
            std::vector<T> subset(current.begin() + static_cast<std::ptrdiff_t>(i),
                                  current.begin() + static_cast<std::ptrdiff_t>(end));
            ++res.trials_run;
            if (still_fails(subset)) {
                current = std::move(subset);
                n = 2;
                reduced = true;
                break;
            }
        }
        if (reduced) continue;

        // 2. Try complements (skip when n == 2 since complements equal the 2 chunks above).
        if (n > 2) {
            for (size_t i = 0; i < current.size(); i += chunk_size) {
                const size_t end = std::min(i + chunk_size, current.size());
                std::vector<T> complement;
                complement.reserve(current.size() - (end - i));
                complement.insert(complement.end(), current.begin(),
                                  current.begin() + static_cast<std::ptrdiff_t>(i));
                complement.insert(complement.end(), current.begin() + static_cast<std::ptrdiff_t>(end),
                                  current.end());
                ++res.trials_run;
                if (still_fails(complement)) {
                    current = std::move(complement);
                    n = std::max<size_t>(n - 1, 2);
                    reduced = true;
                    break;
                }
            }
            if (reduced) continue;
        }

        if (n >= current.size()) break;
        n = std::min(current.size(), n * 2);
    }

    res.minimal = std::move(current);
    res.shrunk = (res.minimal.size() < res.original_count);
    return res;
}

// Automatic failing-schedule minimizer using Zeller's Delta Debugging (ddmin).
// Preserves the original invariant name (prefix before ':') when minimizing.
// `scenario(sim, schedule)` should register hosts, invariants, and call `schedule.apply(sim)`.
ShrinkResult shrink_fault_schedule(
    uint64_t seed,
    Duration run_duration,
    const FaultSchedule& failing_schedule,
    const std::function<void(Sim&, const FaultSchedule&)>& scenario);

} // namespace detloom
