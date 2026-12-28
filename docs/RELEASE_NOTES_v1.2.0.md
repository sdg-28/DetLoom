# DetLoom v1.2.0 Release Notes

**Release date:** 2026-12-28  
**Tag:** `v1.2.0`  
**Previous tag:** [`v1.1.0`](https://github.com/sdg-28/DetLoom/releases/tag/v1.1.0) (`e5b28d8`; feature work continued through `53315a3`)

DetLoom is a zero-dependency C++20 Deterministic Simulation Testing (DST) library for running **existing, unmodified C/C++ distributed systems and storage engines** under deterministic network, disk, clock, and lifecycle faults. v1.2.0 is the first tagged release that packages the complete three-system showcase set (unmodified `eBay/NuRaft`, `google/leveldb 1.23`, `SQLite 3.49.1`) together with new core testing primitives and an upstream fix-verification follow-up.

---

## Highlights

### 1. `eBay/NuRaft#695`: community confirmation and independent alternative-patch verification

- [`eBay/NuRaft#695`](https://github.com/eBay/NuRaft/issues/695) (filed 2026-12-25 by `sdg-28`) reports two fatal Leader exits — `N8_peer_last_log_idx_too_large` and companion `N16_snapshot_for_peer_not_found` — triggered when a Leader handles `RECEIVING_SNAPSHOT` from a follower with uncommitted tail logs.
- On 2026-12-27, a community contributor (`budspencersp`, not a maintainer) independently confirmed both exits on pinned commit `063bb93e` and posted an alternative use-site clamp in `create_append_entries_req` ([issuecomment-8132664832](https://github.com/eBay/NuRaft/issues/695#issuecomment-8132664832)). The contributor also notes that clamping only at index-store sites is insufficient because `handle_install_snapshot_resp()` stores declined-snapshot indices the same way.
- DetLoom independently applied that proposal to a scratch copy of unmodified `063bb93e` (Windows MinGW GCC 15.2.0, `-DDETLOOM_WERROR=ON`) and observed:

| Check | Baseline (unmodified `063bb93e`) | With community alternative patch (scratch copy) |
| --- | --- | --- |
| Native `FakeNetwork` repro `n8` | exit 3 (`abort()`), N8 fatal | exit 0, `[SURVIVED]`, snapshot install proceeds |
| Native `FakeNetwork` repro `n16` | exit 3 (`abort()`), N16 fatal | exit 0, `[SURVIVED]`, offset 1 → 2 |
| DST `--mode snapshot-chaos --seed 2 --seeds 1 --expect-bug` | N8 at `3065.80 ms`, fingerprint `0x172ac283ea1e68d9`, `[REPLAY MATCH]` | 1/1 passed, 127 snapshots created / 22 applied, no violation |
| DST `--mode snapshot-chaos --seeds 25 --threads 2 --no-shrink` | 2 seeds run: 1 passed / 1 failed (Seed 2 N8), exit 1 | **25/25 passed**, 3201 created / 447 applied, exit 0 |
| DST `--mode snapshot-chaos --max-append-size 100 --seeds 50 --threads 2 --no-shrink` | 48 seeds run: 47 passed / 1 failed (Seed 48 N8, fingerprint `0xc2cbdca9aa94da34`), exit 1 | **50/50 passed**, 6807 created / 543 applied, exit 0 |
| Control: `--mode chaos --seeds 25 --threads 2 --no-shrink --expect-bug` | Seed 10 `RaftStateMachineSafety` at `0x2c1cd5137c909e7d` | **identical** (same fingerprint) |
| Control: `--mode membership-chaos --seeds 25 --threads 2 --no-shrink` | 25/25 passed, 2236 created / 313 applied, +109 / −61 | **identical counts** |

- **Status:** the alternative patch is a community proposal. It is **not merged upstream** as of 2026-12-28 (NuRaft `master` HEAD is still `063bb93e`; no maintainer endorsement). Full evidence, commands, and not-verified items are in [`docs/UPSTREAM_695_FIX_VERIFICATION.md`](UPSTREAM_695_FIX_VERIFICATION.md); the patch is archived as a non-build provenance record at [`showcase/nuraft/patches/upstream-695-community-alt.patch`](../showcase/nuraft/patches/upstream-695-community-alt.patch). The pinned upstream source used by DetLoom builds is untouched.
- **Post-release follow-up (2026-12-28):** upstream PR [`eBay/NuRaft#699`](https://github.com/eBay/NuRaft/pull/699) was opened with the community clamp patch (authored by `budspencersp`) and a deterministic regression test; verification was extended to Linux GCC 13.3, Linux upstream `ctest` 11/11 under Release and ASan+UBSan (no-Asio), Asio-enabled `./runtests.sh` 17 binaries under ASan-only, and real Asio TCP under ASan+UBSan. See `CHANGELOG.md` `[Unreleased]` and the updated `docs/UPSTREAM_695_FIX_VERIFICATION.md`.

### 2. Deterministic Failpoint / Buggify registry (`include/detloom/failpoint.hpp`)

Code-internal named fault points (FoundationDB `BUGGIFY` / fail-rs `fail_point` style) complement DetLoom's boundary-level chaos, disk, and network faults:

```cpp
#include "detloom/detloom.hpp"

sim.set_failpoint("txn.commit.disk_full",
                  detloom::FailpointConfig{/*enabled=*/true, /*probability=*/1.0, /*max_fires=*/1});
sim.expect_sometimes("failpoint:txn.commit.disk_full");

// Inside a SUT adapter / host coroutine:
if (DETLOOM_FAILPOINT("txn.commit.disk_full")) {
    // recover the commit after a simulated one-off failure
}
```

- Per-`Sim` `FailpointRegistry` with `enabled`, `probability` (NaN → 0, values outside `[0, 1]` clamped), and `max_fires` (`0` = unlimited).
- Sampling uses an independent RNG stream forked from the Sim seed (`"failpoint"`), never `root_rng()`; traces and fingerprints are unchanged when failpoints are unused or unconfigured.
- Per-thread binding stack of `std::shared_ptr<failpoint_detail::BindingState>` (single definition in `src/sim.cpp`): sequential, nested (LIFO), non-LIFO heap, and cross-thread destruction are memory-safe — an expired binding is gated by its `alive` flag and never dereferences freed `Sim` members; helpers return `false`/`0` on unbound or expired bindings. Recommended contract: construct and destroy a `Sim` on the same thread; call failpoints from the simulation thread.
- Every fire records the coverage milestone `failpoint:<name>` for `expect_sometimes` / `coverage_counts` / `coverage_seeds`.
- New: `tests/test_failpoint.cpp` (12 scenarios incl. non-LIFO and cross-thread destruction), `examples/failpoint_demo.cpp` (seed 42: retry 6 fires, recovery 1 fire, TraceHash `0xddb758877252ab49`, repeated runs MATCH), and `docs/INTEGRATION_GUIDE.md` §5.

### 3. `FaultSchedule` JSON persistence for portable regression artifacts

- `FaultSchedule::to_json()` / `FaultSchedule::from_json(std::string_view, std::string* error = nullptr)` (schema `version: 1`, fixed 2-space formatting, locale-independent, trailing newline).
- `save_fault_schedule(path, schedule, &error)` / `load_fault_schedule(path, &error)`.
- Strict dependency-free parser rejects malformed/truncated JSON, trailing garbage or a second document, duplicate/unknown/missing fields, wrong types, negative `at_ns`, integer overflow, leading `+` / exponent numerics, invalid escapes / lone surrogates, and unknown actions; accepts field reordering and exact UTF-8 byte content.
- Tests cover all 10 `FaultAction` kinds (including `PartitionGroup` CSV/bitmask params), `INT64_MIN`/`INT64_MAX`, empty schedules, 40+ malformed inputs, and end-to-end replay equivalence: same seed + loaded schedule yields the same trace fingerprint and event count.

### 4. Documentation and verification corrections

- Corrected stale LOC estimates (NuRaft adapter ~1,600 LOC, CLI runner ~1,100 LOC, SQLite VFS ~500 LOC), the FetchContent path `_deps/upstream_nuraft-src`, `docs/RELEASE_NOTES_v1.1.0.md` CI run references (the earlier note cited a failed infrastructure run), and `docs/HANDOVER.md` inventory entries (`native_pr657_asio_repro.cxx`, `native_wal_checkpoint_repro.cpp`).
- Replaced the erroneous `docs/HANDOVER.md` “10/10 CI jobs green on `6068995`” note: the CI matrix has 14 jobs and the current baseline `53315a3` run #21 (`51887955638`) is 14/14 green.
- Added this release note and [`docs/UPSTREAM_695_FIX_VERIFICATION.md`](UPSTREAM_695_FIX_VERIFICATION.md).

---

## Compatibility and Upgrade Notes

- **API:** purely additive (`FailpointConfig`, `FailpointRegistry`, `Sim::set_failpoint`/`clear_failpoints`, `failpoint::should_fire/triggered/fire_count`, `DETLOOM_FAILPOINT`, `FaultSchedule::to_json`/`from_json`, `save_fault_schedule`/`load_fault_schedule`). No existing public signature was removed or changed.
- **Determinism:** existing scenarios that do not configure failpoints produce identical traces and fingerprints. `Sim` gains a destructor and thread-local binding bookkeeping, but no existing RNG stream is advanced.
- **Build:** project version bumped to `1.2.0`; zero external dependencies for the core library. Showcases remain opt-in via `DETLOOM_BUILD_{NURAFT,LEVELDB,SQLITE}_SHOWCASE=ON`.
- **Tests:** `ctest` now runs 10 targets: 9 C++ test executables (including `detloom_failpoint`) plus `detloom_cli`.

## Verification Performed for This Release

Local (Windows 10/11, MinGW GCC 15.2.0, CMake 4.3.1, Ninja, Release, `-DDETLOOM_WERROR=ON`):

- Core build: **35 targets, 0 warnings / 0 errors**; `ctest` **10/10 passed**.
- `detloom_failpoint`: 12/12 scenarios; `detloom_chaos_shrink`: 9 tests passed; `failpoint_demo` twice: `0xddb758877252ab49` (`MATCH`).
- `eBay/NuRaft#695` verification table above (native repro + DST campaigns + controls), rerun independently by an adversarial review pass before release.

GitHub Actions (Linux GCC Release, Ubuntu GCC ASan+UBSan, Ubuntu Clang, Windows MSVC `/W4 /WX`, macOS AppleClang, plus NuRaft/LevelDB/SQLite showcase jobs — 14 jobs total) runs on the `v1.2.0` tag commit; see the [Actions run history](https://github.com/sdg-28/DetLoom/actions) for platform-specific results.

## Known Limitations / Not Verified

- **`eBay/NuRaft#695` community patch coverage (v1.2.0 release + 2026-12-28 follow-up):**
  - **Covered:** Windows MinGW and Linux GCC 13.3 native `FakeNetwork` `n8`/`n16`; real Asio TCP on Linux (fresh ASan+UBSan compile); Windows DST `snapshot-chaos` full matrix and Linux ASan+UBSan retained logs (baseline Seed 2; patched Seed 2, 25 seeds, 50 seeds, patched `chaos` Seed 10); Linux upstream `ctest` 11/11 Release and 11/11 ASan+UBSan (no-Asio), plus all 17 binaries of an Asio-enabled Debug ASan-only `./runtests.sh`; regression test baseline 0/2 (`-8`/`-16`) vs patched 2/2; `next_log_idx` store/read audit. Details in [`UPSTREAM_695_FIX_VERIFICATION.md`](UPSTREAM_695_FIX_VERIFICATION.md) and upstream PR [`eBay/NuRaft#699`](https://github.com/eBay/NuRaft/pull/699).
  - **Not covered:** issue-body two-file candidate patch; full upstream `ctest` suite on Windows; UBSan on the Asio-enabled full `./runtests.sh` (UBSan covered the no-Asio `ctest` suite, standalone regression test, and real Asio TCP repro); `snp == nilptr` regression case (unreachable in the append path due to the `snp_local &&` guard at `handle_append_entries.cxx:569`); residual unbounded join/snapshot paths (`handle_join_leave.cxx:369`, `handle_snapshot_sync.cxx:390/:422`, `handle_join_leave.cxx:444-445`, `handle_append_entries.cxx:1234-1236`); Linux baseline 25/50, Linux baseline `chaos` control, and Linux `membership-chaos`; soak/stress beyond 50 seeds; upstream maintainer review/acceptance (PR #699 open, not merged).
- The `eBay/NuRaft#695` community patch coverage (including the untested issue-body two-file candidate patch) is summarized above under **Not covered**.
- Failpoints are evaluated per call (no implicit delay/hang/panic), `max_fires` counts within one `Sim`, and at v1.2.0 release no production SUT adapter was wired to failpoints yet (superseded by the Unreleased unmodified-NuRaft adapter integration at `nuraft.rpc.deliver` and the unmodified SQLite VFS integration at `sqlite.vfs.sync`; see `CHANGELOG.md`).
- The `FaultSchedule` JSON parser validates its fixed schema only (no general JSON extensions), does not validate UTF-8 encoding of raw bytes, and does not guard against `std::bad_alloc`.
- All historical campaign counts/fingerprints in the README and case studies are run-time results from the cited commands; the v1.2.0 verification above was rerun locally, while the full three-showcase campaign totals remain CI-gated rather than archived in-repository.

## Quick Start

```bash
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DDETLOOM_WERROR=ON
cmake --build build
ctest --test-dir build --output-on-failure
./build/failpoint_demo
```