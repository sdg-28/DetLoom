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

static void test_host_pause_and_resume_preserves_state_and_delays_timers() {
    Sim sim(502, true);
    FaultConfig fc;
    fc.min_latency = 2_ms;
    fc.max_latency = 2_ms;
    sim.set_fault_config(fc);

    int64_t worker_wake_ms = 0;
    std::string worker_received;
    int worker_memory_counter = 0;

    sim.register_host("worker", [&](HostContext& ctx) -> Task {
        auto l = ctx.bind_tcp(9500);
        auto c = co_await l->accept(1_s);
        CHECK(c.has_value());
        worker_memory_counter = 42;
        // Sleep 20ms starting at ~4ms -> normally wakes at 24ms, but host is paused [10ms, 160ms]!
        co_await ctx.sleep(20_ms);
        worker_wake_ms = ctx.now().ns / 1'000'000;
        // Incoming TCP data sent during pause must still be buffered in kernel rx_buffer_ without RST!
        auto r = co_await (*c)->read(64, 500_ms);
        CHECK(r.ok() && r.data == "buffered_during_gc_pause");
        worker_received = r.data;
        ctx.mark_reached("resumed_after_gc_pause");
    });

    sim.register_host("sender", [](HostContext& ctx) -> Task {
        auto c = co_await ctx.connect_tcp("worker", 9500, 1_s);
        CHECK(c.has_value());
        // Send while worker is paused at t=50ms.
        co_await ctx.sleep(46_ms);
        auto w = co_await (*c)->write("buffered_during_gc_pause", 500_ms);
        CHECK(w.ok());
        co_await ctx.sleep(200_ms);
    });

    sim.expect_sometimes("resumed_after_gc_pause");

    // Inject PauseHost via FaultSchedule to verify Chaos integration too.
    FaultSchedule fs;
    fs.events.push_back(FaultEvent{(TimePoint::epoch() + 10_ms), FaultAction::PauseHost, "worker", {}, Duration::milliseconds(150).ns});
    fs.apply(sim);

    sim.run_for(300_ms);
    CHECK(!sim.is_paused("worker"));
    CHECK(worker_memory_counter == 42);
    CHECK(worker_wake_ms >= 160);
    CHECK(worker_received == "buffered_during_gc_pause");
    CHECK(sim.tcp().stats().connections_reset == 0);
    CHECK(sim.unmet_sometimes().empty());
    std::cout << "[PASS] test_host_pause_and_resume_preserves_state_and_delays_timers (wake="
              << worker_wake_ms << "ms)\n";
}


static void test_coverage_sometimes_and_multithreaded_campaign() {
    auto scenario = [](Sim& sim) {
        sim.expect_sometimes("reached_branch");
        sim.expect_sometimes("never_reached_branch");
        sim.register_host("n1", [](HostContext& ctx) -> Task {
            co_await ctx.sleep(5_ms);
            if (ctx.rng().chance(0.5)) {
                ctx.mark_reached("reached_branch");
            }
        });
    };

    CampaignConfig c1;
    c1.base_seed = 1;
    c1.num_seeds = 40;
    c1.run_duration = 50_ms;
    c1.threads = 1;
    auto r1 = run_campaign(c1, scenario);

    CampaignConfig c4 = c1;
    c4.threads = 4;
    auto r4 = run_campaign(c4, scenario);

    CHECK(r1.all_passed() && r4.all_passed());
    CHECK(r1.seeds_passed == 40 && r4.seeds_passed == 40);
    CHECK(r1.coverage_counts == r4.coverage_counts);
    CHECK(r1.coverage_seeds == r4.coverage_seeds);
    CHECK(r1.coverage_counts.at("reached_branch") > 0);
    CHECK(!r1.all_coverage_met() && !r4.all_coverage_met());
    CHECK(r1.unmet_sometimes.size() == 1 && r1.unmet_sometimes[0] == "never_reached_branch");
    CHECK(r4.unmet_sometimes == r1.unmet_sometimes);

    // Also verify deterministic first-failure seed across 1 vs 4 threads.
    auto failing_scenario = [](Sim& sim) {
        sim.add_invariant("seed_17_boom", [](const Sim& s) -> std::optional<std::string> {
            if (s.seed() >= 17 && s.now() >= (TimePoint::epoch() + 10_ms)) {
                return "boom on seed " + std::to_string(s.seed());
            }
            return std::nullopt;
        });
        sim.register_host("h", [](HostContext& ctx) -> Task { co_await ctx.sleep(20_ms); });
    };
    auto f1 = run_campaign(c1, failing_scenario);
    auto f4 = run_campaign(c4, failing_scenario);
    CHECK(!f1.failures.empty() && !f4.failures.empty());
    CHECK(f1.failures[0].seed == 17 && f4.failures[0].seed == 17);
    CHECK(f1.failures[0].trace_fingerprint == f4.failures[0].trace_fingerprint);

    std::cout << "[PASS] test_coverage_sometimes_and_multithreaded_campaign (4 threads bit-exact)\n";
}


