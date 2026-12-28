# Case Study: Unmodified SQLite 3.49.1 VFS Crash-Consistency Fuzzing on DetLoom

This case study documents DetLoom's third real-world integration target: **unmodified [SQLite 3.49.1](https://www.sqlite.org/2025/sqlite-amalgamation-3490100.zip)** (official amalgamation, SHA-256 verified verbatim by CMake `FetchContent`: `6cebd1d8403fc58c30e93939b246f3e6e58d0765a5cd50546f16c00fd805d2c3`), bridged through a custom ~500 LOC single-threaded `sqlite3_vfs` (`showcase/sqlite/sqlite_vfs.hpp`) directly onto `detloom::VirtualDisk`.

Together with [`eBay/NuRaft`](CASE_STUDY_NURAFT.md) (distributed Raft consensus) and [`google/leveldb`](CASE_STUDY_LEVELDB.md) (LSM-Tree storage), SQLite validates DetLoom on a **B-Tree relational SQL engine** exercising page-level `pwrite_sync` / `pread_sync` / `ftruncate_sync` / `fsync_sync` / `remove_file_sync`, **both** rollback journal (`DELETE`) and write-ahead log (`WAL`) recovery paths, volatile WAL shared-memory (`-shm`) reconstruction after power loss, and **100% single-threaded bit-exact replay**.

---

## 1. Evidence & Scope Calibration

| Layer | Status |
| --- | --- |
| Unmodified upstream SQLite 3.49.1 amalgamation (`SHA256=6cebd1d8...`) built with zero patches | Verified (`FetchContent` URL hash + `SQLITE_THREADSAFE=0`) |
| 200-seed single-conn + 100-seed 3-conn WAL MVCC + 100-seed `pragma-chaos` crash campaigns across `DELETE`/`WAL`/`TRUNCATE`/`PERSIST` | Verified (200/200 single-conn: 4,891 txns, 4,118 crashes, 230 double crashes, 881 `ENOSPC` aborts; 100/100 3-conn WAL MVCC: 689 snapshots, 1,545 isolation checks, 705 crashes; 100/100 `pragma-chaos`: 2,545 txns, 1,966 crashes, 179 double crashes, 601 runtime journal-mode switches, 704 nested `SAVEPOINT` txns) |
| Single-threaded bit-exact replay (`TraceHash` + counters + verdict) in both `DELETE` and `WAL` modes | Verified (`[REPLAY MATCH]` in CI across Ubuntu GCC Release, ASan+UBSan, Windows MSVC `/W4 /WX`) |
| Injected `missing-sync` negative controls detected, shrunk with `detloom::ddmin_shrink`, and exported to JSONL | Verified (`DELETE`: `database disk image is malformed`, 25 -> 2 ops; `WAL`: `no such table: kv`, 25 -> 1 op) |
| Upstream SQLite durability/data-corruption bug discovered | **None observed** — unmodified SQLite 3.49.1 passed all 400 crash-consistency seeds under `PRAGMA synchronous = EXTRA` with zero ACID or `integrity_check` violations |
| Upstream SQLite `OP_Checkpoint` + `PRAGMA table_list` transaction-leak bug discovered (`SQLITE_LOCKED` & single-DB self-block `busy=1`) | **Verified on unmodified SQLite 3.49.1 AND latest SQLite 3.55.0 (`2026-12-07 c63252be`)** with zero DetLoom, zero custom VFS, on real OS filesystem (including `-DSQLITE_DEBUG`) in [`native_wal_checkpoint_repro.cpp`](../showcase/sqlite/native_wal_checkpoint_repro.cpp) |

---

## 2. Architecture: `DetLoomSqliteVfs` (`showcase/sqlite/sqlite_vfs.hpp`)

Unlike LevelDB (which spawns a background compaction thread), SQLite compiled with `SQLITE_THREADSAFE=0` runs **entirely single-threaded** inside DetLoom's deterministic loop:

