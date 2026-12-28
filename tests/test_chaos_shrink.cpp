#include "detloom/profiles.hpp"
#include "detloom/rpc.hpp"
#include "detloom/sim.hpp"

#include <climits>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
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

static void test_json_roundtrip_all_actions() {
    FaultSchedule sched;
    const std::string weird = "quote\" backslash\\ tab\t nl\n unicode café 中文 😀 \x01";
    sched.events.push_back(FaultEvent{TimePoint{0}, FaultAction::CrashHost, weird, weird, 0});
    sched.events.push_back(FaultEvent{TimePoint{1'000'000}, FaultAction::RestartHost, "n1", "", 0});
    sched.events.push_back(FaultEvent{TimePoint{2'000'000}, FaultAction::Partition, "n1", "n2", 0});
    sched.events.push_back(FaultEvent{TimePoint{3'000'000}, FaultAction::PartitionOneway, "n1", "n2", 0});
    sched.events.push_back(FaultEvent{TimePoint{4'000'000}, FaultAction::Heal, "n1", "n2", 0});
    sched.events.push_back(FaultEvent{TimePoint{5'000'000}, FaultAction::HealAll, "*", "*", 0});
    sched.events.push_back(FaultEvent{TimePoint{6'000'000}, FaultAction::ClockJump, "n1", "", INT64_MIN});
    sched.events.push_back(FaultEvent{TimePoint{7'000'000}, FaultAction::SetClockDrift, "n1", "", INT64_MAX});
    sched.events.push_back(FaultEvent{TimePoint{8'000'000}, FaultAction::PauseHost, "n1", "", -12345});
    sched.events.push_back(FaultEvent{TimePoint{9'000'000}, FaultAction::PartitionGroup, " n1 , n2 ", "n3, n4", 3});
    // Duplicate event at the same timestamp: relative order must be preserved.
    sched.events.push_back(FaultEvent{TimePoint{9'000'000}, FaultAction::HealAll, "dup", "dup", -7});
    sched.events.push_back(FaultEvent{TimePoint{INT64_MAX}, FaultAction::HealAll, "", "", 0});

    const std::string text = sched.to_json();
    CHECK(sched.to_json() == text); // deterministic serialization

    std::string err;
    auto back = FaultSchedule::from_json(text, &err);
    CHECK(back.has_value());
    CHECK(back->events.size() == sched.events.size());
    for (size_t i = 0; i < sched.events.size(); ++i) {
        const FaultEvent& a = sched.events[i];
        const FaultEvent& b = back->events[i];
        CHECK(a.at.ns == b.at.ns);
        CHECK(a.action == b.action);
        CHECK(a.target_a == b.target_a);
        CHECK(a.target_b == b.target_b);
        CHECK(a.param == b.param);
        CHECK(a.describe() == b.describe());
    }
    // Canonical round-trip: re-serializing the parsed schedule yields identical text.
    CHECK(back->to_json() == text);
}

static void test_json_empty_schedule_roundtrip() {
    FaultSchedule empty;
    std::string err;
    auto back = FaultSchedule::from_json(empty.to_json(), &err);
    CHECK(back.has_value());
    CHECK(back->empty());
    CHECK(back->to_json() == empty.to_json());
}

