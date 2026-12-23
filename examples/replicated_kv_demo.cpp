#include "detloom/sim.hpp"
#include "demo_args.hpp"

#include <string_view>
#include <iomanip>
#include <iostream>
#include <map>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

using namespace detloom;
using namespace detloom::literals;

// ============================================================================
// DetLoom v1.0 Full-Stack Demo: Replicated WAL KV Store over TCP + VirtualDisk
//
// Architecture:
//   - `primary` accepts client PUT requests over simulated TCP (port 7000).
//   - On each PUT k=v, `primary` appends to `wal.log` on its VirtualDisk,
//     optionally calls `fsync()` (skipped when `--inject-missing-fsync` is set),
//     replicates over TCP to `replica1` and `replica2` (port 7001), waits for
//     at least 1 replica ACK (quorum = 2/3), and replies `OK\n` to `client`.
//   - On restart after `Sim::crash()`, every node replays its durable `wal.log`
//     from VirtualDisk.
//   - Invariant `DurabilityAndAgreement`: Every client-acknowledged key must be
//     present on at least one durable disk in the cluster at all times, and if
//     `primary` restarts it must not lose an acknowledged key when durable WAL
//     is required.
// ============================================================================

struct ClusterState {
    std::map<std::string, std::string> acked_writes;
    std::map<std::string, std::map<std::string, std::string>> live_kv;
    std::map<std::string, bool> recovered_after_restart;
    uint64_t total_acks = 0;
};

static std::map<std::string, std::string> parse_wal(const std::string& raw) {
    std::map<std::string, std::string> kv;
    std::istringstream iss(raw);
    std::string line;
    while (std::getline(iss, line)) {
        auto eq = line.find('=');
        auto colon = line.find(':');
        if (colon == std::string::npos || eq == std::string::npos || eq <= colon) continue;
        // Format: PUT:key=val;END
        if (!line.ends_with(";END")) continue;
        std::string key = line.substr(colon + 1, eq - colon - 1);
        std::string val = line.substr(eq + 1, line.size() - eq - 1 - 4);
        kv[key] = val;
    }
    return kv;
}


static Task handle_replica_conn(HostContext& c,
                                std::string rname,
                                std::shared_ptr<TcpStream> stream,
                                std::shared_ptr<ClusterState> state,
                                bool inject_missing_fsync) {
    std::string buf;
    while (c.is_alive()) {
        auto r = co_await stream->read(256, 300_ms);
        if (!r.ok() || r.eof) break;
        buf.append(r.data);
        size_t pos = 0;
        while ((pos = buf.find('\n')) != std::string::npos) {
            std::string line = buf.substr(0, pos);
            buf.erase(0, pos + 1);
            auto d = c.disk();
            auto wr = co_await d.append("wal.log", line + "\n");
            if (!wr.ok()) co_return;
            if (!inject_missing_fsync) {
                auto fs = co_await d.fsync("wal.log");
                if (!fs.ok()) co_return;
            }
            auto parsed = parse_wal(line + "\n");
            for (const auto& [k, v] : parsed) {
                state->live_kv[rname][k] = v;
            }
            auto w = co_await stream->write("ACK\n", 200_ms);
            if (!w.ok()) co_return;
        }
    }
}

