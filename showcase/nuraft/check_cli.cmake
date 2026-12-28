include(${CMAKE_CURRENT_LIST_DIR}/../../cmake/DetLoomCliCheck.cmake)
macro(check_cli expected pattern)
    detloom_check_cli(output "${DEMO}" 30 "${expected}" "${pattern}" ${ARGN})
endmacro()

check_cli(2 "Invalid" --mode typo)
check_cli(2 "Invalid" --seed 10bad)
check_cli(2 "Invalid" --seed 18446744073709551615 --seeds 2)
check_cli(2 "Invalid" --duration-ms 9223372036855)
check_cli(2 "Invalid" --nodes 2147483647)
foreach(arg IN ITEMS seeds nodes threads duration-ms max-append-size)
    check_cli(2 "Invalid" --${arg} 0)
endforeach()
check_cli(2 "Invalid" --snapshot-distance -1)
check_cli(2 "Invalid" --disk-io-error-rate 1.5)
check_cli(2 "Invalid" --disk-enospc-rate -0.1)
check_cli(2 "Invalid" --disk-enospc-rate nan)
check_cli(2 "Invalid --failpoint value" --failpoint :)
check_cli(2 "Invalid --failpoint value" --failpoint x:1.5)
check_cli(2 "Invalid --failpoint value" --failpoint x:nan)
check_cli(2 "Invalid --failpoint value" --failpoint x:0.5:abc)
check_cli(2 "Invalid --failpoint value" --failpoint x:0,5)
check_cli(2 "Invalid --failpoint value" --failpoint x:0x1p-1)
check_cli(2 "Invalid --failpoint value" --failpoint x:inf)
check_cli(2 "Invalid --failpoint value" --failpoint x:1.0abc)
check_cli(2 "Invalid --failpoint value" --failpoint "x: 0.5")
check_cli(2 "Invalid --failpoint value" --failpoint "x:0.5 ")
check_cli(2 "Invalid --failpoint value" --failpoint x:-0.5)
check_cli(2 "Invalid --failpoint value" --failpoint x:+.5)
check_cli(2 "Invalid --failpoint value" --failpoint x:1e+)
check_cli(2 "Invalid --failpoint value" --failpoint x:1e-)
check_cli(2 "Unknown or incomplete argument" --failpoint)
check_cli(2 "Duplicate --failpoint name" --failpoint x --failpoint x)
check_cli(1 "INCONCLUSIVE" --mode replay --duration-ms 1 --failpoint x:.5)
check_cli(1 "INCONCLUSIVE" --mode replay --duration-ms 1 --failpoint x:1.)
check_cli(1 "INCONCLUSIVE" --mode replay --duration-ms 1)
check_cli(1 "INCONCLUSIVE" --mode replay --duration-ms 1 --expect-bug)
check_cli(1 "INCONCLUSIVE" --seeds 1 --duration-ms 1)
check_cli(1 "INCONCLUSIVE" --seeds 1 --duration-ms 1 --expect-bug)
check_cli(2 "Failed to write" --mode replay --duration-ms 1 --trace-out "${CMAKE_CURRENT_BINARY_DIR}")
check_cli(0 "INJECTED DURABILITY FAULT" --mode missing-fsync --seeds 20 --no-shrink --expect-bug)

function(check_replay mode seed time fp)
    check_cli(0 "REPLAY MATCH" --mode ${mode} --seed ${seed} --seeds 1 --no-shrink --expect-bug)
    foreach(field IN ITEMS "Failing seed : ${seed}\n" "Failed at    : ${time} ms" "Fingerprint  : ${fp}\n")
        string(FIND "${output}" "${field}" position)
        if(position EQUAL -1)
            message(FATAL_ERROR "Missing ${field} in ${output}")
        endif()
    endforeach()
endfunction()

# Upstream eBay/NuRaft iterates std::unordered_map<int32, ptr<peer>> peers_ (raft_server.hxx:1493),
# so exact seed/fingerprint baselines match across identical STL implementations (libstdc++ on
# Linux GCC & Windows MinGW GCC), while MSVC STL / libc++ follow their own deterministic bucket
# iteration order and still verify REPLAY MATCH, ddmin shrinking, and JSONL invariants below.
if(PIN_LIBSTDCXX_FP)
    check_replay(chaos 10 7743.38 0x2c1cd5137c909e7d)
    check_replay(missing-fsync 4 6101.55 0xa671b8e8f63e15e5)
    check_replay(snapshot-chaos 2 3065.80 0x172ac283ea1e68d9)
    check_cli(0 "Reduced faults: 13 -> 4 events" --mode snapshot-chaos --seed 2 --seeds 1 --expect-bug)
    if(NOT output MATCHES "NuRaftFatalExit:.*N8: Peer's lastLogIndex is too large")
        message(FATAL_ERROR "Expected N8 NuRaftFatalExit in snapshot-chaos seed 2:\n${output}")
    endif()
else()
    check_cli(0 "REPLAY MATCH" --mode chaos --seeds 25 --threads 2 --no-shrink --expect-bug)
    check_cli(0 "Snapshots created:" --mode replay --seed 1 --snapshot-distance 10 --duration-ms 2500)
    if(NOT output MATCHES "REPLAY MATCH")
        message(FATAL_ERROR "Expected REPLAY MATCH in snapshot replay:\n${output}")
    endif()
endif()