static void test_json_rejects_malformed_inputs() {
    const std::vector<std::string> bad = {
        "",
        "   ",
        "[]",
        "\"str\"",
        "123",
        "true",
        "null",
        "{}",
        "{\"version\":2,\"events\":[]}",
        "{\"version\":\"1\",\"events\":[]}",
        "{\"version\":1}",
        "{\"events\":[]}",
        "{\"version\":1,\"events\":{},\"unknown\":1}",
        "{\"version\":1,\"events\":[123]}",
        "{\"version\":1,\"events\":[{\"at_ns\":0,\"action\":\"crash_host\",\"target_a\":\"\",\"target_b\":\"\",\"param\":0},{",
        "{\"version\":1,\"events\":[{\"action\":\"crash_host\",\"target_a\":\"\",\"target_b\":\"\",\"param\":0}]}",
        "{\"version\":1,\"events\":[{\"at_ns\":-1,\"action\":\"crash_host\",\"target_a\":\"\",\"target_b\":\"\",\"param\":0}]}",
        "{\"version\":1,\"events\":[{\"at_ns\":0,\"action\":\"explode\",\"target_a\":\"\",\"target_b\":\"\",\"param\":0}]}",
        "{\"version\":1,\"events\":[{\"at_ns\":0,\"action\":\"heal_all\",\"target_a\":\"\",\"target_b\":\"\",\"param\":\"x\"}]}",
        "{\"version\":1,\"events\":[{\"at_ns\":0,\"action\":\"heal_all\",\"target_a\":\"\",\"target_b\":\"\",\"param\":99999999999999999999}]}",
        "{\"version\":1,\"events\":[{\"at_ns\":99999999999999999999,\"action\":\"heal_all\",\"target_a\":\"\",\"target_b\":\"\",\"param\":0}]}",
        "{\"version\":1,\"events\":[{\"at_ns\":0,\"action\":\"heal_all\",\"target_a\":\"\",\"target_b\":\"\",\"param\":0,\"extra\":1}]}",
        "{\"version\":1,\"events\":[{\"at_ns\":0,\"at_ns\":0,\"action\":\"heal_all\",\"target_a\":\"\",\"target_b\":\"\",\"param\":0}]}",
        "{\"version\":1,\"events\":[]} garbage",
        "{\"version\":1,\"events\":[{\"at_ns\":0,\"action\":\"heal_all\",\"target_a\":\"a\\xz\",\"target_b\":\"\",\"param\":0}]}",
        "{\"version\":1,\"events\":[{\"at_ns\":0,\"action\":\"heal_all\",\"target_a\":\"\\uZZZZ\",\"target_b\":\"\",\"param\":0}]}",
        "{\"version\":1,\"events\":[{\"at_ns\":0,\"action\":\"heal_all\",\"target_a\":\"\\uD800\",\"target_b\":\"\",\"param\":0}]}",
        "{\"version\":1,\"events\":[{\"at_ns\":0,\"action\":\"heal_all\",\"target_a\":\"\\uDC00\\uD800\",\"target_b\":\"\",\"param\":0}]}",
        "{\"version\":1,\"events\":[{\"at_ns\":0,\"action\":\"heal_all\",\"target_a\":\"a\nb\",\"target_b\":\"\",\"param\":0}]}",
        "{\"version\":1,\"events\":[{\"at_ns\":1.5,\"action\":\"heal_all\",\"target_a\":\"\",\"target_b\":\"\",\"param\":0}]}",
        "{\"version\":1,\"events\":[{\"at_ns\":0,\"action\":\"heal_all\",\"target_a\":\"abc",
        "{\"version\":1,\"events\":[{\"at_ns\":0}",
        "{\"version\":1,\"events\":[{\"at_ns\":0,\"action\":\"heal_all\",\"target_a\":\"\",\"target_b\":\"\",\"param\":0}]",
        "{\"version\":1,\"events\":[{\"at_ns\":00,\"action\":\"heal_all\",\"target_a\":\"\",\"target_b\":\"\",\"param\":0}]}",
        // at_ns one above int64 max (overflow).
        "{\"version\":1,\"events\":[{\"at_ns\":9223372036854775808,\"action\":\"heal_all\",\"target_a\":\"\",\"target_b\":\"\",\"param\":0}]}",
        // param one above int64 max (overflow).
        "{\"version\":1,\"events\":[{\"at_ns\":0,\"action\":\"heal_all\",\"target_a\":\"\",\"target_b\":\"\",\"param\":9223372036854775808}]}",
        // Exponent form is rejected.
        "{\"version\":1,\"events\":[{\"at_ns\":1e3,\"action\":\"heal_all\",\"target_a\":\"\",\"target_b\":\"\",\"param\":0}]}",
        // Leading '+' is rejected.
        "{\"version\":1,\"events\":[{\"at_ns\":+5,\"action\":\"heal_all\",\"target_a\":\"\",\"target_b\":\"\",\"param\":0}]}",
        // version must be an integer, not a bool.
        "{\"version\":true,\"events\":[]}",
        // Duplicate top-level version field is rejected.
        "{\"version\":1,\"version\":1,\"events\":[]}",
        // A second JSON document after the first is trailing garbage.
        "{\"version\":1,\"events\":[]} {\"version\":1,\"events\":[]}",
    };
    for (const std::string& text : bad) {
        std::string err;
        const auto res = FaultSchedule::from_json(text, &err);
        CHECK(!res.has_value());
        CHECK(!err.empty());
    }

    // Field order may vary; a valid reordered document must still parse.
    const std::string ok =
        "{\"events\":[{\"param\":0,\"target_b\":\"\",\"target_a\":\"h\",\"action\":\"crash_host\",\"at_ns\":0}],\"version\":1}";
    std::string err;
    const auto ok_res = FaultSchedule::from_json(ok, &err);
    CHECK(ok_res.has_value());
    CHECK(ok_res->events.size() == 1);

    // "-0" parses to zero and is accepted: at_ns 0 is non-negative, param -0 is 0.
    const std::string zero =
        "{\"version\":1,\"events\":[{\"at_ns\":-0,\"action\":\"heal_all\",\"target_a\":\"\",\"target_b\":\"\",\"param\":-0}]}";
    const auto zero_res = FaultSchedule::from_json(zero, &err);
    CHECK(zero_res.has_value());
    CHECK(zero_res->events.size() == 1);
    CHECK(zero_res->events[0].at.ns == 0);
    CHECK(zero_res->events[0].param == 0);
}

