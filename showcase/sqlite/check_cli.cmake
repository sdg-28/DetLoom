function(check_cli expected pattern)
    execute_process(COMMAND "${DEMO}" ${ARGN}
        RESULT_VARIABLE code OUTPUT_VARIABLE out ERROR_VARIABLE err TIMEOUT 60)
    if(NOT "${code}" STREQUAL "${expected}" OR NOT "${out}${err}" MATCHES "${pattern}")
        message(FATAL_ERROR "Unexpected result for ${ARGN} (exit ${code})\n${out}\n${err}")
    endif()
    set(output "${out}" PARENT_SCOPE)
endfunction()

check_cli(2 "Invalid" --mode typo)
check_cli(2 "Invalid" --journal typo)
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
