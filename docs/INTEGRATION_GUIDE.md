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

---

## 5. Failpoints / Buggify（代码内命名故障点）

Chaos/EBS fault injection acts on the **system boundary**: host crashes, network partitions, clock jumps, disk faults. A failpoint (FoundationDB `BUGGIFY` / `fail-rs` `fail_point` style) sits **inside the SUT code path**: you name a branch in an error handler, retry path, or recovery routine, and the harness decides deterministically whether that branch is exercised on a given seed.

### When to use which

| Mechanism | Lives at | Injects | Example |
| --- | --- | --- | --- |
| Chaos `FaultSchedule` / `FaultAction` | Boundary between hosts | Crash, restart, partition, pause, clock jump, heal | Kill a follower mid-election |
| Disk / network fault config | I/O boundary | Dropped packets, duplicates, torn writes, missing fsync | Write returns an I/O error |
| **Failpoint (this section)** | **SUT code branch** | A named internal branch fires probabilistically and a bounded number of times | Commit hits a transient retry once; a recovery branch runs once |

### API

```cpp
#include "detloom/detloom.hpp"

// Per-point configuration (detloom::FailpointConfig).
//   enabled     master switch; false => should_fire() is always false.
//   probability chance per evaluation, clamped to [0, 1]; NaN is treated as 0.
//   max_fires   cap on total fires; 0 means unlimited.
sim.set_failpoint("txn.retry", detloom::FailpointConfig{/*enabled=*/true, /*prob=*/0.5, /*max_fires=*/0});
sim.set_failpoint("txn.commit.disk_full", detloom::FailpointConfig{true, 1.0, 1});

// Inside the SUT adapter / host coroutine:
if (DETLOOM_FAILPOINT("txn.commit.disk_full")) {
    // Recovery branch: replay the commit after the simulated one-off failure.
} else if (detloom::failpoint::should_fire("txn.retry")) {
    // Transient branch: one retry after a short virtual backoff.
}

// Read-only inspection (no RNG draw, no state change):
detloom::failpoint::triggered("txn.retry");      // true if fired >= 1 time
detloom::failpoint::fire_count("txn.retry");     // total fires so far
sim.failpoints().snapshot();                       // all configured points + counts
sim.clear_failpoints();                           // remove every point
```

### Determinism and coverage

- Sampling uses an **independent RNG stream** forked from the Sim seed (tag `"failpoint"`). It never consumes `root_rng()`, so existing traces and fingerprints are unchanged when no failpoint is configured or evaluated.
- Missing / disabled / capped / probability-0 points return false **without drawing a sample**, so they do not advance the stream. Same seed + same call sequence ⇒ identical fire sequence; re-running a seed reproduces the same sequence.
- Each fire records the coverage milestone `failpoint:<name>`, so you can guard branches with the existing coverage machinery:

```cpp
sim.expect_sometimes("failpoint:txn.commit.disk_full");
// ... run the campaign ...
sim.unmet_sometimes(); // missing milestones show up here
```

### Threading contract

- Helpers read/write only the current thread's binding and the active Sim's own registry; there is no process-global mutable shared state. Call them **only from the simulation thread that owns the Sim**.
- In `run_campaign` each worker thread constructs its own `Sim`, so registries never cross threads and results are bit-exact across `threads=1` and `threads=4`.
- If the SUT spawns its own OS threads, those threads must route back to a simulation thread (e.g. via `Scheduler::schedule_host_now`) before touching a failpoint; a thread with no live bound Sim observes all points as inactive.

### Real-world adapter integration (unmodified NuRaft and SQLite showcases)

As of 2026-12-28, two DetLoom production showcase adapters are wired to this API. First, the unmodified `eBay/NuRaft` showcase adapter (`showcase/nuraft/nuraft_detloom_adapter.hpp`) evaluates a failpoint at the peer-RPC delivery seam:

```cpp
if (DETLOOM_FAILPOINT("nuraft.rpc.deliver")) {
    env->sim.trace().record(env->sim.now(), TraceKind::Note, ctx.name(), pkt->from.host,
                            "FAILPOINT nuraft.rpc.deliver drop " + msg_type_short(req->get_type()));
    continue; // drop this arriving peer request; sender recovers via RPC timeout/retry
}
nuraft::ptr<nuraft::resp_msg> resp = server->deliver_rpc(*req);
```

- **CLI:** `showcase/nuraft/nuraft_dst_showcase` accepts repeatable `--failpoint name[:prob[:max_fires]]` (defaults `prob=1.0`, `max_fires=1`; `0` = unlimited). The generic parser/helper lives in `showcase/common/failpoint_cli.hpp` (`FailpointCliSpec`, `parse_failpoint_spec`, `to_failpoint_config`) for reuse by other showcases; its probability parser is a strict locale-independent ASCII decimal/exponent parser (rejects locale commas, whitespace, hex floats, `inf`/`nan`, trailing characters and out-of-range values). Documented NuRaft point: `nuraft.rpc.deliver`.
- **Coverage assertion:** `setup_nuraft_scenario` registers each configured point on the `Sim`; any point with `prob > 0` adds `sim.expect_sometimes("failpoint:<name>")`. Campaigns enforce expectations directly, and the replay mode now also applies `unmet_sometimes()` (it previously only checked violation/fingerprint), so a typo/unwired point such as `nuraft.rpc.typo:1.0:1` ends `INCONCLUSIVE` (exit 1, 0 fires) in both replay and campaign modes instead of silently passing.
- **Default-off guarantee:** without `--failpoint`, the point is unregistered and `should_fire()` returns `false` without touching any RNG stream or trace event, so existing commands, output, and fingerprints are byte-identical. When enabled and firing, the adapter records a `FAILPOINT ... drop <type>` trace note plus the automatic coverage milestone, and replay remains deterministic: `--mode replay --seed 10 --nodes 3 --duration-ms 2000 --failpoint nuraft.rpc.deliver:1.0:1` reports `[REPLAY MATCH]` with fingerprint `0xa8144756373f08e5` and `Failpoints fired: nuraft.rpc.deliver=1`.
- **Scope / limits:** this injection drops one arriving **peer** RPC (the adapter's simulated network carries peer-to-peer NuRaft messages; client workload calls `append_entries` directly in-process). It relies on the sender's normal RPC timeout/retry path, is exercised by voting/append campaigns, and does not claim long-lived `sync_log`/`join`/`leave` or permanent-loss survival. The receive loop runs on the host coroutine owned by DetLoom's single-threaded scheduler, satisfying the simulation-thread binding contract. We intentionally do not hook `VirtualDiskLogStore::flush`: upstream `raft_server::store_log_entry` calls `system_exit(N21_log_flush_failed)` on config-entry flush failure, which would be an adapter-induced fatal exit rather than a recoverable error branch.

### Real-world adapter integration (unmodified SQLite VFS showcase)

Second, the unmodified SQLite 3 showcase VFS (`showcase/sqlite/sqlite_vfs.hpp::xSync`) evaluates a failpoint at the real fsync boundary:

```cpp
if (f->vfs->omit_fsync) return SQLITE_OK;
if (DETLOOM_FAILPOINT("sqlite.vfs.sync")) {
    return SQLITE_IOERR_FSYNC; // recoverable sync error injected into SQLite's VFS
}
const auto res = f->vfs->disk_.fsync_sync(f->path);
```

- **Why SQLite first (not LevelDB):** `DetLoomSqliteVfs` is single-threaded (`SQLITE_THREADSAFE=0`) and runs on the Sim thread, so the thread-local binding contract holds trivially. LevelDB's `DiskEnv` writer can execute on its background compaction worker (`std::thread`), where an unbound failpoint silently returns `false`; wiring LevelDB requires routing that worker back through the scheduler first.
- **CLI / scenario:** `sqlite_crash_fuzz --mode sync-failpoint --journal <delete|wal> --seed <N> --failpoint sqlite.vfs.sync:1.0:1` (repeatable `--failpoint`, same syntax/parser as NuRaft; only valid with `--mode sync-failpoint`, other modes reject it with exit 2). The scenario opens the schema before arming the point, commits a 3-row transaction, verifies that a transaction error came from the injected failpoint (`fires("sqlite.vfs.sync") > 0` so a real adapter failure is never masked), explicitly runs `ROLLBACK;` if SQLite is still inside a transaction, checks autocommit restoration, crash-recovers the `VirtualDisk` image with `PRAGMA integrity_check == "ok"` and pre/post ACID atomicity, then retries on a fresh VFS (bounded to 8 attempts). A successful retry must pass final `integrity_check` and exact KV equality. An unknown point (`sqlite.vfs.typo`) or an unlimited fault (`max_fires=0`) left armed for 8 attempts returns `INCONCLUSIVE` (exit 1); `prob=0` passes with 0 fires/0 aborts.
- **Verified results:** DELETE seed 1 `--failpoint sqlite.vfs.sync:1.0:1` → `Failpoint aborts: 1 | Retry successes: 1 | Crashes: 1`, `[REPLAY MATCH]`, TraceHash `0x901b2d259edd854e`; WAL seed 2 → `[REPLAY MATCH]`, TraceHash `0xd11e4acb6fa2be32`. Default-off (`--mode sync-failpoint --journal delete --seed 1`) is `0x952076ce676cc448`, identical to `prob=0` and zero-fire traces; existing SQLite fuzz/replay/missing-sync/wal-mvcc/pragma-chaos outputs and fingerprints are unchanged.
- **Honest failure-model limits:** after `COMMIT` returns `SQLITE_IOERR_FSYNC`, SQLite may leave the durable image in either pre- or post-transaction state (observed `recovered=post_txn` here after autocommit had already been restored); the harness accepts either atomic state and retries with idempotent `INSERT OR REPLACE` writes. The explicit `ROLLBACK;` is harness behavior, not a claim that SQLite's kernel automatically rolls back an active connection on fsync failure. CuttleFS (USENIX ATC'20) documents real fsync-failure paths where applications (including SQLite) can lose data or corrupt in-memory state, so pass/fail here is an observation on the modeled `VirtualDisk` trace, not a universal guarantee; any failed `integrity_check` or KV mismatch is still reported as `SqliteCrashViolation`. The failpoint is inside DetLoom's custom VFS, not SQLite's `os_unix.c`, so OS page-cache/directory-fsync semantics are outside this model.

