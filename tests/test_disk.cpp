#include "detloom/framed_storage.hpp"
#include "detloom/profiles.hpp"
#include "detloom/rpc.hpp"
#include "detloom/sim.hpp"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

using namespace detloom;
using namespace detloom::literals;

#define CHECK(cond)                                                                      \
    do {                                                                                 \
        if (!(cond)) {                                                                   \
            std::cerr << "[FAIL] " << __FILE__ << ":" << __LINE__ << " CHECK(" #cond     \
                      << ") failed!\n";                                                  \
            std::exit(1);                                                                \
        }                                                                                \
    } while (0)

static void test_virtual_disk_fsync_rollback_and_torn_write() {
    // Part 1: fsync survives crash; unflushed dirty write rolls back cleanly.
    {
        Sim sim(7);
        int incarnation = 0;
        std::string recovered_committed;
        bool dirty_file_present_after_restart = true;

        sim.register_host("db", [&](HostContext& ctx) -> Task {
            ++incarnation;
            auto disk = ctx.disk();
            if (incarnation == 1) {
                co_await disk.write_file("committed.wal", "tx1=ok\n");
                co_await disk.fsync("committed.wal");
                co_await disk.write_file("unflushed.wal", "tx2=dirty\n");
                co_await ctx.sleep(1_s);
            } else {
                auto c = co_await disk.read_file("committed.wal");
                CHECK(c.has_value());
                recovered_committed = *c;
                auto u = co_await disk.read_file("unflushed.wal");
                dirty_file_present_after_restart = u.has_value();
            }
        });

        sim.schedule_after(50_ms, [&]() { sim.crash("db"); });
        sim.schedule_after(80_ms, [&]() { sim.restart("db"); });
        sim.run_for(200_ms);

        CHECK(incarnation == 2);
        CHECK(recovered_committed == "tx1=ok\n");
        CHECK(!dirty_file_present_after_restart);
        CHECK(sim.host_disk("db")->stats().rollbacks == 1);
    }

    // Part 2: torn_write on append() MUST preserve the already-fsynced prefix and prefer sector alignment.
    {
        Sim sim(123);
        DiskFaultConfig dcfg;
        dcfg.torn_write_rate = 1.0;
        dcfg.sector_size = 512;
        sim.set_disk_fault_config(dcfg);

        int incarnation = 0;
        std::string torn_content;
        const std::string committed_prefix(600, 'C');
        const std::string dirty_append(1500, 'D');
        const std::string full_record = committed_prefix + dirty_append;

        sim.register_host("db", [&](HostContext& ctx) -> Task {
            ++incarnation;
            auto disk = ctx.disk();
            if (incarnation == 1) {
                co_await disk.write_file("wal.bin", committed_prefix);
                co_await disk.fsync("wal.bin");
                co_await disk.append("wal.bin", dirty_append);
                // Crash before second fsync
                co_await ctx.sleep(1_s);
            } else {
                auto r = co_await disk.read_file("wal.bin");
                CHECK(r.has_value());
                torn_content = *r;
            }
        });

        sim.schedule_after(30_ms, [&]() { sim.crash("db"); });
        sim.schedule_after(60_ms, [&]() { sim.restart("db"); });
        sim.run_for(150_ms);

        CHECK(incarnation == 2);
        CHECK(torn_content.size() >= committed_prefix.size());
        CHECK(torn_content.size() < full_record.size());
        CHECK(torn_content.size() % 512 == 0); // Sector-aligned cut in [600, 2099] -> 1024 or 1536 or 2048
        CHECK(torn_content.starts_with(committed_prefix));
        CHECK(full_record.starts_with(torn_content));
        CHECK(sim.host_disk("db")->stats().torn_writes == 1);
    }

    // Part 3: read_file executes at completion time (not synchronously at awaiter creation).
    {
        Sim sim(88);
        DiskFaultConfig dcfg;
        dcfg.min_io_latency = 10_ms;
        dcfg.max_io_latency = 10_ms;
        sim.set_disk_fault_config(dcfg);

        std::optional<std::string> observed;
        sim.register_host("node", [&](HostContext& ctx) -> Task {
            auto disk = ctx.disk();
            co_await disk.write_file("k.txt", "v1");
            // Create read awaiter before a write completes, then await it.
            // Spawn a concurrent faster writer? Even simpler: verify stats().reads == 0 until awaited.
            auto awaiter = disk.read_file("k.txt");
            CHECK(disk.stats().reads == 0);
            observed = co_await awaiter;
            CHECK(disk.stats().reads == 1);
        });
        sim.run_for(100_ms);
        CHECK(observed.has_value() && *observed == "v1");
    }

    std::cout << "[PASS] test_virtual_disk_fsync_rollback_and_torn_write\n";
}


