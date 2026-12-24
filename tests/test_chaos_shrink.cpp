#include "detloom/profiles.hpp"
#include "detloom/rpc.hpp"
#include "detloom/sim.hpp"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

using namespace detloom;
using namespace detloom::literals;

#define CHECK(cond)                                                                      \
    do {                                                                                 \
        if (!(cond)) {                                                                   \
            std::cerr << "[FAIL] " << __FILE__ << ":" << __LINE__ << " CHECK(" #cond     \
                      << ") failed!\n";                                                  \
            std::exit(1);                                                                \
        }                                                                                \
    } while (0)

static void test_scheduler_boundary_and_clock_drift() {
    // Scheduler::step(max_time) advances consistently even when empty and never moves backward.
    {
        Scheduler sched;
        CHECK(!sched.step(TimePoint::epoch() + 100_ms));
        CHECK(sched.now() == TimePoint::epoch() + 100_ms);
        // Past max_time must NOT move clock backward.
        CHECK(!sched.step(TimePoint::epoch() + 50_ms));
        CHECK(sched.now() == TimePoint::epoch() + 100_ms);
    }

    // ClockModel::set_drift preserves continuity (zero jump at moment of drift change).
    {
        Sim sim(11);
        sim.register_host("c1", [](HostContext& ctx) -> Task {
            co_await ctx.sleep(2_s);
        }, ClockModel{Duration::zero(), 1000}); // +1000 ppm (+1ms/s)

        sim.run_for(1_s);
        const TimePoint before = sim.host_now("c1");
        sim.set_clock_drift("c1", -500);
        const TimePoint after = sim.host_now("c1");
        CHECK(before == after);

        sim.run_for(1_s);
        const TimePoint end = sim.host_now("c1");
        // 1s at +1000ppm = 1001ms, + 1s at -500ppm = +999.5ms => 2000.5ms
        CHECK(end.ns == 2'000'500'000LL);
    }

    // TraceLog JSON escaping for control chars < 0x20.
    {
        TraceLog log(true);
        std::string ctrl = "a\bb\fc";
        ctrl.push_back('\x01');
        log.record(TimePoint::epoch(), TraceKind::Note, "h1", "", ctrl);
        std::string jsonl = log.to_jsonl();
        CHECK(jsonl.find("\\b") != std::string::npos);
        CHECK(jsonl.find("\\f") != std::string::npos);
        CHECK(jsonl.find("\\u0001") != std::string::npos);
    }

    // Single-host generate_fault_schedule must never emit Partition or HealAll.
    {
        Rng r(777);
        ChaosConfig ccfg;
        ccfg.num_events = 30;
        FaultSchedule s = generate_fault_schedule(r, {"solo"}, ccfg);
        for (const auto& ev : s.events) {
            CHECK(ev.action != FaultAction::Partition);
            CHECK(ev.action != FaultAction::PartitionOneway);
            CHECK(ev.action != FaultAction::Heal);
            CHECK(ev.action != FaultAction::HealAll);
        }
    }

    std::cout << "[PASS] test_scheduler_boundary_and_clock_drift\n";
}


static void test_ddmin_fault_schedule_shrinker() {
    const uint64_t seed = 2026;
    Rng chaos_rng(seed + 777);
    ChaosConfig ccfg;
    ccfg.num_events = 20;
    ccfg.horizon = 1_s;
    FaultSchedule noisy = generate_fault_schedule(chaos_rng, {"node_a", "node_b", "node_c"}, ccfg);
    noisy.events.push_back(FaultEvent{TimePoint::epoch() + 25_ms, FaultAction::CrashHost, "node_a", {}, 0});
    noisy.events.push_back(FaultEvent{TimePoint::epoch() + 45_ms, FaultAction::RestartHost, "node_a", {}, 0});
    noisy.sort();

    auto scenario = [](Sim& sim, const FaultSchedule& sched) {
        auto acked = std::make_shared<bool>(false);
        auto lost_after_restart = std::make_shared<bool>(false);
        auto inc = std::make_shared<int>(0);

        sim.register_host("node_a", [acked, lost_after_restart, inc](HostContext& ctx) -> Task {
            ++(*inc);
            auto disk = ctx.disk();
            if (*inc == 1) {
                co_await ctx.sleep(10_ms);
                co_await disk.write_file("state.dat", "committed_v1");
                *acked = true;
                co_await ctx.sleep(5_s);
            } else {
                auto v = co_await disk.read_file("state.dat");
                if (*acked && (!v.has_value() || *v != "committed_v1")) {
                    *lost_after_restart = true;
                }
            }
        });
        sim.register_host("node_b", [](HostContext& ctx) -> Task { co_await ctx.sleep(5_s); });
        sim.register_host("node_c", [](HostContext& ctx) -> Task { co_await ctx.sleep(5_s); });

        sim.add_invariant("durability", [lost_after_restart](const Sim&) -> std::optional<std::string> {
            if (*lost_after_restart) {
                return "acknowledged state.dat lost after crash+restart";
            }
            return std::nullopt;
        });

        sched.apply(sim);
    };

    ShrinkResult shrunk = shrink_fault_schedule(seed, 2_s, noisy, scenario);
    CHECK(shrunk.shrunk);
    CHECK(shrunk.original_event_count >= 20);
    CHECK(shrunk.minimal_event_count >= 1 && shrunk.minimal_event_count <= 2);

    Sim verify_sim(seed, true);
    scenario(verify_sim, shrunk.minimal_schedule);
    verify_sim.run_for(2_s);
    CHECK(verify_sim.violation().has_value());
    CHECK(verify_sim.trace().fingerprint() == shrunk.trace_fingerprint);

    std::cout << "[PASS] test_ddmin_fault_schedule_shrinker ("
              << shrunk.original_event_count << " -> " << shrunk.minimal_event_count
              << " events in " << shrunk.trials_run << " trials)\n";
}



static void test_partition_group_atomic_cut_and_describe() {
    Sim sim(505);
    FaultSchedule sched;
    sched.events.push_back(FaultEvent{
        TimePoint::epoch() + 10_ms, FaultAction::PartitionGroup, " n1 , n2 ", "n3, n4, n5", 0
    });
    sched.events.push_back(FaultEvent{
        TimePoint::epoch() + 20_ms, FaultAction::PartitionGroup, "n1", "n2,n3,n4,n5", 1
    });
    sched.events.push_back(FaultEvent{
        TimePoint::epoch() + 30_ms, FaultAction::PartitionGroup, "n2", "n4", 2
    });
    CHECK(sched.events[0].describe().find("partition_group { n1 , n2 } | {n3, n4, n5}") != std::string::npos);
    CHECK(sched.events[1].describe().find("partition_group {n1} -/-> {n2,n3,n4,n5}") != std::string::npos);
    CHECK(sched.events[2].describe().find("partition_group {n2} | {n4} (keep_existing)") != std::string::npos);

    sched.apply(sim);
    sim.run_for(15_ms);
    CHECK(sim.network().is_partitioned("n1", "n3"));
    CHECK(sim.network().is_partitioned("n3", "n1"));
    CHECK(!sim.network().is_partitioned("n1", "n2"));
    CHECK(!sim.network().is_partitioned("n3", "n5"));

    sim.run_for(10_ms); // At 25ms, atomic shift healed n2<->n3 and installed one-way n1 -/-> rest.
    CHECK(!sim.network().is_partitioned("n2", "n3"));
    CHECK(sim.network().is_partitioned("n1", "n2"));
    CHECK(!sim.network().is_partitioned("n2", "n1"));

    sim.run_for(10_ms); // At 35ms, keep_existing preserved n1 -/-> n2 while adding n2 <-> n4.
    CHECK(sim.network().is_partitioned("n1", "n2"));
    CHECK(sim.network().is_partitioned("n2", "n4"));
    CHECK(sim.network().is_partitioned("n4", "n2"));

    // Verify ChaosConfig::group_partition_weight generates PartitionGroup events.
    Rng rng(77);
    ChaosConfig cfg;
    cfg.num_events = 10;
    cfg.crash_weight = 0.0;
    cfg.partition_weight = 0.0;
    cfg.heal_weight = 0.0;
    cfg.clock_jump_weight = 0.0;
    cfg.group_partition_weight = 1.0;
    FaultSchedule gen = generate_fault_schedule(rng, {"n1", "n2", "n3", "n4", "n5"}, cfg);
    CHECK(gen.size() == 10);
    for (const auto& ev : gen.events) {
        CHECK(ev.action == FaultAction::PartitionGroup);
        CHECK(!ev.target_a.empty() && !ev.target_b.empty());
    }
    std::cout << "[PASS] test_partition_group_atomic_cut_and_describe\n";
}

static void test_generic_ddmin_shrink_template() {
    // 1. Multi-element hidden dependency in a 64-element input must shrink to exact 1-minimal subset.
    std::vector<int> input(64);
    for (int i = 0; i < 64; ++i) input[static_cast<size_t>(i)] = i;

    auto has_all_three = [](const std::vector<int>& cand) {
        bool a = false, b = false, c = false;
        for (int x : cand) {
            if (x == 3) a = true;
            if (x == 17) b = true;
            if (x == 42) c = true;
        }
        return a && b && c;
    };

    auto res = ddmin_shrink(input, has_all_three, /*try_empty=*/true);
    CHECK(res.shrunk);
    CHECK(res.original_count == 64);
    CHECK(res.minimal == (std::vector<int>{3, 17, 42}));
    CHECK(res.trials_run > 0);

    // 2. try_empty = true shrinks to empty when empty input already fails.
    auto empty_res = ddmin_shrink(std::vector<int>{1, 2, 3},
                                  [](const std::vector<int>&) { return true; },
                                  /*try_empty=*/true);
    CHECK(empty_res.shrunk);
    CHECK(empty_res.minimal.empty());
    CHECK(empty_res.trials_run == 1);

    // 3. try_empty = false never tests empty candidate and stops at 1 element.
    bool saw_empty = false;
    auto non_empty_res = ddmin_shrink(
        std::vector<int>{10, 20, 30, 40},
        [&](const std::vector<int>& cand) {
            if (cand.empty()) saw_empty = true;
            return !cand.empty();
        },
        /*try_empty=*/false);
    CHECK(!saw_empty);
    CHECK(non_empty_res.shrunk);
    CHECK(non_empty_res.minimal.size() == 1);

    // 4. Empty and 1-element inputs with try_empty = false terminate cleanly with 0 trials.
    auto zero_res = ddmin_shrink(std::vector<int>{},
                                 [](const std::vector<int>&) { return true; },
                                 /*try_empty=*/false);
    CHECK(!zero_res.shrunk && zero_res.minimal.empty() && zero_res.trials_run == 0);
    auto one_res = ddmin_shrink(std::vector<int>{99},
                                [](const std::vector<int>&) { return true; },
                                /*try_empty=*/false);
    CHECK(!one_res.shrunk && one_res.minimal == std::vector<int>{99} && one_res.trials_run == 0);

    std::cout << "[PASS] test_generic_ddmin_shrink_template (64 -> " << res.minimal.size()
              << " in " << res.trials_run << " trials)\n";
}

int main() {
    test_scheduler_boundary_and_clock_drift();
    test_ddmin_fault_schedule_shrinker();
    test_partition_group_atomic_cut_and_describe();
    test_generic_ddmin_shrink_template();
    std::cout << "tests/test_chaos_shrink.cpp: " << 4 << " tests passed.\n";
    return 0;
}
