# Case Study: Unmodified SQLite 3.49.1 VFS Crash-Consistency Fuzzing on DetLoom

This case study documents DetLoom's third real-world integration target: **unmodified [SQLite 3.49.1](https://www.sqlite.org/2025/sqlite-amalgamation-3490100.zip)** (official amalgamation, SHA-256 verified verbatim by CMake `FetchContent`: `6cebd1d8403fc58c30e93939b246f3e6e58d0765a5cd50546f16c00fd805d2c3`), bridged through a custom ~395 LOC single-threaded `sqlite3_vfs` (`showcase/sqlite/sqlite_vfs.hpp`) directly onto `detloom::VirtualDisk`.

Together with [`eBay/NuRaft`](CASE_STUDY_NURAFT.md) (distributed Raft consensus) and [`google/leveldb`](CASE_STUDY_LEVELDB.md) (LSM-Tree storage), SQLite validates DetLoom on a **B-Tree relational SQL engine** exercising page-level `pwrite_sync` / `pread_sync` / `ftruncate_sync` / `fsync_sync` / `remove_file_sync`, **both** rollback journal (`DELETE`) and write-ahead log (`WAL`) recovery paths, volatile WAL shared-memory (`-shm`) reconstruction after power loss, and **100% single-threaded bit-exact replay**.

---

## 1. Evidence & Scope Calibration

| Layer | Status |
| --- | --- |
| Unmodified upstream SQLite 3.49.1 amalgamation (`SHA256=6cebd1d8...`) built with zero patches | Verified (`FetchContent` URL hash + `SQLITE_THREADSAFE=0`) |
| 200-seed randomized crash-consistency campaign across both `DELETE` (100 seeds) and `WAL` (100 seeds) | Verified (200/200 passed, 5,200 txns, 3,201 crashes, 1,389 mid-`COMMIT` cuts, 1,320 torn writes) |
| Single-threaded bit-exact replay (`TraceHash` + counters + verdict) in both `DELETE` and `WAL` modes | Verified (`[REPLAY MATCH]` in CI across Ubuntu GCC Release, ASan+UBSan, Windows MSVC `/W4 /WX`) |
| Injected `missing-sync` negative controls detected, shrunk with `detloom::ddmin_shrink`, and exported to JSONL | Verified (`DELETE`: `database disk image is malformed`, 25 -> 2 ops; `WAL`: `no such table: kv`, 25 -> 1 op) |
| Upstream SQLite 3.49.1 durability bug discovered | **None claimed** — unmodified SQLite 3.49.1 passed all 200 seeds under `PRAGMA synchronous = EXTRA` with zero violations |

---

## 2. Architecture: `DetLoomSqliteVfs` (`showcase/sqlite/sqlite_vfs.hpp`)

Unlike LevelDB (which spawns a background compaction thread), SQLite compiled with `SQLITE_THREADSAFE=0` runs **entirely single-threaded** inside DetLoom's deterministic loop:

1. **Page-Level Storage (`sqlite3_io_methods` v2 → `detloom::VirtualDisk`)**:
   - `xWrite` → `VirtualDisk::pwrite_sync` (preserving `stable_prefix_len` and tracking dirty extents for sector-aligned 512-byte torn writes on crash).
   - `xRead` → `VirtualDisk::pread_sync` (zero-filling short tails and returning `SQLITE_IOERR_SHORT_READ` per SQLite's VFS contract).
   - `xTruncate` → `VirtualDisk::ftruncate_sync`.
   - `xSync` → `VirtualDisk::fsync_sync` (bypassed only in the `--mode missing-sync` negative control).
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

---

## 4. Workload, Oracle, and Verified Results

`sqlite_crash_fuzz` (`showcase/sqlite/sqlite_crash_fuzz.cpp`) generates randomized multi-operation workloads using 1024-byte pages (so 64–3,200-byte payloads exercise multi-page B-Trees and overflow chains):

- **`TxnWrite`**: Multi-row `BEGIN IMMEDIATE ... INSERT OR REPLACE / DELETE ... COMMIT`.
- **`TxnRollback`**: Multi-row `BEGIN IMMEDIATE ... ROLLBACK` (must leave durable state unchanged).
- **`Maintenance`**: `VACUUM` in `DELETE` mode, `PRAGMA wal_checkpoint(TRUNCATE)` in `WAL` mode.
- **`CrashLive`**: Sudden power loss on the live `VirtualDisk` (`torn_write_rate = 1.0`, `crash_reorder_rate ∈ {0.0, 0.5}`), fresh VFS reopen, `PRAGMA integrity_check == "ok"`, exact `SELECT k, v FROM kv` match against committed model, and continued live execution on the recovered image.
- **`CrashMidCommit`**: Captures up to 48 intermediate `VirtualDisk` snapshots at every `pwrite`/`truncate`/`fsync`/`delete` `op_seq` during a `COMMIT`, crashes the selected cut with `torn_write_rate = 1.0` and `crash_reorder_rate ∈ {0.0, 0.5}`, and verifies `PRAGMA integrity_check == "ok"` plus exact ACID atomicity (`recovered == pre_kv || recovered == post_kv`).

### Verified 200-Seed Campaign (Windows MinGW GCC 15.2.0 Release, `-DDETLOOM_WERROR=ON`)

| Scenario | Command | Result |
| --- | --- | --- |
| 200-seed fuzz (100 `DELETE` + 100 `WAL`) | `--mode fuzz --journal both --seeds 200 --ops 45` | **200/200 passed**, 5,200 txns, 3,201 crashes, 1,389 mid-commit cuts, 1,320 torn writes (~3s total) |
| Bit-exact replay (`DELETE`) | `--mode replay --journal delete --seed 1 --ops 40` | `PASSED`, `[REPLAY MATCH]`, `TraceHash 0xd4a07bfe0be49bf0` (19 txns, 5 rollbacks, 8 `VACUUM`s, 12 crashes, 4 mid-commit cuts, 1 torn write) |
| Bit-exact replay (`WAL`) | `--mode replay --journal wal --seed 2 --ops 40` | `PASSED`, `[REPLAY MATCH]`, `TraceHash 0xd5c96e344bcda922` (20 txns, 5 rollbacks, 6 checkpoints, 16 crashes, 6 mid-commit cuts, 7 torn writes) |
| Negative control (`missing-sync`, `DELETE`) | `--mode missing-sync --journal delete --seed 1 --seeds 10 --ops 24 --expect-bug` | Caught `database disk image is malformed (rc=11)`, `[REPLAY MATCH]` (`0x4fb5f240d9e6c3e5`), `ddmin` **25 -> 2 ops** (6 trials), 46 JSONL events rendered via `tools/render_trace.py` |
| Negative control (`missing-sync`, `WAL`) | `--mode missing-sync --journal wal --seed 1 --seeds 10 --ops 24 --expect-bug` | Caught `prepare SELECT failed: no such table: kv`, `[REPLAY MATCH]` (`0x7c18e1024e038b38`), `ddmin` **25 -> 1 op** (6 trials) |

---

## 5. Modeling Boundaries

1. **Single-connection, single-threaded (`SQLITE_THREADSAFE=0`)**: Exercises B-Tree, rollback journal, WAL, checkpointing, `VACUUM`, and crash recovery deterministically, but does not model multi-process POSIX `fcntl` / Windows byte-range lock contention or concurrent reader/writer WAL snapshots across OS threads.
2. **Per-file directory sync model**: `xDelete(..., syncDir=1)` flushes the deleted path's tombstone via `VirtualDisk::fsync_sync(norm)` rather than modeling a full hierarchical directory inode tree.
3. **Storage fault coverage**: Focuses on `torn_write_rate`, `crash_reorder_rate`, mid-commit `op_seq` cuts, and omitted `fsync`. Out-of-space (`SQLITE_FULL`) and `bit_rot_rate` corruption handling are wired in `DetLoomSqliteVfs` (`SQLITE_FULL` / `SQLITE_IOERR_*`) and can be layered on top in future scenarios.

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
python3 tools/render_trace.py sqlite_fail.jsonl -o sqlite_fail.html
```

For offline builds, pass `-DDETLOOM_SQLITE_SOURCE_DIR=/path/to/sqlite-amalgamation-3490100`.
