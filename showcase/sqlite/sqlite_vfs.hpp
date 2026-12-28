#pragma once

#include "detloom/disk.hpp"
#include "detloom/failpoint.hpp"
#include "detloom/rng.hpp"
#include "detloom/scheduler.hpp"
#include "sqlite3.h"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace detloom_sqlite {

// Fully single-threaded, deterministic SQLite 3 VFS backed by detloom::VirtualDisk.
// Exercises page-level pwrite_sync / pread_sync / ftruncate_sync / fsync_sync / remove_file_sync,
// deterministic Rng (xRandomness), virtual clock (xCurrentTimeInt64), and volatile in-memory
// WAL SHM regions (cleared on simulated power loss to exercise real SQLite WAL index recovery).
class DetLoomSqliteVfs {
public:
    static constexpr int kSectorSize = 512;

    using CutObserver = std::function<void(uint64_t op_seq,
                                           std::string_view op,
                                           const std::string& path,
                                           const detloom::VirtualDisk& state)>;

    DetLoomSqliteVfs(std::string vfs_name,
                     detloom::VirtualDisk& disk,
                     detloom::Scheduler& scheduler,
                     detloom::Rng& rng,
                     bool make_default = true)
        : vfs_name_(std::move(vfs_name)),
          disk_(disk),
          scheduler_(scheduler),
          rng_(rng) {
        std::memset(&vfs_, 0, sizeof(vfs_));
        vfs_.iVersion = 2;
        vfs_.szOsFile = static_cast<int>(sizeof(VfsFile));
        vfs_.mxPathname = 256;
        vfs_.zName = vfs_name_.c_str();
        vfs_.pAppData = this;
        vfs_.xOpen = &xOpen;
        vfs_.xDelete = &xDelete;
        vfs_.xAccess = &xAccess;
        vfs_.xFullPathname = &xFullPathname;
        vfs_.xDlOpen = nullptr;
        vfs_.xDlError = nullptr;
        vfs_.xDlSym = nullptr;
        vfs_.xDlClose = nullptr;
        vfs_.xRandomness = &xRandomness;
        vfs_.xSleep = &xSleep;
        vfs_.xCurrentTime = &xCurrentTime;
        vfs_.xGetLastError = &xGetLastError;
        vfs_.xCurrentTimeInt64 = &xCurrentTimeInt64;
        sqlite3_vfs_register(&vfs_, make_default ? 1 : 0);
    }

    ~DetLoomSqliteVfs() {
        sqlite3_vfs_unregister(&vfs_);
    }

    DetLoomSqliteVfs(const DetLoomSqliteVfs&) = delete;
    DetLoomSqliteVfs& operator=(const DetLoomSqliteVfs&) = delete;

    const char* name() const noexcept { return vfs_name_.c_str(); }
    uint64_t op_seq() const noexcept { return op_seq_; }

    // Clear volatile WAL shared-memory index (simulates power loss of RAM-backed -shm).
    void clear_volatile_shm() { shm_files_.clear(); }

    bool omit_fsync = false;      // Negative control: ignore xSync and directory sync on xDelete
    bool durable_delete = true;   // Flush unlink tombstone when syncDir != 0
    bool dead_process = false;    // True during post-crash sqlite3_close() teardown (avoids touching disk/trace)
    CutObserver observe_cut;

private:
    struct VfsFile;

    struct ShmState {
        std::vector<std::unique_ptr<uint8_t[]>> regions;
        size_t region_size = 0;
        std::map<const VfsFile*, uint32_t> excl_by_handle;
        std::map<const VfsFile*, uint32_t> shared_by_handle;
    };

    struct FileLockState {
        std::map<const VfsFile*, int> level_by_handle;
    };

    struct VfsFile {
        sqlite3_file base;
        DetLoomSqliteVfs* vfs;
        char path[256];
        bool delete_on_close;
        bool dir_sync_needed;
        int lock_level;
    };

    static std::string normalize_path(const char* zName) {
        if (!zName || zName[0] == '\0') return {};
        std::string_view sv(zName);
        if (sv.starts_with("db/")) return std::string(sv);
        const size_t slash = sv.find_last_of("/\\");
        if (slash != std::string_view::npos) {
            sv = sv.substr(slash + 1);
        }
        return "db/" + std::string(sv);
    }

    void notify_op(std::string_view op, const std::string& path) {
        const uint64_t seq = ++op_seq_;
        if (observe_cut) {
            observe_cut(seq, op, path, disk_);
        }
    }

