# Changelog

All notable changes to **DetLoom** are documented here.

## [Unreleased] — 2026-12-28

### Post-v1.2.0 — Unmodified NuRaft Failpoint Integration (First Slice of v1.3.0 Direction)
- **First DetLoom production showcase adapter wired to the failpoint API:** `showcase/nuraft/nuraft_detloom_adapter.hpp` evaluates `DETLOOM_FAILPOINT("nuraft.rpc.deliver")` in the host peer-RPC receive loop before `server->deliver_rpc(*req)`. When it fires, one arriving peer request is dropped, a `FAILPOINT nuraft.rpc.deliver drop <type>` trace note is recorded, and the core automatically emits coverage milestone `failpoint:nuraft.rpc.deliver`; the sender recovers through the existing 65ms RPC timeout/retry path. No upstream NuRaft source is modified, and we intentionally do not hook `VirtualDiskLogStore::flush` (config-entry flush failure triggers upstream `system_exit(N21_log_flush_failed)`).
- **Reusable CLI parser + runner wiring:** added header-only `showcase/common/failpoint_cli.hpp` (`FailpointCliSpec`, `parse_failpoint_spec`, `to_failpoint_config`) with strict syntax `name[:prob[:max_fires]]` (defaults `prob=1.0`, `max_fires=1`; `0` = unlimited; names `[A-Za-z0-9_.-]{1,128}`; finite probability in `[0,1]`). `nuraft_dst_showcase` gains repeatable `--failpoint`; configured points are registered with `Sim::set_failpoint`, any point with `prob > 0` adds `expect_sometimes("failpoint:<name>")` (unwired/typo names make campaigns `INCONCLUSIVE`), and `Failpoints fired:` lines appear only when configured so default-off output/fingerprints stay byte-identical. Malformed specs and duplicate names exit 2.
- **Deterministic replay verified:** `--mode replay --seed 10 --nodes 3 --duration-ms 2000 --failpoint nuraft.rpc.deliver:1.0:1` reports `[REPLAY MATCH]`, fingerprint `0xa8144756373f08e5`, and `Failpoints fired: nuraft.rpc.deliver=1`; chaos campaign with the same option passes with the same one fire.
- **Tests:** `tests/test_failpoint.cpp` expanded 12 → **13 scenarios** with evaluated-but-inactive (disabled, probability 0, capped after one random fire) fingerprint and host-RNG identity; `showcase/nuraft/check_cli.cmake` adds malformed-spec/duplicate negative checks, a pinned libstdc++ replay fingerprint check, and replay/campaign `Failpoints fired` assertions.
- **Verification (local Windows MinGW GCC 15.2.0 + Ninja Release `-DDETLOOM_WERROR=ON`):** core CTest **10/10**, NuRaft + LevelDB showcase CTest **16/16**, SQLite showcase CTest **13/13**; `detloom_failpoint` 13/13; default-off replay fingerprints unchanged. Linux/macOS/MSVC were not rerun locally (changes are portable standard C++20/CLI parsing; CI covers them); scope is a single peer-RPC drop, not long-lived sync/join/leave or permanent-loss survival.
- **Size delta vs `608a062` (code/build files excluding `docs/`, `README.md`, `CHANGELOG.md`):** 66 → 67 files, 21,626 → 21,871 lines (+245), 853,556 → 864,001 bytes (+10,445).

