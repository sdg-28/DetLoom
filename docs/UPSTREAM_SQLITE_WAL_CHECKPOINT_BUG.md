# Upstream SQLite bug report: `SQLITE_LOCKED` from `PRAGMA wal_checkpoint` after fresh WAL switch

## Status

- **Reported:** 2026-12-28 07:49 UTC to the official [SQLite Bug Forum](https://sqlite.org/bugs/forum) via anonymous guest post (no account/email required; confirmation requires a second click within the 3-tick confirmer window).
- **Thread URL:** https://sqlite.org/bugs/forumpost/db14d43b0e38de4c10c87e5b4c236c560d9b006d879d34073ecf92c7403b7f17
- **Current state at reporting time:** `Awaiting Moderator Approval` at submission (body hidden until approved; no duplicate found in bugs-forum search before posting).
- **Latest recheck (2026-12-28):** moderator-approved — live page returns HTTP 200 with full report body visible, `Status: Open`, 1 original anonymous post (2026-12-28 07:49:29) and **0 replies**; the public timeline entry also shows `status: Open` (not `unpublished`). No duplicate report found; no follow-up post added (avoid bumping a complete report; recheck for maintainer replies next pass).
- **Report language:** English Markdown, self-contained minimal SQL + C API control + root-cause analysis; environment and untested platforms disclosed (Windows x64, official prebuilt 3.55.0 CLI, MinGW GCC 15.2.0 build; Linux/MSVC-built amalgamation not tested).

## Summary

On an unmodified fresh/empty database switched directly to WAL with no user transaction:

```sql
ATTACH ':memory:' AS a;
PRAGMA journal_mode = WAL;
PRAGMA wal_checkpoint(PASSIVE);
```

`PRAGMA wal_checkpoint(...)` returns `SQLITE_LOCKED` (rc=6, "database table is locked") for all five modes (`PASSIVE`, `FULL`, `RESTART`, `TRUNCATE`, `NOOP`). Reproduced on:

- SQLite **3.49.1** (2025-02-18 `873d4e27`) — standalone C++ reproducer, 8/8 trigger/mode cases + single-DB self-block (`busy=1`).
- SQLite **3.55.0** (2026-12-07 `c63252be05c68d554991a6c822b67595ea358916c16f2c27d1c611000e56a985`) — same standalone reproducer (release and `-DSQLITE_DEBUG`) and the official Windows x64 `sqlite3.exe` CLI for all five modes.
- C API control `sqlite3_wal_checkpoint_v2(db, NULL, SQLITE_CHECKPOINT_TRUNCATE, ...)` on the same trigger setup succeeds (`rc=0, log=0, ckpt=0`).

Standalone zero-DetLoom reproducer: [`showcase/sqlite/native_wal_checkpoint_repro.cpp`](../showcase/sqlite/native_wal_checkpoint_repro.cpp). CTest target `detloom_sqlite_native_wal_checkpoint_repro` passes.

## Root cause (unmodified SQLite 3.55.0 `sqlite3.c`)

1. `OP_Checkpoint` sets `p->readOnly = 0`, so `db->nVdbeWrite == 1` while `PRAGMA wal_checkpoint(...)` executes.
2. When `main` has just entered WAL mode (`pPager->journalMode == WAL && pPager->pWal == 0`), `sqlite3PagerCheckpoint()` (`sqlite3.c:67920`, added for forum post `fd0f19d229156939`) calls recursive `sqlite3_exec(db, "PRAGMA table_list", 0, 0, 0)` to initialize `pWal`.
3. `PRAGMA table_list` (`p->readOnly == 1`) starts `TRANS_READ` on open B-trees. In `sqlite3VdbeHalt()`, the commit block requires `!sqlite3VtabInSync(db) && db->autoCommit && db->nVdbeWrite == (p->readOnly == 0)` (`sqlite3.c:92439-92441`); with `nVdbeWrite == 1` and `readOnly == 1`, it is false and `vdbeCommit()` is skipped, leaving `TRANS_READ` open.
4. `sqlite3Checkpoint()` (`sqlite3.c:195303-195305`) loops over all open database slots; on an instantiated temp/attached B-tree, `sqlite3BtreeCheckpoint()` (`sqlite3.c:85578`) sees `pBt->inTransaction != TRANS_NONE` and returns `SQLITE_LOCKED`.
5. Separate single-DB observation: with only `main`, after a fresh connection switches to WAL and another idle connection commits a WAL frame, the first `PRAGMA main.wal_checkpoint(TRUNCATE)` returns `busy=1, log=1, checkpointed=1`; a second call returns `busy=0, log=0, checkpointed=0`.

## Local evidence

- Draft/post body saved in organizer artifacts: `...\agents\o_000qMjsIvCw\artifacts\sqlite_wal_checkpoint_bug_report_draft.md`.
- Offline build outputs: `build-sqlite-round5\runs\` (`repro349.txt`, `repro355.txt`, `repro355_dbg.txt`, `cli355_summary.txt`, `forum_preview.html`, `forum_posted.html`).
- Independent adversarial review: `...\agents\s_000qzmidBaA\artifacts\review_round5.md` (Round 5 initial `REQUEST_CHANGES` on environment disclosure and transaction wording, then `APPROVE`).
- Research verification report: `...\agents\s_000qOMuLvVO\artifacts\SQLite_report_channel_and_dup_research_round5.md` (2+ rounds; official bugs-forum rules, duplicate search, latest version/trunk status).

## Follow-up needed

- Wait for SQLite Forum moderator approval; no user account/email action was required for submission. If maintainers request Linux/MSVC confirmation or a git-style patch, address in a follow-up.
- Do not repost while the thread is pending/under discussion.