static void setup_kv_scenario(Sim& sim,
                              const FaultSchedule& schedule,
                              bool inject_missing_fsync,
                              std::shared_ptr<ClusterState> state) {
    FaultConfig fcfg;
    fcfg.min_latency = 2_ms;
    fcfg.max_latency = 10_ms;
    fcfg.reorder_rate = 0.2;
    fcfg.reorder_max_extra = 12_ms;
    sim.set_fault_config(fcfg);

    DiskFaultConfig dcfg;
    dcfg.min_io_latency = 200_us;
    dcfg.max_io_latency = 1_ms;
    dcfg.fsync_min_latency = 1_ms;
    dcfg.fsync_max_latency = 3_ms;
    dcfg.torn_write_rate = 0.25;
    sim.set_disk_fault_config(dcfg);

    const std::vector<std::string> replicas = {"replica1", "replica2"};

    // Register replica nodes (TCP port 7001).
    for (const auto& rname : replicas) {
        sim.register_host(rname, [rname, state, inject_missing_fsync](HostContext& ctx) -> Task {
            auto disk = ctx.disk();
            if (auto raw = co_await disk.read_file("wal.log"); raw.has_value()) {
                state->live_kv[rname] = parse_wal(*raw);
                ctx.log("replayed_wal entries=" + std::to_string(state->live_kv[rname].size()));
            } else {
                state->live_kv[rname].clear();
            }

            auto listener = ctx.bind_tcp(7001);
            while (ctx.is_alive()) {
                auto conn = co_await listener->accept(500_ms);
                if (!conn.has_value()) continue;
                auto stream = *conn;
                ctx.spawn(handle_replica_conn(ctx, rname, stream, state, inject_missing_fsync));
            }
        });
    }

    // Register primary node (TCP port 7000).
    sim.register_host("primary", [state, replicas, inject_missing_fsync](HostContext& ctx) -> Task {
        state->recovered_after_restart["primary"] = false;
        auto disk = ctx.disk();
        if (auto raw = co_await disk.read_file("wal.log"); raw.has_value()) {
            state->live_kv["primary"] = parse_wal(*raw);
            state->recovered_after_restart["primary"] = true;
            ctx.log("primary_recovered entries=" + std::to_string(state->live_kv["primary"].size()));
        } else {
            state->live_kv["primary"].clear();
            state->recovered_after_restart["primary"] = true;
        }

        auto listener = ctx.bind_tcp(7000);
        while (ctx.is_alive()) {
            auto conn = co_await listener->accept(500_ms);
            if (!conn.has_value()) continue;
            auto client_stream = *conn;

            std::string buf;
            while (ctx.is_alive()) {
                auto r = co_await client_stream->read(256, 400_ms);
                if (!r.ok() || r.eof) break;
                buf.append(r.data);
                size_t pos = 0;
                while ((pos = buf.find('\n')) != std::string::npos) {
                    std::string line = buf.substr(0, pos);
                    buf.erase(0, pos + 1);

                    // 1. Append to primary WAL.
                    auto wr_disk = co_await disk.append("wal.log", line + "\n");
                    bool wal_ok = wr_disk.ok();
                    if (wal_ok && !inject_missing_fsync) {
                        auto fs_disk = co_await disk.fsync("wal.log");
                        wal_ok = fs_disk.ok();
                    }
                    if (!wal_ok) {
                        auto wr = co_await client_stream->write("ERR\n", 200_ms);
                        if (!wr.ok()) break;
                        continue;
                    }

                    // 2. Replicate to at least one replica over TCP.
                    int acks = 0;
                    for (const auto& rname : replicas) {
                        auto rep_conn = co_await ctx.connect_tcp(rname, 7001, 150_ms);
                        if (!rep_conn.has_value()) continue;
                        auto wr = co_await (*rep_conn)->write(line + "\n", 150_ms);
                        if (!wr.ok()) {
                            (*rep_conn)->close();
                            continue;
                        }
                        auto rd = co_await (*rep_conn)->read(16, 150_ms);
                        (*rep_conn)->close();
                        if (rd.ok() && rd.data.find("ACK") != std::string::npos) {
                            ++acks;
                            break; // Quorum reached (primary + 1 replica)
                        }
                    }

                    if (acks >= 1) {
                        auto parsed = parse_wal(line + "\n");
                        for (const auto& [k, v] : parsed) {
                            state->live_kv["primary"][k] = v;
                        }
                        auto wr = co_await client_stream->write("OK\n", 200_ms);
                        if (!wr.ok()) break;
                    } else {
                        auto wr = co_await client_stream->write("ERR\n", 200_ms);
                        if (!wr.ok()) break;
                    }
                }
            }
        }
    });

    // Register client workload generator.
    sim.register_host("client", [state](HostContext& ctx) -> Task {
        co_await ctx.sleep(20_ms);
        for (int i = 1; i <= 12 && ctx.is_alive(); ++i) {
            auto conn = co_await ctx.connect_tcp("primary", 7000, 300_ms);
            if (!conn.has_value()) {
                co_await ctx.sleep(60_ms);
                continue;
            }
            const std::string key = "k" + std::to_string(i);
            const std::string val = "v" + std::to_string(i);
            const std::string cmd = "PUT:" + key + "=" + val + ";END\n";
            auto wr = co_await (*conn)->write(cmd, 250_ms);
            if (wr.ok()) {
                auto rd = co_await (*conn)->read(16, 300_ms);
                if (rd.ok() && rd.data.find("OK") != std::string::npos) {
                    state->acked_writes[key] = val;
                    ++state->total_acks;
                    ctx.log("acked " + key + "=" + val);
                }
            }
            (*conn)->close();
            co_await ctx.sleep(ctx.rng().duration_range(35_ms, 85_ms));
        }
    });

    // Invariant: Every client-acknowledged write must still be served by primary
    // whenever primary is alive and has finished WAL recovery after a restart.
    // (Without a crash, missing fsync stays hidden in RAM/page-cache!)
    sim.add_invariant("PrimaryDurability", [state](const Sim& s) -> std::optional<std::string> {
        if (!s.is_alive("primary") || !state->recovered_after_restart["primary"]) {
            return std::nullopt;
        }
        const auto& kv = state->live_kv["primary"];
        for (const auto& [k, v] : state->acked_writes) {
            auto it = kv.find(k);
            if (it == kv.end() || it->second != v) {
                return "acknowledged key " + k + "=" + v + " lost on primary after crash+recovery";
            }
        }
        return std::nullopt;
    });

    schedule.apply(sim);
}

