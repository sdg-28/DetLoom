#include "nuraft_detloom_adapter.hpp"

using namespace detloom_nuraft;

struct Codec : FramedStorage {
    using FramedStorage::append_u64;
    using FramedStorage::fnv1a_64;
};

static std::string word(uint64_t value) {
    std::string out;
    Codec::append_u64(out, value);
    return out;
}

static std::string frame(const std::string& bytes) {
    return word(bytes.size()) + word(Codec::fnv1a_64(bytes)) + bytes;
}

int main() {
    detloom::Sim sim(1);
    detloom::VirtualDisk disk("n1", sim.scheduler(), detloom::Rng(1), sim.trace());
    auto alive = std::make_shared<bool>(true);
    detloom::HostDisk host(&disk, alive);
    StorageErrors errors;
    VirtualDiskLogStore store(host, true, errors);
    auto data = nuraft::buffer::alloc(1);
    data->put(static_cast<nuraft::byte>(42));
    auto entry = nuraft::cs_new<nuraft::log_entry>(7, data);
    store.append(entry);
    VirtualDiskLogStore recovered(host, true, errors);
    if (recovered.next_slot() != 2 || recovered.term_at(1) != 7) return 1;

    const auto original = host.read_file_sync("raft_log.bin");
    if (!original || original->size() < 42) return 2;
    auto damaged = *original;
    damaged.back() ^= 1;
    const auto payload = original->substr(16);
    for (const auto& bad : {damaged, original->substr(0, 41), payload,
                            frame(word(1) + word(UINT64_MAX)),
                            frame(word(UINT64_MAX) + payload.substr(8)),
                            frame(payload.substr(0, 16) + word(UINT64_MAX) + word(0) + "x"),
                            frame(payload.substr(0, 16) + word(8) + word(0) + "x"),
                            frame(payload + "x"),
                            frame(word(1) + word(2) + payload.substr(16) + word(99) + word(0) + "x")}) {
        if (!host.write_file_sync("raft_log.bin", bad)) return 3;
        VirtualDiskLogStore empty(host, true, errors);
        if (empty.next_slot() != 1 || empty.start_index() != 1) return 4;
    }
    *alive = false;
    store.append(entry);
    if (store.flush() || errors.adapter_error || errors.disk_fault) return 5;
    *alive = true;
    detloom::DiskFaultConfig cfg;
    cfg.io_error_rate = 1;
    disk.set_fault_config(cfg);
    store.append(entry);
    if (errors.adapter_error || errors.disk_fault != "write_file_sync EIO") return 6;
    errors.disk_fault.reset();
    cfg.io_error_rate = 0;
    cfg.enospc_rate = 1;
    disk.set_fault_config(cfg);
    store.append(entry);
    if (errors.adapter_error || errors.disk_fault != "write_file_sync ENOSPC") return 7;
    if (store.flush()) return 26; // flush() must surface prior ENOSPC persistence failure
    if (store.compact(1)) return 8; // ENOSPC must fail compact() without dropping logs
    if (store.start_index() != 1) return 9;

    // Reset disk faults and test KvStateMachine logical snapshot + atomic reload + ENOSPC handling.
    cfg.enospc_rate = 0;
    disk.set_fault_config(cfg);
    ClusterEnv env(sim);
    KvStateMachine sender(1, env, host, true, true, []() { return 1ULL; }, [](uint64_t) { return 1ULL; });
    for (int i = 1; i <= 5; ++i) {
        const std::string cmd = "k" + std::to_string(i) + "=v" + std::to_string(i);
        auto b = nuraft::buffer::alloc(cmd.size());
        std::memcpy(b->data_begin(), cmd.data(), cmd.size());
        b->pos(0);
        sender.commit(static_cast<nuraft::ulong>(i), *b);
    }
    auto cluster_cfg = nuraft::cs_new<nuraft::cluster_config>();
    cluster_cfg->get_servers().push_back(nuraft::cs_new<nuraft::srv_config>(1, "n1"));
    nuraft::snapshot snap(5, 1, cluster_cfg);
    bool create_ok = false;
    nuraft::async_result<bool>::handler_type on_done =
        [&](bool& ok, nuraft::ptr<std::exception>&) { create_ok = ok; };
    sender.create_snapshot(snap, on_done);
    if (!create_ok || env.total_snapshots_created != 1) return 10;

    // Reload from atomic snapshot.bin after simulated restart.
    KvStateMachine restarted(1, env, host, true, true, []() { return 1ULL; }, [](uint64_t) { return 1ULL; });
    if (!restarted.last_snapshot() || restarted.last_snapshot()->get_last_log_idx() != 5 ||
        restarted.last_commit_index() != 5 || restarted.kv().size() != 5) {
        return 11;
    }

    // Multi-object logical snapshot transfer with duplicate obj_id=1 retry.
    detloom::VirtualDisk disk2("n2", sim.scheduler(), detloom::Rng(2), sim.trace());
    auto alive2 = std::make_shared<bool>(true);
    detloom::HostDisk host2(&disk2, alive2);
    KvStateMachine receiver(2, env, host2, true, true, []() { return 1ULL; }, [](uint64_t) { return 1ULL; });
    void* user_ctx = nullptr;
    nuraft::ulong obj_id = 0;
    bool is_last = false;
    int rounds = 0;
    while (!is_last) {
        nuraft::ptr<nuraft::buffer> obj_buf;
        if (restarted.read_logical_snp_obj(snap, user_ctx, obj_id, obj_buf, is_last) != 0) return 12;
        const bool is_first = (obj_id == 0);
        const nuraft::ulong cur_id = obj_id;
        receiver.save_logical_snp_obj(snap, obj_id, *obj_buf, is_first, is_last);
        if (cur_id == 1) {
            // Simulate packet drop / duplicate retry of obj_id=1.
            nuraft::ulong retry_id = cur_id;
            receiver.save_logical_snp_obj(snap, retry_id, *obj_buf, false, is_last);
            if (retry_id != cur_id + 1) return 13;
        }
        ++rounds;
        if (rounds > 10) return 14;
    }
    if (rounds < 3 || !receiver.apply_snapshot(snap)) return 15;
    if (env.total_snapshots_applied != 1 || env.snapshot_violation.has_value() ||
        receiver.kv() != restarted.kv()) {
        return 16;
    }

    // Mid-snapshot crash/restart must preserve persisted staging chunks and complete cleanly.
    detloom::VirtualDisk disk3("n3", sim.scheduler(), detloom::Rng(3), sim.trace());
    auto alive3 = std::make_shared<bool>(true);
    detloom::HostDisk host3(&disk3, alive3);
    {
        KvStateMachine partial_rx(3, env, host3, true, true, []() { return 1ULL; }, [](uint64_t) { return 1ULL; });
        nuraft::ulong oid = 0;
        bool last_flag = false;
        nuraft::ptr<nuraft::buffer> obj0;
        if (restarted.read_logical_snp_obj(snap, user_ctx, oid, obj0, last_flag) != 0) return 22;
        partial_rx.save_logical_snp_obj(snap, oid, *obj0, true, last_flag);
        nuraft::ptr<nuraft::buffer> obj1;
        if (restarted.read_logical_snp_obj(snap, user_ctx, oid, obj1, last_flag) != 0) return 23;
        partial_rx.save_logical_snp_obj(snap, oid, *obj1, false, last_flag);
    }
    // Simulated restart of receiver after receiving obj 0 and obj 1; finish remaining chunks.
    {
        KvStateMachine resumed_rx(3, env, host3, true, true, []() { return 1ULL; }, [](uint64_t) { return 1ULL; });
        nuraft::ulong oid = 2;
        bool last_flag = false;
        while (!last_flag) {
            nuraft::ptr<nuraft::buffer> obj_buf;
            if (restarted.read_logical_snp_obj(snap, user_ctx, oid, obj_buf, last_flag) != 0) return 24;
            resumed_rx.save_logical_snp_obj(snap, oid, *obj_buf, false, last_flag);
        }
        if (!resumed_rx.apply_snapshot(snap) || resumed_rx.kv() != restarted.kv()) return 25;
    }

    // Corrupted snapshot.bin must be rejected cleanly on restart.
    auto snap_raw = host2.read_file_sync("snapshot.bin");
    if (!snap_raw || snap_raw->size() < 20) return 17;
    auto bad_snap = *snap_raw;
    bad_snap.back() ^= 1;
    if (!host2.write_file_sync("snapshot.bin", bad_snap)) return 18;
    KvStateMachine bad_reload(2, env, host2, true, true, []() { return 1ULL; }, [](uint64_t) { return 1ULL; });
    if (bad_reload.last_snapshot() != nullptr || bad_reload.last_commit_index() != 0) return 19;

    // ENOSPC during create_snapshot must return ok=false and preserve prior last_snapshot().
    cfg.enospc_rate = 1;
    disk.set_fault_config(cfg);
    nuraft::snapshot snap2(6, 1, cluster_cfg);
    create_ok = true;
    restarted.create_snapshot(snap2, on_done);
    if (create_ok || !restarted.last_snapshot() ||
        restarted.last_snapshot()->get_last_log_idx() != 5) {
        return 20;
    }

    // VirtualDiskStateMgr::system_exit() must throw NuRaftSystemExitException (bypassing ::exit(-1))
    // and populate StorageErrors::fatal_exit with the decoded NuRaft error message.
    cfg.enospc_rate = 0;
    disk.set_fault_config(cfg);
    StorageErrors exit_errors;
    std::vector<std::pair<int32_t, std::string>> members = {{1, "n1"}};
    VirtualDiskStateMgr smgr(1, members, host, true, exit_errors);
    bool trapped = false;
    try {
        smgr.system_exit(nuraft::raft_err::N8_peer_last_log_idx_too_large);
    } catch (const NuRaftSystemExitException& ex) {
        trapped = (ex.node_id == 1 && ex.exit_code == nuraft::raft_err::N8_peer_last_log_idx_too_large);
    }
    if (!trapped || !smgr.aborted() || !exit_errors.fatal_exit ||
        exit_errors.fatal_exit->find("Peer's lastLogIndex is too large") == std::string::npos ||
        exit_errors.adapter_error.has_value()) {
        return 21;
    }

    // N3_removed_from_cluster (-3) is expected shutdown on remove_srv() — must unwind
    // cleanly without setting fatal_exit or adapter_error.
    StorageErrors n3_errors;
    VirtualDiskStateMgr n3_smgr(2, members, host, true, n3_errors);
    bool n3_trapped = false;
    try {
        n3_smgr.system_exit(nuraft::raft_err::N3_removed_from_cluster);
    } catch (const NuRaftSystemExitException& ex) {
        n3_trapped = (ex.node_id == 2 && ex.exit_code == nuraft::raft_err::N3_removed_from_cluster);
    }
    if (!n3_trapped || n3_errors.fatal_exit.has_value() ||
        n3_errors.adapter_error.has_value() || n3_errors.nodes_removed != 1) {
        return 27;
    }

    // N22_unrecoverable_isolation (-22) is a non-fatal advisory (NuRaft does not call _sys_exit)
    // and must return cleanly without throwing or flagging fatal_exit.
    StorageErrors n22_errors;
    VirtualDiskStateMgr n22_smgr(3, members, host, true, n22_errors);
    n22_smgr.system_exit(nuraft::raft_err::N22_unrecoverable_isolation);
    if (n22_smgr.aborted() || n22_errors.fatal_exit.has_value() ||
        n22_errors.adapter_error.has_value()) {
        return 28;
    }
    return 0;
}
