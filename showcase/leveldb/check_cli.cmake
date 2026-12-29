include(${CMAKE_CURRENT_LIST_DIR}/../../cmake/DetLoomCliCheck.cmake)
macro(check_cli expected pattern)
    detloom_check_cli(output "${DEMO}" 60 "${expected}" "${pattern}" ${ARGN})
endmacro()

check_cli(2 "Invalid" --mode typo)
check_cli(2 "Invalid" --seed 42bad)
check_cli(2 "Invalid" --seed 18446744073709551615 --seeds 2)
foreach(arg IN ITEMS seeds ops)
    check_cli(2 "Invalid" --${arg} 0)
endforeach()
check_cli(2 "Invalid" --ops 10001)

# Empty/insufficient coverage (1 op with no crash or synced write) must be INCONCLUSIVE,
# even when --expect-bug is set.
check_cli(1 "INCONCLUSIVE" --mode replay --seed 1 --ops 1)
check_cli(1 "INCONCLUSIVE" --mode replay --seed 1 --ops 1 --expect-bug)
check_cli(1 "INCONCLUSIVE" --mode fuzz --seed 1 --seeds 1 --ops 1 --expect-bug)

# Unwritable trace path must fail cleanly with exit 2.
check_cli(2 "Failed to write" --mode replay --seed 1 --ops 10 --trace-out "${CMAKE_CURRENT_BINARY_DIR}")

# Replay mode verifies healthy deterministic execution.
check_cli(0 "REPLAY MATCH" --mode replay --seed 1 --ops 24)

# Injected missing-wal-sync must be caught, shrunk via ddmin, replayed cleanly, and export JSONL.
set(trace "${CMAKE_CURRENT_BINARY_DIR}/leveldb-missing-wal.jsonl")
file(REMOVE "${trace}")
check_cli(0 "INJECTED FAULT: missing-wal-sync" --mode missing-wal-sync --seed 1 --seeds 10
    --ops 24 --expect-bug --trace-out "${trace}")
if(NOT output MATCHES "REPLAY MATCH" OR NOT output MATCHES "Reduced ops:")
    message(FATAL_ERROR "Expected REPLAY MATCH and ddmin shrink output:\n${output}")
endif()
file(STRINGS "${trace}" events)
list(GET events 0 first)
list(GET events -1 last)
if(NOT first MATCHES [["kind":"sim_start"]] OR
   NOT last MATCHES [["kind":"invariant_fail"]] OR
   NOT last MATCHES [["actor":"CrashConsistencyViolation"]])
    message(FATAL_ERROR "Unexpected LevelDB minimized trace ending:\nfirst=${first}\nlast=${last}")
endif()
file(REMOVE "${trace}")

# Injected missing-dir-sync (un-fsynced rename/remove metadata) must roll back CURRENT
# atomically (never tear an fsynced rename source) and shrink cleanly.
check_cli(0 "INJECTED FAULT: missing-dir-sync" --mode missing-dir-sync --seed 1 --seeds 10
    --ops 24 --expect-bug)
if(NOT output MATCHES "REPLAY MATCH" OR NOT output MATCHES "Reduced ops:" OR
   NOT output MATCHES "does not exist")
    message(FATAL_ERROR "Unexpected missing-dir-sync output:\n${output}")
endif()

# Verify overlapping GetSnapshot() MVCC isolation across CompactRange + live crashes.
check_cli(0 "No crash-consistency violations found" --mode snapshot-mvcc --seeds 20 --ops 40)
if(NOT output MATCHES "mvcc_snapshots=[1-9]" OR NOT output MATCHES "mvcc_checks=[1-9]" OR
   NOT output MATCHES "compactions=[1-9]")
    message(FATAL_ERROR "Expected non-zero LevelDB snapshot-mvcc coverage:\n${output}")
endif()

# --- compaction-failpoint: background worker SSTable write failpoint ---
check_cli(2 "Invalid --failpoint value" --failpoint :)
check_cli(2 "Invalid --failpoint value" --failpoint leveldb.compaction.write:1.5)
check_cli(2 "Invalid --failpoint value" --failpoint leveldb.compaction.write:nan)
check_cli(2 "Invalid --failpoint value" --failpoint leveldb.compaction.write:0,5)
check_cli(2 "Invalid --failpoint value" --failpoint leveldb.compaction.write:0x1p-1)
check_cli(2 "Invalid --failpoint value" --failpoint leveldb.compaction.write:inf)
check_cli(2 "Invalid --failpoint value" --failpoint leveldb.compaction.write:1.0abc)
check_cli(2 "Invalid --failpoint value" --failpoint "leveldb.compaction.write: 0.5")
check_cli(2 "Invalid --failpoint value" --failpoint "leveldb.compaction.write:0.5 ")
check_cli(2 "Invalid --failpoint value" --failpoint leveldb.compaction.write:-0.5)
check_cli(2 "Invalid --failpoint value" --failpoint leveldb.compaction.write:+.5)
check_cli(2 "Invalid --failpoint value" --failpoint leveldb.compaction.write:1e+)
check_cli(2 "Invalid --failpoint value" --failpoint leveldb.compaction.write:1e-)
check_cli(2 "Invalid --failpoint value" --failpoint leveldb.compaction.write:0.5:abc)
check_cli(2 "Duplicate --failpoint name" --mode compaction-failpoint
    --failpoint leveldb.compaction.write --failpoint leveldb.compaction.write)
