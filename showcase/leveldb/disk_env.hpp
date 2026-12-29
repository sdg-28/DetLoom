#pragma once

#include "detloom/disk.hpp"
#include "detloom/failpoint.hpp"
#include "leveldb/env.h"

#include <algorithm>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <string_view>
#include <thread>

namespace leveldb_demo {
using namespace leveldb;
using detloom::VirtualDisk;

// This workload opens immutable tables and sequential recovery inputs.
// Keep an open reader valid even after its pathname is unlinked.
class Reader final : public SequentialFile, public RandomAccessFile {
    std::string bytes_;
    size_t pos_ = 0;
public:
    explicit Reader(std::string bytes) : bytes_(std::move(bytes)) {}
    Status Read(uint64_t offset, size_t n, Slice* out, char* scratch) const override {
        const auto start = static_cast<size_t>(std::min<uint64_t>(offset, bytes_.size()));
        const auto count = std::min(n, bytes_.size() - start);
        if (count) std::memcpy(scratch, bytes_.data() + start, count);
        *out = Slice(scratch, count);
        return Status::OK();
    }
    Status Read(size_t n, Slice* out, char* scratch) override {
        auto s = Read(pos_, n, out, scratch);
        pos_ += out->size();
        return s;
    }
    Status Skip(uint64_t n) override {
        pos_ += static_cast<size_t>(std::min<uint64_t>(n, bytes_.size() - pos_));
        return Status::OK();
    }
};

class DiskEnv final : public EnvWrapper {
    struct PathLock final : public FileLock {
        std::string path;
        explicit PathLock(std::string p) : path(std::move(p)) {}
    };

    VirtualDisk& disk_;
    detloom::Sim* sim_ = nullptr; // Optional: bind the worker thread to Sim failpoints.
    std::mutex io_;
    std::set<std::string> locked_paths_;
    uint64_t op_seq_ = 0;
    std::mutex queue_mutex_;
    std::condition_variable changed_;
    std::deque<std::function<void()>> queue_;
    bool running_ = false;
    bool stopping_ = false;
    std::thread worker_;

    void work() {
        // LevelDB schedules compaction and memtable flushes on this SUT-owned OS thread.
        // Bind it to the owning Sim for the worker's lifetime so DETLOOM_FAILPOINT in
        // disk I/O callbacks evaluates deterministically instead of silently seeing an
        // unbound thread. The guard is destroyed before the thread exits.
        std::unique_ptr<detloom::FailpointThreadBinding> fp_binding;
        if (sim_) {
            fp_binding = std::make_unique<detloom::FailpointThreadBinding>(*sim_);
        }
        std::unique_lock lock(queue_mutex_);
        for (;;) {
            changed_.wait(lock, [&] { return stopping_ || !queue_.empty(); });
            if (queue_.empty()) return;
            running_ = true;
            auto job = std::move(queue_.front());
            queue_.pop_front();
            lock.unlock();
            job();
            lock.lock();
            running_ = false;
            changed_.notify_all();
        }
    }

    class Writer final : public WritableFile {
        DiskEnv& env_;
        std::string path_;
    public:
        Writer(DiskEnv& env, std::string path) : env_(env), path_(std::move(path)) {}
        Status Append(const Slice& data) override {
            std::lock_guard lock(env_.io_);
            // Background SSTable (.ldb) writes run only on this DiskEnv's single
            // compaction/flush worker thread. Evaluate the failpoint only on that
            // worker so the point strictly denotes the background compaction write
            // path and has a single evaluator (deterministic sampling). WAL-recovery
            // SST flushes executed by LevelDB on the opening thread are not intercepted,
            // and non-.ldb appends (WAL, MANIFEST) never touch the failpoint registry.
            if (path_.ends_with(".ldb") && std::this_thread::get_id() == env_.worker_.get_id() &&
                DETLOOM_FAILPOINT("leveldb.compaction.write")) {
                return Status::IOError(path_);
            }
            if (!env_.disk_.append_sync(path_, data.ToString())) return Status::IOError(path_);
            const uint64_t seq = ++env_.op_seq_;
            env_.observe("append", path_, env_.disk_);
            env_.observe_seq(seq, "append", path_, env_.disk_);
            return Status::OK();
        }
        Status Flush() override { return Status::OK(); }
        Status Close() override { return Status::OK(); }
        Status Sync() override {
            std::lock_guard lock(env_.io_);
            if (env_.omit_wal_sync && path_.ends_with(".log")) return Status::OK();
            if (!env_.disk_.fsync_sync(path_)) return Status::IOError(path_);
            const uint64_t seq = ++env_.op_seq_;
            env_.observe("sync", path_, env_.disk_);
            env_.observe_seq(seq, "sync", path_, env_.disk_);
            return Status::OK();
        }
    };

