# DetLoom Project Handover Document

- **Project**: DetLoom (Zero-Dependency C++20 Deterministic Simulation Testing Library)
- **Local Path**: `D:\Workspace\SimLoom`
- **Status**: v1.0.0 (renamed from SimLoom to avoid collision with Python asyncio `simloom`), verified on Windows MinGW GCC 15.2.0 and Linux GCC 12.2.0 (Release, ASan/UBSan/LSan, TSan, C++23)
- **Last Updated**: 2026-12-23

## Current working tree

- Fixed TCP compilation and regression tests, including a temporary coroutine lambda whose captures did not survive suspension.
- A cancelled scheduler event now releases its callback immediately. Deferred callbacks retain their IDs across pause and resume. This changes some trace hashes because cancelled timeouts no longer keep old connections alive through a crash.
- Nested `Task` and `ValueTask` cancellation stops work after a suspended DetLoom awaiter. An RPC read waiting for its host to resume leaves buffered data available if a competing timeout wins. Reuse the decoder for retries after a partial read.
- Use `run_for` or `run_until` to advance incrementally and `run_and_finalize` for the last interval. Campaigns separate inconclusive results from both passes and counterexamples.
- Corrected torn writes on file recreation, oversized positional writes, the serialization delay boundary and aggregate initialization of `HistoryOp`.
- The demos validate numeric arguments. Failure to save a requested failure trace is an error. The linearizability demo honors `--all-seeds` and reports search limits separately.

- Deadline additions saturate. TCP checks host liveness before transmission and claims the final chunk before sending it. Cancellation can leave an already transmitted prefix.
- Extending a dirty file retains earlier dirty extents. Zero persisted bytes count as rollback. Rename and removal participate in I/O error injection.
- Imported histories leave unspecified within-tick order unknown. The KV demo records an operation only after connecting. The CLI test compares serial and parallel output instead of requiring a platform-specific count. Final invariants can report coverage through a mutable simulation reference.

### Local regression baselines

Windows Release, Ninja, warnings treated as errors. CTest covers 54 C++ cases across eight executables plus a CLI suite. A standalone CMake consumer starting at C++17 compiled as C++20 using the installed target.

| Scenario | Observed result |
| --- | --- |
| Raft, 500 seeds | 500 passed, coverage met |
| WAL, 40 seeds | 40 passed |
| WAL, missing fsync | Seed 2, 21 to 1 fault, 219 events, minimized hash `0xbb69065cd12bf64c` |
| I/O adapter | 60 pongs, hash `0x4d8d4df592ea5f1f` |
| Linearizability, 1,000 seeds | 866 passed, 134 empty, no violations or search limits |
| Stale reads, all 350 seeds, 1 and 4 threads | 278 passed, 44 violations, 28 empty, no search limits |
| Stale reads, all 1,000 seeds | 814 passed, 94 violations, 92 empty, no search limits |

The first stale-read failure is seed 14, original hash `0x626b3a6fbb2d14cd`. Its minimized trace contains 148 events and matches across one and four threads. Determinism checks replay the first seed and failures. They do not replay every passing seed.

### Linux verification (2026-12-23, GCC 12.2.0 / Debian x86_64)

All five environments below built with `-Wall -Wextra -Wpedantic -Wconversion -Wshadow -Werror` (0 warnings) and passed cleanly; every demo count, minimized schedule, and trace hash matched the Windows MinGW GCC 15.2.0 baselines above bit-for-bit:

- **Release (C++20, `-O2 -DNDEBUG`)**: All 8 C++ test suites (54 cases), all 15 `tests/check_cli.cmake`-equivalent CLI assertions, and all 7 demo scenarios passed (`replicated_kv_demo --inject-missing-fsync`: `0xbb69065cd12bf64c`, 219 events; `io_adapter_demo`: `0x4d8d4df592ea5f1f`, 60 pongs; `linearizability_kv_demo --inject-stale-read`: seed 14 `0x626b3a6fbb2d14cd`, 148 events, 1-thread vs 4-thread JSONL identical; `--seeds 350 --all-seeds`: 278 passed / 44 violations / 28 empty, 1-thread vs 4-thread stdout identical; `--seeds 1000 --all-seeds`: 814 passed / 94 violations / 92 empty).
- **ASan + UBSan + LSan (`-O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer`)**: All 8 test suites (54 cases) and all 4 demos passed with 0 errors and 0 memory leaks.
- **ThreadSanitizer (`-O1 -g -fsanitize=thread -fno-omit-frame-pointer`, `setarch -R`)**: `detloom_pause_campaign`, `detloom_boundaries`, `raft_election_demo --seeds 100 --threads 4` (100/100), and `linearizability_kv_demo --seeds 100 --threads 4 --inject-stale-read --all-seeds` (80 passed / 12 violations / 8 empty) passed with 0 data races.
- **Release (C++23, `-std=c++23 -O2 -DNDEBUG`)**: `libdetloom.a` and all 8 test suites (54 cases) compiled with 0 warnings and passed.
- **Python 3.11.2 trace tools**: `tools/render_trace.py` rendered the 219-event WAL failure trace (53,098-byte HTML); `tools/trace_diff.py` confirmed 1-thread vs 4-thread 148-event JSONL traces identical (`MATCH`).

## Historical changelog

The following results describe earlier source snapshots. Their counts and fingerprints are retained for context only.

### 2026-12-23 (v2.3.1 — Third-Party Review P0/P1/P2 Correctness Hardening)
- **P0-1 — Lossless Same-Tick `when_any` (`task.hpp`, `async.hpp`, `network.hpp`, `tcp.hpp`, `sim.hpp`, `sim.cpp`, `tcp.cpp`)**:
  - Replaced post-hoc cancellation with synchronous `RaceContext::try_claim` gating before consuming data/permits across `Channel::recv`, `UdpSocket::recv_from`, `TcpStream::read`/`write`, `TcpListener::accept`, `Notify::wait`, `CancellationToken::wait`, and `HostContext::sleep`, eliminating same-tick message loss in multi-consumer `when_any` races.
- **P0-2 & P0-3 — Final Invariants, RunStatus & Demo Coverage (`sim.hpp`, `sim.cpp`, `examples/linearizability_kv_demo.cpp`)**:
  - Fixed `Sim::run_until` / `Sim::run_for` skipping `check_invariants()` when advancing to `target_time` with no event at `target_time`; added `Sim::add_final_invariant()`, `Sim::check_final_invariants()`, and `Sim::RunStatus { Completed, Idle, InvariantViolation, EventBudgetExceeded }`.
  - Migrated `linearizability_kv_demo` to `sim.add_final_invariant(...)` to cover `[420ms, 450ms]`, added workload coverage reporting (`completed_puts`, `completed_gets`, `incomplete`, `seeds_with_rw`, `empty_seeds`), and added `--all-seeds`.
- **P1-1 — TCP Half-Close Write Unblocking (`tcp.cpp`)**:
  - `TcpStream::shutdown_write()` now wakes all backpressure-blocked `write()` waiters with partial bytes written and `TcpError::BrokenPipe` while keeping the read side open.
- **P1-2 — `ValueTask<T>` / `rpc::recv_rpc` Cancellation Propagation (`task.hpp`, `async.hpp`, `rpc.hpp`)**:
  - Wired `CancelHookSlot` propagation through `ValueTask<T>` and `rpc::recv_rpc` so losing `recv_rpc` branches in `when_any` synchronously unregister `TcpStream::read_waiter_` and allow immediate re-await.
- **P1-3 — Tri-State Campaign Determinism (`sim.hpp`, `sim.cpp`)**:
  - Added `DeterminismStatus { NotChecked, Matched, Mismatch }` and `determinism_checked_seeds`; `verify_determinism = false` no longer reports verified, and `CampaignResult::all_passed()` requires `seeds_run > 0`.
- **P1-4 — Trace Payload Content Hashes (`trace.hpp`, `disk.cpp`, `sim.cpp`, `tcp.cpp`)**:
  - Added deterministic FNV-1a 64-bit payload content hashes (`hash=...`) to `DiskWrite`, `NetSend`, and `TcpRecv` trace events.
  - Caught and fixed missing `h >>= 4;` shift in `TraceLog::hex_hash()` during verification.
- **P1-5 — Linearizability Same-Tick Ordering & Tri-State Status (`linearizability.hpp`, `linearizability.cpp`)**:
  - Ordered same-tick operations by `(time_ns, seq)` (`invoke_seq`/`complete_seq`), added tri-state `LinearizabilityStatus { Linearizable, Violated, Unknown }` (`hit_search_limit` -> `Unknown`), and rejected duplicate explicit `op.id` with `std::invalid_argument`.
