# Technical Post Draft: Deterministic Failure Testing Across C++ Systems

## Summary

DetLoom is a deterministic failure-testing harness for existing C and C++ systems. It connects to synchronous and callback-based interfaces without requiring a coroutine rewrite. The repository currently contains three integration case studies: eBay/NuRaft, Google LevelDB 1.23, and SQLite 3.49.1.

The purpose of this post is to report reproducible engineering evidence. It does not claim global priority, universal production impact, or upstream acceptance where those facts have not been established.

## What was tested

### NuRaft

The pinned eBay/NuRaft revision is `063bb93e`. The project reproduced two fatal snapshot-transfer paths:

- `N8_peer_last_log_idx_too_large`
- `N16_snapshot_for_peer_not_found`

The paths were reproduced in three environments:

1. DetLoom deterministic simulation
2. NuRaft's own `FakeNetwork` and in-memory test components
3. Three unmodified NuRaft nodes using real `127.0.0.1` Asio TCP sockets and real operating-system threads

The real TCP reproducer is checked in at [`native_pr657_asio_repro.cxx`](../showcase/nuraft/native_pr657_asio_repro.cxx). The issue is tracked in [eBay/NuRaft#695](https://github.com/eBay/NuRaft/issues/695). A community-proposed alternative fix was independently tested by DetLoom and is tracked in [PR #699](https://github.com/eBay/NuRaft/pull/699). At the time of writing, that PR is not merged and no maintainer acceptance is assumed.

The separate Seed 10 `RaftStateMachineSafety` conflict is related to the mechanism discussed in [ClickHouse#134150](https://github.com/ClickHouse/ClickHouse/issues/134150). It is reported separately from N8/N16.

### LevelDB

The pinned Google LevelDB revision is 1.23 at `99b3c03b`. The harness tested WAL recovery, MANIFEST/CURRENT transitions, SSTable writes, compaction, injected worker failures, and overlapping `GetSnapshot()` views.

The documented campaigns include 200/200 crash-fuzz seeds and 100/100 snapshot-MVCC seeds. No upstream LevelDB defect is claimed from these runs. The concrete bug found during this work was in DetLoom's own `VirtualDisk` rename durability model. It was fixed and covered by regression tests.

### SQLite

The harness integrates the unmodified SQLite 3.49.1 amalgamation through a custom VFS. It tests rollback journal mode, WAL mode, checkpoints, page-level failures, directory durability and three-connection MVCC.

The project also has a standalone zero-DetLoom reproducer for the observed `OP_Checkpoint` and `PRAGMA table_list` transaction-leak behavior. That finding remains subject to the upstream SQLite project's response.

## Why this matters

The three systems expose different integration seams and require different correctness oracles. LevelDB recovery is checked against an acknowledged-history prefix. SQLite is checked with transaction and integrity invariants. NuRaft is checked with consensus and state-machine safety invariants.

The common method is deterministic fault scheduling, explicit negative controls, replay verification and failure classification. The method is reusable, while the correctness claims remain system-specific.

## Reproduction

The repository pins upstream revisions and includes build commands, CLI checks, JSONL trace export and case-study documents. Start with the [cross-system case study](https://github.com/sdg-28/DetLoom/blob/main/docs/CASE_STUDY_SQLITE_LEVELDB.md), then use the linked native reproducers for the independent checks.

## Limitations

- NuRaft upstream maintainers have not merged the proposed fix at the time of writing.
- The storage campaigns model crash and filesystem semantics through `VirtualDisk`. They do not replace testing on every production filesystem.
- LevelDB background-worker scheduling is controlled and drained for the harness. Full OS scheduling determinism is not claimed.
- The results are reproducible observations on pinned revisions and stated models. They are not a blanket security advisory.

## Links

- [Repository](https://github.com/sdg-28/DetLoom)
- [NuRaft case study](https://github.com/sdg-28/DetLoom/blob/main/docs/CASE_STUDY_NURAFT.md)
- [LevelDB case study](https://github.com/sdg-28/DetLoom/blob/main/docs/CASE_STUDY_LEVELDB.md)
- [SQLite case study](https://github.com/sdg-28/DetLoom/blob/main/docs/CASE_STUDY_SQLITE.md)
- [Upstream NuRaft fix verification](https://github.com/sdg-28/DetLoom/blob/main/docs/UPSTREAM_695_FIX_VERIFICATION.md)