static void test_virtual_disk_torn_write_strict_lower_bound_and_self_rename() {
    Sim sim(404);
    DiskFaultConfig dcfg;
    dcfg.torn_write_rate = 1.0;
    dcfg.sector_size = 512;
    sim.set_disk_fault_config(dcfg);

    int inc = 0;
    size_t recovered_len = 0;
    std::string self_renamed_val;

    sim.register_host("disk_edge", [&inc, &recovered_len, &self_renamed_val](HostContext& ctx) -> Task {
        auto d = ctx.disk();
        ++inc;
        if (inc == 1) {
            // Write exact sector-aligned 512-byte prefix and fsync
            co_await d.write_file("wal.bin", std::string(512, 'A'));
            co_await d.fsync("wal.bin");
            // Self-rename must be a safe no-op
            co_await d.write_file("same.txt", "keep_me");
            co_await d.rename_file("same.txt", "same.txt");
            co_await d.fsync("same.txt");
            // Append 100 dirty bytes (unflushed) and wait for crash
            co_await d.append("wal.bin", std::string(100, 'B'));
            co_await ctx.sleep(5_s);
        } else {
            auto w = co_await d.read_file("wal.bin");
            CHECK(w.has_value());
            recovered_len = w->size();
            auto s = co_await d.read_file("same.txt");
            CHECK(s.has_value());
            self_renamed_val = *s;
        }
    });

    sim.scheduler().schedule_after(40_ms, [&]() { sim.crash("disk_edge"); });
    sim.scheduler().schedule_after(60_ms, [&]() { sim.restart("disk_edge"); });
    sim.run_for(150_ms);

    // Torn write must strictly persist at least 1 dirty byte (> 512) and < 612
    CHECK(recovered_len > 512 && recovered_len < 612);
    CHECK(self_renamed_val == "keep_me");
    std::cout << "[PASS] test_virtual_disk_torn_write_strict_lower_bound_and_self_rename\n";
}


static void test_virtual_disk_pwrite_torn_write_preserves_untouched_tail() {
    Sim sim(303);
    DiskFaultConfig dcfg;
    dcfg.min_io_latency = 1_ms;
    dcfg.max_io_latency = 1_ms;
    dcfg.fsync_min_latency = 1_ms;
    dcfg.fsync_max_latency = 1_ms;
    dcfg.torn_write_rate = 1.0;
    sim.set_disk_fault_config(dcfg);

    sim.register_host("db", [](HostContext& ctx) -> Task {
        auto d = ctx.disk();
        auto w = co_await d.write_file("x", "abcdefgh");
        CHECK(w.ok());
        auto f = co_await d.fsync("x");
        CHECK(f.ok());
        auto pw = co_await d.pwrite("x", 2, "X");
        CHECK(pw.ok());
        co_await ctx.sleep(50_ms);
    });

    sim.run_for(10_ms);
    sim.crash("db");
    auto durable = sim.host_disk("db")->read_durable_sync("x");
    CHECK(durable.has_value());
    CHECK(durable->size() == 8);
    CHECK(*durable == "abcdefgh" || *durable == "abXdefgh");
    std::cout << "[PASS] test_virtual_disk_pwrite_torn_write_preserves_untouched_tail ("
              << *durable << ")\n";
}