    // Flush pending directory unlink tombstones (models POSIX fsync(dirfd) / UNIXFILE_DIRSYNC).
    bool sync_directory() {
        for (const auto& p : pending_dir_unlinks_) {
            if (!disk_.exists(p)) {
                const auto res = disk_.fsync_sync(p);
                if (!res.ok()) return false;
            }
        }
        pending_dir_unlinks_.clear();
        return true;
    }

    static const sqlite3_io_methods* io_methods() {
        static const sqlite3_io_methods methods = {
            2, // iVersion (supports WAL SHM methods)
            &xClose,
            &xRead,
            &xWrite,
            &xTruncate,
            &xSync,
            &xFileSize,
            &xLock,
            &xUnlock,
            &xCheckReservedLock,
            &xFileControl,
            &xSectorSize,
            &xDeviceCharacteristics,
            &xShmMap,
            &xShmLock,
            &xShmBarrier,
            &xShmUnmap,
            nullptr,
            nullptr
        };
        return &methods;
    }

    static int xClose(sqlite3_file* id) {
        auto* f = reinterpret_cast<VfsFile*>(id);
        if (f->vfs) {
            if (auto lit = f->vfs->file_locks_.find(f->path); lit != f->vfs->file_locks_.end()) {
                lit->second.level_by_handle.erase(f);
            }
            if (auto sit = f->vfs->shm_files_.find(f->path); sit != f->vfs->shm_files_.end()) {
                sit->second.excl_by_handle.erase(f);
                sit->second.shared_by_handle.erase(f);
            }
            if (!f->vfs->dead_process && f->delete_on_close && f->path[0] != '\0') {
                (void)f->vfs->disk_.remove_file_sync(f->path);
            }
        }
        f->lock_level = SQLITE_LOCK_NONE;
        return SQLITE_OK;
    }

    static int xRead(sqlite3_file* id, void* buf, int amt, sqlite3_int64 offset) {
        if (amt <= 0) return SQLITE_OK;
        if (offset < 0) return SQLITE_IOERR_READ;
        auto* f = reinterpret_cast<VfsFile*>(id);
        if (f->vfs->dead_process) return SQLITE_IOERR_READ;
        const auto off = static_cast<size_t>(offset);
        const auto req = static_cast<size_t>(amt);
        auto slice = f->vfs->disk_.pread_sync(f->path, off, req);
        if (!slice.has_value()) {
            std::memset(buf, 0, req);
            return SQLITE_IOERR_SHORT_READ;
        }
        if (!slice->empty()) {
            std::memcpy(buf, slice->data(), slice->size());
        }
        if (slice->size() < req) {
            std::memset(static_cast<uint8_t*>(buf) + slice->size(), 0, req - slice->size());
            return SQLITE_IOERR_SHORT_READ;
        }
        return SQLITE_OK;
    }

    static int xWrite(sqlite3_file* id, const void* buf, int amt, sqlite3_int64 offset) {
        if (amt <= 0) return SQLITE_OK;
        if (offset < 0) return SQLITE_IOERR_WRITE;
        auto* f = reinterpret_cast<VfsFile*>(id);
        if (f->vfs->dead_process) return SQLITE_IOERR_WRITE;
        const auto off = static_cast<size_t>(offset);
        std::string data(static_cast<const char*>(buf), static_cast<size_t>(amt));
        const auto res = f->vfs->disk_.pwrite_sync(f->path, off, std::move(data));
        if (!res.ok()) {
            return (res.error == detloom::DiskError::NoSpace) ? SQLITE_FULL : SQLITE_IOERR_WRITE;
        }
        f->vfs->notify_op("pwrite", f->path);
        return SQLITE_OK;
    }

    static int xTruncate(sqlite3_file* id, sqlite3_int64 size) {
        if (size < 0) return SQLITE_IOERR_TRUNCATE;
        auto* f = reinterpret_cast<VfsFile*>(id);
        if (f->vfs->dead_process) return SQLITE_IOERR_TRUNCATE;
        const auto res = f->vfs->disk_.ftruncate_sync(f->path, static_cast<size_t>(size));
        if (!res.ok()) {
            return (res.error == detloom::DiskError::NoSpace) ? SQLITE_FULL : SQLITE_IOERR_TRUNCATE;
        }
        f->vfs->notify_op("truncate", f->path);
        return SQLITE_OK;
    }