### Repository Slimming — No Public API / CLI / Fingerprint Changes
- **Baseline (HEAD `37c84ef`):** 77 tracked text files / 23,308 LF-normalized lines / 1,050,491 bytes; clean Release core (`-DDETLOOM_WERROR=ON`) 35 targets, CTest **10/10**; showcase CTest **16/16** (NuRaft + LevelDB + core) and **13/13** (SQLite + core).
- **Shared code extraction:** added `showcase/common/cli_helpers.hpp` (strict integer parsing + KV diff summary), deduplicating `showcase/leveldb/crash_fuzz.cpp`, `showcase/sqlite/sqlite_crash_fuzz.cpp`, and `showcase/nuraft/nuraft_dst_showcase.cpp`; added `cmake/DetLoomCliCheck.cmake` and reduced the four `check_cli.cmake` harnesses (`tests/`, `showcase/{leveldb,nuraft,sqlite}/`) to thin macros preserving timeouts, exit-code/trace assertions, and output variables.
- **Docs information architecture:** merged the duplicated 2026-12-25 `eBay/NuRaft#695` / `framed_storage` / membership-chaos entry in `docs/HANDOVER.md` without dropping unique facts, marked the `v2.3.0`/`v2.3.1` headings as pre-v1.0 session labels, and refreshed the SQLite upstream status recheck in `docs/UPSTREAM_SQLITE_WAL_CHECKPOINT_BUG.md`.
- **After (code/build files only, excluding docs):** 66 files / 21,626 lines (-37, -0.17%) / 853,556 bytes (-1,399, -0.16%); **full tracked text tree incl. docs:** 79 files / 23,283 lines (-25, -0.11%) / 1,052,321 bytes (+1,830, +0.17%, audit/status docs additions outweigh code trims). Core library and executables byte-size unchanged; showcase runner binaries +969 to +1,314 bytes from shared-header metadata; local disk cleanup removed 7 obsolete gitignored build directories (-259.4 MB) while retaining baseline/regression evidence.
- **Regression after slimming:** core clean build Werror, CTest **10/10**; NuRaft + LevelDB showcase CTest **16/16**; SQLite showcase CTest **13/13**; `failpoint_demo`, NuRaft Seed 10, LevelDB Seed 1, and SQLite Seed 1 outputs match baseline exactly (`0xddb758877252ab49` for `failpoint_demo`; NuRaft CLI replay fingerprints included in CTest).

### Upstream Follow-Up Recheck — 2026-12-28
- **SQLite Bug Forum thread `db14d43b0e38`:** still `Awaiting Moderator Approval`, 0 replies, no duplicate report; no public follow-up possible while moderation is pending.
- **`eBay/NuRaft#695` / PR `#699` / `#553`:** unchanged since previous check — `#695` Open (2 comments, no maintainer reply), `#699` Open/mergeable/blocked with 2 commits and 0 reviews/check-runs, `#553` 4 comments with our evidence comment visible and no maintainer reply; no new external action required.