static void test_virtual_disk_sync_api_crash_and_rename() {
    Sim sim(404);
    std::optional<HostDisk> stale_handle;
    sim.register_host("store", [&](HostContext& ctx) -> Task {
        auto d = ctx.disk();
        stale_handle = d;
        CHECK(d.write_file_sync("wal.tmp", "committed_v1").ok());
        CHECK(d.fsync_sync("wal.tmp").ok());
        CHECK(d.rename_file_sync("wal.tmp", "wal.bin").ok());
        CHECK(d.fsync_sync("wal.bin").ok());
        CHECK(d.fsync_sync("wal.tmp").ok()); // Flush unlink tombstone so wal.tmp does not resurrect.
        // Unflushed overwrite must roll back on crash.
        CHECK(d.write_file_sync("wal.bin", "dirty_unflushed_v2").ok());
        auto cur = d.read_file_sync("wal.bin");
        CHECK(cur.has_value() && *cur == "dirty_unflushed_v2");
        co_await ctx.sleep(50_ms);
    });

    sim.run_for(10_ms);
    sim.crash("store");
    auto durable = sim.host_disk("store")->read_durable_sync("wal.bin");
    CHECK(durable.has_value() && *durable == "committed_v1");
    CHECK(!sim.host_disk("store")->read_durable_sync("wal.tmp").has_value());

    // Stale HostDisk handle from crashed host must reject synchronous I/O cleanly.
    CHECK(stale_handle.has_value());
    CHECK(!stale_handle->exists("wal.bin"));
    CHECK(stale_handle->list_files().empty());
    CHECK(stale_handle->write_file_sync("wal.bin", "post_crash_mutation").error == DiskError::IoError);
    CHECK(stale_handle->fsync_all_sync().error == DiskError::IoError);
    CHECK(!stale_handle->read_file_sync("wal.bin").has_value());
    auto durable_after = sim.host_disk("store")->read_durable_sync("wal.bin");
    CHECK(durable_after.has_value() && *durable_after == "committed_v1");
    std::cout << "[PASS] test_virtual_disk_sync_api_crash_and_rename\n";
}

static void test_virtual_disk_atomic_rename_never_tears_durable_source() {
    Sim sim(505);
    DiskFaultConfig dcfg;
    dcfg.torn_write_rate = 1.0;
    dcfg.crash_reorder_rate = 0.0;
    sim.set_disk_fault_config(dcfg);

    sim.register_host("store", [](HostContext& ctx) -> Task {
        auto d = ctx.disk();
        CHECK(d.write_file_sync("CURRENT", "MANIFEST-000001\n").ok());
        CHECK(d.fsync_sync("CURRENT").ok());
        CHECK(d.write_file_sync("000002.dbtmp", "MANIFEST-000002\n").ok());
        CHECK(d.fsync_sync("000002.dbtmp").ok());
        // Rename already-durable source without dir-fsync: crash must roll back atomically, never tear.
        CHECK(d.rename_file_sync("000002.dbtmp", "CURRENT").ok());
        co_await ctx.sleep(50_ms);
    });

    sim.run_for(10_ms);
    sim.crash("store");
    auto durable = sim.host_disk("store")->read_durable_sync("CURRENT");
    CHECK(durable.has_value() && *durable == "MANIFEST-000001\n");
    CHECK(sim.host_disk("store")->stats().torn_writes == 0);
    std::cout << "[PASS] test_virtual_disk_atomic_rename_never_tears_durable_source\n";
}

static void test_virtual_disk_atomic_rename_pair_and_subsequent_write() {
    // 1. Under crash_reorder_rate = 0.5, an atomic rename pair must either persist both
    //    (new_path updated, old_path unlinked) or roll back both (old_path kept, new_path unchanged).
    //    The file must never vanish or tear.
    for (uint64_t seed = 1; seed <= 20; ++seed) {
        Sim sim(700 + seed);
        DiskFaultConfig dcfg;
        dcfg.torn_write_rate = 1.0;
        dcfg.crash_reorder_rate = 0.5;
        sim.set_disk_fault_config(dcfg);

        sim.register_host("store", [](HostContext& ctx) -> Task {
            auto d = ctx.disk();
            CHECK(d.write_file_sync("000002.dbtmp", "MANIFEST-000002\n").ok());
            CHECK(d.fsync_sync("000002.dbtmp").ok());
            CHECK(d.rename_file_sync("000002.dbtmp", "CURRENT").ok());
            co_await ctx.sleep(50_ms);
        });

        sim.run_for(10_ms);
        sim.crash("store");
        auto cur = sim.host_disk("store")->read_durable_sync("CURRENT");
        auto tmp = sim.host_disk("store")->read_durable_sync("000002.dbtmp");
        CHECK(sim.host_disk("store")->stats().torn_writes == 0);
        const bool persisted = cur.has_value() && *cur == "MANIFEST-000002\n" && !tmp.has_value();
        const bool rolled_back = !cur.has_value() && tmp.has_value() && *tmp == "MANIFEST-000002\n";
        CHECK(persisted || rolled_back);
    }

    // 2. Subsequent unflushed append after rename_file_sync must clear atomic_rename so it can tear.
    {
        Sim sim(777);
        DiskFaultConfig dcfg;
        dcfg.torn_write_rate = 1.0;
        dcfg.crash_reorder_rate = 0.0;
        sim.set_disk_fault_config(dcfg);

        sim.register_host("store", [](HostContext& ctx) -> Task {
            auto d = ctx.disk();
            CHECK(d.write_file_sync("tmp", "prefix_").ok());
            CHECK(d.fsync_sync("tmp").ok());
            CHECK(d.rename_file_sync("tmp", "data").ok());
            CHECK(d.append_sync("data", "unflushed_tail_payload_1234567890").ok());
            co_await ctx.sleep(50_ms);
        });

        sim.run_for(10_ms);
        sim.crash("store");
        CHECK(sim.host_disk("store")->stats().torn_writes == 1);
    }

    std::cout << "[PASS] test_virtual_disk_atomic_rename_pair_and_subsequent_write\n";
}