### Lifecycle rules

- The recommended contract is **same-thread construction and destruction**. Each thread keeps a stack of `shared_ptr` binding states; the stack back is the active Sim.
- Nested Sim objects should be destructed in **LIFO order**. Non-LIFO deletion on the same thread is safe: the destructor sets its state inactive and removes its own stack entry from wherever it sits, leaving the other live Sim's entry as the active back.
- Destructing a Sim on another thread is **memory-safe but not recommended**: that destructor cannot remove the entry from the original thread's stack. The original thread keeps a `shared_ptr` to the inactive binding state, so no dangling pointer is dereferenced; helpers see the inactive flag and return `false` / `0`, and the stale placeholder is reclaimed when the original thread exits.
- After a Sim has been destroyed, its failpoints must not be referenced; helpers on an expired binding return `false` / `0` without touching freed memory.

### Known limits

- Probability is evaluated per call, not per operation; there is no automatic delay, hang, or panic — the branch code itself decides what happens when the point fires.
- Invalid probability values are normalized safely (NaN → 0, outside `[0,1]` clamped), not rejected; `max_fires` counts fires within one Sim only.
- As of 2026-12-28 two production showcase adapters are wired to failpoints: unmodified `eBay/NuRaft` (`nuraft.rpc.deliver`) and unmodified SQLite VFS (`sqlite.vfs.sync`); `tests/test_failpoint.cpp` covers 13 scenarios (including evaluated-but-inactive disabled / probability-0 / capped fingerprint and host-RNG identity) and `examples/failpoint_demo.cpp` remains the API demo (seed 42: retry branch 6 fires, recovery branch 1 fire, replay TraceHash `0xddb758877252ab49`, repeated runs MATCH).