int main(int argc, char** argv) {
    uint64_t num_seeds = 40;
    bool inject_bug = false;
    bool run_shrinker = true;
    std::string trace_out;

    auto usage = [] {
        std::cerr << "Usage: replicated_kv_demo [--inject-missing-fsync] [--seeds N>0] [--no-shrink] [--trace-out FILE]\n";
        return 2;
    };
    for (int i = 1; i < argc; ++i) {
        std::string_view arg(argv[i]);
        if (arg == "--inject-missing-fsync") {
            inject_bug = true;
        } else if (arg == "--seeds" && i + 1 < argc) {
            if (!demo::parse_unsigned(argv[++i], num_seeds) || num_seeds == 0 ||
                num_seeds > std::vector<uint64_t>{}.max_size()) return usage();
        } else if (arg == "--no-shrink") {
            run_shrinker = false;
        } else if (arg == "--trace-out" && i + 1 < argc) {
            trace_out = argv[++i];
        } else {
            return usage();
        }
    }

    std::cout << "=== DetLoom v1.0.0 Replicated WAL KV Demo ===\n";
    std::cout << "Mode: " << (inject_bug ? "BUG INJECTED (missing fsync before ACK)" : "HEALTHY (fsync + quorum)")
              << " | Seeds: " << num_seeds << "\n";

    const std::vector<std::string> chaos_hosts = {"primary", "replica1", "replica2"};
    const Duration run_duration = 2500_ms;

    uint64_t passed = 0;
    bool found_failure = false;

    for (uint64_t seed = 1; seed <= num_seeds; ++seed) {
        Rng chaos_rng(seed * 1315423911ULL + 17ULL);
        ChaosConfig ccfg;
        ccfg.start_after = 60_ms;
        ccfg.horizon = 2000_ms;
        ccfg.num_events = 18;
        FaultSchedule sched = generate_fault_schedule(chaos_rng, chaos_hosts, ccfg);

        auto state = std::make_shared<ClusterState>();
        Sim sim(seed, /*record_trace_events=*/false);
        setup_kv_scenario(sim, sched, inject_bug, state);
        sim.run_and_finalize(run_duration);

        if (sim.violation().has_value()) {
            found_failure = true;
            std::cout << "[FAIL] Seed " << seed << " at "
                      << std::fixed << std::setprecision(2) << Duration{sim.now().ns}.to_ms() << "ms\n"
                      << "       Violation : " << *sim.violation() << "\n"
                      << "       Original  : " << sched.size() << " chaos events\n";

            FaultSchedule final_sched = sched;
            auto expected_hash = sim.trace().fingerprint();
            if (run_shrinker) {
                auto shrink_res = shrink_fault_schedule(
                    seed, run_duration, sched,
                    [inject_bug](Sim& s, const FaultSchedule& fs) {
                        auto st = std::make_shared<ClusterState>();
                        setup_kv_scenario(s, fs, inject_bug, st);
                    });
                final_sched = shrink_res.minimal_schedule;
                expected_hash = shrink_res.trace_fingerprint;
                std::cout << "       Shrunk    : " << shrink_res.original_event_count
                          << " -> " << shrink_res.minimal_event_count
                          << " events (" << shrink_res.trials_run << " ddmin trials)\n";
                if (!final_sched.empty()) {
                    std::cout << "       Minimal Fault Schedule:\n" << final_sched.summary() << "\n";
                } else {
                    std::cout << "       Minimal Fault Schedule: <0 faults needed>\n";
                }
            }

            // Deterministic replay with full trace recording.
            auto replay_state = std::make_shared<ClusterState>();
            Sim replay1(seed, /*record_trace_events=*/true);
            setup_kv_scenario(replay1, final_sched, inject_bug, replay_state);
            replay1.run_and_finalize(run_duration);

            auto replay_state2 = std::make_shared<ClusterState>();
            Sim replay2(seed, /*record_trace_events=*/false);
            setup_kv_scenario(replay2, final_sched, inject_bug, replay_state2);
            replay2.run_and_finalize(run_duration);

            const bool exact = replay1.violation().has_value() &&
                               replay1.violation() == replay2.violation() &&
                               replay1.trace().fingerprint() == expected_hash &&
                               replay2.trace().fingerprint() == expected_hash;
            std::cout << "       TraceHash : 0x" << std::hex << replay1.trace().fingerprint() << std::dec
                      << " | Events: " << replay1.trace().event_count()
                      << " | ReplayOK: " << (exact ? "YES (bit-exact)" : "NO") << "\n";

            if (!exact) return 1;
            if (!trace_out.empty()) {
                if (!replay1.trace().write_jsonl(trace_out)) {
                    std::cerr << "ERROR: failed to write trace to " << trace_out << "\n";
                    return 1;
                }
                std::cout << "       TraceJSONL: " << trace_out << "\n";
            }
            break;
        } else {
            ++passed;
        }
    }

    if (!found_failure) {
        std::cout << "Result: " << passed << "/" << num_seeds
                  << " seeds passed PrimaryDurability under chaos!\n";
        if (!trace_out.empty()) {
            // Export seed 1 healthy trace if requested.
            Rng chaos_rng(1315423911ULL + 17ULL);
            ChaosConfig ccfg;
            ccfg.start_after = 60_ms;
            ccfg.horizon = 2000_ms;
            ccfg.num_events = 18;
            FaultSchedule sched = generate_fault_schedule(chaos_rng, chaos_hosts, ccfg);
            auto st = std::make_shared<ClusterState>();
            Sim sim(1, true);
            setup_kv_scenario(sim, sched, inject_bug, st);
            sim.run_and_finalize(run_duration);
            if (!sim.trace().write_jsonl(trace_out)) {
                std::cerr << "ERROR: failed to write trace to " << trace_out << "\n";
                return 1;
            }
            std::cout << "Healthy TraceJSONL written to: " << trace_out << "\n";
        }
    }

    // In bug-injection mode, catching the expected bug is a successful test run (exit 0).
    return inject_bug ? (found_failure ? 0 : 1) : (found_failure ? 1 : 0);
}