    static int xSync(sqlite3_file* id, int /*flags*/) {
        auto* f = reinterpret_cast<VfsFile*>(id);
        if (f->vfs->dead_process) return SQLITE_IOERR_FSYNC;
        if (f->vfs->omit_fsync) {
            return SQLITE_OK;
        }
        // Deterministic code-internal failpoint on the real VFS sync boundary: returns a
        // recoverable SQLITE_IOERR_FSYNC so SQLite's commit/rollback and crash-recovery paths
        // can be exercised without perturbing default (unregistered) execution.
        if (DETLOOM_FAILPOINT("sqlite.vfs.sync")) {
            return SQLITE_IOERR_FSYNC;
        }
        const auto res = f->vfs->disk_.fsync_sync(f->path);
        if (!res.ok()) return SQLITE_IOERR_FSYNC;
        if (f->dir_sync_needed && f->vfs->durable_delete) {
            if (!f->vfs->sync_directory()) return SQLITE_IOERR_DIR_FSYNC;
            f->dir_sync_needed = false;
        }
        f->vfs->notify_op("fsync", f->path);
        return SQLITE_OK;
    }

    static int xFileSize(sqlite3_file* id, sqlite3_int64* out_size) {
        auto* f = reinterpret_cast<VfsFile*>(id);
        if (f->vfs->dead_process) return SQLITE_IOERR_FSTAT;
        auto content = f->vfs->disk_.read_file_sync(f->path);
        *out_size = content.has_value() ? static_cast<sqlite3_int64>(content->size()) : 0;
        return SQLITE_OK;
    }

    static int xLock(sqlite3_file* id, int level) {
        auto* f = reinterpret_cast<VfsFile*>(id);
        if (f->lock_level >= level) return SQLITE_OK;
        auto& st = f->vfs->file_locks_[f->path];
        if (level == SQLITE_LOCK_SHARED) {
            for (const auto& [h, lv] : st.level_by_handle) {
                if (h != f && lv >= SQLITE_LOCK_PENDING) return SQLITE_BUSY;
            }
        } else if (level == SQLITE_LOCK_RESERVED) {
            for (const auto& [h, lv] : st.level_by_handle) {
                if (h != f && lv >= SQLITE_LOCK_RESERVED) return SQLITE_BUSY;
            }
        } else if (level == SQLITE_LOCK_PENDING) {
            for (const auto& [h, lv] : st.level_by_handle) {
                if (h != f && lv >= SQLITE_LOCK_PENDING) return SQLITE_BUSY;
            }
        } else if (level == SQLITE_LOCK_EXCLUSIVE) {
            for (const auto& [h, lv] : st.level_by_handle) {
                if (h != f && lv >= SQLITE_LOCK_SHARED) return SQLITE_BUSY;
            }
        }
        f->lock_level = level;
        st.level_by_handle[f] = level;
        return SQLITE_OK;
    }

    static int xUnlock(sqlite3_file* id, int level) {
        auto* f = reinterpret_cast<VfsFile*>(id);
        f->lock_level = level;
        auto& st = f->vfs->file_locks_[f->path];
        if (level == SQLITE_LOCK_NONE) {
            st.level_by_handle.erase(f);
        } else {
            st.level_by_handle[f] = level;
        }
        return SQLITE_OK;
    }

    static int xCheckReservedLock(sqlite3_file* id, int* res_out) {
        auto* f = reinterpret_cast<VfsFile*>(id);
        *res_out = 0;
        if (auto it = f->vfs->file_locks_.find(f->path); it != f->vfs->file_locks_.end()) {
            for (const auto& [h, lv] : it->second.level_by_handle) {
                (void)h;
                if (lv >= SQLITE_LOCK_RESERVED) {
                    *res_out = 1;
                    break;
                }
            }
        }
        return SQLITE_OK;
    }

    static int xFileControl(sqlite3_file* /*id*/, int op, void* /*pArg*/) {
        if (op == SQLITE_FCNTL_SYNC || op == SQLITE_FCNTL_COMMIT_PHASETWO ||
            op == SQLITE_FCNTL_SIZE_HINT) {
            return SQLITE_OK;
        }
        return SQLITE_NOTFOUND;
    }

    static int xSectorSize(sqlite3_file* /*id*/) { return kSectorSize; }

    // Report zero hardware guarantees so SQLite enforces full crash-safe journaling & fsync barriers.
    static int xDeviceCharacteristics(sqlite3_file* /*id*/) { return 0; }

