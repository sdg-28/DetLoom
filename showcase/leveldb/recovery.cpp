#include "disk_env.hpp"
#include "detloom/sim.hpp"
#include "leveldb/db.h"
#include "leveldb/write_batch.h"

#include <iostream>
#include <map>
#include <memory>
#include <stdexcept>

namespace {
using namespace leveldb_demo;

void require(bool ok, const std::string& message) {
    if (!ok) throw std::runtime_error(message);
}
void check(Status s) {
    if (!s.ok()) throw std::runtime_error(s.ToString());
}

std::unique_ptr<DB> open_db(DiskEnv& env, bool create = false) {
    Options options;
    options.env = &env;
    options.create_if_missing = create;
    options.compression = kNoCompression;
    options.write_buffer_size = 64 * 1024;
    DB* db = nullptr;
    check(DB::Open(options, "db", &db));
    env.drain();
    return std::unique_ptr<DB>(db);
}

std::string value(int id) {
    return std::string(4096, static_cast<char>('a' + id % 26)) + std::to_string(id);
}

void batch(DB& db, int id, bool sync = true) {
    WriteBatch writes;
    const auto suffix = std::to_string(id);
    writes.Put("a" + suffix, value(id));
    writes.Put("b" + suffix, value(id));
    WriteOptions options;
    options.sync = sync;
    check(db.Write(options, &writes));
}

bool present(DB& db, int id) {
    auto read = [&](const std::string& key) {
        std::string bytes;
        auto status = db.Get(ReadOptions{}, key, &bytes);
        if (status.IsNotFound()) return false;
        check(status);
        require(bytes == value(id), "corrupt value for " + key);
        return true;
    };
    const auto suffix = std::to_string(id);
    bool a = read("a" + suffix);
    bool b = read("b" + suffix);
    require(a == b, "partial batch " + std::to_string(id));
    return a;
}

void verify(DB& db, int count) {
    for (int i = 0; i < count; ++i)
        require(present(db, i), "lost acknowledged batch " + std::to_string(i));
}

void wal(VirtualDisk disk, bool omit_sync) {
    DiskEnv env(disk);
    auto db = open_db(env, true);
    batch(*db, 0);
    env.drain();
    env.omit_wal_sync = omit_sync;
    batch(*db, 1);
    if (!omit_sync) batch(*db, 2, false);
    auto image = env.snapshot();
    db.reset();
    env.drain();
    if (!omit_sync) {
        detloom::DiskFaultConfig cfg;
        cfg.torn_write_rate = 1;
        image.set_fault_config(cfg);
    }
    image.on_host_crash();
    if (!omit_sync) require(image.stats().torn_writes > 0, "no torn WAL");
    DiskEnv restart(image);
    auto recovered = open_db(restart);
    verify(*recovered, 1);
    if (omit_sync) {
        require(!present(*recovered, 1), "missing-sync control did not lose a batch");
        std::cout << "Injected missing WAL sync: acknowledged batch loss detected\n";
        return;
    }
    verify(*recovered, 2);
    require(!present(*recovered, 2), "incomplete WAL record became visible");
    batch(*recovered, 3);
    auto second = restart.snapshot();
    recovered.reset();
    restart.drain();
    second.on_host_crash();
    DiskEnv again(second);
    auto reopened = open_db(again);
    verify(*reopened, 2);
    require(!present(*reopened, 2) && present(*reopened, 3), "second recovery mismatch");
}

void compaction(VirtualDisk disk) {
    int tables = 0;
    std::map<std::string, VirtualDisk> cuts;
    DiskEnv env(disk);
    auto db = open_db(env, true);
    constexpr int count = 24;
    for (int i = 0; i < count; ++i) {
        batch(*db, i);
        env.drain();
    }
    // The first table belongs to the forced memtable flush. A second output
    // proves that CompactRange also ran a table rewrite.
    env.observe = [&](std::string_view op, const std::string& path, const VirtualDisk& state) {
        if (path.ends_with(".ldb")) {
            cuts.try_emplace("table-" + std::string(op) + "-" + std::to_string(tables), state);
            if (op == "sync") ++tables;
        }
        if (path.starts_with("db/MANIFEST-"))
            cuts.try_emplace("manifest-" + std::string(op) + "-" + std::to_string(tables), state);
    };
    db->CompactRange(nullptr, nullptr);
    env.drain();
    env.observe = [](auto, const auto&, const auto&) {};
    cuts.emplace("after-compaction", env.snapshot());
    db.reset();
    env.drain();
    require(tables >= 2, "no table rewrite during manual compaction");
    // Recover the same durable state again, capturing the manifest switch.
    auto base = cuts.at("after-compaction");
    base.on_host_crash();
    {
        DiskEnv switch_env(base);
        switch_env.observe = [&](std::string_view op, const std::string& path, const VirtualDisk& state) {
            if (op == "sync" && path.ends_with(".dbtmp")) cuts.try_emplace("before-CURRENT", state);
            if (op == "rename" && path == "db/CURRENT") cuts.try_emplace("after-CURRENT", state);
        };
        auto switched = open_db(switch_env);
        verify(*switched, count);
    }
    for (auto key : {"table-append-1", "table-sync-1", "manifest-append-2", "manifest-sync-2",
                     "before-CURRENT", "after-CURRENT"})
        require(cuts.contains(key), std::string("missing cut: ") + key);
    for (auto& [label, image] : cuts) {
        detloom::DiskFaultConfig torn_cfg;
        torn_cfg.torn_write_rate = 1.0;
        image.set_fault_config(torn_cfg);
        image.on_host_crash();
        DiskEnv restart(image);
        auto recovered = open_db(restart);
        verify(*recovered, count);
        std::cout << label << ": " << count << " synchronous batches recovered\n";
    }
}
} // namespace

int main() {
    try {
        detloom::Sim sim(42);
        detloom::VirtualDisk disk("db", sim.scheduler(), detloom::Rng(42), sim.trace());
        for (uint64_t seed = 1; seed <= 8; ++seed) {
            std::cout << "Torn WAL seed " << seed << '\n';
            wal(VirtualDisk("wal", sim.scheduler(), detloom::Rng(seed), sim.trace()), false);
        }
        std::cout << "Torn WAL: two crash/reopen cycles verified per seed\n";
        wal(disk, true);
        compaction(disk);
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "LevelDB recovery failed: " << e.what() << '\n';
        return 1;
    }
}