static void test_pause_host_overlapping_and_manual_resume_generation_guard() {
    // Scenario A: overlapping pauses (100ms..300ms then 150ms..450ms) must not unfreeze at 300ms.
    {
        Sim sim(701, false);
        int64_t wake_ms = -1;
        sim.register_host("n1", [&](HostContext& ctx) -> Task {
            co_await ctx.sleep(200_ms);
            wake_ms = ctx.sim_now().ns / 1'000'000;
        });
        sim.schedule_after(100_ms, [&]() { sim.pause_host("n1", 200_ms); }); // until 300ms
        sim.schedule_after(150_ms, [&]() { sim.pause_host("n1", 300_ms); }); // extends to 450ms
        sim.schedule_after(180_ms, [&]() { sim.pause_host("n1", 50_ms); });  // shorter (230ms), must not truncate
        sim.run_for(600_ms);
        CHECK(wake_ms == 450);
    }

    // Scenario B: manual resume at 150ms + second pause at 250ms..450ms must not be cut short by stale 300ms timer.
    {
        Sim sim(702, false);
        int64_t wake_ms = -1;
        sim.register_host("n1", [&](HostContext& ctx) -> Task {
            co_await ctx.sleep(280_ms);
            wake_ms = ctx.sim_now().ns / 1'000'000;
        });
        sim.schedule_after(100_ms, [&]() { sim.pause_host("n1", 200_ms); }); // stale timer at 300ms
        sim.schedule_after(150_ms, [&]() { sim.resume_host("n1"); });
        sim.schedule_after(250_ms, [&]() { sim.pause_host("n1", 200_ms); }); // until 450ms
        sim.run_for(600_ms);
        CHECK(wake_ms == 450);
    }
    std::cout << "[PASS] test_pause_host_overlapping_and_manual_resume_generation_guard\n";
}


static void test_multithreaded_campaign_propagates_exceptions() {
    CampaignConfig cfg;
    cfg.base_seed = 1;
    cfg.num_seeds = 16;
    cfg.run_duration = 50_ms;
    cfg.threads = 4;

    bool caught = false;
    std::string msg;
    try {
        (void)run_campaign(cfg, [](Sim& sim) {
            const uint64_t seed = sim.seed();
            sim.register_host("h", [seed](HostContext& ctx) -> Task {
                co_await ctx.sleep(5_ms);
                if (seed == 7) {
                    throw std::runtime_error("worker_seed_7_boom");
                }
            });
        });
    } catch (const std::runtime_error& e) {
        caught = true;
        msg = e.what();
    }
    CHECK(caught);
    CHECK(msg == "worker_seed_7_boom");
    std::cout << "[PASS] test_multithreaded_campaign_propagates_exceptions\n";
}


