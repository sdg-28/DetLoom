#pragma once

#include "detloom/disk.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace detloom::storage {

inline constexpr size_t kFrameHeaderBytes = 16; // 8-byte LE length + 8-byte LE FNV-1a 64-bit hash

// Separates live disk-fault injections (EIO / ENOSPC) from unexpected adapter/harness errors.
struct FaultClassification {
    std::optional<std::string> adapter_error;
    std::optional<std::string> disk_fault;
};

inline uint64_t fnv1a_64(std::string_view sv) noexcept {
    uint64_t h = 0xcbf29ce484222325ULL;
    for (char ch : sv) {
        h ^= static_cast<unsigned char>(ch);
        h *= 0x100000001b3ULL;
    }
    return h;
}

inline void append_u64(std::string& out, uint64_t v) {
    for (int i = 0; i < 8; ++i) {
        out.push_back(static_cast<char>((v >> (i * 8)) & 0xFFU));
    }
}

inline bool read_u64(std::string_view in, size_t& pos, uint64_t& v) noexcept {
    if (pos > in.size() || in.size() - pos < 8) return false;
    v = 0;
    for (int i = 0; i < 8; ++i) {
        v |= static_cast<uint64_t>(static_cast<unsigned char>(in[pos + static_cast<size_t>(i)]))
             << (i * 8);
    }
    pos += 8;
    return true;
}

// Wraps `payload` in an explicit [len][fnv1a_64][payload] integrity frame so torn or corrupted
// files are rejected cleanly before reaching non-hardened third-party deserializers.
inline std::string frame_payload(std::string_view payload) {
    std::string framed;
    framed.reserve(kFrameHeaderBytes + payload.size());
    append_u64(framed, static_cast<uint64_t>(payload.size()));
    append_u64(framed, fnv1a_64(payload));
    framed.append(payload);
    return framed;
}

// Validates a [len][fnv1a_64][payload] frame and returns a view of the payload on success.
inline std::optional<std::string_view> unframe_payload(std::string_view framed) noexcept {
    if (framed.size() < kFrameHeaderBytes) return std::nullopt;
    uint64_t len = 0;
    uint64_t expected_hash = 0;
    size_t pos = 0;
    if (!read_u64(framed, pos, len) || !read_u64(framed, pos, expected_hash)) {
        return std::nullopt;
    }
    if (len != framed.size() - kFrameHeaderBytes) {
        return std::nullopt;
    }
    const std::string_view payload = framed.substr(kFrameHeaderBytes, static_cast<size_t>(len));
    if (fnv1a_64(payload) != expected_hash) {
        return std::nullopt;
    }
    return payload;
}

// Checks a synchronous HostDisk result, ignoring late writes from already-crashed hosts
// and cleanly separating EIO/ENOSPC injections from unexpected adapter errors.
inline bool check_disk_result(const HostDisk& disk,
                              DiskResult result,
                              const char* op,
                              FaultClassification& faults) {
    if (result.ok()) return true;
    if (!disk.is_host_alive()) return false;
    if (result.error == DiskError::IoError || result.error == DiskError::NoSpace) {
        if (!faults.disk_fault) {
            faults.disk_fault =
                std::string(op) + (result.error == DiskError::NoSpace ? " ENOSPC" : " EIO");
        }
    } else {
        faults.adapter_error = std::string(op) + " failed";
    }
    return false;
}

// Writes a framed payload to HostDisk. When `durable_fsync` is true, performs an atomic
// temp-file write -> fsync(tmp) -> rename(tmp, path) -> fsync(path) -> fsync(tmp) sequence
// (flushing the unlink tombstone so `tmp` cannot resurrect on crash).
inline bool write_framed_file(HostDisk& disk,
                              const std::string& path,
                              std::string_view payload,
                              bool durable_fsync,
                              FaultClassification& faults,
                              const std::string& tmp_path = {}) {
    const std::string framed = frame_payload(payload);
    if (durable_fsync) {
        const std::string tmp = tmp_path.empty() ? (path + ".tmp") : tmp_path;
        if (!check_disk_result(disk, disk.write_file_sync(tmp, framed), "write_file_sync", faults)) {
            return false;
        }
        if (!check_disk_result(disk, disk.fsync_sync(tmp), "fsync_sync", faults)) {
            return false;
        }
        if (!check_disk_result(disk, disk.rename_file_sync(tmp, path), "rename_file_sync", faults)) {
            return false;
        }
        if (!check_disk_result(disk, disk.fsync_sync(path), "fsync_sync", faults)) {
            return false;
        }
        if (!check_disk_result(disk, disk.fsync_sync(tmp), "fsync_sync", faults)) {
            return false;
        }
        return true;
    }
    return check_disk_result(disk, disk.write_file_sync(path, framed), "write_file_sync", faults);
}

// Reads and validates a framed file from HostDisk. Returns std::nullopt if missing, torn, or corrupted.
inline std::optional<std::string> read_framed_file(HostDisk& disk, const std::string& path) {
    auto raw = disk.read_file_sync(path);
    if (!raw) return std::nullopt;
    auto payload = unframe_payload(*raw);
    if (!payload) return std::nullopt;
    return std::string(*payload);
}

} // namespace detloom::storage
