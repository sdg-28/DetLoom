# DetLoom Roadmap — post-v1.3.0 Planning (2026-12-30)

This document records the mid-term direction review after the v1.3.0 failpoint slices and the immediate release-closure work. It is a planning artifact, not a claim of completed features; every acceptance criterion below is measurable from the repository, local commands, or CI.

## 1. Baseline at planning time

- **Release baseline:** v1.3.0 (published 2026-12-30 as annotated tag `v1.3.0` → commit `e06ebfcc`; GitHub Release [`DetLoom v1.3.0`](https://github.com/sdg-28/DetLoom/releases/tag/v1.3.0), id `503911809`) packages deterministic code-internal failpoints, the cross-thread `FailpointThreadBinding` API, and failpoint seams in three unmodified C/C++ systems:
  - `eBay/NuRaft @ 063bb93e`: `nuraft.rpc.deliver` (peer-RPC drop, timeout/retry recovery).
  - `SQLite 3.49.1`: `sqlite.vfs.sync` (VFS `xSync` returns `SQLITE_IOERR_FSYNC`, rollback/crash/retry scenario).
  - `google/leveldb 1.23`: `leveldb.compaction.write` (`DiskEnv` background worker `.ldb` append returns `Status::IOError`, sticky `bg_error_` probe, crash-image recovery, bounded retry).
- **Core seams beyond failpoints:** deterministic scheduler/TCP/disk/chaos/trace, `VirtualDisk` crash model, `FaultSchedule` JSON persistence, linearizability/coverage oracles.
- **Verification baseline:** core CTest 10/10; NuRaft + LevelDB showcase CTest 16/16; SQLite showcase CTest 13/13; `detloom_failpoint` 16/16; CI matrix 14 jobs (Ubuntu GCC Release/NDEBUG, Ubuntu GCC ASan+UBSan, Ubuntu Clang, macOS AppleClang, Windows MSVC, NuRaft/SQLite showcase jobs, LevelDB recovery matrix).
- **External / upstream state (recheck before relying on it):**
  - `eBay/NuRaft#695` Open, `#553` Open, PR `#699` Open / unmerged / blocked with no maintainer review; pinned `master` remains `063bb93e`. No maintainer commitment is assumed.
  - SQLite Bug Forum thread `db14d43b0e38` is publicly visible `Status: Open`, 1 original post, 0 replies.
  - LevelDB 1.23 remains pinned at `99b3c03b`; no upstream change planned by DetLoom.

## 2. Candidate directions, trade-offs, and priority

| Priority | Direction | Why it matters | Cost / risk | Decision |
| --- | --- | --- | --- | --- |
| **P0 (completed)** | **v1.3.0 release closure**: version 1.3.0, CHANGELOG/release notes/README/HANDOVER/roadmap, annotated tag, GitHub Release, release-commit CI verification (same commit as tag) | Freezes three completed failpoint slices and cross-thread API into a reproducible public artifact; resolves stale `Unreleased`/v1.2.0 references; no code behavior change | Low: docs + CMake version + tag/release; main risk is stale claims/links, checked by independent review | **Selected, executed, and published in Round 11** |
| **P1 (now)** | **Failpoint depth for v1.3.x / v1.4.0**: multi-point SQLite guard generalization; failpoint-run manifest/summary; auxiliary-thread multi-evaluator determinism boundary audit; LevelDB multi-point coverage (e.g. manifest/rename) only if upstream semantics stay honest | Extends proven failpoint capability without inventing new adapters; closes Round 9/10 non-blocking notes | Medium: concurrency/determinism semantics and docs must stay exact; new points risk false confidence | Next code candidate after release; start with low-risk guard/manifest/test work and require independent review |
| **P2** | **Core hardening & packaging**: clean install/find_package consumer test across platforms, sanitizer soak matrix, trace/diff usability, and public API/ABI compatibility notes | Makes DetLoom easier to adopt and catches packaging regressions; directly testable in CI | Medium: CI time and cross-platform MSVC/macOS quirks; keep zero-dependency core | Bundle with P1 where small; do not expand scope into new transports |
| **P3** | **Fourth unmodified real-system showcase** (e.g. RocksDB, SQLite multi-thread, or another storage/consensus target) | Broadens real-world evidence beyond three systems | High: fetch/pin/build cost, platform variability, long-running CI, risk of shallow coverage | Defer until P1/P2 stabilize; require a failure mode that existing three showcases cannot express |
| **P4** | **Upstream follow-up**: monitor `eBay/NuRaft#699`, `#695`, `#553`, SQLite forum thread; respond only to substantive maintainer feedback; preserve evidence | External validation/impact, but response timing is outside our control | Low local cost; must not bump/noise or fabricate status | Time-gated background track; no proactive bump without new evidence |
| **P5** | **Release automation / packaging polish**: changelog lint, release-note template, tagged CI job | Reduces repeated release mistakes after the manual v1.3.0 closure | Low-medium; only worthwhile after two data points | Evaluate after v1.3.0; do not block release on it |

**Ordering rationale:** shipping the already-verified v1.3.0 first makes the public contract unambiguous and gives P1/P2 a stable baseline. P1 then improves depth around a proven seam rather than adding breadth; P3 is deliberately last because it has the heaviest CI/maintenance cost and the least urgent acceptance signal.

## 3. Milestones and measurable acceptance

### M0 — v1.3.0 release closure (current milestone, 2026-12-30)

Acceptance:

- `CMakeLists.txt` `project(DetLoom VERSION 1.3.0 ...)`; installed `DetLoomConfigVersion.cmake` reports `PACKAGE_VERSION "1.3.0"` and `SameMajorVersion` compatibility.
- `CHANGELOG.md` has a dated `## [1.3.0] — 2026-12-30` section (no stale `Unreleased` header for shipped entries); `docs/RELEASE_NOTES_v1.3.0.md` exists, links are valid, and all numbers/fingerprints match current docs/tests.
- `README.md`, `docs/HANDOVER.md`, and `docs/ROADMAP.md` describe v1.3.0 and the prioritized plan without claiming unverified platforms or upstream acceptance.
- Full local regression remains green: core CTest **10/10**, NuRaft + LevelDB **16/16**, SQLite **13/13**, `detloom_failpoint` **16/16**; baseline hashes unchanged.
- Annotated tag `v1.3.0` pushed to `origin`; GitHub Release `DetLoom v1.3.0` published (non-draft, non-prerelease, latest) with body matching `docs/RELEASE_NOTES_v1.3.0.md`; release page returns HTTP 200 and API confirms tag/commit.
- Independent adversarial review reports **APPROVE** with 0 blockers; external verification agent completes **>= 2 retrieval rounds** with URL + credibility grades.

**Status (2026-12-30): met.** Version/package version verified (`1.3.0`, `SameMajorVersion`); annotated tag and GitHub Release verified via API/HTML (`503911809`, latest, non-draft/non-prerelease, body byte-matches notes); independent adversarial review **APPROVE** (0 blockers, `review_round11.md`); external verification **>= 2 retrieval rounds** (`round11_v1_3_0_release_verification.md`); local regression 10/10 core, 16/16 NuRaft+LevelDB, 13/13 SQLite, 16/16 failpoint with baselines unchanged. **CI caveat:** release-commit run #33 (`e06ebfcc`) was 13/14 success because `macOS AppleClang (Release)` queued ~15 min and was cancelled with 0 steps on attempt 1 and rerun attempt 2 (no code step failed); pre-release run #31 on code identical apart from docs/CMake version passed 14/14 including the same macOS job. Re-check macOS runner availability on the next push; do not treat #33's overall conclusion as code-test failure.

### M1 — Failpoint depth and guardrails (next)

Candidate deliverables (slice small, additive):

- Generalize harness failpoint-name guards (e.g. SQLite scenario validates configured names instead of hard-coding one string) with negative tests proving unknown/duplicate names cannot silently pass.
- Add a deterministic failpoint-run summary/coverage assertion demonstration and document multi-evaluator limits explicitly; keep existing CLI output/fingerprints unchanged when failpoint options are absent.
- Add cross-platform install/consumer smoke check to CI or a scripted local check.

Acceptance: all existing suites and baselines unchanged; new tests fail before fix/pass after; independent review APPROVE; CI 14 jobs green; docs synced.

### M1 review (2027-01-02)

The existing implementation already covers the main guardrails: malformed and duplicate failpoint specs, mode mismatch, unknown-name INCONCLUSIVE, probability-zero controls, bounded and unlimited fire behavior, replay matching, and trace-note assertions. Local verification passed detloom_failpoint, detloom_leveldb_cli, and detloom_nuraft_cli after rebuilding stale binaries. The remaining M1 work is intentionally narrower: add a portable machine-readable run summary and extend the same summary contract to SQLite without changing default-off fingerprints.

### M2 — Core packaging / tooling hardening

- Clean install + `find_package(DetLoom)` consumer build using `detloom::detloom` on Linux/Windows/macOS CI; verify C++20 compile features and version file.
- Optional trace-diff/render smoke coverage in CLI tests if low cost; keep core zero-dependency.

Acceptance: documented commands reproduce locally on Windows and green in CI; no public API break; no fingerprint change.

### M3+ — Fourth showcase (only if justified)

Gate: a concrete fault/consistency path not already covered by NuRaft/SQLite/LevelDB, a pinned unmodified upstream revision, bounded CI time, deterministic seed/replay and clear modeling-boundary disclosure. Acceptance: new showcase CTest suite + replay fingerprints + case study, with all legacy suites still green.

## 4. Immediate next step chosen

M0 is complete and published. The SQLite/LevelDB cross-system case study is complete and linked from the README. The next coding milestone is **M1 failpoint depth and guardrails**. Start with a machine-readable failpoint-run summary and generalized configured-name validation, then add regression tests while preserving default-off fingerprints. NuRaft upstream follow-up remains a background track and should only receive substantive updates.
