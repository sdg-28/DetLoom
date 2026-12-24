#include "detloom/disk.hpp"

#include <algorithm>
#include <set>

namespace detloom {

void VirtualDisk::IoDelayAwaiter::await_suspend(std::coroutine_handle<> h) {
    if (!scheduler) return;
    auto cb = std::move(on_complete);
    auto* out = &result;
    scheduler->schedule_host_after(host_name, delay, [alive_weak = host_alive, h, cb = std::move(cb), out]() mutable {
        if (auto a = alive_weak.lock(); a && *a) {
            if (cb) {
                *out = cb();
            }
            h.resume();
        }
    });
}

void VirtualDisk::ReadAwaiter::await_suspend(std::coroutine_handle<> h) {
    if (!scheduler) return;
    auto cb = std::move(on_complete);
    auto* out = &result;
    scheduler->schedule_host_after(host_name, delay, [alive_weak = host_alive, h, cb = std::move(cb), out]() mutable {
        if (auto a = alive_weak.lock(); a && *a) {
            if (cb) {
                *out = cb();
            }
            h.resume();
        }
    });
}

Duration VirtualDisk::sample_io_latency() {
    if (cfg_.io_latency_dist.has_value()) {
        return sample_latency_dist(rng_, *cfg_.io_latency_dist);
    }
    return rng_.duration_range(cfg_.min_io_latency, cfg_.max_io_latency);
}

Duration VirtualDisk::sample_fsync_latency() {
    if (cfg_.fsync_latency_dist.has_value()) {
        return sample_latency_dist(rng_, *cfg_.fsync_latency_dist);
    }
    return rng_.duration_range(cfg_.fsync_min_latency, cfg_.fsync_max_latency);
}

DiskError VirtualDisk::maybe_inject_write_error(bool allow_enospc) {
    if (allow_enospc && cfg_.enospc_rate > 0.0 && rng_.chance(cfg_.enospc_rate)) {
        ++stats_.enospc_errors;
        return DiskError::NoSpace;
    }
    if (cfg_.io_error_rate > 0.0 && rng_.chance(cfg_.io_error_rate)) {
        ++stats_.io_errors;
        return DiskError::IoError;
    }
    return DiskError::Ok;
}

std::optional<std::string> VirtualDisk::current_content(const std::string& path) const {
    auto pit = page_cache_.find(path);
    if (pit != page_cache_.end()) {
        return pit->second.data;
    }
    auto dit = durable_files_.find(path);
    if (dit != durable_files_.end()) {
        return dit->second;
    }
    return std::nullopt;
}

DiskResult VirtualDisk::write_file_sync(const std::string& path, std::string data) {
    const size_t nbytes = data.size();
    const DiskError err = maybe_inject_write_error(true);
    if (err != DiskError::Ok) {
        trace_.record(scheduler_.now(), TraceKind::DiskCorrupt, host_name_, path,
                      err == DiskError::NoSpace ? "enospc" : "io_error");
        return DiskResult{err, 0};
    }
    ++stats_.writes;
    const std::string h = TraceLog::hex_hash(data);
    page_cache_[path] = DirtyEntry{std::move(data), 0, {}, true};
    trace_.record(scheduler_.now(), TraceKind::DiskWrite, host_name_, path,
                  "bytes=" + std::to_string(nbytes) + " hash=" + h);
    return DiskResult{DiskError::Ok, nbytes};
}

VirtualDisk::IoDelayAwaiter VirtualDisk::write_file(std::weak_ptr<bool> host_alive,
                                                    const std::string& path,
                                                    std::string data) {
    const Duration lat = sample_io_latency();
    return IoDelayAwaiter{
        &scheduler_,
        host_name_,
        std::move(host_alive),
        lat,
        [this, path, data = std::move(data)]() mutable -> DiskResult {
            return write_file_sync(path, std::move(data));
        },
        DiskResult{}
    };
}

DiskResult VirtualDisk::append_sync(const std::string& path, std::string data) {
    const size_t nbytes = data.size();
    const DiskError err = maybe_inject_write_error(true);
    if (err != DiskError::Ok) {
        trace_.record(scheduler_.now(), TraceKind::DiskCorrupt, host_name_, path,
                      err == DiskError::NoSpace ? "enospc" : "io_error");
        return DiskResult{err, 0};
    }
    ++stats_.writes;
    const std::string h = TraceLog::hex_hash(data);
    auto pit = page_cache_.find(path);
    if (pit != page_cache_.end() && pit->second.data.has_value()) {
        const size_t off = pit->second.data->size();
        pit->second.data->append(data);
        pit->second.dirty_ranges.push_back(DirtyRange{off, nbytes});
        pit->second.atomic_rename = false;
        pit->second.rename_source.reset();
    } else {
        std::string existing;
        size_t stable_prefix = 0;
        if (pit == page_cache_.end()) {
            if (auto dit = durable_files_.find(path); dit != durable_files_.end()) {
                existing = dit->second;
                stable_prefix = existing.size();
            }
        }
        const size_t off = existing.size();
        existing.append(data);
        // A tombstone means this is a new file, even if an older image still exists.
        const bool recreated = pit != page_cache_.end();
        page_cache_[path] = DirtyEntry{std::move(existing), stable_prefix, {DirtyRange{off, nbytes}}, recreated};
    }
    trace_.record(scheduler_.now(), TraceKind::DiskWrite, host_name_, path,
                  "append_bytes=" + std::to_string(nbytes) + " hash=" + h);
    return DiskResult{DiskError::Ok, nbytes};
}

VirtualDisk::IoDelayAwaiter VirtualDisk::append(std::weak_ptr<bool> host_alive,
                                                const std::string& path,
                                                std::string data) {
    const Duration lat = sample_io_latency();
    return IoDelayAwaiter{
        &scheduler_,
        host_name_,
        std::move(host_alive),
        lat,
        [this, path, data = std::move(data)]() mutable -> DiskResult {
            return append_sync(path, std::move(data));
        },
        DiskResult{}
    };
}

DiskResult VirtualDisk::pwrite_sync(const std::string& path, size_t offset, std::string data) {
    const size_t nbytes = data.size();
    if (offset > data.max_size() - nbytes) {
        ++stats_.enospc_errors;
        trace_.record(scheduler_.now(), TraceKind::DiskCorrupt, host_name_, path, "enospc");
        return DiskResult{DiskError::NoSpace, 0};
    }
    const DiskError err = maybe_inject_write_error(true);
    if (err != DiskError::Ok) {
        trace_.record(scheduler_.now(), TraceKind::DiskCorrupt, host_name_, path,
                      err == DiskError::NoSpace ? "enospc" : "io_error");
        return DiskResult{err, 0};
    }
    ++stats_.writes;
    const std::string h = TraceLog::hex_hash(data);
    auto pit = page_cache_.find(path);
    if (pit != page_cache_.end() && pit->second.data.has_value()) {
        std::string& buf = *pit->second.data;
        if (offset < pit->second.stable_prefix_len) {
            pit->second.stable_prefix_len = offset;
        }
        if (offset + nbytes > buf.size()) {
            buf.resize(offset + nbytes, '\0');
        }
        std::copy(data.begin(), data.end(), buf.begin() + static_cast<std::ptrdiff_t>(offset));
        pit->second.dirty_ranges.push_back(DirtyRange{offset, nbytes});
        pit->second.atomic_rename = false;
        pit->second.rename_source.reset();
    } else {
        std::string existing;
        size_t stable_prefix = 0;
        if (pit == page_cache_.end()) {
            if (auto dit = durable_files_.find(path); dit != durable_files_.end()) {
                existing = dit->second;
                stable_prefix = existing.size();
            }
        }
        if (offset < stable_prefix) {
            stable_prefix = offset;
        }
        if (offset + nbytes > existing.size()) {
            existing.resize(offset + nbytes, '\0');
        }
        std::copy(data.begin(), data.end(), existing.begin() + static_cast<std::ptrdiff_t>(offset));
        const bool recreated = pit != page_cache_.end();
        page_cache_[path] = DirtyEntry{std::move(existing), stable_prefix, {DirtyRange{offset, nbytes}}, recreated};
    }
    trace_.record(scheduler_.now(), TraceKind::DiskWrite, host_name_, path,
                  "pwrite_off=" + std::to_string(offset) + ",bytes=" + std::to_string(nbytes) +
                  " hash=" + h);
    return DiskResult{DiskError::Ok, nbytes};
}

VirtualDisk::IoDelayAwaiter VirtualDisk::pwrite(std::weak_ptr<bool> host_alive,
                                                const std::string& path,
                                                size_t offset,
                                                std::string data) {
    const Duration lat = sample_io_latency();
    return IoDelayAwaiter{
        &scheduler_,
        host_name_,
        std::move(host_alive),
        lat,
        [this, path, offset, data = std::move(data)]() mutable -> DiskResult {
            return pwrite_sync(path, offset, std::move(data));
        },
        DiskResult{}
    };
}

std::optional<std::string> VirtualDisk::pread_sync(const std::string& path,
                                                   size_t offset,
                                                   size_t length) {
    ++stats_.reads;
    auto content = current_content(path);
    if (!content.has_value()) {
        trace_.record(scheduler_.now(), TraceKind::DiskRead, host_name_, path, "missing");
        return std::nullopt;
    }
    if (offset >= content->size() || length == 0) {
        trace_.record(scheduler_.now(), TraceKind::DiskRead, host_name_, path, "pread_bytes=0");
        return std::string{};
    }
    std::string slice = content->substr(offset, length);
    if (!slice.empty() && cfg_.bit_rot_rate > 0.0 && rng_.chance(cfg_.bit_rot_rate)) {
        const size_t byte_idx = static_cast<size_t>(rng_.range_u64(0, slice.size() - 1));
        const uint8_t bit_mask = static_cast<uint8_t>(1U << rng_.range_u64(0, 7));
        slice[byte_idx] = static_cast<char>(static_cast<uint8_t>(slice[byte_idx]) ^ bit_mask);
        ++stats_.bit_rot_events;
        trace_.record(scheduler_.now(), TraceKind::DiskCorrupt, host_name_, path,
                      "bit_rot_byte=" + std::to_string(offset + byte_idx));
    }
    trace_.record(scheduler_.now(), TraceKind::DiskRead, host_name_, path,
                  "pread_bytes=" + std::to_string(slice.size()));
    return slice;
}

VirtualDisk::ReadAwaiter VirtualDisk::pread(std::weak_ptr<bool> host_alive,
                                            const std::string& path,
                                            size_t offset,
                                            size_t length) {
    const Duration lat = sample_io_latency();
    return ReadAwaiter{
        &scheduler_,
        host_name_,
        std::move(host_alive),
        lat,
        [this, path, offset, length]() -> std::optional<std::string> {
            return pread_sync(path, offset, length);
        },
        std::nullopt
    };
}

DiskResult VirtualDisk::ftruncate_sync(const std::string& path, size_t new_size) {
    auto cur = current_content(path);
    if (!cur.has_value()) {
        return DiskResult{DiskError::NotFound, 0};
    }
    if (new_size > cur->size()) {
        const DiskError err = maybe_inject_write_error(true);
        if (err != DiskError::Ok) {
            trace_.record(scheduler_.now(), TraceKind::DiskCorrupt, host_name_, path,
                          err == DiskError::NoSpace ? "enospc" : "io_error");
            return DiskResult{err, 0};
        }
    } else {
        const DiskError err = maybe_inject_write_error(false);
        if (err != DiskError::Ok) {
            trace_.record(scheduler_.now(), TraceKind::DiskCorrupt, host_name_, path, "io_error");
            return DiskResult{err, 0};
        }
    }
    const size_t old_size = cur->size();
    cur->resize(new_size, '\0');
    ++stats_.writes;
    auto& entry = page_cache_.try_emplace(path, DirtyEntry{std::nullopt, old_size, {}, false}).first->second;
    entry.data = std::move(*cur);
    entry.stable_prefix_len = std::min(entry.stable_prefix_len, new_size);
    entry.atomic_rename = false;
    entry.rename_source.reset();
    if (new_size > old_size) {
        entry.dirty_ranges.push_back({old_size, new_size - old_size});
    } else {
        for (auto& range : entry.dirty_ranges) {
            range.length = range.offset >= new_size ? 0 : std::min(range.length, new_size - range.offset);
        }
    }
    trace_.record(scheduler_.now(), TraceKind::DiskWrite, host_name_, path,
                  "truncate=" + std::to_string(new_size));
    return DiskResult{DiskError::Ok, new_size};
}

VirtualDisk::IoDelayAwaiter VirtualDisk::ftruncate(std::weak_ptr<bool> host_alive,
                                                   const std::string& path,
                                                   size_t new_size) {
    const Duration lat = sample_io_latency();
    return IoDelayAwaiter{
        &scheduler_,
        host_name_,
        std::move(host_alive),
        lat,
        [this, path, new_size]() -> DiskResult {
            return ftruncate_sync(path, new_size);
        },
        DiskResult{}
    };
}

std::optional<std::string> VirtualDisk::read_file_sync(const std::string& path) {
    ++stats_.reads;
    auto content = current_content(path);
    if (content.has_value() && !content->empty() && cfg_.bit_rot_rate > 0.0 &&
        rng_.chance(cfg_.bit_rot_rate)) {
        const size_t byte_idx = static_cast<size_t>(rng_.range_u64(0, content->size() - 1));
        const uint8_t bit_mask = static_cast<uint8_t>(1U << rng_.range_u64(0, 7));
        (*content)[byte_idx] = static_cast<char>(
            static_cast<uint8_t>((*content)[byte_idx]) ^ bit_mask);
        ++stats_.bit_rot_events;
        trace_.record(scheduler_.now(), TraceKind::DiskCorrupt, host_name_, path,
                      "bit_rot_byte=" + std::to_string(byte_idx));
    }
    trace_.record(scheduler_.now(), TraceKind::DiskRead, host_name_, path,
                  content.has_value() ? ("bytes=" + std::to_string(content->size())) : "missing");
    return content;
}

VirtualDisk::ReadAwaiter VirtualDisk::read_file(std::weak_ptr<bool> host_alive,
                                                const std::string& path) {
    const Duration lat = sample_io_latency();
    return ReadAwaiter{
        &scheduler_,
        host_name_,
        std::move(host_alive),
        lat,
        [this, path]() -> std::optional<std::string> {
            return read_file_sync(path);
        },
        std::nullopt
    };
}

DiskResult VirtualDisk::fsync_sync(const std::string& path) {
    const DiskError err = maybe_inject_write_error(false);
    if (err != DiskError::Ok) {
        trace_.record(scheduler_.now(), TraceKind::DiskCorrupt, host_name_, path, "fsync_io_error");
        return DiskResult{err, 0};
    }
    ++stats_.fsyncs;
    size_t committed_bytes = 0;
    auto pit = page_cache_.find(path);
    if (pit != page_cache_.end()) {
        if (pit->second.data.has_value()) {
            committed_bytes = pit->second.data->size();
            durable_files_[path] = std::move(*pit->second.data);
        } else {
            durable_files_.erase(path);
        }
        page_cache_.erase(pit);
    }
    trace_.record(scheduler_.now(), TraceKind::DiskFsync, host_name_, path, "committed");
    return DiskResult{DiskError::Ok, committed_bytes};
}

VirtualDisk::IoDelayAwaiter VirtualDisk::fsync(std::weak_ptr<bool> host_alive,
                                               const std::string& path) {
    const Duration lat = sample_fsync_latency();
    return IoDelayAwaiter{
        &scheduler_,
        host_name_,
        std::move(host_alive),
        lat,
        [this, path]() -> DiskResult {
            return fsync_sync(path);
        },
        DiskResult{}
    };
}

DiskResult VirtualDisk::fsync_all_sync() {
    const DiskError err = maybe_inject_write_error(false);
    if (err != DiskError::Ok) {
        trace_.record(scheduler_.now(), TraceKind::DiskCorrupt, host_name_, "*", "fsync_io_error");
        return DiskResult{err, 0};
    }
    ++stats_.fsyncs;
    const size_t count = page_cache_.size();
    for (auto& [path, entry] : page_cache_) {
        if (entry.data.has_value()) {
            durable_files_[path] = std::move(*entry.data);
        } else {
            durable_files_.erase(path);
        }
    }
    page_cache_.clear();
    trace_.record(scheduler_.now(), TraceKind::DiskFsync, host_name_, "*",
                  "files=" + std::to_string(count));
    return DiskResult{DiskError::Ok, count};
}

VirtualDisk::IoDelayAwaiter VirtualDisk::fsync_all(std::weak_ptr<bool> host_alive) {
    const Duration lat = sample_fsync_latency();
    return IoDelayAwaiter{
        &scheduler_,
        host_name_,
        std::move(host_alive),
        lat,
        [this]() -> DiskResult {
            return fsync_all_sync();
        },
        DiskResult{}
    };
}

DiskResult VirtualDisk::remove_file_sync(const std::string& path) {
    if (auto err = maybe_inject_write_error(false); err != DiskError::Ok) {
        trace_.record(scheduler_.now(), TraceKind::DiskCorrupt, host_name_, path, "io_error");
        return DiskResult{err, 0};
    }
    page_cache_[path] = DirtyEntry{std::nullopt, 0, {}, true};
    trace_.record(scheduler_.now(), TraceKind::DiskWrite, host_name_, path, "remove");
    return DiskResult{DiskError::Ok, 0};
}

VirtualDisk::IoDelayAwaiter VirtualDisk::remove_file(std::weak_ptr<bool> host_alive,
                                                     const std::string& path) {
    const Duration lat = sample_io_latency();
    return IoDelayAwaiter{
        &scheduler_,
        host_name_,
        std::move(host_alive),
        lat,
        [this, path]() -> DiskResult {
            return remove_file_sync(path);
        },
        DiskResult{}
    };
}

DiskResult VirtualDisk::rename_file_sync(const std::string& old_path, const std::string& new_path) {
    if (old_path == new_path) return DiskResult{DiskError::Ok, 0};
    auto cur = current_content(old_path);
    if (!cur.has_value()) {
        return DiskResult{DiskError::NotFound, 0};
    }
    if (auto err = maybe_inject_write_error(false); err != DiskError::Ok) {
        trace_.record(scheduler_.now(), TraceKind::DiskCorrupt, host_name_, old_path, "io_error");
        return DiskResult{err, 0};
    }
    const size_t nbytes = cur->size();
    const bool source_durable = !page_cache_.contains(old_path) && durable_files_.contains(old_path);
    page_cache_[new_path] = DirtyEntry{
        std::move(*cur), 0, {}, true, source_durable,
        source_durable ? std::optional<std::string>(old_path) : std::nullopt};
    page_cache_[old_path] = DirtyEntry{std::nullopt, 0, {}, true, source_durable, std::nullopt};
    trace_.record(scheduler_.now(), TraceKind::DiskWrite, host_name_, new_path,
                  "rename_from=" + old_path);
    return DiskResult{DiskError::Ok, nbytes};
}

VirtualDisk::IoDelayAwaiter VirtualDisk::rename_file(std::weak_ptr<bool> host_alive,
                                                     const std::string& old_path,
                                                     const std::string& new_path) {
    const Duration lat = sample_io_latency();
    return IoDelayAwaiter{
        &scheduler_,
        host_name_,
        std::move(host_alive),
        lat,
        [this, old_path, new_path]() -> DiskResult {
            return rename_file_sync(old_path, new_path);
        },
        DiskResult{}
    };
}

bool VirtualDisk::exists(const std::string& path) const {
    return current_content(path).has_value();
}

std::vector<std::string> VirtualDisk::list_files() const {
    std::set<std::string> names;
    for (const auto& [k, _] : durable_files_) {
        names.insert(k);
    }
    for (const auto& [k, v] : page_cache_) {
        if (v.data.has_value()) {
            names.insert(k);
        } else {
            names.erase(k);
        }
    }
    return std::vector<std::string>(names.begin(), names.end());
}

std::optional<std::string> VirtualDisk::read_durable_sync(const std::string& path) const {
    auto it = durable_files_.find(path);
    if (it == durable_files_.end()) return std::nullopt;
    return it->second;
}

void VirtualDisk::on_host_crash() {
    if (page_cache_.empty()) return;
    const TimePoint now = scheduler_.now();
    std::set<std::string> handled_paths;

    // Resolve atomic renames of already-durable sources as indivisible pairs so
    // crash_reorder_rate can never unlink old_path while rolling back new_path.
    for (auto& [path, entry] : page_cache_) {
        if (!entry.atomic_rename || !entry.data.has_value()) continue;
        handled_paths.insert(path);
        auto src_it = entry.rename_source.has_value()
                          ? page_cache_.find(*entry.rename_source)
                          : page_cache_.end();
        const bool paired_src = (src_it != page_cache_.end() && src_it->second.atomic_rename &&
                                 !src_it->second.data.has_value());
        if (paired_src) {
            handled_paths.insert(src_it->first);
        }
        if (cfg_.crash_reorder_rate > 0.0 && rng_.chance(cfg_.crash_reorder_rate)) {
            durable_files_[path] = std::move(*entry.data);
            ++stats_.crash_reordered_persists;
            trace_.record(now, TraceKind::DiskCorrupt, host_name_, path, "crash_reordered_persist");
            if (paired_src) {
                durable_files_.erase(src_it->first);
                ++stats_.crash_reordered_persists;
                trace_.record(now, TraceKind::DiskCorrupt, host_name_, src_it->first,
                              "crash_reordered_persist");
            }
        } else {
            ++stats_.rollbacks;
            trace_.record(now, TraceKind::DiskCrashRollback, host_name_, path, "unflushed_lost");
            if (paired_src) {
                ++stats_.rollbacks;
                trace_.record(now, TraceKind::DiskCrashRollback, host_name_, src_it->first,
                              "unflushed_lost");
            }
        }
    }

    for (auto& [path, entry] : page_cache_) {
        if (handled_paths.contains(path)) continue;
        // Out-of-order dirty file persistence on crash (models OS page-cache writeback reordering).
        if (cfg_.crash_reorder_rate > 0.0 && rng_.chance(cfg_.crash_reorder_rate)) {
            if (entry.data.has_value()) {
                durable_files_[path] = std::move(*entry.data);
            } else {
                durable_files_.erase(path);
            }
            ++stats_.crash_reordered_persists;
            trace_.record(now, TraceKind::DiskCorrupt, host_name_, path, "crash_reordered_persist");
            continue;
        }
        if (!entry.atomic_rename && entry.data.has_value() && cfg_.torn_write_rate > 0.0 &&
            rng_.chance(cfg_.torn_write_rate)) {
            auto dit = durable_files_.find(path);
            if (!entry.full_rewrite && dit != durable_files_.end()) {
                // Dirty-extent torn write: preserve all untouched durable bytes (never truncating tail on pwrite).
                std::string torn = dit->second;
                size_t persisted_dirty = 0;
                for (const auto& r : entry.dirty_ranges) {
                    if (r.length == 0 || r.offset >= entry.data->size()) continue;
                    const size_t avail = std::min(r.length, entry.data->size() - r.offset);
                    size_t cut = 0;
                    if (avail == 1) {
                        cut = rng_.chance(0.5) ? 1 : 0;
                    } else {
                        if (cfg_.sector_size > 1) {
                            const size_t min_end = r.offset + 1;
                            const size_t max_end = r.offset + avail - 1;
                            const size_t first_sec = ((min_end + cfg_.sector_size - 1) / cfg_.sector_size) * cfg_.sector_size;
                            const size_t last_sec = (max_end / cfg_.sector_size) * cfg_.sector_size;
                            if (first_sec <= last_sec && first_sec >= min_end && first_sec <= max_end) {
                                const uint64_t num_choices = (last_sec - first_sec) / cfg_.sector_size;
                                const size_t end_pos = first_sec + static_cast<size_t>(rng_.range_u64(0, num_choices)) * cfg_.sector_size;
                                cut = end_pos - r.offset;
                            }
                        }
                        if (cut == 0) {
                            cut = static_cast<size_t>(rng_.range_u64(1, avail - 1));
                        }
                    }
                    if (cut > 0) {
                        if (r.offset + cut > torn.size()) {
                            torn.resize(r.offset + cut, '\0');
                        }
                        std::copy(entry.data->begin() + static_cast<std::ptrdiff_t>(r.offset),
                                  entry.data->begin() + static_cast<std::ptrdiff_t>(r.offset + cut),
                                  torn.begin() + static_cast<std::ptrdiff_t>(r.offset));
                        persisted_dirty += cut;
                    }
                }
                if (persisted_dirty == 0) {
                    ++stats_.rollbacks;
                    trace_.record(now, TraceKind::DiskCrashRollback, host_name_, path, "unflushed_lost");
                    continue;
                }
                durable_files_[path] = std::move(torn);
                ++stats_.torn_writes;
                trace_.record(now, TraceKind::DiskTornWrite, host_name_, path,
                              "dirty_persisted=" + std::to_string(persisted_dirty) +
                              " size=" + std::to_string(durable_files_[path].size()));
                continue;
            }
            if (entry.data->size() > 1 && entry.data->size() > entry.stable_prefix_len) {
                // Full-file or newly created file torn write (preserves stable_prefix_len).
                const size_t full_len = entry.data->size();
                const size_t min_cut = entry.stable_prefix_len + 1;
                if (min_cut < full_len) {
                    size_t cut = 0;
                    if (cfg_.sector_size > 1) {
                        const size_t first_sec = ((min_cut + cfg_.sector_size - 1) / cfg_.sector_size) * cfg_.sector_size;
                        const size_t last_sec = ((full_len - 1) / cfg_.sector_size) * cfg_.sector_size;
                        if (first_sec <= last_sec && first_sec >= min_cut && first_sec < full_len) {
                            const uint64_t num_choices = (last_sec - first_sec) / cfg_.sector_size;
                            const uint64_t pick = rng_.range_u64(0, num_choices);
                            cut = first_sec + static_cast<size_t>(pick) * cfg_.sector_size;
                        }
                    }
                    if (cut == 0) {
                        cut = static_cast<size_t>(rng_.range_u64(min_cut, full_len - 1));
                    }
                    durable_files_[path] = entry.data->substr(0, cut);
                    ++stats_.torn_writes;
                    trace_.record(now, TraceKind::DiskTornWrite, host_name_, path,
                                  "persisted=" + std::to_string(cut) + "/" + std::to_string(full_len));
                    continue;
                }
            }
        }
        ++stats_.rollbacks;
        trace_.record(now, TraceKind::DiskCrashRollback, host_name_, path, "unflushed_lost");
    }
    page_cache_.clear();
}

} // namespace detloom
