function(check_cli expected pattern)
    execute_process(COMMAND "${DEMO}" ${ARGN}
        RESULT_VARIABLE code OUTPUT_VARIABLE out ERROR_VARIABLE err TIMEOUT 60)
    if(NOT "${code}" STREQUAL "${expected}" OR NOT "${out}${err}" MATCHES "${pattern}")
        message(FATAL_ERROR "Unexpected result for ${ARGN} (exit ${code})\n${out}\n${err}")
    endif()
    set(output "${out}" PARENT_SCOPE)
endfunction()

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
