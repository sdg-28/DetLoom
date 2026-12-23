#include "nuraft_detloom_adapter.hpp"

#include <charconv>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iomanip>
#include <iostream>
#include <memory>
#include <limits>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

using namespace detloom;
using namespace detloom_nuraft;

namespace {

struct ShowcaseOptions {
    std::string mode = "chaos"; // "chaos" | "replay" | "missing-fsync"
    uint64_t seed_start = 1;
    uint64_t num_seeds = 40;
    size_t threads = 1;
    int32_t nodes = 5;
    int32_t max_append_size = 1;
    int64_t duration_ms = 8000;
    bool shrink = true;
    bool expect_bug = false;
    bool verbose = false;
    std::string trace_out;
};

void print_usage(const char* prog) {
    std::cout
        << "DetLoom Real-World Showcase: Unmodified eBay/NuRaft Deterministic Simulation\n\n"
        << "Usage: " << prog << " [options]\n"
        << "  --mode <chaos|replay|missing-fsync>  Execution mode (default: chaos)\n"
        << "  --seed <N>                           Starting seed / replay seed (default: 1)\n"
        << "  --seeds <N>                          Number of seeds in chaos mode (default: 40)\n"
        << "  --threads <N>                        Worker threads for campaign (default: 1)\n"
        << "  --nodes <N>                          Cluster size (default: 5)\n"
        << "  --max-append-size <N>                NuRaft max_append_size (default: 1)\n"
        << "  --duration-ms <N>                    Virtual simulation horizon ms (default: 8000)\n"
        << "  --no-shrink                          Skip ddmin fault schedule shrinking\n"
        << "  --trace-out <path.jsonl>             Export minimized failing trace to JSONL\n"
        << "  --expect-bug                         Exit 0 if RaftStateMachineSafety is reproduced\n"
        << "  --verbose                            Print NuRaft INFO/WARN logs to stderr\n"
        << "  -h, --help                           Show this help\n";
}

template <typename T>
bool parse_int_strict(std::string_view sv, T& out) {
    if (sv.empty()) return false;
    T parsed = 0;
    const char* begin = sv.data();
    const char* end = sv.data() + sv.size();
    auto res = std::from_chars(begin, end, parsed);
    if (res.ec != std::errc{} || res.ptr != end) {
        return false;
    }
    out = parsed;
    return true;
}

bool parse_args(int argc, char** argv, ShowcaseOptions& opt) {
    for (int i = 1; i < argc; ++i) {
        std::string_view arg(argv[i]);
        auto next_val = [&](std::string_view& out) -> bool {
            if (i + 1 >= argc) return false;
            out = argv[++i];
            return true;
        };
        std::string_view val;
        if (arg == "-h" || arg == "--help") {
            print_usage(argv[0]);
            std::exit(0);
        } else if (arg == "--mode" && next_val(val)) {
            if (val != "chaos" && val != "replay" && val != "missing-fsync") {
                std::cerr << "Invalid --mode: " << val
                          << " (expected chaos, replay, or missing-fsync)\n";
                return false;
            }
            opt.mode = std::string(val);
        } else if (arg == "--seed" && next_val(val)) {
            if (!parse_int_strict(val, opt.seed_start)) {
                std::cerr << "Invalid --seed value: " << val << "\n";
                return false;
            }
        } else if (arg == "--seeds" && next_val(val)) {
            if (!parse_int_strict(val, opt.num_seeds) || opt.num_seeds == 0) {
                std::cerr << "Invalid --seeds value (must be >= 1): " << val << "\n";
                return false;
            }
        } else if (arg == "--threads" && next_val(val)) {
            uint64_t t = 0;
            if (!parse_int_strict(val, t) || t == 0 || t > std::numeric_limits<size_t>::max()) {
                std::cerr << "Invalid --threads value (must be >= 1): " << val << "\n";
                return false;
            }
            opt.threads = static_cast<size_t>(t);
        } else if (arg == "--nodes" && next_val(val)) {
            if (!parse_int_strict(val, opt.nodes) || opt.nodes < 1) {
                std::cerr << "Invalid --nodes value (must be >= 1): " << val << "\n";
                return false;
            }
        } else if (arg == "--max-append-size" && next_val(val)) {
            if (!parse_int_strict(val, opt.max_append_size) || opt.max_append_size < 1) {
                std::cerr << "Invalid --max-append-size value (must be >= 1): " << val << "\n";
                return false;
            }
        } else if (arg == "--duration-ms" && next_val(val)) {
            if (!parse_int_strict(val, opt.duration_ms) || opt.duration_ms < 1) {
                std::cerr << "Invalid --duration-ms value (must be >= 1): " << val << "\n";
                return false;
            }
        } else if (arg == "--no-shrink") {
            opt.shrink = false;
        } else if (arg == "--expect-bug") {
            opt.expect_bug = true;
        } else if (arg == "--verbose") {
            opt.verbose = true;
        } else if (arg == "--trace-out" && next_val(val)) {
            if (val.empty()) {
                std::cerr << "--trace-out path must not be empty\n";
                return false;
            }
            opt.trace_out = std::string(val);
        } else {
            std::cerr << "Unknown or incomplete argument: " << arg << "\n";
            return false;
        }
    }
    if (opt.num_seeds - 1 > std::numeric_limits<uint64_t>::max() - opt.seed_start ||
        opt.num_seeds > std::vector<uint64_t>{}.max_size() ||
        opt.duration_ms > std::numeric_limits<int64_t>::max() / 1'000'000 ||
        opt.nodes == std::numeric_limits<int32_t>::max()) {
        std::cerr << "Invalid campaign range or duration\n";
        return false;
    }
    return true;
}

bool expected_failure(std::string_view reason) {
    return reason.starts_with("RaftStateMachineSafety:");
}

Task client_workload_driver(HostContext& ctx, std::shared_ptr<ClusterEnv> env) {
    uint64_t write_seq = 1;
    while (ctx.is_alive()) {
        co_await ctx.sleep(Duration::milliseconds(
            static_cast<int64_t>(ctx.rng().range_u64(12, 30))));
        if (!ctx.is_alive()) break;

        // Submit a KV write to every node currently believing it is leader
        // (including stale/partitioned leaders, matching real client retries).
        for (const auto& [node_id, srv] : env->active_servers) {
            if (!srv || !srv->is_leader()) continue;
            const std::string key = "k" + std::to_string((write_seq - 1) % 3);
            const std::string val = "v" + std::to_string(write_seq) + "_n" +
                                    std::to_string(node_id) + "_t" +
                                    std::to_string(srv->get_term());
            const std::string cmd = key + "=" + val;

            auto buf = nuraft::buffer::alloc(cmd.size());
            std::memcpy(buf->data_begin(), cmd.data(), cmd.size());
            buf->pos(0);

            std::vector<nuraft::ptr<nuraft::buffer>> batch;
            batch.push_back(buf);
            auto res = srv->append_entries(batch);
            ++env->total_client_writes_submitted;
            ++write_seq;

            if (res) {
                res->when_ready(
                    [env, cmd, node_id](nuraft::cmd_result<nuraft::ptr<nuraft::buffer>>& r,
                                        nuraft::ptr<std::exception>& err) {
                        if (!err && r.get_accepted() &&
                            r.get_result_code() == nuraft::cmd_result_code::OK) {
                            ++env->total_client_writes_acked;
                            env->sim.trace().record(
                                env->sim.now(), TraceKind::Note, "client",
                                "n" + std::to_string(node_id), "ACK " + cmd);
                        }
                    });
            }
        }
    }
    co_return;
}

FaultSchedule build_chaos_schedule(uint64_t seed, int32_t num_nodes,
                                   int64_t duration_ms, bool missing_fsync_mode) {
    Rng rng(seed ^ 0x9E3779B97F4A7C15ULL);
    std::vector<std::string> hosts;
    for (int32_t i = 1; i <= num_nodes; ++i) {
        hosts.push_back("n" + std::to_string(i));
    }

    if (duration_ms <= 221) return {};
    if (missing_fsync_mode) {
        ChaosConfig chaos;
        chaos.start_after = Duration::milliseconds(220);
        chaos.horizon = Duration::milliseconds(duration_ms - std::min<int64_t>(500, (duration_ms - 220) / 2));
        chaos.num_events = 26;
        chaos.crash_weight = 0.70;
        chaos.partition_weight = 0.15;
        chaos.oneway_partition_ratio = 0.25;
        chaos.heal_weight = 0.15;
        chaos.clock_jump_weight = 0.0;
        chaos.min_restart_delay = Duration::milliseconds(60);
        chaos.max_restart_delay = Duration::milliseconds(180);
        return generate_fault_schedule(rng, hosts, chaos);
    }

    // Jepsen-style shifting quorum/group network partition nemesis using DetLoom's atomic
    // FaultAction::PartitionGroup (so ddmin shrinks whole quorum cuts in a few seconds!).
    auto join_csv = [](const std::vector<std::string>& v, size_t b, size_t e) {
        std::string out;
        for (size_t i = b; i < e; ++i) {
            if (i > b) out.push_back(',');
            out.append(v[i]);
        }
        return out;
    };

    FaultSchedule sched;
    int64_t t_ms = 220;
    const int64_t end_ms = duration_ms - std::min<int64_t>(700, (duration_ms - 220) / 2);

    while (t_ms < end_ms) {
        const TimePoint at = TimePoint::epoch() + Duration::milliseconds(t_ms);
        const uint64_t action_roll = rng.range_u64(0, 99);

        if (action_roll < 74) {
            std::vector<std::string> shuffled = hosts;
            for (size_t i = shuffled.size(); i > 1; --i) {
                const size_t j = static_cast<size_t>(rng.range_u64(0, i - 1));
                std::swap(shuffled[i - 1], shuffled[j]);
            }
            const size_t cut = static_cast<size_t>(
                rng.range_u64(1, std::max<size_t>(1, shuffled.size() / 2)));
            const int64_t flags = rng.chance(0.18) ? 1 : 0; // bit0=oneway, bit1=0 (atomic shift)
            sched.events.push_back(FaultEvent{
                at,
                FaultAction::PartitionGroup,
                join_csv(shuffled, 0, cut),
                join_csv(shuffled, cut, shuffled.size()),
                flags
            });
            t_ms += static_cast<int64_t>(rng.range_u64(300, 580));
        } else if (action_roll < 86) {
            // Brief global heal epoch so new leaders replicate & expose any split-commit.
            sched.events.push_back(FaultEvent{at, FaultAction::HealAll, "*", "*", 0});
            t_ms += static_cast<int64_t>(rng.range_u64(140, 260));
        } else if (action_roll < 94) {
            // Pause one node (GC / SIGSTOP gray failure).
            const std::string victim = hosts[static_cast<size_t>(rng.range_u64(0, hosts.size() - 1))];
            const int64_t dur = static_cast<int64_t>(rng.range_u64(120, 280));
            sched.events.push_back(FaultEvent{
                at, FaultAction::PauseHost, victim, {}, std::min(dur, duration_ms - t_ms - 1) * 1'000'000LL
            });
            t_ms += static_cast<int64_t>(rng.range_u64(160, 340));
        } else {
            // Crash + restart one node.
            const std::string victim = hosts[static_cast<size_t>(rng.range_u64(0, hosts.size() - 1))];
            const int64_t down_ms = static_cast<int64_t>(rng.range_u64(150, 320));
            sched.events.push_back(FaultEvent{at, FaultAction::CrashHost, victim, {}, 0});
            sched.events.push_back(FaultEvent{
                TimePoint::epoch() + Duration::milliseconds(std::min(duration_ms - 1, t_ms + down_ms)),
                FaultAction::RestartHost, victim, {}, 0
            });
            t_ms += static_cast<int64_t>(rng.range_u64(200, 380));
        }
    }

    // Final heal so divergent commits propagate and get caught immediately.
    sched.events.push_back(FaultEvent{
        TimePoint::epoch() + Duration::milliseconds(end_ms),
        FaultAction::HealAll, "*", "*", 0
    });
    sched.sort();
    return sched;
}

std::shared_ptr<ClusterEnv> setup_nuraft_scenario(Sim& sim,
                                                  const ShowcaseOptions& opt,
                                                  const FaultSchedule& schedule) {
    const bool durable_fsync = (opt.mode != "missing-fsync");

    FaultConfig net_cfg;
    if (durable_fsync) {
        net_cfg.min_latency = Duration::milliseconds(2);
        net_cfg.max_latency = Duration::milliseconds(10);
        net_cfg.drop_rate = 0.01;
        net_cfg.dup_rate = 0.0;
        net_cfg.reorder_rate = 0.12;
        net_cfg.reorder_max_extra = Duration::milliseconds(18);
    } else {
        net_cfg.min_latency = Duration::milliseconds(2);
        net_cfg.max_latency = Duration::milliseconds(12);
        net_cfg.drop_rate = 0.01;
        net_cfg.dup_rate = 0.0;
        net_cfg.reorder_rate = 0.05;
        net_cfg.reorder_max_extra = Duration::milliseconds(15);
    }
    sim.set_fault_config(net_cfg);

    DiskFaultConfig disk_cfg;
    disk_cfg.torn_write_rate = durable_fsync ? 0.0 : 0.50;
    disk_cfg.crash_reorder_rate = durable_fsync ? 0.0 : 0.50;
    sim.set_disk_fault_config(disk_cfg);

    auto env = std::make_shared<ClusterEnv>(sim);

    std::vector<std::pair<int32_t, std::string>> members;
    for (int32_t i = 1; i <= opt.nodes; ++i) {
        members.emplace_back(i, "n" + std::to_string(i));
    }

    NuRaftClusterConfig cluster_cfg;
    cluster_cfg.num_nodes = opt.nodes;
    cluster_cfg.max_append_size = opt.max_append_size;
    cluster_cfg.durable_fsync = durable_fsync;
    cluster_cfg.verbose = opt.verbose;

    for (const auto& [id, name] : members) {
        sim.register_host(name, [id, members, env, cluster_cfg](HostContext& ctx) {
            return run_nuraft_node(ctx, id, members, env, cluster_cfg);
        });
    }

    sim.register_host("client", [env](HostContext& ctx) {
        return client_workload_driver(ctx, env);
    });

    sim.expect_sometimes("nuraft_leader_elected");
    sim.expect_sometimes("nuraft_app_commit");

    sim.add_invariant("AdapterError", [env](const Sim&) { return env->storage_errors.adapter_error; });
    sim.add_invariant("RaftElectionSafety", [env](const Sim&) -> std::optional<std::string> {
        return env->election_violation;
    });
    sim.add_invariant("RaftStateMachineSafety", [env](const Sim&) -> std::optional<std::string> {
        return env->safety_violation;
    });

    sim.add_final_invariant("Workload", [env](Sim& run) -> std::optional<std::string> {
        if (env->storage_errors.disk_fault) run.mark_inconclusive(*env->storage_errors.disk_fault);
        else if (!env->total_commits) run.mark_inconclusive("no application commits");
        return std::nullopt;
    });
    schedule.apply(sim);
    return env;
}

} // namespace

