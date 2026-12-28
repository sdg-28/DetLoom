# Upstream Fix Verification — eBay/NuRaft#695 (N8 / N16 Fatal Leader Exits)

> Independent verification performed by the DetLoom project on **2026-12-28** (Windows, MinGW GCC 15.2.0).
> This document records what was actually run and observed. It does **not** claim an upstream fix has been merged.

## TL;DR

- **Issue status (one-hand source, checked 2026-12-28):** Issue [`eBay/NuRaft#695`](https://github.com/eBay/NuRaft/issues/695) was opened by `sdg-28` on 2026-12-25. A community contributor (`budspencersp`, GitHub user 142177201, `author_association: NONE` — **not** a maintainer) confirmed both fatal exits independently on pinned commit `063bb93e5d56200e75209c7651de39e44bfc2694` in [comment 8132664832](https://github.com/eBay/NuRaft/issues/695#issuecomment-8132664832) (2026-12-27 23:01:18 UTC) and posted an **alternative fix** (clamp at the use site in `create_append_entries_req`).
- **Not merged:** As of 2026-12-28, NuRaft `master` HEAD is still `063bb93` (committed Dec 19 2026). The open PR list (`#635`, `#642`, `#686`, `#690`, `#691`, `#693`, `#694`) contains **no PR referencing #695**, and no commit references the issue. The commented patch is a community proposal only; it has not been endorsed or merged by maintainers.
- **Our independent reproduction (baseline, unmodified `063bb93e`):** Both fatal exits reproduce exactly as documented:
  - native `FakeNetwork` repro `n8` → `N8_peer_last_log_idx_too_large`; `n16` → `N16_snapshot_for_peer_not_found`;
  - DST `snapshot-chaos` Seed 2 → `NuRaftFatalExit system_exit(-8)` (fingerprint `0x172ac283ea1e68d9`); Seed 48 under `max_append-size 100` → N8 (fingerprint `0xc2cbdca9aa94da34`).
- **After applying the commented alternative patch to a scratch copy:**
  - Native `n8` and `n16` both survive (`[SURVIVED]`, exit 0); snapshot install proceeds (offset accepted and advancing).
  - DST Seed 2 no longer fails; the 25-seed `snapshot-chaos` campaign passes 25/25; the 50-seed `max_append-size 100` campaign passes 50/50; no `NuRaftFatalExit` / N8 / N16 appears in any patched run.
  - Control runs are unchanged: the unrelated Seed 10 `RaftStateMachineSafety` split-brain reproduces **identically** (same fingerprint `0x2c1cd5137c909e7d`) on both baseline and patched, and `membership-chaos` 25/25 passes on both with identical snapshot/reconfig counts.
- **Conclusion:** On this Windows/MinGW setup, the commented alternative patch **eliminates both N8 and N16 fatal exits in our two native reproducer cases and in our DST snapshot-chaos campaigns**, without changing the unrelated Seed 10 safety violation or membership-chaos behavior. This is verification of a community proposal, not confirmation of an upstream-approved fix.

## 1. Environment

| Item | Value |
| --- | --- |
| OS | Windows, PowerShell 7.6.4 |
| Compiler | g++ (GCC) 15.2.0, MinGW (bundled toolchain) |
| CMake / Ninja | cmake 4.3.1 / ninja 1.13.2 |
| Git | 2.55.0.windows.4 |
| Pinned upstream source | `063bb93e5d56200e75209c7651de39e44bfc2694` (pristine checkout, clean `git status`) |
| Baseline DST build | existing `<repo>/build-nuraft/` (`Release`, `DETLOOM_WERROR=ON`, source = pristine pinned checkout) |
| Patched DST build | `<scratch>/build-nuraft-695-patched/` (`Release`, `DETLOOM_WERROR=ON`, source = patched scratch copy) |
| Scratch (gitignored) | a gitignored scratch directory (not tracked; e.g. `build-verify-695/`, matched by `.gitignore`'s `build-*/` rule), holding source copies, the patched build, and captured logs; no tracked repository files were modified |

Toolchain PATH used for every build/run (placeholder paths point at the MinGW/CMake/Ninja `bin` directories of the local toolchain):

```powershell
$env:PATH = "<mingw-bin>;<cmake-bin>;<ninja-bin>;$env:PATH"
```

The pristine pinned checkout was never modified; only throwaway copies in the scratch directory were touched.

## 2. Patch Provenance and Diff Summary

- **Source:** [issuecomment-8132664832](https://github.com/eBay/NuRaft/issues/695#issuecomment-8132664832), author `budspencersp`, 2026-12-27. Verbatim key statements:
  > "We can confirm both exits on commit 063bb93 and found them independently, with the same follower state.
  > We repaired it in another place: the number is limited where it is used, to the end of the leader's log or, while the peer waits for a snapshot, to the end of the leader's last snapshot. A limit only at the places that store the number was not enough in our tests, because `handle_install_snapshot_resp()` stores the number of a declined snapshot in the same way. We did not test the patch above [the two-file patch proposed in the issue body]."
- **Saved patch file:** [`showcase/nuraft/patches/upstream-695-community-alt.patch`](../showcase/nuraft/patches/upstream-695-community-alt.patch). It includes a provenance header and is **not** wired into any build target. It applies cleanly to `063bb93e` (`git apply --check` exit 0).
- **Diff:** 1 file, +8 lines, in `src/handle_append_entries.cxx` → `raft_server::create_append_entries_req`, in the `else` branch that computes `last_log_idx = p.get_next_log_idx() - 1`:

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

- **Mechanism (our reading):** clamps the peer's tracked `next_log_idx` to the leader's log horizon (`cur_nxt_idx`); when the peer waits on a snapshot, the upper bound becomes the leader's last snapshot index + 1. This prevents the N8 over-the-horizon index check at `handle_append_entries.cxx:498` and feeds the snapshot-sync path a bounded index so the N16 check at `handle_snapshot_sync.cxx:121` is not hit with a divergent tail index.
- **Adaptation note:** the code change is verbatim from the comment; only the unified-diff hunk metadata and CRLF line endings were kept consistent with the local checkout.

## 3. Native `FakeNetwork` Reproducer (zero DetLoom)

Reproducer: [`showcase/nuraft/native_pr657_repro.cxx`](../showcase/nuraft/native_pr657_repro.cxx). Core library built from the 24 consensus `.cxx` files of each source copy; linked with `tests/unit/fake_network.cxx`, `examples/logger.cc`, `examples/in_memory_log_store.cxx`. Compile flags: `g++ -std=c++20 -O2 -w -DSSL_LIBRARY_NOT_FOUND=1 -DLOGGER_NO_COLOR=1 -D_Printf_format_string_= -pthread`, includes `include`, `include/libnuraft`, `src`, `tests`, `tests/unit`, `examples`.

Process exit code: the test `TestMgr::system_exit()` calls `abort()`. A standalone `abort()` probe on this MinGW runtime exits with code **3**; the NuRaft-level codes `-8` / `-16` appear only in the server log, not as the process exit code.

| Case | Baseline (unmodified `063bb93e`) | Patched scratch copy |
| --- | --- | --- |
| `n8` (S1 `next_slot=16`, leader `cur_nxt_idx=14`, `snp_idx=10`) | **exit 3** (`abort()`); leader S3 dies after step 5. `srv3.log` tail: `[ERRO] Peer's lastLogIndex is too large 15 v.s. 14, [handle_append_entries.cxx:498, create_append_entries_req()]` | **exit 0**; stdout `[SURVIVED] Leader S3 did not crash!`; no `ERRO` fatal line; `install_snapshot_request` responses accepted and offset advancing (offset 2 → 3) |
| `n16` (S1 `next_slot=12`, leader `cur_nxt_idx=14`, `snp_idx=10`) | **exit 3** (`abort()`); `srv3.log` tail: `[ERRO] system is running into fatal errors, failed to find a snapshot for peer 1 (snapshot null: 0, snapshot doesn't contais lastLogIndex: 1) [handle_snapshot_sync.cxx:121, create_sync_snapshot_req()]` + `[ERRO] last log idx 11, snp last log idx 10 [handle_snapshot_sync.cxx:127]` | **exit 0**; stdout `[SURVIVED] Leader S3 did not crash!`; no `ERRO` fatal line; `install_snapshot_request` accepted, offset 1 → 2 |

Baseline `n8` log context (verbatim from `runs/base-n8/srv3.log`):

```text
[INFO] peer 1 was in snapshot sync mode, re-sending a snapshot. peers next log idx: 14, resp next idx: 16 [handle_append_entries.cxx:1364]
[INFO] received extra order: RECEIVING_SNAPSHOT [handle_append_entries.cxx:1371]
[TRAC] declined append: peer 1, prev next log idx 14, resp next 16, new next log idx 16, my start idx: 11, my last idx: 13 [handle_append_entries.cxx:1390]
[ERRO] Peer's lastLogIndex is too large 15 v.s. 14, [handle_append_entries.cxx:498, create_append_entries_req()]
```

Baseline `n16` log context (verbatim from `runs/base-n16/srv3.log`):

```text
[INFO] peer 1 was in snapshot sync mode, re-sending a snapshot. peers next log idx: 12, resp next idx: 12 [handle_append_entries.cxx:1364]
[INFO] received extra order: RECEIVING_SNAPSHOT [handle_append_entries.cxx:1371]
[TRAC] last_log_idx: 11, starting_idx: 11, cur_nxt_idx: 14 [handle_append_entries.cxx:511]
[DEBG] send snapshot peer 1, peer log idx: 11, my starting idx: 11, my log idx: 14, last_snapshot_log_idx: 10, snapshot sync needed: 1 [handle_append_entries.cxx:573]
[ERRO] system is running into fatal errors, failed to find a snapshot for peer 1 (snapshot null: 0, snapshot doesn't contais lastLogIndex: 1) [handle_snapshot_sync.cxx:121, create_sync_snapshot_req()]
[ERRO] last log idx 11, snp last log idx 10 [handle_snapshot_sync.cxx:127]
```

In the patched `n8`/`n16` logs the snapshot-sync request reports `peer log idx: 10` (clamped to `snp last log idx 10`) instead of 15/11, and the snapshot transfer continues to `install_snapshot_request` responses with advancing offsets.

## 4. DetLoom DST Showcase Campaigns

Campaign semantics: `stop_on_first_failure = true`, so a baseline run that fails early reports only the seeds run up to the failing seed; later seeds were not executed. Exit codes: `0` = all passed (plain) or expected failure reproduced (`--expect-bug`); `1` = unexpected failure / no violation under `--expect-bug` / inconclusive; `3` = replay mismatch. The CLI banner still prints the static string "Unmodified eBay/NuRaft"; the patched build was in fact compiled from the patched scratch copy (objects under `nuraft-src-patched/`).

| Command | Baseline (unmodified) | Patched scratch copy |
| --- | --- | --- |
| `--mode snapshot-chaos --seed 2 --seeds 1 --expect-bug` | 1 seed: 0 passed, 1 failed. `NuRaftFatalExit: node n2 invoked system_exit(-8): N8: Peer's lastLogIndex is too large.` Seed 2 @ 3065.80 ms, fingerprint `0x172ac283ea1e68d9`, `[REPLAY MATCH]`; 39 snapshots created / 6 applied. Exit **0** (expected bug reproduced). | 1 seed: 1 passed, 0 failed; 127 created / 22 applied; `No violations found in 1 seeds.` Exit **1** under `--expect-bug` (no bug found); exit **0** when run without `--expect-bug`. |
| `--mode snapshot-chaos --seeds 25 --threads 2 --no-shrink` | 2 seeds: 1 passed, 1 failed — Seed 2 N8, fingerprint `0x172ac283ea1e68d9`, `[REPLAY MATCH]`; 166 created / 20 applied. Exit **1**. | 25 seeds: **25 passed, 0 failed**; 3201 created / 447 applied; `No violations found in 25 seeds.` Exit **0**. |
| `--mode chaos --seeds 25 --threads 2 --no-shrink --expect-bug` **(unrelated control)** | 10 seeds: 9 passed, 1 failed — Seed 10 `RaftStateMachineSafety` split-brain at `log_idx=217`, fingerprint `0x2c1cd5137c909e7d`, `[REPLAY MATCH]`. Exit **0**. | Identical: 10 seeds, 9 passed, 1 failed — Seed 10, same fingerprint `0x2c1cd5137c909e7d`, `[REPLAY MATCH]`. Exit **0**. The patch does not change this unrelated violation. |
| `--mode membership-chaos --seeds 25 --threads 2 --no-shrink` **(control)** | 25/25 passed; 2236 created / 313 applied; reconfig added=109, removed=61. Exit **0**. | 25/25 passed; 2236 created / 313 applied; added=109, removed=61. Exit **0**. Identical counts. |
| `--mode snapshot-chaos --max-append-size 100 --seeds 50 --threads 2 --no-shrink` | 48 seeds: 47 passed, 1 failed — Seed 48 N8 @ 4010.81 ms, fingerprint `0xc2cbdca9aa94da34`, `[REPLAY MATCH]`; 6448 created / 517 applied. Exit **1**. | 50 seeds: **50 passed, 0 failed**; 6807 created / 543 applied; `No violations found in 50 seeds.` Exit **0**. |

No patched run produced any `NuRaftFatalExit`, `N8`, `N16`, or `AdapterError` line.

## 5. Reproduction Commands (Windows PowerShell)

Path placeholders: `<repo>` = DetLoom repository root; `<scratch>` = a gitignored scratch directory (not tracked; the verification run used `<repo>/build-verify-695/`); `<pristine-checkout>` = a clean checkout of pinned `063bb93e`; `<mingw-bin>` / `<cmake-bin>` / `<ninja-bin>` = local toolchain `bin` directories.

### 5.1 Scratch copies and patch check

```powershell
Copy-Item <pristine-checkout> <scratch>\nuraft-src-baseline -Recurse
Copy-Item <pristine-checkout> <scratch>\nuraft-src-patched  -Recurse
git -C <scratch>\nuraft-src-patched apply --check `
  <repo>\showcase\nuraft\patches\upstream-695-community-alt.patch
git -C <scratch>\nuraft-src-patched apply `
  <repo>\showcase\nuraft\patches\upstream-695-community-alt.patch
```

### 5.2 Patched DST showcase build

```powershell
cmake -S <repo> -B <scratch>\build-nuraft-695-patched `
  -G Ninja -DCMAKE_BUILD_TYPE=Release `
  -DDETLOOM_BUILD_NURAFT_SHOWCASE=ON `
  -DDETLOOM_NURAFT_SOURCE_DIR=<scratch>\nuraft-src-patched `
  -DDETLOOM_WERROR=ON -DDETLOOM_BUILD_TESTS=OFF -DDETLOOM_BUILD_EXAMPLES=OFF
cmake --build <scratch>\build-nuraft-695-patched --target nuraft_dst_showcase
```

### 5.3 DST runs

```powershell
$base  = <repo>\build-nuraft\showcase\nuraft\nuraft_dst_showcase.exe
$patch = <scratch>\build-nuraft-695-patched\showcase\nuraft\nuraft_dst_showcase.exe

& $base   --mode snapshot-chaos --seed 2 --seeds 1 --expect-bug
& $patch  --mode snapshot-chaos --seed 2 --seeds 1
& $base   --mode snapshot-chaos --seeds 25 --threads 2 --no-shrink
& $patch  --mode snapshot-chaos --seeds 25 --threads 2 --no-shrink
& $base   --mode chaos --seeds 25 --threads 2 --no-shrink --expect-bug
& $patch  --mode chaos --seeds 25 --threads 2 --no-shrink --expect-bug
& $base   --mode membership-chaos --seeds 25 --threads 2 --no-shrink
& $patch  --mode membership-chaos --seeds 25 --threads 2 --no-shrink
& $base   --mode snapshot-chaos --max-append-size 100 --seeds 50 --threads 2 --no-shrink
& $patch  --mode snapshot-chaos --max-append-size 100 --seeds 50 --threads 2 --no-shrink
```

### 5.4 Native repro

Core objects and the standalone executable are compiled against the respective source copy; run `n8` / `n16` from an empty working directory (the test writes `srv1..3.log`, `base.log` there).

```powershell
g++ -std=c++20 -O2 -w -pthread `
  -DSSL_LIBRARY_NOT_FOUND=1 -DLOGGER_NO_COLOR=1 -D_Printf_format_string_= `
  -I<src>\include -I<src>\include\libnuraft -I<src>\src `
  -I<src>\tests -I<src>\tests\unit -I<src>\examples `
  showcase\nuraft\native_pr657_repro.cxx `
  <src>\tests\unit\fake_network.cxx <src>\examples\logger.cc <src>\examples\in_memory_log_store.cxx `
  libnuraft_core.a -o native_repro.exe

.\native_repro.exe n8  ; Get-Content srv3.log -Tail 8
.\native_repro.exe n16 ; Get-Content srv3.log -Tail 8
```

## 6. Not Verified / Limitations

- **Issue-body two-file patch was not tested.** The issue body proposes removing the `set_next_log_idx(resp.get_next_idx())` call in the append-entries response handler and gating the N16 check on `!p.is_snapshot_sync_needed()`. The comment author explicitly said they did not test that patch; neither did we. Only the commented use-site clamp was evaluated.
- **No Linux / sanitizer run.** All results are Windows MinGW GCC 15.2.0 only; Linux GCC/Clang, ASan, and UBSan builds were not run against the patched source.
- **Upstream test suite not run.** NuRaft's own CTest unit/fixture suite was not executed on the patched copy; verification is limited to the DetLoom native repro and DST campaigns listed above.
- **`snp == nilptr` edge not exercised.** The patch keeps `limit = cur_nxt_idx` when `get_last_snapshot()` returns null; the issue's noted edge case (new leader with no snapshot yet) was not triggered by our cases.
- **No real Asio TCP end-to-end.** The patched source was not exercised over real kernel TCP / OS threads (`native_pr657_asio_repro.cxx`); evidence is FakeNetwork + DetLoom simulated UDP only.
- **Store-path audit not exhaustive.** The comment notes `handle_install_snapshot_resp()` stores a declined-snapshot index the same way, and that a store-point-only clamp was insufficient. We verified the use-site clamp on our two native cases and the listed campaigns, but did not exhaustively audit every peer-index store path for residual over-horizon values.
- **No soak / long-run testing.** Only the seeded campaigns in §4 were run; behavior under extended runtime, mixed failure rates, or other seed ranges is untested.
- **Patched-run fingerprints differ from baseline** (the patched schedule proceeds further into the workload); this is expected and no replay mismatch was observed.
- **Maintainer position unknown.** As of 2026-12-28 there is no maintainer comment, approved PR, or merged commit for #695; whether the maintainers will accept this approach is open.

## 7. Artifacts on Disk

All scratch artifacts live in a gitignored scratch directory (`build-verify-695/` for the recorded run) and are not tracked; the only repository-tracked deliverables are the patch file under `showcase/nuraft/patches/` and this documentation.

- Saved patch: `showcase/nuraft/patches/upstream-695-community-alt.patch`
- Scratch source copies: `<scratch>/nuraft-src-baseline/`, `<scratch>/nuraft-src-patched/`
- Patched DST build: `<scratch>/build-nuraft-695-patched/`
- Captured stdout and server logs: `<scratch>/runs/` (`base-n8`, `base-n16`, `patch-n8`, `patch-n16`, `dst-base-seed2`, `dst-patch-seed2`, `dst-base-snap25`, `dst-patch-snap25`, `dst-base-chaos25`, `dst-patch-chaos25`, `dst-base-membership25`, `dst-patch-membership25`, `dst-base-snap100`, `dst-patch-snap100`)