check_cli(2 "Unknown or incomplete argument" --mode compaction-failpoint --failpoint)
check_cli(2 "Invalid --failpoint" --mode replay --seed 1 --ops 24
    --failpoint leveldb.compaction.write)

# Bounded max_fires=1: worker compaction append fails -> DB rejects probes ->
# crash image recovers the synced baseline -> capped retry compaction succeeds.
check_cli(0 "REPLAY MATCH" --mode compaction-failpoint --seed 1
    --failpoint leveldb.compaction.write:1.0:1)
foreach(field IN ITEMS "Failpoints fired: leveldb\\.compaction\\.write=1" "Failpoint aborts: 1"
                       "Retry successes: 1" "Compactions: 2" "Crashes: 1" "Status: PASSED")
    if(NOT output MATCHES "${field}")
        message(FATAL_ERROR "Missing '${field}' in compaction-failpoint output:\n${output}")
    endif()
endforeach()

# Default-off, probability-0, and unknown names remain honest (unknown -> INCONCLUSIVE).
check_cli(0 "Status: PASSED" --mode compaction-failpoint --seed 1)
if(NOT output MATCHES "Failpoint aborts: 0" OR NOT output MATCHES "Retry successes: 0" OR
   NOT output MATCHES "Compactions: 1" OR NOT output MATCHES "Crashes: 0")
    message(FATAL_ERROR "Expected clean default-off compaction scenario:\n${output}")
endif()
check_cli(0 "Status: PASSED" --mode compaction-failpoint --seed 1
    --failpoint leveldb.compaction.write:0)
if(NOT output MATCHES "Failpoints fired: leveldb\\.compaction\\.write=0")
    message(FATAL_ERROR "Expected zero fires with probability 0:\n${output}")
endif()
check_cli(1 "INCONCLUSIVE" --mode compaction-failpoint --seed 1
    --failpoint leveldb.compaction.typo:1.0:1)
if(NOT output MATCHES "Failpoints fired: leveldb\\.compaction\\.typo=0")
    message(FATAL_ERROR "Expected zero fires for unknown failpoint name:\n${output}")
endif()
# Unlimited max_fires (0) stays armed on the retry compaction: INCONCLUSIVE, not a false
# pass and not a spurious crash-consistency violation.
check_cli(1 "INCONCLUSIVE" --mode compaction-failpoint --seed 1
    --failpoint leveldb.compaction.write:1.0:0)
if(NOT output MATCHES "Failpoint aborts: 1" OR NOT output MATCHES "Retry successes: 0" OR
   NOT output MATCHES "leveldb\\.compaction\\.write=2")
    message(FATAL_ERROR "Expected single abort then armed retry on unlimited failpoint:\n${output}")
endif()
# Scientific notation is parsed locale-independently and can arm the real failpoint.
check_cli(0 "Status: PASSED" --mode compaction-failpoint --seed 1
    --failpoint leveldb.compaction.write:1e0:1)
if(NOT output MATCHES "Failpoints fired: leveldb\\.compaction\\.write=1" OR
   NOT output MATCHES "Failpoint aborts: 1" OR NOT output MATCHES "Retry successes: 1")
    message(FATAL_ERROR "Expected scientific-notation probability to fire once:\n${output}")
endif()

set(trace "${CMAKE_CURRENT_BINARY_DIR}/leveldb-compaction-failpoint.jsonl")
file(REMOVE "${trace}")
check_cli(0 "REPLAY MATCH" --mode compaction-failpoint --seed 1
    --failpoint leveldb.compaction.write:1.0:1 --trace-out "${trace}")
file(STRINGS "${trace}" events)
if(NOT events)
    message(FATAL_ERROR "Expected non-empty compaction-failpoint trace")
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
if(NOT first_note MATCHES "compaction_failpoint_error=" OR NOT last_note MATCHES "retry_succeeded")
    message(FATAL_ERROR "Unexpected failpoint_io notes: first=${first_note} last=${last_note}")
endif()
file(REMOVE "${trace}")