    template<class T>
    Status reader(const std::string& path, T** out) {
        std::lock_guard lock(io_);
        *out = nullptr;
        auto bytes = disk_.read_file_sync(path);
        if (!bytes) return Status::NotFound(path);
        *out = new Reader(std::move(*bytes));
        return Status::OK();
    }
    Status writer(const std::string& path, WritableFile** out, bool append) {
        std::lock_guard lock(io_);
        *out = nullptr;
        if ((!append || !disk_.exists(path)) && !disk_.write_file_sync(path, {}))
            return Status::IOError(path);
        *out = new Writer(*this, path);
        return Status::OK();
    }

public:
    // Configure only while idle. Observers run under the disk lock.
    bool omit_wal_sync = false;
    bool durable_metadata = true; // Set false to simulate missing dir-fsync on RenameFile/RemoveFile
    std::function<void(std::string_view, const std::string&, const VirtualDisk&)> observe =
        [](auto, const auto&, const auto&) {};
    std::function<void(uint64_t, std::string_view, const std::string&, const VirtualDisk&)> observe_seq =
        [](auto, auto, const auto&, const auto&) {};

    uint64_t op_seq() {
        std::lock_guard lock(io_);
        return op_seq_;
    }

    // If sim is non-null, it must outlive this DiskEnv constructor (the worker
    // thread reads the pointer at startup to create a FailpointThreadBinding).
    // After that binding is constructed, the shared BindingState tolerates Sim
    // destruction first; normal harness destructs DiskEnv before Sim.
    explicit DiskEnv(VirtualDisk& disk, detloom::Sim* sim = nullptr)
        : EnvWrapper(Env::Default()), disk_(disk), sim_(sim),
          worker_([this] { work(); }) {}
    ~DiskEnv() override {
        drain();
        {
            std::lock_guard lock(queue_mutex_);
            stopping_ = true;
        }
        changed_.notify_all();
        worker_.join();
    }
    void Schedule(void (*fn)(void*), void* arg) override {
        std::lock_guard lock(queue_mutex_);
        queue_.emplace_back([fn, arg] { fn(arg); });
        changed_.notify_all();
    }
    void drain() {
        std::unique_lock lock(queue_mutex_);
        changed_.wait(lock, [&] { return queue_.empty() && !running_; });
    }
    VirtualDisk snapshot() {
        drain();
        std::lock_guard lock(io_);
        return disk_;
    }
    Status NewSequentialFile(const std::string& p, SequentialFile** out) override {
        return reader(p, out);
    }
    Status NewRandomAccessFile(const std::string& p, RandomAccessFile** out) override {
        return reader(p, out);
    }
    Status NewWritableFile(const std::string& p, WritableFile** out) override {
        return writer(p, out, false);
    }
    Status NewAppendableFile(const std::string& p, WritableFile** out) override {
        return writer(p, out, true);
    }
    bool FileExists(const std::string& p) override {
        std::lock_guard lock(io_);
        return disk_.exists(p);
    }
    Status GetChildren(const std::string& dir, std::vector<std::string>* out) override {
        std::lock_guard lock(io_);
        out->clear();
        const std::string prefix = (!dir.empty() && dir.back() == '/') ? dir : (dir + "/");
        for (const auto& p : disk_.list_files())
            if (p.starts_with(prefix)) out->push_back(p.substr(prefix.size()));
        return Status::OK();
    }
    Status GetFileSize(const std::string& p, uint64_t* size) override {
        std::lock_guard lock(io_);
        auto bytes = disk_.read_file_sync(p);
        if (!bytes) return Status::NotFound(p);
        *size = bytes->size();
        return Status::OK();
    }
    Status RenameFile(const std::string& from, const std::string& to) override {
        std::lock_guard lock(io_);
        if (!disk_.rename_file_sync(from, to)) return Status::IOError(to);
        if (durable_metadata) {
            // Durable atomic metadata model. Never flush unrelated dirty WALs.
            if (!disk_.fsync_sync(to) || !disk_.fsync_sync(from)) return Status::IOError(to);
        }
        const uint64_t seq = ++op_seq_;
        observe("rename", to, disk_);
        observe_seq(seq, "rename", to, disk_);
        return Status::OK();
    }
    Status RemoveFile(const std::string& p) override {
        std::lock_guard lock(io_);
        if (!disk_.exists(p)) return Status::NotFound(p);
        if (!disk_.remove_file_sync(p)) return Status::IOError(p);
        if (durable_metadata && !disk_.fsync_sync(p)) return Status::IOError(p);
        const uint64_t seq = ++op_seq_;
        observe("remove", p, disk_);
        observe_seq(seq, "remove", p, disk_);
        return Status::OK();
    }
    Status CreateDir(const std::string&) override { return Status::OK(); }
    Status RemoveDir(const std::string&) override { return Status::OK(); }
    Status NewLogger(const std::string&, Logger** out) override {
        *out = nullptr;
        return Status::NotSupported("logging disabled");
    }
    Status LockFile(const std::string& p, FileLock** out) override {
        std::lock_guard lock(io_);
        *out = nullptr;
        if (!locked_paths_.insert(p).second) return Status::IOError(p);
        *out = new PathLock(p);
        return Status::OK();
    }
    Status UnlockFile(FileLock* token) override {
        std::lock_guard lock(io_);
        auto* pl = static_cast<PathLock*>(token);
        if (pl) locked_paths_.erase(pl->path);
        delete pl;
        return Status::OK();
    }
};
} // namespace leveldb_demo
