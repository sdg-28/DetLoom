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
    return 0;
}
