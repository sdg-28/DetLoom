#include "detloom/sim.hpp"

#include <atomic>
#include <cmath>
#include <cstdlib>
#include <iostream>
#include <limits>
#include <memory>
#include <string>
#include <thread>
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

static void test_unbound_unregistered_disabled_and_zero_probability() {
    // No Sim bound on this thread yet: helpers are inactive with zero side effects.
    CHECK(!failpoint::should_fire("never_bound"));
    CHECK(!failpoint::triggered("never_bound"));
    CHECK(failpoint::fire_count("never_bound") == 0);

    Sim sim(100);

    // Unregistered name: inactive.
    CHECK(!failpoint::should_fire("unregistered"));
    CHECK(!failpoint::triggered("unregistered"));
    CHECK(failpoint::fire_count("unregistered") == 0);

    // Disabled master switch: inactive even at probability 1.
    sim.set_failpoint("off", FailpointConfig{false, 1.0, 0});
    for (int i = 0; i < 20; ++i) {
        CHECK(!failpoint::should_fire("off"));
    }
    CHECK(!failpoint::triggered("off"));

    // Probability 0: inactive.
    sim.set_failpoint("zero", FailpointConfig{true, 0.0, 0});
    for (int i = 0; i < 100; ++i) {
        CHECK(!failpoint::should_fire("zero"));
    }
    CHECK(failpoint::fire_count("zero") == 0);

    std::cout << "[PASS] test_unbound_unregistered_disabled_and_zero_probability\n";
}

static void test_probability_one_and_max_fires_cap() {
    Sim sim(101);

    // Probability 1: fires every evaluation, unlimited.
    sim.set_failpoint("always", FailpointConfig{true, 1.0, 0});
    for (int i = 0; i < 5; ++i) {
        CHECK(failpoint::should_fire("always"));
    }
    CHECK(failpoint::fire_count("always") == 5);
    CHECK(failpoint::triggered("always"));

    // max_fires cap: fires exactly the allowed number, then stays inactive.
    sim.set_failpoint("capped", FailpointConfig{true, 1.0, 3});
    for (int i = 0; i < 10; ++i) {
        failpoint::should_fire("capped");
    }
    CHECK(failpoint::fire_count("capped") == 3);
    CHECK(!failpoint::should_fire("capped"));
    CHECK(failpoint::fire_count("capped") == 3);

    std::cout << "[PASS] test_probability_one_and_max_fires_cap\n";
}

static std::vector<bool> run_sequence(uint64_t seed, int calls, double prob) {
    Sim sim(seed, false);
    sim.set_failpoint("seq", FailpointConfig{true, prob, 0});
    std::vector<bool> out;
    out.reserve(static_cast<size_t>(calls));
    for (int i = 0; i < calls; ++i) {
        out.push_back(failpoint::should_fire("seq"));
    }
    return out;
}

static void test_deterministic_replay_and_seed_isolation() {
    constexpr int kCalls = 60;

    const auto seq_a = run_sequence(7, kCalls, 0.5);
    const auto seq_b = run_sequence(7, kCalls, 0.5);
    CHECK(seq_a == seq_b); // Same seed + same call sequence => identical fire sequence.

    uint64_t count_a = 0;
    for (bool f : seq_a) {
        if (f) ++count_a;
    }

    const auto seq_c = run_sequence(8, kCalls, 0.5);
    uint64_t count_c = 0;
    for (bool f : seq_c) {
        if (f) ++count_c;
    }
    // Loose sanity bounds for p=0.5 over 60 calls (not a statistical assertion).
    CHECK(count_a >= 10 && count_a <= 50);
    CHECK(count_c >= 10 && count_c <= 50);

    // A second Sim must not observe the first Sim's registry state.
    Sim first(9);
    first.set_failpoint("private", FailpointConfig{true, 1.0, 0});
    CHECK(failpoint::should_fire("private"));
    {
        Sim second(10);
        CHECK(!second.failpoints().contains("private"));
        CHECK(failpoint::fire_count("private") == 0);
    }
    CHECK(failpoint::triggered("private"));

    std::cout << "[PASS] test_deterministic_replay_and_seed_isolation\n";
}

