# DetLoom v1.3.0 Release Notes

**Release date:** 2026-12-30  
**Tag:** `v1.3.0` (annotated tag object `8c39006a`; target commit `e06ebfcc`)  
**GitHub Release:** [DetLoom v1.3.0](https://github.com/sdg-28/DetLoom/releases/tag/v1.3.0) (id `503911809`; published 2026-12-30T12:40:15Z; non-draft, non-prerelease, latest)  
**Previous tag:** [`v1.2.0`](https://github.com/sdg-28/DetLoom/releases/tag/v1.2.0) (`60ab4ba`; annotated tag object `fd147a8`)

DetLoom is a zero-dependency C++20 Deterministic Simulation Testing (DST) library for running **existing, unmodified C/C++ distributed systems and storage engines** under deterministic network, disk, clock, and lifecycle faults. v1.3.0 makes deterministic code-internal failpoints usable across real production adapters — including a SUT-owned background OS thread — while keeping default-off traces, fingerprints, public APIs, and CLI modes unchanged.

---

## Highlights

### 1. Core failpoint API: registry, strict CLI parsing, and cross-thread binding

- **Failpoint registry (from v1.2.0):** `FailpointConfig{enabled, probability, max_fires}`, per-`Sim` `FailpointRegistry`, `Sim::set_failpoint` / `clear_failpoints`, `detloom::failpoint::should_fire/triggered/fire_count`, and `DETLOOM_FAILPOINT(name)`. Sampling uses an independent seed-derived RNG stream (`fork("failpoint")`), never consumes `root_rng()`, records coverage milestone `failpoint:<name>`, and returns `false` without drawing RNG or emitting trace events when disabled, probability 0, capped, unregistered, or unbound.
- **New auxiliary-thread binding API (additive):** RAII `detloom::FailpointThreadBinding` (`explicit FailpointThreadBinding(Sim&)`, default-constructible inactive guard, non-copyable/non-movable) and `Sim::bind_failpoints_to_current_thread()`. Constructing the guard on a SUT-owned OS thread pushes the Sim's `shared_ptr<BindingState>` onto that thread's thread-local stack; its destructor removes the same entry before thread exit.
- **Thread-safe binding/coverage lifecycle:** `failpoint_detail::BindingState` carries a `std::mutex` and `std::atomic<bool> alive`; `should_fire/triggered/fire_count` serialize per binding; `Sim::~Sim` takes the same mutex before clearing `alive`, so an in-flight evaluation on a bound worker either finishes before destruction or observes the inactive state. A guard outliving a destroyed `Sim` remains memory-safe. `mark_reached` / `expect_sometimes` / `unmet_sometimes` are protected by a `coverage_mutex_`; `set_failpoint` / `clear_failpoints` take the binding mutex.
- **Strict locale-independent CLI parser:** shared `parse_probability_strict` (`showcase/common/failpoint_cli.hpp`) accepts decimal/exponent forms (`0`, `1`, `0.5`, `.5`, `1.`, `1e0`) and rejects decimal commas, surrounding whitespace, signs, hex floats, `inf`/`nan`, trailing characters, and out-of-range values with exit 2. `--failpoint name[:prob[:max_fires]]` defaults to `prob=1.0`, `max_fires=1` (`0` = unlimited); registered points with `prob > 0` add `expect_sometimes("failpoint:<name>")` so mistyped/unwired names cannot silently pass.

### 2. Three unmodified real adapters wired to failpoints

All three showcase suites keep their existing default-off modes and fingerprints; `Failpoints fired:` output appears only when `--failpoint` is configured.

| Unmodified system | Failpoint and seam | Scenario / verified result (seed as noted) |
| --- | --- | --- |
| `eBay/NuRaft @ 063bb93e` | `nuraft.rpc.deliver` in the adapter's peer-RPC receive loop before `deliver_rpc`; one arriving request is dropped and recovered through the existing 65 ms retry path | `--mode replay --seed 10 --nodes 3 --duration-ms 2000 --failpoint nuraft.rpc.deliver:1.0:1` → `[REPLAY MATCH]`, `0xa8144756373f08e5`, `nuraft.rpc.deliver=1`; default-off Seed 10 output unchanged; unknown point `INCONCLUSIVE` |
| `SQLite 3.49.1` | `sqlite.vfs.sync` in `DetLoomSqliteVfs::xSync`; returns `SQLITE_IOERR_FSYNC` when armed | `--mode sync-failpoint --journal delete --seed 1 --failpoint sqlite.vfs.sync:1.0:1` → aborts=1, retries=1, crashes=1, `[REPLAY MATCH]`, `0x901b2d259edd854e`; WAL seed 2 → `0xd11e4acb6fa2be32`; default-off seed 1 → `0x952076ce676cc448`; unlimited `1.0:0` → `INCONCLUSIVE` (8 aborts, `0x32baf1260fc254bf`) |
| `google/leveldb 1.23 @ 99b3c03b` | `leveldb.compaction.write` in `DiskEnv::Writer::Append` only for `.ldb` appends on the bound background worker; returns `Status::IOError(path_)` | `--mode compaction-failpoint --seed 1 --failpoint leveldb.compaction.write:1.0:1` → `Synced writes: 2 | Failpoint aborts: 1 | Retry successes: 1 | Compactions: 2 | Crashes: 1 | Torn WALs: 0`, `[REPLAY MATCH]`, `0xf9109c6bab237596`; default-off seed 1 → `0xdf4d27a5e25d8c9d`; unlimited `1.0:0` → `INCONCLUSIVE` (2 fires, `0xb74b5a21dfcbccfb`); typo → `INCONCLUSIVE` (0 fires) |

**LevelDB scenario detail:** `DiskEnv(VirtualDisk&, Sim* = nullptr)` binds its FIFO worker thread at startup via `FailpointThreadBinding`. The self-checking `--mode compaction-failpoint` scenario (1) writes baseline `k0=v0` with `sync=true`; (2) arms configured points and calls `CompactRange(nullptr, nullptr)` to force a background `.ldb` write; (3) when the point fires, asserts a write probe `Put` is rejected specifically with `IOError` (sticky `bg_error_`); (4) closes the DB, captures a crash image of the `VirtualDisk` with torn/reorder fault configuration, reopens on a fresh `DiskEnv`, and verifies recovered KV equals `{k0:v0}`; (5) retries `CompactRange`, requiring an observed successful worker `.ldb` append, then writes `k1=v1` and verifies exact final KV. Trace records `failpoint_io` notes, `host_crash`, and `host_restart`; replay checks outcome counters/fire map and trace fingerprint. WAL/MANIFEST appends and WAL-recovery `.ldb` flushes on the opening thread do not touch the failpoint registry or RNG.

### 3. Other changes included since v1.2.0

- **Upstream work (no external status overclaim):** PR [`eBay/NuRaft#699`](https://github.com/eBay/NuRaft/pull/699) (community-proposed clamp for #695 plus deterministic regression test) is open, not merged, with no maintainer review; SQLite Bug Forum thread [`db14d43b0e38`](https://sqlite.org/bugs/forumpost/db14d43b0e38de4c10c87e5b4c236c560d9b006d879d34073ecf92c7403b7f17) is publicly visible `Status: Open` with 1 original post and 0 replies. No maintainer acceptance is assumed.
- **Repository slimming / docs:** shared `showcase/common/cli_helpers.hpp` and `cmake/DetLoomCliCheck.cmake` extraction removed duplication without changing public APIs, CLI mode semantics, or fingerprints; docs gained the roadmap and this release note.
- **Roadmap:** [`docs/ROADMAP.md`](ROADMAP.md) records post-v1.3.0 priorities (failpoint depth/guards, packaging hardening, potential fourth showcase, time-gated upstream follow-up).

---

## Compatibility and Upgrade Notes

- **API:** purely additive since v1.2.0: `FailpointThreadBinding`, `Sim::bind_failpoints_to_current_thread()`, and the thread-safe binding/coverage internals. No existing public signature was removed or changed. `FailpointThreadBinding` is non-copyable and non-movable; default-constructed guards are inactive.
- **Determinism:** existing scenarios that do not configure failpoints produce identical traces and fingerprints. Single bound worker + drained reads is deterministic; multiple bound threads concurrently evaluating the same `Sim` are memory-safe but RNG draw order follows OS scheduling and is not claimed bit-exact. Disabled/probability-0/capped evaluations draw no RNG. Raw registry/reference read views (`failpoints()`, `coverage_counts()`, `expected_sometimes()`, direct `fires()`/`snapshot()`) are unsynchronized and intended for quiescent workers.
- **Failpoint semantics:** evaluated per call (no implicit delay/hang/panic); `max_fires` counts fires within one `Sim` only; unknown points or unlimited faults still armed on retry return `INCONCLUSIVE` (exit 1), not a false pass. C++ registry `configure()` clamps invalid probabilities, whereas the CLI `--failpoint` parser strictly rejects invalid forms.
- **Build:** project version bumped `1.2.0` → `1.3.0` (`SameMajorVersion` CMake package compatibility); core remains zero external dependencies; showcases remain opt-in via `DETLOOM_BUILD_{NURAFT,LEVELDB,SQLITE}_SHOWCASE=ON`.
- **Tests:** `ctest` still runs 10 core targets (9 C++ executables including `detloom_failpoint` + `detloom_cli`); `tests/test_failpoint.cpp` now has 16 scenarios (12 at v1.2.0, 13 in the NuRaft slice, 16 after the auxiliary-thread additions).

## Verification Performed for This Release

Local (Windows, MinGW GCC 15.2.0, CMake/Ninja, Release, `-DDETLOOM_WERROR=ON`):

- Core CTest **10/10**; NuRaft + LevelDB showcase CTest **16/16**; SQLite showcase CTest **13/13**; `detloom_failpoint` **16/16**.
- Existing baselines byte-identical to saved references: NuRaft default Seed 10 stdout SHA-256 `F77803A66FC190CE2B0C91A00A4B51E3699D04A111AA601290CD90C1903F44E7` (578 B, fp `0x2c1cd5137c909e7d`); LevelDB Seed 1 SHA-256 `5FEC798F8FA17962C4F60249B3437566D8CD1060ED8D08475EAAA9FEDC31B744`; SQLite Seed 1 SHA-256 `AD9E6F6C0898DFA35E0F9851C46129C7860406FE9E939BCD1CAD7D9D83D39C6B`; `failpoint_demo` twice `0xddb758877252ab49`; NuRaft enabled replay `0xa8144756373f08e5`; SQLite DELETE sync-failpoint `0x901b2d259edd854e`.
- All five new LevelDB `compaction-failpoint` controls/flows match the table above, including default-off, bounded, probability 0, unknown-name, unlimited, scientific-notation `1e0:1`, and JSONL trace-event assertions in `showcase/leveldb/check_cli.cmake`.
- Independent adversarial review: **APPROVE**, 0 blockers (report `review_round11.md`, 2026-12-30; only non-blocking wording/process notes, none affecting release facts or code behavior).

GitHub Actions (14 jobs: core Ubuntu GCC Release/NDEBUG, Ubuntu GCC ASan+UBSan, Ubuntu Clang, Windows MSVC `/W4 /WX`, macOS AppleClang; NuRaft/SQLite showcase configs; LevelDB recovery matrix) ran on release commit `e06ebfc` via the `main` push (run #33, id `52751853720`; the workflow defines branch/PR/manual triggers, not a tag trigger, and tag `v1.3.0` points to the same commit). Result: **13/14 jobs succeeded; `macOS AppleClang (Release)` was cancelled before any steps** after queuing for ~15 minutes on both attempt 1 and API rerun attempt 2 (run conclusion `failure`; no code step failed). Pre-release run #31 (`52461872599` on `9336b20`, whose code is identical to the release commit apart from docs/CMake version) passed **14/14** including the same macOS job; docs-only run #32 (`52462698827` on `a9e45f6`) showed the same 13/14 cancellation pattern. Local Linux/macOS/MSVC builds were not rerun locally; CI covers them.

## Known Limitations / Not Verified

- **Failpoints are code-internal seam injections:** the failpoint lives in DetLoom's adapter/harness boundary (`nuraft_detloom_adapter.hpp`, `sqlite_vfs.hpp`, `DiskEnv`), never in patched upstream source. NuRaft coverage is a single peer-RPC drop (not long-lived sync/join/leave or permanent-loss survival). SQLite recovery is harness-driven: after `SQLITE_IOERR_FSYNC` the durable image may be pre- or post-transaction, the harness explicitly rolls back if still inside a transaction, and no claim is made that SQLite auto-rolls back active-connection fsync failures or is immune to all fsync-failure corruption paths (CuttleFS, USENIX ATC'20, documents counterexamples).
- **LevelDB failure model:** LevelDB 1.23 `bg_error_` is in-memory and fail-closed; reopening on a fresh `DiskEnv` is a new-instance retry, **not** online self-healing of the errored DB. A failed compaction output may leave an orphan `.ldb` because the compaction path does not call `env->RemoveFile` (unlike memtable-flush `BuildTable`), but the file was never added to the MANIFEST, so normal `DB::Open` reconstructs from MANIFEST + WAL and ignores it; no claim is made about `RepairDB` or arbitrary torn/orphan SSTs. `Torn WALs: 0` reflects the only pre-crash acknowledged write being already fsynced. Results are observations on modeled `VirtualDisk` traces, not a universal claim that LevelDB survives real fsync/write failures.
- **Concurrency/determinism:** multi-thread concurrent failpoint evaluations are memory-safe but scheduling-dependent in RNG draw order; reference/registry raw read views must be read after workers are quiescent. Raw `Sim` ownership still recommends same-thread construct/destruct.
- **Upstream status (rechecked 2026-12-30):** `eBay/NuRaft#695` Open, `#553` Open, PR `#699` Open/unmerged/blocked with no maintainer review; SQLite forum thread Open with 0 replies; pinned `eBay/NuRaft` master `063bb93e`, `google/leveldb 1.23` `99b3c03b`, SQLite `3.49.1`. No maintainer acceptance or timeline is assumed.
- `FaultSchedule` JSON parser limits remain as documented in v1.2.0 (fixed schema only, no raw UTF-8 validation, no `std::bad_alloc` guard). Historical campaign counts/fingerprints in README/case studies are run-time results from the cited commands; full long campaigns remain CI-gated rather than archived in-repository.

## Quick Start

```bash
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DDETLOOM_WERROR=ON
cmake --build build
ctest --test-dir build --output-on-failure
./build/failpoint_demo
```
