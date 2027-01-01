# Public Impact Plan

This plan turns the verified DetLoom evidence into reusable public communication. It does not claim upstream acceptance or global priority.

## Core message

DetLoom runs unmodified NuRaft, LevelDB, and SQLite under deterministic failure schedules. It produced three distinct outcomes:

- NuRaft N8/N16 fatal Leader exits reproduce in DetLoom, NuRaft FakeNetwork, and real Asio TCP. The issue is reported in [eBay/NuRaft#695](https://github.com/eBay/NuRaft/issues/695). The proposed fix is tracked in [PR #699](https://github.com/eBay/NuRaft/pull/699), which remains unmerged unless a later upstream check says otherwise.
- The NuRaft Seed 10 state-machine conflict is independently related to [ClickHouse#134150](https://github.com/ClickHouse/ClickHouse/issues/134150).
- LevelDB 1.23 passed the tested recovery and MVCC campaigns. A real bug was found and fixed in DetLoom's VirtualDisk rename durability model.

## Priority channels

### 1. Upstream technical threads

Add one concise comment to NuRaft #695 only when it contains new evidence. Include the exact commit, the native repro command, the two fatal messages, the Asio TCP result, and the PR #699 link. Do not repeat a status-only bump.

Reply to substantive maintainer questions with a minimal reproducer and one artifact link. Keep the alternative patch clearly labeled as community-proposed and independently verified.

### 2. Repository landing page

Keep the README focused on one short proof table. Link to the full case studies, postmortem, native repro source, and upstream-fix verification. Put the strongest reproducible command above the long narrative.

### 3. Release and engineering communities

Prepare a short release note or blog post for deterministic testing, storage-engine, distributed-systems, and C++ reliability communities. The first paragraph should lead with the three-layer NuRaft evidence. The second should explain the LevelDB and SQLite controls. Avoid presenting simulated findings as production incidents.

### 4. Conference or meetup submission

Use a title such as `Finding Real Failure Paths in Unmodified C++ Systems with Deterministic Simulation`. Structure it around evidence closure: deterministic schedule, native FakeNetwork, real TCP, patch verification, and storage recovery. A live demo should use the checked-in commands and pinned revisions.

## Reusable evidence bundle

- `showcase/nuraft/native_pr657_repro.cxx`
- `showcase/nuraft/native_pr657_asio_repro.cxx`
- `docs/UPSTREAM_695_FIX_VERIFICATION.md`
- `docs/CASE_STUDY_NURAFT.md`
- `docs/CASE_STUDY_LEVELDB.md`
- `docs/TECHNICAL_POSTMORTEM.md`
- Release `v1.3.0`

## Rules for credibility

- Say `reproduced on pinned revision`, not `universal bug`, until upstream merges a fix.
- Separate upstream defects, related public reports, and DetLoom model defects.
- Include negative controls and exact exit codes.
- Keep CI status and upstream status date-stamped.
- Do not send comments, issue updates, or release announcements automatically. Obtain approval immediately before external posting.

## Next 30-day sequence

1. Publish one concise NuRaft #695 evidence comment after checking the current thread.
2. Publish a repository discussion or blog post with the evidence bundle and a five-minute reproduction path.
3. Submit a lightning talk or meetup proposal using the same material.
4. Recheck #695 and #699 weekly for maintainer feedback, recording only substantive changes.
5. If upstream merges or rejects the patch, update the case study and release notes with the exact decision.
