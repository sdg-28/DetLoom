# Changelog

All notable changes to **DetLoom** are documented here.

## [1.1.0] — 2026-12-25

### Real-World Unmodified System Integrations (3 Production C/C++ Targets, All CI-Green)
- **`eBay/NuRaft` (`063bb93e5d56200e75209c7651de39e44bfc2694`) — Distributed Raft Consensus (`showcase/nuraft/`)**:
  - Single-threaded deterministic adapter (`DetLoomGlobalMgr`, `DetLoomTimerScheduler`, `DetLoomRpcEndpoint`, `VirtualDiskLogStore`, `KvStateMachine`) with zero patches to upstream NuRaft.
  - Deterministic reproduction, `[REPLAY MATCH]`, `ddmin` shrinking, and JSONL trace export for a `RaftStateMachineSafety` conflict on Seed 10 (`log_idx=217`, `0x2c1cd5137c909e7d`), related to [ClickHouse #134150](https://github.com/ClickHouse/ClickHouse/issues/134150).
  - Logical snapshot replication (`--mode snapshot-chaos`) and `NuRaftFatalExit` interception uncovered an unreported PR #657 `RECEIVING_SNAPSHOT` regression (`N8_peer_last_log_idx_too_large` & companion `N16_snapshot_for_peer_not_found`), independently reproduced in zero-DetLoom native `FakeNetwork` (`showcase/nuraft/native_pr657_repro.cxx`) and reported upstream in [`eBay/NuRaft#695`](https://github.com/eBay/NuRaft/issues/695).
  - Dynamic cluster membership chaos (`--mode membership-chaos`, `add_srv`/`remove_srv`, 180/180 seeds passing).
- **`google/leveldb` 1.23 (`99b3c03b3284f5886f9ef9a4ef703d57373e61be`) — LSM-Tree Storage (`showcase/leveldb/`)**:
  - `DiskEnv` (`EnvWrapper`) over `VirtualDisk` with targeted recovery (`leveldb_recovery`) and randomized crash-consistency fuzzer (`leveldb_crash_fuzz`: `Put`/`Delete`/`WriteBatch`/`CompactRange`/live crash/`op_seq` cuts, prefix-atomic oracle, `ddmin`, JSONL export).
  - 200/200 seeds passing (2,268 crashes, 1,222 compactions, 486 `op_seq` cuts, 562 torn WALs, 543 unsynced rollbacks) plus `missing-wal-sync` and `missing-dir-sync` negative controls.
- **`SQLite 3.49.1` Amalgamation (SHA-256 verified) — B-Tree Relational SQL (`showcase/sqlite/`)**:
  - ~395 LOC single-threaded deterministic `sqlite3_vfs` (`DetLoomSqliteVfs`) over `VirtualDisk` covering page-level `pwrite`/`pread`/`ftruncate`/`fsync`/`remove` and volatile WAL `-shm` reconstruction.
  - 200/200 seeds passing across `DELETE` rollback journal and `WAL` modes (4,891 txns, 4,118 crashes, 1,364 mid-`COMMIT` cuts, 230 nested double crashes during recovery, 881 transient `ENOSPC` / `SQLITE_FULL` aborts, 1,449 torn writes), bit-exact `[REPLAY MATCH]`, and `missing-sync` `ddmin` negative controls.

### Core Library Improvements (`include/detloom/`, `src/`)
- **Synchronous `VirtualDisk` / `HostDisk` APIs**: Added liveness-guarded `*_sync` operations for non-coroutine C/C++ storage adapters.
- **POSIX Atomic Rename Crash Semantics**: Fixed `VirtualDisk::rename_file_sync()` / `on_host_crash()` to settle durable-source rename pairs `(new_path, old_path)` indivisibly under `crash_reorder_rate` and clear `atomic_rename` on subsequent mutations.
- **Reusable Adapter Building Blocks**:
  - Extracted header-only `detloom::ddmin_shrink<T>` in `include/detloom/chaos.hpp`.
  - Extracted `include/detloom/framed_storage.hpp` (FNV-1a framed atomic persistence + `FaultClassification`).
  - Added atomic `FaultAction::PartitionGroup` to `ChaosConfig`.
  - Added single umbrella header `include/detloom/detloom.hpp`.
- **Documentation & CI**:
  - Added `docs/CASE_STUDY_NURAFT.md`, `docs/CASE_STUDY_LEVELDB.md`, `docs/CASE_STUDY_SQLITE.md`, and `docs/INTEGRATION_GUIDE.md`.
  - Expanded GitHub Actions CI matrix across Linux (GCC Release, GCC ASan+UBSan, Clang), Windows (MSVC `/W4 /WX`), macOS (AppleClang), downstream `find_package(DetLoom REQUIRED)` consumer, and all three real-world showcases.

## [1.0.0] — 2026-12-23
- Initial zero-dependency C++20 deterministic simulation engine: virtual clock & `(time_ns, seq)` scheduler, SplitMix64 + Xoshiro256\*\* PRNG with libm-free integer latency distributions, virtual UDP/TCP/framed RPC network, crash-consistent `VirtualDisk`, cancellation-safe `when_any`, KV `LinearizabilityChecker`, `FaultSchedule` + `ddmin`, multi-threaded `run_campaign`, FNV-1a execution fingerprint, JSONL trace export, and offline HTML/SVG trace viewer & diff tools.