### Upstream Bug Report — SQLite `wal_checkpoint` after fresh WAL switch
- **Reported to official SQLite Bug Forum:** [thread `db14d43b0e38`](https://sqlite.org/bugs/forumpost/db14d43b0e38de4c10c87e5b4c236c560d9b006d879d34073ecf92c7403b7f17) (2026-12-28 07:49 UTC, anonymous guest post; state `Awaiting Moderator Approval`). Self-contained Markdown report with 3-line SQL repro, root cause, C API control, and disclosed environment (Windows x64, official 3.55.0 CLI + MinGW GCC 15.2.0; Linux/MSVC not tested).
- **Evidence strengthened:** added `PRAGMA wal_checkpoint(NOOP)` to `showcase/sqlite/native_wal_checkpoint_repro.cpp` (8/8 `SQLITE_LOCKED` trigger/mode cases + single-DB self-block vs C API control); verified all five modes with the official SQLite 3.55.0 Windows CLI on a fresh DB; CTest passes.
- **Docs:** added `docs/UPSTREAM_SQLITE_WAL_CHECKPOINT_BUG.md`; refined root-cause wording and line references in `docs/CASE_STUDY_SQLITE.md` and `docs/TECHNICAL_POSTMORTEM.md`.

### Upstream Follow-Up — `eBay/NuRaft#699`
- **Pull request opened:** [`eBay/NuRaft#699`](https://github.com/eBay/NuRaft/pull/699) (`sdg-28:fix-695-next-log-idx-clamp` → `eBay/NuRaft:master` at `063bb93e`), 2 commits, 4 files, +217/-0; open, not merged.
  - `af92f4a` — clamp peer `next_log_idx` in `create_append_entries_req()` (`src/handle_append_entries.cxx` +8; author `budspencersp`).
  - `7473381` — deterministic regression test `tests/unit/next_log_idx_clamp_test.cxx` (n8/n16 `FakeNetwork` scenarios; baseline fails `captured == -8` / `-16`, patched passes 2/2), registered in `tests/CMakeLists.txt` and `scripts/test/runtests.sh`.
- **Expanded verification (Windows MinGW GCC 15.2 + Ubuntu 24.04 GCC 13.3.0):**
  - Upstream NuRaft suite on Linux: `ctest` 11/11 (Release, no-Asio), `ctest` 11/11 under ASan+UBSan (RelWithDebInfo, no-Asio), and `./runtests.sh` all 17 binaries (Debug, Asio-enabled, ASan-only). New test passes 2/2 under Release/ASan/ASan+UBSan (Release and ASan repeated 3x) and fails 0/2 (`-8`/`-16`) on baseline (3x); Windows MinGW standalone test passes 2/2 patched, fails 0/2 baseline.
  - Real Asio TCP harness on Linux (fresh compile with `-fsanitize=address,undefined` against baseline and patched NuRaft builds; `ldd`/`nm` sanitizer evidence archived): baseline leader S3 fatal exit `-8` (n8) / `-16` (n16) (runner exit 255); patched exits 0 `[SURVIVED]` with no ASan/UBSan runtime reports.
  - DetLoom DST: Windows full matrix and Linux RelWithDebInfo ASan+UBSan retained logs. Linux logs reproduce baseline Seed 2 `39/6` (`0x172ac283ea1e68d9`), patched Seed 2 `127/22`, patched 25/25 (`3201/447`), patched 50/50 at `--max-append-size 100` (`6807/543`), and patched `chaos` Seed 10 (`0x2c1cd5137c909e7d`). Windows additionally covers baseline Seed 2/48 (`39/6`, `0x172ac283ea1e68d9`; 48 seeds 47 pass/1 fail, `0xc2cbdca9aa94da34`, `6448/517`), baseline 25-seed stop at Seed 2 (`166/20`), and baseline/patched controls unchanged (`chaos` 9 pass/1 fail Seed 10; `membership-chaos` 25/25, `2236/313`).
  - `next_log_idx` read/write audit: patch covers `handle_append_entries.cxx:492/501`; residual unbounded join/snapshot paths (`handle_join_leave.cxx:369`, `handle_snapshot_sync.cxx:390/422`, `handle_join_leave.cxx:444-445`, `handle_append_entries.cxx:1234-1236`) and `snp == nilptr` boundary are disclosed in PR #699 and `docs/UPSTREAM_695_FIX_VERIFICATION.md`.
- **Issue comment updated:** [comment 8137036091](https://github.com/eBay/NuRaft/issues/695#issuecomment-8137036091) rewritten with PR link, Linux/ASan/Asio/upstream-suite evidence, audit residual paths, and explicit non-coverage caveats.
- **Round 4 follow-up (2026-12-28):** residual `next_log_idx` paths re-audited with `FakeNetwork` experiments (no new fatal/crash; join-snapshot N16 unreachable under compaction invariant; declined-snapshot write-back is a defense gap; `next_idx=0` underflow unreachable with compliant `inmem_log_store`, crafted response yields `UINT64_MAX` but no crash). Fresh Seed 41 `transfer-chaos` log archived for NuRaft#553 under `docs/evidence/nuraft_553_seed41_transfer_chaos.log` and [evidence comment 8139279596](https://github.com/eBay/NuRaft/issues/553#issuecomment-8139279596) posted; `docs/CASE_STUDY_NURAFT.md` and `docs/UPSTREAM_695_FIX_VERIFICATION.md` updated.
- **Docs updated:** `docs/UPSTREAM_695_FIX_VERIFICATION.md`, `docs/CASE_STUDY_NURAFT.md`, `docs/HANDOVER.md`, `README.md`.

## [1.2.0] — 2026-12-28

### Core Library Additions
- **Deterministic Failpoint / Buggify Registry (`include/detloom/failpoint.hpp`, header-only, zero dependencies)**:
  - Code-internal named fault points (`sim.set_failpoint(...)`, `detloom::failpoint::should_fire(...)`, `DETLOOM_FAILPOINT(name)`) for error-handling, retry, and recovery branches in real SUT adapters — complementing boundary-level chaos/disk/network faults.
  - Per-`Sim` `FailpointRegistry` with `enabled` / `probability` (NaN → 0, clamped to `[0, 1]`) / `max_fires` (`0` = unlimited), sampled from an independent seed-derived RNG stream (`fork("failpoint")`) that never consumes `root_rng()`; existing traces and fingerprints are unchanged when unused.
  - Per-thread binding stack of `std::shared_ptr<failpoint_detail::BindingState>` (single definition in `src/sim.cpp`): each `Sim` pushes its binding on construction and removes it on destruction from any stack position; expired states are gated by an `alive` flag before touching Sim members, so sequential, nested (LIFO), non-LIFO heap, and cross-thread destruction are memory-safe (no dangling-pointer dereference). Callable only from the simulation thread. Documented contract: construct and destroy a `Sim` on the same thread; helpers on unbound/expired bindings return `false` / `0`.
  - Each fire records the coverage milestone `failpoint:<name>`, usable with `expect_sometimes` / `coverage_counts`.
  - New tests (`tests/test_failpoint.cpp`, 12 scenarios incl. non-LIFO and cross-thread destruction), self-checking `examples/failpoint_demo.cpp` (seed 42: retry 6, recovery 1, TraceHash `0xddb758877252ab49`), and `docs/INTEGRATION_GUIDE.md` §5.
- **`FaultSchedule` JSON Persistence (`include/detloom/chaos.hpp`, `src/chaos.cpp`)**:
  - `FaultSchedule::to_json()` / `FaultSchedule::from_json()` (schema `version: 1`, deterministic 2-space output, locale-independent) and `save_fault_schedule()` / `load_fault_schedule()`.
  - Strict, dependency-free parser rejects malformed/truncated input, trailing garbage or second documents, duplicate/unknown fields, wrong types, negative `at_ns`, integer overflow, `+`/exponent numerics, invalid escapes/surrogates, and unknown actions; accepts arbitrary field order and exact UTF-8 byte content.
  - Round-trip fidelity covered for all 10 `FaultAction` kinds, `INT64_MIN`/`INT64_MAX`, empty schedules, 40+ malformed inputs, and end-to-end replay equivalence (same seed + loaded schedule ⇒ identical trace fingerprint/event count).

### Upstream Verification — `eBay/NuRaft#695`
- **Community confirmation:** On 2026-12-27, a community contributor (`budspencersp`, not a maintainer) independently confirmed both `N8`/`N16` fatal Leader exits on pinned `063bb93e`, noted that a store-site-only clamp is insufficient (`handle_install_snapshot_resp()` stores declined-snapshot indices too), and posted an alternative use-site clamp in `create_append_entries_req` — [issuecomment-8132664832](https://github.com/eBay/NuRaft/issues/695#issuecomment-8132664832).
- **Independent verification:** Applying that community patch to a scratch copy of pinned `063bb93e` makes both native `FakeNetwork` cases survive (`[SURVIVED]`, exit 0) and clears the DST `snapshot-chaos` failures (Seed 2; 25/25 seeds; 50/50 seeds at `--max-append-size 100`), while control runs (`chaos` Seed 10 `RaftStateMachineSafety`, fingerprint `0x2c1cd5137c909e7d`; `membership-chaos` 25/25) are bit-identical to baseline. See `docs/UPSTREAM_695_FIX_VERIFICATION.md`.
- The proposal is committed only as a provenance record (`showcase/nuraft/patches/upstream-695-community-alt.patch`), is **not** wired into any build target, and is **not merged upstream** as of 2026-12-28 (NuRaft `master` HEAD remains `063bb93e`).

### Documentation & Verification Corrections
- Corrected stale claims found by an independent fact-check pass: adapter/runner/SQLite VFS LOC estimates in `README.md`, `docs/CASE_STUDY_NURAFT.md`, `docs/CASE_STUDY_SQLITE.md`, `docs/TECHNICAL_POSTMORTEM.md`, `docs/HANDOVER.md`, `CHANGELOG.md`; FetchContent path `_deps/upstream_nuraft-src`; CI run references in `docs/RELEASE_NOTES_v1.1.0.md`; `docs/HANDOVER.md` inventory (added `native_pr657_asio_repro.cxx`, `native_wal_checkpoint_repro.cpp`) and CI verification note.
- Added `docs/RELEASE_NOTES_v1.2.0.md` and `docs/UPSTREAM_695_FIX_VERIFICATION.md`.
- Verified locally on Windows MinGW GCC 15.2.0 + Ninja + `-DDETLOOM_WERROR=ON`: 0 warnings, CTest 10/10 targets passed (9 C++ test executables + CLI suite), `failpoint_demo` bit-identical across runs.

## [1.1.0] — 2026-12-25

### Real-World Unmodified System Integrations (3 Production C/C++ Targets, All CI-Green)
- **`eBay/NuRaft` (`063bb93e5d56200e75209c7651de39e44bfc2694`) — Distributed Raft Consensus (`showcase/nuraft/`)**:
  - Single-threaded deterministic adapter (`DetLoomGlobalMgr`, `DetLoomTimerScheduler`, `DetLoomRpcEndpoint`, `VirtualDiskLogStore`, `KvStateMachine`) with zero patches to upstream NuRaft.
  - Deterministic reproduction, `[REPLAY MATCH]`, `ddmin` shrinking, and JSONL trace export for a `RaftStateMachineSafety` conflict on Seed 10 (`log_idx=217`, `0x2c1cd5137c909e7d`), related to [ClickHouse #134150](https://github.com/ClickHouse/ClickHouse/issues/134150).
  - Logical snapshot replication (`--mode snapshot-chaos`) and `NuRaftFatalExit` interception uncovered an unreported PR #657 `RECEIVING_SNAPSHOT` regression (`N8_peer_last_log_idx_too_large` & companion `N16_snapshot_for_peer_not_found`), independently reproduced in zero-DetLoom native `FakeNetwork` (`showcase/nuraft/native_pr657_repro.cxx`) and reported upstream in [`eBay/NuRaft#695`](https://github.com/eBay/NuRaft/issues/695).
  - Dynamic cluster membership chaos (`--mode membership-chaos`, `add_srv`/`remove_srv`, 180/180 seeds passing).
- **`google/leveldb` 1.23 (`99b3c03b3284f5886f9ef9a4ef703d57373e61be`) — LSM-Tree Storage (`showcase/leveldb/`)**:
  - `DiskEnv` (`EnvWrapper`) over `VirtualDisk` with targeted recovery (`leveldb_recovery`) and randomized crash-consistency fuzzer (`leveldb_crash_fuzz`: `Put`/`Delete`/`WriteBatch`/`CompactRange`/live crash/`op_seq` cuts, prefix-atomic oracle, `ddmin`, JSONL export).
  - 200/200 seeds passing (2,268 crashes, 1,222 compactions, 486 `op_seq` cuts, 562 torn WALs, 543 unsynced rollbacks) plus `missing-wal-sync` and `missing-dir-sync` negative controls.
- **`SQLite 3.49.1` Amalgamation (SHA-256 verified) — B-Tree Relational SQL (`showcase/sqlite/`)**:
  - ~500 LOC single-threaded deterministic `sqlite3_vfs` (`DetLoomSqliteVfs`) over `VirtualDisk` covering page-level `pwrite`/`pread`/`ftruncate`/`fsync`/`remove` and volatile WAL `-shm` reconstruction.
  - 200/200 seeds passing across `DELETE` rollback journal and `WAL` modes (4,891 txns, 4,118 crashes, 1,364 mid-`COMMIT` cuts, 230 nested double crashes during recovery, 881 transient `ENOSPC` / `SQLITE_FULL` aborts, 1,449 torn writes), bit-exact `[REPLAY MATCH]`, and `missing-sync` `ddmin` negative controls.

### Core Library Improvements (`include/detloom/`, `src/`)
- **Synchronous `VirtualDisk` / `HostDisk` APIs**: Added liveness-guarded `*_sync` operations for non-coroutine C/C++ storage adapters.
- **POSIX Atomic Rename Crash Semantics**: Fixed `VirtualDisk::rename_file_sync()` / `on_host_crash()` to settle durable-source rename pairs `(new_path, old_path)` indivisibly under `crash_reorder_rate` and clear `atomic_rename` on subsequent mutations.
- **Reusable Adapter Building Blocks**:
  - Extracted header-only `detloom::ddmin_shrink<T>` in `include/detloom/chaos.hpp`.
  - Extracted `include/detloom/framed_storage.hpp` (FNV-1a framed atomic persistence + `FaultClassification`).
  - Added atomic `FaultAction::PartitionGroup` to `ChaosConfig`.
  - Added single umbrella header `include/detloom/detloom.hpp`.
- **Documentation & CI**:
  - Added `docs/CASE_STUDY_NURAFT.md`, `docs/CASE_STUDY_LEVELDB.md`, `docs/CASE_STUDY_SQLITE.md`, and `docs/INTEGRATION_GUIDE.md`.
  - Expanded GitHub Actions CI matrix across Linux (GCC Release, GCC ASan+UBSan, Clang), Windows (MSVC `/W4 /WX`), macOS (AppleClang), downstream `find_package(DetLoom REQUIRED)` consumer, and all three real-world showcases.

## [1.0.0] — 2026-12-23
- Initial zero-dependency C++20 deterministic simulation engine: virtual clock & `(time_ns, seq)` scheduler, SplitMix64 + Xoshiro256\*\* PRNG with libm-free integer latency distributions, virtual UDP/TCP/framed RPC network, crash-consistent `VirtualDisk`, cancellation-safe `when_any`, KV `LinearizabilityChecker`, `FaultSchedule` + `ddmin`, multi-threaded `run_campaign`, FNV-1a execution fingerprint, JSONL trace export, and offline HTML/SVG trace viewer & diff tools.
