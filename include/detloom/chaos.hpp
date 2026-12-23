#pragma once

#include "detloom/rng.hpp"
#include "detloom/time.hpp"

#include <cstdint>
#include <functional>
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

struct FaultSchedule {
    std::vector<FaultEvent> events;

    void sort();
    void apply(Sim& sim) const;
    std::string summary() const;
    bool empty() const noexcept { return events.empty(); }
    size_t size() const noexcept { return events.size(); }
};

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

// Automatic failing-schedule minimizer using Zeller's Delta Debugging (ddmin).
// Preserves the original invariant name (prefix before ':') when minimizing.
// `scenario(sim, schedule)` should register hosts, invariants, and call `schedule.apply(sim)`.
ShrinkResult shrink_fault_schedule(
    uint64_t seed,
    Duration run_duration,
    const FaultSchedule& failing_schedule,
    const std::function<void(Sim&, const FaultSchedule&)>& scenario);

} // namespace detloom