- **P1-6 & Performance — Dirty-Extent Torn Writes & O(1) Append (`disk.hpp`, `disk.cpp`)**:
  - Tracked dirty extents for `pwrite` torn writes so untouched tail bytes are preserved and torn cuts align to file-offset (`r.offset + cut`) `cfg_.sector_size` boundaries; optimized `VirtualDisk::append()` to amortized O(1) in-place append on dirty cache entries.
- **Additional P1/P2 Fixes (`async.hpp`, `scheduler.hpp`, `rpc.hpp`, `profiles.hpp`, `profiles.cpp`, `CMakeLists.txt`, `examples/replicated_kv_demo.cpp`, `README.md`)**:
  - Auto-pruned dead-host callbacks in `CancellationToken`; added `Scheduler::cancel_event(EventId)` so cancelled `when_any` timers do not advance virtual time under `run_until_idle()`; marked truncated RPC EOF (`decoder.buffered_bytes() > 0`) as `protocol_error = true`; added `try_load_seed_corpus()` returning `std::optional<std::vector<uint64_t>>`; added `target_compile_features(detloom PUBLIC cxx_std_20)` and bumped `CMakeLists.txt` to `2.3.1`; checked `append`/`fsync` return values in `replicated_kv_demo.cpp`; added semantic scope notes in `README.md`.
- **Verified Build & Test Outcomes (Linux `g++ 12.2.0`)**:
  - **Release (`-std=c++20 -Wall -Wextra -Wpedantic -Wconversion -Wshadow -Werror -O2 -DNDEBUG -pthread`)**: 0 warnings; all 7 test suites PASS (`test_core` 6/6 `hash=0xc1039d4175aaeb42`, `test_tcp` 10/10, `test_disk` 2/2, `test_chaos_shrink` 2/2 `23 -> 1` in 8 trials, `test_pause_campaign` 5/5, `test_rpc_profiles` 3/3, `test_async_lin` 10/10) + v2.3.1 review regression suite PASS.
  - **Demos (Linux Release)**:
    - `raft_election_demo --seeds 50 --threads 2`: `50/50 | Determinism verified: YES | Coverage met: YES`
    - `replicated_kv_demo --seeds 40 --inject-missing-fsync`: Seed 2, `21 -> 1` (8 trials), `TraceHash: 0xf0590cee621c6a82 | Events: 224 | ReplayOK: YES`
    - `io_adapter_demo`: `Total pongs: 60 | TraceHash: 0x4d8d4df592ea5f1f`
    - `linearizability_kv_demo --seeds 60 --threads 2`: `60/60 | Determinism: YES (checked 1)`, `completed_puts=120 completed_gets=67 incomplete=266 seeds_with_rw=37 empty_seeds=6`
    - `linearizability_kv_demo --seeds 40 --inject-stale-read`: `13/14 | Determinism: YES (checked 2)`, Seed 14 (`ddmin 10 -> 0`, 2 trials), `TraceHash: 0xf0b38e1442f83210`
    - `linearizability_kv_demo --seeds 350 --threads 2 --inject-stale-read --all-seeds`: `Passed: 313/350 | Determinism: YES (checked 38)`, 37 violations detected, `completed_puts=775 completed_gets=490 incomplete=1631 seeds_with_rw=247 empty_seeds=28`
  - **ASan + UBSan + LSan (`-O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer -Werror`)**: `test_async_lin`, `test_tcp`, `test_disk`, `test_pause_campaign`, v2.3.1 review regressions, and `linearizability_kv_demo` (normal & `--inject-stale-read`, 20 seeds each) all PASS with **0 errors and 0 memory leaks**.

### 2026-12-23 (v2.3.0 — Cancellation-Safe `when_any`, Waiter Cleanup, Serialized WAL Demo & Doc Alignment)
- Introduced `CancelHookSlot` + `HasCancelHook` for built-in async waiters, `CancellationToken` timeout callback cleanup, `ValueTask<T>` null-handle guard, serialized WAL writer in `linearizability_kv_demo`, and MSVC `C4702` pre-flight fix. Verified bit-exact on Linux GCC 12.2.0 and Windows MinGW GCC 15.2.0.

## Asset Inventory

