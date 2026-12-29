# Case Study: Deterministic Simulation of Unmodified `eBay/NuRaft` Consensus Core

This case study documents how **DetLoom** integrates an existing, non-coroutine C++ Raft implementation — the consensus core of [**eBay/NuRaft**](https://github.com/eBay/NuRaft) — without modifying any upstream source files, and deterministically reproduces and shrinks a `RaftStateMachineSafety` invariant violation inside DetLoom's simulation harness.

---

## 1. Scope, Evidence Levels, and Modeling Assumptions

To keep claims strictly aligned with verifiable evidence, this case study separates four distinct statements:

| Statement | Status in This Repository |
| --- | --- |
| Unmodified `eBay/NuRaft` core at pinned commit `063bb93e5d56200e75209c7651de39e44bfc2694` (current upstream `master` HEAD) is compiled verbatim | **Verified** (`showcase/nuraft/CMakeLists.txt`, `GIT_SHALLOW FALSE`, 0 upstream files edited) |
| Under `--mode chaos`, a `RaftStateMachineSafety` conflict is consistently observed and replayed (consistent with [ClickHouse#134150](https://github.com/ClickHouse/ClickHouse/issues/134150)) | **Verified** (Seed 10, `log_idx=217`, fingerprint `0x2c1cd5137c909e7d`, `[REPLAY MATCH]`, plus `ddmin` shrink & CI regression) |
| Under `--mode snapshot-chaos`, a fatal Leader crash (`NuRaftFatalExit: N8_peer_last_log_idx_too_large`) is observed, shrunk to 4 partition/heal events, **and independently reproduced without DetLoom** on `eBay/NuRaft`'s native `FakeNetwork` (`N8` + companion `N16_snapshot_for_peer_not_found`) | **Verified** (DetLoom Seed 2, `3065.80 ms`, fingerprint `0x172ac283ea1e68d9`, `ddmin 13 -> 4` events; native `FakeNetwork` repro triggers both `N8` at `handle_append_entries.cxx:498` and `N16` at `handle_snapshot_sync.cxx:121`) |
| Upstream review / fix for the `RECEIVING_SNAPSHOT` `N8`/`N16` defects | **Issue independently confirmed by a community contributor; alternative patch verified by DetLoom on native repro, real Asio TCP, Linux ASan+UBSan, upstream NuRaft CTest, and DST campaigns; PR [`eBay/NuRaft#699`](https://github.com/eBay/NuRaft/pull/699) opened by `sdg-28` (NOT merged upstream)** ([`eBay/NuRaft#695`](https://github.com/eBay/NuRaft/issues/695), traced to [PR #657](https://github.com/eBay/NuRaft/pull/657) `18aa1fb2`; [comment 8132664832](https://github.com/eBay/NuRaft/issues/695#issuecomment-8132664832) by `budspencersp`, 2026-12-27; as of 2026-12-28 master HEAD is still `063bb93e`, PR #699 open with 2 commits / 4 files / +217 — see [UPSTREAM_695_FIX_VERIFICATION.md](UPSTREAM_695_FIX_VERIFICATION.md); residual join/snapshot paths are disclosed in the PR's known-gaps section) |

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

The self-contained adapter lives in [`showcase/nuraft/nuraft_detloom_adapter.hpp`](../showcase/nuraft/nuraft_detloom_adapter.hpp) (~1,600 LOC) with the CLI driver in [`showcase/nuraft/nuraft_dst_showcase.cpp`](../showcase/nuraft/nuraft_dst_showcase.cpp) (~1,100 LOC). It compiles NuRaft's 24 pure-C++ consensus `.cxx` files without Boost, Asio, OpenSSL, or Zlib:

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

# Inject one deterministic code-internal failpoint at the adapter's peer-RPC delivery seam
./build-nuraft/showcase/nuraft/nuraft_dst_showcase \
  --mode replay --seed 10 --nodes 3 --duration-ms 2000 --failpoint nuraft.rpc.deliver:1.0:1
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

#### 3) Snapshot Chaos (`--mode snapshot-chaos --seed 2 --seeds 1 --expect-bug`)

```text
=== DetLoom Real-World DST Showcase: Unmodified eBay/NuRaft ===
  Mode: snapshot-chaos | Nodes: 5 | max_append_size: 1 | snapshot_distance: 10 | Seeds: 2..2 | Threads: 1
  Completed 1 seeds: 0 passed, 1 failed
  Snapshots created: 39 | applied: 6

[INVARIANT VIOLATION IN SIMULATION]
  Failing seed : 2
  Failed at    : 3065.80 ms (virtual time)
  Fingerprint  : 0x172ac283ea1e68d9
  Violation    : NuRaftFatalExit: node n2 invoked system_exit(-8): N8: Peer's lastLogIndex is too large.
  Replay check : 0x172ac283ea1e68d9 [REPLAY MATCH]

[SHRINKING FAULT SCHEDULE WITH ddmin...]
  Reduced faults: 13 -> 4 events (14 ddmin trials)
  Minimal violation @ 3065.80ms: NuRaftFatalExit: node n2 invoked system_exit(-8): N8: Peer's lastLogIndex is too large.
  Minimal fault schedule:
  [0] 350.00ms partition_group {n1,n2} | {n5,n4,n3}
  [1] 1401.00ms heal_all * -> *
  [2] 1780.00ms partition_group {n3,n5} | {n4,n2,n1}
  [3] 2824.00ms heal_all * -> *
```

`N8` also reproduces under NuRaft's default `max_append_size = 100` (`--mode snapshot-chaos --max-append-size 100 --seeds 50 --threads 2 --no-shrink`: Seed 48, `4010.81 ms`, fingerprint `0xc2cbdca9aa94da34`, `[REPLAY MATCH]`, across 6,448 created / 517 applied snapshots) and under dynamic cluster reconfiguration (`--mode membership-chaos --max-append-size 100`: Seed 13, `2729.65 ms`, fingerprint `0x722478f137b2c989`, `[REPLAY MATCH]`, after `add_srv`/`remove_srv` cycles; 180-seed `membership-chaos` scans across `snapshot-distance=0` and `snapshot-distance=10` with `max_append_size=1` passed 180/180 across 738 `add_srv` and 401 `remove_srv` transitions with zero false positives).

#### 3b) Deterministic Code-Internal Failpoint (`--failpoint nuraft.rpc.deliver:1.0:1`)

```bash
./build-nuraft/showcase/nuraft/nuraft_dst_showcase \
  --mode replay --seed 10 --nodes 3 --duration-ms 2000 --failpoint nuraft.rpc.deliver:1.0:1
```

```text
=== DetLoom x eBay/NuRaft Replay (seed=10) ===
  Elections: 1 | Writes submitted: 75 | App commits: 222
  Determinism check: fp1=0xa8144756373f08e5 fp2=0xa8144756373f08e5 [REPLAY MATCH]
  Status: PASSED (no violation on this seed)
  Failpoints fired: nuraft.rpc.deliver=1
```

`nuraft.rpc.deliver` is evaluated in the adapter's peer-RPC receive loop; on its first evaluation with `prob=1.0, max_fires=1` it drops that arriving request before `server->deliver_rpc(*req)`, records trace note `FAILPOINT nuraft.rpc.deliver drop <type>` and coverage milestone `failpoint:nuraft.rpc.deliver`, and the sender recovers through the existing 65ms RPC timeout/retry path. With no `--failpoint` flag the point is unregistered/disabled, producing the unchanged baseline outputs and fingerprints above. For `--mode chaos --seed 10 --seeds 1 --nodes 3 --duration-ms 2000 --no-shrink --failpoint nuraft.rpc.deliver` the campaign also passes with `Failpoints fired: nuraft.rpc.deliver=1`; malformed specs (including locale decimal comma, hex floats, whitespace, `inf`, trailing characters) and duplicate names exit 2, and `tests/test_failpoint.cpp` has 16 scenarios (13 as of Round 9; 3 auxiliary-thread binding/lifetime/determinism scenarios added in Round 10). Unknown/unwired names are protected by `expect_sometimes("failpoint:<name>")`: campaign mode enforces it via `all_coverage_met()`, and replay mode now explicitly applies `unmet_sometimes()` before choosing its verdict, so `--mode replay --seed 10 --nodes 3 --duration-ms 2000 --no-shrink --failpoint nuraft.rpc.typo:1.0:1` exits 1 `INCONCLUSIVE` with `nuraft.rpc.typo=0` instead of silently passing. The shared CLI probability parser (`showcase/common/failpoint_cli.hpp`) is now locale-independent.

---

## 4. Root-Cause Analysis

### 4.1 Fatal Leader Crash on `RECEIVING_SNAPSHOT` (`N8` & `N16`, Verified on Native `eBay/NuRaft`)

1. **Bug A — `N8_peer_last_log_idx_too_large` (`src/handle_append_entries.cxx:1358-1362`, introduced by [eBay/NuRaft PR #657](https://github.com/eBay/NuRaft/pull/657) `18aa1fb2`)**:
   - Line 1348 already handles `prev_next_log > resp.get_next_idx()`. The `else` branch (`RECEIVING_SNAPSHOT`) is therefore only entered when `resp.get_next_idx() >= prev_next_log`.
   - PR #657 added `if (resp.get_next_idx() > 0) p->set_next_log_idx(resp.get_next_idx());` without clamping to the leader's `precommit_index_ + 1`.
   - On a follower receiving a multi-object snapshot, `state_->set_receiving_snapshot(true)` is persisted on the **first** chunk (`handle_snapshot_sync.cxx:509-511`) while uncommitted logs from an earlier isolated term remain in `log_store_` until finalization (`is_done()`).
   - If leadership transfers mid-snapshot to a leader whose `cur_nxt_idx < follower.next_slot()`, the follower declines the new leader's `AppendEntries` with `(next_idx = follower.next_slot(), extra_order = RECEIVING_SNAPSHOT)`. The leader jumps `p->next_log_idx` above `cur_nxt_idx`, and the next `create_append_entries_req` (`handle_append_entries.cxx:496-501`, evaluated **before** `is_snapshot_sync_needed()` at line 517) aborts the leader process with `N8_peer_last_log_idx_too_large` / `_sys_exit(-1)`.
2. **Bug B — Companion `N16_snapshot_for_peer_not_found` (`src/handle_snapshot_sync.cxx:118-131`)**:
   - Even when `follower.next_slot() <= leader.cur_nxt_idx` (bypassing `N8`, or under a naive clamp to `cur_nxt_idx`), if `last_log_idx > leader.last_snapshot->get_last_log_idx()` (or `snp == nilptr`), `is_snapshot_sync_needed()` enters `create_sync_snapshot_req()` and immediately aborts the leader with `N16_snapshot_for_peer_not_found` / `_sys_exit(-1)`.
3. **Zero-DetLoom Native Verification (Step-by-Step Guide for Independent Reproduction)**:
   - To let anyone verify both `N8` and `N16` without trusting DetLoom's adapter or simulated UDP network, [`showcase/nuraft/native_pr657_repro.cxx`](../showcase/nuraft/native_pr657_repro.cxx) provides a standalone ~145 LOC reproducer that includes **only** `eBay/NuRaft` headers and uses NuRaft's own `FakeNetwork`, `inmem_log_store`, `TestSm`, and `TestMgr`.

   **Option A — Reuse the `libnuraft_core` & fetched NuRaft source from a DetLoom build (Linux/macOS):**
   ```bash
   # 1. Build DetLoom's NuRaft target once (fetches unmodified eBay/NuRaft @ 063bb93e)
   cmake -S . -B build-nuraft -DCMAKE_BUILD_TYPE=Release -DDETLOOM_BUILD_NURAFT_SHOWCASE=ON
   cmake --build build-nuraft --target nuraft_core --parallel

   # 2. Compile the standalone native reproducer directly against unmodified NuRaft
   NURAFT=build-nuraft/_deps/upstream_nuraft-src
   g++ -std=c++20 -O2 \
     -I"$NURAFT/include" -I"$NURAFT/include/libnuraft" -I"$NURAFT/src" \
     -I"$NURAFT/tests" -I"$NURAFT/tests/unit" -I"$NURAFT/examples" \
     showcase/nuraft/native_pr657_repro.cxx \
     "$NURAFT/tests/unit/fake_network.cxx" \
     "$NURAFT/examples/logger.cc" \
     "$NURAFT/examples/in_memory_log_store.cxx" \
     build-nuraft/showcase/nuraft/libnuraft_core.a \
     -pthread -o build-nuraft/native_pr657_repro

   # 3. Reproduce Bug A (N8) and Bug B (N16) — both abort Leader S3; inspect srv3.log
   mkdir -p /tmp/nuraft_repro && cd /tmp/nuraft_repro
   "$OLDPWD/build-nuraft/native_pr657_repro" n8  ; tail -n 8 srv3.log
   "$OLDPWD/build-nuraft/native_pr657_repro" n16 ; tail -n 8 srv3.log
   ```

   **Option B — Verify on Windows (MinGW GCC, PowerShell):**
   ```powershell
   $nuraft = "build-nuraft\_deps\upstream_nuraft-src"
   g++ -std=c++20 -O2 `
     -I"$nuraft\include" -I"$nuraft\include\libnuraft" -I"$nuraft\src" `
     -I"$nuraft\tests" -I"$nuraft\tests\unit" -I"$nuraft\examples" `
     showcase\nuraft\native_pr657_repro.cxx `
     "$nuraft\tests\unit\fake_network.cxx" `
     "$nuraft\examples\logger.cc" `
     "$nuraft\examples\in_memory_log_store.cxx" `
     build-nuraft\showcase\nuraft\libnuraft_core.a `
     -pthread -o build-nuraft\native_pr657_repro.exe

   .\build-nuraft\native_pr657_repro.exe n8  ; Get-Content srv3.log -Tail 8
   .\build-nuraft\native_pr657_repro.exe n16 ; Get-Content srv3.log -Tail 8
   ```

   **Expected output in `srv3.log` on unmodified `eBay/NuRaft @ 063bb93e`:**
   - `n8` aborts with:
     ```text
     [INFO] peer 1 was in snapshot sync mode, re-sending a snapshot. peers next log idx: 14, resp next idx: 16 [handle_append_entries.cxx:1364]
     [INFO] received extra order: RECEIVING_SNAPSHOT [handle_append_entries.cxx:1371]
     [ERRO] Peer's lastLogIndex is too large 15 v.s. 14, [handle_append_entries.cxx:498, create_append_entries_req()]
     ```
   - `n16` aborts with:
     ```text
     [INFO] peer 1 was in snapshot sync mode, re-sending a snapshot. peers next log idx: 12, resp next idx: 12 [handle_append_entries.cxx:1364]
     [DEBG] send snapshot peer 1, peer log idx: 11, my starting idx: 11, my log idx: 14, last_snapshot_log_idx: 10, snapshot sync needed: 1 [handle_append_entries.cxx:573]
     [ERRO] system is running into fatal errors, failed to find a snapshot for peer 1 (snapshot null: 0, snapshot doesn't contais lastLogIndex: 1) [handle_snapshot_sync.cxx:121]
     [ERRO] last log idx 11, snp last log idx 10 [handle_snapshot_sync.cxx:127]
     ```

4. **End-to-End Real Asio TCP Verification (`showcase/nuraft/native_pr657_asio_repro.cxx`)**:
   - To eliminate even the FakeNetwork gap, [`showcase/nuraft/native_pr657_asio_repro.cxx`](../showcase/nuraft/native_pr657_asio_repro.cxx) runs **3 unmodified `nuraft::raft_launcher` nodes communicating over real `127.0.0.1:21101..21103` kernel TCP sockets via unmodified `nuraft::asio_service` and real OS threads** (zero DetLoom, zero FakeNetwork, using `asio_service::options::read_req_meta_` to model the network partition).
   - Verified verbatim on unmodified `eBay/NuRaft @ 063bb93e` + standalone `asio-1-24-0`:
     - **`n8` over real `127.0.0.1` TCP**:
       ```text
       [step4] S1 received chunk 0 (is_receiving_snapshot=1, next_slot=18); isolated S2 mid-snapshot!
       [S1 L3 handle_append_entries:844] appended extra order RECEIVING_SNAPSHOT
       [S3 L2 create_append_entries_req:498] Peer's lastLogIndex is too large 17 v.s. 14,
       [REAL_ASIO_TCP_FATAL_EXIT] node=S3 exit_code=-8
       EXIT_CODE=-1
       ```
     - **`n16` over real `127.0.0.1` TCP**:
       ```text
       [step4] S1 received chunk 0 (is_receiving_snapshot=1, next_slot=13); isolated S2 mid-snapshot!
       [S1 L3 handle_append_entries:844] appended extra order RECEIVING_SNAPSHOT
       [S3 L2 create_sync_snapshot_req:121] system is running into fatal errors, failed to find a snapshot for peer 1 (snapshot null: 0, snapshot doesn't contais lastLogIndex: 1)
       [REAL_ASIO_TCP_FATAL_EXIT] node=S3 exit_code=-16
       EXIT_CODE=-1
       ```

5. **Independent verification of the community-contributor alternative fix and upstream PR (2026-12-28)**: A contributor alternative patch posted to [`eBay/NuRaft#695`](https://github.com/eBay/NuRaft/issues/695#issuecomment-8132664832) (`budspencersp`, 2026-12-27) clamps the peer's `next_log_idx` at the use site in `create_append_entries_req`. DetLoom's independent check reproduced both N8/N16 on the unmodified baseline and confirmed the two native cases, the real Asio TCP harness (`n8`/`n16` baseline fatal `-8`/`-16` → patched survives with ASan+UBSan), the Windows DST full matrix plus Linux ASan+UBSan retained DST checks (baseline Seed 2; patched Seed 2/25/50; patched `chaos` Seed 10), and the DST Seed 2 / Seed 48 N8 exits no longer occur under the patch, while the unrelated Seed 10 `RaftStateMachineSafety` violation and `membership-chaos` baseline are unchanged (Windows control evidence). Upstream NuRaft's own Linux suite passes under the patch: `ctest` 11/11 in Release and 11/11 under ASan+UBSan (both no-Asio), plus all 17 binaries in an Asio-enabled Debug ASan `./runtests.sh`; the new regression test fails 0/2 (`-8`/`-16`) on baseline and passes 2/2 patched. PR [`eBay/NuRaft#699`](https://github.com/eBay/NuRaft/pull/699) was opened by `sdg-28` on 2026-12-28 (head `7473381`, 2 commits, 4 files, +217; code commit `af92f4a` authored by `budspencersp`). This proposal is **not merged upstream** and has not been maintainer-endorsed; residual join/snapshot paths and untested Windows full-suite/UBSan-Asio gaps are documented in [UPSTREAM_695_FIX_VERIFICATION.md](UPSTREAM_695_FIX_VERIFICATION.md).

### 4.2 `RaftStateMachineSafety` Divergence in `--mode chaos` (Seed 10) & `--mode transfer-chaos` (Seed 41, `eBay/NuRaft#553`)

1. **Leadership Transfer + Learner Reconfiguration (`--mode transfer-chaos --snapshot-distance 0 --seed 41 --seeds 1 --expect-bug`, default `max_append_size = 100`)**:
   - With `yield=2` leadership-transfer events and one learner add/remove reconfiguration (CLI trace reports `request=0, set_priority=0`), DetLoom's `LinearizabilityChecker` caught a silent `RaftStateMachineSafety` split-brain commit on **Seed 41** (`log_idx=25`, `1167.91 ms`, fingerprint `0xd899bf2ed8476882`, `[REPLAY MATCH]`; fresh re-run archived at [`docs/evidence/nuraft_553_seed41_transfer_chaos.log`](evidence/nuraft_553_seed41_transfer_chaos.log)) and shrank the schedule via `ddmin` from **12 -> 2 fault events** (12 trials; `yield=2 request=0`), where the minimal violation occurs at `log_idx=29`.
   - Inspecting upstream `eBay/NuRaft @ 063bb93e` (`src/raft_server.cxx:1448-1464, 1525-1565`, `src/handle_custom_notification.cxx:210-247`, `src/handle_vote.cxx:259-275`) confirms this is open, unfixed **[`eBay/NuRaft#553`](https://github.com/eBay/NuRaft/issues/553)**: `yield_leadership()` and `request_leadership()` lack `!peer_srv_conf->is_learner()` / `!is_learner()` guards, allowing a non-voting Learner to become Leader. DetLoom demonstrates that this escalates beyond role confusion into a **Raft State Machine Safety split-brain commit** (initial violation at `log_idx=25`; the ddmin-minimal schedule reproduces a conflicting commit at `log_idx=29` while the remaining voters form a legal quorum and elect a competing Leader). Upstream evidence comment: [`eBay/NuRaft#553` comment 8139279596](https://github.com/eBay/NuRaft/issues/553#issuecomment-8139279596).
2. **`--mode chaos` Seed 10 (`log_idx=217`, related to [ClickHouse#134150](https://github.com/ClickHouse/ClickHouse/issues/134150))**:
   - **`src/handle_append_entries.cxx` (`raft_server::get_expected_committed_log_idx`)**: Sorts `matched_indexes` across voting peers and passes `matched_indexes[quorum_idx]` to `commit()` without checking `log_store_->term_at(idx) == state_->get_term()` (Raft §5.4.2 / Figure 8).
   - **`src/raft_server.cxx` (`raft_server::become_leader`)**: Resets `next_log_idx`, streaming state, and heartbeat timers for each peer, without resetting `peer::matched_idx_` to `0` across leadership transitions.

---

## 5. Jepsen-Style Client Linearizability Verification (`--mode linearizability` & `--mode stale-read`)

Beyond internal Raft log-index safety (`RaftStateMachineSafety`), `showcase/nuraft/` wires DetLoom's Porcupine/Wing-Gong `LinearizabilityChecker` directly into three concurrent client coroutines issuing overlapping `Put`, quorum-replicated `Get` (`GET:<key>`), and atomic `Cas` (`CAS:<key>:<expected>:<new>`) operations against unmodified `eBay/NuRaft` (`max_append_size = 100`) under shifting quorum partitions, host pauses, and crashes:

- **Quorum-linearizable reads (`--mode linearizability --seeds 100 --threads 4`)**: **100/100 seeds passed** with zero violations and zero search-limit timeouts, verifying **3,246 `Put`s, 3,961 quorum `Get`s, and 2,051 atomic `CAS` operations** (9,258 concurrent operations total).
- **Unsafe local leader read negative control (`--mode stale-read --seeds 20 --expect-bug`)**: Serving `Get` directly from `KvStateMachine::local_get()` whenever `srv->is_leader()` returns true (a common production Raft mistake) is deterministically caught on **Seed 7** (`0xfb51b651cd1e6aff [REPLAY MATCH]`, `Linearizability: key 'k0' (113 ops)`), and `ddmin` shrinks the 10-event fault schedule down to **1 single partition** (`[0] 220.00ms partition_group {n3,n5} | {n1,n2,n4}`) in 16 trials.

---

## 6. Improvements Fed Back Into DetLoom Core

Dogfooding DetLoom on NuRaft directly drove three core improvements:

1. **Liveness-guarded synchronous `VirtualDisk` / `HostDisk` APIs** (`write_file_sync`, `pwrite_sync`, `append_sync`, `fsync_sync`, `rename_file_sync`, `read_file_sync`) so non-coroutine storage interfaces can use page-cache and crash-consistency simulation without rewriting to coroutines.
2. **Atomic `FaultAction::PartitionGroup` + `ChaosConfig::group_partition_weight`** (supporting bidirectional cuts, one-way cuts, and `keep_existing`), allowing `ddmin` to shrink quorum partitions as single events rather than $O(N^2)$ pairwise edges.
3. **Single umbrella header (`#include "detloom/detloom.hpp"`)** for downstream test harnesses.