static void test_multiple_names_independent() {
    Sim sim(102);
    sim.set_failpoint("a", FailpointConfig{true, 1.0, 2});
    sim.set_failpoint("b", FailpointConfig{true, 0.0, 0});
    sim.set_failpoint("c", FailpointConfig{true, 1.0, 0});

    for (int i = 0; i < 10; ++i) {
        failpoint::should_fire("a");
        failpoint::should_fire("b");
        failpoint::should_fire("c");
    }
    CHECK(failpoint::fire_count("a") == 2);
    CHECK(failpoint::fire_count("b") == 0);
    CHECK(failpoint::fire_count("c") == 10);

    // erase() removes only the targeted point.
    sim.failpoints().erase("b");
    CHECK(!sim.failpoints().contains("b"));
    CHECK(sim.failpoints().contains("a"));
    sim.clear_failpoints();
    CHECK(sim.failpoints().snapshot().empty());

    std::cout << "[PASS] test_multiple_names_independent\n";
}

static void test_invalid_probability_is_normalized() {
    Sim sim(103);
    const double nan = std::numeric_limits<double>::quiet_NaN();

    sim.set_failpoint("nan", FailpointConfig{true, nan, 0});
    for (int i = 0; i < 20; ++i) CHECK(!failpoint::should_fire("nan"));
    CHECK(failpoint::fire_count("nan") == 0);

    sim.set_failpoint("neg", FailpointConfig{true, -0.5, 0});
    for (int i = 0; i < 20; ++i) CHECK(!failpoint::should_fire("neg"));

    sim.set_failpoint("over", FailpointConfig{true, 1.7, 0});
    for (int i = 0; i < 5; ++i) CHECK(failpoint::should_fire("over"));
    CHECK(failpoint::fire_count("over") == 5);

    std::cout << "[PASS] test_invalid_probability_is_normalized\n";
}

static void test_coverage_integration_with_expect_sometimes() {
    Sim sim(104, false);
    sim.expect_sometimes("failpoint:retry");
    sim.set_failpoint("retry", FailpointConfig{true, 1.0, 1});

    CHECK(failpoint::should_fire("retry"));
    CHECK(!failpoint::should_fire("retry")); // capped after one fire.

    const auto& counts = sim.coverage_counts();
    CHECK(counts.at("failpoint:retry") == 1);
    CHECK(sim.unmet_sometimes().empty());

    std::cout << "[PASS] test_coverage_integration_with_expect_sometimes\n";
}

static void test_nested_and_sequential_scope_restoration() {
    Sim outer(200);
    outer.set_failpoint("outer", FailpointConfig{true, 1.0, 0});

    {
        Sim inner(201);
        inner.set_failpoint("inner", FailpointConfig{true, 1.0, 0});
        // On this thread the inner Sim is bound; outer's point is invisible here.
        CHECK(failpoint::should_fire("inner"));
        CHECK(!failpoint::should_fire("outer"));
        CHECK(failpoint::fire_count("inner") == 1);
    }

    // Inner Sim destroyed: outer binding is restored on this thread.
    CHECK(failpoint::should_fire("outer"));
    CHECK(failpoint::fire_count("outer") == 1);
    CHECK(failpoint::fire_count("inner") == 0);
    CHECK(!failpoint::triggered("inner"));

    // Sequential Sim on the same thread: after the first is destroyed, helpers go idle.
    {
        Sim s1(202);
        s1.set_failpoint("s1", FailpointConfig{true, 1.0, 0});
        CHECK(failpoint::should_fire("s1"));
    }
    CHECK(!failpoint::should_fire("s1"));

    {
        Sim s2(203);
        CHECK(!failpoint::should_fire("s1"));
    }
    CHECK(!failpoint::should_fire("s1"));

    std::cout << "[PASS] test_nested_and_sequential_scope_restoration\n";
}

static void test_destroyed_sim_deactivates_helpers() {
    auto* s = new Sim(300);
    s->set_failpoint("ephemeral", FailpointConfig{true, 1.0, 0});
    CHECK(failpoint::should_fire("ephemeral"));
    delete s;
    CHECK(!failpoint::should_fire("ephemeral"));
    CHECK(!failpoint::triggered("ephemeral"));
    CHECK(failpoint::fire_count("ephemeral") == 0);

    std::cout << "[PASS] test_destroyed_sim_deactivates_helpers\n";
}

