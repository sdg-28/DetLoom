# DetLoom

[![DetLoom CI](https://github.com/sdg-28/DetLoom/actions/workflows/ci.yml/badge.svg)](https://github.com/sdg-28/DetLoom/actions/workflows/ci.yml)

**Deterministic Simulation Testing (DST) for existing C++ distributed systems and storage engines — zero external dependencies, single-threaded deterministic replay across Linux, Windows, and macOS.**

> **Design focus:** Many DST frameworks require rewriting the system under test around framework-specific coroutines and only ship synthetic demos. DetLoom provides both C++20 coroutine and synchronous/callback integration seams so existing C/C++ codebases can run deterministically under network partitions, host pauses, and crash-consistent storage faults.

> **What's new in v1.2.0 (2026-12-28):** deterministic code-internal **Failpoint / Buggify** registry (`detloom/failpoint.hpp`), **`FaultSchedule` JSON persistence** for portable regression artifacts, and independent verification of a community-proposed fix for [`eBay/NuRaft#695`](https://github.com/eBay/NuRaft/issues/695) (both native `N8`/`N16` repros and DST `snapshot-chaos` campaigns; not merged upstream). **Follow-up (2026-12-28):** upstream PR [`eBay/NuRaft#699`](https://github.com/eBay/NuRaft/pull/699) opened with the community clamp patch (authored by `budspencersp`) and a deterministic regression test; verification extended to Linux GCC 13.3, no-Asio `ctest` 11/11 under ASan+UBSan, Asio-enabled `runtests.sh` 17 binaries under ASan-only, and real Asio TCP under ASan+UBSan. **Post-v1.2.0 update (2026-12-28):** the unmodified NuRaft showcase adapter is wired to the failpoint API at its RPC delivery seam (`--failpoint nuraft.rpc.deliver`, default-off; deterministic replay `0xa8144756373f08e5`), with evaluated-inactive fingerprint-identity coverage added to `tests/test_failpoint.cpp`. **Second v1.3.0 slice (2026-12-28):** the unmodified SQLite VFS `xSync` seam now evaluates `DETLOOM_FAILPOINT("sqlite.vfs.sync")` and returns `SQLITE_IOERR_FSYNC`; `sqlite_crash_fuzz --mode sync-failpoint --failpoint sqlite.vfs.sync:1.0:1` exercises rollback, crash recovery and retry with `[REPLAY MATCH]` (DELETE `0x901b2d259edd854e`; WAL `0xd11e4acb6fa2be32`), while default-off traces remain unchanged (`0x952076ce676cc448`). `failpoint_cli.hpp` now parses probabilities locale-independently, and NuRaft replay enforces `expect_sometimes` coverage on unknown points. **Third v1.3.0 slice (2026-12-29):** core adds RAII `FailpointThreadBinding` / `Sim::bind_failpoints_to_current_thread()` so SUT-owned auxiliary OS threads can safely evaluate failpoints (mutex-synchronized `BindingState` + atomic `alive`), and the unmodified LevelDB showcase binds `DiskEnv`'s background worker to Sim to evaluate `DETLOOM_FAILPOINT("leveldb.compaction.write")` on `.ldb` compaction writes; `leveldb_crash_fuzz --mode compaction-failpoint --failpoint leveldb.compaction.write:1.0:1` verifies sticky `bg_error_` → write-probe `IOError` → crash image recovery → capped retry success with `[REPLAY MATCH]` (`0xf9109c6bab237596`; default-off `0xdf4d27a5e25d8c9d`, unlimited `INCONCLUSIVE`). See [`docs/RELEASE_NOTES_v1.2.0.md`](docs/RELEASE_NOTES_v1.2.0.md), [`docs/UPSTREAM_695_FIX_VERIFICATION.md`](docs/UPSTREAM_695_FIX_VERIFICATION.md), and [`CHANGELOG.md`](CHANGELOG.md).

## Verified Real-World C/C++ Integrations (Zero Upstream Patches)

| Target System | Domain | Adapter Seam | Verified Result (CI-Gated: Linux GCC, ASan+UBSan, Windows MSVC `/W4 /WX`) | Case Study |
| --- | --- | --- | --- | --- |
| [`eBay/NuRaft`](https://github.com/eBay/NuRaft) (`063bb93e`) | Distributed Raft consensus | `global_mgr` + timers + UDP RPC + `VirtualDisk` log/snapshot store + `LinearizabilityChecker` | Reproduces `RaftStateMachineSafety` conflict (Seed 10, `ddmin 23 -> 18`, related to [ClickHouse #134150](https://github.com/ClickHouse/ClickHouse/issues/134150)); uncovered PR #657 `RECEIVING_SNAPSHOT` fatal exit (`N8`/`N16`, verified in zero-DetLoom `FakeNetwork` **and real `127.0.0.1` Asio TCP sockets**, reported in [`eBay/NuRaft#695`](https://github.com/eBay/NuRaft/issues/695); a community contributor independently confirmed both exits and proposed an alternative use-site clamp patch (2026-12-27), which DetLoom independently verified on our native repros, real Asio TCP, Linux ASan+UBSan (no-Asio CTest + Asio TCP repro), NuRaft's own CTest/runtests suite (Asio-enabled runtests ASan-only), and DST campaigns; upstream PR [`eBay/NuRaft#699`](https://github.com/eBay/NuRaft/pull/699) is open, not merged upstream); `--mode transfer-chaos` proves open [`eBay/NuRaft#553`](https://github.com/eBay/NuRaft/issues/553) escalates to silent split-brain commit (`ddmin 12 -> 2`, default `max_append_size=100`); 100/100 Jepsen-style linearizability seeds passing (9,258 concurrent ops) + `stale-read` shrunk `10 -> 1`; 180/180 dynamic membership-chaos seeds passing. | [`CASE_STUDY_NURAFT.md`](docs/CASE_STUDY_NURAFT.md) |
| [`google/leveldb 1.23`](https://github.com/google/leveldb) (`99b3c03b`) | LSM-Tree storage engine | `leveldb::EnvWrapper` (`DiskEnv`) over `VirtualDisk` | 200/200 crash-fuzz seeds (2,268 crashes, 1,222 compactions, 486 `op_seq` cuts, 562 torn WALs) + 100/100 `GetSnapshot()` MVCC + `CompactRange` seeds (530 snapshots, 1,575 isolation checks, 545 crashes); surfaced & fixed a `VirtualDisk` POSIX atomic-rename crash bug; `missing-wal-sync` & `missing-dir-sync` `ddmin` controls. | [`CASE_STUDY_LEVELDB.md`](docs/CASE_STUDY_LEVELDB.md) |
| [`SQLite 3.49.1`](https://www.sqlite.org/2025/sqlite-amalgamation-3490100.zip) (SHA-256 verified) | B-Tree relational SQL (`DELETE`, `WAL`, 3-conn MVCC, `pragma-chaos`) | Single-threaded `sqlite3_vfs` v2 + `UNIXFILE_DIRSYNC` + per-handle WAL SHM locks over `VirtualDisk` | 200/200 single-conn seeds (4,891 txns, 4,118 crashes, 230 nested double crashes, 881 `ENOSPC` aborts) + 100/100 3-conn WAL MVCC seeds + 100/100 `pragma-chaos` seeds (601 runtime journal switches, 704 `SAVEPOINT`s); **uncovered an unfixed upstream SQLite `OP_Checkpoint` + `PRAGMA table_list` transaction-leak bug** (`SQLITE_LOCKED` & single-DB self-block `busy=1`), reproduced standalone with zero DetLoom on both **SQLite 3.49.1 and latest SQLite 3.55.0 (`2026-12-07 c63252be`)** ([`native_wal_checkpoint_repro.cpp`](showcase/sqlite/native_wal_checkpoint_repro.cpp)). | [`CASE_STUDY_SQLITE.md`](docs/CASE_STUDY_SQLITE.md) |

---

## Real-World Integration Case: Unmodified `eBay/NuRaft` Consensus Core

[`showcase/nuraft/`](showcase/nuraft/) integrates the unmodified consensus core of [`eBay/NuRaft`](https://github.com/eBay/NuRaft) pinned to full commit `063bb93e5d56200e75209c7651de39e44bfc2694` (fetched verbatim by CMake `FetchContent` with zero source patches) via a self-contained deterministic adapter (~1,600 LOC in `nuraft_detloom_adapter.hpp` plus a ~1,100 LOC CLI runner).

Under shifting quorum partitions (`FaultAction::PartitionGroup`), host pauses, and crashes on a 5-node cluster (`max_append_size=1`), the harness deterministically observes and replays a `RaftStateMachineSafety` invariant conflict on **Seed 10** and shrinks the fault schedule with `ddmin`:

```text
=== DetLoom Real-World DST Showcase: Unmodified eBay/NuRaft ===
  Mode: chaos | Nodes: 5 | max_append_size: 1 | Seeds: 1..25 | Threads: 2
  Completed 10 seeds: 9 passed, 1 failed

[INVARIANT VIOLATION IN SIMULATION]
  Failing seed : 10
  Failed at    : 7743.38 ms (virtual time)
  Fingerprint  : 0x2c1cd5137c909e7d
  Violation    : RaftStateMachineSafety: State Machine Safety violated at log_idx=217:
                 node n1 committed 'k1=v257_n1_t4' (term 4 @ 6584.98ms),
                 but node n5 committed 'k1=v269_n5_t5' (term 5 @ 7743.38ms)
  Replay check : 0x2c1cd5137c909e7d [REPLAY MATCH]

[SHRINKING FAULT SCHEDULE WITH ddmin...]
  Reduced faults: 23 -> 18 events (186 ddmin trials)
  Minimal violation @ 7852.67ms: RaftStateMachineSafety: State Machine Safety violated at log_idx=217:
    node n1 committed 'k1=v257_n1_t4' (term 4 @ 6584.98ms),
    but node n5 committed 'k1=v269_n5_t5' (term 5 @ 7852.67ms)
```

```mermaid
sequenceDiagram
    participant n1 as Node n1
    participant peers as Nodes n2,n3,n4
    participant n5 as Node n5
    Note over n1,n5: Unmodified eBay/NuRaft core @ 063bb93e... (DetLoom simulation, Seed 10)
    n1->>peers: Term 4: appends log_idx=217 (k1=v257_n1_t4)
    n5->>n5: Term 5: appends conflicting log_idx=217 (k1=v269_n5_t5)
    n1->>peers: Commits log_idx=217 (k1=v257_n1_t4 @ 6584.98ms)
    n5->>peers: Later commits log_idx=217 (k1=v269_n5_t5 @ 7743.38ms)
    Note over n1,n5: RaftStateMachineSafety violation detected & replayed (0x2c1cd5137c909e7d)
```

> **Scope & Modeling Note:** This showcase verifies deterministic reproduction inside DetLoom's simulation model using the unmodified NuRaft consensus core (`063bb93e5d56200e75209c7651de39e44bfc2694`). The adapter models RPC over DetLoom's simulated UDP transport (65ms timeout, packet reordering/drops), sets `max_append_size=1`, and uses virtual timers and `VirtualDisk`. It does **not** claim equivalence to every production Asio/TCP NuRaft deployment, nor independent third-party confirmation of an upstream CVE. See [`docs/CASE_STUDY_NURAFT.md`](docs/CASE_STUDY_NURAFT.md) for full details, verdict classification (`[INVARIANT VIOLATION IN SIMULATION]` vs `[INJECTED DURABILITY FAULT]` vs `AdapterError` vs `INCONCLUSIVE`), and modeling assumptions.

### Run the NuRaft Showcase

```bash
cmake -S . -B build-nuraft -DCMAKE_BUILD_TYPE=Release -DDETLOOM_BUILD_NURAFT_SHOWCASE=ON
cmake --build build-nuraft --target nuraft_dst_showcase --parallel

# Run simulation chaos + ddmin shrinking + JSONL trace export
./build-nuraft/showcase/nuraft/nuraft_dst_showcase --mode chaos --seeds 25 --threads 2 --trace-out nuraft_bug.jsonl
python3 tools/render_trace.py nuraft_bug.jsonl -o nuraft_bug.html

# Run snapshot-sync chaos (reproduces upstream PR #657 N8 Leader fatal exit on Seed 2, ddmin 13 -> 4 events; reported in eBay/NuRaft#695)
./build-nuraft/showcase/nuraft/nuraft_dst_showcase --mode snapshot-chaos --seed 2 --seeds 1 --expect-bug --trace-out nuraft_n8.jsonl

# Independent zero-DetLoom verification against eBay/NuRaft's own FakeNetwork AND real 127.0.0.1 Asio TCP sockets (N8 & N16):
# baseline reproduces -8/-16; the community clamp patch makes both survive (upstream PR: https://github.com/eBay/NuRaft/pull/699)
# see showcase/nuraft/native_pr657_repro.cxx, showcase/nuraft/native_pr657_asio_repro.cxx, eBay/NuRaft#695, and docs/CASE_STUDY_NURAFT.md

# Run Jepsen-style LinearizabilityChecker on unmodified eBay/NuRaft (Put + quorum Get + atomic CAS, 100/100 seeds pass)
./build-nuraft/showcase/nuraft/nuraft_dst_showcase --mode linearizability --seeds 100 --threads 4

# Prove unsafe local is_leader() reads violate linearizability (catches stale read & shrinks 10 -> 1 single partition)
./build-nuraft/showcase/nuraft/nuraft_dst_showcase --mode stale-read --seeds 20 --expect-bug

# Run injected missing-fsync durability fault scenario (Seed 4, 0xa671b8e8f63e15e5)
./build-nuraft/showcase/nuraft/nuraft_dst_showcase --mode missing-fsync --seed 4 --seeds 1 --no-shrink

# Inject one deterministic code-internal failpoint at the RPC delivery seam (default prob=1, max_fires=1;
# replay remains bit-exact, fingerprint 0xa8144756373f08e5, and reports Failpoints fired: nuraft.rpc.deliver=1)
./build-nuraft/showcase/nuraft/nuraft_dst_showcase --mode replay --seed 10 --nodes 3 --duration-ms 2000 --failpoint nuraft.rpc.deliver:1.0:1
```

---

## LevelDB Crash Consistency & Automated Fuzzing

The optional [LevelDB harness](showcase/leveldb/) runs unmodified [Google LevelDB 1.23](https://github.com/google/leveldb/tree/99b3c03b3284f5886f9ef9a4ef703d57373e61be) on DetLoom's `VirtualDisk` via a ~235 LOC `EnvWrapper` adapter (`disk_env.hpp`). The core library remains dependency-free. Enable and test with:

```bash
cmake -S . -B build-leveldb -DCMAKE_BUILD_TYPE=Release -DDETLOOM_BUILD_LEVELDB_SHOWCASE=ON
cmake --build build-leveldb --config Release --target leveldb_recovery leveldb_crash_fuzz --parallel
ctest --test-dir build-leveldb -C Release -R '^detloom_leveldb_' --output-on-failure
```

For an offline build, add `-DDETLOOM_LEVELDB_SOURCE_DIR=/absolute/path/to/leveldb` (or `-DFETCHCONTENT_SOURCE_DIR_LEVELDB=...`) pointing to the pinned checkout above.

- **Targeted recovery harness (`leveldb_recovery`)**: tears unsynced WAL tails across 8 seeds (two crash/reopen cycles each), checks an injected missing-WAL-sync negative control, and verifies 15 crash snapshots across `CompactRange`, SSTable writes, `MANIFEST` updates, and `CURRENT` replacement (recovering all 24 acknowledged batches).
- **Automated crash-consistency fuzzer (`leveldb_crash_fuzz`)**: generates randomized sequences of `Put`, `Delete`, multi-key `WriteBatch` transactions, `CompactRange`, live crashes, and `op_seq`-level compaction/metadata cuts; verifies full-DB iterator recovery against an independent prefix-atomic reference oracle; supports deterministic `[REPLAY MATCH]`, Zeller `ddmin` workload shrinking, and JSONL trace export (`tools/render_trace.py`).
  - **200-seed randomized campaign** (`--mode fuzz --seeds 200 --ops 60`): **200/200 passed**, covering 2,268 simulated power-loss crashes, 1,222 compactions, 486 intermediate `op_seq` cuts, 562 torn WALs, and 543 unsynced-write rollbacks — zero false positives and no upstream defects observed under the durable-metadata model.
  - **100-seed `GetSnapshot()` MVCC + `CompactRange` campaign** (`--mode snapshot-mvcc --seeds 100 --ops 45`): **100/100 passed**, verifying 530 overlapping `GetSnapshot()` pins and 1,575 `verify_checksums=true` MVCC isolation checks across 516 compactions and 545 crashes.
  - **Injected fault negative controls**: `--mode missing-wal-sync` (`ddmin` shrinks 25 -> 2 ops in 27 trials, exports JSONL) and `--mode missing-dir-sync` (atomic POSIX rename rollback of `CURRENT` when directory metadata fsync is omitted; shrinks 25 -> 1 op).
  - **Background compaction failpoint (`--mode compaction-failpoint`)**: `DiskEnv` binds its SUT-owned worker thread with `FailpointThreadBinding`; `.ldb` worker appends evaluate `DETLOOM_FAILPOINT("leveldb.compaction.write")` and return `Status::IOError` when armed. `--failpoint leveldb.compaction.write:1.0:1` (default `prob=1, max_fires=1`; only valid with this mode) proves sticky `bg_error_` (write probe rejected with `IOError`), crash-image recovery of the synced baseline `k0`, capped retry compaction success on a fresh `DiskEnv`, and exact final KV (`k0,k1`): seed 1 → `Failpoint aborts: 1 | Retry successes: 1 | Compactions: 2 | Crashes: 1`, `[REPLAY MATCH]`, `0xf9109c6bab237596`; default-off `0xdf4d27a5e25d8c9d`; unlimited (`1.0:0`) `INCONCLUSIVE` with 2 fires; unknown name `INCONCLUSIVE` with 0 fires. Existing LevelDB modes/output/fingerprints are unchanged.

**Scope.** Foreground DB operations run serially while `Env::Schedule()` callbacks run on a dedicated FIFO worker thread with serialized `VirtualDisk` I/O and worker draining between workload steps and compaction snapshots. OS thread scheduling and lock contention are outside this harness, and `DiskEnv` models a single directory without simulating physical power loss inside a POSIX rename. See [`docs/CASE_STUDY_LEVELDB.md`](docs/CASE_STUDY_LEVELDB.md) for the full architecture, modeling boundaries, and `VirtualDisk` POSIX rename findings.

---

## SQLite 3 VFS Crash Consistency (`DELETE` & `WAL` Modes)

The optional [SQLite 3 showcase](showcase/sqlite/) runs the unmodified [SQLite 3.49.1 amalgamation](https://www.sqlite.org/2025/sqlite-amalgamation-3490100.zip) (SHA-256 verified verbatim by CMake `FetchContent`) over `detloom::VirtualDisk` via a ~500 LOC single-threaded `sqlite3_vfs` (`sqlite_vfs.hpp`). Enable and test with:

```bash
cmake -S . -B build-sqlite -DCMAKE_BUILD_TYPE=Release -DDETLOOM_BUILD_SQLITE_SHOWCASE=ON
cmake --build build-sqlite --config Release --target sqlite_crash_fuzz --parallel
ctest --test-dir build-sqlite -C Release -R '^detloom_sqlite_' --output-on-failure
```

For an offline build, add `-DDETLOOM_SQLITE_SOURCE_DIR=/absolute/path/to/sqlite-amalgamation-3490100`.

- **Single-threaded bit-exact replay (`[REPLAY MATCH]`)**: Exercises page-level `pwrite_sync`/`pread_sync`/`ftruncate_sync`/`fsync_sync`/`remove_file_sync`, volatile WAL `-shm` index reconstruction on power loss, `VACUUM`, `PRAGMA wal_checkpoint(TRUNCATE)`, mid-`COMMIT` `op_seq` crash cuts, **nested crash-during-recovery** (double power loss), and transient **`ENOSPC` (`SQLITE_FULL`)** rollback atomicity across both `DELETE` rollback journal and `WAL` modes (`PRAGMA integrity_check == "ok"` + exact ACID oracle).
- **200-seed randomized campaign** (`--mode fuzz --journal both --seeds 200 --ops 45`): **200/200 passed** (100 `DELETE` + 100 `WAL`), covering 4,891 committed transactions, 4,118 simulated crashes, 1,364 mid-`COMMIT` cuts, 230 nested double crashes during recovery, 881 `ENOSPC` (`SQLITE_FULL`) transaction aborts, and 1,449 torn writes in ~4 seconds — zero durability/ACID violations under `PRAGMA synchronous = EXTRA`.
- **3-connection concurrent WAL MVCC campaign** (`--mode wal-mvcc --seeds 100 --ops 45`): **100/100 passed** with per-handle `xLock`/`xShmLock` contention semantics, exercising 1,532 writer commits, 689 overlapping WAL MVCC snapshots across 2 concurrent readers, 1,545 snapshot-isolation checks across `PASSIVE`/`TRUNCATE` checkpoints, and 705 simulated power losses while readers held active WAL read-marks.
- **`pragma-chaos` campaign + upstream SQLite bug discovery** (`--mode pragma-chaos --seeds 100 --ops 45`): **100/100 passed** across `auto_vacuum=FULL`, 704 nested `SAVEPOINT` txns, 601 runtime `DELETE`/`WAL`/`TRUNCATE`/`PERSIST` journal-mode switches, and 179 double crashes. During `pragma-chaos` development, DetLoom caught an unfixed upstream SQLite `OP_Checkpoint` + `PRAGMA table_list` transaction-leak bug (`SQLITE_LOCKED` & single-DB self-block `busy=1`), reproduced with **zero DetLoom** on both SQLite 3.49.1 and latest SQLite 3.55.0 (`2026-12-07 c63252be`) in [`showcase/sqlite/native_wal_checkpoint_repro.cpp`](showcase/sqlite/native_wal_checkpoint_repro.cpp).
- **Injected fault negative controls**: `--mode missing-sync` detects `database disk image is malformed (rc=11)` in `DELETE` mode (`ddmin` shrinks 25 -> 2 ops, 6 trials) and lost schema in `WAL` mode (`ddmin` shrinks 25 -> 1 op, 6 trials), exporting JSONL traces compatible with `tools/render_trace.py`.
- **Code-internal VFS sync failpoint** (`--mode sync-failpoint --failpoint sqlite.vfs.sync:1.0:1`): `xSync` returns `SQLITE_IOERR_FSYNC` once, the transaction aborts and is explicitly rolled back if needed, the image is crash-recovered with `PRAGMA integrity_check == "ok"` and pre/post ACID atomicity, and an idempotent retry succeeds on a fresh VFS. DELETE seed 1 (`Failpoint aborts: 1 | Retry successes: 1 | Crashes: 1`, `[REPLAY MATCH]`, `0x901b2d259edd854e`) and WAL seed 2 (`[REPLAY MATCH]`, `0xd11e4acb6fa2be32`) both pass; default-off baseline `0x952076ce676cc448` is identical to `prob=0` and zero-fire traces. Unknown point names, `prob=0`, malformed specs and mode mismatch are covered by `check_cli.cmake`.

See [`docs/CASE_STUDY_SQLITE.md`](docs/CASE_STUDY_SQLITE.md) for full details, including `PRAGMA synchronous = FULL` vs `EXTRA` (`sqlite3.c:59430`), `UNIXFILE_DIRSYNC`, and the standalone SQLite `OP_Checkpoint` + `PRAGMA table_list` bug analysis.

## Adopt in Existing C++ Projects (No Coroutine Rewrite Required)

Existing C++ systems (`NuRaft`, `LevelDB`, `RocksDB`, `SQLite` VFS) typically expose callback or synchronous virtual interfaces rather than C++20 coroutines. DetLoom supports bridging them directly:

- **Timers & Background Workers** → `Scheduler::schedule_host_after(host, delay, cb)` + `cancel_event(id)` (honors `pause_host`/`resume_host` gray failures and `crash`/`restart`).
- **Synchronous Storage Interfaces** (`log_store`, `Env`, `VFS`) → liveness-guarded `HostDisk::write_file_sync` / `pwrite_sync` / `append_sync` / `fsync_sync` / `rename_file_sync` / `read_file_sync` backed by DetLoom's crash-consistent `VirtualDisk` (page cache, crash rollback, torn writes, `crash_reorder_rate`).
- **Network & RPC** → `UdpSocket` / `TcpStream` / `rpc::send_rpc` with partitions, one-way cuts, heavy-tail `LatencyDistribution`, reordering, and automatic SVG trace arrows.
- **Quorum Chaos & Shrinking** → `FaultAction::PartitionGroup` + `shrink_fault_schedule` / generic `detloom::ddmin_shrink<T>` shrinks multi-node fault schedules or custom workloads down to minimal 1-minimal reproducers; `FaultSchedule::to_json` / `from_json` + `save_fault_schedule` / `load_fault_schedule` persist and replay shrunk schedules as portable regression artifacts.
- **Code-Internal Fault Points** → `sim.set_failpoint("name", FailpointConfig{...})` + `DETLOOM_FAILPOINT("name")` inject named, bounded, deterministic failpoints inside SUT error/retry/recovery branches (independent seed-derived RNG stream, coverage milestone `failpoint:<name>`). The unmodified NuRaft showcase wires `DETLOOM_FAILPOINT("nuraft.rpc.deliver")` at its RPC delivery seam, the unmodified SQLite VFS wires `DETLOOM_FAILPOINT("sqlite.vfs.sync")` at `xSync`, and the unmodified LevelDB `DiskEnv` worker binds the Sim via `FailpointThreadBinding` and wires `DETLOOM_FAILPOINT("leveldb.compaction.write")` at background `.ldb` appends; all three use optional CLI `--failpoint name[:prob[:max_fires]]` (default-off; configured points with `prob > 0` are asserted with `expect_sometimes`).
- **Single Umbrella Header** → `#include "detloom/detloom.hpp"`.

Read the step-by-step adoption patterns, determinism traps, and storage checklists in [**`docs/INTEGRATION_GUIDE.md`**](docs/INTEGRATION_GUIDE.md).

---

## Core Capabilities

| Module | What it provides |
| --- | --- |
| **Virtual Time & Coroutines** (`time.hpp`, `scheduler.hpp`, `task.hpp`, `async.hpp`) | Deterministic `(time_ns, seq)` scheduler with `cancel_event`, per-host clock drift/jumps, `pause_host`/`resume_host`, `Task` / `ValueTask<T>`, `Channel<T>`, `Notify`, `CancellationToken`, and claim-guarded `when_any`. |
| **PRNG & Tail Latency** (`rng.hpp`) | SplitMix64 + Xoshiro256\*\* with `Rng::fork(tag)` and libm-free integer `LatencyDistribution` (identical across GCC, Clang, AppleClang, and MSVC). |
| **Virtual Network & RPC** (`network.hpp`, `tcp.hpp`, `rpc.hpp`) | Per-directed-link FIFO bandwidth queueing, UDP (drop/dup/reorder/partition), TCP (backpressure, half-close, crash `RST`), and length-prefixed `rpc::send_rpc` / `rpc::recv_rpc`. |
| **Crash-Consistent Disk** (`disk.hpp`) | Per-host persistent `VirtualDisk` surviving `crash()`/`restart()` with async **and** liveness-guarded `*_sync` APIs, page cache, `fsync`, paired POSIX `atomic_rename` crash semantics, dirty-extent torn writes, `crash_reorder_rate`, `bit_rot_rate`, `IoError`, and `NoSpace`. |
| **Oracles, Chaos & Shrinking** (`linearizability.hpp`, `chaos.hpp`, `profiles.hpp`, `sim.hpp`) | Per-key KV `LinearizabilityChecker` (`Put`/`Get`/`Cas`), `FaultSchedule` with `PartitionGroup`, JSON persistence (`to_json`/`from_json`/`save_fault_schedule`/`load_fault_schedule`), generic `ddmin_shrink<T>` + `shrink_fault_schedule`, Swarm profiles, multi-core `run_campaign`, and `mark_reached`/`expect_sometimes` coverage assertions. |
| **Failpoints / Buggify** (`failpoint.hpp`) | Deterministic code-internal named fault points on an independent seed-derived RNG stream: per-`Sim` registry (`enabled`/`probability`/`max_fires`), `shared_ptr`-backed per-thread binding stack (safe across sequential/LIFO/non-LIFO/cross-thread destruction), mutex-synchronized `BindingState` + atomic `alive`, RAII `FailpointThreadBinding` / `Sim::bind_failpoints_to_current_thread()` for SUT-owned auxiliary OS threads (deterministic single-worker sampling; bit-exact multi-thread sampling order not claimed), `DETLOOM_FAILPOINT(name)` macro, automatic coverage milestones `failpoint:<name>`; wired into the unmodified NuRaft adapter at `nuraft.rpc.deliver`, the SQLite VFS at `sqlite.vfs.sync`, and the LevelDB `DiskEnv` background worker at `leveldb.compaction.write` (`--failpoint`, strict locale-independent probability parsing). |
| **Tracing & Diff Tools** (`trace.hpp`, `tools/`) | Streaming 64-bit FNV-1a execution fingerprint, JSONL export, offline interactive SVG viewer (`tools/render_trace.py`), and first-divergence diff (`tools/trace_diff.py`). |

---

## Build & Install

Requires a C++20 compiler (GCC 12+, Clang 15+, MSVC 2022+, AppleClang 15+) and CMake 3.16+. Core DetLoom has **zero external dependencies**.

```bash
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DDETLOOM_WERROR=ON
cmake --build build
ctest --test-dir build --output-on-failure
cmake --install build --prefix build/install
```

CMake options:
- `-DDETLOOM_BUILD_NURAFT_SHOWCASE=ON` — fetches unmodified `eBay/NuRaft` at pinned commit `063bb93e5d56200e75209c7651de39e44bfc2694` (`GIT_SHALLOW FALSE`) and builds `nuraft_dst_showcase` (off by default to keep core offline/zero-dep). Optional offline override: `-DDETLOOM_NURAFT_SOURCE_DIR=/path/to/NuRaft`.
- `-DDETLOOM_BUILD_LEVELDB_SHOWCASE=ON` — fetches unmodified `google/leveldb` 1.23 at pinned commit `99b3c03b3284f5886f9ef9a4ef703d57373e61be` (`GIT_SHALLOW FALSE`) and builds `leveldb_recovery` and `leveldb_crash_fuzz`. Optional offline override: `-DDETLOOM_LEVELDB_SOURCE_DIR=/path/to/leveldb`.
- `-DDETLOOM_BUILD_SQLITE_SHOWCASE=ON` — fetches the official unmodified `SQLite 3.49.1` amalgamation (SHA-256 verified) and builds `sqlite_crash_fuzz`. Optional offline override: `-DDETLOOM_SQLITE_SOURCE_DIR=/path/to/sqlite-amalgamation-3490100`.
- `-DDETLOOM_WERROR=ON` — treat warnings as errors.
- `-DDETLOOM_SANITIZERS=ON` — enable ASan + UBSan (GCC/Clang).
- `-DDETLOOM_BUILD_TESTS=OFF` / `-DDETLOOM_BUILD_EXAMPLES=OFF`.

Consume via `FetchContent`, `add_subdirectory`, or `find_package(DetLoom REQUIRED)`:

```cmake
find_package(DetLoom REQUIRED)
target_link_libraries(my_tests PRIVATE detloom::detloom)
```

## Built-In Demos & Tools

```bash
./build/raft_election_demo --seeds 100 --threads 4
./build/replicated_kv_demo --seeds 40 --inject-missing-fsync --trace-out wal_fail.jsonl
./build/linearizability_kv_demo --seeds 40 --inject-stale-read --trace-out lin_fail.jsonl
./build/io_adapter_demo
./build/failpoint_demo

python3 tools/render_trace.py wal_fail.jsonl -o wal_fail.html
python3 tools/trace_diff.py trace_a.jsonl trace_b.jsonl --context 3
```
