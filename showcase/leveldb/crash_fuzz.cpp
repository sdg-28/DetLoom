#include "disk_env.hpp"
#include "../common/cli_helpers.hpp"
#include "../common/failpoint_cli.hpp"

#include "detloom/chaos.hpp"
#include "detloom/rng.hpp"
#include "detloom/sim.hpp"
#include "detloom/trace.hpp"
#include "leveldb/db.h"
#include "leveldb/iterator.h"
#include "leveldb/write_batch.h"

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <iomanip>
#include <iostream>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

namespace {

using namespace leveldb_demo;
using detloom::DiskFaultConfig;
using detloom::Duration;
using detloom::Rng;
using detloom::Sim;
using detloom::TimePoint;
using detloom::TraceKind;
using detloom::showcase::parse_int_strict;
using detloom::showcase::summarize_diff;
using detloom::VirtualDisk;
namespace showcase = detloom::showcase;

struct FuzzOptions {
    std::string mode = "fuzz"; // "fuzz" | "replay" | "missing-wal-sync" | "missing-dir-sync" | "snapshot-mvcc" | "compaction-failpoint"
    uint64_t seed_start = 1;
    uint64_t num_seeds = 25;
    size_t num_ops = 36;
    bool shrink = true;
    bool expect_bug = false;
    std::string trace_out;
    std::vector<showcase::FailpointCliSpec> failpoints;
};

void print_usage(const char* prog) {
    std::cout
        << "DetLoom LevelDB Automated Crash-Consistency Fuzzer (Unmodified google/leveldb 1.23)\n\n"
        << "Usage: " << prog << " [options]\n"
        << "  --mode <fuzz|replay|missing-wal-sync|missing-dir-sync|snapshot-mvcc|compaction-failpoint>\n"
        << "                                                          Mode (default: fuzz)\n"
        << "  --seed <N>                                              Start/replay seed (default: 1)\n"
        << "  --seeds <N>                                             Number of seeds (default: 25)\n"
        << "  --ops <N>                                               Operations per seed (default: 36)\n"
        << "  --no-shrink                                             Skip ddmin workload shrinking\n"
        << "  --trace-out <path.jsonl>                                Export JSONL trace\n"
        << "  --expect-bug                                            Exit 0 if CrashConsistencyViolation occurs\n"
        << "  --failpoint <name[:prob[:max_fires]]>                   Inject a bounded code-internal failpoint\n"
        << "                                                          (repeatable; compaction-failpoint mode only;\n"
        << "                                                          default prob=1, max_fires=1, 0=unlimited;\n"
        << "                                                          LevelDB point: leveldb.compaction.write)\n"
        << "  -h, --help                                              Show this help\n";
}

bool parse_args(int argc, char** argv, FuzzOptions& opt) {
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
            if (val != "fuzz" && val != "replay" &&
                val != "missing-wal-sync" && val != "missing-dir-sync" &&
                val != "snapshot-mvcc" && val != "compaction-failpoint") {
                std::cerr << "Invalid --mode: " << val << "\n";
                return false;
            }
            opt.mode = std::string(val);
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
        } else if (arg == "--ops" && next_val(val)) {
            uint64_t n = 0;
            if (!parse_int_strict(val, n) || n == 0 || n > 10000) {
                std::cerr << "Invalid --ops value (must be 1..10000): " << val << "\n";
                return false;
            }
            opt.num_ops = static_cast<size_t>(n);
        } else if (arg == "--no-shrink") {
            opt.shrink = false;
        } else if (arg == "--expect-bug") {
            opt.expect_bug = true;
        } else if (arg == "--trace-out" && next_val(val)) {
            if (val.empty()) {
                std::cerr << "Invalid --trace-out path (empty)\n";
                return false;
            }
            opt.trace_out = std::string(val);
        } else {
            std::cerr << "Unknown or incomplete argument: " << arg << "\n";
            return false;
        }
    }
    if (opt.num_seeds - 1 > std::numeric_limits<uint64_t>::max() - opt.seed_start) {
        std::cerr << "Invalid seed range overflow\n";
        return false;
    }
    if (!opt.failpoints.empty() && opt.mode != "compaction-failpoint") {
        std::cerr << "Invalid --failpoint: only supported with --mode compaction-failpoint\n";
        return false;
    }
    return true;
}

enum class OpKind : uint8_t {
    Put,
    Delete,
    Batch,
    Compact,
    CrashLive,
    CrashAtOpSeq,
    SnapshotToggle, // snapshot-mvcc: acquire or verify+release a pinned LevelDB GetSnapshot()
    SnapshotVerify  // snapshot-mvcc: verify pinned GetSnapshot() still matches historical state
};

struct BatchMutation {
    bool is_delete = false;
    std::string key;
    std::string value;
};

struct WorkloadOp {
    OpKind kind = OpKind::Put;
    bool sync = true;
    std::vector<BatchMutation> mutations;
    double torn_write_rate = 0.0;
    double crash_reorder_rate = 0.0;
    uint32_t cut_selector = 0; // Deterministic selector for intermediate op_seq cut
    uint8_t snap_slot = 0;

    std::string describe() const {
        std::ostringstream oss;
        switch (kind) {
            case OpKind::Put:
                oss << "put(" << mutations[0].key << ", len=" << mutations[0].value.size()
                    << ", sync=" << (sync ? "true" : "false") << ")";
                break;
            case OpKind::Delete:
                oss << "del(" << mutations[0].key << ", sync=" << (sync ? "true" : "false") << ")";
                break;
            case OpKind::Batch:
                oss << "batch(n=" << mutations.size() << ", sync=" << (sync ? "true" : "false") << " [";
                for (size_t i = 0; i < mutations.size(); ++i) {
                    if (i > 0) oss << ",";
                    oss << (mutations[i].is_delete ? "-" : "+") << mutations[i].key;
                }
                oss << "])";
                break;
            case OpKind::Compact:
                oss << "compact_range()";
                break;
            case OpKind::CrashLive:
                oss << "crash_live(torn=" << std::fixed << std::setprecision(2) << torn_write_rate
                    << ", reorder=" << crash_reorder_rate << ")";
                break;
            case OpKind::CrashAtOpSeq:
                oss << "crash_op_seq(sel=" << cut_selector
                    << ", torn=" << std::fixed << std::setprecision(2) << torn_write_rate
                    << ", reorder=" << crash_reorder_rate << ")";
                break;
            case OpKind::SnapshotToggle:
                oss << "snapshot_toggle(s" << static_cast<unsigned>(snap_slot) << ")";
                break;
            case OpKind::SnapshotVerify:
                oss << "snapshot_verify(s" << static_cast<unsigned>(snap_slot) << ")";
                break;
        }
        return oss.str();
    }
};