    static int xShmMap(sqlite3_file* id, int iPg, int pgsz, int isWrite, void volatile** pp) {
        *pp = nullptr;
        if (iPg < 0 || pgsz <= 0) return SQLITE_IOERR_SHMMAP;
        auto* f = reinterpret_cast<VfsFile*>(id);
        auto& shm = f->vfs->shm_files_[f->path];
        if (shm.region_size == 0) {
            shm.region_size = static_cast<size_t>(pgsz);
        }
        const auto idx = static_cast<size_t>(iPg);
        if (idx >= shm.regions.size()) {
            if (!isWrite) {
                return SQLITE_OK; // *pp remains nullptr per SQLite xShmMap contract
            }
            const size_t old_n = shm.regions.size();
            shm.regions.resize(idx + 1);
            for (size_t i = old_n; i <= idx; ++i) {
                shm.regions[i] = std::make_unique<uint8_t[]>(shm.region_size);
                std::memset(shm.regions[i].get(), 0, shm.region_size);
            }
        }
        *pp = shm.regions[idx].get();
        return SQLITE_OK;
    }

    static int xShmLock(sqlite3_file* id, int offset, int n, int flags) {
        if (offset < 0 || n <= 0 || offset + n > SQLITE_SHM_NLOCK) return SQLITE_IOERR_SHMLOCK;
        auto* f = reinterpret_cast<VfsFile*>(id);
        auto& shm = f->vfs->shm_files_[f->path];
        const uint32_t mask = ((1U << static_cast<unsigned>(n)) - 1U) << static_cast<unsigned>(offset);
        if (flags & SQLITE_SHM_UNLOCK) {
            if (auto it = shm.excl_by_handle.find(f); it != shm.excl_by_handle.end()) {
                it->second &= ~mask;
                if (it->second == 0) shm.excl_by_handle.erase(it);
            }
            if (auto it = shm.shared_by_handle.find(f); it != shm.shared_by_handle.end()) {
                it->second &= ~mask;
                if (it->second == 0) shm.shared_by_handle.erase(it);
            }
        } else if (flags & SQLITE_SHM_EXCLUSIVE) {
            for (const auto& [h, m] : shm.excl_by_handle) {
                if (h != f && (m & mask) != 0) return SQLITE_BUSY;
            }
            for (const auto& [h, m] : shm.shared_by_handle) {
                if (h != f && (m & mask) != 0) return SQLITE_BUSY;
            }
            shm.excl_by_handle[f] |= mask;
        } else {
            for (const auto& [h, m] : shm.excl_by_handle) {
                if (h != f && (m & mask) != 0) return SQLITE_BUSY;
            }
            shm.shared_by_handle[f] |= mask;
        }
        return SQLITE_OK;
    }

    static void xShmBarrier(sqlite3_file* /*id*/) {}

    static int xShmUnmap(sqlite3_file* id, int deleteFlag) {
        auto* f = reinterpret_cast<VfsFile*>(id);
        if (auto it = f->vfs->shm_files_.find(f->path); it != f->vfs->shm_files_.end()) {
            it->second.excl_by_handle.erase(f);
            it->second.shared_by_handle.erase(f);
            if (deleteFlag && it->second.excl_by_handle.empty() &&
                it->second.shared_by_handle.empty()) {
                f->vfs->shm_files_.erase(it);
            }
        }
        return SQLITE_OK;
    }

    static int xOpen(sqlite3_vfs* pVfs, const char* zName, sqlite3_file* id,
                     int flags, int* pOutFlags) {
        auto* self = static_cast<DetLoomSqliteVfs*>(pVfs->pAppData);
        auto* f = reinterpret_cast<VfsFile*>(id);
        std::memset(f, 0, sizeof(VfsFile));
        f->base.pMethods = io_methods();
        f->vfs = self;
        f->delete_on_close = ((flags & SQLITE_OPEN_DELETEONCLOSE) != 0);

        std::string norm;
        if (!zName || zName[0] == '\0') {
            norm = "db/tmp_" + std::to_string(++self->temp_seq_);
            f->delete_on_close = true;
        } else {
            norm = normalize_path(zName);
        }
        if (norm.size() >= sizeof(f->path)) return SQLITE_CANTOPEN;
        std::memcpy(f->path, norm.data(), norm.size());
        f->path[norm.size()] = '\0';

        const bool existed = self->disk_.exists(norm);
        if (!existed) {
            if (flags & SQLITE_OPEN_CREATE) {
                const auto res = self->disk_.write_file_sync(norm, {});
                if (!res.ok()) {
                    return (res.error == detloom::DiskError::NoSpace) ? SQLITE_FULL : SQLITE_CANTOPEN;
                }
                self->pending_dir_unlinks_.erase(norm);
                // Match SQLite os_unix.c (UNIXFILE_DIRSYNC): newly created journal/WAL files
                // sync the parent directory on first xSync().
                if (flags & (SQLITE_OPEN_MAIN_JOURNAL | SQLITE_OPEN_WAL | SQLITE_OPEN_SUPER_JOURNAL)) {
                    f->dir_sync_needed = true;
                }
            } else {
                return SQLITE_CANTOPEN;
            }
        }
        if (pOutFlags) *pOutFlags = flags;
        return SQLITE_OK;
    }

