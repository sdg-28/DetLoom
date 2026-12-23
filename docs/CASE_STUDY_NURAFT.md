# Case Study: Deterministic Simulation of Unmodified `eBay/NuRaft` Consensus Core

This case study documents how **DetLoom** integrates an existing, non-coroutine C++ Raft implementation — the consensus core of [**eBay/NuRaft**](https://github.com/eBay/NuRaft) — without modifying any upstream source files, and deterministically reproduces and shrinks a `RaftStateMachineSafety` invariant violation inside DetLoom's simulation harness.

---

## 1. Scope, Evidence Levels, and Modeling Assumptions

To keep claims strictly aligned with verifiable evidence, this case study separates four distinct statements:

| Statement | Status in This Repository |
| --- | --- |
| Unmodified `eBay/NuRaft` core at pinned commit `063bb93e5d56200e75209c7651de39e44bfc2694` is compiled verbatim | **Verified** (`showcase/nuraft/CMakeLists.txt`, `GIT_SHALLOW FALSE`, 0 upstream files edited) |
| Under DetLoom's deterministic simulation adapter, a `RaftStateMachineSafety` conflict is consistently observed and replayed | **Verified** (Seed 10, `log_idx=217`, fingerprint `0x2c1cd5137c909e7d`, `[REPLAY MATCH]`, plus `ddmin` shrink & CI regression) |
| DetLoom's simulation model is identical to every production Asio/TCP NuRaft deployment | **Not claimed** (see modeling differences below) |
| Independent third-party / upstream maintainer confirmation of root cause and fix | **Not yet established** (code-inspection hypothesis documented below; no upstream CVE claimed) |

[ClickHouse/ClickHouse#134150](https://github.com/ClickHouse/ClickHouse/issues/134150) reports related Keeper/NuRaft commitment and cross-term replication tracking problems. Whether the same mechanism explains Seed 10 remains open.

The simulator wraps each state file and the entire log in a length and FNV-1a checksum. A torn or legacy unframed log recovers as empty. This models loss of the whole file and changes trace fingerprints. FNV detects accidental damage and provides no authentication. Live EIO or ENOSPC makes an otherwise passing run inconclusive because the adapter cannot guarantee persistence. Writes from a dead incarnation are discarded.

### Explicit Simulation Modeling Differences vs. Production NuRaft

- **Transport**: The adapter bridges `nuraft::rpc_client` / `rpc_listener` over DetLoom's simulated `UdpSocket` (2–10ms base latency, 1% drop, 12% reorder up to +18ms, 65ms RPC timeout) rather than Asio TCP streams.
- **Replication batching**: Default showcase CLI uses `raft_params::with_max_append_size(1)` (configurable via `--max-append-size`) to increase log-step granularity during partition shifts.
- **Scheduling & Clocks**: Background commit/append OS threads are replaced by `DetLoomGlobalMgr` dispatching `commit_in_bg_exec(0)` / `append_entries_in_bg_exec()` on DetLoom's single-threaded `Scheduler`. Wall-clock `peer::reconn_backoff_` is disabled via NuRaft's `debugging_options::disable_reconn_backoff_`.
- **Storage**: `log_store` and `state_mgr` persist serialized state onto DetLoom's synchronous `HostDisk` (`VirtualDisk`). In `--mode chaos`, `durable_fsync=true` flushes both temp files and unlink tombstones; `--mode missing-fsync` intentionally disables `fsync()` to exercise an `[INJECTED DURABILITY FAULT]`.
- **Cross-STL Replay Scope**: While DetLoom's own core engine is bit-identical across GCC, Clang, AppleClang, and MSVC, unmodified upstream `eBay/NuRaft` iterates `std::unordered_map<int32, ptr<peer>> peers_` (`raft_server.hxx:1493`). Consequently, exact pinned seeds and fingerprints (`0x2c1cd5137c909e7d` / `0xa671b8e8f63e15e5`) match across identical STL implementations (`libstdc++` on Linux GCC Release, Linux GCC ASan+UBSan, and Windows MinGW GCC), whereas `MSVC STL` follows its own deterministic hash-bucket iteration order and independently verifies `[REPLAY MATCH]`, `ddmin` shrinking, and JSONL trace invariants.

---

## 2. Integrating a Non-Coroutine C++ Library into DetLoom

The self-contained adapter lives in [`showcase/nuraft/nuraft_detloom_adapter.hpp`](../showcase/nuraft/nuraft_detloom_adapter.hpp) (~970 LOC) with the CLI driver in [`showcase/nuraft/nuraft_dst_showcase.cpp`](../showcase/nuraft/nuraft_dst_showcase.cpp) (~490 LOC). It compiles NuRaft's 24 pure-C++ consensus `.cxx` files without Boost, Asio, OpenSSL, or Zlib:

| NuRaft Interface | DetLoom Primitive | Notes |
| --- | --- | --- |
| `nuraft::global_mgr` (`custom_global_mgr_`) | `DetLoomGlobalMgr` → `Scheduler::schedule_host_now` | Single-threaded execution of `commit_in_bg_exec()` and `append_entries_in_bg_exec()` (**0 OS threads**). |
| `nuraft::delayed_task_scheduler` | `DetLoomTimerScheduler` → `Scheduler::schedule_host_after` | Deterministic election jitter from `HostContext::rng()`, sequence-ordered cancellation (no pointer-order iteration). |
| `nuraft::rpc_client_factory` + `rpc_listener` | `DetLoomRpcEndpoint` over `HostContext::bind_udp` | Rides DetLoom's simulated `Network` (`PartitionGroup`, latency/reorder/drop, pause/crash cleanup, SVG trace arrows). |
| `nuraft::log_store` + `nuraft::state_mgr` | `VirtualDiskLogStore` + `VirtualDiskStateMgr` | Uses liveness-guarded `HostDisk::*_sync` APIs; checks every disk return code and routes I/O failures or `system_exit()` to an explicit `AdapterError` invariant. |
| `nuraft::state_machine` | `KvStateMachine` + `ClusterEnv` Oracle | Checks `AdapterError`, `RaftElectionSafety`, and `RaftStateMachineSafety` after every simulation step. |

### Verdict Classification & Empty-Workload Guard

To avoid false positives or false greens:
- **`INCONCLUSIVE` (exit 1)**: Returned whenever a run produces zero application commits (`--mode replay`) or fails campaign coverage (`!all_coverage_met()`), even if `--expect-bug` is passed.
- **`AdapterError` vs. `RaftStateMachineSafety`**: Disk write/fsync/rename errors and NuRaft `system_exit()` calls trigger `AdapterError` rather than being misclassified as a consensus violation; `--expect-bug` strictly requires `RaftStateMachineSafety:`.
- **`[INVARIANT VIOLATION IN SIMULATION]` vs. `[INJECTED DURABILITY FAULT]`**: Chaos runs on durable `VirtualDisk` (`--mode chaos`) are labeled separately from intentionally un-fsynced crash runs (`--mode missing-fsync`).
- **Strict Replay Verification (`[REPLAY MATCH]`)**: Replay checks verify trace fingerprint, violation reason, failure timestamp, coverage/inconclusive status, and post-`ddmin` shrunk schedule replay agreement.

### Determinism Traps Diagnosed During Integration

DetLoom's replay check and [`tools/trace_diff.py`](../tools/trace_diff.py) exposed three wall-clock dependencies inside unmodified NuRaft, all handled inside the adapter without patching NuRaft:

1. **Serialized `log_entry` timestamps**: `handle_cli_req` stamps `timer_helper::get_timeofday_us()` into each entry, changing serialized disk hashes across runs. Normalized to `0` in `VirtualDiskLogStore::clone_entry`.
2. **Wall-clock reconnection backoff (`peer::reconn_backoff_`)**: Caused non-deterministic reconnect skipping. Disabled via `nuraft::debugging_options::get_instance().disable_reconn_backoff_ = true`.
3. **Wall-clock `last_election_timer_reset_` checks**: Synchronized deterministically from `Scheduler::now()` inside `SimRaftServer` before virtual election timeouts and `pre_vote_request` handling.

---

## 3. Reproducible Results

### Build & Run

```bash
cmake -S . -B build-nuraft -DCMAKE_BUILD_TYPE=Release -DDETLOOM_BUILD_NURAFT_SHOWCASE=ON
cmake --build build-nuraft --target nuraft_dst_showcase --parallel

# Run full NuRaft CTest checks (CLI negative tests + chaos showcase)
ctest --test-dir build-nuraft -R '^detloom_nuraft_' --output-on-failure

# Reproduce Seed 10 with ddmin shrinking and JSONL trace export
./build-nuraft/showcase/nuraft/nuraft_dst_showcase \
  --mode chaos --seeds 25 --threads 2 --trace-out nuraft_seed10.jsonl
python3 tools/render_trace.py nuraft_seed10.jsonl -o nuraft_seed10.html

# Run injected missing-fsync durability scenario
./build-nuraft/showcase/nuraft/nuraft_dst_showcase \
  --mode missing-fsync --seed 4 --seeds 1 --no-shrink
```

### Verified Output (Unmodified `eBay/NuRaft @ 063bb93e5d56200e75209c7651de39e44bfc2694`)

#### 1) Chaos Simulation (`--mode chaos --seeds 25 --threads 2`)

```text
=== DetLoom Real-World DST Showcase: Unmodified eBay/NuRaft ===
  Mode: chaos | Nodes: 5 | max_append_size: 1 | Seeds: 1..25 | Threads: 2
  Completed 10 seeds: 9 passed, 1 failed

[INVARIANT VIOLATION IN SIMULATION]
  Failing seed : 10
  Failed at    : 7743.38 ms (virtual time)
  Fingerprint  : 0x2c1cd5137c909e7d
  Violation    : RaftStateMachineSafety: State Machine Safety violated at log_idx=217:
                 node n1 committed 'k1=v257_n1_t4' (term 4 @ 6584.98ms),
                 but node n5 committed 'k1=v269_n5_t5' (term 5 @ 7743.38ms)
  Replay check : 0x2c1cd5137c909e7d [REPLAY MATCH]

[SHRINKING FAULT SCHEDULE WITH ddmin...]
  Reduced faults: 23 -> 18 events (186 ddmin trials)
  Minimal violation @ 7852.67ms: RaftStateMachineSafety: State Machine Safety violated at log_idx=217:
    node n1 committed 'k1=v257_n1_t4' (term 4 @ 6584.98ms),
    but node n5 committed 'k1=v269_n5_t5' (term 5 @ 7852.67ms)
```

#### 2) Injected Durability Fault (`--mode missing-fsync --seed 4 --seeds 1 --no-shrink`)

```text
=== DetLoom Real-World DST Showcase: Unmodified eBay/NuRaft ===
  Mode: missing-fsync | Nodes: 5 | max_append_size: 1 | Seeds: 4..4 | Threads: 1
  Completed 1 seeds: 0 passed, 1 failed

[INJECTED DURABILITY FAULT]
  Failing seed : 4
  Failed at    : 6101.55 ms (virtual time)
  Fingerprint  : 0xa671b8e8f63e15e5
  Violation    : RaftStateMachineSafety: State Machine Safety violated at log_idx=98:
                 node n4 committed 'k2=v99_n4_t5' (term 5 @ 2883.22ms),
                 but node n5 committed 'k1=v140_n5_t16' (term 16 @ 6101.55ms)
  Replay check : 0xa671b8e8f63e15e5 [REPLAY MATCH]
```

---

## 4. Code-Inspection Hypothesis (Pending Independent Verification)

Inspecting `eBay/NuRaft @ 063bb93e5d56200e75209c7651de39e44bfc2694` highlights two candidate mechanisms consistent with the observed `log_idx=217` divergence:

1. **`src/handle_append_entries.cxx` (`raft_server::get_expected_committed_log_idx`)**: Sorts `matched_indexes` across voting peers and passes `matched_indexes[quorum_idx]` to `commit()` without checking `log_store_->term_at(idx) == state_->get_term()` (Raft §5.4.2 / Figure 8).
2. **`src/raft_server.cxx` (`raft_server::become_leader`)**: Resets `next_log_idx`, streaming state, and heartbeat timers for each peer, without resetting `peer::matched_idx_` to `0` across leadership transitions.

Establishing whether these two points fully account for production NuRaft deployments requires testing under NuRaft's native Asio/TCP stack and review by upstream maintainers.

---

## 5. Improvements Fed Back Into DetLoom Core

Dogfooding DetLoom on NuRaft directly drove three core improvements:

1. **Liveness-guarded synchronous `VirtualDisk` / `HostDisk` APIs** (`write_file_sync`, `pwrite_sync`, `append_sync`, `fsync_sync`, `rename_file_sync`, `read_file_sync`) so non-coroutine storage interfaces can use page-cache and crash-consistency simulation without rewriting to coroutines.
2. **Atomic `FaultAction::PartitionGroup` + `ChaosConfig::group_partition_weight`** (supporting bidirectional cuts, one-way cuts, and `keep_existing`), allowing `ddmin` to shrink quorum partitions as single events rather than $O(N^2)$ pairwise edges.
3. **Single umbrella header (`#include "detloom/detloom.hpp"`)** for downstream test harnesses.