static void test_non_lifo_heap_destruction_does_not_restore_dangling() {
    // A and B are heap-allocated and deleted out of LIFO order. Deleting A first must
    // neither clobber B's active slot nor leave B's destructor restoring a dangling A.
    auto* a = new Sim(301);
    a->set_failpoint("point_a", FailpointConfig{true, 1.0, 0});
    CHECK(failpoint::should_fire("point_a"));

    auto* b = new Sim(302);
    b->set_failpoint("point_b", FailpointConfig{true, 1.0, 0});
    CHECK(failpoint::should_fire("point_b"));
    CHECK(!failpoint::should_fire("point_a")); // B's registry does not see A's point.

    delete a; // Non-LIFO: current slot still belongs to B; A must not touch it.
    CHECK(failpoint::triggered("point_b"));
    CHECK(failpoint::fire_count("point_b") == 1);
    CHECK(!failpoint::should_fire("point_a"));

    delete b; // B's saved binding points at expired A: must fall back to an empty slot.
    CHECK(!failpoint::should_fire("point_a"));
    CHECK(!failpoint::should_fire("point_b"));
    CHECK(!failpoint::triggered("point_a"));
    CHECK(!failpoint::triggered("point_b"));
    CHECK(failpoint::fire_count("point_a") == 0);
    CHECK(failpoint::fire_count("point_b") == 0);

    std::cout << "[PASS] test_non_lifo_heap_destruction_does_not_restore_dangling\n";
}

static void test_cross_thread_destruction_is_memory_safe() {
    // Sim is constructed on this thread but deleted on a second thread. The second
    // thread cannot remove the entry from this thread's stack; the shared_ptr keeps the
    // inactive binding state alive, so no freed-memory dereference can occur.
    auto* s = new Sim(500);
    s->set_failpoint("cross_x", FailpointConfig{true, 1.0, 0});
    CHECK(failpoint::should_fire("cross_x"));
    CHECK(failpoint::fire_count("cross_x") == 1);

    std::thread t([s]() { delete s; });
    t.join();

    // Back on the original thread: the stale stack entry is inactive. Helpers return
    // false / 0 without touching freed Sim members.
    CHECK(!failpoint::should_fire("cross_x"));
    CHECK(!failpoint::triggered("cross_x"));
    CHECK(failpoint::fire_count("cross_x") == 0);

    std::cout << "[PASS] test_cross_thread_destruction_is_memory_safe\n";
}

static void test_multithreaded_campaign_is_deterministic() {
    auto scenario = [](Sim& sim) {
        sim.expect_sometimes("failpoint:worker.retry");
        sim.set_failpoint("worker.retry", FailpointConfig{true, 0.5, 0});
        sim.register_host("worker", [](HostContext& ctx) -> Task {
            for (int i = 0; i < 8; ++i) {
                if (failpoint::should_fire("worker.retry")) {
                    ctx.mark_reached("retry_branch");
                }
                co_await ctx.sleep(1_ms);
            }
        });
    };

    CampaignConfig c1;
    c1.base_seed = 1;
    c1.num_seeds = 40;
    c1.run_duration = 50_ms;
    c1.threads = 1;
    const auto r1 = run_campaign(c1, scenario);

    CampaignConfig c4 = c1;
    c4.threads = 4;
    const auto r4 = run_campaign(c4, scenario);

    CHECK(r1.all_passed());
    CHECK(r4.all_passed());
    CHECK(r1.determinism_ok);
    CHECK(r4.determinism_ok);
    CHECK(r1.coverage_counts == r4.coverage_counts);
    CHECK(r1.coverage_seeds == r4.coverage_seeds);
    CHECK(r1.coverage_counts.at("failpoint:worker.retry") > 0);

    std::cout << "[PASS] test_multithreaded_campaign_is_deterministic (1 vs 4 threads bit-exact)\n";
}