using KvMap = std::map<std::string, std::string>;

std::string make_value(uint64_t seq, size_t len) {
    std::string out(len, static_cast<char>('a' + (seq % 26)));
    const std::string tag = "#" + std::to_string(seq);
    if (out.size() >= tag.size()) {
        out.replace(out.size() - tag.size(), tag.size(), tag);
    }
    return out;
}

std::vector<WorkloadOp> generate_workload(uint64_t seed, size_t num_ops,
                                          bool missing_dir_sync_mode,
                                          bool snapshot_mvcc_mode = false) {
    Rng rng(seed ^ 0xA0761D6478BD642FULL);
    std::vector<WorkloadOp> ops;
    ops.reserve(num_ops);
    uint64_t val_seq = 1;

    auto rand_key = [&]() {
        return "k" + std::to_string(rng.range_u64(0, 7));
    };

    for (size_t i = 0; i < num_ops; ++i) {
        WorkloadOp op;
        const uint64_t roll = rng.range_u64(0, 99);
        if (snapshot_mvcc_mode) {
            if (roll < 24) {
                op.kind = OpKind::Put;
                op.sync = rng.chance(0.65);
                const size_t vlen = static_cast<size_t>(rng.range_u64(32, 4096));
                op.mutations.push_back({false, rand_key(), make_value(val_seq++, vlen)});
            } else if (roll < 36) {
                op.kind = OpKind::Delete;
                op.sync = rng.chance(0.65);
                op.mutations.push_back({true, rand_key(), {}});
            } else if (roll < 50) {
                op.kind = OpKind::Batch;
                op.sync = rng.chance(0.65);
                const size_t cnt = static_cast<size_t>(rng.range_u64(2, 4));
                for (size_t m = 0; m < cnt; ++m) {
                    const bool del = rng.chance(0.30);
                    const size_t vlen = del ? 0 : static_cast<size_t>(rng.range_u64(64, 2048));
                    op.mutations.push_back({del, rand_key(), del ? std::string{} : make_value(val_seq++, vlen)});
                }
            } else if (roll < 66) {
                op.kind = OpKind::SnapshotToggle;
                op.snap_slot = static_cast<uint8_t>(rng.range_u64(0, 1));
            } else if (roll < 78) {
                op.kind = OpKind::SnapshotVerify;
                op.snap_slot = static_cast<uint8_t>(rng.range_u64(0, 1));
            } else if (roll < 90) {
                op.kind = OpKind::Compact;
            } else {
                op.kind = OpKind::CrashLive;
                op.torn_write_rate = 1.0;
                op.crash_reorder_rate = rng.chance(0.5) ? 0.5 : 0.0;
            }
            ops.push_back(std::move(op));
            continue;
        }
        if (roll < 36) {
            op.kind = OpKind::Put;
            op.sync = rng.chance(0.55);
            const size_t vlen = static_cast<size_t>(rng.range_u64(32, 4096));
            op.mutations.push_back({false, rand_key(), make_value(val_seq++, vlen)});
        } else if (roll < 52) {
            op.kind = OpKind::Delete;
            op.sync = rng.chance(0.55);
            op.mutations.push_back({true, rand_key(), {}});
        } else if (roll < 72) {
            op.kind = OpKind::Batch;
            op.sync = rng.chance(0.60);
            const size_t cnt = static_cast<size_t>(rng.range_u64(2, 4));
            for (size_t m = 0; m < cnt; ++m) {
                const bool del = rng.chance(0.30);
                const size_t vlen = del ? 0 : static_cast<size_t>(rng.range_u64(64, 2048));
                op.mutations.push_back({del, rand_key(), del ? std::string{} : make_value(val_seq++, vlen)});
            }
        } else if (roll < 82) {
            op.kind = OpKind::Compact;
        } else if (roll < 92) {
            op.kind = OpKind::CrashLive;
            op.torn_write_rate = rng.chance(0.75) ? 1.0 : 0.0;
            op.crash_reorder_rate = missing_dir_sync_mode ? 0.0 : (rng.chance(0.35) ? 0.5 : 0.0);
        } else {
            op.kind = OpKind::CrashAtOpSeq;
            op.cut_selector = static_cast<uint32_t>(rng.range_u64(0, 10000));
            op.torn_write_rate = rng.chance(0.60) ? 1.0 : 0.0;
            op.crash_reorder_rate = missing_dir_sync_mode ? 0.0 : (rng.chance(0.35) ? 0.5 : 0.0);
        }
        ops.push_back(std::move(op));
    }

    // Ensure at least one final crash recovery check if the random tail ended with writes.
    if (!ops.empty() && ops.back().kind != OpKind::CrashLive &&
        ops.back().kind != OpKind::CrashAtOpSeq) {
        WorkloadOp fin;
        fin.kind = OpKind::CrashLive;
        fin.torn_write_rate = 1.0;
        fin.crash_reorder_rate = 0.0;
        ops.push_back(std::move(fin));
    }
    return ops;
}

KvMap apply_mutations(const KvMap& base, const std::vector<BatchMutation>& muts) {
    KvMap next = base;
    for (const auto& m : muts) {
        if (m.is_delete) {
            next.erase(m.key);
        } else {
            next[m.key] = m.value;
        }
    }
    return next;
}

KvMap read_full_db(DB& db, const Snapshot* snap = nullptr) {
    KvMap out;
    ReadOptions ropt;
    ropt.snapshot = snap;
    ropt.verify_checksums = true;
    std::unique_ptr<Iterator> it(db.NewIterator(ropt));
    for (it->SeekToFirst(); it->Valid(); it->Next()) {
        out.emplace(it->key().ToString(), it->value().ToString());
    }
    if (!it->status().ok()) {
        throw std::runtime_error("Iterator error: " + it->status().ToString());
    }
    return out;
}

