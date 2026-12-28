// Standalone zero-DetLoom, zero-custom-VFS reproduction of an upstream SQLite
// OP_Checkpoint + PRAGMA table_list transaction-leak bug discovered by DetLoom's
// sqlite_crash_fuzz (--mode pragma-chaos, Seed 5) on SQLite 3.49.1 and verified
// unchanged on latest SQLite 3.55.0 (2026-12-07 c63252be05c68d55).
//
// Mechanism:
//   1. OP_Checkpoint marks its VDBE readOnly=0 (db->nVdbeWrite == 1).
//   2. When main is switched to WAL (pPager->journalMode == WAL, pPager->pWal == 0),
//      sqlite3PagerCheckpoint() runs recursive sqlite3_exec(db, "PRAGMA table_list", ...)
//      to initialize pWal (the fix for forum post fd0f19d229156939).
//   3. PRAGMA table_list (p->readOnly == 1) starts TRANS_READ on every open B-tree
//      (main, temp if initialized, and all ATTACHed DBs). When it halts in
//      sqlite3VdbeHalt(), the guard `db->nVdbeWrite == (p->readOnly == 0)` evaluates
//      to `1 == 0` (false), skipping vdbeCommit() and leaking TRANS_READ on every DB!
//   4. Manifestation A: sqlite3Checkpoint() advances to aDb[1..] (temp or ATTACHed)
//      and hits `pBt->inTransaction != TRANS_NONE` -> SQLITE_LOCKED (rc=6).
//   5. Manifestation B (single DB, no temp/ATTACH): sqlite3WalCheckpoint(main) runs
//      while the connection itself holds a leaked WAL read transaction on main,
//      causing PRAGMA main.wal_checkpoint(TRUNCATE) to self-block (busy=1).
//   6. Control: sqlite3_wal_checkpoint_v2(db, NULL, ...) runs with db->nVdbeWrite == 0,
//      so PRAGMA table_list commits normally and succeeds (rc=0).

#include "sqlite3.h"

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>

namespace {

struct TempDbGuard {
    std::filesystem::path db_path;
    ~TempDbGuard() { cleanup(); }
    void cleanup() const {
        std::error_code ec;
        std::filesystem::remove(db_path, ec);
        std::filesystem::remove(db_path.string() + "-wal", ec);
        std::filesystem::remove(db_path.string() + "-shm", ec);
        std::filesystem::remove(db_path.string() + "-journal", ec);
    }
};

struct CkptRow {
    int busy = -1;
    int log = -1;
    int ckpt = -1;
    bool seen = false;
};

int ckpt_cb(void* arg, int ncols, char** vals, char** /*cols*/) {
    auto* r = static_cast<CkptRow*>(arg);
    if (ncols >= 3 && vals[0] && vals[1] && vals[2]) {
        r->busy = std::atoi(vals[0]);
        r->log = std::atoi(vals[1]);
        r->ckpt = std::atoi(vals[2]);
        r->seen = true;
    }
    return 0;
}

int exec_simple(sqlite3* db, const char* sql, std::string* err_out = nullptr) {
    char* err = nullptr;
    const int rc = sqlite3_exec(db, sql, nullptr, nullptr, &err);
    if (err) {
        if (err_out) *err_out = err;
        sqlite3_free(err);
    }
    return rc;
}

bool check_locked_case(const std::filesystem::path& dir, const char* tag,
                       bool precreate_table, const char* prep_sql,
                       const char* ckpt_sql) {
    TempDbGuard g{dir / (std::string("detloom_sq_repro_") + tag + ".db")};
    g.cleanup();

    sqlite3* db = nullptr;
    if (precreate_table) {
        if (sqlite3_open(g.db_path.string().c_str(), &db) != SQLITE_OK) return false;
        if (exec_simple(db, "CREATE TABLE kv(k TEXT);") != SQLITE_OK) {
            sqlite3_close(db);
            return false;
        }
        sqlite3_close(db);
        db = nullptr;
    }

    if (sqlite3_open(g.db_path.string().c_str(), &db) != SQLITE_OK) return false;
    std::string err;
    const int rc1 = exec_simple(db, prep_sql, &err);
    const int rc2 = exec_simple(db, "PRAGMA journal_mode=WAL;", &err);
    err.clear();
    const int rc3 = exec_simple(db, ckpt_sql, &err);
    const int autocommit = sqlite3_get_autocommit(db);
    sqlite3_close(db);

    std::printf("  [%-24s] prep=%d wal=%d ckpt=%d (%s) autocommit=%d\n",
                tag, rc1, rc2, rc3, err.empty() ? "OK" : err.c_str(), autocommit);
    return rc1 == SQLITE_OK && rc2 == SQLITE_OK && rc3 == SQLITE_LOCKED && autocommit == 1;
}

bool check_c_api_control(const std::filesystem::path& dir) {
    TempDbGuard g{dir / "detloom_sq_repro_c_api_ctrl.db"};
    g.cleanup();

    sqlite3* db = nullptr;
    if (sqlite3_open(g.db_path.string().c_str(), &db) != SQLITE_OK) return false;
    exec_simple(db, "CREATE TABLE kv(k TEXT);");
    sqlite3_close(db);

    if (sqlite3_open(g.db_path.string().c_str(), &db) != SQLITE_OK) return false;
    const int rc1 = exec_simple(db, "PRAGMA integrity_check;");
    const int rc2 = exec_simple(db, "PRAGMA journal_mode=WAL;");
    int log_frames = -99;
    int ckpt_frames = -99;
    const int rc3 = sqlite3_wal_checkpoint_v2(
        db, nullptr, SQLITE_CHECKPOINT_TRUNCATE, &log_frames, &ckpt_frames);
    sqlite3_close(db);

    std::printf("  [%-24s] prep=%d wal=%d c_api_rc=%d log=%d ckpt=%d\n",
                "c_api_control", rc1, rc2, rc3, log_frames, ckpt_frames);
    return rc1 == SQLITE_OK && rc2 == SQLITE_OK && rc3 == SQLITE_OK &&
           log_frames == 0 && ckpt_frames == 0;
}

bool check_single_db_selfblock(const std::filesystem::path& dir) {
    TempDbGuard g{dir / "detloom_sq_repro_selfblock.db"};
    g.cleanup();

    sqlite3* c1 = nullptr;
    sqlite3* c2 = nullptr;
    if (sqlite3_open(g.db_path.string().c_str(), &c1) != SQLITE_OK) return false;
    exec_simple(c1, "CREATE TABLE t(x);");
    sqlite3_close(c1);
    c1 = nullptr;

    // c1 opens DELETE-mode DB and switches to WAL (pWal remains NULL).
    if (sqlite3_open(g.db_path.string().c_str(), &c1) != SQLITE_OK) return false;
    if (exec_simple(c1, "PRAGMA journal_mode=WAL;") != SQLITE_OK) {
        sqlite3_close(c1);
        return false;
    }

    // c2 writes a committed row into the WAL and becomes completely idle (no active txn).
    if (sqlite3_open(g.db_path.string().c_str(), &c2) != SQLITE_OK) {
        sqlite3_close(c1);
        return false;
    }
    if (exec_simple(c2, "PRAGMA wal_autocheckpoint=0; INSERT INTO t VALUES(42);") != SQLITE_OK) {
        sqlite3_close(c2);
        sqlite3_close(c1);
        return false;
    }

    // c1 (single DB, no temp, no ATTACH, no active txns on either connection) calls
    // PRAGMA main.wal_checkpoint(TRUNCATE): 1st call self-blocks with busy=1!
    CkptRow first{};
    CkptRow second{};
    char* err = nullptr;
    const int rc1 = sqlite3_exec(c1, "PRAGMA main.wal_checkpoint(TRUNCATE);", ckpt_cb, &first, &err);
    if (err) {
        sqlite3_free(err);
        err = nullptr;
    }
    const int rc2 = sqlite3_exec(c1, "PRAGMA main.wal_checkpoint(TRUNCATE);", ckpt_cb, &second, &err);
    if (err) {
        sqlite3_free(err);
        err = nullptr;
    }

    sqlite3_close(c2);
    sqlite3_close(c1);

    std::printf("  [%-24s] 1st: rc=%d busy=%d log=%d ckpt=%d | 2nd: rc=%d busy=%d log=%d ckpt=%d\n",
                "single_db_selfblock",
                rc1, first.busy, first.log, first.ckpt,
                rc2, second.busy, second.log, second.ckpt);
    return rc1 == SQLITE_OK && first.seen && first.busy == 1 && first.log == 1 &&
           rc2 == SQLITE_OK && second.seen && second.busy == 0 && second.log == 0;
}

} // namespace