1. **Page-Level Storage (`sqlite3_io_methods` v2 → `detloom::VirtualDisk`)**:
   - `xWrite` → `VirtualDisk::pwrite_sync` (preserving `stable_prefix_len` and tracking dirty extents for sector-aligned 512-byte torn writes on crash).
   - `xRead` → `VirtualDisk::pread_sync` (zero-filling short tails and returning `SQLITE_IOERR_SHORT_READ` per SQLite's VFS contract).
   - `xTruncate` → `VirtualDisk::ftruncate_sync`.
   - `xSync` → `VirtualDisk::fsync_sync` (bypassed only in the `--mode missing-sync` negative control); evaluates `DETLOOM_FAILPOINT("sqlite.vfs.sync")` and returns `SQLITE_IOERR_FSYNC` when armed by `--mode sync-failpoint --failpoint sqlite.vfs.sync:...` (unregistered point is inactive with zero RNG/trace impact).
   - `xDelete(zName, syncDir)` → `VirtualDisk::remove_file_sync`, followed by `VirtualDisk::fsync_sync(norm)` when `syncDir != 0` (modeling durable directory-entry unlink).
   - `xSectorSize` returns `512` and `xDeviceCharacteristics` returns `0` so SQLite cannot rely on hardware atomic writes or safe-append shortcuts and must enforce full journaling/sync barriers.
2. **Volatile WAL Shared Memory (`xShmMap` / `xShmLock` / `xShmUnmap`)**:
   - WAL `-shm` index pages live strictly in volatile heap memory inside `DetLoomSqliteVfs::shm_files_`.
   - Every simulated crash mounts the crashed `VirtualDisk` snapshot on a **fresh** `DetLoomSqliteVfs` with empty `shm_files_`, forcing unmodified SQLite to reconstruct the WAL index from `db/main.db-wal` on every recovery.
3. **Deterministic Entropy & Post-Crash Process Teardown**:
   - **Process-global PRNG trap**: SQLite's `sqlite3_randomness()` (used for rollback journal checksum nonces) queries the **default** VFS (`sqlite3_vfs_find(0)`) and caches its internal PRNG across connections in the same process. Registering `DetLoomSqliteVfs` with `make_default = true` and calling `sqlite3_randomness(0, 0)` at the start of each run guarantees bit-exact replay across back-to-back runs in the same process.
   - **Dead-process teardown (`dead_process = true`)**: Before closing the crashed live `sqlite3*` handle (required to keep ASan/LSan 100% leak-free), the harness flips `vfs->dead_process = true` so `sqlite3_close()` frees memory without issuing phantom post-crash WAL checkpoints to `VirtualDisk` or `TraceLog`.

---

## 3. Real-World Lesson Caught by `VirtualDisk`: `FULL` vs `EXTRA` Durability

During initial integration, running `sqlite_crash_fuzz` under `PRAGMA synchronous = FULL` immediately failed on **Seed 1, Step 1** in `DELETE` mode (`ACID state mismatch: missing(k2) missing(k6)`), and also failed in `WAL` mode when `PRAGMA journal_mode = WAL` was executed *before* `PRAGMA synchronous = EXTRA`.

Inspecting DetLoom's JSONL trace immediately pinpointed the exact mechanism in unmodified `sqlite3.c:59430` and `60941–60942`:

```c
pPager->fullSync  = level >= PAGER_SYNCHRONOUS_FULL  ? 1 : 0;
pPager->extraSync = level == PAGER_SYNCHRONOUS_EXTRA ? 1 : 0;
...
rc = sqlite3OsDelete(pPager->pVfs, pPager->zJournal, pPager->extraSync);
```

- Under `PRAGMA synchronous = FULL`, SQLite deliberately passes `syncDir = 0` when unlinking `db/main.db-journal` at transaction commit.
- On a sudden power loss immediately after `COMMIT` returns, `VirtualDisk::on_host_crash()` rolled back the unsynced unlink tombstone, resurrecting the hot rollback journal — causing SQLite on reopen to cleanly roll back the just-committed transaction (preserving ACI, but losing post-`COMMIT` durability for that transaction).
- Similarly, switching a brand-new database into `WAL` mode executes an initial `DELETE`-mode transaction on the header page; if `PRAGMA synchronous = EXTRA` is set *after* `PRAGMA journal_mode = WAL`, that initial mode-switch journal unlink can still roll back on an immediate Step 0 power loss (`ddmin` shrank the 33-op workload down to 1 single `crash_live` op in 6 trials!).
- Setting `PRAGMA synchronous = EXTRA` **before** `PRAGMA journal_mode = WAL` (and `DELETE`) guarantees strict post-`COMMIT` durability in both modes.

### 3.2 `UNIXFILE_DIRSYNC` Hardening & Upstream SQLite `OP_Checkpoint` + `PRAGMA table_list` Bug (3.49.1 & 3.55.0)

Extending the harness with `--mode pragma-chaos` (`PRAGMA auto_vacuum = FULL`, nested `SAVEPOINT`/`ROLLBACK TO`/`RELEASE`, and runtime `DELETE`/`WAL`/`TRUNCATE`/`PERSIST` journal-mode switching with mid-switch crashes and `ENOSPC`) surfaced two concrete findings:

1. **VFS Model Gap Fixed (`UNIXFILE_DIRSYNC`)**: Seed 1 initially resurrected a stale `-wal` after a `WAL -> PERSIST` switch followed by an `ENOSPC` crash because `DetLoomSqliteVfs` only flushed unlinks when `xDelete(..., syncDir=1)`. Unmodified SQLite (`os_unix.c:42372`) relies on `UNIXFILE_DIRSYNC` — the first `xSync()` on any newly created journal/WAL flushes parent-directory unlinks. Adding `pending_dir_unlinks_` + `dir_sync_needed` + `sync_directory()` to `showcase/sqlite/sqlite_vfs.hpp` fixed this cleanly.
2. **Real Upstream SQLite Bug Caught on Seed 5 (Verified on Unmodified 3.49.1 & Latest 3.55.0 `2026-12-07 c63252be`, Zero DetLoom)**:
   - On Seed 5, `PRAGMA wal_checkpoint(TRUNCATE);` failed with **`SQLITE_LOCKED (rc=6: "database table is locked")`** on a single connection with `sqlite3_get_autocommit(db) == 1` and zero open transactions.
   - Extracting the minimal sequence into a standalone zero-DetLoom, zero-custom-VFS reproducer ([`showcase/sqlite/native_wal_checkpoint_repro.cpp`](../showcase/sqlite/native_wal_checkpoint_repro.cpp)) reproduces the bug identically on the real OS filesystem against both **SQLite 3.49.1** and **latest SQLite 3.55.0 (`2026-12-07 c63252be05c68d55`)**, including under `-DSQLITE_DEBUG`; all five checkpoint modes (`PASSIVE`/`FULL`/`RESTART`/`TRUNCATE`/`NOOP`) are also reproduced with the official 3.55.0 Windows `sqlite3.exe` CLI binary:
     ```sql
     -- 3-line minimal repro on a fresh 0-byte database (fails for PASSIVE/FULL/RESTART/TRUNCATE/NOOP):
     ATTACH ':memory:' AS a;          -- any instantiated temp/ATTACHed B-tree works; e.g. CREATE TEMP TABLE t(x); or PRAGMA integrity_check; on a DB with a table
     PRAGMA journal_mode = WAL;
     PRAGMA wal_checkpoint(PASSIVE);  -- FAILS: SQLITE_LOCKED (rc=6, "database table is locked")!
     ```
   - **Exact root cause in unmodified `sqlite3.c` (3.55.0 line numbers)**:
     1. `OP_Checkpoint` sets `p->readOnly = 0`, so `db->nVdbeWrite == 1` while `PRAGMA wal_checkpoint(...)` executes.
     2. When `main` has just entered WAL mode (`pPager->journalMode == WAL && pPager->pWal == 0`), `sqlite3PagerCheckpoint()` (`sqlite3.c:67920`, added for forum post `fd0f19d229156939`) calls recursive `sqlite3_exec(db, "PRAGMA table_list", 0, 0, 0)` to initialize `pWal`.
     3. `PRAGMA table_list` (`p->readOnly == 1`) opens `TRANS_READ` transactions on every open B-tree (`main`, `temp` if instantiated, and all `ATTACH`ed DBs). When it halts in `sqlite3VdbeHalt()`, the commit block guard `!sqlite3VtabInSync(db) && db->autoCommit && db->nVdbeWrite == (p->readOnly == 0)` (`sqlite3.c:92439-92441`) evaluates to `1 == 0` (**false**), so `vdbeCommit()` is **skipped** and the `TRANS_READ` transaction remains open (notably on attached/temp B-trees).
     4. **Manifestation A (`SQLITE_LOCKED`)**: `sqlite3Checkpoint()` (`sqlite3.c:195303-195305`) loops over all open database slots, and `sqlite3BtreeCheckpoint()` (`sqlite3.c:85578`) hits `pBt->inTransaction != TRANS_NONE` on a `temp`/`ATTACH`ed B-tree, returning `SQLITE_LOCKED (rc=6)` across every checkpoint mode (`PASSIVE`, `FULL`, `RESTART`, `TRUNCATE`, `NOOP`).
     5. **Manifestation B (Single-DB Self-Block `busy=1`)**: Even with a single database (no `temp`, no `ATTACH`, no active transactions on any connection), when another idle connection commits a WAL frame before `c1` runs `PRAGMA main.wal_checkpoint(TRUNCATE);`, the first call returns `busy=1, log=1, checkpointed=1` (failing to truncate the WAL) while a 2nd call succeeds (`busy=0, log=0, checkpointed=0`).
     6. **Control**: Calling the C API `sqlite3_wal_checkpoint_v2(db, NULL, SQLITE_CHECKPOINT_TRUNCATE, ...)` on the exact same state succeeds (`rc=0, log=0, ckpt=0`).
   - **Upstream report:** posted to the official SQLite Bug Forum on 2026-12-28 as [`SQLITE_LOCKED` from `wal_checkpoint` on a fresh WAL database](https://sqlite.org/bugs/forumpost/db14d43b0e38de4c10c87e5b4c236c560d9b006d879d34073ecf92c7403b7f17) (anonymous guest post; `Awaiting Moderator Approval` at submission, subsequently moderator-approved and publicly visible as `Status: Open` with 0 replies as of latest live check); details in [`UPSTREAM_SQLITE_WAL_CHECKPOINT_BUG.md`](UPSTREAM_SQLITE_WAL_CHECKPOINT_BUG.md).

---

## 4. Workload, Oracle, and Verified Results

`sqlite_crash_fuzz` (`showcase/sqlite/sqlite_crash_fuzz.cpp`) generates randomized multi-operation workloads using 1024-byte pages (so 64–3,200-byte payloads exercise multi-page B-Trees and overflow chains):

- **`TxnWrite`**: Multi-row `BEGIN IMMEDIATE ... INSERT OR REPLACE / DELETE ... COMMIT`.
- **`TxnRollback`**: Multi-row `BEGIN IMMEDIATE ... ROLLBACK` (must leave durable state unchanged).
- **`Maintenance`**: `VACUUM` in `DELETE` mode, `PRAGMA wal_checkpoint(TRUNCATE)` in `WAL` mode.
- **`DiskFullTxn`**: Injects transient `enospc_rate = 0.45` (`SQLITE_FULL` from `xOpen`/`xWrite`/`xTruncate`) during a multi-row transaction, clears `enospc_rate`, completes rollback if still inside a transaction, simulates a sudden power loss, and asserts `PRAGMA integrity_check == "ok"` plus exact ACID atomicity (`pre_kv` or `post_kv`, zero partial rows).
- **`CrashLive`**: Sudden power loss on the live `VirtualDisk` (`torn_write_rate = 1.0`, `crash_reorder_rate ∈ {0.0, 0.5}`), fresh VFS reopen, `PRAGMA integrity_check == "ok"`, exact `SELECT k, v FROM kv` match against committed model, and continued live execution on the recovered image.
- **`CrashMidCommit` (+ Nested Crash-During-Recovery)**: Captures up to 48 intermediate `VirtualDisk` snapshots at every `pwrite`/`truncate`/`fsync`/`delete` `op_seq` during a `COMMIT`, crashes the selected cut with `torn_write_rate = 1.0` and `crash_reorder_rate ∈ {0.0, 0.5}`, and verifies `PRAGMA integrity_check == "ok"` plus exact ACID atomicity (`pre_kv || post_kv`). While that first recovery runs, the harness also captures up to 32 intermediate `op_seq` cuts inside hot-journal rollback / WAL recovery, applies a **second** power loss mid-recovery, and verifies a third boot still passes `PRAGMA integrity_check == "ok"` and exact ACID atomicity.
- **`sync-failpoint` mode**: opens schema first, registers configured `--failpoint` points, commits a 3-row transaction; on error verifies `sqlite.vfs.sync` actually fired, rolls back if SQLite is still inside a transaction, checks autocommit restoration, crash-recovers the image with `PRAGMA integrity_check == "ok"` and pre/post ACID atomicity, then retries on a fresh VFS (bounded to 8 attempts). A clean retry must pass final `integrity_check` and exact KV equality. Unknown point names and unlimited (`max_fires=0`) faults that remain armed return `INCONCLUSIVE`; `prob=0` passes with zero fires/aborts. Explicit rollback is harness behavior; recovery may legally land in either pre- or post-transaction state, and retries use idempotent `INSERT OR REPLACE` writes.

### Verified 200-Seed Campaign (Windows MinGW GCC 15.2.0 Release, `-DDETLOOM_WERROR=ON`)

| Scenario | Command | Result |
| --- | --- | --- |
| 200-seed fuzz (100 `DELETE` + 100 `WAL`) | `--mode fuzz --journal both --seeds 200 --ops 45` | **200/200 passed**, 4,891 txns, 4,118 crashes, 1,364 mid-commit cuts, 230 double crashes, 881 `ENOSPC` aborts, 1,449 torn writes (~4s total) |
| 100-seed 3-conn WAL MVCC | `--mode wal-mvcc --seeds 100 --ops 45` | **100/100 passed**, 1,532 writer commits, 689 overlapping MVCC snapshots, 1,545 snapshot-isolation checks across `PASSIVE`/`TRUNCATE` checkpoints, 705 crashes while readers held read-marks, 325 torn writes |
| 100-seed `pragma-chaos` | `--mode pragma-chaos --seeds 100 --ops 45` | **100/100 passed**, 2,545 committed txns, 1,966 crashes, 796 mid-commit cuts, 179 double crashes, 464 `ENOSPC` aborts, 601 runtime `DELETE`/`WAL`/`TRUNCATE`/`PERSIST` journal switches, 704 nested `SAVEPOINT` txns, 627 torn writes |
| Standalone zero-DetLoom upstream bug repro | `sqlite_native_wal_checkpoint_repro` | **PASS** on unmodified SQLite 3.49.1 **and** latest SQLite 3.55.0 (`2026-12-07 c63252be`): reproduces 8/8 `SQLITE_LOCKED` triggers/modes (incl. NOOP) + single-DB self-block (`busy=1`) vs passing `sqlite3_wal_checkpoint_v2` control |
| Bit-exact replay (`DELETE`) | `--mode replay --journal delete --seed 1 --ops 40` | `PASSED`, `[REPLAY MATCH]`, `TraceHash 0x7c9c145c561ccee6` (18 txns, 3 rollbacks, 6 `VACUUM`s, 18 crashes, 3 mid-commit cuts, 2 double crashes, 6 `ENOSPC` aborts, 4 torn writes) |
| Bit-exact replay (`WAL`) | `--mode replay --journal wal --seed 2 --ops 40` | `PASSED`, `[REPLAY MATCH]`, `TraceHash 0x60715a737a5d0f76` (15 txns, 1 rollback, 8 checkpoints, 19 crashes, 2 mid-commit cuts, 3 `ENOSPC` aborts, 4 torn writes) |
| Negative control (`missing-sync`, `DELETE`) | `--mode missing-sync --journal delete --seed 1 --seeds 10 --ops 24 --expect-bug` | Caught `database disk image is malformed (rc=11)`, `[REPLAY MATCH]` (`0x4fb5f240d9e6c3e5`), `ddmin` **25 -> 2 ops** (6 trials), 46 JSONL events rendered via `tools/render_trace.py` |
| Negative control (`missing-sync`, `WAL`) | `--mode missing-sync --journal wal --seed 1 --seeds 10 --ops 24 --expect-bug` | Caught `prepare SELECT failed: no such table: kv`, `[REPLAY MATCH]` (`0x7c18e1024e038b38`), `ddmin` **25 -> 1 op** (6 trials) |
| VFS `xSync` failpoint (`DELETE`) | `--mode sync-failpoint --journal delete --seed 1 --failpoint sqlite.vfs.sync:1.0:1` | **PASSED**, `[REPLAY MATCH]`, `0x901b2d259edd854e`, `Failpoint aborts: 1 | Retry successes: 1 | Crashes: 1`, `sqlite.vfs.sync=1` |
| VFS `xSync` failpoint (`WAL`) | `--mode sync-failpoint --journal wal --seed 2 --failpoint sqlite.vfs.sync:1.0:1` | **PASSED**, `[REPLAY MATCH]`, `0xd11e4acb6fa2be32`, `Failpoint aborts: 1 | Retry successes: 1 | Crashes: 1`, `sqlite.vfs.sync=1` |
| Failpoint default-off / `prob=0` baseline | `--mode sync-failpoint --journal delete --seed 1` (with/without `--failpoint sqlite.vfs.sync:0`) | **PASSED**, `[REPLAY MATCH]`, `0x952076ce676cc448`, `Failpoint aborts: 0`, `Retry successes: 0`; inactive evaluation leaves trace identical |

---

## 5. Modeling Boundaries

1. **Single-threaded interleaved concurrency (`SQLITE_THREADSAFE=0`)**: Exercises B-Tree, rollback journal, WAL, checkpointing, `VACUUM`, nested crash-during-recovery, `SQLITE_FULL` handling, and 3-connection concurrent WAL MVCC snapshot isolation via per-handle `xLock`/`xShmLock` (`SQLITE_BUSY`) deterministically, without modeling OS thread preemption or cross-process kernel `fcntl` races.
2. **Per-file directory sync model**: `xDelete(..., syncDir=1)` flushes the deleted path's tombstone via `VirtualDisk::fsync_sync(norm)` rather than modeling a full hierarchical directory inode tree.
3. **Storage fault coverage**: Exercises `torn_write_rate`, `crash_reorder_rate`, mid-commit & mid-recovery `op_seq` cuts, transient `enospc_rate` (`SQLITE_FULL`), omitted `fsync`, and the code-internal `sqlite.vfs.sync` failpoint (`SQLITE_IOERR_FSYNC`). Silent storage corruption (`bit_rot_rate`) is supported by `VirtualDisk` and can be enabled for checksum/corruption-detection scenarios. The fsync failpoint is implemented in DetLoom's single-threaded VFS, not in SQLite's OS VFS, and pass verdicts are observations on the modeled disk; CuttleFS (USENIX ATC'20) documents real fsync-failure paths that can corrupt application state, so the harness continues to treat any failed `integrity_check` or KV mismatch as a violation.

---

## 6. Reproduce Locally

```bash
cmake -S . -B build-sqlite -DCMAKE_BUILD_TYPE=Release -DDETLOOM_WERROR=ON -DDETLOOM_BUILD_SQLITE_SHOWCASE=ON
cmake --build build-sqlite --target sqlite_crash_fuzz --parallel
ctest --test-dir build-sqlite -R '^detloom_sqlite_' --output-on-failure

# Extended 200-seed DELETE + WAL campaign
./build-sqlite/showcase/sqlite/sqlite_crash_fuzz --mode fuzz --journal both --seeds 200 --ops 45

# Injected missing-sync negative control + ddmin + HTML timeline
./build-sqlite/showcase/sqlite/sqlite_crash_fuzz --mode missing-sync --journal delete --seed 1 --seeds 10 --ops 24 --expect-bug --trace-out sqlite_fail.jsonl

# Deterministic code-internal VFS sync failpoint (returns SQLITE_IOERR_FSYNC once, then
# rolls back/crash-recovers/retries: [REPLAY MATCH], 0x901b2d259edd854e for DELETE seed 1)
./build-sqlite/showcase/sqlite/sqlite_crash_fuzz --mode sync-failpoint --journal delete --seed 1 --failpoint sqlite.vfs.sync:1.0:1
python3 tools/render_trace.py sqlite_fail.jsonl -o sqlite_fail.html
```

For offline builds, pass `-DDETLOOM_SQLITE_SOURCE_DIR=/path/to/sqlite-amalgamation-3490100`.