static void test_file_save_load_roundtrip() {
    namespace fs = std::filesystem;
    const fs::path path = fs::temp_directory_path() / "detloom_schedule_io_roundtrip.json";

    FaultSchedule sched;
    sched.events.push_back(FaultEvent{TimePoint::epoch() + 10_ms, FaultAction::PartitionGroup,
                                      "a, b", "c,d", 3});
    sched.events.push_back(FaultEvent{TimePoint::epoch() + 20_ms, FaultAction::ClockJump,
                                      "n1", "", INT64_MIN});

    std::string err;
    CHECK(save_fault_schedule(path.string(), sched, &err));
    CHECK(err.empty());

    // File content must equal the deterministic to_json() output byte-for-byte.
    {
        std::ifstream ifs(path, std::ios::binary);
        CHECK(ifs.good());
        std::ostringstream ss;
        ss << ifs.rdbuf();
        CHECK(ss.str() == sched.to_json());
    }

    auto loaded = load_fault_schedule(path.string(), &err);
    CHECK(loaded.has_value());
    CHECK(loaded->events.size() == sched.events.size());
    CHECK(loaded->events[0].target_a == "a, b");
    CHECK(loaded->events[0].param == 3);
    CHECK(loaded->events[1].param == INT64_MIN);
    CHECK(loaded->summary() == sched.summary());

    // Missing file -> nullopt + non-empty readable error.
    const fs::path missing = fs::temp_directory_path() / "detloom_missing_schedule_file.json";
    const auto missing_res = load_fault_schedule(missing.string(), &err);
    CHECK(!missing_res.has_value());
    CHECK(!err.empty());

    std::error_code ec;
    fs::remove(path, ec);
}

static void test_json_semantic_fidelity() {
    const uint64_t seed = 4242;
    Rng chaos_rng(seed);
    ChaosConfig ccfg;
    ccfg.num_events = 20;
    ccfg.horizon = 1_s;
    ccfg.group_partition_weight = 0.2;
    ccfg.pause_weight = 0.1;
    const FaultSchedule original = generate_fault_schedule(chaos_rng, {"n1", "n2", "n3"}, ccfg);

    std::string err;
    const auto loaded = FaultSchedule::from_json(original.to_json(), &err);
    CHECK(loaded.has_value());
    CHECK(loaded->events.size() == original.events.size());
    CHECK(original.summary() == loaded->summary());

    auto run = [&](const FaultSchedule& sched) {
        Sim sim(seed, true);
        sim.register_host("n1", [](HostContext& ctx) -> Task { co_await ctx.sleep(2_s); });
        sim.register_host("n2", [](HostContext& ctx) -> Task { co_await ctx.sleep(2_s); });
        sim.register_host("n3", [](HostContext& ctx) -> Task { co_await ctx.sleep(2_s); });
        sched.apply(sim);
        sim.run_for(2_s);
        return std::make_pair(sim.trace().fingerprint(), sim.trace().event_count());
    };

    const auto [fp_orig, count_orig] = run(original);
    const auto [fp_loaded, count_loaded] = run(*loaded);
    CHECK(fp_orig == fp_loaded);
    CHECK(count_orig == count_loaded);
}

int main() {
    test_scheduler_boundary_and_clock_drift();
    test_ddmin_fault_schedule_shrinker();
    test_partition_group_atomic_cut_and_describe();
    test_generic_ddmin_shrink_template();
    test_json_roundtrip_all_actions();
    test_json_empty_schedule_roundtrip();
    test_json_rejects_malformed_inputs();
    test_file_save_load_roundtrip();
    test_json_semantic_fidelity();
    std::cout << "tests/test_chaos_shrink.cpp: " << 9 << " tests passed.\n";
    return 0;
}