static void test_framed_storage_helper() {
    using namespace detloom::storage;

    // 1. Round-trip, bit-flip detection, truncation, and trailing-garbage rejection.
    const std::string framed = frame_payload("raft-state-v1");
    auto ok_view = unframe_payload(framed);
    CHECK(ok_view.has_value() && *ok_view == "raft-state-v1");

    std::string flipped = framed;
    flipped.back() ^= 0x01;
    CHECK(!unframe_payload(flipped).has_value());
    CHECK(!unframe_payload(framed.substr(0, framed.size() - 1)).has_value());
    CHECK(!unframe_payload(framed + "x").has_value());
    CHECK(!unframe_payload("short").has_value());

    // 2. Atomic write + tombstone flush survives crash cleanly; EIO/ENOSPC classified separately.
    Sim sim(909);
    FaultClassification faults;
    sim.register_host("s", [&faults](HostContext& ctx) -> Task {
        auto d = ctx.disk();
        CHECK(write_framed_file(d, "state.bin", "term=5,vote=2", true, faults));
        auto r = read_framed_file(d, "state.bin");
        CHECK(r.has_value() && *r == "term=5,vote=2");
        co_await ctx.sleep(50_ms);
    });
    sim.run_for(10_ms);
    sim.crash("s");
    CHECK(!faults.adapter_error.has_value());
    CHECK(!faults.disk_fault.has_value());
    auto raw_durable = sim.host_disk("s")->read_durable_sync("state.bin");
    CHECK(raw_durable.has_value());
    auto decoded = unframe_payload(*raw_durable);
    CHECK(decoded.has_value() && *decoded == "term=5,vote=2");
    CHECK(!sim.host_disk("s")->read_durable_sync("state.bin.tmp").has_value());

    // 3. ENOSPC classification & dead-host write discard.
    VirtualDisk vdisk("n1", sim.scheduler(), Rng(11), sim.trace());
    auto alive = std::make_shared<bool>(true);
    HostDisk hd(&vdisk, alive);
    DiskFaultConfig fcfg;
    fcfg.enospc_rate = 1.0;
    vdisk.set_fault_config(fcfg);
    FaultClassification enospc_faults;
    CHECK(!write_framed_file(hd, "state.bin", "payload", true, enospc_faults));
    CHECK(!enospc_faults.adapter_error.has_value());
    CHECK(enospc_faults.disk_fault.has_value() && *enospc_faults.disk_fault == "write_file_sync ENOSPC");

    *alive = false;
    FaultClassification dead_faults;
    CHECK(!write_framed_file(hd, "state.bin", "payload", true, dead_faults));
    CHECK(!dead_faults.adapter_error.has_value());
    CHECK(!dead_faults.disk_fault.has_value());

    std::cout << "[PASS] test_framed_storage_helper\n";
}

int main() {
    test_virtual_disk_fsync_rollback_and_torn_write();
    test_virtual_disk_torn_write_strict_lower_bound_and_self_rename();
    test_virtual_disk_pwrite_torn_write_preserves_untouched_tail();
    test_virtual_disk_sync_api_crash_and_rename();
    test_virtual_disk_atomic_rename_never_tears_durable_source();
    test_virtual_disk_atomic_rename_pair_and_subsequent_write();
    test_framed_storage_helper();
    std::cout << "tests/test_disk.cpp: " << 7 << " tests passed.\n";
    return 0;
}
