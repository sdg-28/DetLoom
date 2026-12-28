# Upstream Fix Verification — eBay/NuRaft#695 (N8 / N16 Fatal Leader Exits)

> Independent verification performed by the DetLoom project on **2026-12-28** (Windows MinGW GCC 15.2.0 and Linux GCC 13.3.0).
> This document records what was actually run and observed. It does **not** claim an upstream fix has been merged.

## TL;DR

- **Issue status (checked 2026-12-28):** Issue [`eBay/NuRaft#695`](https://github.com/eBay/NuRaft/issues/695) is open (comments=2). A community contributor (`budspencersp`, GitHub user 142177201 — community contributor, not a maintainer) independently confirmed both fatal exits on pinned commit `063bb93e5d56200e75209c7651de39e44bfc2694` in [comment 8132664832](https://github.com/eBay/NuRaft/issues/695#issuecomment-8132664832) (2026-12-27 23:01:18 UTC) and posted an **alternative fix** (use-site clamp in `create_append_entries_req`).
- **Our verification comment:** [comment 8137036091](https://github.com/eBay/NuRaft/issues/695#issuecomment-8137036091) by `sdg-28` (posted 2026-12-28 02:43:30 UTC, updated 2026-12-28 04:05 UTC) records the reproduced fatal exits and the baseline-vs-patched results below. Upstream `master` HEAD remains `063bb93e`; as of 04:05 UTC, PR #699 has 0 reviews and 0 check runs.
- **Pull request opened:** [`eBay/NuRaft#699`](https://github.com/eBay/NuRaft/pull/699) — head `sdg-28:fix-695-next-log-idx-clamp` at `747338191063d724a872db3f0d6a14908055d6fd`, base `master` (`063bb93e`), 2 commits, 4 files, +217/-0, open and not merged. Commit `af92f4a` carries the 8-line comment patch with `budspencersp` as author; commit `7473381` adds the regression test.
- **Baseline reproduction (`063bb93e`):**
  - Windows and Linux native `FakeNetwork`: `n8` → `N8_peer_last_log_idx_too_large` (fatal `-8`); `n16` → `N16_snapshot_for_peer_not_found` (fatal `-16`).
  - Real Asio TCP on Linux: leader node S3 exits with `-8` (`n8`) and `-16` (`n16`).
  - DetLoom DST `snapshot-chaos` Seed 2 → N8 (fingerprint `0x172ac283ea1e68d9`, 39 created / 6 applied); Seed 48 under `--max-append-size 100` → N8 (fingerprint `0xc2cbdca9aa94da34`, 6448 created / 517 applied). Linux ASan+UBSan retained logs match on baseline Seed 2 and patched Seed 2/25/50; Seed 48 baseline and controls are Windows evidence (see §4).
- **With the commented alternative patch:**
  - Native `n8` / `n16` survive (`[SURVIVED]`, exit 0) on Windows and Linux; real Asio TCP `n8` / `n16` survive with exit 0 and no sanitizer reports.
  - DST Seed 2 passes (127 created / 22 applied); 25-seed campaign passes 25/25 (3201 / 447); 50-seed `--max-append-size 100` campaign passes 50/50 (6807 / 543). Windows controls are unchanged (`chaos` Seed 10 `RaftStateMachineSafety`, fingerprint `0x2c1cd5137c909e7d`; `membership-chaos` 25/25); Linux retained patched `chaos` Seed 10 matches the same fingerprint.
  - Upstream NuRaft Linux suite: `ctest` 11/11 in Release (no-Asio), `ctest` 11/11 under ASan+UBSan (no-Asio), and `./runtests.sh` all 17 binaries under ASan-only Debug with Asio enabled. New regression test passes 2/2 patched and fails 0/2 (`-8`/`-16`) on baseline.
- **Conclusion:** The comment patch is verified against both fatal exits across Windows MinGW, Linux GCC, real Asio TCP, ASan/ASan+UBSan, the upstream unit suite, and DetLoom DST, without changing the unrelated Seed 10 safety violation or membership-chaos behavior. Residual store/snapshot paths remain unbounded and are disclosed in §5.3 and §7; maintainer review is still required.

## 1. Environments

| Item | Windows | Linux |
| --- | --- | --- |
| OS | Windows, PowerShell 7.6.4 | Ubuntu 24.04 (`detloom-695` Docker container, x86_64) |
| Compiler | g++ (GCC) 15.2.0, MinGW | g++ (GCC) 13.3.0 |
| Build tools | CMake 4.3.1, Ninja 1.13.2 | CMake, Make; `libssl-dev`, `zlib1g-dev`, standalone `asio-1-24-0` |
| Pinned upstream source | `063bb93e5d56200e75209c7651de39e44bfc2694` | `063bb93e5d56200e75209c7651de39e44bfc2694` |
| PR branch repository | `build-verify-695/pr/NuRaft` (branch `fix-695-next-log-idx-clamp`) | `/work/pr-repo` (copy of PR branch) |

DetLoom DST builds used `DETLOOM_WERROR=ON`. Linux DST sanitizer builds used `-DDETLOOM_SANITIZERS=ON`, which enables `-fsanitize=address,undefined`.

## 2. Patch, PR, and Commit Provenance

- **Source:** [issuecomment-8132664832](https://github.com/eBay/NuRaft/issues/695#issuecomment-8132664832), author `budspencersp`, 2026-12-27. Verbatim key statements:
  > "We can confirm both exits on commit 063bb93 and found them independently, with the same follower state.
  > We repaired it in another place: the number is limited where it is used, to the end of the leader's log or, while the peer waits for a snapshot, to the end of the leader's last snapshot. A limit only at the places that store the number was not enough in our tests, because `handle_install_snapshot_resp()` stores the number of a declined snapshot in the same way. We did not test the patch above [the two-file patch proposed in the issue body]."
- **Saved patch file:** [`showcase/nuraft/patches/upstream-695-community-alt.patch`](../showcase/nuraft/patches/upstream-695-community-alt.patch). It includes a provenance header and is **not** wired into any build target.
- **PR branch:** [`sdg-28/NuRaft`](https://github.com/sdg-28/NuRaft) branch `fix-695-next-log-idx-clamp` → [`eBay/NuRaft#699`](https://github.com/eBay/NuRaft/pull/699).
  - `af92f4a` — `Clamp peer next_log_idx in create_append_entries_req (#695)`; author `budspencersp`, committer `sdg-28`; `src/handle_append_entries.cxx` +8.
  - `7473381` — `Add regression test for peer next_log_idx clamp (#695)`; author/committer `sdg-28`; `tests/unit/next_log_idx_clamp_test.cxx` (+200), `tests/CMakeLists.txt` (+8), `scripts/test/runtests.sh` (+1).
  - Total diff vs `063bb93e`: 4 files, +217/-0.
- **Diff (patch commit):**

```cpp
// The log of the peer may be longer than mine or, while it waits
// for a snapshot, than my snapshot.
ulong limit = cur_nxt_idx;
if (p.is_snapshot_sync_needed()) {
    ptr<snapshot> snp = get_last_snapshot();
    if (snp) limit = snp->get_last_log_idx() + 1;
}
if (p.get_next_log_idx() > limit) p.set_next_log_idx(limit);
last_log_idx = p.get_next_log_idx() - 1;
```

- **Mechanism:** clamps the peer's tracked `next_log_idx` to the leader's log horizon (`cur_nxt_idx`); while the peer needs snapshot sync, the upper bound is the leader's last snapshot index + 1. This prevents the N8 over-the-horizon check at `handle_append_entries.cxx:498` and feeds `create_sync_snapshot_req()` a bounded index so the N16 check at `handle_snapshot_sync.cxx:121/127` is not hit with a divergent tail index.

## 3. Native `FakeNetwork` Reproducer (Zero DetLoom)

Reproducer: [`showcase/nuraft/native_pr657_repro.cxx`](../showcase/nuraft/native_pr657_repro.cxx). The regression test uses the same two scenarios as `tests/unit/next_log_idx_clamp_test.cxx` (n8: follower `next_log_idx` 16 vs leader log end 14; n16: `next_log_idx` 12 vs leader last snapshot 10).

| Case | Baseline (`063bb93e`) | Patched |
| --- | --- | --- |
| `n8` | Process exits via `abort()` (Windows MinGW exit 3; fatal code `-8` in server log) at `handle_append_entries.cxx:498` | Exit 0, `[SURVIVED]`; snapshot install responses accepted and offset advancing |
| `n16` | Process exits via `abort()` (fatal code `-16`) at `handle_snapshot_sync.cxx:121/127` | Exit 0, `[SURVIVED]`; snapshot install accepted and offset advancing |

Regression test results (`tests/unit/next_log_idx_clamp_test.cxx`):

| Configuration | Baseline `063bb93e` | Patched branch |
| --- | --- | --- |
| Linux GCC 13.3 Release (no-Asio) | 0/2, `captured == -8` and `-16` | 2/2 pass |
| Linux GCC 13.3 Debug+ASan | not run as baseline test | 2/2 pass, no sanitizer reports |
| Linux GCC 13.3 RelWithDebInfo+ASan+UBSan | not run as baseline test | 2/2 pass, no sanitizer reports |
| Windows MinGW GCC 15.2 Release | 0/2, `captured == -8` and `-16` | 2/2 pass |

The test captures `TestMgr::system_exit()` via `longjmp` only on an unfixed build (when the test is already failing); `FakeNetwork` runs the scenario on the test's single thread.

## 4. DetLoom DST Showcase Campaigns

Campaign semantics: `stop_on_first_failure = true`, so a baseline run stops at its first failing seed; unexecuted later seeds are not reported. The CLI banner prints the static "Unmodified eBay/NuRaft" string even for the patched build.

**Windows MinGW GCC 15.2 table (full matrix):**

| Command / mode | Baseline `063bb93e` | Patched scratch/PR source |
| --- | --- | --- |
| `snapshot-chaos --seed 2 --seeds 1 --expect-bug` | 1 seed: 0 pass, 1 fail. N8, Seed 2 @ 3065.80 ms, fingerprint `0x172ac283ea1e68d9`, `[REPLAY MATCH]`; 39 created / 6 applied | 1 seed: 1 pass, 0 fail; 127 created / 22 applied |
| `snapshot-chaos --seeds 25 --threads 2 --no-shrink` | Stops at Seed 2: 2 seeds, 1 pass / 1 fail; N8, fingerprint `0x172ac283ea1e68d9`; 166 created / 20 applied | 25 seeds: 25 pass, 0 fail; 3201 created / 447 applied |
| `snapshot-chaos --max-append-size 100 --seeds 50 --threads 2 --no-shrink` | Stops at Seed 48: 48 seeds, 47 pass / 1 fail; N8 @ 4010.81 ms, fingerprint `0xc2cbdca9aa94da34`, `[REPLAY MATCH]`; 6448 created / 517 applied | 50 seeds: 50 pass, 0 fail; 6807 created / 543 applied |
| `chaos --seeds 25 --threads 2 --no-shrink --expect-bug` (unrelated control) | 10 seeds: 9 pass / 1 fail; Seed 10 `RaftStateMachineSafety` @ `log_idx=217`, fingerprint `0x2c1cd5137c909e7d` | Identical: 10 seeds, 9 pass / 1 fail; Seed 10, fingerprint `0x2c1cd5137c909e7d` |
| `membership-chaos --seeds 25 --threads 2 --no-shrink` (control) | 25/25 pass; 2236 created / 313 applied; add 109 / remove 61 | 25/25 pass; 2236 created / 313 applied; add 109 / remove 61 |

**Linux GCC 13.3.0 RelWithDebInfo `DETLOOM_SANITIZERS=ON` (ASan+UBSan) retained logs:**

| Run | Retained result |
| --- | --- |
| baseline `snapshot-chaos --seed 2` | 39 created / 6 applied; N8, fingerprint `0x172ac283ea1e68d9`, `[REPLAY MATCH]` |
| patched `snapshot-chaos --seed 2` | 127 created / 22 applied, 1/1 pass |
| patched `snapshot-chaos --seeds 25 --threads 2 --no-shrink` | 25/25 pass; 3201 created / 447 applied |
| patched `snapshot-chaos --max-append-size 100 --seeds 50 --threads 2 --no-shrink` | 50/50 pass; 6807 created / 543 applied |
| patched `chaos --seeds 25 --threads 2 --no-shrink` | 9 pass / 1 fail; Seed 10 `RaftStateMachineSafety`, fingerprint `0x2c1cd5137c909e7d` (matches Windows patched) |

Linux baseline 25-seed/50-seed campaigns, Linux baseline `chaos` control, and Linux `membership-chaos` were not retained/re-run; those rows rely on the Windows results above. No patched run produced `NuRaftFatalExit`, N8, N16, or `AdapterError`.

## 5. Linux, Sanitizer, Upstream Suite, and Audit Evidence

### 5.1 Upstream NuRaft test suite (Linux GCC 13.3.0)

| Build | Flags / scope | Result |
| --- | --- | --- |
| Release, no-Asio | `-DDISABLE_ASIO=ON`, CMake default Release | `ctest` **11/11 passed** (includes `next_log_idx_clamp_test`) |
| RelWithDebInfo, no-Asio, ASan+UBSan | `-DDISABLE_ASIO=ON -DADDRESS_SANITIZER=1 -DCMAKE_CXX_FLAGS="-fsanitize=undefined -fno-omit-frame-pointer" -DCMAKE_EXE_LINKER_FLAGS="-fsanitize=undefined"` | `ctest` **11/11 passed** under address+undefined sanitizers, 0 sanitizer reports |
| Debug, Asio enabled, ASan only | `-DADDRESS_SANITIZER=1`, no UBSan | `./runtests.sh` **all 17 test binaries passed** (includes `next_log_idx_clamp_test`, 0.5s) |

Compiler/linker flags for the ASan+UBSan build were verified to contain both `-fsanitize=address` and `-fsanitize=undefined` on the test target's compile and link lines (`build-verify-695/linux/logs/asan-ubsan-flags.txt`).

Windows MinGW was used only for the standalone regression-test binary (2/2 patched, 0/2 baseline `-8`/`-16`); the full upstream `ctest` suite was not run on Windows.

### 5.2 Real Asio TCP harness (Linux)

`native_pr657_asio_repro.cxx` was freshly compiled on Linux with `-fsanitize=address,undefined -fno-omit-frame-pointer`, linked against baseline and patched NuRaft libraries built with `-DADDRESS_SANITIZER=1` plus `-fsanitize=undefined` (both compile and link lines contain `-fsanitize=address` and `-fsanitize=undefined`). The compile commands, `ldd` (both `libasan.so.8` and `libubsan.so.1`), and `nm` sanitizer symbols (`__asan_init`, `__ubsan_handle_*`) are archived under `build-verify-695/linux/asio-runs-asan-ubsan/`. It runs three unmodified `nuraft::raft_launcher` nodes over real `127.0.0.1:21101..21103` TCP sockets and real OS threads.

| Case | Baseline (ASan+UBSan) | Patched (ASan+UBSan) |
| --- | --- | --- |
| n8 | leader S3 fatal exit, stderr `[REAL_ASIO_TCP_FATAL_EXIT] node=S3 exit_code=-8`; runner exit 255 | exit 0, `[SURVIVED] Leader S3 survived over real Asio TCP!`, no ASan/UBSan runtime report |
| n16 | leader S3 fatal exit, stderr `[REAL_ASIO_TCP_FATAL_EXIT] node=S3 exit_code=-16`; runner exit 255 | exit 0, `[SURVIVED] Leader S3 survived over real Asio TCP!`, no ASan/UBSan runtime report |

Logs: `build-verify-695/linux/asio-runs-asan-ubsan/runs/{base-n8,base-n16,patched-n8,patched-n16}/{stdout.txt,stderr.txt,exit.txt}` (earlier non-retained-flag runs are under `build-verify-695/linux/asio-runs/`).

### 5.3 `next_log_idx` read/write audit and residual gaps

Audit report: `build-verify-695/audit695/artifacts/next_log_idx_audit_report.md`.

- **Covered by the patch:** `handle_append_entries.cxx:492/501` (leader read of `p.get_next_log_idx()` in `create_append_entries_req()`), including the snapshot-sync N16 path once clamped at `:501`. `next_log_idx == 0` is guarded at `handle_append_entries.cxx:485-487` before subtraction; the `custom_last_log_idx` branch is untouched. No new fatal path was found introduced by the patch.
- **Residual unbounded paths (not changed by this PR; follow-up candidates):**
  - `src/handle_join_leave.cxx:369`: new-joiner snapshot path passes `srv_to_join_->get_next_log_idx()` into `create_sync_snapshot_req()` without clamp.
  - `src/handle_snapshot_sync.cxx:390` and `:422`: declined-snapshot response still writes `set_next_log_idx(resp.get_next_idx())` unbounded. The append path's next use is covered by this PR's clamp; the new-joiner branch at `handle_snapshot_sync.cxx:464` / `sync_log_to_new_srv()` does not pass through this clamp.
  - `src/handle_join_leave.cxx:444-445`: new-joiner sync response writes `next_idx` and sets `matched_idx = resp.get_next_idx() - 1` (potential 0 underflow).
  - `src/handle_append_entries.cxx:1234-1236`: accepted append response writes `next_idx` and computes `new_matched_idx = resp.get_next_idx() - 1` (potential 0 underflow; pre-existing).
- **Residual-path follow-up experiments (Round 4, Windows MinGW GCC 15.2 `FakeNetwork`, baseline `063bb93e` vs patched branch):**
  - No new fatal exit or crash was reproduced on any residual path (baseline and patched both exit 0).
  - `handle_join_leave.cxx:369` new-joiner snapshot N16 is unreachable under the compaction/snapshot invariant `start_index - 1 <= last_snapshot->last_log_idx`: entering the snapshot branch requires `start_idx < start_index`, hence `start_idx <= snp_last`, contradicting N16's `start_idx > snp_last`. A `join-snp` scenario (3-node cluster, 15 commits/snapshot/compaction, add empty 4th node) installed snapshot idx 15 with 0 `ERRO`/N8/N16 lines on baseline and patched.
  - `handle_snapshot_sync.cxx:390/:422/:464` declined-snapshot write-backs are unbounded but perform no subtraction/fatal; next uses either pass through the #699 clamp (regular peer append path, already covering #695), the `next_idx=0` snapshot-retry branch for a new joiner, or the snapshot-installed reset (`snp_last+1`/`snp_last`). Classified as a defense-in-depth gap, not a reproduced bug (runtime snapshot-decline injection was not deterministically constructed).
  - `handle_append_entries.cxx:1234-1236` and `handle_join_leave.cxx:444-445` `next_idx - 1` underflow is unreachable with upstream `inmem_log_store` (`next_slot() >= 1`; `log_store.hxx:40` contract starts at 1). Injecting a crafted accepted response with `next_idx=0` produced `matched_idx = UINT64_MAX` and exit 0; this is an API-contract hardening item (add a `next_idx > 0` guard) with no crash and no change to compliant paths.
- **`snp == nilptr` boundary:** in the append path on `063bb93e`, N16 with a null local snapshot is unreachable because of the `snp_local &&` guard at `handle_append_entries.cxx:569`; a missing snapshot takes the out-of-log-range branch instead. The new regression test does not exercise a null snapshot; native `FakeNetwork` `tail`/`join` scenarios without a snapshot exit 0 on both baseline and patched.

## 6. Reproduction Commands

### 6.1 Windows PowerShell

Path placeholders: `<repo>` = DetLoom repository root; `<scratch>` = gitignored scratch directory (`<repo>/build-verify-695/` for this run).

```powershell
# Patch check against pinned 063bb93e
Copy-Item <pristine-checkout> <scratch>\nuraft-src-patched -Recurse
git -C <scratch>\nuraft-src-patched apply --check <repo>\showcase\nuraft\patches\upstream-695-community-alt.patch
git -C <scratch>\nuraft-src-patched apply <repo>\showcase\nuraft\patches\upstream-695-community-alt.patch

# DST build (patched)
cmake -S <repo> -B <scratch>\build-nuraft-695-patched -G Ninja -DCMAKE_BUILD_TYPE=Release `
  -DDETLOOM_BUILD_NURAFT_SHOWCASE=ON -DDETLOOM_NURAFT_SOURCE_DIR=<scratch>\nuraft-src-patched `
  -DDETLOOM_WERROR=ON -DDETLOOM_BUILD_TESTS=OFF -DDETLOOM_BUILD_EXAMPLES=OFF
cmake --build <scratch>\build-nuraft-695-patched --target nuraft_dst_showcase

$base  = <repo>\build-nuraft\showcase\nuraft\nuraft_dst_showcase.exe
$patch = <scratch>\build-nuraft-695-patched\showcase\nuraft\nuraft_dst_showcase.exe
& $base  --mode snapshot-chaos --seed 2 --seeds 1 --expect-bug
& $patch --mode snapshot-chaos --seed 2 --seeds 1
& $base  --mode snapshot-chaos --seeds 25 --threads 2 --no-shrink
& $patch --mode snapshot-chaos --seeds 25 --threads 2 --no-shrink
& $patch --mode snapshot-chaos --max-append-size 100 --seeds 50 --threads 2 --no-shrink
```

### 6.2 Linux (Ubuntu 24.04, GCC 13.3.0)

```bash
# Upstream unit suite, Release no-Asio
cmake -S . -B build-noasio -DDISABLE_ASIO=ON -DBUILD_EXAMPLES=OFF -DCMAKE_BUILD_TYPE=Release
cmake --build build-noasio -j16
ctest --test-dir build-noasio --output-on-failure          # 11/11

# Upstream unit suite, ASan+UBSan no-Asio
cmake -S . -B build-asan-ubsan -DDISABLE_ASIO=ON -DBUILD_EXAMPLES=OFF \
  -DCMAKE_BUILD_TYPE=RelWithDebInfo -DADDRESS_SANITIZER=1 \
  -DCMAKE_CXX_FLAGS="-fsanitize=undefined -fno-omit-frame-pointer" \
  -DCMAKE_EXE_LINKER_FLAGS="-fsanitize=undefined"
cmake --build build-asan-ubsan -j16
ASAN_OPTIONS=detect_leaks=1 UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1 \
  ctest --test-dir build-asan-ubsan --output-on-failure    # 11/11

# Upstream full suite, Asio-enabled, Debug ASan-only
cmake -S . -B build-asan -DADDRESS_SANITIZER=1 -DCMAKE_BUILD_TYPE=Debug -DBUILD_EXAMPLES=OFF
cmake --build build-asan -j16
./scripts/test/runtests.sh                                 # 17 test binaries pass
```

Baseline regression test: build `tests/unit/next_log_idx_clamp_test.cxx` against baseline `063bb93e` and run without `--abort-on-failure`; both scenarios should report `captured == -8` and `-16` (0/2 pass).

## 7. Not Verified / Limitations

- **Issue-body two-file patch was not tested.** The issue body proposes removing the `set_next_log_idx(resp.get_next_idx())` call in the append-entries response handler and gating the N16 check on `!p.is_snapshot_sync_needed()`. The comment author explicitly said they did not test that patch; neither did we. Only the commented use-site clamp was evaluated.
- **Windows full upstream suite not run.** Windows MinGW verification covers the standalone regression-test binary (2/2 patched, 0/2 baseline), not the full upstream `ctest` suite.
- **UBSan not applied to the Asio-enabled full `./runtests.sh` run.** ASan+UBSan covered the no-Asio 11-test `ctest` suite, the standalone regression test, and the real Asio TCP repro; the full upstream Asio-enabled `./runtests.sh` run is ASan-only.
- **`snp == nilptr` not exercised.** In the append path it is unreachable on `063bb93e` due to the `snp_local &&` guard at `handle_append_entries.cxx:569`; no regression test covers a null snapshot.
- **Residual store/snapshot paths not changed** (see §5.3): new-joiner snapshot sync (`handle_join_leave.cxx:369`), declined-snapshot write-back (`handle_snapshot_sync.cxx:390`, `:422`), and `resp.get_next_idx() - 1` underflow boundaries (`handle_join_leave.cxx:444-445`, `handle_append_entries.cxx:1234-1236`).
- **No soak / long-run testing.** Only the seeded campaigns in §4 were run; behavior under extended runtime, mixed failure rates, or other seed ranges is untested.
- **Cross-STL fingerprints:** pinned seeds and fingerprints match between Windows MinGW GCC and Linux GCC (`libstdc++`); MSVC STL uses a different `std::unordered_map` iteration order and is not expected to match the exact seed/fingerprint values.
- **Maintainer position unknown.** As of 2026-12-28 there is no maintainer comment, approving review, or merge for #695/#699; PR #699 is open and mergeability depends on maintainer review and CI.

## 8. Artifacts on Disk

Scratch artifacts live in gitignored `build-verify-695/` and are not tracked; repository-tracked deliverables are the patch file under `showcase/nuraft/patches/`, this documentation, and DetLoom documentation updates.

- Saved patch: `showcase/nuraft/patches/upstream-695-community-alt.patch`
- PR branch clone: `build-verify-695/pr/NuRaft` (branch `fix-695-next-log-idx-clamp`; commits `af92f4a`, `7473381`)
- PR description draft: `build-verify-695/pr/PR_DESCRIPTION.md` (matches the body of PR #699)
- Windows native/DST logs: `build-verify-695/runs/` (`base-n8`, `base-n16`, `patch-n8`, `patch-n16`, `dst-base-seed2`, `dst-patch-seed2`, `dst-base-snap25`, `dst-patch-snap25`, `dst-base-chaos25`, `dst-patch-chaos25`, `dst-base-membership25`, `dst-patch-membership25`, `dst-base-snap100`, `dst-patch-snap100`)
- Linux upstream suite logs: `build-verify-695/linux/logs/` (`ctest-noasio-final.txt`, `ctest-asan-ubsan.txt`, `asan-ubsan-flags.txt`, `runtests-asan-full.log`, `baseline-regression-test.txt`, `patched-regression-release.txt`, `patched-regression-asan.txt`, `patched-regression-asan-ubsan.txt`)
- **Linux Asio TCP logs:** `build-verify-695/linux/asio-runs-asan-ubsan/` (`compile-{base,patched}.cmd`, `ldd-{base,patched}.txt`, `sanitizer-symbols-{base,patched}.txt`, `runs/{base-n8,base-n16,patched-n8,patched-n16}/{stdout.txt,stderr.txt,exit.txt}`; binaries retained in container `/work/asio-evidence` / copied here)
- **Linux DST logs:** `build-verify-695/linux/detloom-runs/{base-seed2.txt,seed2.txt,snap25.txt,snap100.txt,chaos25-patched.txt}`
- Audit report: `build-verify-695/audit695/artifacts/next_log_idx_audit_report.md`
- Comment draft (matches edited issue comment): `agents/o_000qMjsIvCw/artifacts/nuraft695_comment_draft.md` under the session's agent workspace