int main() {
    const auto dir = std::filesystem::temp_directory_path();
    std::printf("=== Standalone Native SQLite OP_Checkpoint + PRAGMA table_list Repro ===\n");
    std::printf("SQLite version: %s (%s)\n", sqlite3_libversion(), sqlite3_sourceid());

    bool ok = true;
    auto run = [&](bool pass) {
        if (!pass) ok = false;
    };
    run(check_locked_case(dir, "attach_passive", false,
                          "ATTACH ':memory:' AS a;", "PRAGMA wal_checkpoint(PASSIVE);"));
    run(check_locked_case(dir, "attach_truncate", false,
                          "ATTACH ':memory:' AS a;", "PRAGMA wal_checkpoint(TRUNCATE);"));
    run(check_locked_case(dir, "attach_noop", false,
                          "ATTACH ':memory:' AS a;", "PRAGMA wal_checkpoint(NOOP);"));
    run(check_locked_case(dir, "integrity_passive", true,
                          "PRAGMA integrity_check;", "PRAGMA wal_checkpoint(PASSIVE);"));
    run(check_locked_case(dir, "integrity_full", true,
                          "PRAGMA integrity_check;", "PRAGMA wal_checkpoint(FULL);"));
    run(check_locked_case(dir, "integrity_restart", true,
                          "PRAGMA integrity_check;", "PRAGMA wal_checkpoint(RESTART);"));
    run(check_locked_case(dir, "integrity_truncate", true,
                          "PRAGMA integrity_check;", "PRAGMA wal_checkpoint(TRUNCATE);"));
    run(check_locked_case(dir, "temp_table_truncate", false,
                          "CREATE TEMP TABLE t(x);", "PRAGMA wal_checkpoint(TRUNCATE);"));
    run(check_single_db_selfblock(dir));
    run(check_c_api_control(dir));

    if (!ok) {
        std::fprintf(stderr, "FAIL: expected SQLite OP_Checkpoint transaction-leak repro did not match\n");
        return 1;
    }
    std::printf("PASS: reproduced SQLITE_LOCKED (all modes/triggers) + single-DB self-block (busy=1) "
                "vs passing sqlite3_wal_checkpoint_v2 control.\n");
    return 0;
}
