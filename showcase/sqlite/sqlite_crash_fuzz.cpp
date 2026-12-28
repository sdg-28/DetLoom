#include "sqlite_vfs.hpp"
#include "../common/cli_helpers.hpp"
#include "../common/failpoint_cli.hpp"

#include "detloom/chaos.hpp"
#include "detloom/rng.hpp"
#include "detloom/sim.hpp"
#include "detloom/trace.hpp"

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <iomanip>
#include <iostream>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

namespace {

using namespace detloom_sqlite;
using detloom::DiskFaultConfig;
using detloom::Duration;
using detloom::Rng;
using detloom::Sim;
using detloom::TimePoint;
using detloom::TraceKind;
using detloom::VirtualDisk;
using detloom::showcase::parse_int_strict;
using detloom::showcase::summarize_diff;
namespace showcase = detloom::showcase;

struct FuzzOptions {
    std::string mode = "fuzz";       // "fuzz" | "replay" | "missing-sync" | "wal-mvcc" | "pragma-chaos" | "sync-failpoint"
    std::string journal = "both";    // "delete" | "wal" | "both"
    uint64_t seed_start = 1;
    uint64_t num_seeds = 24;
    size_t num_ops = 32;
    bool shrink = true;
    bool expect_bug = false;
    std::string trace_out;
    std::vector<showcase::FailpointCliSpec> failpoints;
};

void print_usage(const char* prog) {
    std::cout
        << "DetLoom SQLite 3 Automated VFS Crash-Consistency Fuzzer (Unmodified SQLite 3.49.1)\n\n"
        << "Usage: " << prog << " [options]\n"
        << "  --mode <fuzz|replay|missing-sync|wal-mvcc|pragma-chaos|sync-failpoint>\n"
        << "                                     Execution mode (default: fuzz)\n"
        << "  --journal <delete|wal|both>        SQLite journal mode (default: both)\n"
        << "  --seed <N>                         Start/replay seed (default: 1)\n"
        << "  --seeds <N>                        Number of seeds (default: 24)\n"
        << "  --ops <N>                          Operations per seed (default: 32)\n"
        << "  --no-shrink                        Skip ddmin workload shrinking\n"
        << "  --trace-out <path.jsonl>           Export JSONL trace\n"
        << "  --expect-bug                       Exit 0 if SqliteCrashViolation occurs\n"
        << "  --failpoint <name[:prob[:max_fires]]>\n"
        << "                                     Inject a bounded code-internal failpoint (repeatable;\n"
        << "                                     sync-failpoint mode only; default prob=1, max_fires=1,\n"
        << "                                     0=unlimited; SQLite point: sqlite.vfs.sync)\n"
        << "  -h, --help                         Show this help\n";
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
            if (val != "fuzz" && val != "replay" && val != "missing-sync" &&
                val != "wal-mvcc" && val != "pragma-chaos" && val != "sync-failpoint") {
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
        } else if (arg == "--journal" && next_val(val)) {
            if (val != "delete" && val != "wal" && val != "both") {
                std::cerr << "Invalid --journal: " << val << "\n";
                return false;
            }
            opt.journal = std::string(val);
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
    if (!opt.failpoints.empty() && opt.mode != "sync-failpoint") {
        std::cerr << "Invalid --failpoint: only supported with --mode sync-failpoint\n";
        return false;
    }
    return true;
}

enum class SqlOpKind : uint8_t {
    TxnWrite,
    TxnRollback,
    Maintenance, // WAL checkpoint(TRUNCATE/PASSIVE) in WAL mode, VACUUM in DELETE mode
    DiskFullTxn, // Transient ENOSPC (SQLITE_FULL) injection + post-abort crash atomicity check
    CrashLive,
    CrashMidCommit,
    ReaderToggle,     // wal-mvcc: open/close a concurrent WAL snapshot reader (0 or 1)
    ReaderVerify,     // wal-mvcc: verify active WAL snapshot reader still sees its exact pinned snapshot
    SavepointTxn,     // pragma-chaos: nested SAVEPOINT + ROLLBACK TO + outer COMMIT
    SwitchJournalMode // pragma-chaos: runtime DELETE<->WAL<->TRUNCATE<->PERSIST switch + mid-switch crash
};

struct RowMutation {
    bool is_delete = false;
    std::string key;
    std::string value;
};

struct SqlOp {
    SqlOpKind kind = SqlOpKind::TxnWrite;
    std::vector<RowMutation> mutations;
    double torn_write_rate = 1.0;
    double crash_reorder_rate = 0.5;
    double enospc_rate = 0.0;
    uint32_t cut_selector = 0;
    uint32_t recovery_cut_selector = 0;
    uint8_t reader_idx = 0;

    std::string describe() const {
        std::ostringstream oss;
        switch (kind) {
            case SqlOpKind::TxnWrite:
            case SqlOpKind::TxnRollback:
            case SqlOpKind::DiskFullTxn:
            case SqlOpKind::CrashMidCommit: {
                if (kind == SqlOpKind::TxnWrite) oss << "txn_commit(";
                else if (kind == SqlOpKind::TxnRollback) oss << "txn_rollback(";
                else if (kind == SqlOpKind::DiskFullTxn) oss << "disk_full_txn(";
                else oss << "crash_mid_commit(";
                for (size_t i = 0; i < mutations.size(); ++i) {
                    if (i > 0) oss << ",";
                    oss << (mutations[i].is_delete ? "-" : "+") << mutations[i].key;
                    if (!mutations[i].is_delete) oss << "[" << mutations[i].value.size() << "]";
                }
                if (kind == SqlOpKind::DiskFullTxn) {
                    oss << "; enospc=" << std::fixed << std::setprecision(2) << enospc_rate
                        << ", torn=" << torn_write_rate << ", reorder=" << crash_reorder_rate;
                } else if (kind == SqlOpKind::CrashMidCommit) {
                    oss << "; sel=" << cut_selector << ", rec_sel=" << recovery_cut_selector
                        << ", torn=" << std::fixed << std::setprecision(2) << torn_write_rate
                        << ", reorder=" << crash_reorder_rate;
                }
                oss << ")";
                break;
            }
            case SqlOpKind::Maintenance:
                oss << "maintenance(checkpoint/vacuum)";
                break;
            case SqlOpKind::CrashLive:
                oss << "crash_live(torn=" << std::fixed << std::setprecision(2) << torn_write_rate
                    << ", reorder=" << crash_reorder_rate << ")";
                break;
            case SqlOpKind::ReaderToggle:
                oss << "reader_toggle(r" << static_cast<unsigned>(reader_idx) << ")";
                break;
            case SqlOpKind::ReaderVerify:
                oss << "reader_verify(r" << static_cast<unsigned>(reader_idx) << ")";
                break;
            case SqlOpKind::SavepointTxn:
                oss << "savepoint_txn(n=" << mutations.size() << ")";
                break;
            case SqlOpKind::SwitchJournalMode:
                oss << "switch_journal_mode(target=" << static_cast<unsigned>(reader_idx)
                    << ", sel=" << cut_selector << ")";
                break;
        }
        return oss.str();
    }
};

using KvMap = std::map<std::string, std::string>;

std::string make_sql_val(uint64_t seq, size_t len) {
    std::string out(len, static_cast<char>('a' + (seq % 26)));
    const std::string tag = "_" + std::to_string(seq);
    if (out.size() >= tag.size()) {
        out.replace(out.size() - tag.size(), tag.size(), tag);
    }
    return out;
}

std::vector<SqlOp> generate_workload(uint64_t seed, size_t num_ops,
                                     bool wal_mvcc = false, bool pragma_chaos = false) {
    Rng rng(seed ^ 0x517CC1B727220A95ULL);
    std::vector<SqlOp> ops;
    ops.reserve(num_ops + 1);
    uint64_t vseq = 1;

    auto rand_key = [&]() { return "k" + std::to_string(rng.range_u64(0, 9)); };
    auto rand_mutations = [&](size_t min_n, size_t max_n) {
        std::vector<RowMutation> muts;
        const size_t cnt = static_cast<size_t>(rng.range_u64(min_n, max_n));
        for (size_t i = 0; i < cnt; ++i) {
            const bool del = rng.chance(0.25);
            const size_t len = del ? 0 : static_cast<size_t>(rng.range_u64(64, 3200));
            muts.push_back({del, rand_key(), del ? std::string{} : make_sql_val(vseq++, len)});
        }
        return muts;
    };

    for (size_t i = 0; i < num_ops; ++i) {
        SqlOp op;
        const uint64_t roll = rng.range_u64(0, 99);
        if (pragma_chaos) {
            if (roll < 28) {
                op.kind = SqlOpKind::TxnWrite;
                op.mutations = rand_mutations(1, 3);
            } else if (roll < 44) {
                op.kind = SqlOpKind::SavepointTxn;
                op.mutations = rand_mutations(2, 3);
            } else if (roll < 58) {
                op.kind = SqlOpKind::SwitchJournalMode;
                op.reader_idx = static_cast<uint8_t>(rng.range_u64(0, 3)); // 0=DELETE,1=WAL,2=TRUNCATE,3=PERSIST
                op.cut_selector = static_cast<uint32_t>(rng.range_u64(0, 10000));
                op.torn_write_rate = 1.0;
                op.crash_reorder_rate = rng.chance(0.65) ? 0.5 : 0.0;
            } else if (roll < 68) {
                op.kind = SqlOpKind::Maintenance;
            } else if (roll < 78) {
                op.kind = SqlOpKind::DiskFullTxn;
                op.mutations = rand_mutations(1, 3);
                op.enospc_rate = 0.45;
                op.torn_write_rate = 1.0;
                op.crash_reorder_rate = rng.chance(0.65) ? 0.5 : 0.0;
            } else if (roll < 90) {
                op.kind = SqlOpKind::CrashMidCommit;
                op.mutations = rand_mutations(1, 3);
                op.cut_selector = static_cast<uint32_t>(rng.range_u64(0, 10000));
                op.recovery_cut_selector = static_cast<uint32_t>(rng.range_u64(0, 10000));
                op.torn_write_rate = 1.0;
                op.crash_reorder_rate = rng.chance(0.65) ? 0.5 : 0.0;
            } else {
                op.kind = SqlOpKind::CrashLive;
                op.torn_write_rate = 1.0;
                op.crash_reorder_rate = rng.chance(0.65) ? 0.5 : 0.0;
            }
            ops.push_back(std::move(op));
            continue;
        }
        if (wal_mvcc) {
            if (roll < 34) {
                op.kind = SqlOpKind::TxnWrite;
                op.mutations = rand_mutations(1, 3);
            } else if (roll < 56) {
                op.kind = SqlOpKind::ReaderToggle;
                op.reader_idx = static_cast<uint8_t>(rng.range_u64(0, 1));
            } else if (roll < 74) {
                op.kind = SqlOpKind::ReaderVerify;
                op.reader_idx = static_cast<uint8_t>(rng.range_u64(0, 1));
            } else if (roll < 86) {
                op.kind = SqlOpKind::Maintenance;
            } else {
                op.kind = SqlOpKind::CrashLive;
                op.torn_write_rate = 1.0;
                op.crash_reorder_rate = rng.chance(0.65) ? 0.5 : 0.0;
            }
            ops.push_back(std::move(op));
            continue;
        }
        if (roll < 38) {
            op.kind = SqlOpKind::TxnWrite;
            op.mutations = rand_mutations(1, 3);
        } else if (roll < 48) {
            op.kind = SqlOpKind::TxnRollback;
            op.mutations = rand_mutations(1, 3);
        } else if (roll < 58) {
            op.kind = SqlOpKind::Maintenance;
        } else if (roll < 68) {
            op.kind = SqlOpKind::DiskFullTxn;
            op.mutations = rand_mutations(1, 3);
            op.enospc_rate = 0.45;
            op.torn_write_rate = 1.0;
            op.crash_reorder_rate = rng.chance(0.65) ? 0.5 : 0.0;
        } else if (roll < 84) {
            op.kind = SqlOpKind::CrashMidCommit;
            op.mutations = rand_mutations(1, 3);
            op.cut_selector = static_cast<uint32_t>(rng.range_u64(0, 10000));
            op.recovery_cut_selector = static_cast<uint32_t>(rng.range_u64(0, 10000));
            op.torn_write_rate = 1.0;
            op.crash_reorder_rate = rng.chance(0.65) ? 0.5 : 0.0;
        } else {
            op.kind = SqlOpKind::CrashLive;
            op.torn_write_rate = 1.0;
            op.crash_reorder_rate = rng.chance(0.65) ? 0.5 : 0.0;
        }
        ops.push_back(std::move(op));
    }

    // Ensure at least one final crash recovery check when num_ops >= 2.
    if (ops.size() >= 2 && ops.back().kind != SqlOpKind::CrashLive &&
        ops.back().kind != SqlOpKind::CrashMidCommit) {
        SqlOp fin;
        fin.kind = SqlOpKind::CrashLive;
        fin.torn_write_rate = 1.0;
        fin.crash_reorder_rate = 0.5;
        ops.push_back(std::move(fin));
    }
    return ops;
}

KvMap apply_mutations(const KvMap& base, const std::vector<RowMutation>& muts) {
    KvMap next = base;
    for (const auto& m : muts) {
        if (m.is_delete) next.erase(m.key);
        else next[m.key] = m.value;
    }
    return next;
}

struct SqliteHandle {
    sqlite3* db = nullptr;
    ~SqliteHandle() {
        if (db) sqlite3_close(db);
    }
    SqliteHandle() = default;
    SqliteHandle(const SqliteHandle&) = delete;
    SqliteHandle& operator=(const SqliteHandle&) = delete;
    SqliteHandle(SqliteHandle&& o) noexcept : db(o.db) { o.db = nullptr; }
    SqliteHandle& operator=(SqliteHandle&& o) noexcept {
        if (this != &o) {
            if (db) sqlite3_close(db);
            db = o.db;
            o.db = nullptr;
        }
        return *this;
    }
};

std::optional<std::string> exec_sql(sqlite3* db, const char* sql) {
    char* errmsg = nullptr;
    const int rc = sqlite3_exec(db, sql, nullptr, nullptr, &errmsg);
    if (rc != SQLITE_OK) {
        std::string err = errmsg ? errmsg : sqlite3_errmsg(db);
        if (errmsg) sqlite3_free(errmsg);
        return err + " (rc=" + std::to_string(rc) + ")";
    }
    return std::nullopt;
}

std::optional<std::string> run_txn_sql(sqlite3* db, const std::vector<RowMutation>& muts, bool commit) {
    if (auto err = exec_sql(db, "BEGIN IMMEDIATE;")) return err;
    for (const auto& m : muts) {
        std::string sql;
        if (m.is_delete) {
            sql = "DELETE FROM kv WHERE k='" + m.key + "';";
        } else {
            sql = "INSERT OR REPLACE INTO kv(k, v) VALUES('" + m.key + "','" + m.value + "');";
        }
        if (auto err = exec_sql(db, sql.c_str())) {
            (void)exec_sql(db, "ROLLBACK;");
            return err;
        }
    }
    return exec_sql(db, commit ? "COMMIT;" : "ROLLBACK;");
}

std::pair<std::optional<std::string>, std::string> check_integrity(sqlite3* db) {
    sqlite3_stmt* stmt = nullptr;
    const int rc = sqlite3_prepare_v2(db, "PRAGMA integrity_check;", -1, &stmt, nullptr);
    if (rc != SQLITE_OK || !stmt) {
        return {std::string("prepare integrity_check failed: ") + sqlite3_errmsg(db), {}};
    }
    std::string result;
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        const unsigned char* txt = sqlite3_column_text(stmt, 0);
        if (txt) {
            if (!result.empty()) result += "; ";
            result += reinterpret_cast<const char*>(txt);
        }
    }
    const int fin = sqlite3_finalize(stmt);
    if (fin != SQLITE_OK) {
        return {std::string("integrity_check finalize error: ") + sqlite3_errmsg(db), result};
    }
    return {std::nullopt, result};
}

std::pair<std::optional<std::string>, KvMap> read_all_kv(sqlite3* db) {
    sqlite3_stmt* stmt = nullptr;
    const int rc = sqlite3_prepare_v2(db, "SELECT k, v FROM kv ORDER BY k;", -1, &stmt, nullptr);
    if (rc != SQLITE_OK || !stmt) {
        return {std::string("prepare SELECT failed: ") + sqlite3_errmsg(db), {}};
    }
    KvMap out;
    int step_rc = SQLITE_OK;
    while ((step_rc = sqlite3_step(stmt)) == SQLITE_ROW) {
        const unsigned char* k = sqlite3_column_text(stmt, 0);
        const unsigned char* v = sqlite3_column_text(stmt, 1);
        if (k && v) {
            out.emplace(reinterpret_cast<const char*>(k), reinterpret_cast<const char*>(v));
        }
    }
    const int fin = sqlite3_finalize(stmt);
    if (step_rc != SQLITE_DONE || fin != SQLITE_OK) {
        return {std::string("SELECT step/finalize error: ") + sqlite3_errmsg(db), {}};
    }
    return {std::nullopt, std::move(out)};
}

struct MidCommitCut {
    uint64_t op_seq = 0;
    std::string label;
    VirtualDisk image;
};

struct RunOutcome {
    bool ok = true;
    bool inconclusive = false;
    std::string violation;
    std::string inconclusive_reason;
    size_t failed_step = 0;
    std::string journal_used;
    uint64_t committed_txns = 0;
    uint64_t rolled_back_txns = 0;
    uint64_t maintenance_ops = 0;
    uint64_t crashes = 0;
    uint64_t mid_commit_cuts = 0;
    uint64_t double_crashes = 0;
    uint64_t enospc_aborts = 0;
    uint64_t mvcc_snapshots = 0;
    uint64_t mvcc_checks = 0;
    uint64_t journal_switches = 0;
    uint64_t savepoint_txns = 0;
    uint64_t failpoint_aborts = 0;
    uint64_t failpoint_retries = 0;
    uint64_t torn_writes = 0;
    uint64_t trace_events = 0;
    uint64_t trace_fingerprint = 0;
    std::map<std::string, uint64_t> failpoint_fires;