- `CMakeLists.txt`: CMake 3.16+ C++20 static library (v2.3.1), `target_compile_features(detloom PUBLIC cxx_std_20)`, `DETLOOM_WERROR`, `DETLOOM_SANITIZERS`, `DETLOOM_BUILD_TESTS`, `DETLOOM_BUILD_EXAMPLES`, `detloom::detloom` alias + install config
- `cmake/DetLoomConfig.cmake.in`: CMake package config template
- `.github/workflows/ci.yml`: Ubuntu (GCC/Clang + ASan/UBSan consumer), Windows (MSVC), macOS CI matrix
- `README.md`: Architecture overview, semantic scope notes, CMake options, CLI demo usage, coroutine lifetime note
- `docs/HANDOVER.md`: This handover document
- `include/detloom/`:
  - `time.hpp`, `rng.hpp`, `task.hpp` (`CancelHookSlot`, `Task`, `ValueTask<T>`), `scheduler.hpp` (`cancel_event`), `trace.hpp` (FNV-1a payload hashing)
  - `network.hpp` (UDP + exact bandwidth math + link FIFO queueing), `tcp.hpp` (TCP), `rpc.hpp` (symmetric framed RPC + truncated EOF detection)
  - `disk.hpp` (VirtualDisk with dirty-extent torn writes & O(1) append), `chaos.hpp` (Chaos + ddmin), `profiles.hpp` (FaultProfile + Swarm + `try_load_seed_corpus`)
  - `async.hpp` (`Channel`, `Notify`, `CancellationToken`, claim-guarded cancellation-safe `when_any`)
  - `linearizability.hpp` (`LinearizabilityChecker` + `LinearizabilityStatus`), `sim.hpp` (`Sim` + `RunStatus` + `DeterminismStatus` + `HostContext` + Campaign)
- `src/`: `sim.cpp`, `tcp.cpp`, `disk.cpp`, `chaos.cpp`, `profiles.cpp`, `linearizability.cpp`
- `tests/`: `test_core.cpp`, `test_tcp.cpp`, `test_disk.cpp`, `test_chaos_shrink.cpp`, `test_pause_campaign.cpp`, `test_rpc_profiles.cpp`, `test_async_lin.cpp`, `test_boundaries.cpp`, `check_cli.cmake`
- `examples/`: `demo_args.hpp`, `raft_election_demo.cpp`, `replicated_kv_demo.cpp`, `io_adapter_demo.cpp`, `linearizability_kv_demo.cpp`
- `tools/`: `trace_viewer.html`, `render_trace.py`, `trace_diff.py`

## Build, Test, and Run Commands

```powershell
# Windows (CLion bundled MinGW GCC 15.2.0 + CMake 4.3.1 + Ninja)
cd D:\Workspace\DetLoom
$env:PATH = "D:\programs\CLion\bin\mingw\bin;D:\programs\CLion\bin\cmake\win\x64\bin;D:\programs\CLion\bin\ninja\win\x64;$env:PATH"
cmake -S . -B build-mingw -G Ninja -DCMAKE_BUILD_TYPE=Release -DDETLOOM_WERROR=ON
cmake --build build-mingw --clean-first
ctest --test-dir build-mingw --output-on-failure
cmake --install build-mingw --prefix build-mingw\install

# Demos (compare with the current local baselines above)
.\build-mingw\raft_election_demo.exe --seeds 500 --threads 4
.\build-mingw\replicated_kv_demo.exe --seeds 40 --inject-missing-fsync
.\build-mingw\io_adapter_demo.exe
.\build-mingw\linearizability_kv_demo.exe --seeds 1000 --threads 4
.\build-mingw\linearizability_kv_demo.exe --seeds 40 --inject-stale-read --trace-out lin_failure_trace.jsonl
.\build-mingw\linearizability_kv_demo.exe --seeds 350 --threads 4 --inject-stale-read --all-seeds
```

## Remaining verification

Linux GCC 12.2.0 (Release C++20/C++23, ASan/UBSan/LSan, TSan) and Python 3.11 trace tools are verified and match the Windows MinGW GCC 15.2.0 baselines bit-for-bit. Remaining CI matrix targets to run via `.github/workflows/ci.yml`: Linux Clang, Linux CMake install/consumer check, Windows MSVC (`/W4 /WX`), and macOS AppleClang.
