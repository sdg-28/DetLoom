# DetLoom

[![DetLoom CI](https://github.com/sdg-28/DetLoom/actions/workflows/ci.yml/badge.svg)](https://github.com/sdg-28/DetLoom/actions/workflows/ci.yml)

**Deterministic Simulation Testing (DST) for real C++ distributed systems and storage engines — zero external dependencies, single-threaded bit-for-bit replay across Linux, Windows, and macOS.**

> **Why another C++ DST library?** Most DST frameworks only ship toy demos. DetLoom is built to plug into **existing, real-world C++ codebases** (including callback-based and synchronous-disk libraries — no coroutine rewrite required) and deterministically catch real consensus and durability bugs.

---

## Real-World Proof: Catching an Unfixed Raft §5.4.2 Safety Bug in Unmodified `eBay/NuRaft`

Using a ~350-line adapter ([`showcase/nuraft/`](showcase/nuraft/)) with **zero modifications to upstream `eBay/NuRaft` (`063bb93`)**, DetLoom runs a 5-node NuRaft cluster single-threaded over simulated shifting network partitions and crash-consistent `VirtualDisk` storage — and **organically discovers a live Raft State Machine Safety violation on Seed 10**:

```text
=== DetLoom Real-World DST Showcase: Unmodified eBay/NuRaft ===
  Mode: chaos | Nodes: 5 | max_append_size: 1 | Seeds: 1..200 | Threads: 4
  Completed 10 seeds: 9 passed, 1 failed

[BUG REPRODUCED IN UNMODIFIED UPSTREAM eBay/NuRaft]
  Failing seed : 10
  Failed at    : 7743.38 ms (virtual time)
  Fingerprint  : 0x898d3339f34f7a4f
  Violation    : RaftStateMachineSafety: State Machine Safety violated at log_idx=217:
                 node n1 committed 'k1=v257_n1_t4' (term 4 @ 6584.98ms),
                 but node n5 committed 'k1=v269_n5_t5' (term 5 @ 7743.38ms)
  Replay check : 0x898d3339f34f7a4f [BIT-FOR-BIT DETERMINISTIC REPLAY CONFIRMED]
```

```mermaid
sequenceDiagram
    participant n1 as Node n1
    participant n4 as Nodes n2,n3,n4
    participant n5 as Node n5
    Note over n1,n5: Unmodified eBay/NuRaft @ 063bb93 (5-node cluster, shifting quorum partitions)
    n1->>n4: Term 4: appends log_idx=217 (k1=v257_n1_t4) on minority
    n5->>n5: Term 5: elected leader, appends log_idx=217 (k1=v269_n5_t5)
    n1->>n4: Re-elected in higher term, commits old-term log_idx=217 (violates Raft §5.4.2!)
    Note over n1,n4: State machine applies k1=v257_n1_t4 at log_idx=217
    n5->>n4: Term > 5: wins election with newer term at idx=217, overwrites & commits k1=v269_n5_t5
    Note over n1,n5: SAFETY VIOLATION: n1 committed v257_n1_t4, n5 committed v269_n5_t5 at log_idx=217
```

| Target (`eBay/NuRaft`) | Chaos Campaign (`200 seeds`) | Result |
| --- | --- | --- |
| **Unmodified upstream `063bb93`** | 5-node shifting `PartitionGroup` chaos | **Fails on Seed 10** (`RaftStateMachineSafety` at `log_idx=217`, bit-exact replay) |
| **With 2-line Raft §5.4.2 + `matched_idx_` fix** | Same Seed 10 + 200 seeds | **200 / 200 PASSED** (0 violations) |

### Reproduce It Yourself in 3 Commands

```bash
cmake -S . -B build-nuraft -DCMAKE_BUILD_TYPE=Release -DDETLOOM_BUILD_NURAFT_SHOWCASE=ON
cmake --build build-nuraft --target nuraft_dst_showcase --parallel
./build-nuraft/showcase/nuraft/nuraft_dst_showcase --mode chaos --seeds 25 --threads 2 --trace-out nuraft_bug.jsonl
python3 tools/render_trace.py nuraft_bug.jsonl -o nuraft_bug.html
```

Read the full root-cause write-up, `ddmin` shrinking output, and determinism lessons in [**`docs/CASE_STUDY_NURAFT.md`**](docs/CASE_STUDY_NURAFT.md).

---

## Adopt in Existing C++ Projects (No Coroutine Rewrite Required)

Existing C++ systems (`NuRaft`, `LevelDB`, `RocksDB`, `braft`, `SQLite` VFS) rarely use C++20 coroutines internally. DetLoom provides both **coroutine** and **synchronous / callback** integration seams:

- **Timers & Background Workers** → `Scheduler::schedule_host_after(host, delay, cb)` + `cancel_event(id)` (honors `pause_host`/`resume_host` gray failures and `crash`/`restart`).
- **Synchronous Storage Interfaces** (`log_store`, `Env`, `VFS`) → `HostDisk::write_file_sync` / `pwrite_sync` / `append_sync` / `fsync_sync` / `rename_file_sync` / `read_file_sync` backed by DetLoom's crash-consistent `VirtualDisk` (page cache, crash rollback, torn writes, `crash_reorder_rate`).
- **Network & RPC** → `UdpSocket` / `TcpStream` / `rpc::send_rpc` with partitions, one-way cuts, heavy-tail `LatencyDistribution`, reordering, and automatic SVG trace arrows.
- **Jepsen-Style Chaos & Shrinking** → `FaultAction::PartitionGroup` + `shrink_fault_schedule` (`ddmin`) shrinks multi-node failure schedules down to minimal atomic quorum cuts.
- **Single Umbrella Header** → `#include "detloom/detloom.hpp"`.

---

## Core Capabilities

| Module | What it provides |
| --- | --- |
| **Virtual Time & Coroutines** (`time.hpp`, `scheduler.hpp`, `task.hpp`, `async.hpp`) | Deterministic `(time_ns, seq)` scheduler with `cancel_event`, per-host clock drift/jumps, `pause_host`/`resume_host`, `Task` / `ValueTask<T>`, `Channel<T>`, `Notify`, `CancellationToken`, and claim-guarded `when_any`. |
| **PRNG & Tail Latency** (`rng.hpp`) | SplitMix64 + Xoshiro256\*\* with `Rng::fork(tag)` and libm-free integer `LatencyDistribution` (bit-identical across GCC, Clang, AppleClang, and MSVC). |
| **Virtual Network & RPC** (`network.hpp`, `tcp.hpp`, `rpc.hpp`) | Per-directed-link FIFO bandwidth queueing, UDP (drop/dup/reorder/partition), TCP (backpressure, half-close, crash `RST`), and length-prefixed `rpc::send_rpc` / `rpc::recv_rpc`. |
| **Crash-Consistent Disk** (`disk.hpp`) | Per-host persistent `VirtualDisk` surviving `crash()`/`restart()` with async **and** `*_sync` APIs, page cache, `fsync`, dirty-extent torn writes, `crash_reorder_rate`, `bit_rot_rate`, `IoError`, and `NoSpace`. |
| **Oracles, Chaos & Shrinking** (`linearizability.hpp`, `chaos.hpp`, `profiles.hpp`, `sim.hpp`) | Per-key KV `LinearizabilityChecker` (`Put`/`Get`/`Cas`), `FaultSchedule` with `PartitionGroup` + `ddmin` shrinker, Swarm profiles, multi-core `run_campaign`, and `mark_reached`/`expect_sometimes` coverage assertions. |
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
- `-DDETLOOM_BUILD_NURAFT_SHOWCASE=ON` — fetches unmodified `eBay/NuRaft` via `FetchContent` and builds `nuraft_dst_showcase` (off by default to keep core offline/zero-dep).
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

python3 tools/render_trace.py wal_fail.jsonl -o wal_fail.html
python3 tools/trace_diff.py trace_a.jsonl trace_b.jsonl --context 3
```