struct OpSeqCut {
    uint64_t op_seq = 0;
    std::string label;
    VirtualDisk image;
    size_t model_synced_idx = 0;
    size_t model_latest_idx = 0;
};

struct RunOutcome {
    bool ok = true;
    bool inconclusive = false;
    std::string violation;
    std::string inconclusive_reason;
    size_t failed_step = 0;
    uint64_t synced_writes = 0;
    uint64_t unsynced_writes = 0;
    uint64_t crashes = 0;
    uint64_t compactions = 0;
    uint64_t torn_wals = 0;
    uint64_t op_seq_cuts_tested = 0;
    uint64_t unsynced_rollbacks = 0;
    uint64_t mvcc_snapshots = 0;
    uint64_t mvcc_checks = 0;
    uint64_t failpoint_aborts = 0;
    uint64_t failpoint_retries = 0;
    uint64_t trace_events = 0;
    uint64_t trace_fingerprint = 0;
    std::map<std::string, uint64_t> failpoint_fires;

    bool matches_outcome(const RunOutcome& o) const noexcept {
        return ok == o.ok && inconclusive == o.inconclusive && violation == o.violation &&
               failed_step == o.failed_step && synced_writes == o.synced_writes &&
               unsynced_writes == o.unsynced_writes && crashes == o.crashes &&
               compactions == o.compactions && torn_wals == o.torn_wals &&
               op_seq_cuts_tested == o.op_seq_cuts_tested &&
               unsynced_rollbacks == o.unsynced_rollbacks &&
               mvcc_snapshots == o.mvcc_snapshots && mvcc_checks == o.mvcc_checks &&
               failpoint_aborts == o.failpoint_aborts && failpoint_retries == o.failpoint_retries &&
               failpoint_fires == o.failpoint_fires;
    }
};

