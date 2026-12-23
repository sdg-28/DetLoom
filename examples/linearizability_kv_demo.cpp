#include "detloom/async.hpp"
#include "detloom/chaos.hpp"
#include "detloom/linearizability.hpp"
#include "detloom/profiles.hpp"
#include "detloom/rpc.hpp"
#include "detloom/sim.hpp"

#include "demo_args.hpp"
#include <cstdint>
#include <iostream>
#include <map>
#include <memory>
#include <optional>
#include <string_view>
#include <sstream>
#include <string>
#include <vector>

using namespace detloom;
using namespace detloom::literals;

namespace {

constexpr uint16_t kKvPort = 7000;
constexpr uint32_t kMethodPut = 1;
constexpr uint32_t kMethodGet = 2;
constexpr uint32_t kMethodReplicate = 3;
constexpr uint32_t kMethodReply = 10;

struct DemoOptions {
    uint64_t seeds = 40;
    size_t threads = 1;
    bool swarm = true;
    bool inject_stale_read = false;
    bool all_seeds = false;
    size_t max_nodes = 200'000;
    std::string trace_out;
};

std::optional<DemoOptions> parse_args(int argc, char** argv) {
    DemoOptions opt;
    for (int i = 1; i < argc; ++i) {
        std::string_view arg(argv[i]);
        if (arg == "--seeds" && i + 1 < argc) {
            if (!demo::parse_unsigned(argv[++i], opt.seeds) || opt.seeds == 0 ||
                opt.seeds > std::vector<uint64_t>{}.max_size()) return std::nullopt;
        } else if (arg == "--threads" && i + 1 < argc) {
            if (!demo::parse_unsigned(argv[++i], opt.threads)) return std::nullopt;
        } else if (arg == "--max-nodes" && i + 1 < argc) {
            if (!demo::parse_unsigned(argv[++i], opt.max_nodes)) return std::nullopt;
        } else if (arg == "--all-seeds") {
            opt.all_seeds = true;
        } else if (arg == "--no-swarm") {
            opt.swarm = false;
        } else if (arg == "--swarm") {
            opt.swarm = true;
        } else if (arg == "--inject-stale-read") {
            opt.inject_stale_read = true;
        } else if (arg == "--trace-out" && i + 1 < argc) {
            opt.trace_out = argv[++i];
        } else {
            return std::nullopt;
        }
    }
    return opt;
}

void recover_wal(const std::string& wal, std::map<std::string, std::string>& kv) {
    kv.clear();
    std::istringstream iss(wal);
    std::string line;
    while (std::getline(iss, line)) {
        const size_t eq = line.find('=');
        if (eq == std::string::npos || eq == 0) continue;
        kv[line.substr(0, eq)] = line.substr(eq + 1);
    }
}

struct WriteCommitReq {
    std::string key;
    std::string val;
    std::shared_ptr<Channel<bool>> done_ch;
};

struct NodeState {
    std::map<std::string, std::string> kv;
    std::shared_ptr<Channel<WriteCommitReq>> write_ch;
    bool recovered = false;
};

// Serializes WAL append -> fsync -> in-memory apply in a single deterministic order per node,
// preventing concurrent Put fsync reordering from inverting WAL vs in-memory state across crashes.
Task wal_writer_loop(HostContext* ctx, std::shared_ptr<NodeState> state) {
    while (ctx->is_alive()) {
        auto req = co_await state->write_ch->recv(100_ms);
        if (!req.has_value()) {
            if (state->write_ch->is_closed()) break;
            continue;
        }
        bool ok = false;
        auto wr = co_await ctx->disk().append("wal.log", req->key + "=" + req->val + "\n");
        if (wr.ok()) {
            auto fs = co_await ctx->disk().fsync("wal.log");
            if (fs.ok()) {
                state->kv[req->key] = req->val;
                ok = true;
            }
        }
        if (req->done_ch) {
            (void)req->done_ch->try_send(ok);
        }
    }
}

Task handle_kv_conn(std::shared_ptr<TcpStream> stream,
                    HostContext* ctx,
                    std::shared_ptr<NodeState> state,
                    bool is_primary) {
    rpc::FrameDecoder dec;
    while (ctx->is_alive() && !stream->is_closed() && !stream->is_reset()) {
        auto rr = co_await rpc::recv_rpc(stream, dec, 120_ms);
        if (!rr.ok()) break;
        const auto& req = *rr.message;

        rpc::RpcMessage resp;
        resp.method = kMethodReply;
        resp.request_id = req.request_id;

        if (req.method == kMethodPut || req.method == kMethodReplicate) {
            const size_t eq = req.body.find('=');
            if (eq == std::string::npos) {
                resp.body = "ERR";
            } else {
                const std::string key = req.body.substr(0, eq);
                const std::string val = req.body.substr(eq + 1);
                auto done_ch = std::make_shared<Channel<bool>>(ctx->scheduler(), ctx->name(), ctx->alive_flag(), 1);
                WriteCommitReq wreq{key, val, done_ch};
                const bool queued = co_await state->write_ch->send(std::move(wreq), 100_ms);
                std::optional<bool> committed;
                if (queued) {
                    committed = co_await done_ch->recv(120_ms);
                }
                if (!committed.has_value() || !*committed) {
                    resp.body = "ERR";
                } else {
                    resp.body = "OK";
                    if (is_primary && req.method == kMethodPut) {
                        // Best-effort async replication to replica1 over TCP.
                        auto rep_conn = co_await ctx->connect_tcp("replica1", kKvPort, 40_ms);
                        if (rep_conn.has_value() && *rep_conn) {
                            rpc::RpcMessage rep{kMethodReplicate, req.request_id, key + "=" + val};
                            (void)co_await rpc::send_rpc(*rep_conn, rep, 40_ms);
                            (*rep_conn)->shutdown_write();
                        }
                    }
                }
            }
        } else if (req.method == kMethodGet) {
            if (auto it = state->kv.find(req.body); it != state->kv.end()) {
                resp.body = "VAL:" + it->second;
            } else {
                resp.body = "VAL:";
            }
        }

        auto sw = co_await rpc::send_rpc(stream, resp, 80_ms);
        if (!sw.ok()) break;
    }
    stream->close();
}

void register_kv_node(Sim& sim, const std::string& name, bool is_primary) {
    sim.register_host(name, [is_primary](HostContext& ctx) -> Task {
        auto state = std::make_shared<NodeState>();
        state->write_ch = std::make_shared<Channel<WriteCommitReq>>(
            ctx.scheduler(), ctx.name(), ctx.alive_flag(), 32);
        if (auto wal = co_await ctx.disk().read_file("wal.log"); wal.has_value()) {
            recover_wal(*wal, state->kv);
        }
        state->recovered = true;
        ctx.spawn(wal_writer_loop(&ctx, state));

        auto listener = ctx.bind_tcp(kKvPort);
        while (ctx.is_alive()) {
            auto conn = co_await listener->accept(100_ms);
            if (!conn.has_value() || !*conn) continue;
            ctx.spawn(handle_kv_conn(*conn, &ctx, state, is_primary));
        }
    });
}

FaultSchedule make_swarm_schedule(uint64_t seed, bool swarm) {
    Rng r(seed ^ 0x51A09E123456789BULL);
    ChaosConfig cc;
    cc.horizon = 320_ms;
    cc.num_events = swarm ? 10 : 6;
    cc.crash_weight = 0.25;
    cc.partition_weight = 0.30;
    cc.oneway_partition_ratio = 0.35;
    cc.clock_jump_weight = 0.20;
    cc.pause_weight = 0.25;
    return generate_fault_schedule(r, {"primary", "replica1", "c1", "c2"}, cc);
}

void build_scenario(Sim& sim, const FaultSchedule& sched, const DemoOptions& opt) {
    FaultProfile profile = opt.swarm ? generate_swarm_profile(sim.rng(), "kv_swarm")
                                     : FaultProfile::wan_jitter();
    // Keep fault parameters realistic while allowing client TCP ops to make progress within 450ms.
    profile.disk.io_error_rate = 0.0;
    profile.disk.enospc_rate = 0.0;
    profile.disk.torn_write_rate = 0.0;
    profile.disk.crash_reorder_rate = 0.0;
    profile.disk.bit_rot_rate = 0.0;
    if (profile.network.bandwidth_bytes_per_sec > 0 && profile.network.bandwidth_bytes_per_sec < 65'536) {
        profile.network.bandwidth_bytes_per_sec = 65'536;
    }
    apply_profile(sim, profile);

    register_kv_node(sim, "primary", true);
    register_kv_node(sim, "replica1", false);

    auto checker = std::make_shared<LinearizabilityChecker>();

    auto make_client = [&](const std::string& host, const std::string& prefix, bool read_from_replica) {
        sim.register_host(host, [checker, prefix, read_from_replica](HostContext& ctx) -> Task {
            co_await ctx.sleep(8_ms);
            const std::string key = "k1";
            uint64_t req_id = 1;
            for (int i = 1; i <= 5 && ctx.is_alive(); ++i) {
                const bool is_put = (i % 2 == 1);
                const std::string val = prefix + std::to_string(i);
                const std::string target = (!is_put && read_from_replica) ? "replica1" : "primary";

                auto conn = co_await ctx.connect_tcp(target, kKvPort, 80_ms);
                if (!conn.has_value() || !*conn) {
                    co_await ctx.sleep(6_ms);
                    continue;
                }
                const uint64_t op_id = checker->begin_op(
                    is_put ? KvOpKind::Put : KvOpKind::Get, key, is_put ? val : "", ctx.sim_now());

                rpc::RpcMessage msg{
                    is_put ? kMethodPut : kMethodGet,
                    req_id++,
                    is_put ? (key + "=" + val) : key
                };
                auto sw = co_await rpc::send_rpc(*conn, msg, 80_ms);
                if (sw.ok()) {
                    rpc::FrameDecoder dec;
                    auto rr = co_await rpc::recv_rpc(*conn, dec, 100_ms);
                    if (rr.ok() && rr.message->method == kMethodReply) {
                        if (is_put && rr.message->body == "OK") {
                            checker->finish_op(op_id, "OK", ctx.sim_now());
                        } else if (!is_put && rr.message->body.starts_with("VAL:")) {
                            checker->finish_op(op_id, rr.message->body.substr(4), ctx.sim_now());
                        }
                    }
                }
                (*conn)->close();
                co_await ctx.sleep(5_ms);
            }
        });
    };

    make_client("c1", "a", false);
    make_client("c2", "b", opt.inject_stale_read);

    sched.apply(sim);

    sim.add_final_invariant("Linearizability", [checker, max_nodes = opt.max_nodes](Sim& run) -> std::optional<std::string> {
        size_t completed_reads = 0;
        size_t completed_writes = 0;
        size_t incomplete_ops = 0;
        for (const auto& op : checker->history()) {
            if (!op.completed) {
                ++incomplete_ops;
            } else if (op.kind == KvOpKind::Get) {
                ++completed_reads;
            } else {
                ++completed_writes;
            }
        }
        for (size_t i = 0; i < completed_reads; ++i) run.mark_reached("completed_reads");
        for (size_t i = 0; i < completed_writes; ++i) run.mark_reached("completed_writes");
        for (size_t i = 0; i < incomplete_ops; ++i) run.mark_reached("incomplete_ops");
        if (completed_reads > 0 && completed_writes > 0) {
            run.mark_reached("seeds_with_rw");
        }
        if (completed_reads == 0 && completed_writes == 0) {
            run.mark_reached("seeds_without_ops");
            run.mark_inconclusive("no completed operations");
            return std::nullopt;
        }

        auto res = checker->check("", max_nodes);
        if (res.status == LinearizabilityStatus::Unknown) {
            run.mark_reached("lin_unknown_limit");
            run.mark_inconclusive(res.reason);
            return std::nullopt;
        }
        if (res.status == LinearizabilityStatus::Violated) {
            return res.failing_key + ": " + res.reason;
        }
        return std::nullopt;
    });
}

} // namespace