    bool matches(const RunOutcome& o) const noexcept {
        return ok == o.ok && inconclusive == o.inconclusive && violation == o.violation &&
               failed_step == o.failed_step && committed_txns == o.committed_txns &&
               rolled_back_txns == o.rolled_back_txns && maintenance_ops == o.maintenance_ops &&
               crashes == o.crashes && mid_commit_cuts == o.mid_commit_cuts &&
               double_crashes == o.double_crashes && enospc_aborts == o.enospc_aborts &&
               mvcc_snapshots == o.mvcc_snapshots && mvcc_checks == o.mvcc_checks &&
               journal_switches == o.journal_switches && savepoint_txns == o.savepoint_txns &&
               failpoint_aborts == o.failpoint_aborts && failpoint_retries == o.failpoint_retries &&
               torn_writes == o.torn_writes && trace_fingerprint == o.trace_fingerprint &&
               failpoint_fires == o.failpoint_fires;
    }
};

std::string select_journal_for_seed(const std::string& pref, uint64_t seed) {
    if (pref == "delete" || pref == "wal") return pref;
    return (seed % 2 == 1) ? "delete" : "wal";
}

RunOutcome execute_workload(uint64_t seed,
                            const std::vector<SqlOp>& ops,
                            const std::string& mode,
                            const std::string& journal_pref,
                            bool record_trace,
                            const std::string& trace_out_path = {},
                            const std::vector<showcase::FailpointCliSpec>& failpoints = {}) {
    RunOutcome out;
    const bool wal_mvcc = (mode == "wal-mvcc");
    const bool pragma_chaos = (mode == "pragma-chaos");
    const bool sync_failpoint = (mode == "sync-failpoint");
    out.journal_used = wal_mvcc ? "wal" : select_journal_for_seed(journal_pref, seed);
    bool use_wal = (out.journal_used == "wal");
    const bool omit_fsync = (mode == "missing-sync");

    Sim sim(seed, record_trace);
    sim.trace().record(TimePoint::epoch(), TraceKind::SimStart, "sqlite", out.journal_used,
                       "seed=" + std::to_string(seed) + " mode=" + mode);

    Rng vfs_rng(seed ^ 0xA5A5A5A5A5A5A5A5ULL);
    auto live_disk = std::make_unique<VirtualDisk>(
        "sqlite_db", sim.scheduler(), Rng(seed ^ 0x5555555555555555ULL), sim.trace());

    const std::string vfs_name = "detloom_" + std::to_string(seed);
    auto vfs = std::make_unique<DetLoomSqliteVfs>(
        vfs_name, *live_disk, sim.scheduler(), vfs_rng, /*make_default=*/true);
    vfs->omit_fsync = omit_fsync;
    // Reset SQLite's process-global PRNG so each run re-seeds deterministically from our default VFS xRandomness.
    sqlite3_randomness(0, 0);

    auto open_db = [&](const char* vname, bool init_schema) -> std::pair<SqliteHandle, std::optional<std::string>> {
        SqliteHandle h;
        const int rc = sqlite3_open_v2(
            "db/main.db", &h.db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, vname);
        if (rc != SQLITE_OK || !h.db) {
            std::string msg = h.db ? sqlite3_errmsg(h.db) : "sqlite3_open_v2 failed";
            return {std::move(h), msg};
        }
        if (init_schema) {
            // Use small 1024-byte pages so short workloads span multiple B-Tree & overflow pages.
            if (auto err = exec_sql(h.db, "PRAGMA page_size = 1024;")) return {std::move(h), err};
            if (pragma_chaos) {
                if (auto err = exec_sql(h.db, "PRAGMA auto_vacuum = FULL;")) return {std::move(h), err};
            }
            // PRAGMA synchronous = EXTRA must be set BEFORE PRAGMA journal_mode = WAL so even the initial
            // DELETE->WAL mode switch syncs its rollback-journal unlink (sqlite3.c:59430 extraSync=1).
            if (auto err = exec_sql(h.db, "PRAGMA synchronous = EXTRA;")) return {std::move(h), err};
            const char* jsql = use_wal ? "PRAGMA journal_mode = WAL;" : "PRAGMA journal_mode = DELETE;";
            if (auto err = exec_sql(h.db, jsql)) return {std::move(h), err};
            if (auto err = exec_sql(h.db, "CREATE TABLE IF NOT EXISTS kv(k TEXT PRIMARY KEY, v TEXT NOT NULL);")) {
                return {std::move(h), err};
            }
        } else {
            if (auto err = exec_sql(h.db, "PRAGMA synchronous = EXTRA;")) return {std::move(h), err};
        }
        return {std::move(h), std::nullopt};
    };

    auto [db, open_err] = open_db(vfs->name(), true);
    if (open_err) {
        out.ok = false;
        out.violation = "AdapterError: initial sqlite3_open_v2/schema failed: " + *open_err;
        return out;
    }

    // Register failpoints only after schema setup so injected VFS sync errors hit the
    // explicit scenario transaction rather than database creation.
    for (const auto& spec : failpoints) {
        sim.set_failpoint(spec.name, showcase::to_failpoint_config(spec));
        if (spec.probability > 0.0) {
            sim.expect_sometimes("failpoint:" + spec.name);
        }
    }

    // Concurrent WAL snapshot reader connections (used in --mode wal-mvcc).
    SqliteHandle readers[2];
    bool reader_active[2] = {false, false};
    KvMap reader_snap[2];

    auto open_mvcc_readers = [&](const char* vname) -> std::optional<std::string> {
        if (!wal_mvcc) return std::nullopt;
        for (int r = 0; r < 2; ++r) {
            reader_active[r] = false;
            reader_snap[r].clear();
            auto [rh, rerr] = open_db(vname, false);
            if (rerr) return rerr;
            readers[r] = std::move(rh);
        }
        return std::nullopt;
    };
    if (auto rerr = open_mvcc_readers(vfs->name())) {
        out.ok = false;
        out.violation = "AdapterError: initial MVCC reader open failed: " + *rerr;
        return out;
    }

    KvMap committed_kv;

    auto verify_crash_image = [&](auto& self_fn,
                                  size_t step_idx,
                                  VirtualDisk& crashed_disk,
                                  double torn_rate,
                                  double reorder_rate,
                                  const KvMap& allowed_pre,
                                  const std::optional<KvMap>& allowed_post,
                                  const std::string& cut_label,
                                  bool advance_live,
                                  bool test_double_crash,
                                  uint32_t recovery_sel,
                                  KvMap* recovered_out) -> bool {
        DiskFaultConfig fcfg;
        fcfg.torn_write_rate = torn_rate;
        fcfg.crash_reorder_rate = reorder_rate;
        fcfg.sector_size = DetLoomSqliteVfs::kSectorSize;
        crashed_disk.set_fault_config(fcfg);
        const uint64_t prev_torn = crashed_disk.stats().torn_writes;
        crashed_disk.on_host_crash();
        const uint64_t delta_torn = crashed_disk.stats().torn_writes - prev_torn;
        out.torn_writes += delta_torn;
        ++out.crashes;

        const TimePoint step_t =
            TimePoint::epoch() + Duration::milliseconds(static_cast<int64_t>(step_idx + 1));
        sim.trace().record(step_t, TraceKind::HostCrash, "sqlite_db", cut_label,
                           "torn=" + std::to_string(delta_torn));

        // Mount recovered disk on a fresh VFS (empty volatile SHM -> forces WAL index rebuild).
        std::unique_ptr<DetLoomSqliteVfs> local_vfs;
        DetLoomSqliteVfs* active_vfs = nullptr;
        if (advance_live) {
            if (vfs) vfs->dead_process = true;
            for (int r = 0; r < 2; ++r) {
                readers[r] = SqliteHandle{};
                reader_active[r] = false;
                reader_snap[r].clear();
            }
            db = SqliteHandle{};
            vfs.reset();
            live_disk = std::make_unique<VirtualDisk>(crashed_disk);
            vfs = std::make_unique<DetLoomSqliteVfs>(
                vfs_name, *live_disk, sim.scheduler(), vfs_rng, /*make_default=*/true);
            vfs->omit_fsync = omit_fsync;
            active_vfs = vfs.get();
        } else {
            const std::string chk_name =
                vfs_name + (test_double_crash ? "_chk1" : "_chk2");
            local_vfs = std::make_unique<DetLoomSqliteVfs>(
                chk_name, crashed_disk, sim.scheduler(), vfs_rng, /*make_default=*/false);
            local_vfs->omit_fsync = omit_fsync;
            active_vfs = local_vfs.get();
        }

        // Optionally capture intermediate VirtualDisk cuts during hot-journal / WAL recovery
        // to simulate a second power loss mid-recovery (nested crash-during-recovery).
        std::vector<MidCommitCut> recovery_cuts;
        if (test_double_crash && !advance_live) {
            active_vfs->observe_cut = [&](uint64_t seq, std::string_view vop,
                                          const std::string& path, const VirtualDisk& state) {
                if (recovery_cuts.size() < 32) {
                    recovery_cuts.push_back(MidCommitCut{seq, std::string(vop) + ":" + path, state});
                }
            };
        }

        auto [reopened, rerr] = open_db(active_vfs->name(), false);
        if (rerr) {
            active_vfs->observe_cut = nullptr;
            out.ok = false;
            out.failed_step = step_idx;
            out.violation = "SqliteCrashViolation: reopen failed after " + cut_label + ": " + *rerr;
            sim.trace().record(step_t, TraceKind::InvariantFail, "SqliteCrashViolation",
                               cut_label, out.violation);
            return false;
        }

        auto [ierr, ic_text] = check_integrity(reopened.db);
        if (ierr || ic_text != "ok") {
            active_vfs->observe_cut = nullptr;
            out.ok = false;
            out.failed_step = step_idx;
            out.violation = "SqliteCrashViolation: PRAGMA integrity_check failed after " +
                            cut_label + ": " + (ierr ? *ierr : ic_text);
            sim.trace().record(step_t, TraceKind::InvariantFail, "SqliteCrashViolation",
                               cut_label, out.violation);
            return false;
        }

        auto [qerr, recovered] = read_all_kv(reopened.db);
        active_vfs->observe_cut = nullptr;
        if (qerr) {
            out.ok = false;
            out.failed_step = step_idx;
            out.violation = "SqliteCrashViolation: SELECT failed after " + cut_label + ": " + *qerr;
            sim.trace().record(step_t, TraceKind::InvariantFail, "SqliteCrashViolation",
                               cut_label, out.violation);
            return false;
        }

        const bool matches_pre = (recovered == allowed_pre);
        const bool matches_post = (allowed_post.has_value() && recovered == *allowed_post);
        if (!matches_pre && !matches_post) {
            out.ok = false;
            out.failed_step = step_idx;
            out.violation = "SqliteCrashViolation: ACID state mismatch after " + cut_label +
                            " (diff vs expected: " + summarize_diff(allowed_pre, recovered) + ")";
            sim.trace().record(step_t, TraceKind::InvariantFail, "SqliteCrashViolation",
                               cut_label, out.violation);
            return false;
        }

        sim.trace().record(step_t, TraceKind::HostRestart, "sqlite_db", cut_label,
                           matches_post ? "recovered=post_txn" : "recovered=pre_txn");
        if (recovered_out) {
            *recovered_out = recovered;
        }
        if (advance_live) {
            db = std::move(reopened);
            if (auto mvcc_err = open_mvcc_readers(active_vfs->name())) {
                out.ok = false;
                out.failed_step = step_idx;
                out.violation = "SqliteCrashViolation: MVCC reader reopen failed after " +
                                cut_label + ": " + *mvcc_err;
                return false;
            }
        }

        if (test_double_crash && !advance_live && !recovery_cuts.empty()) {
            const MidCommitCut& rcut = recovery_cuts[recovery_sel % recovery_cuts.size()];
            VirtualDisk rec_img = rcut.image;
            ++out.double_crashes;
            if (!self_fn(self_fn, step_idx, rec_img, torn_rate, reorder_rate, allowed_pre,
                         allowed_post,
                         "double_crash#" + std::to_string(rcut.op_seq) + ":" + rcut.label,
                         /*advance_live=*/false, /*test_double_crash=*/false, 0, nullptr)) {
                return false;
            }
        }
        return true;
    };

    // --mode sync-failpoint: exercise a real recoverable SQLite I/O error branch.
    // The VFS xSync boundary evaluates DETLOOM_FAILPOINT("sqlite.vfs.sync") and returns
    // SQLITE_IOERR_FSYNC when it fires. The workload aborts, rolls back, crash-recovers
    // the image (pre- or post-transaction atomic state), then retries on a fresh VFS.
    if (sync_failpoint) {
        const std::vector<RowMutation> muts = {
            RowMutation{/*is_delete=*/false, "k1", "value-1"},
            RowMutation{/*is_delete=*/false, "k2", "value-2"},
            RowMutation{/*is_delete=*/false, "k3", "value-3"},
        };
        const KvMap pre_kv = committed_kv;
        const KvMap post_kv = apply_mutations(pre_kv, muts);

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
                                   TraceKind::InvariantFail, "SqliteCrashViolation",
                                   "sync_failpoint", msg);
            }
            return finish();
        };

        constexpr int kMaxAttempts = 8;
        bool retry_succeeded = false;
        for (int attempt = 0; attempt < kMaxAttempts; ++attempt) {
            const size_t step = static_cast<size_t>(attempt);
            const TimePoint step_t =
                TimePoint::epoch() + Duration::milliseconds(static_cast<int64_t>(step + 1));
            auto txn_err = run_txn_sql(db.db, muts, true);
            if (txn_err) {
                if (sim.failpoints().fires("sqlite.vfs.sync") == 0) {
                    return fail_scenario(
                        step, "AdapterError: sync-failpoint transaction failed without injected fsync fault: " +
                                  *txn_err, false);
                }
                ++out.failpoint_aborts;
                sim.trace().record(step_t, TraceKind::Note, "failpoint_io", {},
                                   "attempt=" + std::to_string(attempt) +
                                       " sync_failpoint_error=" + *txn_err);
                if (!sqlite3_get_autocommit(db.db)) {
                    if (auto rb_err = exec_sql(db.db, "ROLLBACK;")) {
                        return fail_scenario(
                            step, "SqliteCrashViolation: ROLLBACK after sync failpoint failed: " +
                                      *rb_err, true);
                    }
                }
                if (!sqlite3_get_autocommit(db.db)) {
                    return fail_scenario(
                        step,
                        "SqliteCrashViolation: connection stayed in an explicit transaction after ROLLBACK",
                        true);
                }
                VirtualDisk snapshot = *live_disk;
                KvMap recovered_kv;
                if (!verify_crash_image(verify_crash_image, step, snapshot, /*torn_rate=*/1.0,
                                        /*reorder_rate=*/0.5, pre_kv, post_kv,
                                        "after_sync_failpoint", /*advance_live=*/true,
                                        /*test_double_crash=*/false, 0, &recovered_kv)) {
                    return finish();
                }
                committed_kv = std::move(recovered_kv);
                continue;
            }
            committed_kv = post_kv;
            ++out.committed_txns;
            if (out.failpoint_aborts > 0) {
                ++out.failpoint_retries;
                sim.trace().record(step_t, TraceKind::Note, "failpoint_io", {},
                                   "attempt=" + std::to_string(attempt) + " retry_succeeded");
            }
            retry_succeeded = true;
            break;
        }
        if (!retry_succeeded) {
            out.inconclusive = true;
            out.inconclusive_reason =
                "sync failpoint remained armed for " + std::to_string(kMaxAttempts) +
                " attempts (use a bounded max_fires such as 1)";
            return finish();
        }
        auto [ierr, ic_text] = check_integrity(db.db);
        if (ierr || ic_text != "ok") {
            return fail_scenario(
                0, "SqliteCrashViolation: post-retry integrity_check failed: " +
                       (ierr ? *ierr : ic_text), true);
        }
        auto [qerr, actual] = read_all_kv(db.db);
        if (qerr || actual != post_kv) {
            return fail_scenario(
                0, "SqliteCrashViolation: post-retry KV mismatch: " +
                       (qerr ? *qerr : summarize_diff(post_kv, actual)), true);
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
        const SqlOp& op = ops[step];
        const TimePoint step_t =
            TimePoint::epoch() + Duration::milliseconds(static_cast<int64_t>(step + 1));
        sim.trace().record(step_t, TraceKind::Note, "workload", {},
                           "step=" + std::to_string(step) + " " + op.describe());

        if (op.kind == SqlOpKind::TxnWrite) {
            if (auto err = run_txn_sql(db.db, op.mutations, true)) {
                out.ok = false;
                out.failed_step = step;
                out.violation = "AdapterError: TxnWrite failed: " + *err;
                break;
            }
            committed_kv = apply_mutations(committed_kv, op.mutations);
            ++out.committed_txns;
        } else if (op.kind == SqlOpKind::TxnRollback) {
            if (auto err = run_txn_sql(db.db, op.mutations, false)) {
                out.ok = false;
                out.failed_step = step;
                out.violation = "AdapterError: TxnRollback failed: " + *err;
                break;
            }
            ++out.rolled_back_txns;
        } else if (op.kind == SqlOpKind::Maintenance) {
            const bool any_reader = wal_mvcc && (reader_active[0] || reader_active[1]);
            // Scope checkpoint explicitly to "main" so pragma-chaos does not re-trigger the
            // upstream SQLite OP_Checkpoint + PRAGMA table_list transaction-leak bug
            // (SQLITE_LOCKED after PRAGMA integrity_check -> PRAGMA journal_mode=WAL ->
            // unqualified PRAGMA wal_checkpoint; reproduced standalone with zero DetLoom in
            // showcase/sqlite/native_wal_checkpoint_repro.cpp).
            const char* msql = use_wal
                                   ? (any_reader ? "PRAGMA main.wal_checkpoint(PASSIVE);"
                                                 : "PRAGMA main.wal_checkpoint(TRUNCATE);")
                                   : "VACUUM;";
            if (auto err = exec_sql(db.db, msql)) {
                out.ok = false;
                out.failed_step = step;
                out.violation = std::string("AdapterError: Maintenance (") + msql +
                                ", autocommit=" + std::to_string(sqlite3_get_autocommit(db.db)) +
                                ") failed: " + *err;
                break;
            }
            ++out.maintenance_ops;
            // After checkpointing while WAL readers hold pinned read-marks, immediately verify
            // that checkpoint did not clobber any active reader's MVCC snapshot.
            if (wal_mvcc) {
                bool mvcc_ok = true;
                for (int r = 0; r < 2; ++r) {
                    if (!reader_active[r]) continue;
                    auto [qerr, actual] = read_all_kv(readers[r].db);
                    ++out.mvcc_checks;
                    if (qerr || actual != reader_snap[r]) {
                        out.ok = false;
                        out.failed_step = step;
                        out.violation = "SqliteCrashViolation: MVCC snapshot violated after checkpoint on r" +
                                        std::to_string(r) + ": " +
                                        (qerr ? *qerr : summarize_diff(reader_snap[r], actual));
                        sim.trace().record(step_t, TraceKind::InvariantFail, "SqliteCrashViolation",
                                           "mvcc_checkpoint", out.violation);
                        mvcc_ok = false;
                        break;
                    }
                }
                if (!mvcc_ok) break;
            }
        } else if (op.kind == SqlOpKind::ReaderToggle) {
            const int r = static_cast<int>(op.reader_idx & 1U);
            if (!reader_active[r]) {
                if (auto err = exec_sql(readers[r].db, "BEGIN DEFERRED;")) {
                    out.ok = false;
                    out.failed_step = step;
                    out.violation = "AdapterError: MVCC reader BEGIN failed: " + *err;
                    break;
                }
                // Issue a read to actually acquire SQLite's WAL read-mark in -shm.
                auto [qerr, snap] = read_all_kv(readers[r].db);
                if (qerr || snap != committed_kv) {
                    out.ok = false;
                    out.failed_step = step;
                    out.violation = "SqliteCrashViolation: MVCC initial snapshot mismatch on r" +
                                    std::to_string(r) + ": " +
                                    (qerr ? *qerr : summarize_diff(committed_kv, snap));
                    sim.trace().record(step_t, TraceKind::InvariantFail, "SqliteCrashViolation",
                                       "mvcc_open", out.violation);
                    break;
                }
                reader_snap[r] = std::move(snap);
                reader_active[r] = true;
                ++out.mvcc_snapshots;
                ++out.mvcc_checks;
            } else {
                auto [qerr, actual] = read_all_kv(readers[r].db);
                ++out.mvcc_checks;
                if (qerr || actual != reader_snap[r]) {
                    out.ok = false;
                    out.failed_step = step;
                    out.violation = "SqliteCrashViolation: MVCC snapshot mismatch on r" +
                                    std::to_string(r) + " before close: " +
                                    (qerr ? *qerr : summarize_diff(reader_snap[r], actual));
                    sim.trace().record(step_t, TraceKind::InvariantFail, "SqliteCrashViolation",
                                       "mvcc_close", out.violation);
                    break;
                }
                if (auto err = exec_sql(readers[r].db, "COMMIT;")) {
                    out.ok = false;
                    out.failed_step = step;
                    out.violation = "AdapterError: MVCC reader COMMIT failed: " + *err;
                    break;
                }
                reader_active[r] = false;
                reader_snap[r].clear();
            }
        } else if (op.kind == SqlOpKind::ReaderVerify) {
            const int r = static_cast<int>(op.reader_idx & 1U);
            if (reader_active[r]) {
                auto [qerr, actual] = read_all_kv(readers[r].db);
                ++out.mvcc_checks;
                if (qerr || actual != reader_snap[r]) {
                    out.ok = false;
                    out.failed_step = step;
                    out.violation = "SqliteCrashViolation: MVCC snapshot isolation violated on r" +
                                    std::to_string(r) + ": " +
                                    (qerr ? *qerr : summarize_diff(reader_snap[r], actual));
                    sim.trace().record(step_t, TraceKind::InvariantFail, "SqliteCrashViolation",
                                       "mvcc_verify", out.violation);
                    break;
                }
            }
        } else if (op.kind == SqlOpKind::SavepointTxn) {
            // Execute outer write -> SAVEPOINT sp1 -> inner write -> ROLLBACK TO sp1 -> RELEASE sp1 -> COMMIT.
            // Only mutations[0] (and mutations[2] if present) must survive; mutations[1] is rolled back.
            if (auto err = exec_sql(db.db, "BEGIN IMMEDIATE;")) {
                out.ok = false;
                out.failed_step = step;
                out.violation = "AdapterError: Savepoint BEGIN failed: " + *err;
                break;
            }
            auto apply_one_sql = [&](const RowMutation& m) -> std::optional<std::string> {
                const std::string sql = m.is_delete
                    ? ("DELETE FROM kv WHERE k='" + m.key + "';")
                    : ("INSERT OR REPLACE INTO kv(k, v) VALUES('" + m.key + "','" + m.value + "');");
                return exec_sql(db.db, sql.c_str());
            };
            std::optional<std::string> serr;
            if (!op.mutations.empty()) serr = apply_one_sql(op.mutations[0]);
            if (!serr) serr = exec_sql(db.db, "SAVEPOINT sp1;");
            if (!serr && op.mutations.size() >= 2) serr = apply_one_sql(op.mutations[1]);
            if (!serr) serr = exec_sql(db.db, "ROLLBACK TO sp1;");
            if (!serr) serr = exec_sql(db.db, "RELEASE sp1;");
            if (!serr && op.mutations.size() >= 3) serr = apply_one_sql(op.mutations[2]);
            if (!serr) serr = exec_sql(db.db, "COMMIT;");
            if (serr) {
                (void)exec_sql(db.db, "ROLLBACK;");
                out.ok = false;
                out.failed_step = step;
                out.violation = "AdapterError: SavepointTxn failed: " + *serr;
                break;
            }
            std::vector<RowMutation> kept;
            if (!op.mutations.empty()) kept.push_back(op.mutations[0]);
            if (op.mutations.size() >= 3) kept.push_back(op.mutations[2]);
            committed_kv = apply_mutations(committed_kv, kept);
            ++out.committed_txns;
            ++out.savepoint_txns;
        } else if (op.kind == SqlOpKind::SwitchJournalMode) {
            static constexpr const char* kModes[4] = {"DELETE", "WAL", "TRUNCATE", "PERSIST"};
            const int target = static_cast<int>(op.reader_idx & 3U);
            const std::string jsql = std::string("PRAGMA journal_mode = ") + kModes[target] + ";";
            std::vector<MidCommitCut> cuts;
            vfs->observe_cut = [&](uint64_t seq, std::string_view vop, const std::string& path,
                                   const VirtualDisk& state) {
                if (cuts.size() < 32) {
                    cuts.push_back(MidCommitCut{seq, std::string(vop) + ":" + path, state});
                }
            };
            auto err = exec_sql(db.db, jsql.c_str());
            vfs->observe_cut = nullptr;
            if (err) {
                out.ok = false;
                out.failed_step = step;
                out.violation = "AdapterError: SwitchJournalMode failed: " + *err;
                break;
            }
            use_wal = (target == 1);
            ++out.journal_switches;
            if (!cuts.empty()) {
                const MidCommitCut& cut = cuts[op.cut_selector % cuts.size()];
                VirtualDisk image = cut.image;
                ++out.mid_commit_cuts;
                if (!verify_crash_image(verify_crash_image, step, image, op.torn_write_rate,
                                        op.crash_reorder_rate, committed_kv, std::nullopt,
                                        "switch_mode#" + std::to_string(cut.op_seq) + ":" + cut.label,
                                        /*advance_live=*/false, /*test_double_crash=*/true,
                                        op.cut_selector, nullptr)) {
                    break;
                }
            }
        } else if (op.kind == SqlOpKind::DiskFullTxn) {
            const KvMap pre_kv = committed_kv;
            const KvMap post_kv = apply_mutations(pre_kv, op.mutations);
            DiskFaultConfig enospc_cfg;
            enospc_cfg.enospc_rate = op.enospc_rate;
            enospc_cfg.sector_size = DetLoomSqliteVfs::kSectorSize;
            live_disk->set_fault_config(enospc_cfg);
            auto txn_err = run_txn_sql(db.db, op.mutations, true);
            live_disk->set_fault_config(DiskFaultConfig{});

            if (txn_err) {
                ++out.enospc_aborts;
                if (!sqlite3_get_autocommit(db.db)) {
                    if (auto rb_err = exec_sql(db.db, "ROLLBACK;")) {
                        out.ok = false;
                        out.failed_step = step;
                        out.violation = "SqliteCrashViolation: ROLLBACK after ENOSPC failed: " + *rb_err;
                        sim.trace().record(step_t, TraceKind::InvariantFail, "SqliteCrashViolation",
                                           "enospc_rollback", out.violation);
                        break;
                    }
                }
                VirtualDisk snapshot = *live_disk;
                KvMap recovered_kv;
                if (!verify_crash_image(verify_crash_image, step, snapshot, op.torn_write_rate,
                                        op.crash_reorder_rate, pre_kv, post_kv, "after_enospc",
                                        /*advance_live=*/true, /*test_double_crash=*/false, 0,
                                        &recovered_kv)) {
                    break;
                }
                committed_kv = std::move(recovered_kv);
                if (committed_kv == post_kv) {
                    ++out.committed_txns;
                }
            } else {
                committed_kv = post_kv;
                ++out.committed_txns;
            }
        } else if (op.kind == SqlOpKind::CrashLive) {
            VirtualDisk snapshot = *live_disk;
            if (!verify_crash_image(verify_crash_image, step, snapshot, op.torn_write_rate,
                                    op.crash_reorder_rate, committed_kv, std::nullopt, "live",
                                    /*advance_live=*/true, /*test_double_crash=*/false, 0,
                                    nullptr)) {
                break;
            }
        } else if (op.kind == SqlOpKind::CrashMidCommit) {
            std::vector<MidCommitCut> cuts;
            vfs->observe_cut = [&](uint64_t seq, std::string_view vop, const std::string& path,
                                   const VirtualDisk& state) {
                if (cuts.size() < 48) {
                    cuts.push_back(MidCommitCut{seq, std::string(vop) + ":" + path, state});
                }
            };
            const KvMap pre_kv = committed_kv;
            auto txn_err = run_txn_sql(db.db, op.mutations, true);
            vfs->observe_cut = nullptr;
            if (txn_err) {
                out.ok = false;
                out.failed_step = step;
                out.violation = "AdapterError: CrashMidCommit txn failed: " + *txn_err;
                break;
            }
            const KvMap post_kv = apply_mutations(pre_kv, op.mutations);
            committed_kv = post_kv;
            ++out.committed_txns;

            if (!cuts.empty()) {
                const MidCommitCut& cut = cuts[op.cut_selector % cuts.size()];
                VirtualDisk image = cut.image;
                ++out.mid_commit_cuts;
                if (!verify_crash_image(verify_crash_image, step, image, op.torn_write_rate,
                                        op.crash_reorder_rate, pre_kv, post_kv,
                                        "mid_commit#" + std::to_string(cut.op_seq) + ":" + cut.label,
                                        /*advance_live=*/false, /*test_double_crash=*/true,
                                        op.recovery_cut_selector, nullptr)) {
                    break;
                }
            }
        }
    }

    for (int r = 0; r < 2; ++r) {
        readers[r] = SqliteHandle{};
    }
    db = SqliteHandle{};
    vfs.reset();

    if (out.ok && (out.committed_txns == 0 || out.crashes == 0 ||
                   (wal_mvcc && (out.mvcc_snapshots == 0 || out.mvcc_checks == 0)))) {
        out.inconclusive = true;
        out.inconclusive_reason = "insufficient workload coverage (committed_txns=" +
                                  std::to_string(out.committed_txns) + ", crashes=" +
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

} // namespace

