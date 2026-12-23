# DetLoom v1.0.0

A lightweight, zero-dependency **C++20 Deterministic Simulation Testing (DST)** library for distributed systems, consensus protocols, and fault-tolerant storage engines.

Run multi-node networks, crash-consistent disks, GC pauses, clock jumps, and chaos campaigns deterministically on a single thread — and replay any bug bit-for-bit from a single 64-bit seed across Windows, Linux, and macOS.

## Highlights

| Module | What it provides |
| --- | --- |
| **Virtual Time & Coroutines** (`time.hpp`, `scheduler.hpp`, `task.hpp`, `async.hpp`) | Deterministic `(time_ns, seq)` scheduler with `cancel_event`, per-host clock drift/jumps, `pause_host`/`resume_host`, awaitable `Task` & `ValueTask<T>`, bounded FIFO `Channel<T>`, `Notify`, `CancellationToken`, and claim-guarded cancellation-safe `when_any`. |
| **PRNG & Tail Latency** (`rng.hpp`) | SplitMix64 + Xoshiro256\*\* with `Rng::fork(tag)` and libm-free integer `LatencyDistribution` (p99 spikes identical across GCC, Clang, and MSVC). |
| **Virtual Network & RPC** (`network.hpp`, `tcp.hpp`, `rpc.hpp`) | Per-directed-link FIFO bandwidth queueing (exact 64-bit math), UDP (drop/dup/reorder/partition), TCP (backpressure, concurrent FIFO writes, half-close, `RST` on crash), and symmetric length-prefixed `rpc::send_rpc` / `rpc::recv_rpc`. |
| **Crash-Consistent Disk** (`disk.hpp`) | Per-host persistent `VirtualDisk` surviving `crash()`/`restart()` with page cache, `pwrite`/`pread`/`append`/`ftruncate`/`fsync`/`rename_file`, dirty-extent torn writes, `crash_reorder_rate`, `bit_rot_rate`, `IoError`, and `NoSpace`. |
| **Oracles, Chaos & Shrinking** (`linearizability.hpp`, `chaos.hpp`, `profiles.hpp`, `sim.hpp`) | Per-key KV `LinearizabilityChecker` (`Put`/`Get`/`Cas`, incomplete writes, bitmask solver), `FaultSchedule` + `ddmin` shrinker, Swarm profiles, multi-core `run_campaign`, and `mark_reached`/`expect_sometimes` coverage assertions. |
| **Tracing & Diff Tools** (`trace.hpp`, `tools/`) | Streaming 64-bit FNV-1a execution fingerprint (with payload hashes), JSONL export, offline SVG viewer (`tools/render_trace.py`), and first-divergence diff (`tools/trace_diff.py`). |

## Quick Build

Requires a C++20 compiler (GCC 12+, Clang 15+, MSVC 2022+, AppleClang 15+) and CMake 3.16+.

```bash
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DDETLOOM_WERROR=ON
cmake --build build
ctest --test-dir build --output-on-failure
cmake --install build --prefix build/install
```

CMake options: `-DDETLOOM_WERROR=ON`, `-DDETLOOM_SANITIZERS=ON` (GCC/Clang ASan+UBSan), `-DDETLOOM_BUILD_TESTS=OFF`, `-DDETLOOM_BUILD_EXAMPLES=OFF`.

### Use in Your Project

Consume via `FetchContent`, `add_subdirectory`, or `find_package(DetLoom REQUIRED)` and link `detloom::detloom` (propagates `cxx_std_20`):

```cmake
find_package(DetLoom REQUIRED)
target_link_libraries(my_tests PRIVATE detloom::detloom)
```

## Demos & Tools

```bash
# Raft leader election over UDP (multi-threaded campaign + coverage)
./build/raft_election_demo --seeds 100 --threads 4
./build/raft_election_demo --inject-bug --seeds 100

# Replicated WAL KV over TCP + VirtualDisk + ddmin fault shrinker
./build/replicated_kv_demo --seeds 40 --inject-missing-fsync --trace-out wal_fail.jsonl

# Multi-node TCP + RPC + WAL KV under Swarm chaos + LinearizabilityChecker + ddmin
./build/linearizability_kv_demo --seeds 60 --threads 4
./build/linearizability_kv_demo --seeds 40 --inject-stale-read --trace-out lin_fail.jsonl

# Minimal production I/O adapter template
./build/io_adapter_demo

# Offline SVG timeline report & JSONL trace diff
python3 tools/render_trace.py wal_fail.jsonl -o wal_fail.html
python3 tools/trace_diff.py trace_a.jsonl trace_b.jsonl --context 3
```

## Key Semantics

- **Incremental vs. Final checks**: Use `run_for`/`run_until` to advance in stages and `run_and_finalize` for the final interval (campaigns and `shrink_fault_schedule` do this automatically). Use `Sim::mark_inconclusive(reason)` for empty workloads or search limits.
- **Saturating time math**: `TimePoint + Duration` and `Duration + Duration` saturate at signed 64-bit nanosecond bounds.
- **Cooperative cancellation**: Inside `Task` / `ValueTask<T>`, re-throw `const detloom::TaskCancelled&` before any `catch (...)`. When retrying a timed-out `rpc::recv_rpc`, reuse the same `FrameDecoder`.
- **Coroutine lifetime**: When calling `ctx.spawn(...)`, pass state by value to a static/free coroutine function (or non-capturing lambda) rather than a temporary capturing lambda.
- **Fault scope**: `FaultConfig.drop_rate` and `dup_rate` apply to UDP; TCP models a reliable ordered stream under latency, bandwidth queueing, partitions, backpressure, host pause, and crash `RST`. `VirtualDisk` models file-level page cache + dirty extents rather than raw block/inode internals.
