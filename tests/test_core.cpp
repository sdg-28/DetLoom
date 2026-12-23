#include "detloom/sim.hpp"

#include <chrono>
#include <cstdlib>
#include <iostream>
#include <string>
#include <vector>

using namespace detloom;
using namespace detloom::literals;

namespace {

int g_failed = 0;

void check(bool cond, const char* expr, int line) {
    if (!cond) {
        std::cerr << "[FAIL] line " << line << ": " << expr << "\n";
        ++g_failed;
    }
}

#define CHECK(expr) check((expr), #expr, __LINE__)

void test_rng_determinism_and_fork() {
    Rng r1(123456789ULL);
    Rng r2(123456789ULL);
    for (int i = 0; i < 1000; ++i) {
        CHECK(r1.next_u64() == r2.next_u64());
    }
    Rng a = r1.fork("node-a");
    Rng b = r1.fork("node-b");
    Rng a2 = r2.fork("node-a");
    CHECK(a.next_u64() == a2.next_u64());
    CHECK(a.next_u64() != b.next_u64());
    std::cout << "[PASS] test_rng_determinism_and_fork\n";
}

void test_virtual_time_fast_forward() {
    auto wall_start = std::chrono::steady_clock::now();
    int ticks = 0;

    Sim sim(42);
    sim.register_host("ticker", [&](HostContext& ctx) -> Task {
        for (int i = 0; i < 3600; ++i) {
            co_await ctx.sleep(10_s); // 36,000 seconds = 10 simulated hours
            ++ticks;
        }
    });

    sim.run_for(Duration::seconds(36000));
    auto wall_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - wall_start).count();

    CHECK(ticks == 3600);
    CHECK(sim.now() == TimePoint::epoch() + Duration::seconds(36000));
    CHECK(wall_ms < 500);
    std::cout << "[PASS] test_virtual_time_fast_forward (10 virtual hours in " << wall_ms << " ms)\n";
}

void test_asymmetric_partition_and_heal() {
    int b_received = 0;
    int a_received = 0;

    Sim sim(7);
    FaultConfig cfg;
    cfg.min_latency = 5_ms;
    cfg.max_latency = 5_ms;
    sim.set_fault_config(cfg);

    // Block A -> B only; B -> A remains open.
    sim.partition_oneway("node-a", "node-b");

    sim.register_host("node-a", [&](HostContext& ctx) -> Task {
        auto sock = ctx.bind_udp(8000);
        sock->send_to("node-b", 8000, "hello-from-a-blocked");
        auto pkt = co_await sock->recv_from(sock, 50_ms);
        if (pkt.has_value() && pkt->payload == "hello-from-b") {
            ++a_received;
        }
        co_await ctx.sleep(100_ms);
        // After heal at t=80ms, this packet should arrive.
        sock->send_to("node-b", 8000, "hello-from-a-healed");
    });

    sim.register_host("node-b", [&](HostContext& ctx) -> Task {
        auto sock = ctx.bind_udp(8000);
        sock->send_to("node-a", 8000, "hello-from-b");
        while (true) {
            auto pkt = co_await sock->recv_from(sock, 300_ms);
            if (!pkt.has_value()) break;
            ++b_received;
        }
    });

    sim.schedule_after(80_ms, [&]() { sim.heal_all(); });
    sim.run_for(500_ms);

    CHECK(a_received == 1);
    CHECK(b_received == 1);
    CHECK(sim.network().stats().dropped_partition == 1);
    std::cout << "[PASS] test_asymmetric_partition_and_heal\n";
}