int main(int argc, char** argv) {
    FuzzOptions opt;
    if (!parse_args(argc, argv, opt)) {
        print_usage(argv[0]);
        return 2;
    }

    const bool is_injected = (opt.mode == "missing-sync");

    if (opt.mode == "sync-failpoint") {
        RunOutcome r1 = execute_workload(opt.seed_start, {}, opt.mode, opt.journal,
                                         !opt.trace_out.empty(), opt.trace_out, opt.failpoints);
        if (r1.violation.starts_with("IoWriteError:")) {
            std::cerr << r1.violation << "\n";
            return 2;
        }
        RunOutcome r2 = execute_workload(opt.seed_start, {}, opt.mode, opt.journal,
                                         false, {}, opt.failpoints);
        const bool matched = r1.matches(r2);

        std::cout << "=== DetLoom x SQLite 3 Sync-Failpoint Scenario (seed=" << opt.seed_start
                  << ", journal=" << r1.journal_used << ") ===\n"
                  << "  Committed txns: " << r1.committed_txns
                  << " | Failpoint aborts: " << r1.failpoint_aborts
                  << " | Retry successes: " << r1.failpoint_retries
                  << " | Crashes: " << r1.crashes
                  << " | Torn writes: " << r1.torn_writes << "\n";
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
            return (opt.expect_bug && r1.violation.starts_with("SqliteCrashViolation:")) ? 0 : 1;
        }
        if (r1.inconclusive) return 1;
        return 0;
    }

    if (opt.mode == "replay") {
        auto ops = generate_workload(opt.seed_start, opt.num_ops);
        RunOutcome r1 = execute_workload(opt.seed_start, ops, "fuzz", opt.journal,
                                         !opt.trace_out.empty(), opt.trace_out);
        if (r1.violation.starts_with("IoWriteError:")) {
            std::cerr << r1.violation << "\n";
            return 2;
        }
        RunOutcome r2 = execute_workload(opt.seed_start, ops, "fuzz", opt.journal, false);
        const bool matched = r1.matches(r2);

        std::cout << "=== DetLoom x SQLite 3 Replay (seed=" << opt.seed_start
                  << ", journal=" << r1.journal_used << ") ===\n"
                  << "  Committed txns: " << r1.committed_txns
                  << " | Rollbacks: " << r1.rolled_back_txns
                  << " | Maintenance: " << r1.maintenance_ops
                  << " | Crashes: " << r1.crashes
                  << " | Mid-commit cuts: " << r1.mid_commit_cuts
                  << " | Double crashes: " << r1.double_crashes
                  << " | ENOSPC aborts: " << r1.enospc_aborts
                  << " | Torn writes: " << r1.torn_writes << "\n"
                  << "  TraceHash     : 0x" << std::hex << r1.trace_fingerprint << std::dec << "\n"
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
        if (r1.inconclusive) return 1;
        if (opt.expect_bug) {
            return (!r1.ok && r1.violation.starts_with("SqliteCrashViolation:")) ? 0 : 1;
        }
        return r1.ok ? 0 : 1;
    }

    std::cout << "=== DetLoom SQLite 3 VFS Crash-Consistency Fuzzer ===\n"
              << "  Mode: " << opt.mode << " | Journal: " << opt.journal
              << " | Ops/seed: " << opt.num_ops
              << " | Seeds: " << opt.seed_start << ".." << (opt.seed_start + opt.num_seeds - 1) << "\n";

    uint64_t passed = 0;
    uint64_t inconclusive = 0;
    uint64_t total_txns = 0;
    uint64_t total_crashes = 0;
    uint64_t total_mid_cuts = 0;
    uint64_t total_double_crashes = 0;
    uint64_t total_enospc_aborts = 0;
    uint64_t total_mvcc_snaps = 0;
    uint64_t total_mvcc_checks = 0;
    uint64_t total_journal_switches = 0;
    uint64_t total_savepoints = 0;
    uint64_t total_torn = 0;

    std::optional<uint64_t> fail_seed;
    std::vector<SqlOp> fail_ops;
    RunOutcome fail_outcome;

    for (uint64_t i = 0; i < opt.num_seeds; ++i) {
        const uint64_t seed = opt.seed_start + i;
        auto ops = generate_workload(seed, opt.num_ops, opt.mode == "wal-mvcc",
                                     opt.mode == "pragma-chaos");
        RunOutcome r = execute_workload(seed, ops, opt.mode, opt.journal, false);
        total_txns += r.committed_txns;
        total_crashes += r.crashes;
        total_mid_cuts += r.mid_commit_cuts;
        total_double_crashes += r.double_crashes;
        total_enospc_aborts += r.enospc_aborts;
        total_mvcc_snaps += r.mvcc_snapshots;
        total_mvcc_checks += r.mvcc_checks;
        total_journal_switches += r.journal_switches;
        total_savepoints += r.savepoint_txns;
        total_torn += r.torn_writes;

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
              << "  Coverage: committed_txns=" << total_txns
              << " crashes=" << total_crashes
              << " mid_commit_cuts=" << total_mid_cuts
              << " double_crashes=" << total_double_crashes
              << " enospc_aborts=" << total_enospc_aborts;
    if (opt.mode == "wal-mvcc") {
        std::cout << " mvcc_snapshots=" << total_mvcc_snaps
                  << " mvcc_checks=" << total_mvcc_checks;
    }
    if (opt.mode == "pragma-chaos") {
        std::cout << " journal_switches=" << total_journal_switches
                  << " savepoints=" << total_savepoints;
    }
    std::cout << " torn_writes=" << total_torn << "\n";

    if (!fail_seed.has_value()) {
        if (inconclusive > 0 || total_crashes == 0) {
            std::cerr << "INCONCLUSIVE: insufficient workload coverage\n";
            return 1;
        }
        std::cout << "  No SQLite crash-consistency violations found.\n";
        return opt.expect_bug ? 1 : 0;
    }

    std::cout << (is_injected ? "\n[INJECTED FAULT: missing-sync]\n" : "\n[SQLITE CRASH VIOLATION]\n")
              << "  Failing seed : " << *fail_seed << " (journal=" << fail_outcome.journal_used << ")\n"
              << "  Failed step  : " << fail_outcome.failed_step << "\n"
              << "  Violation    : " << fail_outcome.violation << "\n";

    if (!fail_outcome.violation.starts_with("SqliteCrashViolation:")) {
        if (!opt.trace_out.empty()) {
            (void)execute_workload(*fail_seed, fail_ops, opt.mode, opt.journal, true, opt.trace_out);
        }
        std::cerr << "Unexpected non-oracle failure\n";
        return 1;
    }

    RunOutcome replay_check = execute_workload(*fail_seed, fail_ops, opt.mode, opt.journal, false);
    const bool verified = (!replay_check.ok && replay_check.matches(fail_outcome));
    std::cout << "  TraceHash    : 0x" << std::hex << fail_outcome.trace_fingerprint << std::dec << "\n"
              << "  Replay check : " << (verified ? "[REPLAY MATCH]" : "[REPLAY MISMATCH!]") << "\n";
    if (!verified) return 3;

    std::vector<SqlOp> final_ops = fail_ops;
    RunOutcome final_expected = fail_outcome;

    if (opt.shrink) {
        std::cout << "\n[SHRINKING WORKLOAD WITH ddmin...]\n";
        RunOutcome shrunk_out = fail_outcome;
        auto dd = detloom::ddmin_shrink(
            fail_ops,
            [&](const std::vector<SqlOp>& cand) -> bool {
                if (cand.empty()) return false;
                RunOutcome r = execute_workload(*fail_seed, cand, opt.mode, opt.journal, false);
                if (!r.ok && r.violation.starts_with("SqliteCrashViolation:")) {
                    shrunk_out = std::move(r);
                    return true;
                }
                return false;
            },
            /*try_empty=*/false);

        std::cout << "  Reduced ops: " << dd.original_count << " -> " << dd.minimal.size()
                  << " ops (" << dd.trials_run << " ddmin trials)\n"
                  << "  Minimal violation @ step " << shrunk_out.failed_step << ": "
                  << shrunk_out.violation << "\n"
                  << "  Minimal workload:\n";
        for (size_t i = 0; i < dd.minimal.size(); ++i) {
            std::cout << "    [" << i << "] " << dd.minimal[i].describe() << "\n";
        }
        final_ops = std::move(dd.minimal);
        final_expected = std::move(shrunk_out);
    }

    if (opt.shrink || !opt.trace_out.empty()) {
        RunOutcome final_run = execute_workload(*fail_seed, final_ops, opt.mode, opt.journal,
                                                !opt.trace_out.empty(), opt.trace_out);
        if (final_run.violation.starts_with("IoWriteError:")) {
            std::cerr << final_run.violation << "\n";
            return 2;
        }
        if (final_run.ok || !final_run.matches(final_expected)) {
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