# Exercise dynamic membership changes (add_srv / remove_srv) with snapshot_distance=0.
check_cli(0 "Reconfig events  : added=[1-9]" --mode membership-chaos --snapshot-distance 0
    --seeds 3 --threads 2 --no-shrink)

# Exercise Jepsen-style LinearizabilityChecker on unmodified eBay/NuRaft:
# 1) Quorum-replicated Put/Get/CAS must pass with non-zero puts, gets, and CAS ops.
check_cli(0 "No violations found" --mode linearizability --seeds 5 --threads 2 --no-shrink)
if(NOT output MATCHES "Linearizability  : puts=[1-9].*gets=[1-9].*cas=[1-9]")
    message(FATAL_ERROR "Expected non-zero linearizability Put/Get/CAS coverage:\n${output}")
endif()
# 2) Unsafe local leader read (stale-read) must be caught, replayed bit-exactly, and shrunk via ddmin.
check_cli(0 "Linearizability: key" --mode stale-read --seeds 25 --expect-bug)
if(NOT output MATCHES "REPLAY MATCH" OR NOT output MATCHES "Reduced faults:")
    message(FATAL_ERROR "Expected REPLAY MATCH and ddmin shrink for stale-read:\n${output}")
endif()

# 3) Leadership transfer + learner reconfig (eBay/NuRaft#553) escalates to RaftStateMachineSafety split-brain.
if(PIN_LIBSTDCXX_FP)
    check_cli(0 "Reduced faults: 12 -> 2 events" --mode transfer-chaos --snapshot-distance 0
        --seed 41 --seeds 1 --expect-bug)
    if(NOT output MATCHES "RaftStateMachineSafety:")
        message(FATAL_ERROR "Expected RaftStateMachineSafety in transfer-chaos seed 41:\n${output}")
    endif()
else()
    check_cli(0 "REPLAY MATCH" --mode transfer-chaos --snapshot-distance 0
        --seeds 80 --threads 2 --no-shrink --expect-bug)
endif()

# Code-internal failpoint wired into the real NuRaft adapter: replay is deterministic
# and the coverage milestone proves the injected RPC-delivery branch actually ran.
if(PIN_LIBSTDCXX_FP)
    check_cli(0 "0xa8144756373f08e5" --mode replay --seed 10 --nodes 3 --duration-ms 2000
        --failpoint nuraft.rpc.deliver:1.0:1)
else()
    check_cli(0 "REPLAY MATCH" --mode replay --seed 10 --nodes 3 --duration-ms 2000
        --failpoint nuraft.rpc.deliver:1.0:1)
endif()
if(NOT output MATCHES "Failpoints fired: nuraft\\.rpc\\.deliver=1")
    message(FATAL_ERROR "Expected failpoint coverage milestone to fire once:\n${output}")
endif()
check_cli(0 "No violations found" --mode chaos --seed 10 --seeds 1 --nodes 3
    --duration-ms 2000 --no-shrink --failpoint nuraft.rpc.deliver)
if(NOT output MATCHES "Failpoints fired: nuraft\\.rpc\\.deliver=1")
    message(FATAL_ERROR "Expected failpoint to fire in campaign mode:\n${output}")
endif()
# Unknown failpoint names must not silently pass: unmet expect_sometimes => INCONCLUSIVE.
check_cli(1 "INCONCLUSIVE" --mode replay --seed 10 --nodes 3 --duration-ms 2000
    --no-shrink --failpoint nuraft.rpc.typo:1.0:1)
if(NOT output MATCHES "Failpoints fired: nuraft\\.rpc\\.typo=0")
    message(FATAL_ERROR "Expected zero fires for unknown failpoint name:\n${output}")
endif()

set(trace "${CMAKE_CURRENT_BINARY_DIR}/short-replay.jsonl")
file(REMOVE "${trace}")
check_cli(0 "REPLAY MATCH" --mode replay --duration-ms 500 --trace-out "${trace}")
file(STRINGS "${trace}" heals REGEX "heal_all")
if(NOT heals)
    message(FATAL_ERROR "Short replay did not heal")
endif()

file(REMOVE "${trace}")
if(PIN_LIBSTDCXX_FP)
    check_cli(0 "Reduced faults: 41 -> 1 events" --mode missing-fsync --seed 7 --seeds 1
        --duration-ms 2000 --expect-bug --trace-out "${trace}")
    file(STRINGS "${trace}" events)
    list(GET events 0 first)
    list(GET events -1 last)
    if(NOT first MATCHES [["detail":"seed=7"]] OR
       NOT last MATCHES [["kind":"invariant_fail"]] OR
       NOT last MATCHES [["actor":"RaftStateMachineSafety"]] OR
       NOT last MATCHES [["time_ns":902541369,]])
        message(FATAL_ERROR "Unexpected minimized trace ending: ${last}")
    endif()
else()
    check_cli(0 "Reduced faults:" --mode missing-fsync --seeds 20 --duration-ms 2000
        --expect-bug --trace-out "${trace}")
    file(STRINGS "${trace}" events)
    list(GET events 0 first)
    list(GET events -1 last)
    if(NOT first MATCHES [["kind":"sim_start"]] OR
       NOT last MATCHES [["kind":"invariant_fail"]] OR
       NOT last MATCHES [["actor":"RaftStateMachineSafety"]])
        message(FATAL_ERROR "Unexpected minimized trace ending: ${last}")
    endif()
endif()
file(REMOVE "${trace}")
