# Case Study: Automated Crash-Consistency Fuzzing of Unmodified `google/leveldb`

This case study documents how **DetLoom** integrates an existing, non-coroutine C++ storage engine — [**Google LevelDB 1.23**](https://github.com/google/leveldb) — with **zero patches to upstream source files**, exercising WAL torn writes, compaction/metadata crash cuts, and automated Zeller `ddmin` workload shrinking on DetLoom's `VirtualDisk`.

---

## 1. Scope, Evidence Levels, and Modeling Assumptions

To keep claims aligned with directly verifiable evidence:

| Statement | Status in This Repository |
| --- | --- |
| Unmodified `google/leveldb` at pinned commit `99b3c03b3284f5886f9ef9a4ef703d57373e61be` is compiled verbatim | **Verified** (`showcase/leveldb/CMakeLists.txt`, `GIT_SHALLOW FALSE`, 0 upstream files edited) |
| Randomized crash-consistency fuzzing across 200 seeds (`--ops 60`) + 100-seed `GetSnapshot()` MVCC + `CompactRange` campaign pass with zero false positives under durable metadata | **Verified** (200/200 crash fuzz: 2,268 crashes, 1,222 compactions, 486 `op_seq` cuts, 562 torn WALs; 100/100 `snapshot-mvcc`: 530 pinned snapshots, 1,575 checksum-verified MVCC checks across 516 compactions and 545 crashes) |
| Injected durability faults (`missing-wal-sync`, `missing-dir-sync`) are deterministically caught, shrunk via `ddmin`, and exported to JSONL | **Verified** (Ubuntu GCC Release, Ubuntu GCC ASan+UBSan, Windows MSVC Release `/W4 /WX`, Windows MinGW GCC) |
| Background compaction SST write failpoint (`leveldb.compaction.write`) fires on the bound `DiskEnv` worker, triggers sticky `bg_error_`, and recovers/retries deterministically | **Verified** locally (Windows MinGW GCC 15.2.0 Release; seed 1 `[REPLAY MATCH]`; default-off/unknown/unlimited controls covered in `check_cli.cmake`) |
| Full OS thread-scheduling determinism for LevelDB's background compaction thread | **Not claimed** for existing fuzz/MVCC modes (outcome/counter replay only); the dedicated `compaction-failpoint` scenario has a single bound worker drained between steps and verifies trace fingerprint replay |

### Explicit Modeling Boundaries vs. Production LevelDB

- **Background Compaction Threading**: LevelDB's `DBImpl::MakeRoomForWrite`, manual `CompactRange`, and shutdown block on a condition variable while waiting for `Env::Schedule()` callbacks. `DiskEnv` (`showcase/leveldb/disk_env.hpp`) runs `Env::Schedule()` jobs on a dedicated FIFO `std::thread` with `io_`-mutex-serialized `VirtualDisk` operations and drains the worker between workload steps. Because background flushes triggered inside `db->Write()` can interleave with foreground WAL appends on an OS thread, existing `leveldb_crash_fuzz` modes verify full outcome/counter replay (`ok`, `violation`, `failed_step`, `synced_writes`, `unsynced_writes`, `crashes`, `compactions`, `torn_wals`, `unsynced_rollbacks`, `op_seq_cuts_tested`) rather than claiming OS-thread-level bit-exact trace ordering. For failpoint support, `DiskEnv(VirtualDisk&, Sim* = nullptr)` binds its worker thread to the Sim's failpoint state with RAII `FailpointThreadBinding`; in `--mode compaction-failpoint` the single worker is drained before every trace/coverage read, and the harness additionally compares the trace fingerprint across two runs.
- **Single-Directory POSIX Model**: `DiskEnv` models a flat directory on `VirtualDisk`. When `durable_metadata = true`, `RenameFile` and `RemoveFile` flush both target and source unlink tombstones (without flushing unrelated dirty WALs). When `durable_metadata = false` (`--mode missing-dir-sync`), directory metadata fsync is omitted so un-fsynced renames roll back atomically on crash.
- **No Compression & Small Write Buffer**: The fuzzer sets `options.compression = kNoCompression` and `options.write_buffer_size = 16 * 1024` to force frequent SSTable flushes, `MANIFEST` updates, and `CURRENT` replacements within short 36–60 op workloads.

---

## 2. Architecture & Prefix-Atomic Reference Oracle

The harness spans three focused files in [`showcase/leveldb/`](../showcase/leveldb/):

| Component | File | Role |
| --- | --- | --- |
| **Virtual Storage Bridge** | [`disk_env.hpp`](../showcase/leveldb/disk_env.hpp) | `leveldb::EnvWrapper` routing `WritableFile`, `SequentialFile`, `RandomAccessFile`, `RenameFile`, `RemoveFile`, `GetChildren`, and per-path `LockFile` onto `detloom::VirtualDisk`, with `op_seq_` observers and fault toggles (`omit_wal_sync`, `durable_metadata`); optionally binds the worker thread to a `Sim` via `FailpointThreadBinding` and evaluates `DETLOOM_FAILPOINT("leveldb.compaction.write")` only on background worker `.ldb` appends. |
| **Targeted Recovery Harness** | [`recovery.cpp`](../showcase/leveldb/recovery.cpp) | Deterministic regression tests covering 8-seed torn WAL tails (two crash/reopen cycles each), injected missing WAL sync, and 15 `CompactRange` / SSTable / `MANIFEST` / `CURRENT` crash cuts. |
| **Automated Crash Fuzzer** | [`crash_fuzz.cpp`](../showcase/leveldb/crash_fuzz.cpp) | Generates randomized `Put`, `Delete`, multi-key `WriteBatch`, `CompactRange`, live crashes (`CrashLive`), and intermediate compaction/metadata `op_seq` cuts (`CrashAtOpSeq`); shrinks failing workloads via `detloom::ddmin_shrink`; adds `--mode compaction-failpoint` with strict repeatable `--failpoint`. |

### Sound Prefix-Atomic Reference Oracle

After every simulated power loss and `DB::Open` recovery, the fuzzer iterates the entire recovered database and checks:

$$\text{recovered} \in \{\,\text{history}[k] \mid \text{synced\_idx} \le k \le \text{latest\_idx}\,\}$$

- Any acknowledged `WriteOptions::sync = true` batch must survive (`k >= synced_idx`).
- Unsynced batches may roll back cleanly, but partial/torn `WriteBatch` mutations or out-of-order states that match no prefix `history[k]` immediately trigger `CrashConsistencyViolation`.
- Workloads with zero synced writes or zero crashes return `INCONCLUSIVE` (exit 1, even under `--expect-bug`).

---

## 3. Reproducible Results

### Build & Run

```bash
cmake -S . -B build-leveldb -DCMAKE_BUILD_TYPE=Release -DDETLOOM_BUILD_LEVELDB_SHOWCASE=ON
cmake --build build-leveldb --config Release --target leveldb_recovery leveldb_crash_fuzz --parallel

# Run all LevelDB CTest suites (targeted recovery + CLI negative tests + 20-seed fuzz)
ctest --test-dir build-leveldb -C Release -R '^detloom_leveldb_' --output-on-failure

# Extended 200-seed randomized campaign
./build-leveldb/showcase/leveldb/leveldb_crash_fuzz --mode fuzz --seeds 200 --ops 60

# Injected missing-wal-sync negative control with ddmin shrinking & SVG timeline
./build-leveldb/showcase/leveldb/leveldb_crash_fuzz \
  --mode missing-wal-sync --seed 1 --seeds 10 --ops 24 --trace-out leveldb_wal_bug.jsonl
python3 tools/render_trace.py leveldb_wal_bug.jsonl -o leveldb_wal_bug.html

# Injected missing-dir-sync negative control (atomic CURRENT rollback)
./build-leveldb/showcase/leveldb/leveldb_crash_fuzz \
  --mode missing-dir-sync --seed 1 --seeds 10 --ops 24
```

### Verified Campaign & Negative Control Summary

| Scenario | Result | Key Metrics |
| --- | --- | --- |
| `--mode fuzz --seeds 200 --ops 60` | **200 / 200 PASSED** | 2,268 crashes, 1,222 compactions, 486 `op_seq` cuts, 562 torn WALs, 543 unsynced rollbacks (0 false positives) |
| `--mode snapshot-mvcc --seeds 100 --ops 45` | **100 / 100 PASSED** | 530 overlapping `GetSnapshot()` pins, 1,575 `verify_checksums=true` MVCC isolation checks across 516 `CompactRange` runs and 545 crashes, 107 torn WALs |
| `--mode missing-wal-sync` (Seed 1) | **Caught & Shrunk** | `CrashConsistencyViolation`, `[REPLAY MATCH]`, `ddmin` **25 → 2 ops** (27 trials), JSONL rendered to HTML |
| `--mode missing-dir-sync` (Seed 1) | **Caught & Shrunk** | Atomic `CURRENT` rollback (`torn_wals=0`, `db: does not exist`), `[REPLAY MATCH]`, `ddmin` **25 → 1 op** (5 trials) |
| `--mode compaction-failpoint --seed 1` default-off | **PASSED** | `Synced writes: 2 | Failpoint aborts: 0 | Retry successes: 0 | Compactions: 1 | Crashes: 0`, `[REPLAY MATCH]`, `0xdf4d27a5e25d8c9d` |
| `--mode compaction-failpoint --seed 1 --failpoint leveldb.compaction.write:1.0:1` | **PASSED** | `Synced writes: 2 | Failpoint aborts: 1 | Retry successes: 1 | Compactions: 2 | Crashes: 1`, `leveldb.compaction.write=1`, `[REPLAY MATCH]`, `0xf9109c6bab237596` |
| `--mode compaction-failpoint --seed 1 --failpoint leveldb.compaction.write:1.0:0` | **INCONCLUSIVE** (exit 1) | `Failpoint aborts: 1 | Retry successes: 0`, `fired=2`, `[REPLAY MATCH]`, `0xb74b5a21dfcbccfb`; retry remained armed |
| `--mode compaction-failpoint --seed 1 --failpoint leveldb.compaction.typo:1.0:1` | **INCONCLUSIVE** (exit 1) | `fired=0`, unmet `expect_sometimes` coverage; never silently passes |

### Background Compaction Failpoint (`--mode compaction-failpoint`)

LevelDB writes SSTable (`.ldb`) files on its background compaction/flush worker, which `DiskEnv` implements with its own FIFO `std::thread`. The core `FailpointThreadBinding` RAII guard binds that SUT-owned OS thread to the owning `Sim`'s failpoint state (mutex-serialized `BindingState`, atomic `alive`), so `DETLOOM_FAILPOINT("leveldb.compaction.write")` inside `DiskEnv::Writer::Append` is evaluated on the worker for `.ldb` appends only (checked with `std::this_thread::get_id() == worker_.get_id()`); non-`.ldb` appends and WAL-recovery `.ldb` flushes executed on the opening thread are not intercepted. When armed, `Append` returns `Status::IOError(path_)`; LevelDB records the sticky `bg_error_` and rejects further writes via `MakeRoomForWrite`.

The self-checking scenario: (1) writes `k0=v0` with `sync=true` before arming any point; (2) arms configured points and calls `CompactRange(nullptr, nullptr)` to force a background `.ldb` write; (3) when the point fires, asserts a probe `Put` fails specifically with `IOError`, closes the DB, captures a crash image of the `VirtualDisk` with torn/reorder fault configuration, reopens on a fresh `DiskEnv`, and verifies the recovered KV equals `{k0: v0}`; (4) retries `CompactRange` on the fresh env, requiring a successful worker `.ldb` append (observed via `DiskEnv::observe`), then writes `k1=v1` and verifies exact final KV; (5) `prob > 0` points add `expect_sometimes("failpoint:<name>")`, so an unknown name fails coverage as `INCONCLUSIVE`, and an unlimited fault remaining armed on retry returns `INCONCLUSIVE` rather than a false pass. `RunOutcome::matches_outcome` covers the failpoint counters/fire map and the scenario compares trace fingerprints across two runs.

**Honest limits:** the failpoint lives in DetLoom's `DiskEnv`, not in upstream `google/leveldb` source (which remains unmodified); the crash image reports `Torn WALs: 0` because the only pre-crash acknowledged write is already fsynced; the scenario injects at background worker `.ldb` appends and requires a bounded cap (e.g. `max_fires=1`) for a successful retry. LevelDB 1.23's `bg_error_` is in-memory and fail-closed (subsequent writes yield the stored error and background scheduling stops); reopening on a fresh `DiskEnv` creates a new instance and is **not** online self-healing of the errored DB. A failed compaction output may leave an orphan `.ldb` because `FinishCompactionOutputFile`/`CleanupCompaction` do not call `env->RemoveFile` (unlike memtable-flush `BuildTable`), but the file was never added to the MANIFEST, so normal `DB::Open` reconstructs from MANIFEST + WAL and ignores it; this harness does not claim arbitrary orphan/torn SSTs are safe under `RepairDB` or every recovery tool. Results are observations on modeled `VirtualDisk` traces, not a universal claim that LevelDB survives real fsync/write failures (CuttleFS, USENIX ATC'20, documents counterexamples), and no prior-art claim is made that this is the first such SST-write failpoint scenario.

---

## 4. Real Bug Caught in DetLoom Core & Improvements Fed Back

Dogfooding DetLoom on unmodified LevelDB directly caught a subtle storage-model bug in DetLoom itself and drove two core library improvements:

1. **POSIX Atomic Rename Semantics in `VirtualDisk` (`include/detloom/disk.hpp`, `src/disk.cpp`)**:
   - Running LevelDB under `--mode missing-dir-sync` with `torn_write_rate = 1.0` exposed that `VirtualDisk::rename_file_sync()` originally marked the renamed target (`CURRENT`) as `full_rewrite = true`, allowing `on_host_crash()` to tear an already-`fsync`ed temporary file into half-written garbage (`CURRENT file does not end with newline`).
   - Fixed by tracking `atomic_rename` + paired `rename_source` when renaming an already-durable source: on crash, the rename pair either persists atomically or rolls back atomically (never tearing and never unlinking `old_path` without persisting `new_path` under `crash_reorder_rate > 0`), while subsequent `append_sync` / `pwrite_sync` / `ftruncate_sync` writes clear `atomic_rename` so unflushed follow-up writes can still tear.
2. **Generic `detloom::ddmin_shrink<T>` (`include/detloom/chaos.hpp`)**:
   - Extracted the Zeller Delta Debugging minimizer into a header-only template shared by `shrink_fault_schedule` (`src/chaos.cpp`) and `leveldb_crash_fuzz` (`showcase/leveldb/crash_fuzz.cpp`), removing duplicated shrinking code for future third-party harnesses.