RunOutcome execute_workload(uint64_t seed,
                            const std::vector<WorkloadOp>& ops,
                            const std::string& mode,
                            bool record_trace,
                            const std::string& trace_out_path = {},
                            const std::vector<showcase::FailpointCliSpec>& failpoints = {}) {
    RunOutcome out;
    Sim sim(seed, record_trace);
    const bool omit_wal_sync = (mode == "missing-wal-sync");
    const bool durable_metadata = (mode != "missing-dir-sync");
    const bool snapshot_mvcc = (mode == "snapshot-mvcc");
    const bool compaction_failpoint = (mode == "compaction-failpoint");

    sim.trace().record(TimePoint::epoch(), TraceKind::SimStart, "leveldb", {},
                       "seed=" + std::to_string(seed) + " mode=" + mode);

    auto live_disk = std::make_unique<VirtualDisk>(
        "db", sim.scheduler(), Rng(seed ^ 0x5555555555555555ULL), sim.trace());

    // Sound prefix-atomic reference model:
    // history[0] is the canonical recovered state; history[1..m] are atomic writes since last recovery.
    // synced_idx <= m is the index of the most recent acknowledged sync=true write.
    std::vector<KvMap> history(1);
    size_t synced_idx = 0;

    auto open_leveldb = [&](DiskEnv& env, bool create) -> std::pair<std::unique_ptr<DB>, Status> {
        Options options;
        options.env = &env;
        options.create_if_missing = create;
        options.compression = kNoCompression;
        options.write_buffer_size = 16 * 1024; // Small write buffer to trigger frequent SSTable flushes/compactions
        DB* raw = nullptr;
        Status s = DB::Open(options, "db", &raw);
        env.drain();
        return {std::unique_ptr<DB>(raw), s};
    };

    auto disk_env = std::make_unique<DiskEnv>(*live_disk, &sim);
    disk_env->omit_wal_sync = omit_wal_sync;
    disk_env->durable_metadata = durable_metadata;

    std::mutex cut_mutex;
    bool capture_enabled = false;
    size_t cur_synced_idx = 0;
    size_t cur_latest_idx = 0;
    std::vector<OpSeqCut> captured_cuts;
    auto attach_cut_observer = [&](DiskEnv& env) {
        env.observe_seq = [&](uint64_t seq, std::string_view op, const std::string& path,
                              const VirtualDisk& state) {
            std::lock_guard lk(cut_mutex);
            if (!capture_enabled || captured_cuts.size() >= 32) return;
            // Capture deterministic compaction/metadata persistence boundaries.
            if (path.ends_with(".ldb") || path.starts_with("db/MANIFEST-") ||
                path == "db/CURRENT" || path.ends_with(".dbtmp")) {
                captured_cuts.push_back(OpSeqCut{
                    seq, std::string(op) + ":" + path, state, cur_synced_idx, cur_latest_idx
                });
            }
        };
    };
    attach_cut_observer(*disk_env);

    auto [db, open_status] = open_leveldb(*disk_env, true);
    if (!open_status.ok()) {
        out.ok = false;
        out.violation = "AdapterError: initial DB::Open failed: " + open_status.ToString();
        return out;
    }

    const Snapshot* active_snaps[2] = {nullptr, nullptr};
    KvMap snap_expected[2];
    auto release_all_snapshots = [&]() {
        for (int s = 0; s < 2; ++s) {
            if (active_snaps[s] && db) {
                db->ReleaseSnapshot(active_snaps[s]);
            }
            active_snaps[s] = nullptr;
            snap_expected[s].clear();
        }
    };
    auto verify_active_snapshots = [&](size_t step_idx, const std::string& label) -> bool {
        const TimePoint st_t = TimePoint::epoch() + Duration::milliseconds(static_cast<int64_t>(step_idx + 1));
        for (int s = 0; s < 2; ++s) {
            if (!active_snaps[s]) continue;
            KvMap actual;
            try {
                actual = read_full_db(*db, active_snaps[s]);
            } catch (const std::exception& e) {
                out.ok = false;
                out.failed_step = step_idx;
                out.violation = std::string("CrashConsistencyViolation: snapshot read error (") +
                                label + "): " + e.what();
                sim.trace().record(st_t, TraceKind::InvariantFail, "CrashConsistencyViolation",
                                   label, out.violation);
                return false;
            }
            ++out.mvcc_checks;
            if (actual != snap_expected[s]) {
                out.ok = false;
                out.failed_step = step_idx;
                out.violation = "CrashConsistencyViolation: MVCC snapshot s" + std::to_string(s) +
                                " violated after " + label + " (" +
                                summarize_diff(snap_expected[s], actual) + ")";
                sim.trace().record(st_t, TraceKind::InvariantFail, "CrashConsistencyViolation",
                                   label, out.violation);
                return false;
            }
        }
        return true;
    };

    auto verify_crash_image = [&](size_t step_idx, VirtualDisk& crashed_disk,
                                  double torn_rate, double reorder_rate,
                                  size_t min_prefix, size_t max_prefix,
                                  const std::string& cut_label,
                                  bool advance_live) -> bool {
        DiskFaultConfig fcfg;
        fcfg.torn_write_rate = torn_rate;
        fcfg.crash_reorder_rate = reorder_rate;
        crashed_disk.set_fault_config(fcfg);
        const uint64_t prev_torn = crashed_disk.stats().torn_writes;
        crashed_disk.on_host_crash();
        if (crashed_disk.stats().torn_writes > prev_torn) {
            ++out.torn_wals;
        }
        ++out.crashes;

        const TimePoint step_t = TimePoint::epoch() + Duration::milliseconds(static_cast<int64_t>(step_idx + 1));
        sim.trace().record(step_t, TraceKind::HostCrash, "db", cut_label,
                           "torn=" + std::to_string(crashed_disk.stats().torn_writes - prev_torn));

        std::unique_ptr<DiskEnv> local_env;
        DiskEnv* active_env = nullptr;
        if (advance_live) {
            live_disk = std::make_unique<VirtualDisk>(crashed_disk);
            disk_env = std::make_unique<DiskEnv>(*live_disk, &sim);
            disk_env->omit_wal_sync = omit_wal_sync;
            disk_env->durable_metadata = durable_metadata;
            attach_cut_observer(*disk_env);
            active_env = disk_env.get();
        } else {
            local_env = std::make_unique<DiskEnv>(crashed_disk, &sim);
            local_env->omit_wal_sync = omit_wal_sync;
            local_env->durable_metadata = durable_metadata;
            active_env = local_env.get();
        }

        auto [reopened, rs] = open_leveldb(*active_env, false);
        if (!rs.ok()) {
            out.ok = false;
            out.failed_step = step_idx;
            out.violation = "CrashConsistencyViolation: DB::Open failed after crash (" +
                            cut_label + "): " + rs.ToString();
            sim.trace().record(step_t, TraceKind::InvariantFail, "CrashConsistencyViolation",
                               cut_label, out.violation);
            return false;
        }

        KvMap recovered;
        try {
            recovered = read_full_db(*reopened);
        } catch (const std::exception& e) {
            out.ok = false;
            out.failed_step = step_idx;
            out.violation = std::string("CrashConsistencyViolation: ") + e.what();
            sim.trace().record(step_t, TraceKind::InvariantFail, "CrashConsistencyViolation",
                               cut_label, out.violation);
            return false;
        }

        std::optional<size_t> matched_prefix;
        for (size_t k = min_prefix; k <= max_prefix && k < history.size(); ++k) {
            if (recovered == history[k]) {
                matched_prefix = k;
                break;
            }
        }

        if (!matched_prefix.has_value()) {
            out.ok = false;
            out.failed_step = step_idx;
            std::ostringstream oss;
            oss << "CrashConsistencyViolation: recovered state after " << cut_label
                << " matches no legal prefix in [" << min_prefix << ".." << max_prefix << "]"
                << " (diff vs synced_prefix=" << min_prefix << ": "
                << summarize_diff(history[min_prefix], recovered) << ")";
            out.violation = oss.str();
            sim.trace().record(step_t, TraceKind::InvariantFail, "CrashConsistencyViolation",
                               cut_label, out.violation);
            return false;
        }

        if (*matched_prefix < max_prefix) {
            ++out.unsynced_rollbacks;
        }
        sim.trace().record(step_t, TraceKind::HostRestart, "db", cut_label,
                           "recovered_prefix=" + std::to_string(*matched_prefix) +
                           "/" + std::to_string(max_prefix));

        if (advance_live) {
            history.assign(1, history[*matched_prefix]);
            synced_idx = 0;
            {
                std::lock_guard lk(cut_mutex);
                cur_synced_idx = 0;
                cur_latest_idx = 0;
                captured_cuts.clear();
            }
            db = std::move(reopened);
        }
        return true;
    };

    // --mode compaction-failpoint: exercise a real recoverable LevelDB background
    // compaction I/O error branch. LevelDB writes .ldb SSTables on DiskEnv's worker
    // thread; DiskEnv binds that thread to Sim's failpoint state (FailpointThreadBinding).
    // The Writer::Append path evaluates DETLOOM_FAILPOINT("leveldb.compaction.write")
    // and returns IOError when it fires. LevelDB records the background error, rejects
    // subsequent writes, and recovers the previously synced key from WAL on reopen;
    // a capped failpoint then lets the retried compaction succeed.
    if (compaction_failpoint) {
        constexpr const char* kCompactionPoint = "leveldb.compaction.write";
        const KvMap baseline_kv{{"k0", "v0"}};

        auto finish = [&]() -> RunOutcome {
            out.trace_events = sim.trace().event_count();
            out.trace_fingerprint = sim.trace().fingerprint();
            for (const auto& spec : failpoints) {
                out.failpoint_fires[spec.name] = sim.failpoints().fires(spec.name);
            }
            if (!trace_out_path.empty() && !sim.trace().write_jsonl(trace_out_path)) {
                out.ok = false;
                out.violation = "IoWriteError: Failed to write JSONL trace to: " + trace_out_path;
            }
            return out;
        };
        auto fail_scenario = [&](size_t step, const std::string& msg,
                                 bool record_invariant) -> RunOutcome {
            out.ok = false;
            out.failed_step = step;
            out.violation = msg;
            if (record_invariant) {
                sim.trace().record(TimePoint::epoch() +
                                       Duration::milliseconds(static_cast<int64_t>(step + 1)),
                                   TraceKind::InvariantFail, "CrashConsistencyViolation",
                                   "compaction_failpoint", msg);
            }
            return finish();
        };
        auto step_time = [](int64_t ms) {
            return TimePoint::epoch() + Duration::milliseconds(ms);
        };
        auto write_synced = [&](const std::string& key, const std::string& value) -> Status {
            WriteOptions wo;
            wo.sync = true;
            Status s = db->Put(wo, key, value);
            disk_env->drain();
            return s;
        };
        uint64_t ldb_appends_ok = 0;
        auto arm_observer = [&]() {
            disk_env->observe = [&](std::string_view op, const std::string& path,
                                    const VirtualDisk&) {
                if (op == "append" && path.ends_with(".ldb")) ++ldb_appends_ok;
            };
        };
        auto read_kv_or_fail = [&](size_t step, const std::string& label,
                                   KvMap* actual) -> std::optional<RunOutcome> {
            try {
                *actual = read_full_db(*db);
            } catch (const std::exception& e) {
                return fail_scenario(
                    step, std::string("CrashConsistencyViolation: ") + label +
                              " read error: " + e.what(), true);
            }
            return std::nullopt;
        };

        // 1) Durable baseline before arming any failpoint.
        sim.trace().record(step_time(1), TraceKind::Note, "workload", {},
                           "step=0 baseline_put(k0, sync=true)");
        if (Status ws = write_synced("k0", "v0"); !ws.ok()) {
            return fail_scenario(0, "AdapterError: baseline Put(k0) failed: " + ws.ToString(), false);
        }
        ++out.synced_writes;

        // 2) Arm failpoints only after the baseline write so only compaction I/O can hit them.
        for (const auto& spec : failpoints) {
            sim.set_failpoint(spec.name, showcase::to_failpoint_config(spec));
            if (spec.probability > 0.0) {
                sim.expect_sometimes("failpoint:" + spec.name);
            }
        }
        arm_observer();

        // 3) Force a memtable flush/compaction to an SSTable on the bound worker thread.
        sim.trace().record(step_time(2), TraceKind::Note, "workload", {},
                           "step=1 compact_range()");
        db->CompactRange(nullptr, nullptr);
        disk_env->drain();
        ++out.compactions;

        const uint64_t initial_fires = sim.failpoints().fires(kCompactionPoint);
        if (initial_fires > 0) {
            ++out.failpoint_aborts;
            sim.trace().record(step_time(3), TraceKind::Note, "failpoint_io", {},
                               "attempt=0 compaction_failpoint_error=InjectedSSTWriteIOError");
            // A compaction write error becomes LevelDB's sticky background error; a new
            // write probe must fail and must not silently succeed or mutate the DB.
            Status probe = db->Put(WriteOptions(), "probe", "must-not-commit");
            disk_env->drain();
            if (probe.ok() || !probe.IsIOError()) {
                return fail_scenario(
                    1, "CrashConsistencyViolation: DB did not reject a write with IOError "
                       "after injected compaction SST IOError (probe status: " +
                           probe.ToString() + ")", true);
            }
            sim.trace().record(step_time(4), TraceKind::Note, "failpoint_io", {},
                               "write_probe_rejected=1");

            // Release the failed DB/env, capture a crash image, and recover on a fresh env.
            db.reset();
            disk_env->drain();
            VirtualDisk crashed_disk = disk_env->snapshot();
            disk_env.reset();
            DiskFaultConfig fcfg;
            fcfg.torn_write_rate = 1.0;
            fcfg.crash_reorder_rate = 0.5;
            crashed_disk.set_fault_config(fcfg);
            const uint64_t prev_torn = crashed_disk.stats().torn_writes;
            crashed_disk.on_host_crash();
            const uint64_t delta_torn = crashed_disk.stats().torn_writes - prev_torn;
            if (delta_torn > 0) ++out.torn_wals;
            ++out.crashes;
            sim.trace().record(step_time(5), TraceKind::HostCrash, "db",
                               "after_compaction_failpoint",
                               "torn=" + std::to_string(delta_torn));

            live_disk = std::make_unique<VirtualDisk>(crashed_disk);
            disk_env = std::make_unique<DiskEnv>(*live_disk, &sim);
            disk_env->omit_wal_sync = omit_wal_sync;
            disk_env->durable_metadata = durable_metadata;
            auto [reopened, rs] = open_leveldb(*disk_env, /*create=*/false);
            if (!rs.ok()) {
                return fail_scenario(
                    1, "CrashConsistencyViolation: DB::Open after compaction failpoint "
                       "crash failed: " + rs.ToString(), true);
            }
            db = std::move(reopened);
            KvMap recovered;
            if (auto rf = read_kv_or_fail(1, "post-recovery", &recovered)) return *rf;
            if (recovered != baseline_kv) {
                return fail_scenario(
                    1, "CrashConsistencyViolation: recovered KV after compaction failpoint "
                       "mismatch: " + summarize_diff(baseline_kv, recovered), true);
            }
            sim.trace().record(step_time(6), TraceKind::HostRestart, "db",
                               "after_compaction_failpoint", "recovered=baseline_k0");

            // Retry compaction on the fresh env. With a bounded failpoint (e.g. max_fires=1)
            // the SSTable write must now complete; an unbounded point keeps failing and is
            // reported as INCONCLUSIVE rather than a false violation.
            ldb_appends_ok = 0;
            arm_observer();
            sim.trace().record(step_time(7), TraceKind::Note, "workload", {},
                               "step=2 compact_range(retry)");
            db->CompactRange(nullptr, nullptr);
            disk_env->drain();
            ++out.compactions;
            const uint64_t retry_fires = sim.failpoints().fires(kCompactionPoint);
            if (ldb_appends_ok == 0) {
                if (retry_fires > initial_fires) {
                    out.inconclusive = true;
                    out.inconclusive_reason =
                        "compaction failpoint remained armed on retry (use a bounded "
                        "max_fires such as 1)";
                    return finish();
                }
                return fail_scenario(
                    2, "CrashConsistencyViolation: retry compaction produced no successful "
                       ".ldb append after failpoint was exhausted", true);
            }
            ++out.failpoint_retries;
            sim.trace().record(step_time(8), TraceKind::Note, "failpoint_io", {},
                               "attempt=1 retry_succeeded ldb_appends_ok=" +
                                   std::to_string(ldb_appends_ok));
        } else {
            // Default-off, probability-0, or a non-matching point name: compaction must have
            // succeeded normally and the DB content must be intact.
            if (ldb_appends_ok == 0) {
                return fail_scenario(
                    1, "AdapterError: compaction produced no .ldb append without an "
                       "injected failure", false);
            }
            KvMap actual;
            if (auto rf = read_kv_or_fail(1, "post-clean-compaction", &actual)) return *rf;
            if (actual != baseline_kv) {
                return fail_scenario(
                    1, "CrashConsistencyViolation: KV mismatch after clean compaction: " +
                           summarize_diff(baseline_kv, actual), true);
            }
            sim.trace().record(step_time(3), TraceKind::Note, "failpoint_io", {},
                               "attempt=0 no_failpoint_fired ldb_appends_ok=" +
                                   std::to_string(ldb_appends_ok));
        }

        // 4) Common post-scenario write and KV verification.
        sim.trace().record(step_time(9), TraceKind::Note, "workload", {},
                           "step=3 put(k1, sync=true)");
        if (Status ws = write_synced("k1", "v1"); !ws.ok()) {
            return fail_scenario(3, "AdapterError: Put(k1) failed: " + ws.ToString(), false);
        }
        ++out.synced_writes;
        KvMap expected = baseline_kv;
        expected["k1"] = "v1";
        KvMap actual;
        if (auto rf = read_kv_or_fail(3, "final", &actual)) return *rf;
        if (actual != expected) {
            return fail_scenario(
                3, "CrashConsistencyViolation: final KV mismatch: " +
                       summarize_diff(expected, actual), true);
        }
        auto unmet = sim.unmet_sometimes();
        if (!unmet.empty()) {
            out.inconclusive = true;
            std::string reason = "unmet coverage expectation(s):";
            for (const auto& name : unmet) reason += " " + name;
            out.inconclusive_reason = std::move(reason);
        }
        return finish();
    }

    for (size_t step = 0; step < ops.size(); ++step) {
        const WorkloadOp& op = ops[step];
        const TimePoint step_t = TimePoint::epoch() + Duration::milliseconds(static_cast<int64_t>(step + 1));
        sim.trace().record(step_t, TraceKind::Note, "workload", {},
                           "step=" + std::to_string(step) + " " + op.describe());

        if (op.kind == OpKind::Put || op.kind == OpKind::Delete || op.kind == OpKind::Batch) {
            WriteBatch wb;
            for (const auto& m : op.mutations) {
                if (m.is_delete) wb.Delete(m.key);
                else wb.Put(m.key, m.value);
            }
            WriteOptions wopt;
            wopt.sync = op.sync;
            Status s = db->Write(wopt, &wb);
            disk_env->drain();
            if (!s.ok()) {
                out.ok = false;
                out.failed_step = step;
                out.violation = "AdapterError: db->Write failed: " + s.ToString();
                return out;
            }
            history.push_back(apply_mutations(history.back(), op.mutations));
            if (op.sync) {
                synced_idx = history.size() - 1;
                ++out.synced_writes;
            } else {
                ++out.unsynced_writes;
            }
            {
                std::lock_guard lk(cut_mutex);
                cur_synced_idx = synced_idx;
                cur_latest_idx = history.size() - 1;
            }
        } else if (op.kind == OpKind::Compact) {
            {
                std::lock_guard lk(cut_mutex);
                cur_synced_idx = synced_idx;
                cur_latest_idx = history.size() - 1;
                captured_cuts.clear(); // Refresh op_seq cuts for each compaction epoch.
                capture_enabled = true;
            }
            db->CompactRange(nullptr, nullptr);
            disk_env->drain();
            {
                std::lock_guard lk(cut_mutex);
                capture_enabled = false;
            }
            ++out.compactions;
            if (snapshot_mvcc && !verify_active_snapshots(step, "compact_range")) {
                break;
            }
        } else if (op.kind == OpKind::SnapshotToggle) {
            const int s = static_cast<int>(op.snap_slot & 1U);
            if (!active_snaps[s]) {
                active_snaps[s] = db->GetSnapshot();
                snap_expected[s] = history.back();
                ++out.mvcc_snapshots;
                if (!verify_active_snapshots(step, "snapshot_open")) {
                    break;
                }
            } else {
                if (!verify_active_snapshots(step, "snapshot_close")) {
                    break;
                }
                db->ReleaseSnapshot(active_snaps[s]);
                active_snaps[s] = nullptr;
                snap_expected[s].clear();
            }
        } else if (op.kind == OpKind::SnapshotVerify) {
            if (!verify_active_snapshots(step, "snapshot_verify")) {
                break;
            }
        } else if (op.kind == OpKind::CrashLive) {
            VirtualDisk image = disk_env->snapshot();
            release_all_snapshots();
            db.reset();
            disk_env->drain();
            disk_env.reset();
            if (!verify_crash_image(step, image, op.torn_write_rate, op.crash_reorder_rate,
                                    synced_idx, history.size() - 1, "live", true)) {
                break;
            }
        } else if (op.kind == OpKind::CrashAtOpSeq) {
            std::optional<OpSeqCut> picked_cut;
            {
                std::lock_guard lk(cut_mutex);
                if (!captured_cuts.empty()) {
                    picked_cut.emplace(captured_cuts[op.cut_selector % captured_cuts.size()]);
                }
            }
            if (picked_cut.has_value()) {
                VirtualDisk image = picked_cut->image;
                ++out.op_seq_cuts_tested;
                if (!verify_crash_image(step, image, op.torn_write_rate, op.crash_reorder_rate,
                                        picked_cut->model_synced_idx, picked_cut->model_latest_idx,
                                        "op_seq#" + std::to_string(picked_cut->op_seq) + ":" + picked_cut->label,
                                        false)) {
                    break;
                }
            } else {
                // Fall back to a live crash if no intermediate compaction/metadata cut occurred yet.
                VirtualDisk image = disk_env->snapshot();
                release_all_snapshots();
                db.reset();
                disk_env->drain();
                disk_env.reset();
                if (!verify_crash_image(step, image, op.torn_write_rate, op.crash_reorder_rate,
                                        synced_idx, history.size() - 1, "live-fallback", true)) {
                    break;
                }
            }
        }
    }

    release_all_snapshots();
    db.reset();
    if (disk_env) {
        disk_env->drain();
        disk_env.reset();
    }

    if (out.ok && (out.synced_writes == 0 || out.crashes == 0 ||
                   (snapshot_mvcc && (out.mvcc_snapshots == 0 || out.mvcc_checks == 0)))) {
        out.inconclusive = true;
        out.inconclusive_reason = "insufficient workload coverage (synced_writes=" +
                                  std::to_string(out.synced_writes) + ", crashes=" +
                                  std::to_string(out.crashes) + ")";
    }

    out.trace_events = sim.trace().event_count();
    out.trace_fingerprint = sim.trace().fingerprint();
    if (!trace_out_path.empty()) {
        if (!sim.trace().write_jsonl(trace_out_path)) {
            out.ok = false;
            out.violation = "IoWriteError: Failed to write JSONL trace to: " + trace_out_path;
        }
    }
    return out;
}

