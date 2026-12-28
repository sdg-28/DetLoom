# Bridging Existing C/C++ Systems into Deterministic Simulation Testing: A Technical Postmortem

> **TL;DR**: Most Deterministic Simulation Testing (DST) frameworks only demonstrate toy systems written natively in their own coroutine runtime. With **DetLoom**, we integrated **three unmodified production C/C++ systems** across consensus (`eBay/NuRaft`), LSM-Tree storage (`google/leveldb 1.23`), and B-Tree relational SQL (`SQLite 3.49.1`). Along the way, DetLoom uncovered a fatal Leader-crash regression in `eBay/NuRaft` ([`#695`](https://github.com/eBay/NuRaft/issues/695), independently reproduced over real `127.0.0.1` Asio TCP sockets), proved open [`eBay/NuRaft#553`](https://github.com/eBay/NuRaft/issues/553) escalates to a silent split-brain commit (`ddmin 12 -> 2`), caught an **unfixed `OP_Checkpoint` + `PRAGMA table_list` transaction-leak bug in unmodified SQLite 3.49.1 & latest SQLite 3.55.0 (`2026-12-07 c63252be`)** (reproduced in 3 lines of SQL with zero DetLoom), exposed a POSIX atomic-rename bug in our own `VirtualDisk`, and surfaced concrete determinism and durability traps that every C++ DST integration hits in practice.

---

## 1. Why Existing C++ Systems Rarely Adopt DST

Deterministic Simulation Testing (popularized by FoundationDB, TigerBeetle, and Antithesis) is famously effective at finding deep distributed and storage bugs. Yet in the C++ ecosystem, almost no production codebase adopts open-source DST libraries because of three friction barriers:

1. **Coroutine lock-in**: Real C++ systems (`NuRaft`, `LevelDB`, `SQLite`) are written around callback interfaces (`rpc_client_factory`, `delayed_task_scheduler`), synchronous virtual filesystems (`leveldb::Env`, `sqlite3_vfs`), and mutexes — not a framework's custom C++20 coroutine runtime.
2. **Credibility gap**: Finding a bug inside a custom simulator is easy to dismiss as an adapter artifact unless you can independently reproduce it outside the simulator.
3. **Vacuous passes & flaky verdicts**: Without strict coverage assertions, deterministic replay verification, and clean separation between adapter bugs, injected negative controls, and genuine invariant violations, DST harnesses quickly become noisy or silently green.

DetLoom was engineered specifically to tear down those three barriers: keep the core zero-dependency, provide **both** C++20 coroutine and synchronous/callback integration seams (`Scheduler::schedule_host_after`, liveness-guarded `HostDisk::*_sync`, `detloom/framed_storage.hpp`, `detloom::ddmin_shrink<T>`), and prove credibility on real, unpatched upstream repositories.

---

## 2. Case Study 1 — `eBay/NuRaft`: Three-Layer Verification Closure (`#695`) & Jepsen Linearizability

### Integration Seam (~1,600 LOC adapter, 0 lines of NuRaft modified)
We compiled unmodified [`eBay/NuRaft @ 063bb93e`](https://github.com/eBay/NuRaft/commit/063bb93e5d56200e75209c7651de39e44bfc2694) verbatim and replaced its OS threads, timers, Asio sockets, and disk with:
- `DetLoomGlobalMgr` (`nuraft::global_mgr`) -> schedules `exec_append()` and `exec_commit()` onto DetLoom's single-threaded scheduler.
- `DetLoomTimerScheduler` (`nuraft::delayed_task_scheduler`) -> virtual timers with deterministic integer sequence IDs (never pointer-keyed map iteration).
- `DetLoomRpcEndpoint` -> DetLoom simulated network with `FaultAction::PartitionGroup`, host pauses, and crashes.
- `VirtualDiskLogStore` + `KvStateMachine` -> crash-consistent `VirtualDisk` with FNV-1a framed storage (`detloom/framed_storage.hpp`) and multi-object logical snapshots.

### Finding 1: `N8` & Companion `N16` Fatal Leader Exits (`eBay/NuRaft#695`)
Once we added multi-object logical snapshots (`--mode snapshot-chaos`) and intercepted `VirtualDiskStateMgr::system_exit()` via a non-`std::exception` unwind into a first-class `NuRaftFatalExit` invariant, **Seed 2** immediately crashed Leader `n2` at `3065.80 ms` (`0x172ac283ea1e68d9`), and DetLoom's `ddmin` shrank the fault schedule from **13 -> 4 events** in 14 trials.

Tracing the minimized trace into unmodified NuRaft revealed two linked bugs triggered when leadership transfers mid-snapshot while a follower still holds uncommitted tail logs from an earlier isolated term:
1. **`N8_peer_last_log_idx_too_large` (`src/handle_append_entries.cxx:498`)**: Introduced by PR #657 (`18aa1fb2`), handling `RECEIVING_SNAPSHOT` executes `p->set_next_log_idx(resp.get_next_idx())` with **no upper-bound clamp** to the leader's `precommit_index_ + 1`. On the very next `create_append_entries_req()`, `last_log_idx >= cur_nxt_idx` aborts the leader via `_sys_exit(-1)`.
2. **`N16_snapshot_for_peer_not_found` (`src/handle_snapshot_sync.cxx:121`)**: Even when `follower.next_slot() <= leader.cur_nxt_idx` (bypassing `N8`), if `last_log_idx > leader.last_snapshot->get_last_log_idx()`, `create_sync_snapshot_req()` aborts the leader with `_sys_exit(-1)`.

#### Closing the Credibility Gap: Three Independent Verification Layers
To ensure zero doubt about simulator fidelity, we reproduced both `N8` and `N16` across three progressively more production-realistic environments:

| Layer | Transport & Runtime | DetLoom Involved? | Observed Result on Unmodified `063bb93e` |
| --- | --- | --- | --- |
| **1. Discovery & Shrinking** | DetLoom single-threaded scheduler + `VirtualDisk` | Yes (`--mode snapshot-chaos`) | Seed 2 hits `N8` @ `3065.80 ms` (`0x172ac283ea1e68d9`); `ddmin` shrinks `13 -> 4` events |
| **2. Native Unit Repro** | NuRaft's own `FakeNetwork` + `inmem_log_store` + `TestSm` ([`native_pr657_repro.cxx`](../showcase/nuraft/native_pr657_repro.cxx)) | **No (0 DetLoom headers)** | Both `n8` and `n16` abort Leader `S3`; local 2-file candidate patch passes both |
| **3. Real Asio TCP** | 3 `nuraft::raft_launcher` nodes over real `127.0.0.1:21101..21103` TCP sockets + `asio_service` + real OS threads ([`native_pr657_asio_repro.cxx`](../showcase/nuraft/native_pr657_asio_repro.cxx)) | **No (0 DetLoom, 0 FakeNetwork)** | `n8` aborts `S3` with `exit_code=-8` (`Peer's lastLogIndex is too large 17 v.s. 14`); `n16` aborts `S3` with `exit_code=-16` |

**Upstream follow-up and fix verification (2026-12-27/28):** A community contributor (`budspencersp`, not a maintainer) independently confirmed both exits on pinned `063bb93e` in [`eBay/NuRaft#695`](https://github.com/eBay/NuRaft/issues/695#issuecomment-8132664832) and posted an alternative fix that clamps the peer's `next_log_idx` at the use site in `create_append_entries_req` (the leader's log end, or the leader's last snapshot end + 1 while the peer waits for a snapshot). DetLoom independently applied that proposal to a scratch copy and PR branch of `063bb93e`: both native `n8`/`n16` cases survive (`[SURVIVED]`, exit 0), the real Asio TCP harness (fresh ASan+UBSan compile) flips from baseline fatal `-8`/`-16` to patched exit 0 with no sanitizer reports, Windows DST covers the full baseline/patched matrix (Seed 2; 25/25 seeds; 50/50 seeds at `--max-append-size 100`; controls unchanged), Linux ASan+UBSan retained logs match baseline Seed 2, patched Seed 2/25/50, and patched `chaos` Seed 10, and upstream NuRaft's own Linux `ctest` 11/11 (Release and ASan+UBSan, no-Asio) plus all 17 binaries of an Asio-enabled Debug ASan `./runtests.sh` pass with a new regression test (baseline 0/2, patched 2/2). Unrelated Windows controls (`chaos` Seed 10 `RaftStateMachineSafety`, fingerprint `0x2c1cd5137c909e7d`; `membership-chaos` 25/25) are unchanged. Upstream PR [`eBay/NuRaft#699`](https://github.com/eBay/NuRaft/pull/699) was opened 2026-12-28 (2 commits, 4 files, +217/-0) and is **not merged** (NuRaft `master` HEAD is still `063bb93e`, no maintainer endorsement). Full evidence, residual audit paths, and non-coverage items are in [`UPSTREAM_695_FIX_VERIFICATION.md`](UPSTREAM_695_FIX_VERIFICATION.md); the patch remains archived as a non-build provenance file at [`showcase/nuraft/patches/upstream-695-community-alt.patch`](../showcase/nuraft/patches/upstream-695-community-alt.patch).

### Finding 2: Jepsen-Style Linearizability & Stale-Read Proof
Wiring DetLoom's Wing-Gong / Porcupine `LinearizabilityChecker` directly into three concurrent client coroutines against unmodified `eBay/NuRaft` (`max_append_size = 100`):
- **Quorum-replicated `Put`/`Get`/`CAS`** (`--mode linearizability --seeds 100 --threads 4`): **100/100 seeds passed** (**9,258** concurrent ops: 3,246 `Put`, 3,961 quorum `Get`, 2,051 atomic `CAS`), zero violations.
- **Unsafe local `is_leader()` read** (`--mode stale-read`): Caught on Seed 7 (`0xfb51b651cd1e6aff [REPLAY MATCH]`), shrunk by `ddmin` from **10 -> 1 single partition** (`220.00ms partition_group {n3,n5} | {n1,n2,n4}`) in 16 trials.
- **Chaos Seed 10, Leadership Transfer (`#553`), & Dynamic Membership**: Also deterministically reproduces a `RaftStateMachineSafety` divergence at `log_idx=217` (`0x2c1cd5137c909e7d`, related to [ClickHouse #134150](https://github.com/ClickHouse/ClickHouse/issues/134150)), reproduces open [`eBay/NuRaft#553`](https://github.com/eBay/NuRaft/issues/553) via `--mode transfer-chaos` escalating to a **silent split-brain commit at default `max_append_size=100`** (Seed 41, `0xd899bf2ed8476882`, `ddmin 12 -> 2`), and passes **180/180** voter-only `add_srv`/`remove_srv` dynamic membership chaos seeds.

---

## 3. Case Study 2 — `google/leveldb 1.23`: Catching Our Own `VirtualDisk` Bug + `GetSnapshot()` MVCC

Bridging unmodified [`google/leveldb 1.23`](https://github.com/google/leveldb/tree/99b3c03b3284f5886f9ef9a4ef703d57373e61be) via a ~235 LOC `leveldb::EnvWrapper` (`DiskEnv`) immediately paid an unexpected dividend: **it found a real bug in DetLoom's own `VirtualDisk`**.

Under `--mode missing-dir-sync` with `torn_write_rate = 1.0`, LevelDB failed on reopen with `CURRENT file does not end with newline`. Why? `VirtualDisk::rename_file_sync()` marked the renamed target (`CURRENT`) as `full_rewrite = true`, allowing `on_host_crash()` to **tear an already-`fsync`ed temporary file**! Fixing `VirtualDisk` to track `atomic_rename` + paired `rename_source` made durable-source renames settle indivisibly on crash (either both `new_path` and `old_path` persist or both roll back), while subsequent writes clear `atomic_rename`.

Verified results on unmodified LevelDB 1.23 (no upstream LevelDB defects observed):
- **200-seed randomized crash fuzz** (`--mode fuzz --seeds 200 --ops 60`): **200/200 passed** — 2,268 crashes, 1,222 compactions, 486 intermediate `op_seq` cuts, 562 torn WALs, 543 unsynced rollbacks.
- **100-seed `GetSnapshot()` MVCC + `CompactRange`** (`--mode snapshot-mvcc --seeds 100 --ops 45`): **100/100 passed** — 530 overlapping `GetSnapshot()` pins, 1,575 `verify_checksums=true` isolation checks across 516 compactions and 545 crashes.
- **Negative controls**: `missing-wal-sync` (`ddmin` 25 -> 2 ops) and `missing-dir-sync` (`ddmin` 25 -> 1 op).

---

## 4. Case Study 3 — `SQLite 3.49.1` VFS: Nested Double-Crash, `ENOSPC`, and 3-Connection WAL MVCC

Bridging the unmodified SHA-256-verified SQLite 3.49.1 amalgamation (`SQLITE_THREADSAFE=0`) via a ~500 LOC single-threaded `sqlite3_vfs` v2 (`DetLoomSqliteVfs`) surfaced two textbook real-world lessons on Day 1:

1. **`PRAGMA synchronous = FULL` vs `EXTRA` durability (`sqlite3.c:59430`)**: Under `FULL`, SQLite intentionally passes `syncDir = 0` to `xDelete(zJournal, pPager->extraSync)`. `VirtualDisk` immediately rolled back the unsynced journal unlink on power loss, resurrecting the hot journal and rolling back a `COMMIT`ted transaction. Even in `WAL` mode, running `PRAGMA journal_mode = WAL` *before* `PRAGMA synchronous = EXTRA` leaves the initial `DELETE -> WAL` header-switch journal unlink unsynced (`ddmin` shrank 33 ops -> 1 `crash_live` in 6 trials). Setting `PRAGMA synchronous = EXTRA` first guarantees strict post-`COMMIT` durability in both modes.
2. **Process-global PRNG trap**: SQLite's `sqlite3_randomness()` seeds from the **default** VFS (`sqlite3_vfs_find(0)`) once per process. Registering `DetLoomSqliteVfs` as default and calling `sqlite3_randomness(0, 0)` before each run unlocked 100% single-threaded bit-exact `[REPLAY MATCH]`.

3. **Real Upstream SQLite Bug Caught by `--mode pragma-chaos` (Unmodified 3.49.1 & Latest 3.55.0 `2026-12-07 c63252be`, Zero DetLoom)**:
   - Adding runtime `DELETE`/`WAL`/`TRUNCATE`/`PERSIST` journal-mode switching + `auto_vacuum=FULL` + nested `SAVEPOINT`s immediately failed on Seed 5 with `PRAGMA wal_checkpoint(TRUNCATE) -> SQLITE_LOCKED (rc=6)` on a single connection with `autocommit=1`.
   - Root cause in unmodified `sqlite3.c` (3.55.0): `OP_Checkpoint` runs with `p->readOnly = 0` (`db->nVdbeWrite == 1`). When `main` has just entered WAL mode (`pPager->pWal == 0`), `sqlite3PagerCheckpoint()` (`sqlite3.c:67920`) executes recursive `sqlite3_exec(db, "PRAGMA table_list", 0, 0, 0)`. When `PRAGMA table_list` (`p->readOnly == 1`) halts in `sqlite3VdbeHalt()`, the commit block guard `!sqlite3VtabInSync(db) && db->autoCommit && db->nVdbeWrite == (p->readOnly == 0)` (`sqlite3.c:92439-92441`) evaluates to `1 == 0` (`false`), skipping `vdbeCommit()` and leaving `TRANS_READ` open (notably on attached/temp B-trees). That causes (a) `SQLITE_LOCKED` when `sqlite3Checkpoint()` (`sqlite3.c:195303-195305`) reaches an instantiated temp/`ATTACH`ed B-tree (`sqlite3BtreeCheckpoint()` at `:85578`) across all checkpoint modes (`PASSIVE`/`FULL`/`RESTART`/`TRUNCATE`/`NOOP`) in 3 lines of SQL (`ATTACH ':memory:' AS a; PRAGMA journal_mode=WAL; PRAGMA wal_checkpoint(PASSIVE);`), and (b) single-DB `PRAGMA main.wal_checkpoint(TRUNCATE)` self-blocking (`busy=1`) when another idle connection has written a WAL frame — while `sqlite3_wal_checkpoint_v2()` succeeds. Reproduced standalone with zero DetLoom in [`showcase/sqlite/native_wal_checkpoint_repro.cpp`](../showcase/sqlite/native_wal_checkpoint_repro.cpp), and with the official 3.55.0 Windows CLI across all five modes.

Verified results on unmodified SQLite 3.49.1 (zero durability/data-corruption violations under `PRAGMA synchronous = EXTRA`):
- **200-seed `DELETE` + `WAL` fuzz** (`--mode fuzz --journal both --seeds 200 --ops 45`): **200/200 passed** — 4,891 txns, 4,118 crashes, 1,364 mid-`COMMIT` cuts, **230 nested double crashes during hot-journal/WAL recovery**, **881 transient `ENOSPC` (`SQLITE_FULL`) aborts**, 1,449 torn writes.
- **100-seed 3-connection concurrent WAL MVCC** (`--mode wal-mvcc --seeds 100 --ops 45`): **100/100 passed** using per-handle `xLock`/`xShmLock` (`SQLITE_BUSY`) contention — 1,532 writer commits, 689 overlapping MVCC snapshots, 1,545 isolation checks across `PASSIVE`/`TRUNCATE` checkpoints, and 705 power losses while readers held active WAL read-marks.
- **100-seed `pragma-chaos`** (`--mode pragma-chaos --seeds 100 --ops 45`): **100/100 passed** — 2,545 txns, 1,966 crashes, 796 mid-commit cuts, 179 double crashes, 464 `ENOSPC` aborts, 601 runtime journal-mode switches, 704 nested `SAVEPOINT` txns, 627 torn writes.
- **Negative controls**: `missing-sync` catches `database disk image is malformed (rc=11)` in `DELETE` mode (`ddmin` 25 -> 2 ops) and lost schema in `WAL` mode (`ddmin` 25 -> 1 op).

---

## 5. Five Practical Lessons for Any C++ DST Adoption

1. **Hunt wall-clock timers and process-global PRNGs first** (`gettimeofday`, `steady_clock`, `sqlite3_randomness`, `reconn_backoff_`). Verify bit-exactness with `sim1.trace().fingerprint() == sim2.trace().fingerprint()` and `tools/trace_diff.py`.
2. **Never iterate pointer-keyed maps for scheduling**, and scope cross-OS fingerprint pins to matching C++ STLs whenever an unmodified library iterates `std::unordered_map` internally.
3. **Separate verdict classes strictly**: distinguish `[INVARIANT VIOLATION IN SIMULATION]`, `[INJECTED FAULT]`, `AdapterError`, and `INCONCLUSIVE` (exit non-zero even under `--expect-bug` if zero coverage occurred).
4. **Run ASan + UBSan + LSan on every showcase in CI**: deserialization bounds bugs and post-crash resource leaks surface fastest under sanitizers (`dead_process` teardown guards prevent phantom post-crash disk writes during leak-free cleanup).
5. **Close the loop outside the simulator**: when DST discovers an upstream bug, shrink it with `ddmin`, isolate the minimal state transition, and verify it on the target's native network/storage stack before filing upstream.
