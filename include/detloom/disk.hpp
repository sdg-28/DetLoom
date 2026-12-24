#pragma once

#include "detloom/rng.hpp"
#include "detloom/scheduler.hpp"
#include "detloom/time.hpp"
#include "detloom/trace.hpp"

#include <coroutine>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace detloom {

enum class DiskError : uint8_t {
    Ok = 0,
    IoError,
    NoSpace,
    NotFound,
};

struct DiskResult {
    DiskError error = DiskError::Ok;
    size_t bytes = 0;

    bool ok() const noexcept { return error == DiskError::Ok; }
    explicit operator bool() const noexcept { return ok(); }
};

struct DiskFaultConfig {
    Duration min_io_latency = Duration::microseconds(100);
    Duration max_io_latency = Duration::milliseconds(2);
    Duration fsync_min_latency = Duration::milliseconds(1);
    Duration fsync_max_latency = Duration::milliseconds(6);
    double torn_write_rate = 0.0;    // [0.0, 1.0] chance a dirty file partially persists on crash
    double bit_rot_rate = 0.0;       // [0.0, 1.0] chance a read flips one deterministic bit
    double io_error_rate = 0.0;      // [0.0, 1.0] chance a write/append/pwrite/ftruncate/fsync/remove/rename returns IoError
    double enospc_rate = 0.0;        // [0.0, 1.0] chance a write/append/pwrite returns NoSpace
    double crash_reorder_rate = 0.0; // [0.0, 1.0] chance an unflushed dirty file independently survives crash
    size_t sector_size = 512;        // Alignment preference for torn-write cuts when dirty region spans sectors
    // Optional heavy-tail latency models (e.g. p99 slow disk / fsync stalls).
    std::optional<LatencyDistribution> io_latency_dist;
    std::optional<LatencyDistribution> fsync_latency_dist;
};

// Persistent per-host simulated storage that survives Sim::crash() and Sim::restart().
// Models a two-tier page cache (volatile until fsync) + durable disk image,
// plus deterministic crash rollback, prefix-preserving torn writes, out-of-order
// crash persistence, injected I/O errors/ENOSPC, and optional bit-rot injection.
class VirtualDisk {
public:
    struct IoDelayAwaiter {
        Scheduler* scheduler = nullptr;
        std::string host_name;
        std::weak_ptr<bool> host_alive;
        Duration delay = Duration::zero();
        std::function<DiskResult()> on_complete;
        DiskResult result{};

        bool await_ready() const noexcept { return false; }
        void await_suspend(std::coroutine_handle<> h);
        DiskResult await_resume() const noexcept { return result; }
    };

    struct ReadAwaiter {
        Scheduler* scheduler = nullptr;
        std::string host_name;
        std::weak_ptr<bool> host_alive;
        Duration delay = Duration::zero();
        std::function<std::optional<std::string>()> on_complete;
        std::optional<std::string> result;

        bool await_ready() const noexcept { return false; }
        void await_suspend(std::coroutine_handle<> h);
        std::optional<std::string> await_resume() noexcept { return std::move(result); }
    };

    struct Stats {
        uint64_t writes = 0;
        uint64_t reads = 0;
        uint64_t fsyncs = 0;
        uint64_t rollbacks = 0;
        uint64_t torn_writes = 0;
        uint64_t bit_rot_events = 0;
        uint64_t io_errors = 0;
        uint64_t enospc_errors = 0;
        uint64_t crash_reordered_persists = 0;
    };

    VirtualDisk(std::string host_name, Scheduler& scheduler, Rng rng, TraceLog& trace)
        : host_name_(std::move(host_name)),
          scheduler_(scheduler),
          rng_(rng),
          trace_(trace) {}

    void set_fault_config(const DiskFaultConfig& cfg) { cfg_ = cfg; }
    const DiskFaultConfig& fault_config() const noexcept { return cfg_; }
    const Stats& stats() const noexcept { return stats_; }