int main(int argc, char** argv) {
    // Disable NuRaft's internal wall-clock peer::reconn_backoff_ timer for 100% deterministic replay.
    nuraft::debugging_options::get_instance().disable_reconn_backoff_.store(true);

    ShowcaseOptions opt;
    if (!parse_args(argc, argv, opt)) {
        print_usage(argv[0]);
        return 2;
    }

    const bool missing_fsync_mode = (opt.mode == "missing-fsync");
    const Duration horizon = Duration::milliseconds(opt.duration_ms);

    if (opt.mode == "replay") {
        const FaultSchedule sched =
            build_chaos_schedule(opt.seed_start, opt.nodes, opt.duration_ms, false);

        Sim sim1(opt.seed_start, /*record_trace_events=*/!opt.trace_out.empty());
        auto env1 = setup_nuraft_scenario(sim1, opt, sched);
        (void)sim1.run_and_finalize(horizon);
        const uint64_t fp1 = sim1.trace().fingerprint();

        Sim sim2(opt.seed_start, /*record_trace_events=*/false);
        auto env2 = setup_nuraft_scenario(sim2, opt, sched);
        (void)sim2.run_and_finalize(horizon);
        const uint64_t fp2 = sim2.trace().fingerprint();

        const bool matched = fp1 == fp2 && sim1.violation() == sim2.violation() &&
            sim1.now() == sim2.now() && sim1.coverage_counts() == sim2.coverage_counts() &&
            sim1.inconclusive_reason() == sim2.inconclusive_reason();
        std::cout << "=== DetLoom x eBay/NuRaft Replay (seed=" << opt.seed_start << ") ===\n";
        std::cout << "  Elections: " << env1->leader_elections
                  << " | Writes submitted: " << env1->total_client_writes_submitted
                  << " | App commits: " << env1->total_commits << "\n";
        std::cout << "  Determinism check: fp1=0x" << std::hex << fp1
                  << " fp2=0x" << fp2 << std::dec
                  << (matched ? " [REPLAY MATCH]" : " [MISMATCH!]") << "\n";

        if (sim1.violation()) {
            std::cout << "  VIOLATION @ " << std::fixed << std::setprecision(2)
                      << (sim1.now() - TimePoint::epoch()).to_ms() << "ms: " << *sim1.violation() << "\n";
        } else if (sim1.inconclusive_reason()) {
            std::cout << "  Status: INCONCLUSIVE (" << *sim1.inconclusive_reason() << ")\n";
        } else {
            std::cout << "  Status: PASSED (no violation on this seed)\n";
        }

        if (!opt.trace_out.empty()) {
            if (!sim1.trace().write_jsonl(opt.trace_out)) {
                std::cerr << "Failed to write JSONL trace to: " << opt.trace_out << "\n";
                return 2;
            }
            std::cout << "  Wrote JSONL trace to: " << opt.trace_out << "\n";
        }

        if (!matched) return 3;
        if (sim1.inconclusive_reason()) return 1;
        if (opt.expect_bug) return sim1.violation() && expected_failure(*sim1.violation()) ? 0 : 1;
        return sim1.violation().has_value() ? 1 : 0;
    }

    // Chaos / missing-fsync multi-seed campaign.
    std::cout << "=== DetLoom Real-World DST Showcase: Unmodified eBay/NuRaft ===\n"
              << "  Mode: " << opt.mode << " | Nodes: " << opt.nodes
              << " | max_append_size: " << opt.max_append_size
              << " | Seeds: " << opt.seed_start << ".." << (opt.seed_start + opt.num_seeds - 1)
              << " | Threads: " << opt.threads << "\n";

    CampaignConfig camp;
    camp.base_seed = opt.seed_start;
    camp.num_seeds = opt.num_seeds;
    camp.run_duration = horizon;
    camp.threads = opt.threads;
    camp.stop_on_first_failure = true;

    CampaignResult summary = run_campaign(camp, [&](Sim& sim) {
        const FaultSchedule sched =
            build_chaos_schedule(sim.seed(), opt.nodes, opt.duration_ms, missing_fsync_mode);
        (void)setup_nuraft_scenario(sim, opt, sched);
    });

    std::cout << "  Completed " << summary.seeds_run << " seeds: "
              << summary.seeds_passed << " passed, " << summary.failures.size() << " failed";
    if (!summary.inconclusive_seeds.empty()) {
        std::cout << ", " << summary.inconclusive_seeds.size() << " inconclusive";
    }
    std::cout << "\n";

    if (!summary.determinism_ok) {
        std::cerr << "Campaign replay mismatch\n";
        return 3;
    }
    if (summary.failures.empty()) {
        if (!summary.all_passed() || !summary.all_coverage_met()) {
            std::cerr << "INCONCLUSIVE: insufficient workload coverage\n";
            return 1;
        }
        std::cout << "  No violations found in " << summary.seeds_run << " seeds.\n";
        return opt.expect_bug ? 1 : 0;
    }

    const CampaignFailure& fail = summary.failures.front();
    std::cout << (missing_fsync_mode ? "\n[INJECTED DURABILITY FAULT]\n" : "\n[INVARIANT VIOLATION IN SIMULATION]\n")
              << "  Failing seed : " << fail.seed << "\n"
              << "  Failed at    : " << std::fixed << std::setprecision(2)
              << (fail.failed_at - TimePoint::epoch()).to_ms() << " ms (virtual time)\n"
              << "  Fingerprint  : 0x" << std::hex << fail.trace_fingerprint << std::dec << "\n"
              << "  Violation    : " << fail.reason << "\n";

    // Replay the failing seed twice to verify bit-for-bit determinism.
    const FaultSchedule orig_sched =
        build_chaos_schedule(fail.seed, opt.nodes, opt.duration_ms, missing_fsync_mode);
    Sim verify_sim(fail.seed, /*record_trace_events=*/false);
    (void)setup_nuraft_scenario(verify_sim, opt, orig_sched);
    (void)verify_sim.run_and_finalize(horizon);
    const uint64_t verify_fp = verify_sim.trace().fingerprint();
    const bool verified = verify_fp == fail.trace_fingerprint &&
        verify_sim.violation() == fail.reason && verify_sim.now() == fail.failed_at;
    std::cout << "  Replay check : 0x" << std::hex << verify_fp << std::dec
              << (verified
                      ? " [REPLAY MATCH]"
                      : " [REPLAY MISMATCH!]")
              << "\n";

    if (!verified) {
        return 3;
    }

    if (!expected_failure(fail.reason)) {
        std::cerr << "Unexpected invariant, expected RaftStateMachineSafety\n";
        return 1;
    }
    auto expected_fp = fail.trace_fingerprint;
    auto expected_reason = fail.reason;
    auto expected_at = fail.failed_at;
    FaultSchedule final_sched = orig_sched;
    if (opt.shrink) {
        std::cout << "\n[SHRINKING FAULT SCHEDULE WITH ddmin...]\n";
        ShrinkResult shrunk = shrink_fault_schedule(
            fail.seed, horizon, orig_sched,
            [&](Sim& sim, const FaultSchedule& candidate) {
                (void)setup_nuraft_scenario(sim, opt, candidate);
            });
        std::cout << "  Reduced faults: " << shrunk.original_event_count
                  << " -> " << shrunk.minimal_event_count
                  << " events (" << shrunk.trials_run << " ddmin trials)\n"
                  << "  Minimal violation @ " << std::fixed << std::setprecision(2)
                  << (shrunk.failed_at - TimePoint::epoch()).to_ms() << "ms: "
                  << shrunk.violation_reason << "\n"
                  << "  Minimal fault schedule:\n"
                  << shrunk.minimal_schedule.summary() << "\n";
        if (!expected_failure(shrunk.violation_reason)) return 3;
        expected_fp = shrunk.trace_fingerprint;
        expected_reason = shrunk.violation_reason;
        expected_at = shrunk.failed_at;
        final_sched = shrunk.minimal_schedule;
    }

    if (opt.shrink || !opt.trace_out.empty()) {
        Sim trace_sim(fail.seed, /*record_trace_events=*/true);
        (void)setup_nuraft_scenario(trace_sim, opt, final_sched);
        (void)trace_sim.run_and_finalize(horizon);
        if (trace_sim.violation() != expected_reason || trace_sim.now() != expected_at ||
            trace_sim.trace().fingerprint() != expected_fp) {
            std::cerr << "Final schedule replay mismatch\n";
            return 3;
        }
        if (opt.trace_out.empty()) return opt.expect_bug ? 0 : 1;
        if (!trace_sim.trace().write_jsonl(opt.trace_out)) {
            std::cerr << "Failed to write JSONL trace to: " << opt.trace_out << "\n";
            return 2;
        }
        std::cout << "  Exported trace JSONL: " << opt.trace_out
                  << " (" << trace_sim.trace().event_count() << " events)\n"
                  << "  Render SVG timeline : python3 tools/render_trace.py "
                  << opt.trace_out << " -o nuraft_bug.html\n";
    }

    return opt.expect_bug ? 0 : 1;
}
