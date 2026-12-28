# DetLoom v1.1.0 Release Notes

> **Release Scope Note**: Git tag `v1.1.0` was initially placed at `e5b28d8`; subsequent commits `fd84b7f`, `9836ec0`, and `53315a3` added NuRaft Jepsen linearizability, SQLite 3-connection WAL MVCC, LevelDB `snapshot-mvcc`, the real Asio TCP reproducer for `eBay/NuRaft#695`, and related fixes. **This historical note is superseded by [`RELEASE_NOTES_v1.2.0.md`](RELEASE_NOTES_v1.2.0.md), which is the first GitHub Release and covers the complete feature set above plus v1.2.0 additions.**

## Highlights

**DetLoom** is a zero-dependency C++20 Deterministic Simulation Testing (DST) framework designed to test **existing, unmodified C and C++ distributed systems and storage engines** without rewriting them around framework-specific coroutines.

This release validates DetLoom end-to-end across **three unmodified production C/C++ codebases spanning three distinct system domains**, all continuously verified in GitHub Actions across **Ubuntu GCC Release, Ubuntu GCC ASan+UBSan, Ubuntu Clang, and Windows MSVC `/W4 /WX`**:

| Target System | Domain | Verified Results (Zero Upstream Patches) |
| --- | --- | --- |
| **[`eBay/NuRaft`](https://github.com/eBay/NuRaft)** (`063bb93e`) | Distributed Raft consensus | • Reproduces `RaftStateMachineSafety` divergence (Seed 10, `0x2c1cd5137c909e7d`, `ddmin 23 -> 18`, related to [ClickHouse #134150](https://github.com/ClickHouse/ClickHouse/issues/134150)).<br>• Discovered PR #657 `RECEIVING_SNAPSHOT` fatal Leader exit (`N8` & companion `N16`), verified across **three independent layers**: DetLoom DST (`ddmin 13 -> 4`) -> zero-DetLoom native `FakeNetwork` -> **real `127.0.0.1` Asio TCP sockets + real OS threads** ([`eBay/NuRaft#695`](https://github.com/eBay/NuRaft/issues/695)).<br>• `--mode transfer-chaos`: reproduces open [`eBay/NuRaft#553`](https://github.com/eBay/NuRaft/issues/553) (Learner promoted via `yield_leadership`/`request_leadership`) escalating to **silent `RaftStateMachineSafety` split-brain commit** at default `max_append_size=100` (Seed 41, `0xd899bf2ed8476882`, `ddmin 12 -> 2`).<br>• Jepsen-style `LinearizabilityChecker`: **100/100** quorum `Put`/`Get`/`CAS` seeds passing (9,258 concurrent ops); unsafe local `is_leader()` `stale-read` caught & shrunk `10 -> 1` single partition.<br>• Dynamic membership chaos (`add_srv`/`remove_srv`): **180/180** seeds passing. |
| **[`google/leveldb 1.23`](https://github.com/google/leveldb)** (`99b3c03b`) | LSM-Tree storage engine | • **200/200** randomized crash-fuzz seeds passing (2,268 crashes, 1,222 compactions, 486 `op_seq` cuts, 562 torn WALs, 543 unsynced rollbacks).<br>• **100/100** `GetSnapshot()` MVCC + `CompactRange` + crash seeds passing (530 pinned snapshots, 1,575 `verify_checksums=true` checks across 516 compactions and 545 crashes).<br>• Surfaced and fixed a real POSIX atomic-rename crash bug in DetLoom's own `VirtualDisk`.<br>• Injected `missing-wal-sync` (`25 -> 2` ops) and `missing-dir-sync` (`25 -> 1` op) `ddmin` negative controls. |
| **[`SQLite 3.49.1`](https://www.sqlite.org/2025/sqlite-amalgamation-3490100.zip)** (SHA-256 verified) | B-Tree relational SQL (`DELETE` & `WAL`) | • **200/200** single-connection seeds passing (4,891 txns, 4,118 crashes, 1,364 mid-`COMMIT` cuts, **230 nested double crashes during recovery**, **881 transient `ENOSPC`/`SQLITE_FULL` aborts**, 1,449 torn writes).<br>• **100/100** 3-connection concurrent WAL MVCC seeds passing (per-handle `xLock`/`xShmLock` contention, 689 snapshots, 1,545 isolation checks, 705 crashes while readers held active read-marks).<br>• **100/100** `pragma-chaos` seeds passing (`auto_vacuum=FULL`, 704 nested `SAVEPOINT` txns, 601 runtime `DELETE`/`WAL`/`TRUNCATE`/`PERSIST` journal switches, 179 double crashes).<br>• **Discovered an unfixed upstream SQLite `OP_Checkpoint` + `PRAGMA table_list` transaction-leak bug** (`SQLITE_LOCKED` across all checkpoint modes after `ATTACH`/`integrity_check`/`TEMP TABLE` + single-DB `PRAGMA main.wal_checkpoint(TRUNCATE)` self-block `busy=1`), reproduced standalone with **zero DetLoom** on both **SQLite 3.49.1 and latest SQLite 3.55.0 (`2026-12-07 c63252be`)** ([`native_wal_checkpoint_repro.cpp`](../showcase/sqlite/native_wal_checkpoint_repro.cpp)).<br>• Single-threaded bit-exact `[REPLAY MATCH]` in both `DELETE` and `WAL` modes + `missing-sync` `ddmin` controls + `PRAGMA synchronous = FULL` vs `EXTRA` boundary verification. |

---

## Core Engine Additions

- **Liveness-guarded synchronous disk API (`HostDisk::*_sync` / `VirtualDisk::*_sync`)** for callback/VFS/Env storage bridges without coroutine rewrites.
- **Paired POSIX atomic rename crash semantics** in `VirtualDisk::rename_file_sync()` / `on_host_crash()` (indivisible persistence/rollback under `crash_reorder_rate`, cleared on subsequent mutations).
- **Reusable adapter utilities**:
  - Header-only generic `detloom::ddmin_shrink<T>` (`include/detloom/chaos.hpp`).
  - Reusable FNV-1a framed atomic storage & `FaultClassification` (`include/detloom/framed_storage.hpp`).
  - Atomic `FaultAction::PartitionGroup` in `ChaosConfig`.
  - Single umbrella header `#include "detloom/detloom.hpp"`.
- **Documentation**: `docs/CASE_STUDY_NURAFT.md`, `docs/CASE_STUDY_LEVELDB.md`, `docs/CASE_STUDY_SQLITE.md`, `docs/INTEGRATION_GUIDE.md`, and `docs/TECHNICAL_POSTMORTEM.md`.

---

## Cross-Platform CI Verification

Verified on GitHub Actions run [`51887955638`](https://github.com/sdg-28/DetLoom/actions/runs/51887955638) (CI #21, commit `53315a3`, **14/14 jobs green**; the earlier successful run [`51758225621`](https://github.com/sdg-28/DetLoom/actions/runs/51758225621) / #20 was also 14/14 green):
- **DetLoom Core (5 jobs)**: Ubuntu GCC Release (`-Werror`), Ubuntu GCC ASan+UBSan, Ubuntu Clang Release, Windows MSVC Release (`/W4 /WX`), macOS AppleClang Release, including downstream `find_package(DetLoom REQUIRED)` consumer verification.
- **Showcases (9/9 jobs green)**: NuRaft, LevelDB, and SQLite 3.49.1 each verified under Ubuntu GCC Release, Ubuntu GCC ASan+UBSan (zero memory leaks / UB), and Windows MSVC Release (`/W4 /WX`).

*(Correction 2026-12-28: an earlier revision of this file cited run `51754888551` (#19), which failed during macOS runner acquisition and must not be used as verification evidence.)*

## Quick Start

```bash
# Core library (zero external dependencies)
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DDETLOOM_WERROR=ON
cmake --build build && ctest --test-dir build --output-on-failure

# Enable any real-world showcase
cmake -S . -B build-all -DCMAKE_BUILD_TYPE=Release \
  -DDETLOOM_BUILD_NURAFT_SHOWCASE=ON \
  -DDETLOOM_BUILD_LEVELDB_SHOWCASE=ON \
  -DDETLOOM_BUILD_SQLITE_SHOWCASE=ON
```
