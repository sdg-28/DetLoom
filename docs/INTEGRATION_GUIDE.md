# Integrating Existing C++ Systems into DetLoom

This guide summarizes the concrete integration patterns and pitfalls learned from bridging three unmodified production C/C++ codebases into DetLoom:
- **Consensus + Network + Storage**: [`eBay/NuRaft`](CASE_STUDY_NURAFT.md) (`showcase/nuraft/`)
- **LSM-Tree Storage Engine**: [`google/leveldb`](CASE_STUDY_LEVELDB.md) (`showcase/leveldb/`)
- **B-Tree Relational SQL Engine (`DELETE` & `WAL`)**: [`SQLite 3.49.1`](CASE_STUDY_SQLITE.md) (`showcase/sqlite/`)

---

## 1. Choose Your Integration Seam

You do **not** need to rewrite an existing C++ codebase into C++20 coroutines to run it inside DetLoom.

| Target System Interface | DetLoom Primitive | Reference Implementation |
| --- | --- | --- |
| Background worker / event loop (`global_mgr`, thread pool) | `Scheduler::schedule_host_now(host, cb)` | `DetLoomGlobalMgr` in `showcase/nuraft/nuraft_detloom_adapter.hpp` |
| Timers & heartbeats (`delayed_task_scheduler`) | `Scheduler::schedule_host_after(host, delay, cb)` + `cancel_event(id)` | `DetLoomTimerScheduler` in `showcase/nuraft/nuraft_detloom_adapter.hpp` |
| Synchronous storage (`log_store`, `Env`, `sqlite3_vfs`) | `HostDisk::*_sync` / `VirtualDisk::*_sync` + `detloom/framed_storage.hpp` (`write_framed_file`, `read_framed_file`, `FaultClassification`) | `VirtualDiskLogStore` (`showcase/nuraft/`), `DiskEnv` (`showcase/leveldb/disk_env.hpp`), `DetLoomSqliteVfs` (`showcase/sqlite/sqlite_vfs.hpp`) |
| Network / RPC (`rpc_client`, `rpc_listener`) | `HostContext::bind_udp` / `TcpStream` / `rpc::send_rpc` | `DetLoomRpcEndpoint` in `showcase/nuraft/nuraft_detloom_adapter.hpp` |
| Failure schedule & workload shrinking | `shrink_fault_schedule` or generic `detloom::ddmin_shrink<T>` | `showcase/nuraft/nuraft_dst_showcase.cpp` & `showcase/leveldb/crash_fuzz.cpp` |

Include everything via the single umbrella header:

```cpp
#include "detloom/detloom.hpp"
```

---

## 2. Determinism Checklist (5 Real-World Traps)

Always verify determinism by running the same seed twice and checking `sim1.trace().fingerprint() == sim2.trace().fingerprint()` (and diagnosing any divergence with `python3 tools/trace_diff.py a.jsonl b.jsonl --context 3`).

1. **Wall-clock timestamps inside serialized data**: Libraries often stamp `gettimeofday()` / `steady_clock::now()` into log entries or metadata, causing `VirtualDisk` payload hashes to drift across runs. Normalize timestamps at the storage boundary (e.g., `VirtualDiskLogStore::clone_entry`).
2. **Internal wall-clock backoffs and election guards**: Search the target codebase for `steady_clock`, `system_clock`, `gettimeofday`, and `chrono`. Disable internal wall-clock backoffs if the library exposes a hook (like NuRaft's `disable_reconn_backoff_`) or synchronize virtual elapsed time from `Scheduler::now()`.
3. **Pointer-keyed container iteration**: Never iterate `std::map<T*, ...>` or `std::unordered_map<T*, ...>` when scheduling or canceling events — heap addresses vary under ASLR. Map raw pointers to monotonic integer sequence IDs (`std::map<uint64_t, EventId>`) for any ordered traversal.
4. **Cross-STL `std::unordered_map` iteration order**: Even with deterministic integer keys, `std::unordered_map` bucket order differs between `libstdc++` (GCC), `libc++` (Clang/AppleClang), and MSVC STL. Scope cross-OS bit-exact fingerprint assertions to matching STLs when the unmodified third-party library iterates its own `std::unordered_map` internally.
5. **Process-global library PRNGs**: Libraries like SQLite cache a process-global PRNG seeded from the **default** VFS (`sqlite3_vfs_find(0)->xRandomness`), causing consecutive runs in the same process (such as `replay` or `ddmin` trials) to diverge on random journal nonces. Register your deterministic VFS as default and reset the library PRNG at the start of every run (e.g., `sqlite3_randomness(0, 0)`).

---

## 3. Crash-Consistent Storage Checklist

1. **Flush both target and unlink tombstone on atomic temp-rename**:
   ```cpp
   disk.write_file_sync(tmp, bytes);
   disk.fsync_sync(tmp);
   disk.rename_file_sync(tmp, target);
   disk.fsync_sync(target);
   disk.fsync_sync(tmp); // Flushes the rename unlink tombstone so `tmp` never resurrects on crash.
   ```
   When `tmp` is already `fsync`ed before `rename_file_sync`, DetLoom models the rename pair atomically under `torn_write_rate` and `crash_reorder_rate` (it either persists both or rolls back both, never tearing the renamed file).
2. **Guard non-hardened deserializers with explicit framing**: Under `torn_write_rate > 0` or `missing-fsync` negative controls, truncated files can expose unbounded reads (such as `strlen()` inside a deserializer) under ASan+UBSan. Wrap metadata files in `[len][fnv1a_64][payload]` and validate before deserializing.
3. **Distinguish host crashes from adapter I/O bugs**: `HostDisk::*_sync` rejects operations once the owning host crashes (`!is_host_alive()`). Check `disk.is_host_alive()` before flagging a failed write as an `AdapterError` invariant so crash-time shutdown hooks do not trigger false alarms.

---

## 4. Oracle, Shrinking & CI Verdict Hygiene

- **Guard against vacuous passes (`INCONCLUSIVE`)**: Use `sim.expect_sometimes(...)` and `sim.add_final_invariant(...)` with `sim.mark_inconclusive(...)` so an empty or stalled run exits non-zero even when `--expect-bug` is passed.
- **Separate failure classes**: Keep real invariant violations (`RaftStateMachineSafety`, `CrashConsistencyViolation`), injected negative controls (`missing-fsync`, `missing-wal-sync`, `missing-dir-sync`), and harness/storage failures (`AdapterError`) cleanly separated in stdout and exit codes.
- **Shrink any failing input with `detloom::ddmin_shrink<T>`**:
  ```cpp
  auto shrunk = detloom::ddmin_shrink(
      failing_ops,
      [&](const std::vector<MyOp>& candidate) {
          return reproduces_violation(seed, candidate);
      },
      /*try_empty=*/false);
  ```
- **Always run ASan + UBSan on showcases**: Real deserialization and lifecycle bugs in adapters and third-party libraries surface fastest under `-DDETLOOM_SANITIZERS=ON`. For third-party targets compiled with `-fno-rtti` (like LevelDB), attach `INTERFACE -fno-sanitize=vptr` on the third-party target linked after `detloom::detloom`.