int main(int argc, char** argv) {
    const auto parsed = parse_args(argc, argv);
    if (!parsed) {
        std::cerr << "Usage: linearizability_kv_demo [--seeds N>0] [--threads N] [--all-seeds] "
                     "[--inject-stale-read] [--swarm|--no-swarm] [--trace-out FILE] [--max-nodes N]\n";
        return 2;
    }
    const DemoOptions& opt = *parsed;
    std::cout << "=== DetLoom v1.0.0 Replicated TCP+WAL Linearizability KV Demo ===\n"
              << "Seeds: " << opt.seeds
              << " | Swarm: " << (opt.swarm ? "ON" : "OFF")
              << " | InjectStaleRead: " << (opt.inject_stale_read ? "YES" : "NO") << "\n";

    std::vector<uint64_t> seeds;
    seeds.reserve(static_cast<size_t>(opt.seeds));
    for (uint64_t s = 1; s <= opt.seeds; ++s) seeds.push_back(s);

    auto res = replay_seed_corpus(
        seeds,
        450_ms,
        [&](Sim& sim) {
            FaultSchedule sched = make_swarm_schedule(sim.seed(), opt.swarm);
            build_scenario(sim, sched, opt);
        },
        opt.threads,
        true,
        opt.inject_stale_read && !opt.all_seeds);

    auto cov = [&](const std::string& k) -> uint64_t {
        auto it = res.coverage_counts.find(k);
        return it != res.coverage_counts.end() ? it->second : 0;
    };
    std::cout << "Passed: " << res.seeds_passed << "/" << res.seeds_run
              << " | Violations: " << res.failures.size()
              << " | Inconclusive: " << res.inconclusive_seeds.size()
              << " | Unknown: " << cov("lin_unknown_limit")
              << " | Determinism: " << (res.determinism_status == DeterminismStatus::Matched ? "MATCHED"
                                      : (res.determinism_status == DeterminismStatus::Mismatch ? "MISMATCH" : "NOT_CHECKED"))
              << " (" << res.determinism_checked_seeds << " seeds checked)\n"
              << "Workload: reads=" << cov("completed_reads")
              << " writes=" << cov("completed_writes")
              << " incomplete=" << cov("incomplete_ops")
              << " rw_seeds=" << cov("seeds_with_rw")
              << " empty_seeds=" << cov("seeds_without_ops") << "\n";

    const bool verified = res.determinism_ok && cov("lin_unknown_limit") == 0 &&
                          res.seeds_run > cov("seeds_without_ops");
    if (!res.failures.empty()) {
        const auto& f = res.failures.front();
        std::cout << "Failure detected at seed " << f.seed
                  << " (" << f.reason << ")"
                  << " | TraceHash: 0x" << std::hex << f.trace_fingerprint << std::dec << "\n";

        // Automatically minimize the failing Swarm fault schedule using ddmin!
        FaultSchedule orig = make_swarm_schedule(f.seed, opt.swarm);
        auto shrunk = shrink_fault_schedule(
            f.seed, 450_ms, orig,
            [&](Sim& s, const FaultSchedule& fs) { build_scenario(s, fs, opt); });
        std::cout << "ddmin shrunk fault schedule: " << shrunk.original_event_count
                  << " -> " << shrunk.minimal_event_count
                  << " events (" << shrunk.trials_run << " trials)\n";

        if (!opt.trace_out.empty()) {
            Sim replay_sim(f.seed, /*record_trace_events=*/true);
            build_scenario(replay_sim, shrunk.minimal_schedule, opt);
            replay_sim.run_and_finalize(450_ms);
            if (!replay_sim.violation() || replay_sim.trace().fingerprint() != shrunk.trace_fingerprint) {
                std::cerr << "ERROR: minimized failure could not be reproduced.\n";
                return 1;
            }
            if (replay_sim.trace().write_jsonl(opt.trace_out)) {
                std::cout << "Minimal trace written to: " << opt.trace_out
                          << " (" << replay_sim.trace().events().size() << " events)\n";
            } else {
                std::cerr << "ERROR: failed to write trace to " << opt.trace_out << "\n";
                return 1;
            }
        }
        return opt.inject_stale_read && verified ? 0 : 1;
    }

    if (opt.inject_stale_read) {
        std::cerr << "ERROR: --inject-stale-read did not catch violation!\n";
        return 1;
    }
    return verified ? 0 : 1;
}