static void test_unused_failpoint_does_not_alter_trace_fingerprint() {
    // Plain scenario: no failpoint configured or evaluated.
    auto plain_fingerprint = [] {
        Sim sim(400, true);
        sim.register_host("a", [](HostContext& ctx) -> Task { co_await ctx.sleep(5_ms); });
        sim.register_host("b", [](HostContext& ctx) -> Task { co_await ctx.sleep(5_ms); });
        sim.run_for(10_ms);
        return sim.trace().fingerprint();
    };

    // Scenario with a configured but never-evaluated failpoint.
    auto configured_unused_fingerprint = [] {
        Sim sim(400, true);
        sim.set_failpoint("unused", FailpointConfig{true, 0.5, 0});
        sim.register_host("a", [](HostContext& ctx) -> Task { co_await ctx.sleep(5_ms); });
        sim.register_host("b", [](HostContext& ctx) -> Task { co_await ctx.sleep(5_ms); });
        sim.run_for(10_ms);
        return sim.trace().fingerprint();
    };

    CHECK(plain_fingerprint() == plain_fingerprint());
    CHECK(configured_unused_fingerprint() == configured_unused_fingerprint());
    CHECK(plain_fingerprint() == configured_unused_fingerprint());

    std::cout << "[PASS] test_unused_failpoint_does_not_alter_trace_fingerprint\n";
}

static void test_evaluated_inactive_failpoint_preserves_trace_fingerprint() {
    // Every variant evaluates the failpoint on each loop iteration, then draws from the
    // host RNG and logs it. Disabled, probability-0, and capped points must leave both the
    // root/host RNG stream and the trace fingerprint identical to a plain scenario.
    struct Result {
        uint64_t fingerprint = 0;
        uint64_t fires = 0;
    };
    auto run_variant = [](int variant) -> Result {
        Sim sim(777, true);
        if (variant == 1) {
            sim.set_failpoint("inactive", FailpointConfig{/*enabled=*/false, 1.0, 0});
        } else if (variant == 2) {
            sim.set_failpoint("inactive", FailpointConfig{/*enabled=*/true, 0.0, 0});
        } else if (variant == 3) {
            sim.set_failpoint("inactive", FailpointConfig{/*enabled=*/true, 0.5, 1});
        }
        sim.register_host("worker", [variant](HostContext& ctx) -> Task {
            bool skipped_first_fire = false;
            for (int i = 0; i < 32; ++i) {
                if (failpoint::should_fire("inactive")) {
                    // Consume the single capped fire without touching the trace so the
                    // remaining should_fire() calls exercise the max_fires cap path.
                    if (variant == 3 && !skipped_first_fire) {
                        skipped_first_fire = true;
                    } else {
                        ctx.log("FAILPOINT_BRANCH");
                    }
                }
                co_await ctx.sleep(1_ms);
            }
            ctx.log("HOST_RNG=" + std::to_string(ctx.rng().next_u64()));
        });
        sim.run_for(40_ms);
        Result r;
        r.fingerprint = sim.trace().fingerprint();
        const auto it = sim.coverage_counts().find("failpoint:inactive");
        r.fires = (it != sim.coverage_counts().end()) ? it->second : 0;
        return r;
    };

    const Result plain = run_variant(0);
    const Result disabled = run_variant(1);
    const Result zero_prob = run_variant(2);
    const Result capped = run_variant(3);

    CHECK(plain.fingerprint == disabled.fingerprint);
    CHECK(plain.fingerprint == zero_prob.fingerprint);
    CHECK(plain.fingerprint == capped.fingerprint);
    CHECK(plain.fires == 0);
    CHECK(disabled.fires == 0);
    CHECK(zero_prob.fires == 0);
    CHECK(capped.fires == 1);

    std::cout << "[PASS] test_evaluated_inactive_failpoint_preserves_trace_fingerprint\n";
}