// Zeller's ddmin over WorkloadOp vector preserving CrashConsistencyViolation.
struct WorkloadShrinkResult {
    size_t original_ops = 0;
    size_t minimal_ops = 0;
    size_t trials = 0;
    std::vector<WorkloadOp> minimal_workload;
    RunOutcome outcome;
};

WorkloadShrinkResult shrink_workload(uint64_t seed,
                                     const std::vector<WorkloadOp>& failing_ops,
                                     const std::string& mode) {
    WorkloadShrinkResult res;
    res.original_ops = failing_ops.size();
    res.outcome = execute_workload(seed, failing_ops, mode, false);

    auto dd = detloom::ddmin_shrink(
        failing_ops,
        [&](const std::vector<WorkloadOp>& cand) -> bool {
            if (cand.empty()) return false;
            RunOutcome cand_out = execute_workload(seed, cand, mode, false);
            if (!cand_out.ok && cand_out.violation.starts_with("CrashConsistencyViolation:")) {
                res.outcome = std::move(cand_out);
                return true;
            }
            return false;
        },
        /*try_empty=*/false);

    res.trials = dd.trials_run;
    res.minimal_workload = std::move(dd.minimal);
    res.minimal_ops = res.minimal_workload.size();
    return res;
}

} // namespace

int main(int argc, char** argv) {
    FuzzOptions opt;
    if (!parse_args(argc, argv, opt)) {
        print_usage(argv[0]);
        return 2;
    }

    const bool is_injected_fault =
        (opt.mode == "missing-wal-sync" || opt.mode == "missing-dir-sync");
    const bool missing_dir_sync = (opt.mode == "missing-dir-sync");

    if (opt.mode == "compaction-failpoint") {
        RunOutcome r1 = execute_workload(opt.seed_start, {}, opt.mode,
                                         !opt.trace_out.empty(), opt.trace_out,
                                         opt.failpoints);
        if (r1.violation.starts_with("IoWriteError:")) {
            std::cerr << r1.violation << "\n";
            return 2;
        }
        RunOutcome r2 = execute_workload(opt.seed_start, {}, opt.mode, false, {},
                                         opt.failpoints);
        const bool matched = r1.matches_outcome(r2) &&
                             r1.trace_fingerprint == r2.trace_fingerprint;

        std::cout << "=== DetLoom x LevelDB Compaction-Failpoint Scenario (seed="
                  << opt.seed_start << ") ===\n"
                  << "  Synced writes: " << r1.synced_writes
                  << " | Failpoint aborts: " << r1.failpoint_aborts
                  << " | Retry successes: " << r1.failpoint_retries
                  << " | Compactions: " << r1.compactions
                  << " | Crashes: " << r1.crashes
                  << " | Torn WALs: " << r1.torn_wals << "\n";
        if (!r1.failpoint_fires.empty()) {
            std::cout << "  Failpoints fired:";
            for (const auto& [name, fires] : r1.failpoint_fires) {
                std::cout << " " << name << "=" << fires;
            }
            std::cout << "\n";
        }
        std::cout << "  TraceHash     : 0x" << std::hex << r1.trace_fingerprint << std::dec << "\n"
                  << "  Replay check  : " << (matched ? "[REPLAY MATCH]" : "[REPLAY MISMATCH!]") << "\n";
        if (!r1.ok) {
            std::cout << "  VIOLATION @ step " << r1.failed_step << ": " << r1.violation << "\n";
        } else if (r1.inconclusive) {
            std::cout << "  Status: INCONCLUSIVE (" << r1.inconclusive_reason << ")\n";
        } else {
            std::cout << "  Status: PASSED\n";
        }
        if (!opt.trace_out.empty()) {
            std::cout << "  Wrote JSONL trace to: " << opt.trace_out
                      << " (" << r1.trace_events << " events)\n";
        }
        if (!matched) return 3;
        if (!r1.ok) {
            return (opt.expect_bug && r1.violation.starts_with("CrashConsistencyViolation:"))
                       ? 0 : 1;
        }
        if (r1.inconclusive) return 1;
        return 0;
    }

    if (opt.mode == "replay") {
        auto ops = generate_workload(opt.seed_start, opt.num_ops, false);
        RunOutcome r1 = execute_workload(opt.seed_start, ops, "fuzz",
                                         !opt.trace_out.empty(), opt.trace_out);
        if (r1.violation.starts_with("IoWriteError:")) {
            std::cerr << r1.violation << "\n";
            return 2;
        }
        RunOutcome r2 = execute_workload(opt.seed_start, ops, "fuzz", false);
        const bool matched = r1.matches_outcome(r2);

        std::cout << "=== DetLoom x LevelDB Replay (seed=" << opt.seed_start << ") ===\n"
                  << "  Synced writes: " << r1.synced_writes
                  << " | Unsynced: " << r1.unsynced_writes
                  << " | Compactions: " << r1.compactions
                  << " | Crashes: " << r1.crashes
                  << " | OpSeq cuts: " << r1.op_seq_cuts_tested
                  << " | Torn WALs: " << r1.torn_wals << "\n"
                  << "  TraceHash    : 0x" << std::hex << r1.trace_fingerprint << std::dec << "\n"
                  << "  Replay check : " << (matched ? "[REPLAY MATCH]" : "[REPLAY MISMATCH!]") << "\n";
        if (!r1.ok) {
            std::cout << "  VIOLATION @ step " << r1.failed_step << ": " << r1.violation << "\n";
        } else if (r1.inconclusive) {
            std::cout << "  Status: INCONCLUSIVE (" << r1.inconclusive_reason << ")\n";
        } else {
            std::cout << "  Status: PASSED\n";
        }
        if (!opt.trace_out.empty()) {
            std::cout << "  Wrote JSONL trace to: " << opt.trace_out
                      << " (" << r1.trace_events << " events)\n";
        }
        if (!matched) return 3;
        if (r1.inconclusive) return 1;
        if (opt.expect_bug) {
            return (!r1.ok && r1.violation.starts_with("CrashConsistencyViolation:")) ? 0 : 1;
        }
        return r1.ok ? 0 : 1;
    }

    std::cout << "=== DetLoom LevelDB Crash-Consistency Fuzzer ===\n"
              << "  Mode: " << opt.mode << " | Ops/seed: " << opt.num_ops
              << " | Seeds: " << opt.seed_start << ".." << (opt.seed_start + opt.num_seeds - 1) << "\n";

    uint64_t passed = 0;
    uint64_t inconclusive = 0;
    uint64_t total_crashes = 0;
    uint64_t total_compactions = 0;
    uint64_t total_torn_wals = 0;
    uint64_t total_op_seq_cuts = 0;
    uint64_t total_unsynced_rollbacks = 0;
    uint64_t total_mvcc_snaps = 0;
    uint64_t total_mvcc_checks = 0;

    std::optional<uint64_t> fail_seed;
    std::vector<WorkloadOp> fail_ops;
    RunOutcome fail_outcome;

    for (uint64_t i = 0; i < opt.num_seeds; ++i) {
        const uint64_t seed = opt.seed_start + i;
        auto ops = generate_workload(seed, opt.num_ops, missing_dir_sync, opt.mode == "snapshot-mvcc");
        RunOutcome r = execute_workload(seed, ops, opt.mode, false);
        total_crashes += r.crashes;
        total_compactions += r.compactions;
        total_torn_wals += r.torn_wals;
        total_op_seq_cuts += r.op_seq_cuts_tested;
        total_unsynced_rollbacks += r.unsynced_rollbacks;
        total_mvcc_snaps += r.mvcc_snapshots;
        total_mvcc_checks += r.mvcc_checks;

        if (!r.ok) {
            fail_seed = seed;
            fail_ops = std::move(ops);
            fail_outcome = std::move(r);
            break;
        }
        if (r.inconclusive) {
            ++inconclusive;
        } else {
            ++passed;
        }
    }

    std::cout << "  Completed " << (passed + inconclusive + (fail_seed ? 1 : 0)) << " seeds: "
              << passed << " passed, " << (fail_seed ? 1 : 0) << " failed";
    if (inconclusive > 0) std::cout << ", " << inconclusive << " inconclusive";
    std::cout << "\n"
              << "  Coverage: crashes=" << total_crashes
              << " compactions=" << total_compactions
              << " op_seq_cuts=" << total_op_seq_cuts
              << " torn_wals=" << total_torn_wals
              << " unsynced_rollbacks=" << total_unsynced_rollbacks;
    if (opt.mode == "snapshot-mvcc") {
        std::cout << " mvcc_snapshots=" << total_mvcc_snaps
                  << " mvcc_checks=" << total_mvcc_checks;
    }
    std::cout << "\n";

    if (!fail_seed.has_value()) {
        if (inconclusive > 0 || total_crashes == 0) {
            std::cerr << "INCONCLUSIVE: insufficient workload coverage\n";
            return 1;
        }
        std::cout << "  No crash-consistency violations found.\n";
        return opt.expect_bug ? 1 : 0;
    }

    std::cout << (is_injected_fault ? "\n[INJECTED FAULT: " + opt.mode + "]\n"
                                    : "\n[CRASH CONSISTENCY VIOLATION]\n")
              << "  Failing seed : " << *fail_seed << "\n"
              << "  Failed step  : " << fail_outcome.failed_step << "\n"
              << "  Violation    : " << fail_outcome.violation << "\n";

    if (!fail_outcome.violation.starts_with("CrashConsistencyViolation:")) {
        std::cerr << "Unexpected non-oracle failure\n";
        return 1;
    }

    RunOutcome replay_check = execute_workload(*fail_seed, fail_ops, opt.mode, false);
    const bool verified = (!replay_check.ok && replay_check.matches_outcome(fail_outcome));
    std::cout << "  TraceHash    : 0x" << std::hex << fail_outcome.trace_fingerprint << std::dec << "\n"
              << "  Replay check : " << (verified ? "[REPLAY MATCH]" : "[REPLAY MISMATCH!]") << "\n";
    if (!verified) return 3;

    std::vector<WorkloadOp> final_ops = fail_ops;
    RunOutcome final_expected = fail_outcome;

    if (opt.shrink) {
        std::cout << "\n[SHRINKING WORKLOAD WITH ddmin...]\n";
        WorkloadShrinkResult shrunk = shrink_workload(*fail_seed, fail_ops, opt.mode);
        std::cout << "  Reduced ops: " << shrunk.original_ops << " -> " << shrunk.minimal_ops
                  << " ops (" << shrunk.trials << " ddmin trials)\n"
                  << "  Minimal violation @ step " << shrunk.outcome.failed_step << ": "
                  << shrunk.outcome.violation << "\n"
                  << "  Minimal workload:\n";
        for (size_t i = 0; i < shrunk.minimal_workload.size(); ++i) {
            std::cout << "    [" << i << "] " << shrunk.minimal_workload[i].describe() << "\n";
        }
        final_ops = std::move(shrunk.minimal_workload);
        final_expected = std::move(shrunk.outcome);
    }

    if (opt.shrink || !opt.trace_out.empty()) {
        RunOutcome final_run = execute_workload(*fail_seed, final_ops, opt.mode,
                                                !opt.trace_out.empty(), opt.trace_out);
        if (final_run.violation.starts_with("IoWriteError:")) {
            std::cerr << final_run.violation << "\n";
            return 2;
        }
        if (final_run.ok || !final_run.matches_outcome(final_expected)) {
            std::cerr << "Final minimized workload replay mismatch\n";
            return 3;
        }
        if (!opt.trace_out.empty()) {
            std::cout << "  Exported trace JSONL: " << opt.trace_out
                      << " (" << final_run.trace_events << " events)\n";
        }
    }

    return opt.expect_bug ? 0 : 1;
}
