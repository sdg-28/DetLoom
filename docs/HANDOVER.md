# DetLoom Project Handover Document

- **Project**: DetLoom (Zero-Dependency C++20 Deterministic Simulation Testing Library)
- **Local Path**: `D:\Workspace\SimLoom`
- **Status**: **v1.2.0 (released 2026-12-28) + upstream follow-up + post-release NuRaft failpoint seam** — Three unmodified real-world C/C++ production systems (`eBay/NuRaft @ 063bb93e` + [`eBay/NuRaft#695`](https://github.com/eBay/NuRaft/issues/695) 3-layer TCP closure + community alternative patch independently verified (`N8`/`N16` eliminated on our repros, Linux ASan+UBSan, real Asio TCP, upstream CTest/runtests with Asio runtests ASan-only; not merged upstream) + upstream PR [`eBay/NuRaft#699`](https://github.com/eBay/NuRaft/pull/699) open + [`#553`](https://github.com/eBay/NuRaft/issues/553) split-brain `ddmin 12 -> 2`, `google/leveldb 1.23 @ 99b3c03b` + `snapshot-mvcc`, `SQLite 3.49.1` + 3-conn WAL MVCC + `pragma-chaos` + upstream `OP_Checkpoint`/`PRAGMA table_list` bug reproduced standalone on SQLite 3.49.1 & 3.55.0) verified across Linux GCC Release, ASan+UBSan, Clang, and Windows MSVC `/W4 /WX`; v1.2.0 adds deterministic failpoints/buggify and `FaultSchedule` JSON persistence; post-release adds the first production showcase adapter failpoint seam (`nuraft.rpc.deliver`, `--failpoint`).
- **Last Updated**: 2026-12-28

## Current working tree

- **2026-12-28 post-v1.2.0 — NuRaft failpoint seam (first slice of v1.3.0 direction)**:
  - Unmodified NuRaft adapter now evaluates `DETLOOM_FAILPOINT("nuraft.rpc.deliver")` in its host peer-RPC receive loop before `server->deliver_rpc(*req)`. On fire it drops that arriving request, records trace note `FAILPOINT nuraft.rpc.deliver drop <type>`, and the core records coverage milestone `failpoint:nuraft.rpc.deliver`; the sender recovers through the existing 65ms RPC timeout/retry path. No upstream source changes; no hook in `VirtualDiskLogStore::flush` because upstream config-entry flush failure calls `system_exit(N21_log_flush_failed)`.
  - Added header-only `showcase/common/failpoint_cli.hpp` (`FailpointCliSpec`, `parse_failpoint_spec`, `to_failpoint_config`) and repeatable NuRaft `--failpoint name[:prob[:max_fires]]` (defaults `prob=1.0`, `max_fires=1`; `0` = unlimited). Configured points with `prob > 0` auto-add `expect_sometimes("failpoint:<name>")`, so unwired/mistyped names become `INCONCLUSIVE`; default-off output/fingerprints are byte-identical and `Failpoints fired:` prints only when configured. Malformed specs/duplicate names exit 2.
  - Verified example: `--mode replay --seed 10 --nodes 3 --duration-ms 2000 --failpoint nuraft.rpc.deliver:1.0:1` → `[REPLAY MATCH]`, fingerprint `0xa8144756373f08e5`, `Failpoints fired: nuraft.rpc.deliver=1`; same option in `--mode chaos --seed 10 --seeds 1 --nodes 3 --duration-ms 2000 --no-shrink` passes with one fire.
  - Tests: `tests/test_failpoint.cpp` 12 → **13 scenarios** (adds evaluated-but-inactive disabled/prob-0/capped fingerprint + host-RNG identity); `showcase/nuraft/check_cli.cmake` adds malformed/duplicate spec checks and replay/campaign failpoint assertions (pinned fp under libstdc++). Local Windows MinGW GCC 15.2.0 + Ninja Release `-DDETLOOM_WERROR=ON`: core CTest **10/10**, NuRaft + LevelDB **16/16**, SQLite **13/13**. Linux/macOS/MSVC not rerun locally (portable standard C++20/CMake only; CI covers). External Round 8 research verified failpoint prior art and NuRaft timeout/retry source paths; scope limited to a single peer-RPC drop.
  - Size delta vs `608a062` (code/build files excluding docs/README/CHANGELOG): 66 → 67 files, 21,626 → 21,871 lines (+245), 853,556 → 864,001 bytes (+10,445).
- **2026-12-28 v1.2.0 additions**:
  - **Failpoint / Buggify registry (`include/detloom/failpoint.hpp`, header-only)**: `FailpointConfig{enabled, probability, max_fires}`, `FailpointRegistry`, `Sim::set_failpoint`/`clear_failpoints`, free helpers `detloom::failpoint::should_fire/triggered/fire_count`, and `DETLOOM_FAILPOINT(name)`. Sampling uses an independent `Rng` stream forked from the seed (`"failpoint"`), never consuming `root_rng_`; a per-thread `std::shared_ptr<BindingState>` stack (single binding-stack definition in `src/sim.cpp`) makes sequential/LIFO/non-LIFO heap and cross-thread destruction memory-safe (no dangling-pointer dereference; recommended contract is same-thread construction/destruction); each fire records `mark_reached("failpoint:<name>")`. Covered by `tests/test_failpoint.cpp` (13 scenarios as of post-release 2026-12-28; 12 at v1.2.0 release) and `examples/failpoint_demo.cpp` (seed 42: retry 6, recovery 1, TraceHash `0xddb758877252ab49`, repeated runs MATCH). Documented in `docs/INTEGRATION_GUIDE.md` §5.
  - **`FaultSchedule` JSON persistence**: `FaultSchedule::to_json()` / `from_json(json, &error)` (schema `version: 1`, deterministic 2-space output, strict parser) plus `save_fault_schedule()` / `load_fault_schedule()` in `include/detloom/chaos.hpp` / `src/chaos.cpp`; round-trip/replay-equivalence tests appended to `tests/test_chaos_shrink.cpp` (9 scenarios total).
  - **`eBay/NuRaft#695` upstream follow-up (`docs/UPSTREAM_695_FIX_VERIFICATION.md`)**: community contributor `budspencersp` (not a maintainer) independently confirmed both fatal exits on `063bb93e` and posted a use-site clamp alternative in [`issuecomment-8132664832`](https://github.com/eBay/NuRaft/issues/695#issuecomment-8132664832) (2026-12-27, not maintainer-endorsed, not merged). DetLoom independently verified it on scratch copies: Windows MinGW and Linux GCC 13.3 native `n8`/`n16` survive (exit 0 vs baseline abort); Windows DST full matrix (Seed 2 `127/22`, 25/25 `3201/447`, 50/50 `6807/543`; baseline Seed 2 `39/6` fp `0x172ac283ea1e68d9`, Seed 48 fp `0xc2cbdca9aa94da34`; controls unchanged) plus Linux ASan+UBSan retained logs matching baseline Seed 2, patched Seed 2/25/50, and patched `chaos` Seed 10; real Asio TCP freshly compiled with ASan+UBSan (baseline fatal `-8`/`-16` → patched survives, no sanitizer reports); upstream NuRaft `ctest` 11/11 (Release and ASan+UBSan, no-Asio) and `./runtests.sh` 17 binaries (Debug, Asio, ASan-only); residual join/snapshot paths audited and disclosed. Patch archived as provenance only at `showcase/nuraft/patches/upstream-695-community-alt.patch` (not wired into any build). **PR [`eBay/NuRaft#699`](https://github.com/eBay/NuRaft/pull/699) opened 2026-12-28** (`fix-695-next-log-idx-clamp`, commits `af92f4a` authored by `budspencersp` + `7473381` regression test, 4 files +217/-0; open, not merged/approved).
  - **Documentation corrections**: stale LOC estimates (`README`, `CASE_STUDY_NURAFT`, `CASE_STUDY_SQLITE`, `TECHNICAL_POSTMORTEM`, `CHANGELOG`), FetchContent path `_deps/upstream_nuraft-src`, `RELEASE_NOTES_v1.1.0` CI run references, inventory entries, and the erroneous “10/10 CI jobs on `6068995`” note (now correctly citing 14/14 green on run #21 `51887955638` @ `53315a3`).
- **Unmodified `eBay/NuRaft` Integration Showcase (`showcase/nuraft/`)**: Fetches upstream `eBay/NuRaft @ 063bb93e5d56200e75209c7651de39e44bfc2694` verbatim via `FetchContent` (`GIT_SHALLOW FALSE`, `-DDETLOOM_BUILD_NURAFT_SHOWCASE=ON`), wiring `global_mgr`, `delayed_task_scheduler`, `rpc_client_factory`/`rpc_listener`, `log_store`/`state_mgr`, and KV `state_machine` (~1,600 LOC adapter + ~1,100 LOC CLI runner) into DetLoom's single-threaded scheduler and `VirtualDisk`. Deterministically observes and replays a `RaftStateMachineSafety` violation on Seed 10 (`log_idx=217`, `7743.38 ms`, fingerprint `0x2c1cd5137c909e7d`, `ddmin` `23 -> 18` events) and an injected `missing-fsync` durability fault on Seed 4 (`log_idx=98`, `6101.55 ms`, fingerprint `0xa671b8e8f63e15e5`). Documented with calibrated scope and modeling assumptions in `README.md` and `docs/CASE_STUDY_NURAFT.md`.
- **Core DX Additions for Real C++ Codebases**:
  - Added synchronous `VirtualDisk` / `HostDisk` APIs (`write_file_sync`, `append_sync`, `pwrite_sync`, `pread_sync`, `ftruncate_sync`, `read_file_sync`, `fsync_sync`, `fsync_all_sync`, `remove_file_sync`, `rename_file_sync`) with host-liveness checks on `HostDisk` so crashed hosts cannot mutate disk state via stale handles.
  - Added atomic `FaultAction::PartitionGroup` + `ChaosConfig::group_partition_weight` (`param` bit 0 = `oneway`, bit 1 = `keep_existing`, CSV whitespace trimming, full `describe()` output).
  - Added umbrella header `include/detloom/detloom.hpp`.
- **2026-12-23 Phase 1 Credibility Hardening**:
  - `showcase/nuraft/nuraft_dst_showcase.cpp`: Empty workloads return `INCONCLUSIVE` (exit 1, even with `--expect-bug`); `--expect-bug` strictly requires `RaftStateMachineSafety:`; separated `[INVARIANT VIOLATION IN SIMULATION]`, `[INJECTED DURABILITY FAULT]`, and `AdapterError`; strict `std::from_chars` parsing with overflow bounds (`seed_start + num_seeds - 1`, `duration_ms * 1e6`, `nodes < INT32_MAX`); strengthened replay verification (`fingerprint + violation + timestamp + inconclusive + post-ddmin replay`, labeled `[REPLAY MATCH]`); checked `write_jsonl()` return values.
  - `showcase/nuraft/nuraft_detloom_adapter.hpp`: Checked all `VirtualDisk` write/fsync/rename return values and NuRaft `system_exit()` into a dedicated `AdapterError` invariant; flushed `.tmp` unlink tombstones via `fsync_sync(tmp)` after atomic rename; replaced pointer-keyed `std::map` iteration in `DetLoomTimerScheduler` with deterministic integer sequence keys; switched `DetLoomGlobalMgr::slots_` to `std::unordered_map`; cancelled and purged crashed-host outbound entries in `env->inflight_rpcs` inside `NodeCleanup`.
  - `showcase/nuraft/CMakeLists.txt` & `showcase/nuraft/check_cli.cmake`: Pinned full 40-char commit hash with `GIT_SHALLOW FALSE` and `SOURCE_SUBDIR detloom-no-upstream-build`; added `detloom_nuraft_cli` negative test suite covering invalid args, overflows, `INCONCLUSIVE` + `--expect-bug`, trace-write failures, `missing-fsync`, `ddmin` shrinking, JSONL validation, and `libstdc++`-scoped cross-OS fingerprint assertions (accounting for upstream NuRaft's `std::unordered_map<int32, ptr<peer>> peers_` bucket ordering across STLs).
  - `.github/workflows/ci.yml`: Added 3-way `nuraft-showcase` CI matrix (`Ubuntu GCC Release`, `Ubuntu GCC ASan+UBSan`, `Windows MSVC Release`) running `detloom_nuraft_cli` and `detloom_nuraft_showcase`.
  - `include/detloom/disk.hpp`, `include/detloom/chaos.hpp`, `src/chaos.cpp`, `tests/test_disk.cpp`, `tests/test_chaos_shrink.cpp`: Added `HostDisk::*_sync` liveness guards, `PartitionGroup` `keep_existing` description and CSV trimming, and corresponding unit tests.
  - `README.md` & `docs/CASE_STUDY_NURAFT.md`: Updated verified fingerprints (`0x2c1cd5137c909e7d` / `0xa671b8e8f63e15e5`), accurate LOC counts, and calibrated claims to match directly verified evidence and simulation modeling assumptions.
- **Core Engine Baseline (Pre-Showcase)**:
  - Fixed TCP compilation and regression tests, immediate callback release on `cancel_event`, nested `Task`/`ValueTask` cancellation propagation, `run_for`/`run_until`/`run_and_finalize` separation, saturated deadline arithmetic, dirty-extent torn writes, imported history ordering, and CLI/determinism checks.

### Local regression baselines

Windows Release, Ninja, warnings treated as errors. As of v1.2.0, CTest covers nine C++ test executables (`detloom_core`, `detloom_tcp`, `detloom_disk`, `detloom_chaos_shrink`, `detloom_pause_campaign`, `detloom_rpc_profiles`, `detloom_async_lin`, `detloom_boundaries`, `detloom_failpoint`) plus the `detloom_cli` suite; see “Local verification (2026-12-28)” at the end. (Earlier snapshots below retain their historical “54 C++ cases / eight executables” counts; the `v2.3.0`/`v2.3.1` headings are pre-v1.0 session labels, not current release identifiers.) A standalone CMake consumer starting at C++17 compiled as C++20 using the installed target.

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

- `CMakeLists.txt`: CMake 3.16+ C++20 static library, `target_compile_features(detloom PUBLIC cxx_std_20)`, `DETLOOM_WERROR`, `DETLOOM_SANITIZERS`, `DETLOOM_BUILD_TESTS`, `DETLOOM_BUILD_EXAMPLES`, `DETLOOM_BUILD_NURAFT_SHOWCASE`, `DETLOOM_BUILD_LEVELDB_SHOWCASE`, `DETLOOM_BUILD_SQLITE_SHOWCASE`, `detloom::detloom` alias + install config
- `cmake/DetLoomConfig.cmake.in`: CMake package config template
- `.github/workflows/ci.yml`: Ubuntu (GCC/Clang + ASan/UBSan consumer + NuRaft, LevelDB, and SQLite showcase jobs), Windows (MSVC), macOS CI matrix
- `README.md`: Architecture overview, NuRaft, LevelDB & SQLite showcases, non-coroutine adoption guide, CMake options, CLI demo usage
- `docs/CASE_STUDY_NURAFT.md`: Full NuRaft root-cause write-up, `eBay/NuRaft#695` (`N8`/`N16`), dynamic membership chaos, determinism traps, modeling notes, `ddmin` output, and verdict classification
- `docs/CASE_STUDY_LEVELDB.md`: LevelDB crash-consistency fuzzer architecture, prefix-atomic oracle, modeling boundaries, and `VirtualDisk` POSIX rename findings
- `docs/CASE_STUDY_SQLITE.md`: SQLite 3.49.1 `sqlite3_vfs` architecture, `FULL` vs `EXTRA` directory-unlink durability analysis, 200-seed `DELETE`+`WAL` metrics, and modeling boundaries
- `docs/INTEGRATION_GUIDE.md`: Practical guide for adopting DetLoom in existing C/C++ systems (integration seams, 5 determinism traps, crash-consistent storage checklist, `ddmin_shrink<T>`, failpoints/buggify §5, and CI hygiene)
- `docs/UPSTREAM_695_FIX_VERIFICATION.md`: Independent verification of the community alternative patch for `eBay/NuRaft#695` (baseline vs patched tables, reproduction commands, not-verified limits)
- `docs/RELEASE_NOTES_v1.2.0.md`, `docs/RELEASE_NOTES_v1.1.0.md`, `docs/TECHNICAL_POSTMORTEM.md`
- `docs/HANDOVER.md`: This handover document
- `include/detloom/`:
  - `detloom.hpp` (umbrella header)
  - `framed_storage.hpp` (reusable FNV-1a framed atomic storage + `FaultClassification` helper)
  - `time.hpp`, `rng.hpp`, `task.hpp` (`CancelHookSlot`, `Task`, `ValueTask<T>`), `scheduler.hpp` (`cancel_event`), `trace.hpp` (FNV-1a payload hashing)
  - `network.hpp` (UDP + exact bandwidth math + link FIFO queueing), `tcp.hpp` (TCP), `rpc.hpp` (symmetric framed RPC + truncated EOF detection)
  - `disk.hpp` (`VirtualDisk` + `HostDisk` async & liveness-guarded `*_sync` APIs, paired POSIX `atomic_rename`, dirty-extent torn writes, O(1) append), `chaos.hpp` (`FaultAction::PartitionGroup`, `FaultSchedule` JSON `to_json`/`from_json`/`save_fault_schedule`/`load_fault_schedule`, generic `ddmin_shrink<T>`, Chaos + `shrink_fault_schedule`), `failpoint.hpp` (`FailpointRegistry`, `FailpointConfig`, `DETLOOM_FAILPOINT`), `profiles.hpp` (FaultProfile + Swarm + `try_load_seed_corpus`)
  - `async.hpp` (`Channel`, `Notify`, `CancellationToken`, claim-guarded cancellation-safe `when_any`)
  - `linearizability.hpp` (`LinearizabilityChecker` + `LinearizabilityStatus`), `sim.hpp` (`Sim` + `RunStatus` + `DeterminismStatus` + `HostContext` + Campaign)
- `src/`: `sim.cpp`, `tcp.cpp`, `disk.cpp`, `chaos.cpp`, `profiles.cpp`, `linearizability.cpp`
- `showcase/nuraft/`: `CMakeLists.txt`, `nuraft_detloom_adapter.hpp`, `nuraft_dst_showcase.cpp`, `storage_test.cpp`, `native_pr657_repro.cxx`, `native_pr657_asio_repro.cxx`, `check_cli.cmake`, `patches/upstream-695-community-alt.patch` (provenance record only; not wired into any build target)
- `showcase/leveldb/`: `CMakeLists.txt`, `disk_env.hpp`, `recovery.cpp`, `crash_fuzz.cpp`, `check_cli.cmake`
- `showcase/sqlite/`: `CMakeLists.txt`, `sqlite_vfs.hpp`, `sqlite_crash_fuzz.cpp`, `native_wal_checkpoint_repro.cpp`, `check_cli.cmake`
- `tests/`: `test_core.cpp`, `test_tcp.cpp`, `test_disk.cpp`, `test_chaos_shrink.cpp`, `test_pause_campaign.cpp`, `test_rpc_profiles.cpp`, `test_async_lin.cpp`, `test_boundaries.cpp`, `test_failpoint.cpp`, `check_cli.cmake`
- `examples/`: `demo_args.hpp`, `raft_election_demo.cpp`, `replicated_kv_demo.cpp`, `io_adapter_demo.cpp`, `linearizability_kv_demo.cpp`, `failpoint_demo.cpp`
- `tools/`: `trace_viewer.html`, `render_trace.py`, `trace_diff.py`

## Build, Test, and Run Commands

```powershell
# Windows (CLion bundled MinGW GCC 15.2.0 + CMake 4.3.1 + Ninja)
cd D:\Workspace\SimLoom
$env:PATH = "D:\programs\CLion\bin\mingw\bin;D:\programs\CLion\bin\cmake\win\x64\bin;D:\programs\CLion\bin\ninja\win\x64;$env:PATH"
cmake -S . -B build-mingw -G Ninja -DCMAKE_BUILD_TYPE=Release -DDETLOOM_WERROR=ON
cmake --build build-mingw --clean-first
ctest --test-dir build-mingw --output-on-failure
cmake --install build-mingw --prefix build-mingw\install

# Unmodified eBay/NuRaft Showcase
cmake -S . -B build-nuraft -G Ninja -DCMAKE_BUILD_TYPE=Release -DDETLOOM_WERROR=ON -DDETLOOM_BUILD_NURAFT_SHOWCASE=ON
cmake --build build-nuraft --target nuraft_dst_showcase
ctest --test-dir build-nuraft -R detloom_nuraft_showcase --output-on-failure
.\build-nuraft\showcase\nuraft\nuraft_dst_showcase.exe --mode chaos --seeds 25 --threads 2 --trace-out nuraft_seed10.jsonl

# Built-in Demos
.\build-mingw\raft_election_demo.exe --seeds 500 --threads 4
.\build-mingw\replicated_kv_demo.exe --seeds 40 --inject-missing-fsync
.\build-mingw\io_adapter_demo.exe
.\build-mingw\linearizability_kv_demo.exe --seeds 1000 --threads 4
.\build-mingw\linearizability_kv_demo.exe --seeds 40 --inject-stale-read --trace-out lin_failure_trace.jsonl
.\build-mingw\linearizability_kv_demo.exe --seeds 350 --threads 4 --inject-stale-read --all-seeds
```

## LevelDB crash-consistency & automated fuzzer milestone

See [`docs/CASE_STUDY_LEVELDB.md`](CASE_STUDY_LEVELDB.md) and the [build commands](../README.md#leveldb-crash-consistency--automated-fuzzing). The opt-in target pins unmodified Google LevelDB 1.23 (`99b3c03b3284f5886f9ef9a4ef703d57373e61be`, `GIT_SHALLOW FALSE`, `-fno-sanitize=vptr` under UBSan + `-fno-rtti`).

- `leveldb_recovery` (`detloom_leveldb_recovery`): targeted WAL tear (8 seeds, 2 crash/reopen cycles), injected missing WAL sync, and 15 compaction/MANIFEST/CURRENT crash cuts.
- `leveldb_crash_fuzz` (`detloom_leveldb_cli`, `detloom_leveldb_fuzz`): randomized `Put`/`Delete`/`WriteBatch`/`CompactRange`/live-crash/`op_seq`-cut generator + sound prefix-atomic oracle + full-outcome `[REPLAY MATCH]` + `detloom::ddmin_shrink` workload shrinker + JSONL trace export + `INCONCLUSIVE` guards + injected `missing-wal-sync` and `missing-dir-sync` negative controls.
- **2026-12-24 Adversarial Review Fixes & Stage 3 Deduplication**:
  - `include/detloom/disk.hpp`, `src/disk.cpp`, `tests/test_disk.cpp`: Cleared `atomic_rename` / `rename_source` (default-initialized to `std::nullopt` for `-Werror=missing-field-initializers`) on subsequent `append_sync` / `pwrite_sync` / `ftruncate_sync` writes; paired atomic rename `(new_path, old_path)` crash resolution in `on_host_crash()` so `crash_reorder_rate > 0` never unlinks `old_path` while rolling back `new_path`; added `test_virtual_disk_atomic_rename_pair_and_subsequent_write`.
  - `include/detloom/chaos.hpp`, `src/chaos.cpp`, `showcase/leveldb/crash_fuzz.cpp`: Extracted reusable header-only `detloom::ddmin_shrink<T>` template and deduplicated both `shrink_fault_schedule` and `shrink_workload` onto it.
  - `showcase/leveldb/crash_fuzz.cpp`: Strengthened `[REPLAY MATCH]` via `RunOutcome::matches_outcome()` (checking all counters + violation + step) and printed `TraceHash`, cleared `captured_cuts` at the start of each `Compact` epoch so `CrashAtOpSeq` never gets stuck on stale cuts, and removed the redundant double `DB::Open` on `advance_live == true`.
  - `docs/CASE_STUDY_LEVELDB.md` & `README.md`: Added symmetric LevelDB case study documenting scope, prefix-atomic oracle, verified 200-seed results (2,268 crashes, 1,222 compactions, 486 `op_seq` cuts, 562 torn WALs, 543 unsynced rollbacks; `missing-wal-sync` `25 -> 2` ops in 27 trials), and `VirtualDisk` POSIX rename findings.
- **2026-12-24 Post-`300db29` Review & Stage 3 Follow-Up** (pending local rebuild & CTest):
  - `tests/test_chaos_shrink.cpp`: Added direct unit test `test_generic_ddmin_shrink_template` covering multi-element 1-minimality (`64 -> 3`), `try_empty = true/false`, and empty/1-element edge cases.
  - `showcase/leveldb/recovery.cpp`: Enabled `torn_write_rate = 1.0` on compaction crash cuts so `table-append-*` and `manifest-append-*` cuts exercise torn unflushed `.ldb`/`MANIFEST` tails.
  - `docs/INTEGRATION_GUIDE.md` & `README.md`: Added practical third-party C++ adoption guide distilling NuRaft and LevelDB integration lessons.

- **2026-12-24 NuRaft Logical Snapshots, `NuRaftFatalExit` Interception & Upstream `RECEIVING_SNAPSHOT` (`N8` / `N16`) Discovery**:
  - `showcase/nuraft/nuraft_detloom_adapter.hpp`: Implemented single-file atomic `snapshot.bin` persistence (`FramedStorage` with bool return), multi-object `read_logical_snp_obj` / `save_logical_snp_obj` / `apply_snapshot` / `create_snapshot` / `last_snapshot` on `KvStateMachine` (strictly gated on `snapshot_distance > 0` so existing `chaos`/`replay`/`missing-fsync` fingerprints remain untouched), atomic rollback-safe `VirtualDiskLogStore::compact()`, heartbeat reset on `install_snapshot_request`, `ClusterEnv::canonical_kv_at()` + `RaftSnapshotSafety`, and exception-based interception (`NuRaftSystemExitException`) of `VirtualDiskStateMgr::system_exit()` into a first-class `NuRaftFatalExit` invariant (bypassing upstream `_sys_exit(-1)` without modifying NuRaft).
  - `showcase/nuraft/nuraft_dst_showcase.cpp`: Added `--mode snapshot-chaos`, `--snapshot-distance`, `--disk-io-error-rate`, and `--disk-enospc-rate`, registered `NuRaftFatalExit` and `RaftSnapshotSafety`, and verified `snapshot-chaos` Seed 2 hits `NuRaftFatalExit: node n2 invoked system_exit(-8): N8: Peer's lastLogIndex is too large.` (`3065.80 ms`, fingerprint `0x172ac283ea1e68d9`, `ddmin 13 -> 4` pure partition/heal events in 14 trials); persisted staging chunks in `snapshot_staging.bin` to eliminate mid-snapshot restart false positives (`seed=12` `N12`).
  - **Independent Native `eBay/NuRaft` Verification (Zero DetLoom)**: Traced the `N8` crash to [eBay/NuRaft PR #657](https://github.com/eBay/NuRaft/pull/657) (`18aa1fb2`, `handle_append_entries.cxx:1360-1362`) and uncovered a companion `N16_snapshot_for_peer_not_found` crash at `handle_snapshot_sync.cxx:118-131`. Both reproduced deterministically on unmodified `eBay/NuRaft @ 063bb93e` using NuRaft's native `FakeNetwork` + `inmem_log_store` + `TestSm` + `TestMgr`.
  - `showcase/nuraft/storage_test.cpp` & `showcase/nuraft/check_cli.cmake`: Added unit tests for snapshots, `ENOSPC`, and `system_exit()` trapping, plus `snapshot-chaos` Seed 2 (`N8` + `13 -> 4` `ddmin`) CLI regression assertions.
- **2026-12-25 Reusable `framed_storage.hpp`, NuRaft Membership Chaos, SQLite 3.49.1 VFS Showcase & Upstream `#695`**:
  - Filed upstream issue [`eBay/NuRaft#695`](https://github.com/eBay/NuRaft/issues/695) with zero-DetLoom `FakeNetwork` reproducer (`showcase/nuraft/native_pr657_repro.cxx`), and verified the 2-file candidate fix locally on a scratch NuRaft copy (both `N8` and `N16` survive and resume `offset 0 -> 1 -> 2` snapshot sync).
  - Extracted reusable header-only `include/detloom/framed_storage.hpp` (`fnv1a_64`, `frame_payload`/`unframe_payload`, `write_framed_file`/`read_framed_file`, `FaultClassification`), refactored `showcase/nuraft/nuraft_detloom_adapter.hpp` onto it, and fixed `VirtualDiskLogStore::flush()` to surface prior `ENOSPC` persistence failures.
  - Added `--mode membership-chaos` (`add_srv`/`remove_srv`, `skip_initial_election_timeout` for fresh joiners, operational `N3_removed_from_cluster` & non-fatal `N22_unrecoverable_isolation` handling): 180-seed scans across `snapshot-distance=0/10` passed 180/180 (738 adds, 401 removes, 0 false positives), while `max_append_size=100` Seed 13 independently reproduced `#695` `N8` (`2729.65 ms`, `0x722478f137b2c989`).
  - Verified the 14-job CI matrix green on `53315a3` (run #21 `51887955638`; this corrects an earlier mistaken “10/10 jobs on `6068995`” note — `6068995` was commit prefix, not a run ID, and its run #16 failed during runner acquisition).
  - Added third unmodified real-world showcase `showcase/sqlite/` (`SQLite 3.49.1` official amalgamation, SHA-256 `6cebd1d8...`, `DetLoomSqliteVfs` over `VirtualDisk` with per-handle `xLock`/`xShmLock` contention semantics, `DELETE` + `WAL` + 3-connection `wal-mvcc` modes, volatile `-shm` recovery, `sqlite3_randomness(0, 0)` deterministic PRNG reset, `PRAGMA synchronous = EXTRA`, `dead_process` post-crash teardown guard, nested crash-during-recovery double power loss, and transient `ENOSPC` / `SQLITE_FULL` rollback atomicity). Verified 200/200 single-conn seeds + 100/100 3-conn WAL MVCC seeds (689 snapshots, 1,545 isolation checks, 705 crashes under active read-marks) + `missing-sync` `ddmin` shrink in both modes.
  - Added Jepsen-style `LinearizabilityChecker` modes (`--mode linearizability` & `--mode stale-read`) to `showcase/nuraft/`: verified 100/100 quorum-linearizable seeds (3,246 `Put`, 3,961 `Get`, 2,051 `CAS` ops) and deterministic `stale-read` detection + `ddmin` shrink (`10 -> 1` single partition event on Seed 7, `0xfb51b651cd1e6aff`) on unmodified `eBay/NuRaft`.
  - Added standalone real-TCP Asio reproducer `showcase/nuraft/native_pr657_asio_repro.cxx` (`nuraft::raft_launcher` + `nuraft::asio_service` over `127.0.0.1:21101..21103` real OS threads): independently confirmed both `N8` (`exit_code=-8`) and `N16` (`exit_code=-16`) fatal Leader crashes on unmodified `eBay/NuRaft @ 063bb93e` over real kernel TCP sockets.
  - Added `--mode snapshot-mvcc` to `showcase/leveldb/crash_fuzz.cpp`: verified 100/100 seeds covering 530 overlapping `GetSnapshot()` pins and 1,575 `verify_checksums=true` MVCC isolation checks across 516 `CompactRange` runs and 545 crashes.

## Local verification (2026-12-24)

- Clean combined Release build (`-DDETLOOM_WERROR=ON`, MinGW GCC 15.2.0 + Ninja): 0 warnings across Core + LevelDB + NuRaft; **15/15 CTest suites passed** (including `detloom_nuraft_storage`, `detloom_nuraft_cli` with `snapshot-chaos` Seed 2 pin, and `detloom_nuraft_showcase`).

## Local verification (2026-12-28, v1.2.0)

- Clean core Release build (`-DDETLOOM_WERROR=ON`, MinGW GCC 15.2.0 + CMake 4.3.1 + Ninja, `build-review/`): all 35 targets compiled with **0 warnings / 0 errors**; `ctest` **10/10** passed (`detloom_core`, `detloom_tcp`, `detloom_disk`, `detloom_chaos_shrink`, `detloom_pause_campaign`, `detloom_rpc_profiles`, `detloom_async_lin`, `detloom_boundaries`, `detloom_failpoint`, `detloom_cli`).
- `detloom_failpoint`: 13/13 scenarios passed as of post-release update (12 at v1.2.0 release; added evaluated-but-inactive disabled/prob-0/capped fingerprint and host-RNG identity); `detloom_chaos_shrink`: 9 tests passed (all 10 `FaultAction`s round-trip, `INT64_MIN/MAX`, 40+ malformed inputs, replay fingerprint equivalence).
- Post-release NuRaft failpoint integration (2026-12-28): core CTest **10/10**, NuRaft + LevelDB showcase CTest **16/16** (incl. new malformed/duplicate `--failpoint` CLI checks and failpoint replay/campaign coverage assertions), SQLite showcase CTest **13/13**; `detloom_failpoint.exe` 13/13; default-off NuRaft Seed 10 replay fingerprint unchanged; failpoint-enabled replay `0xa8144756373f08e5` `[REPLAY MATCH]` with `nuraft.rpc.deliver=1` fire. Verified on Windows MinGW GCC 15.2.0 + Ninja Release `-DDETLOOM_WERROR=ON`; Linux/macOS/MSVC not rerun locally. Code/build files excluding docs/README/CHANGELOG: 66 → 67 files, 21,626 → 21,871 lines (+245), 853,556 → 864,001 bytes (+10,445). External evidence report: `.../agents/s_000qOMuLvVO/artifacts/round8_failpoint_nuraft_verification.md` (20.4 KB; 4+ prior-art sources, NuRaft source line checks, upstream state unchanged).
- `failpoint_demo` (seed 42) run twice: retry 6, recovery 1, TraceHash `0xddb758877252ab49` both runs (`MATCH`).
- `eBay/NuRaft#695` community alternative patch verified on scratch copy and PR branch: Windows MinGW and Linux GCC 13.3 downstream/upstream results in `docs/UPSTREAM_695_FIX_VERIFICATION.md`; PR [`eBay/NuRaft#699`](https://github.com/eBay/NuRaft/pull/699) opened 2026-12-28 (commits `af92f4a`, `7473381`), issue comment `8137036091` updated with Linux/ASan/Asio/upstream-suite evidence and residual-path disclosures.
- GitHub Actions CI matrix is unchanged at 14 jobs (5 core/build jobs + 3 showcases × 3 platform/sanitizer configs); see the Actions run for the v1.2.0 tag commit for the latest platform status. The NuRaft PR #699 has its own upstream CI/check status independent of DetLoom CI.
- Repository slimming (2026-12-28): shared CLI/helper extraction (code/build files: -37 lines / -1,399 LF bytes; full tracked text tree: 79 files / 23,283 lines, with audit/status docs additions offsetting code trims; no public API, core source, CLI semantics, or test-coverage changes); clean `-DDETLOOM_WERROR=ON` core build and CTest **10/10**, NuRaft + LevelDB showcase **16/16**, SQLite showcase **13/13**; `failpoint_demo` (`0xddb758877252ab49`), NuRaft Seed 10, LevelDB Seed 1, and SQLite Seed 1 outputs match baseline; 7 obsolete gitignored build dirs removed (-259.4 MB). See `CHANGELOG.md` `[Unreleased]`.
- Upstream recheck (2026-12-28): SQLite bug-forum thread `db14d43b0e38` still `Awaiting Moderator Approval` (0 replies); `eBay/NuRaft#695/#699/#553` unchanged with no maintainer response; no external action required.
