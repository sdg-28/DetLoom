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

static void test_framed_rpc_roundtrip_and_decoder() {
    Sim sim(801, false);
    TcpConfig tcfg;
    tcfg.max_segment_bytes = 7; // Force fragmented reads across header and body boundaries.
    sim.set_tcp_config(tcfg);

    std::vector<rpc::RpcMessage> received;
    sim.register_host("server", [&](HostContext& ctx) -> Task {
        auto listener = ctx.bind_tcp(7000);
        auto conn = co_await listener->accept(1_s);
        CHECK(conn.has_value());
        rpc::FrameDecoder dec;
        while (received.size() < 2) {
            auto r = co_await (*conn)->read(11, 1_s);
            CHECK(r.error == TcpError::Ok);
            dec.feed(r.data);
            while (auto msg = dec.next_rpc()) {
                received.push_back(std::move(*msg));
            }
        }
    });
    sim.register_host("client", [](HostContext& ctx) -> Task {
        auto conn = co_await ctx.connect_tcp("server", 7000, 1_s);
        CHECK(conn.has_value());
        rpc::RpcMessage m1{42, 1001, "hello_framed_rpc"};
        rpc::RpcMessage m2{99, 1002, std::string(128, 'Z')};
        auto w1 = co_await rpc::send_rpc(*conn, m1, 1_s);
        auto w2 = co_await rpc::send_rpc(*conn, m2, 1_s);
        CHECK(w1.error == TcpError::Ok && w2.error == TcpError::Ok);
    });
    sim.run_for(2_s);

    CHECK(received.size() == 2);
    CHECK(received[0].method == 42 && received[0].request_id == 1001 && received[0].body == "hello_framed_rpc");
    CHECK(received[1].method == 99 && received[1].request_id == 1002 && received[1].body == std::string(128, 'Z'));
    std::cout << "[PASS] test_framed_rpc_roundtrip_and_decoder\n";
}


static void test_heavy_tail_latency_distribution_and_determinism() {
    LatencyDistribution dist;
    dist.base_min = 1_ms;
    dist.base_max = 3_ms;
    dist.tail_probability = 0.05;
    dist.tail_min = 100_ms;
    dist.tail_max = 300_ms;
    dist.tail_skew_power = 2;

    Rng r1(12345);
    Rng r2(12345);
    size_t spikes = 0;
    for (int i = 0; i < 1000; ++i) {
        const Duration d1 = sample_latency_dist(r1, dist);
        const Duration d2 = sample_latency_dist(r2, dist);
        CHECK(d1 == d2);
        if (d1 >= 100_ms) {
            CHECK(d1 <= 300_ms);
            ++spikes;
        } else {
            CHECK(d1 >= 1_ms && d1 <= 3_ms);
        }
    }
    CHECK(spikes >= 15 && spikes <= 100);
    std::cout << "[PASS] test_heavy_tail_latency_distribution_and_determinism (spikes=" << spikes << "/1000)\n";
}


static void test_fault_profiles_and_seed_corpus_roundtrip() {
    auto wan = FaultProfile::wan_jitter();
    auto disk_p = FaultProfile::slow_disk_tail();
    CHECK(wan.network.latency_dist.has_value());
    CHECK(disk_p.disk.fsync_latency_dist.has_value());

    const auto corpus_path = std::filesystem::temp_directory_path() / "detloom_test_corpus.txt";
    struct TempGuard {
        std::filesystem::path p;
        ~TempGuard() { std::error_code ec; std::filesystem::remove(p, ec); }
    } guard{corpus_path};

    const std::vector<uint64_t> seeds = {3, 17, 42};
    CHECK(save_seed_corpus(corpus_path.string(), seeds));
    {
        std::ofstream append(corpus_path, std::ios::app);
        append << "-5\n123abc\ngarbage\n# comment\n";
    }
    auto loaded = load_seed_corpus(corpus_path.string());
    CHECK(loaded == seeds);

    // Verify apply_profile() updates disks of ALREADY-registered hosts.
    {
        Sim dsim(909, false);
        dsim.register_host("db", [](HostContext&) -> Task { co_return; });
        apply_profile(dsim, FaultProfile::slow_disk_tail());
        auto* d = dsim.host_disk("db");
        CHECK(d != nullptr && d->fault_config().fsync_latency_dist.has_value());
    }

    // Verify malformed RPC frame sets malformed() flag distinctly from incomplete buffering.
    {
        rpc::FrameDecoder dec;
        dec.feed(rpc::encode_frame("short"));
        auto m = dec.next_rpc();
        CHECK(!m.has_value() && dec.malformed() && dec.has_error());
    }

    // Verify null-stream write_frame returns BrokenPipe safely without crashing.
    {
        auto wf = rpc::write_frame(nullptr, "hello");
        CHECK(wf.await_ready());
        CHECK(wf.await_resume().error == TcpError::BrokenPipe);
    }

    // Verify overflow-free sampling for huge multi-day tail spans.
    {
        LatencyDistribution huge;
        huge.base_min = 1_ms;
        huge.base_max = 2_ms;
        huge.tail_probability = 1.0;
        huge.tail_min = 1_s;
        huge.tail_max = Duration::seconds(86400);
        huge.tail_skew_power = 2;
        Rng hr(7);
        const Duration hd = sample_latency_dist(hr, huge);
        CHECK(hd >= huge.tail_min && hd <= huge.tail_max);
    }

    auto scenario = [](Sim& sim) {
        apply_profile(sim, FaultProfile::clean_lan());
        sim.add_invariant("only_17_fails", [](const Sim& s) -> std::optional<std::string> {
            if (s.seed() == 17 && s.now() >= (TimePoint::epoch() + 10_ms)) {
                return "expected failure";
            }
            return std::nullopt;
        });
        sim.register_host("h", [](HostContext& ctx) -> Task { co_await ctx.sleep(20_ms); });
    };
    auto res = replay_seed_corpus(loaded, 50_ms, scenario, 2, true);
    CHECK(res.seeds_run == 3 && res.seeds_passed == 2);
    CHECK(res.failures.size() == 1 && res.failures[0].seed == 17);
    CHECK(res.determinism_ok);
    std::cout << "[PASS] test_fault_profiles_and_seed_corpus_roundtrip\n";
}


int main() {
    test_framed_rpc_roundtrip_and_decoder();
    test_heavy_tail_latency_distribution_and_determinism();
    test_fault_profiles_and_seed_corpus_roundtrip();
    std::cout << "tests/test_rpc_profiles.cpp: " << 3 << " tests passed.\n";
    return 0;
}