    // Async I/O operations (bound to a host incarnation's alive flag).
    IoDelayAwaiter write_file(std::weak_ptr<bool> host_alive, const std::string& path,
                              std::string data);
    IoDelayAwaiter append(std::weak_ptr<bool> host_alive, const std::string& path,
                          std::string data);
    IoDelayAwaiter pwrite(std::weak_ptr<bool> host_alive, const std::string& path,
                          size_t offset, std::string data);
    ReadAwaiter pread(std::weak_ptr<bool> host_alive, const std::string& path,
                      size_t offset, size_t length);
    IoDelayAwaiter ftruncate(std::weak_ptr<bool> host_alive, const std::string& path,
                             size_t new_size);
    ReadAwaiter read_file(std::weak_ptr<bool> host_alive, const std::string& path);
    IoDelayAwaiter fsync(std::weak_ptr<bool> host_alive, const std::string& path);
    IoDelayAwaiter fsync_all(std::weak_ptr<bool> host_alive);
    IoDelayAwaiter remove_file(std::weak_ptr<bool> host_alive, const std::string& path);
    IoDelayAwaiter rename_file(std::weak_ptr<bool> host_alive, const std::string& old_path,
                               const std::string& new_path);

    // Synchronous I/O operations for bridging non-coroutine C++ storage/consensus libraries
    // (e.g. NuRaft log_store, LevelDB Env, RocksDB FileSystem, SQLite VFS) onto VirtualDisk.
    DiskResult write_file_sync(const std::string& path, std::string data);
    DiskResult append_sync(const std::string& path, std::string data);
    DiskResult pwrite_sync(const std::string& path, size_t offset, std::string data);
    std::optional<std::string> pread_sync(const std::string& path, size_t offset, size_t length);
    DiskResult ftruncate_sync(const std::string& path, size_t new_size);
    std::optional<std::string> read_file_sync(const std::string& path);
    DiskResult fsync_sync(const std::string& path);
    DiskResult fsync_all_sync();
    DiskResult remove_file_sync(const std::string& path);
    DiskResult rename_file_sync(const std::string& old_path, const std::string& new_path);

    // Synchronous inspection (for test assertions & invariants).
    bool exists(const std::string& path) const;
    std::vector<std::string> list_files() const;
    std::optional<std::string> read_durable_sync(const std::string& path) const;
    size_t dirty_file_count() const noexcept { return page_cache_.size(); }

    // Invoked automatically by Sim::crash(host).
    // Preserves all fsynced data; rolls back, reorders, or tears unflushed dirty page-cache writes.
    void on_host_crash();

private:
    struct DirtyRange {
        size_t offset = 0;
        size_t length = 0;
    };

    struct DirtyEntry {
        std::optional<std::string> data; // nullopt means pending delete
        size_t stable_prefix_len = 0;    // previously fsynced prefix protected during append torn writes
        std::vector<DirtyRange> dirty_ranges; // modified byte extents for accurate pwrite torn writes
        bool full_rewrite = false;       // true for write_file/ftruncate/rename
        bool atomic_rename = false;      // true when renamed from an already-durable (fsynced) source
        std::optional<std::string> rename_source = std::nullopt; // paired old_path for atomic rename crash grouping
    };

    Duration sample_io_latency();
    Duration sample_fsync_latency();
    DiskError maybe_inject_write_error(bool allow_enospc);
    std::optional<std::string> current_content(const std::string& path) const;

    std::string host_name_;
    Scheduler& scheduler_;
    Rng rng_;
    TraceLog& trace_;
    DiskFaultConfig cfg_;
    Stats stats_;

    // Committed durable state (survives crash).
    std::map<std::string, std::string> durable_files_;
    // Unflushed volatile page cache.
    std::map<std::string, DirtyEntry> page_cache_;
};

// Lightweight per-host handle exposed via HostContext::disk().
class HostDisk {
public:
    HostDisk(VirtualDisk* disk, std::weak_ptr<bool> host_alive)
        : disk_(disk), host_alive_(std::move(host_alive)) {}

    VirtualDisk::IoDelayAwaiter write_file(const std::string& path, std::string data) {
        return disk_->write_file(host_alive_, path, std::move(data));
    }