    static int xDelete(sqlite3_vfs* pVfs, const char* zName, int syncDir) {
        auto* self = static_cast<DetLoomSqliteVfs*>(pVfs->pAppData);
        if (self->dead_process) return SQLITE_IOERR_DELETE;
        const std::string norm = normalize_path(zName);
        if (!self->disk_.exists(norm)) return SQLITE_IOERR_DELETE_NOENT;
        const auto res = self->disk_.remove_file_sync(norm);
        if (!res.ok()) return SQLITE_IOERR_DELETE;
        self->pending_dir_unlinks_.insert(norm);
        if (syncDir && self->durable_delete && !self->omit_fsync) {
            if (!self->sync_directory()) return SQLITE_IOERR_DELETE;
        }
        self->notify_op("delete", norm);
        return SQLITE_OK;
    }

    static int xAccess(sqlite3_vfs* pVfs, const char* zName, int /*flags*/, int* pResOut) {
        auto* self = static_cast<DetLoomSqliteVfs*>(pVfs->pAppData);
        const std::string norm = normalize_path(zName);
        *pResOut = self->disk_.exists(norm) ? 1 : 0;
        return SQLITE_OK;
    }

    static int xFullPathname(sqlite3_vfs* /*pVfs*/, const char* zName, int nOut, char* zOut) {
        const std::string norm = normalize_path(zName);
        if (norm.size() + 1 > static_cast<size_t>(nOut)) return SQLITE_CANTOPEN;
        std::memcpy(zOut, norm.data(), norm.size() + 1);
        return SQLITE_OK;
    }

    static int xRandomness(sqlite3_vfs* pVfs, int nByte, char* zOut) {
        auto* self = static_cast<DetLoomSqliteVfs*>(pVfs->pAppData);
        for (int i = 0; i < nByte; ++i) {
            zOut[i] = static_cast<char>(self->rng_.next_u64() & 0xFFU);
        }
        return nByte;
    }

    static int xSleep(sqlite3_vfs* /*pVfs*/, int microseconds) {
        return microseconds;
    }

    static int xCurrentTimeInt64(sqlite3_vfs* pVfs, sqlite3_int64* piNow) {
        auto* self = static_cast<DetLoomSqliteVfs*>(pVfs->pAppData);
        // Julian day 2026-01-01 00:00:00 UTC in ms + virtual clock offset.
        constexpr sqlite3_int64 kBaseJulianMs = 210866803200000LL;
        *piNow = kBaseJulianMs + static_cast<sqlite3_int64>(self->scheduler_.now().ns / 1'000'000LL);
        return SQLITE_OK;
    }

    static int xCurrentTime(sqlite3_vfs* pVfs, double* prNow) {
        sqlite3_int64 ms = 0;
        xCurrentTimeInt64(pVfs, &ms);
        *prNow = static_cast<double>(ms) / 86400000.0;
        return SQLITE_OK;
    }

    static int xGetLastError(sqlite3_vfs* /*pVfs*/, int nBuf, char* zBuf) {
        if (nBuf > 0 && zBuf) zBuf[0] = '\0';
        return 0;
    }

    std::string vfs_name_;
    detloom::VirtualDisk& disk_;
    detloom::Scheduler& scheduler_;
    detloom::Rng& rng_;
    sqlite3_vfs vfs_{};
    uint64_t op_seq_ = 0;
    uint64_t temp_seq_ = 0;
    std::map<std::string, ShmState> shm_files_;
    std::map<std::string, FileLockState> file_locks_;
    std::set<std::string> pending_dir_unlinks_;
};

} // namespace detloom_sqlite
