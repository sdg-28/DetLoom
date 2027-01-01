# Cross-System Case Study: SQLite and LevelDB under Deterministic Failure

## Executive summary

DetLoom exercises two unmodified storage engines through different native integration seams. LevelDB is an LSM engine with a WAL, MANIFEST, CURRENT, SSTables, background compaction, and pinned snapshots. SQLite is a B-tree engine with rollback journals or WAL, page-level locking, checkpoints, VFS sync, and multi-connection read marks. The same `VirtualDisk` crash model and replay-oriented oracles make their results comparable while preserving their different storage semantics.

The comparison is an engineering result, not a claim that either engine is universally crash-safe under every real filesystem. The campaigns use pinned upstream revisions and document their modeled boundaries.

## Evidence matrix

| Dimension | LevelDB 1.23 | SQLite 3.49.1 |
|---|---|---|
| Native seam | `leveldb::EnvWrapper` / `DiskEnv` | custom `sqlite3_vfs` |
| Primary consistency unit | WAL record, MANIFEST/CURRENT metadata, SSTable set | page writes, rollback/WAL frames, journal mode and checkpoint state |
| Recovery oracle | full recovered DB must match a prefix of the acknowledged history | exact ACID/reference state plus `PRAGMA integrity_check == ok` |
| Crash campaign | 200/200, 2,268 crashes, 1,222 compactions, 562 torn WALs | 200/200, 4,118 crashes, 1,449 torn writes, 230 nested recovery crashes |
| MVCC campaign | 100/100, 530 pinned snapshots, 1,575 checksum-verified checks, 516 compactions | 100/100, 689 overlapping WAL snapshots, 1,545 isolation checks, 705 power losses |
| Additional stress | background compaction failpoint and missing directory sync | 3-connection WAL locks, checkpoint modes, pragma transitions and sync failpoint |
| Upstream finding | no LevelDB defect observed. Found and fixed a `VirtualDisk` rename model bug | reproduced an SQLite transaction-leak bug with a zero-DetLoom native SQL reproducer |

## What the comparison demonstrates

### Different integration seams are useful

LevelDB can be exercised through its `Env` abstraction, which exposes file and background-worker behavior. SQLite requires a VFS because its correctness depends on page I/O, sync flags, WAL shared-memory locks and directory durability. DetLoom can compare outcomes without forcing either engine into a coroutine rewrite.

### A common oracle must remain engine-specific

A prefix-atomic history oracle is appropriate for LevelDB's acknowledged write history. SQLite requires an ACID oracle because rollback journal and WAL recovery expose page-level and transaction-level states. Reusing one generic pass/fail rule would hide real failures.

### Failure injection has different meanings

A LevelDB compaction write failure becomes a sticky background error and rejects later writes until a fresh DB instance is opened. SQLite's sync failure aborts the transaction and can be retried after recovery. Both are valid behavior classes and should not be scored by the same recovery expectation.

### Positive campaigns and negative controls belong together

Both harnesses include injected missing-sync or failpoint controls. A passing durable campaign alone is weak evidence. The negative controls demonstrate that the oracle catches malformed or lost durability when the adapter intentionally violates its contract.

## Reproduction commands

```bash
# LevelDB
cmake -S . -B build-leveldb -DDETLOOM_BUILD_LEVELDB_SHOWCASE=ON
cmake --build build-leveldb --target leveldb_crash_fuzz --parallel
./build-leveldb/showcase/leveldb/leveldb_crash_fuzz --mode fuzz --seeds 200 --ops 60
./build-leveldb/showcase/leveldb/leveldb_crash_fuzz --mode snapshot-mvcc --seeds 100 --ops 45

# SQLite
cmake -S . -B build-sqlite -DDETLOOM_BUILD_SQLITE_SHOWCASE=ON
cmake --build build-sqlite --target sqlite_crash_fuzz --parallel
./build-sqlite/showcase/sqlite/sqlite_crash_fuzz --mode fuzz --journal both --seeds 200 --ops 45
./build-sqlite/showcase/sqlite/sqlite_crash_fuzz --mode wal-mvcc --seeds 100 --ops 45
```

## Boundaries

These results do not claim bit-exact OS thread scheduling for LevelDB's background worker or production filesystem behavior inside a physical power cut. SQLite's VFS models the documented sync and directory semantics but does not replace testing on real filesystems. The SQLite transaction-leak finding and the LevelDB adapter fix are separate findings. Neither should be used to imply an upstream fix without the upstream project's response.

## Suggested public framing

> The same deterministic failure framework found two different classes of storage behavior. LevelDB's Env seam supports WAL, compaction and snapshot recovery checks. SQLite's VFS seam exposes page, WAL, checkpoint and multi-connection behavior. Both pass their durable campaigns and fail their injected negative controls, while their engine-specific oracles preserve the differences that matter.