static void test_pause_host_indefinite_not_overridden_by_timed_pause() {
    Sim sim(703, false);
    int64_t wake_ms = -1;
    sim.register_host("n1", [&](HostContext& ctx) -> Task {
        co_await ctx.sleep(200_ms);
        wake_ms = ctx.sim_now().ns / 1'000'000;
    });
    sim.schedule_after(50_ms, [&]() { sim.pause_host("n1"); });          // indefinite
    sim.schedule_after(100_ms, [&]() { sim.pause_host("n1", 80_ms); });  // must NOT downgrade to timed
    sim.schedule_after(350_ms, [&]() { sim.resume_host("n1"); });
    sim.run_for(600_ms);
    CHECK(wake_ms == 350);
    std::cout << "[PASS] test_pause_host_indefinite_not_overridden_by_timed_pause\n";
}


static void test_end_of_run_invariants_determinism_status_and_content_hash() {
    // 1. P0-3: Deadline invariant MUST fire when run_for advances past deadline with no events at target_time.
    {
        Sim sim(704, false);
        bool done = false;
        sim.register_host("n", [](HostContext& ctx) -> Task {
            co_await ctx.sleep(1_ms);
        });
        sim.add_invariant("Deadline", [&done](const Sim& s) -> std::optional<std::string> {
            if (s.now() >= TimePoint::epoch() + 5_ms && !done) return "missed_deadline";
            return std::nullopt;
        });
        auto st = sim.run_for(10_ms);
        CHECK(st == Sim::RunStatus::InvariantViolation);
        CHECK(sim.violation().has_value());
    }

    // 2. P1: run_until_idle returns EventBudgetExceeded when hitting max_events.
    {
        Sim sim(705, false);
        sim.register_host("spin", [](HostContext& ctx) -> Task {
            while (ctx.is_alive()) {
                co_await ctx.sleep(1_ms);
            }
        });
        auto st = sim.run_until_idle(10);
        CHECK(st == Sim::RunStatus::EventBudgetExceeded);
    }

    // 3. P1-3: verify_determinism = false must report NotChecked and failure.determinism_verified == false.
    {
        CampaignConfig cfg;
        cfg.base_seed = 1;
        cfg.num_seeds = 2;
        cfg.run_duration = 10_ms;
        cfg.verify_determinism = false;
        auto res = run_campaign(cfg, [](Sim& sim) {
            sim.add_final_invariant("AlwaysFail", [](const Sim&) -> std::optional<std::string> {
                return "boom";
            });
        });
        CHECK(res.determinism_status == DeterminismStatus::NotChecked);
        CHECK(res.determinism_checked_seeds == 0);
        CHECK(!res.failures.empty());
        CHECK(!res.failures.front().determinism_verified);
        CHECK(res.failures.front().determinism_status == DeterminismStatus::NotChecked);
    }

    // 4. P1-4: Trace fingerprint must distinguish same-length disk writes with different contents ("a" vs "b").
    {
        auto run_write = [](const std::string& byte_val) -> uint64_t {
            Sim sim(706, false);
            sim.register_host("n", [byte_val](HostContext& ctx) -> Task {
                auto d = ctx.disk();
                (void)co_await d.write_file("f", byte_val);
                (void)co_await d.fsync("f");
            });
            sim.run_for(20_ms);
            return sim.trace().fingerprint();
        };
        CHECK(run_write("a") != run_write("b"));
    }

    // 5. P1: Empty seed list must NOT report all_passed() == true.
    {
        auto empty_res = run_seed_list({}, 10_ms, [](Sim&) {});
        CHECK(!empty_res.all_passed());
    }

    std::cout << "[PASS] test_end_of_run_invariants_determinism_status_and_content_hash\n";
}


int main() {
    test_host_pause_and_resume_preserves_state_and_delays_timers();
    test_coverage_sometimes_and_multithreaded_campaign();
    test_pause_host_overlapping_and_manual_resume_generation_guard();
    test_multithreaded_campaign_propagates_exceptions();
    test_pause_host_indefinite_not_overridden_by_timed_pause();
    test_end_of_run_invariants_determinism_status_and_content_hash();
    std::cout << "tests/test_pause_campaign.cpp: " << 6 << " tests passed.\n";
    return 0;
}