    VirtualDisk::IoDelayAwaiter append(const std::string& path, std::string data) {
        return disk_->append(host_alive_, path, std::move(data));
    }

    VirtualDisk::IoDelayAwaiter pwrite(const std::string& path, size_t offset, std::string data) {
        return disk_->pwrite(host_alive_, path, offset, std::move(data));
    }

    VirtualDisk::ReadAwaiter pread(const std::string& path, size_t offset, size_t length) {
        return disk_->pread(host_alive_, path, offset, length);
    }

    VirtualDisk::IoDelayAwaiter ftruncate(const std::string& path, size_t new_size) {
        return disk_->ftruncate(host_alive_, path, new_size);
    }

    VirtualDisk::ReadAwaiter read_file(const std::string& path) {
        return disk_->read_file(host_alive_, path);
    }

    VirtualDisk::IoDelayAwaiter fsync(const std::string& path) {
        return disk_->fsync(host_alive_, path);
    }

    VirtualDisk::IoDelayAwaiter fsync_all() {
        return disk_->fsync_all(host_alive_);
    }

    VirtualDisk::IoDelayAwaiter remove_file(const std::string& path) {
        return disk_->remove_file(host_alive_, path);
    }

    VirtualDisk::IoDelayAwaiter rename_file(const std::string& old_path,
                                            const std::string& new_path) {
        return disk_->rename_file(host_alive_, old_path, new_path);
    }

    // Synchronous I/O variants for callback/virtual-interface C++ adapters.
    // All operations fail cleanly if the owning host has crashed.
    DiskResult write_file_sync(const std::string& path, std::string data) {
        if (!is_host_alive()) return {DiskError::IoError, 0};
        return disk_->write_file_sync(path, std::move(data));
    }
    DiskResult append_sync(const std::string& path, std::string data) {
        if (!is_host_alive()) return {DiskError::IoError, 0};
        return disk_->append_sync(path, std::move(data));
    }
    DiskResult pwrite_sync(const std::string& path, size_t offset, std::string data) {
        if (!is_host_alive()) return {DiskError::IoError, 0};
        return disk_->pwrite_sync(path, offset, std::move(data));
    }
    std::optional<std::string> pread_sync(const std::string& path, size_t offset, size_t length) {
        if (!is_host_alive()) return std::nullopt;
        return disk_->pread_sync(path, offset, length);
    }
    DiskResult ftruncate_sync(const std::string& path, size_t new_size) {
        if (!is_host_alive()) return {DiskError::IoError, 0};
        return disk_->ftruncate_sync(path, new_size);
    }
    std::optional<std::string> read_file_sync(const std::string& path) {
        if (!is_host_alive()) return std::nullopt;
        return disk_->read_file_sync(path);
    }
    DiskResult fsync_sync(const std::string& path) {
        if (!is_host_alive()) return {DiskError::IoError, 0};
        return disk_->fsync_sync(path);
    }
    DiskResult fsync_all_sync() {
        if (!is_host_alive()) return {DiskError::IoError, 0};
        return disk_->fsync_all_sync();
    }
    DiskResult remove_file_sync(const std::string& path) {
        if (!is_host_alive()) return {DiskError::IoError, 0};
        return disk_->remove_file_sync(path);
    }
    DiskResult rename_file_sync(const std::string& old_path, const std::string& new_path) {
        if (!is_host_alive()) return {DiskError::IoError, 0};
        return disk_->rename_file_sync(old_path, new_path);
    }

    bool exists(const std::string& path) const { return is_host_alive() && disk_->exists(path); }
    std::vector<std::string> list_files() const { return is_host_alive() ? disk_->list_files() : std::vector<std::string>{}; }
    const VirtualDisk::Stats& stats() const noexcept { return disk_->stats(); }

    bool is_host_alive() const noexcept {
        auto alive = host_alive_.lock();
        return alive && *alive;
    }

private:
    VirtualDisk* disk_ = nullptr;
    std::weak_ptr<bool> host_alive_;
};

} // namespace detloom
