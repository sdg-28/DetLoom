#include "detloom/chaos.hpp"
#include "detloom/sim.hpp"

#include <algorithm>
#include <cstddef>
#include <iomanip>
#include <locale>
#include <sstream>

namespace detloom {

namespace {

std::string extract_invariant_name(const std::string& reason) {
    const size_t pos = reason.find(':');
    return (pos == std::string::npos) ? reason : reason.substr(0, pos);
}

std::vector<std::string> split_csv(const std::string& s) {
    std::vector<std::string> out;
    auto push_trimmed = [&](size_t b, size_t e) {
        while (b < e && (s[b] == ' ' || s[b] == '\t' || s[b] == '\r' || s[b] == '\n')) ++b;
        while (e > b && (s[e - 1] == ' ' || s[e - 1] == '\t' || s[e - 1] == '\r' || s[e - 1] == '\n')) --e;
        if (e > b) {
            out.push_back(s.substr(b, e - b));
        }
    };
    size_t start = 0;
    while (start < s.size()) {
        const size_t comma = s.find(',', start);
        if (comma == std::string::npos) {
            push_trimmed(start, s.size());
            break;
        }
        push_trimmed(start, comma);
        start = comma + 1;
    }
    return out;
}

std::string join_csv(const std::vector<std::string>& items, size_t begin, size_t end) {
    std::string out;
    for (size_t i = begin; i < end; ++i) {
        if (i > begin) out.push_back(',');
        out.append(items[i]);
    }
    return out;
}

} // namespace

std::string FaultEvent::describe() const {
    std::ostringstream oss;
    oss.imbue(std::locale::classic());
    oss << std::fixed << std::setprecision(2) << (static_cast<double>(at.ns) / 1'000'000.0)
        << "ms " << to_string(action);
    if (action == FaultAction::PartitionGroup) {
        const bool oneway = (param & 1) != 0;
        const bool keep_existing = (param & 2) != 0;
        oss << " {" << target_a << "}" << (oneway ? " -/-> " : " | ") << "{" << target_b << "}";
        if (keep_existing) {
            oss << " (keep_existing)";
        }
        return oss.str();
    }
    if (!target_a.empty()) oss << " " << target_a;
    if (!target_b.empty()) oss << " -> " << target_b;
    if (action == FaultAction::ClockJump || action == FaultAction::PauseHost) {
        oss << " (" << (static_cast<double>(param) / 1'000'000.0) << "ms)";
    } else if (action == FaultAction::SetClockDrift) {
        oss << " (" << param << "ppm)";
    }
    return oss.str();
}

void FaultSchedule::sort() {
    std::stable_sort(events.begin(), events.end(), [](const FaultEvent& a, const FaultEvent& b) {
        return a.at.ns < b.at.ns;
    });
}

void FaultSchedule::apply(Sim& sim) const {
    for (const auto& ev : events) {
        const Duration delay = (ev.at.ns > sim.now().ns) ? (ev.at - sim.now()) : Duration::zero();
        sim.schedule_after(delay, [&sim, ev]() {
            sim.trace().record(sim.now(), TraceKind::ChaosAction, ev.target_a, ev.target_b,
                               ev.describe());
            switch (ev.action) {
                case FaultAction::CrashHost:
                    sim.crash(ev.target_a);
                    break;
                case FaultAction::RestartHost:
                    sim.restart(ev.target_a);
                    break;
                case FaultAction::Partition:
                    sim.partition(ev.target_a, ev.target_b);
                    break;
                case FaultAction::PartitionOneway:
                    sim.partition_oneway(ev.target_a, ev.target_b);
                    break;
                case FaultAction::Heal:
                    sim.heal(ev.target_a, ev.target_b);
                    break;
                case FaultAction::HealAll:
                    sim.heal_all();
                    break;
                case FaultAction::ClockJump:
                    sim.jump_clock(ev.target_a, Duration{ev.param});
                    break;
                case FaultAction::SetClockDrift:
                    sim.set_clock_drift(ev.target_a, ev.param);
                    break;
                case FaultAction::PauseHost:
                    sim.pause_host(ev.target_a, Duration{ev.param});
                    break;
                case FaultAction::PartitionGroup: {
                    const bool oneway = (ev.param & 1) != 0;
                    const bool keep_existing = (ev.param & 2) != 0;
                    if (!keep_existing) {
                        sim.heal_all();
                    }
                    const auto group_a = split_csv(ev.target_a);
                    const auto group_b = split_csv(ev.target_b);
                    for (const auto& a : group_a) {
                        for (const auto& b : group_b) {
                            if (a == b) continue;
                            if (oneway) {
                                sim.partition_oneway(a, b);
                            } else {
                                sim.partition(a, b);
                            }
                        }
                    }
                    break;
                }
            }
        });
    }
}

std::string FaultSchedule::summary() const {
    std::ostringstream oss;
    oss.imbue(std::locale::classic());
    for (size_t i = 0; i < events.size(); ++i) {
        if (i > 0) oss << "\n";
        oss << "  [" << i << "] " << events[i].describe();
    }
    return oss.str();
}

FaultSchedule generate_fault_schedule(Rng& rng, const std::vector<std::string>& hosts,
                                      const ChaosConfig& cfg) {
    FaultSchedule sched;
    if (hosts.empty() || cfg.num_events == 0) return sched;

    const double eff_part_w = (hosts.size() >= 2) ? cfg.partition_weight : 0.0;
    const double eff_heal_w = (hosts.size() >= 2) ? cfg.heal_weight : 0.0;
    const double eff_group_w = (hosts.size() >= 2) ? cfg.group_partition_weight : 0.0;
    const double total_w = cfg.crash_weight + eff_part_w + eff_heal_w +
                           cfg.clock_jump_weight + cfg.pause_weight + eff_group_w;
    if (total_w <= 0.0) return sched;

    const int64_t t_min = cfg.start_after.ns;
    const int64_t t_max = std::max(t_min + 1, cfg.horizon.ns);

    for (size_t i = 0; i < cfg.num_events; ++i) {
        const TimePoint at{rng.range_i64(t_min, t_max)};
        const double r = rng.next_double() * total_w;

        if (r < cfg.crash_weight) {
            const std::string& h = hosts[static_cast<size_t>(rng.range_u64(0, hosts.size() - 1))];
            sched.events.push_back(FaultEvent{at, FaultAction::CrashHost, h, {}, 0});
            const Duration delay = rng.duration_range(cfg.min_restart_delay, cfg.max_restart_delay);
            const TimePoint restart_at = at + delay;
            if (restart_at.ns < t_max) {
                sched.events.push_back(FaultEvent{restart_at, FaultAction::RestartHost, h, {}, 0});
            }
        } else if (r < cfg.crash_weight + eff_part_w) {
            const size_t a = static_cast<size_t>(rng.range_u64(0, hosts.size() - 1));
            size_t b = static_cast<size_t>(rng.range_u64(0, hosts.size() - 2));
            if (b >= a) ++b;
            const bool oneway = rng.chance(cfg.oneway_partition_ratio);
            sched.events.push_back(FaultEvent{
                at,
                oneway ? FaultAction::PartitionOneway : FaultAction::Partition,
                hosts[a],
                hosts[b],
                0
            });
        } else if (r < cfg.crash_weight + eff_part_w + eff_heal_w) {
            if (rng.chance(0.5)) {
                const size_t a = static_cast<size_t>(rng.range_u64(0, hosts.size() - 1));
                size_t b = static_cast<size_t>(rng.range_u64(0, hosts.size() - 2));
                if (b >= a) ++b;
                sched.events.push_back(FaultEvent{at, FaultAction::Heal, hosts[a], hosts[b], 0});
            } else {
                sched.events.push_back(FaultEvent{at, FaultAction::HealAll, "*", "*", 0});
            }
        } else if (r < cfg.crash_weight + eff_part_w + eff_heal_w + cfg.clock_jump_weight) {
            const std::string& h = hosts[static_cast<size_t>(rng.range_u64(0, hosts.size() - 1))];
            const int64_t jump_ns = rng.range_i64(-cfg.max_clock_jump.ns, cfg.max_clock_jump.ns);
            sched.events.push_back(FaultEvent{at, FaultAction::ClockJump, h, {}, jump_ns});
        } else if (r < cfg.crash_weight + eff_part_w + eff_heal_w + cfg.clock_jump_weight + cfg.pause_weight) {
            const std::string& h = hosts[static_cast<size_t>(rng.range_u64(0, hosts.size() - 1))];
            const Duration dur = rng.duration_range(cfg.min_pause_duration, cfg.max_pause_duration);
            sched.events.push_back(FaultEvent{at, FaultAction::PauseHost, h, {}, dur.ns});
        } else {
            std::vector<std::string> shuffled = hosts;
            for (size_t k = shuffled.size(); k > 1; --k) {
                const size_t j = static_cast<size_t>(rng.range_u64(0, k - 1));
                std::swap(shuffled[k - 1], shuffled[j]);
            }
            const size_t cut = static_cast<size_t>(
                rng.range_u64(1, std::max<size_t>(1, shuffled.size() / 2)));
            const int64_t flags = rng.chance(cfg.oneway_partition_ratio) ? 1 : 0;
            sched.events.push_back(FaultEvent{
                at,
                FaultAction::PartitionGroup,
                join_csv(shuffled, 0, cut),
                join_csv(shuffled, cut, shuffled.size()),
                flags
            });
        }
    }

    sched.sort();
    return sched;
}

ShrinkResult shrink_fault_schedule(
    uint64_t seed,
    Duration run_duration,
    const FaultSchedule& failing_schedule,
    const std::function<void(Sim&, const FaultSchedule&)>& scenario) {
    ShrinkResult res;
    res.original_event_count = failing_schedule.events.size();

    std::string target_invariant;

    auto test_candidate = [&](const std::vector<FaultEvent>& subset,
                              std::string& out_reason,
                              TimePoint& out_at,
                              uint64_t& out_fp) -> bool {
        ++res.trials_run;
        FaultSchedule cand{subset};
        Sim sim(seed, /*record_trace_events=*/false);
        scenario(sim, cand);
        sim.run_and_finalize(run_duration);
        if (sim.violation().has_value()) {
            const std::string& reason = *sim.violation();
            if (!target_invariant.empty() && extract_invariant_name(reason) != target_invariant) {
                return false;
            }
            out_reason = reason;
            out_at = sim.now();
            out_fp = sim.trace().fingerprint();
            return true;
        }
        return false;
    };

    std::vector<FaultEvent> current = failing_schedule.events;
    if (!test_candidate(current, res.violation_reason, res.failed_at, res.trace_fingerprint)) {
        res.minimal_schedule = failing_schedule;
        res.minimal_event_count = current.size();
        res.shrunk = false;
        return res;
    }
    target_invariant = extract_invariant_name(res.violation_reason);

    // Check empty schedule first (bug might not need any faults at all).
    {
        std::string r;
        TimePoint t;
        uint64_t fp = 0;
        if (test_candidate({}, r, t, fp)) {
            res.minimal_schedule = FaultSchedule{{}};
            res.minimal_event_count = 0;
            res.violation_reason = std::move(r);
            res.failed_at = t;
            res.trace_fingerprint = fp;
            res.shrunk = (res.original_event_count > 0);
            return res;
        }
    }

    // Zeller's Delta Debugging (ddmin) — guarantees 1-minimality on exit.
    size_t n = 2;
    while (current.size() >= 2) {
        const size_t chunk_size = (current.size() + n - 1) / n;
        bool reduced = false;

        // 1. Try each individual chunk (aggressive reduction).
        for (size_t i = 0; i < current.size(); i += chunk_size) {
            const size_t end = std::min(i + chunk_size, current.size());
            std::vector<FaultEvent> subset(current.begin() + static_cast<std::ptrdiff_t>(i),
                                           current.begin() + static_cast<std::ptrdiff_t>(end));
            std::string r;
            TimePoint t;
            uint64_t fp = 0;
            if (test_candidate(subset, r, t, fp)) {
                current = std::move(subset);
                res.violation_reason = std::move(r);
                res.failed_at = t;
                res.trace_fingerprint = fp;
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
                std::vector<FaultEvent> complement;
                complement.reserve(current.size() - (end - i));
                complement.insert(complement.end(), current.begin(),
                                  current.begin() + static_cast<std::ptrdiff_t>(i));
                complement.insert(complement.end(), current.begin() + static_cast<std::ptrdiff_t>(end),
                                  current.end());
                std::string r;
                TimePoint t;
                uint64_t fp = 0;
                if (test_candidate(complement, r, t, fp)) {
                    current = std::move(complement);
                    res.violation_reason = std::move(r);
                    res.failed_at = t;
                    res.trace_fingerprint = fp;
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

    res.minimal_schedule = FaultSchedule{std::move(current)};
    res.minimal_event_count = res.minimal_schedule.size();
    res.shrunk = (res.minimal_event_count < res.original_event_count);
    return res;
}

} // namespace detloom
