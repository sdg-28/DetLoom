#include "nuraft_detloom_adapter.hpp"
#include "../common/cli_helpers.hpp"
#include "../common/failpoint_cli.hpp"
#include "detloom/linearizability.hpp"

#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iomanip>
#include <iostream>
#include <limits>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

using namespace detloom;
using namespace detloom_nuraft;
using detloom::showcase::parse_int_strict;

namespace {

struct ShowcaseOptions {
    std::string mode = "chaos"; // "chaos" | "replay" | "missing-fsync" | "snapshot-chaos" | "membership-chaos" | "linearizability" | "stale-read" | "transfer-chaos"
    uint64_t seed_start = 1;
    uint64_t num_seeds = 40;
    size_t threads = 1;
    int32_t nodes = 5;
    int32_t max_append_size = 1;
    bool max_append_size_set = false;
    int32_t snapshot_distance = 0;
    bool snapshot_distance_set = false;
    double disk_io_error_rate = 0.0;
    double disk_enospc_rate = 0.0;
    int64_t duration_ms = 8000;
    bool duration_ms_set = false;
    bool shrink = true;
    bool expect_bug = false;
    bool verbose = false;
    std::string trace_out;
    std::vector<showcase::FailpointCliSpec> failpoints;
};

void print_usage(const char* prog) {
    std::cout
        << "DetLoom Real-World Showcase: Unmodified eBay/NuRaft Deterministic Simulation\n\n"
        << "Usage: " << prog << " [options]\n"
        << "  --mode <chaos|replay|missing-fsync|snapshot-chaos|membership-chaos|linearizability|stale-read|transfer-chaos>\n"
        << "                                       Execution mode (default: chaos)\n"
        << "  --seed <N>                           Starting seed / replay seed (default: 1)\n"
        << "  --seeds <N>                          Number of seeds in campaign (default: 40)\n"
        << "  --threads <N>                        Worker threads for campaign (default: 1)\n"
        << "  --nodes <N>                          Cluster size (default: 5)\n"
        << "  --max-append-size <N>                NuRaft max_append_size (default: 1)\n"
        << "  --snapshot-distance <N>              Snapshot interval in logs (0=off, default 10 in snapshot-chaos)\n"
        << "  --disk-io-error-rate <0..1>          VirtualDisk EIO injection rate (default: 0)\n"
        << "  --disk-enospc-rate <0..1>            VirtualDisk ENOSPC injection rate (default: 0)\n"
        << "  --duration-ms <N>                    Virtual simulation horizon ms (default: 8000)\n"
        << "  --no-shrink                          Skip ddmin fault schedule shrinking\n"
        << "  --trace-out <path.jsonl>             Export minimized failing trace to JSONL\n"
        << "  --expect-bug                         Exit 0 if a Raft safety violation is reproduced\n"
        << "  --failpoint <name[:prob[:max_fires]]>\n"
        << "                                       Inject a bounded code-internal failpoint (repeatable;\n"
        << "                                       default prob=1, max_fires=1, 0=unlimited; NuRaft point:\n"
        << "                                       nuraft.rpc.deliver)\n"
        << "  --verbose                            Print NuRaft INFO/WARN logs to stderr\n"
        << "  -h, --help                           Show this help\n";
}

bool parse_rate_strict(std::string_view sv, double& out) {
    if (sv.empty()) return false;
    std::string s(sv);
    char* end = nullptr;
    const double v = std::strtod(s.c_str(), &end);
    if (!end || end != s.c_str() + s.size() || !std::isfinite(v) || v < 0.0 || v > 1.0) {
        return false;
    }
    out = v;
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
            if (val != "chaos" && val != "replay" && val != "missing-fsync" &&
                val != "snapshot-chaos" && val != "membership-chaos" &&
                val != "linearizability" && val != "stale-read" &&
                val != "transfer-chaos") {
                std::cerr << "Invalid --mode: " << val
                          << " (expected chaos, replay, missing-fsync, snapshot-chaos, membership-chaos, linearizability, stale-read, or transfer-chaos)\n";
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
            opt.max_append_size_set = true;
        } else if (arg == "--snapshot-distance" && next_val(val)) {
            if (!parse_int_strict(val, opt.snapshot_distance) || opt.snapshot_distance < 0) {
                std::cerr << "Invalid --snapshot-distance value (must be >= 0): " << val << "\n";
                return false;
            }
            opt.snapshot_distance_set = true;
        } else if (arg == "--disk-io-error-rate" && next_val(val)) {
            if (!parse_rate_strict(val, opt.disk_io_error_rate)) {
                std::cerr << "Invalid --disk-io-error-rate value (must be in [0, 1]): " << val << "\n";
                return false;
            }
        } else if (arg == "--disk-enospc-rate" && next_val(val)) {
            if (!parse_rate_strict(val, opt.disk_enospc_rate)) {
                std::cerr << "Invalid --disk-enospc-rate value (must be in [0, 1]): " << val << "\n";
                return false;
            }
        } else if (arg == "--duration-ms" && next_val(val)) {
            if (!parse_int_strict(val, opt.duration_ms) || opt.duration_ms < 1) {
                std::cerr << "Invalid --duration-ms value (must be >= 1): " << val << "\n";
                return false;
            }
            opt.duration_ms_set = true;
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
        } else if (arg == "--failpoint" && next_val(val)) {
            showcase::FailpointCliSpec spec;
            std::string err;
            if (!showcase::parse_failpoint_spec(val, spec, err)) {
                std::cerr << "Invalid --failpoint value: " << val << " (" << err << ")\n";
                return false;
            }
            for (const auto& existing : opt.failpoints) {
                if (existing.name == spec.name) {
                    std::cerr << "Duplicate --failpoint name: " << spec.name << "\n";
                    return false;
                }
            }
            opt.failpoints.push_back(std::move(spec));
        } else {
            std::cerr << "Unknown or incomplete argument: " << arg << "\n";
            return false;
        }
    }
    if ((opt.mode == "snapshot-chaos" || opt.mode == "membership-chaos") && !opt.snapshot_distance_set) {
        opt.snapshot_distance = 10;
    }
    if (opt.mode == "linearizability" || opt.mode == "stale-read" || opt.mode == "transfer-chaos") {
        if (!opt.max_append_size_set) opt.max_append_size = 100;
        if (!opt.duration_ms_set) opt.duration_ms = 4000;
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
    return reason.starts_with("RaftStateMachineSafety:") ||
           reason.starts_with("RaftSnapshotSafety:") ||
           reason.starts_with("RaftElectionSafety:") ||
           reason.starts_with("NuRaftFatalExit:") ||
           reason.starts_with("Linearizability:");
}

// Jepsen-style concurrent KV client driver (Put / quorum Get / atomic CAS, or unsafe local leader Get).
Task linearizability_client_driver(HostContext& ctx,
                                   std::shared_ptr<ClusterEnv> env,
                                   std::shared_ptr<LinearizabilityChecker> checker,
                                   uint32_t client_idx,
                                   bool stale_local_read) {
    uint64_t op_seq = 1;
    std::string last_seen_k0;
    std::string last_seen_k1;
    while (ctx.is_alive()) {
        co_await ctx.sleep(Duration::milliseconds(
            static_cast<int64_t>(ctx.rng().range_u64(45, 95))));
        if (!ctx.is_alive()) break;

        // Collect all nodes currently believing they are leader (in partitions, both old & new leaders exist).
        std::vector<int32_t> leaders;
        for (const auto& [nid, srv] : env->active_servers) {
            if (srv && srv->is_leader()) leaders.push_back(nid);
        }
        if (leaders.empty()) continue;

        const int32_t target_id = leaders[static_cast<size_t>(
            ctx.rng().range_u64(0, leaders.size() - 1))];
        auto srv_it = env->active_servers.find(target_id);
        if (srv_it == env->active_servers.end() || !srv_it->second) continue;
        auto srv = srv_it->second;

        const std::string key = ctx.rng().chance(0.5) ? "k0" : "k1";
        std::string& last_seen = (key == "k0") ? last_seen_k0 : last_seen_k1;
        const uint64_t roll = ctx.rng().range_u64(0, 99);

        if (roll < 42) {
            // Get operation: quorum-replicated "GET:<key>" vs unsafe local leader read.
            if (stale_local_read) {
                auto sm_it = env->active_state_machines.find(target_id);
                if (sm_it == env->active_state_machines.end() || !sm_it->second) continue;
                const uint64_t oid = checker->begin_op(KvOpKind::Get, key, {}, env->sim.now());
                const std::string val = sm_it->second->local_get(key);
                checker->finish_op(oid, val, env->sim.now());
                last_seen = val;
                ++env->total_lin_gets_completed;
                env->sim.mark_reached("nuraft_lin_get");
                env->sim.trace().record(
                    env->sim.now(), TraceKind::Note, ctx.name(),
                    "n" + std::to_string(target_id), "LOCAL_GET " + key + "->" + val);
                continue;
            }

            const std::string cmd = "GET:" + key;
            auto buf = nuraft::buffer::alloc(cmd.size());
            std::memcpy(buf->data_begin(), cmd.data(), cmd.size());
            buf->pos(0);
            std::vector<nuraft::ptr<nuraft::buffer>> batch{buf};

            const uint64_t oid = checker->begin_op(KvOpKind::Get, key, {}, env->sim.now());
            auto done = std::make_shared<Notify>(ctx.scheduler(), ctx.name(), ctx.alive_flag());
            auto finished = std::make_shared<bool>(false);
            auto observed = std::make_shared<std::string>();
            nuraft::ptr<nuraft::cmd_result<nuraft::ptr<nuraft::buffer>>> res;
            try {
                res = srv->append_entries(batch);
            } catch (const NuRaftSystemExitException&) {
                co_return;
            }
            if (res) {
                res->when_ready(
                    [env, checker, oid, done, finished, observed, key, target_id, cname = ctx.name()](
                        nuraft::cmd_result<nuraft::ptr<nuraft::buffer>>& r,
                        nuraft::ptr<std::exception>& err) {
                        if (*finished) return;
                        if (!err && r.get_accepted() &&
                            r.get_result_code() == nuraft::cmd_result_code::OK && r.get()) {
                            auto rbuf = r.get();
                            std::string val;
                            if (rbuf->size() > 1) {
                                val.assign(reinterpret_cast<const char*>(rbuf->data_begin() + 1),
                                           rbuf->size() - 1);
                            }
                            *finished = true;
                            *observed = val;
                            checker->finish_op(oid, val, env->sim.now());
                            ++env->total_lin_gets_completed;
                            env->sim.mark_reached("nuraft_lin_get");
                            env->sim.trace().record(
                                env->sim.now(), TraceKind::Note, cname,
                                "n" + std::to_string(target_id), "QUORUM_GET " + key + "->" + val);
                            done->notify_one();
                        }
                    });
            }
            (void)co_await when_any(ctx, done->wait(), ctx.sleep(Duration::milliseconds(160)));
            if (*finished) last_seen = *observed;
        } else if (roll < 78) {
            // Put operation replicated via Raft log.
            const std::string val = "c" + std::to_string(client_idx) + "_" + std::to_string(op_seq++);
            const std::string cmd = key + "=" + val;
            auto buf = nuraft::buffer::alloc(cmd.size());
            std::memcpy(buf->data_begin(), cmd.data(), cmd.size());
            buf->pos(0);
            std::vector<nuraft::ptr<nuraft::buffer>> batch{buf};

            const uint64_t oid = checker->begin_op(KvOpKind::Put, key, val, env->sim.now());
            auto done = std::make_shared<Notify>(ctx.scheduler(), ctx.name(), ctx.alive_flag());
            auto finished = std::make_shared<bool>(false);
            nuraft::ptr<nuraft::cmd_result<nuraft::ptr<nuraft::buffer>>> res;
            try {
                res = srv->append_entries(batch);
            } catch (const NuRaftSystemExitException&) {
                co_return;
            }
            ++env->total_client_writes_submitted;
            if (res) {
                res->when_ready(
                    [env, checker, oid, done, finished, cmd, target_id, cname = ctx.name()](
                        nuraft::cmd_result<nuraft::ptr<nuraft::buffer>>& r,
                        nuraft::ptr<std::exception>& err) {
                        if (*finished) return;
                        if (!err && r.get_accepted() &&
                            r.get_result_code() == nuraft::cmd_result_code::OK) {
                            *finished = true;
                            checker->finish_op(oid, {}, env->sim.now());
                            ++env->total_client_writes_acked;
                            ++env->total_lin_puts_completed;
                            env->sim.mark_reached("nuraft_lin_put");
                            env->sim.trace().record(
                                env->sim.now(), TraceKind::Note, cname,
                                "n" + std::to_string(target_id), "PUT_OK " + cmd);
                            done->notify_one();
                        }
                    });
            }
            (void)co_await when_any(ctx, done->wait(), ctx.sleep(Duration::milliseconds(160)));
            if (*finished) last_seen = val;
        } else {
            // Atomic CAS operation replicated via Raft log.
            const std::string new_val = "cas" + std::to_string(client_idx) + "_" + std::to_string(op_seq++);
            const std::string exp_val = last_seen;
            const std::string cmd = "CAS:" + key + ":" + exp_val + ":" + new_val;
            auto buf = nuraft::buffer::alloc(cmd.size());
            std::memcpy(buf->data_begin(), cmd.data(), cmd.size());
            buf->pos(0);
            std::vector<nuraft::ptr<nuraft::buffer>> batch{buf};

            const uint64_t oid = checker->begin_op(KvOpKind::Cas, key, exp_val, env->sim.now(), new_val);
            auto done = std::make_shared<Notify>(ctx.scheduler(), ctx.name(), ctx.alive_flag());
            auto finished = std::make_shared<bool>(false);
            auto ok_cas = std::make_shared<bool>(false);
            nuraft::ptr<nuraft::cmd_result<nuraft::ptr<nuraft::buffer>>> res;
            try {
                res = srv->append_entries(batch);
            } catch (const NuRaftSystemExitException&) {
                co_return;
            }
            ++env->total_client_writes_submitted;
            if (res) {
                res->when_ready(
                    [env, checker, oid, done, finished, ok_cas, key, target_id, cname = ctx.name()](
                        nuraft::cmd_result<nuraft::ptr<nuraft::buffer>>& r,
                        nuraft::ptr<std::exception>& err) {
                        if (*finished) return;
                        if (!err && r.get_accepted() &&
                            r.get_result_code() == nuraft::cmd_result_code::OK && r.get()) {
                            auto rbuf = r.get();
                            std::string out_s(reinterpret_cast<const char*>(rbuf->data_begin()),
                                              rbuf->size());
                            *finished = true;
                            *ok_cas = (out_s == "OK");
                            checker->finish_op(oid, out_s, env->sim.now());
                            ++env->total_client_writes_acked;
                            ++env->total_lin_cas_completed;
                            env->sim.mark_reached("nuraft_lin_cas");
                            env->sim.trace().record(
                                env->sim.now(), TraceKind::Note, cname,
                                "n" + std::to_string(target_id), "CAS_" + out_s + " " + key);
                            done->notify_one();
                        }
                    });
            }
            (void)co_await when_any(ctx, done->wait(), ctx.sleep(Duration::milliseconds(160)));
            if (*finished && *ok_cas) last_seen = new_val;
        }
    }
    co_return;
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
            nuraft::ptr<nuraft::cmd_result<nuraft::ptr<nuraft::buffer>>> res;
            try {
                res = srv->append_entries(batch);
            } catch (const NuRaftSystemExitException&) {
                co_return;
            }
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

Task membership_reconfig_driver(HostContext& ctx,
                                std::shared_ptr<ClusterEnv> env,
                                int32_t total_nodes,
                                bool allow_learners) {
    // Wait for initial 3-node cluster to elect a leader and commit a few logs.
    co_await ctx.sleep(Duration::milliseconds(260));
    while (ctx.is_alive()) {
        co_await ctx.sleep(Duration::milliseconds(
            static_cast<int64_t>(ctx.rng().range_u64(280, 480))));
        if (!ctx.is_alive()) break;

        nuraft::ptr<SimRaftServer> leader;
        for (const auto& [nid, srv] : env->active_servers) {
            (void)nid;
            if (srv && srv->is_leader()) {
                leader = srv;
                break;
            }
        }
        if (!leader) continue;

        auto conf = leader->get_config();
        if (!conf) continue;
        std::vector<int32_t> current_ids;
        std::vector<int32_t> removable_ids;
        size_t voter_count = 0;
        for (const auto& sc : conf->get_servers()) {
            if (!sc) continue;
            current_ids.push_back(sc->get_id());
            if (!sc->is_learner()) ++voter_count;
        }
        for (const auto& sc : conf->get_servers()) {
            if (!sc) continue;
            if (sc->is_learner() || voter_count > 3) {
                removable_ids.push_back(sc->get_id());
            }
        }
        std::vector<int32_t> absent_ids;
        for (int32_t id = 1; id <= total_nodes; ++id) {
            if (std::find(current_ids.begin(), current_ids.end(), id) == current_ids.end() &&
                env->active_servers.count(id)) {
                absent_ids.push_back(id);
            }
        }

        const bool prefer_add = !absent_ids.empty() &&
                                (removable_ids.empty() || ctx.rng().chance(0.55));
        if (prefer_add) {
            const int32_t add_id = absent_ids[static_cast<size_t>(
                ctx.rng().range_u64(0, absent_ids.size() - 1))];
            const std::string ep = "n" + std::to_string(add_id);
            const bool as_learner = allow_learners && (voter_count >= 3) && ctx.rng().chance(0.35);
            nuraft::srv_config sc(add_id, 0, ep, "", as_learner, 1);
            try {
                auto res = leader->add_srv(sc);
                if (res) {
                    res->when_ready(
                        [env, add_id](nuraft::cmd_result<nuraft::ptr<nuraft::buffer>>& r,
                                      nuraft::ptr<std::exception>& err) {
                            if (!err && r.get_accepted() &&
                                r.get_result_code() == nuraft::cmd_result_code::OK) {
                                ++env->total_srv_added;
                                env->sim.mark_reached("nuraft_srv_added");
                                env->sim.trace().record(
                                    env->sim.now(), TraceKind::Note, "reconfig",
                                    "n" + std::to_string(add_id), "ADD_SRV_OK");
                            }
                        });
                }
            } catch (const NuRaftSystemExitException&) {
                co_return;
            }
        } else if (!removable_ids.empty()) {
            const int32_t rem_id = removable_ids[static_cast<size_t>(
                ctx.rng().range_u64(0, removable_ids.size() - 1))];
            try {
                auto res = leader->remove_srv(rem_id);
                if (res) {
                    res->when_ready(
                        [env, rem_id](nuraft::cmd_result<nuraft::ptr<nuraft::buffer>>& r,
                                      nuraft::ptr<std::exception>& err) {
                            if (!err && r.get_accepted() &&
                                r.get_result_code() == nuraft::cmd_result_code::OK) {
                                ++env->total_srv_removed;
                                env->sim.mark_reached("nuraft_srv_removed");
                                env->sim.trace().record(
                                    env->sim.now(), TraceKind::Note, "reconfig",
                                    "n" + std::to_string(rem_id), "REM_SRV_OK");
                            }
                        });
                }
            } catch (const NuRaftSystemExitException&) {
                co_return;
            }
        }
    }
    co_return;
}

Task leadership_transfer_driver(HostContext& ctx,
                                 std::shared_ptr<ClusterEnv> env) {
    co_await ctx.sleep(Duration::milliseconds(220));
    while (ctx.is_alive()) {
        co_await ctx.sleep(Duration::milliseconds(
            static_cast<int64_t>(ctx.rng().range_u64(180, 360))));
        if (!ctx.is_alive()) break;

        nuraft::ptr<SimRaftServer> leader;
        int32_t leader_id = 0;
        std::vector<std::pair<int32_t, nuraft::ptr<SimRaftServer>>> followers;
        for (const auto& [nid, srv] : env->active_servers) {
            if (!srv) continue;
            if (srv->is_leader()) {
                leader = srv;
                leader_id = nid;
            } else {
                followers.emplace_back(nid, srv);
            }
        }
        if (!leader) continue;

        const uint64_t action = ctx.rng().range_u64(0, 99);
        try {
            if (action < 40 && !followers.empty()) {
                // Graceful or immediate leadership yield to a follower.
                const auto& [tid, _] = followers[static_cast<size_t>(
                    ctx.rng().range_u64(0, followers.size() - 1))];
                const bool immediate = ctx.rng().chance(0.5);
                leader->yield_leadership(immediate, tid);
                env->sim.mark_reached("nuraft_yield_leadership");
                env->sim.trace().record(
                    env->sim.now(), TraceKind::Note, "transfer",
                    "n" + std::to_string(leader_id),
                    "YIELD_TO n" + std::to_string(tid) + (immediate ? " imm" : ""));
            } else if (action < 70 && !followers.empty()) {
                // Follower proactively requests leadership.
                const auto& [fid, fsrv] = followers[static_cast<size_t>(
                    ctx.rng().range_u64(0, followers.size() - 1))];
                if (fsrv->request_leadership()) {
                    env->sim.mark_reached("nuraft_request_leadership");
                    env->sim.trace().record(
                        env->sim.now(), TraceKind::Note, "transfer",
                        "n" + std::to_string(fid), "REQ_LEADERSHIP");
                }
            } else {
                // Dynamically adjust peer priorities (0..5, keeping at least non-zero candidates).
                const int32_t tid = static_cast<int32_t>(
                    ctx.rng().range_u64(1, static_cast<uint64_t>(env->active_servers.size())));
                const int32_t prio = static_cast<int32_t>(ctx.rng().range_u64(1, 5));
                (void)leader->set_priority(tid, prio);
                env->sim.mark_reached("nuraft_set_priority");
                env->sim.trace().record(
                    env->sim.now(), TraceKind::Note, "transfer",
                    "n" + std::to_string(tid), "SET_PRIO " + std::to_string(prio));
            }
        } catch (const NuRaftSystemExitException&) {
            co_return;
        }
    }
    co_return;
}

FaultSchedule build_chaos_schedule(uint64_t seed, int32_t num_nodes,
                                   int64_t duration_ms, const std::string& mode) {
    Rng rng(seed ^ 0x9E3779B97F4A7C15ULL);
    std::vector<std::string> hosts;
    for (int32_t i = 1; i <= num_nodes; ++i) {
        hosts.push_back("n" + std::to_string(i));
    }

    if (duration_ms <= 221) return {};
    if (mode == "missing-fsync") {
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
    if (mode == "snapshot-chaos" || mode == "membership-chaos") {
        auto join_csv = [](const std::vector<std::string>& v, size_t b, size_t e) {
            std::string out;
            for (size_t i = b; i < e; ++i) {
                if (i > b) out.push_back(',');
                out.append(v[i]);
            }
            return out;
        };
        FaultSchedule sched;
        int64_t t_ms = 350;
        const int64_t end_ms = duration_ms - std::min<int64_t>(900, (duration_ms - 220) / 2);
        while (t_ms < end_ms) {
            const TimePoint at = TimePoint::epoch() + Duration::milliseconds(t_ms);
            const uint64_t roll = rng.range_u64(0, 99);
            if (roll < 45) {
                // Long minority isolation so majority compacts logs and forces install_snapshot on heal.
                std::vector<std::string> shuffled = hosts;
                for (size_t i = shuffled.size(); i > 1; --i) {
                    const size_t j = static_cast<size_t>(rng.range_u64(0, i - 1));
                    std::swap(shuffled[i - 1], shuffled[j]);
                }
                const size_t cut = static_cast<size_t>(
                    rng.range_u64(1, std::max<size_t>(1, (shuffled.size() - 1) / 2)));
                const int64_t flags = rng.chance(0.25) ? 1 : 0;
                sched.events.push_back(FaultEvent{
                    at, FaultAction::PartitionGroup,
                    join_csv(shuffled, 0, cut), join_csv(shuffled, cut, shuffled.size()), flags
                });
                const int64_t hold_ms = static_cast<int64_t>(rng.range_u64(650, 1150));
                if (t_ms + hold_ms < end_ms) {
                    sched.events.push_back(FaultEvent{
                        TimePoint::epoch() + Duration::milliseconds(t_ms + hold_ms),
                        FaultAction::HealAll, "*", "*", 0
                    });
                }
                t_ms += hold_ms + static_cast<int64_t>(rng.range_u64(350, 600));
            } else if (roll < 85) {
                // Long node crash + restart to force snapshot catch-up across disk reload.
                const std::string victim = hosts[static_cast<size_t>(rng.range_u64(0, hosts.size() - 1))];
                const int64_t down_ms = static_cast<int64_t>(rng.range_u64(700, 1200));
                sched.events.push_back(FaultEvent{at, FaultAction::CrashHost, victim, {}, 0});
                sched.events.push_back(FaultEvent{
                    TimePoint::epoch() + Duration::milliseconds(std::min(duration_ms - 1, t_ms + down_ms)),
                    FaultAction::RestartHost, victim, {}, 0
                });
                t_ms += static_cast<int64_t>(rng.range_u64(450, 800));
            } else {
                // Mid-transfer gray pause.
                const std::string victim = hosts[static_cast<size_t>(rng.range_u64(0, hosts.size() - 1))];
                const int64_t dur = static_cast<int64_t>(rng.range_u64(200, 450));
                sched.events.push_back(FaultEvent{
                    at, FaultAction::PauseHost, victim, {}, std::min(dur, duration_ms - t_ms - 1) * 1'000'000LL
                });
                t_ms += static_cast<int64_t>(rng.range_u64(300, 550));
            }
        }
        sched.events.push_back(FaultEvent{
            TimePoint::epoch() + Duration::milliseconds(end_ms),
            FaultAction::HealAll, "*", "*", 0
        });
        sched.sort();
        return sched;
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
    disk_cfg.io_error_rate = opt.disk_io_error_rate;
    disk_cfg.enospc_rate = opt.disk_enospc_rate;
    sim.set_disk_fault_config(disk_cfg);

    auto env = std::make_shared<ClusterEnv>(sim);
    for (const auto& spec : opt.failpoints) {
        sim.set_failpoint(spec.name, showcase::to_failpoint_config(spec));
        if (spec.probability > 0.0) {
            sim.expect_sometimes("failpoint:" + spec.name);
        }
    }

    const bool membership_mode = (opt.mode == "membership-chaos" || opt.mode == "transfer-chaos");
    const bool transfer_mode = (opt.mode == "transfer-chaos");
    const int32_t initial_members_count =
        (membership_mode && opt.nodes >= 4) ? 3 : opt.nodes;
    std::vector<std::pair<int32_t, std::string>> initial_members;
    for (int32_t i = 1; i <= initial_members_count; ++i) {
        initial_members.emplace_back(i, "n" + std::to_string(i));
    }

    NuRaftClusterConfig cluster_cfg;
    cluster_cfg.num_nodes = opt.nodes;
    cluster_cfg.max_append_size = opt.max_append_size;
    cluster_cfg.snapshot_distance = opt.snapshot_distance;
    cluster_cfg.reserved_log_items = (opt.snapshot_distance > 0) ? 4 : 100000;
    cluster_cfg.durable_fsync = durable_fsync;
    cluster_cfg.verbose = opt.verbose;

    for (int32_t id = 1; id <= opt.nodes; ++id) {
        const std::string name = "n" + std::to_string(id);
        NuRaftClusterConfig node_cfg = cluster_cfg;
        std::vector<std::pair<int32_t, std::string>> node_members;
        if (id <= initial_members_count) {
            node_members = initial_members;
        } else {
            node_members = {{id, name}};
            node_cfg.skip_initial_election_timeout = true;
        }
        sim.register_host(name, [id, node_members, env, node_cfg](HostContext& ctx) {
            return run_nuraft_node(ctx, id, node_members, env, node_cfg);
        });
    }

    const bool lin_mode = (opt.mode == "linearizability" || opt.mode == "stale-read" || transfer_mode);
    const bool stale_local_read = (opt.mode == "stale-read");
    std::shared_ptr<LinearizabilityChecker> lin_checker;
    if (lin_mode) {
        lin_checker = std::make_shared<LinearizabilityChecker>();
        for (uint32_t c = 0; c < 3; ++c) {
            sim.register_host("client" + std::to_string(c),
                              [env, lin_checker, c, stale_local_read](HostContext& ctx) {
                                  return linearizability_client_driver(
                                      ctx, env, lin_checker, c, stale_local_read);
                              });
        }
    } else {
        sim.register_host("client", [env](HostContext& ctx) {
            return client_workload_driver(ctx, env);
        });
    }
    if (membership_mode) {
        const int32_t total_nodes = opt.nodes;
        sim.register_host("reconfig", [env, total_nodes, transfer_mode](HostContext& ctx) {
            return membership_reconfig_driver(ctx, env, total_nodes, transfer_mode);
        });
    }
    if (transfer_mode) {
        sim.register_host("transfer", [env](HostContext& ctx) {
            return leadership_transfer_driver(ctx, env);
        });
    }

    sim.expect_sometimes("nuraft_leader_elected");
    sim.expect_sometimes("nuraft_app_commit");
    if (lin_mode) {
        sim.expect_sometimes("nuraft_lin_put");
        sim.expect_sometimes("nuraft_lin_get");
    }
    if (opt.mode == "snapshot-chaos" && opt.snapshot_distance > 0) {
        sim.expect_sometimes("nuraft_snapshot_created");
        sim.expect_sometimes("nuraft_snapshot_applied");
    }
    if (membership_mode && opt.nodes >= 4) {
        sim.expect_sometimes("nuraft_srv_added");
    }

    sim.add_invariant("AdapterError", [env](const Sim&) { return env->storage_errors.adapter_error; });
    sim.add_invariant("NuRaftFatalExit", [env](const Sim&) { return env->storage_errors.fatal_exit; });
    sim.add_invariant("RaftElectionSafety", [env](const Sim&) -> std::optional<std::string> {
        return env->election_violation;
    });
    sim.add_invariant("RaftStateMachineSafety", [env](const Sim&) -> std::optional<std::string> {
        return env->safety_violation;
    });
    sim.add_invariant("RaftSnapshotSafety", [env](const Sim&) -> std::optional<std::string> {
        return env->snapshot_violation;
    });

    if (lin_mode) {
        sim.add_final_invariant("Linearizability", [env, lin_checker](Sim& run) -> std::optional<std::string> {
            if (env->total_lin_puts_completed == 0 || env->total_lin_gets_completed == 0) {
                run.mark_inconclusive("insufficient linearizability ops");
                return std::nullopt;
            }
            const auto res = lin_checker->check();
            if (res.status == LinearizabilityStatus::Violated) {
                return "key '" + res.failing_key + "' (" + std::to_string(res.ops_checked) +
                       " ops): " + res.reason;
            }
            if (res.status == LinearizabilityStatus::Unknown) {
                run.mark_inconclusive("linearizability search limit exceeded on key '" +
                                      res.failing_key + "'");
            }
            return std::nullopt;
        });
    }

    const bool expect_disk_faults = (opt.disk_io_error_rate > 0.0 || opt.disk_enospc_rate > 0.0);
    sim.add_final_invariant("Workload", [env, expect_disk_faults](Sim& run) -> std::optional<std::string> {
        if (!expect_disk_faults && env->storage_errors.disk_fault)
            run.mark_inconclusive(*env->storage_errors.disk_fault);
        else if (!env->total_commits)
            run.mark_inconclusive("no application commits");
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
            build_chaos_schedule(opt.seed_start, opt.nodes, opt.duration_ms, "chaos");

        Sim sim1(opt.seed_start, /*record_trace_events=*/!opt.trace_out.empty());
        auto env1 = setup_nuraft_scenario(sim1, opt, sched);
        (void)sim1.run_and_finalize(horizon);
        const uint64_t fp1 = sim1.trace().fingerprint();

        Sim sim2(opt.seed_start, /*record_trace_events=*/false);
        auto env2 = setup_nuraft_scenario(sim2, opt, sched);
        (void)sim2.run_and_finalize(horizon);
        const uint64_t fp2 = sim2.trace().fingerprint();

        auto apply_unmet_expectations = [](Sim& sim) {
            const auto unmet = sim.unmet_sometimes();
            if (unmet.empty() || sim.inconclusive_reason()) return;
            std::string reason = "unmet coverage expectation(s):";
            for (const auto& name : unmet) reason += " " + name;
            sim.mark_inconclusive(std::move(reason));
        };
        apply_unmet_expectations(sim1);
        apply_unmet_expectations(sim2);

        const bool matched = fp1 == fp2 && sim1.violation() == sim2.violation() &&
            sim1.now() == sim2.now() && sim1.coverage_counts() == sim2.coverage_counts() &&
            sim1.inconclusive_reason() == sim2.inconclusive_reason();
        std::cout << "=== DetLoom x eBay/NuRaft Replay (seed=" << opt.seed_start << ") ===\n";
        std::cout << "  Elections: " << env1->leader_elections
                  << " | Writes submitted: " << env1->total_client_writes_submitted
                  << " | App commits: " << env1->total_commits << "\n";
        if (opt.snapshot_distance > 0) {
            std::cout << "  Snapshots created: " << env1->total_snapshots_created
                      << " | applied: " << env1->total_snapshots_applied << "\n";
        }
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
        if (!opt.failpoints.empty()) {
            std::cout << "  Failpoints fired:";
            for (const auto& spec : opt.failpoints) {
                const auto it = sim1.coverage_counts().find("failpoint:" + spec.name);
                std::cout << " " << spec.name << "="
                          << (it != sim1.coverage_counts().end() ? it->second : 0);
            }
            std::cout << "\n";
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

    // Chaos / missing-fsync / snapshot-chaos multi-seed campaign.
    std::cout << "=== DetLoom Real-World DST Showcase: Unmodified eBay/NuRaft ===\n"
              << "  Mode: " << opt.mode << " | Nodes: " << opt.nodes
              << " | max_append_size: " << opt.max_append_size;
    if (opt.snapshot_distance > 0) {
        std::cout << " | snapshot_distance: " << opt.snapshot_distance;
    }
    if (opt.disk_io_error_rate > 0.0 || opt.disk_enospc_rate > 0.0) {
        std::cout << " | disk_eio: " << opt.disk_io_error_rate
                  << " | disk_enospc: " << opt.disk_enospc_rate;
    }
    std::cout << " | Seeds: " << opt.seed_start << ".." << (opt.seed_start + opt.num_seeds - 1)
              << " | Threads: " << opt.threads;
    if (!opt.failpoints.empty()) {
        std::cout << " | failpoints=";
        for (size_t i = 0; i < opt.failpoints.size(); ++i) {
            if (i > 0) std::cout << ",";
            std::cout << opt.failpoints[i].name << ":" << opt.failpoints[i].probability
                      << ":" << opt.failpoints[i].max_fires;
        }
    }
    std::cout << "\n";

    CampaignConfig camp;
    camp.base_seed = opt.seed_start;
    camp.num_seeds = opt.num_seeds;
    camp.run_duration = horizon;
    camp.threads = opt.threads;
    camp.stop_on_first_failure = true;

    CampaignResult summary = run_campaign(camp, [&](Sim& sim) {
        const FaultSchedule sched =
            build_chaos_schedule(sim.seed(), opt.nodes, opt.duration_ms, opt.mode);
        (void)setup_nuraft_scenario(sim, opt, sched);
    });

    std::cout << "  Completed " << summary.seeds_run << " seeds: "
              << summary.seeds_passed << " passed, " << summary.failures.size() << " failed";
    if (!summary.inconclusive_seeds.empty()) {
        std::cout << ", " << summary.inconclusive_seeds.size() << " inconclusive";
    }
    std::cout << "\n";
    if (!opt.failpoints.empty()) {
        std::cout << "  Failpoints fired:";
        for (const auto& spec : opt.failpoints) {
            const auto it = summary.coverage_counts.find("failpoint:" + spec.name);
            std::cout << " " << spec.name << "="
                      << (it != summary.coverage_counts.end() ? it->second : 0);
        }
        std::cout << "\n";
    }
    if (opt.snapshot_distance > 0) {
        auto created_it = summary.coverage_counts.find("nuraft_snapshot_created");
        auto applied_it = summary.coverage_counts.find("nuraft_snapshot_applied");
        std::cout << "  Snapshots created: "
                  << (created_it != summary.coverage_counts.end() ? created_it->second : 0)
                  << " | applied: "
                  << (applied_it != summary.coverage_counts.end() ? applied_it->second : 0) << "\n";
    }
    if (opt.mode == "membership-chaos" || opt.mode == "transfer-chaos") {
        auto add_it = summary.coverage_counts.find("nuraft_srv_added");
        auto rem_it = summary.coverage_counts.find("nuraft_srv_removed");
        std::cout << "  Reconfig events  : added="
                  << (add_it != summary.coverage_counts.end() ? add_it->second : 0)
                  << " | removed="
                  << (rem_it != summary.coverage_counts.end() ? rem_it->second : 0) << "\n";
    }
    if (opt.mode == "linearizability" || opt.mode == "stale-read" || opt.mode == "transfer-chaos") {
        auto put_it = summary.coverage_counts.find("nuraft_lin_put");
        auto get_it = summary.coverage_counts.find("nuraft_lin_get");
        auto cas_it = summary.coverage_counts.find("nuraft_lin_cas");
        std::cout << "  Linearizability  : puts="
                  << (put_it != summary.coverage_counts.end() ? put_it->second : 0)
                  << " | gets="
                  << (get_it != summary.coverage_counts.end() ? get_it->second : 0)
                  << " | cas="
                  << (cas_it != summary.coverage_counts.end() ? cas_it->second : 0) << "\n";
    }
    if (opt.mode == "transfer-chaos") {
        auto y_it = summary.coverage_counts.find("nuraft_yield_leadership");
        auto r_it = summary.coverage_counts.find("nuraft_request_leadership");
        auto p_it = summary.coverage_counts.find("nuraft_set_priority");
        std::cout << "  Transfer events  : yield="
                  << (y_it != summary.coverage_counts.end() ? y_it->second : 0)
                  << " | request="
                  << (r_it != summary.coverage_counts.end() ? r_it->second : 0)
                  << " | set_priority="
                  << (p_it != summary.coverage_counts.end() ? p_it->second : 0) << "\n";
    }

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
        build_chaos_schedule(fail.seed, opt.nodes, opt.duration_ms, opt.mode);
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
        std::cerr << "Unexpected invariant: " << fail.reason << "\n";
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
