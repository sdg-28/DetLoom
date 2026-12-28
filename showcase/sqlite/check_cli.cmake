include(${CMAKE_CURRENT_LIST_DIR}/../../cmake/DetLoomCliCheck.cmake)
macro(check_cli expected pattern)
    detloom_check_cli(output "${DEMO}" 60 "${expected}" "${pattern}" ${ARGN})
endmacro()

check_cli(2 "Invalid" --mode typo)
check_cli(2 "Invalid" --journal typo)
check_cli(2 "Invalid" --failpoint :)
check_cli(2 "Invalid --failpoint value" --failpoint sqlite.vfs.sync:1.5)
check_cli(2 "Invalid --failpoint value" --failpoint sqlite.vfs.sync:nan)
check_cli(2 "Invalid --failpoint value" --failpoint sqlite.vfs.sync:0,5)
check_cli(2 "Invalid --failpoint value" --failpoint sqlite.vfs.sync:0x1p-1)
check_cli(2 "Invalid --failpoint value" --failpoint sqlite.vfs.sync:inf)
check_cli(2 "Invalid --failpoint value" --failpoint sqlite.vfs.sync:1.0abc)
check_cli(2 "Invalid --failpoint value" --failpoint "sqlite.vfs.sync: 0.5")
check_cli(2 "Invalid --failpoint value" --failpoint "sqlite.vfs.sync:0.5 ")
check_cli(2 "Invalid --failpoint value" --failpoint sqlite.vfs.sync:-0.5)
check_cli(2 "Invalid --failpoint value" --failpoint sqlite.vfs.sync:+.5)
check_cli(2 "Invalid --failpoint value" --failpoint sqlite.vfs.sync:1e+)
check_cli(2 "Invalid --failpoint value" --failpoint sqlite.vfs.sync:1e-)
check_cli(2 "Invalid --failpoint value" --failpoint sqlite.vfs.sync:0.5:abc)
check_cli(2 "Duplicate --failpoint name" --mode sync-failpoint
    --failpoint sqlite.vfs.sync --failpoint sqlite.vfs.sync)
check_cli(2 "Unknown or incomplete argument" --mode sync-failpoint --failpoint)
check_cli(2 "Invalid --failpoint" --mode replay --seed 1 --ops 24
    --failpoint sqlite.vfs.sync)
check_cli(2 "Invalid" --seed 42bad)
check_cli(2 "Invalid" --seed 18446744073709551615 --seeds 2)
foreach(arg IN ITEMS seeds ops)
    check_cli(2 "Invalid" --${arg} 0)
endforeach()
check_cli(2 "Invalid" --ops 10001)

# Empty/insufficient coverage (1 op with no crash or commit) must be INCONCLUSIVE,
# even when --expect-bug is set.
check_cli(1 "INCONCLUSIVE" --mode replay --seed 1 --ops 1)
check_cli(1 "INCONCLUSIVE" --mode replay --seed 1 --ops 1 --expect-bug)
check_cli(1 "INCONCLUSIVE" --mode fuzz --seed 1 --seeds 1 --ops 1 --expect-bug)

# Unwritable trace path must fail cleanly with exit 2.
check_cli(2 "Failed to write" --mode replay --seed 1 --ops 10 --trace-out "${CMAKE_CURRENT_BINARY_DIR}")

# Bit-exact single-threaded replay checks in both DELETE (rollback journal) and WAL modes.
check_cli(0 "REPLAY MATCH" --mode replay --journal delete --seed 1 --ops 24)
check_cli(0 "REPLAY MATCH" --mode replay --journal wal --seed 2 --ops 24)

# Injected missing-sync must be caught, shrunk via ddmin, replayed bit-exactly, and export JSONL.
set(trace "${CMAKE_CURRENT_BINARY_DIR}/sqlite-missing-sync.jsonl")
file(REMOVE "${trace}")
check_cli(0 "INJECTED FAULT: missing-sync" --mode missing-sync --journal delete
    --seed 1 --seeds 10 --ops 24 --expect-bug --trace-out "${trace}")
if(NOT output MATCHES "REPLAY MATCH" OR NOT output MATCHES "Reduced ops:")
    message(FATAL_ERROR "Expected REPLAY MATCH and ddmin shrink output:\n${output}")
endif()
file(STRINGS "${trace}" events)
list(GET events 0 first)
list(GET events -1 last)
if(NOT first MATCHES [["kind":"sim_start"]] OR
   NOT last MATCHES [["kind":"invariant_fail"]] OR
   NOT last MATCHES [["actor":"SqliteCrashViolation"]])
    message(FATAL_ERROR "Unexpected SQLite minimized trace ending:\nfirst=${first}\nlast=${last}")
endif()
file(REMOVE "${trace}")

# Also verify missing-sync detection in WAL mode.
check_cli(0 "INJECTED FAULT: missing-sync" --mode missing-sync --journal wal
    --seed 1 --seeds 10 --ops 24 --expect-bug)
if(NOT output MATCHES "REPLAY MATCH" OR NOT output MATCHES "Reduced ops:")
    message(FATAL_ERROR "Expected WAL missing-sync REPLAY MATCH and ddmin output:\n${output}")
endif()

# Verify fuzz mode exercises both nested double-crashes and ENOSPC aborts with zero violations.
check_cli(0 "No SQLite crash-consistency violations found" --mode fuzz --journal both --seeds 12 --ops 32)
if(NOT output MATCHES "double_crashes=[1-9]" OR NOT output MATCHES "enospc_aborts=[1-9]")
    message(FATAL_ERROR "Expected non-zero double_crashes and enospc_aborts coverage:\n${output}")
endif()