static void test_auxiliary_thread_binding_enables_and_unbinds() {
    Sim sim(600, false);
    sim.set_failpoint("aux", FailpointConfig{true, 1.0, 1});

    std::thread worker([&] {
        // Without an explicit binding, an auxiliary OS thread observes failpoints as inactive.
        CHECK(!failpoint::should_fire("aux"));
        CHECK(!failpoint::triggered("aux"));
        CHECK(failpoint::fire_count("aux") == 0);
        {
            FailpointThreadBinding binding(sim);
            CHECK(binding.active());
            CHECK(failpoint::should_fire("aux"));
            CHECK(failpoint::triggered("aux"));
            CHECK(failpoint::fire_count("aux") == 1);
            // Capped point: further evaluations stay inactive.
            CHECK(!failpoint::should_fire("aux"));
        }
        // After the guard leaves scope, the auxiliary thread is unbound again.
        CHECK(!failpoint::should_fire("aux"));
        CHECK(!failpoint::triggered("aux"));
        CHECK(failpoint::fire_count("aux") == 0);
    });
    worker.join();

    CHECK(sim.failpoints().fires("aux") == 1);
    CHECK(sim.coverage_counts().at("failpoint:aux") == 1);

    std::cout << "[PASS] test_auxiliary_thread_binding_enables_and_unbinds\n";
}

static void test_auxiliary_binding_outlives_sim_safely() {
    auto sim = std::make_unique<Sim>(601, false);
    sim->set_failpoint("aux_expire", FailpointConfig{true, 1.0, 0});

    std::atomic<bool> bound{false};
    std::atomic<bool> sim_destroyed{false};
    std::thread worker([&] {
        auto binding = std::make_unique<FailpointThreadBinding>(*sim);
        bound.store(true, std::memory_order_release);
        while (!sim_destroyed.load(std::memory_order_acquire)) {
            std::this_thread::yield();
        }
        // Sim has been destroyed while the guard is still alive: helpers must see an
        // inactive binding and never touch freed Sim members; guard cleanup stays safe.
        CHECK(!failpoint::should_fire("aux_expire"));
        CHECK(!failpoint::triggered("aux_expire"));
        CHECK(failpoint::fire_count("aux_expire") == 0);
        binding.reset();
    });
    while (!bound.load(std::memory_order_acquire)) {
        std::this_thread::yield();
    }
    sim.reset();
    sim_destroyed.store(true, std::memory_order_release);
    worker.join();

    std::cout << "[PASS] test_auxiliary_binding_outlives_sim_safely\n";
}

static void test_auxiliary_thread_binding_is_deterministic_for_single_worker() {
    auto run_bound_worker = [](uint64_t seed) {
        Sim sim(seed, false);
        sim.set_failpoint("aux_seq", FailpointConfig{true, 0.5, 0});
        sim.expect_sometimes("failpoint:aux_seq");
        std::vector<bool> seq;
        std::thread worker([&] {
            FailpointThreadBinding binding(sim);
            for (int i = 0; i < 60; ++i) {
                seq.push_back(failpoint::should_fire("aux_seq"));
            }
        });
        worker.join();
        return seq;
    };

    const auto a = run_bound_worker(602);
    const auto b = run_bound_worker(602);
    CHECK(a == b);
    size_t fires = 0;
    for (bool v : a) fires += v ? 1 : 0;
    CHECK(fires > 0 && fires < 60);

    std::cout << "[PASS] test_auxiliary_thread_binding_is_deterministic_for_single_worker\n";
}

int main() {
    test_unbound_unregistered_disabled_and_zero_probability();
    test_probability_one_and_max_fires_cap();
    test_deterministic_replay_and_seed_isolation();
    test_multiple_names_independent();
    test_invalid_probability_is_normalized();
    test_coverage_integration_with_expect_sometimes();
    test_nested_and_sequential_scope_restoration();
    test_destroyed_sim_deactivates_helpers();
    test_non_lifo_heap_destruction_does_not_restore_dangling();
    test_cross_thread_destruction_is_memory_safe();
    test_multithreaded_campaign_is_deterministic();
    test_unused_failpoint_does_not_alter_trace_fingerprint();
    test_evaluated_inactive_failpoint_preserves_trace_fingerprint();
    test_auxiliary_thread_binding_enables_and_unbinds();
    test_auxiliary_binding_outlives_sim_safely();
    test_auxiliary_thread_binding_is_deterministic_for_single_worker();
    std::cout << "tests/test_failpoint.cpp: 16 tests passed.\n";
    return 0;
}