void test_crash_and_restart_lifecycle() {
    int boot_count = 0;
    int post_crash_ticks = 0;
    int pre_crash_ticks = 0;

    Sim sim(99);
    sim.register_host("worker", [&](HostContext& ctx) -> Task {
        const int my_boot = ++boot_count;
        for (int i = 0; i < 20; ++i) {
            co_await ctx.sleep(10_ms);
            if (my_boot == 1) ++pre_crash_ticks;
            else ++post_crash_ticks;
        }
    });

    sim.schedule_after(35_ms, [&]() { sim.crash("worker"); });
    sim.schedule_after(60_ms, [&]() { sim.restart("worker"); });
    sim.run_for(125_ms);

    CHECK(boot_count == 2);
    CHECK(pre_crash_ticks == 3);   // t=10, 20, 30ms before crash at 35ms
    CHECK(post_crash_ticks == 6);  // t=70, 80, 90, 100, 110, 120ms
    CHECK(sim.is_alive("worker"));
    std::cout << "[PASS] test_crash_and_restart_lifecycle\n";
}

void test_clock_drift_and_jump() {
    TimePoint observed_before = TimePoint::epoch();
    TimePoint observed_after = TimePoint::epoch();

    Sim sim(11);
    ClockModel fast_clock;
    fast_clock.drift_ppm = 1000; // +0.1% faster than true sim time

    sim.register_host("clock-node", [&](HostContext& ctx) -> Task {
        co_await ctx.sleep(1_s);
        observed_before = ctx.now();
        co_await ctx.sleep(1_s);
        observed_after = ctx.now();
    }, fast_clock);

    // Jump clock backward by 500ms at t=1.5s
    sim.schedule_after(1500_ms, [&]() { sim.jump_clock("clock-node", -500_ms); });
    sim.run_for(3_s);

    // At t=1s, +1000ppm => 1001ms
    CHECK(observed_before == TimePoint{Duration::milliseconds(1001).ns});
    // At t=2s, +1000ppm => 2002ms, minus 500ms jump => 1502ms
    CHECK(observed_after == TimePoint{Duration::milliseconds(1502).ns});
    std::cout << "[PASS] test_clock_drift_and_jump\n";
}

void test_bit_exact_replay_fingerprint() {
    auto run_once = [](uint64_t seed) -> uint64_t {
        Sim sim(seed);
        FaultConfig cfg;
        cfg.min_latency = 2_ms;
        cfg.max_latency = 25_ms;
        cfg.drop_rate = 0.15;
        cfg.dup_rate = 0.10;
        cfg.reorder_rate = 0.20;
        sim.set_fault_config(cfg);

        for (int id = 0; id < 4; ++id) {
            std::string name = "n" + std::to_string(id);
            sim.register_host(name, [id](HostContext& ctx) -> Task {
                auto sock = ctx.bind_udp(9000);
                for (int round = 0; round < 15; ++round) {
                    int dst = static_cast<int>(ctx.rng().range_u64(0, 3));
                    if (dst != id) {
                        sock->send_to("n" + std::to_string(dst), 9000,
                                      "msg-" + std::to_string(round));
                    }
                    auto pkt = co_await sock->recv_from(sock, 12_ms);
                    if (pkt.has_value()) {
                        ctx.log("got:" + pkt->payload);
                    }
                }
            });
        }
        sim.run_for(500_ms);
        return sim.trace().fingerprint();
    };

    const uint64_t fp1 = run_once(20261222ULL);
    const uint64_t fp2 = run_once(20261222ULL);
    const uint64_t fp3 = run_once(20261223ULL);

    CHECK(fp1 == fp2);
    CHECK(fp1 != fp3);
    std::cout << "[PASS] test_bit_exact_replay_fingerprint (hash=0x"
              << std::hex << fp1 << std::dec << ")\n";
}

} // namespace

int main() {
    test_rng_determinism_and_fork();
    test_virtual_time_fast_forward();
    test_asymmetric_partition_and_heal();
    test_crash_and_restart_lifecycle();
    test_clock_drift_and_jump();
    test_bit_exact_replay_fingerprint();

    if (g_failed == 0) {
        std::cout << "\nALL CORE TESTS PASSED.\n";
        return 0;
    }
    std::cerr << "\nFAILED CHECKS: " << g_failed << "\n";
    return 1;
}