# Verify 3-connection concurrent WAL MVCC snapshot isolation + checkpoint + crash recovery.
check_cli(0 "No SQLite crash-consistency violations found" --mode wal-mvcc --seeds 24 --ops 40)
if(NOT output MATCHES "mvcc_snapshots=[1-9]" OR NOT output MATCHES "mvcc_checks=[1-9]")
    message(FATAL_ERROR "Expected non-zero WAL MVCC snapshot isolation coverage:\n${output}")
endif()

# Verify auto_vacuum=FULL + nested SAVEPOINT + runtime DELETE/WAL/TRUNCATE/PERSIST journal switching.
check_cli(0 "No SQLite crash-consistency violations found" --mode pragma-chaos --seeds 24 --ops 40)
if(NOT output MATCHES "journal_switches=[1-9]" OR NOT output MATCHES "savepoints=[1-9]")
    message(FATAL_ERROR "Expected non-zero pragma-chaos coverage:\n${output}")
endif()

# Code-internal failpoint on the real VFS xSync boundary: SQLITE_IOERR_FSYNC aborts the
# first transaction, rollback + crash recovery preserve pre/post atomicity, and a bounded
# retry succeeds on a fresh VFS. The coverage milestone proves the injected branch ran.
foreach(mode_pair "delete 1" "wal 2")
    string(REPLACE " " ";" pair "${mode_pair}")
    list(GET pair 0 jmode)
    list(GET pair 1 sseed)
    check_cli(0 "REPLAY MATCH" --mode sync-failpoint --journal ${jmode} --seed ${sseed}
        --failpoint sqlite.vfs.sync:1.0:1)
    foreach(field IN ITEMS "Failpoints fired: sqlite\\.vfs\\.sync=1" "Failpoint aborts: 1"
                           "Retry successes: 1" "Crashes: 1" "Status: PASSED")
        if(NOT output MATCHES "${field}")
            message(FATAL_ERROR "Missing '${field}' in sync-failpoint (${jmode}) output:\n${output}")
        endif()
    endforeach()
endforeach()

# Default-off and probability-0 modes leave the failpoint inactive with identical clean
# behavior; an unknown point name must fail coverage honesty as INCONCLUSIVE.
check_cli(0 "Status: PASSED" --mode sync-failpoint --journal delete --seed 1)
if(NOT output MATCHES "Failpoint aborts: 0" OR NOT output MATCHES "Retry successes: 0")
    message(FATAL_ERROR "Expected zero aborts/retries with failpoint disabled:\n${output}")
endif()
check_cli(0 "Status: PASSED" --mode sync-failpoint --journal delete --seed 1
    --failpoint sqlite.vfs.sync:0)
if(NOT output MATCHES "Failpoints fired: sqlite\\.vfs\\.sync=0")
    message(FATAL_ERROR "Expected zero fires with probability 0:\n${output}")
endif()
check_cli(1 "INCONCLUSIVE" --mode sync-failpoint --journal delete --seed 1
    --failpoint sqlite.vfs.typo:1.0:1)
if(NOT output MATCHES "Failpoints fired: sqlite\\.vfs\\.typo=0")
    message(FATAL_ERROR "Expected zero fires for unknown failpoint name:\n${output}")
endif()
# Unlimited max_fires (0) keeps the fault armed; the scenario must report INCONCLUSIVE
# instead of a false pass or a spurious crash-consistency violation.
check_cli(1 "INCONCLUSIVE" --mode sync-failpoint --journal delete --seed 1
    --failpoint sqlite.vfs.sync:1.0:0)
if(NOT output MATCHES "Failpoint aborts: 8" OR NOT output MATCHES "sqlite\\.vfs\\.sync=8")
    message(FATAL_ERROR "Expected bounded-attempt exhaustion on unlimited failpoint:\n${output}")
endif()
# Scientific notation is parsed locale-independently and can arm the real failpoint.
check_cli(0 "Status: PASSED" --mode sync-failpoint --journal delete --seed 1
    --failpoint sqlite.vfs.sync:1e0:1)
if(NOT output MATCHES "Failpoints fired: sqlite\\.vfs\\.sync=1" OR
   NOT output MATCHES "Failpoint aborts: 1")
    message(FATAL_ERROR "Expected scientific-notation probability to fire once:\n${output}")
endif()

set(trace "${CMAKE_CURRENT_BINARY_DIR}/sqlite-sync-failpoint.jsonl")
file(REMOVE "${trace}")
check_cli(0 "REPLAY MATCH" --mode sync-failpoint --journal wal --seed 2
    --failpoint sqlite.vfs.sync:1.0:1 --trace-out "${trace}")
file(STRINGS "${trace}" events)
if(NOT events)
    message(FATAL_ERROR "Expected non-empty sync-failpoint trace")
endif()
file(STRINGS "${trace}" failnotes REGEX "\"kind\":\"note\",\"actor\":\"failpoint_io\"")
file(STRINGS "${trace}" crashes REGEX "\"kind\":\"host_crash\"")
file(STRINGS "${trace}" restarts REGEX "\"kind\":\"host_restart\"")
if(NOT failnotes OR NOT crashes OR NOT restarts)
    message(FATAL_ERROR "Missing failpoint/host_crash/host_restart events in trace:\n${trace}")
endif()
list(LENGTH failnotes n_notes)
list(GET failnotes 0 first_note)
list(GET failnotes -1 last_note)
if(NOT first_note MATCHES "sync_failpoint_error=" OR NOT last_note MATCHES "retry_succeeded")
    message(FATAL_ERROR "Unexpected failpoint_io notes: first=${first_note} last=${last_note}")
endif()
file(REMOVE "${trace}")
