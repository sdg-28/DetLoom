#pragma once

#include "detloom/time.hpp"

#include <cstdint>
#include <fstream>
#include <iomanip>
#include <locale>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

namespace detloom {

enum class TraceKind : uint8_t {
    SimStart,
    HostStart,
    HostCrash,
    HostRestart,
    HostPause,
    HostResume,
    NetSend,
    NetDeliver,
    NetDrop,
    NetDup,
    NetPartition,
    NetHeal,
    TcpConnect,
    TcpAccept,
    TcpSend,
    TcpRecv,
    TcpClose,
    TcpReset,
    DiskWrite,
    DiskFsync,
    DiskRead,
    DiskCrashRollback,
    DiskTornWrite,
    DiskCorrupt,
    ClockJump,
    ChaosAction,
    Note,
    InvariantFail
};

inline constexpr std::string_view to_string(TraceKind k) {
    switch (k) {
        case TraceKind::SimStart:          return "sim_start";
        case TraceKind::HostStart:         return "host_start";
        case TraceKind::HostCrash:         return "host_crash";
        case TraceKind::HostRestart:       return "host_restart";
        case TraceKind::HostPause:         return "host_pause";
        case TraceKind::HostResume:        return "host_resume";
        case TraceKind::NetSend:           return "net_send";
        case TraceKind::NetDeliver:        return "net_deliver";
        case TraceKind::NetDrop:           return "net_drop";
        case TraceKind::NetDup:            return "net_dup";
        case TraceKind::NetPartition:      return "net_partition";
        case TraceKind::NetHeal:           return "net_heal";
        case TraceKind::TcpConnect:        return "tcp_connect";
        case TraceKind::TcpAccept:         return "tcp_accept";
        case TraceKind::TcpSend:           return "tcp_send";
        case TraceKind::TcpRecv:           return "tcp_recv";
        case TraceKind::TcpClose:          return "tcp_close";
        case TraceKind::TcpReset:          return "tcp_reset";
        case TraceKind::DiskWrite:         return "disk_write";
        case TraceKind::DiskFsync:         return "disk_fsync";
        case TraceKind::DiskRead:          return "disk_read";
        case TraceKind::DiskCrashRollback: return "disk_crash_rollback";
        case TraceKind::DiskTornWrite:     return "disk_torn_write";
        case TraceKind::DiskCorrupt:       return "disk_corrupt";
        case TraceKind::ClockJump:         return "clock_jump";
        case TraceKind::ChaosAction:       return "chaos_action";
        case TraceKind::Note:              return "note";
        case TraceKind::InvariantFail:     return "invariant_fail";
    }
    return "unknown";
}

struct TraceEvent {
    uint64_t seq = 0;
    TimePoint time = TimePoint::epoch();
    TraceKind kind = TraceKind::Note;
    std::string actor;
    std::string target;
    std::string detail;
};

// Lightweight structured trace log with streaming 64-bit FNV-1a execution fingerprint.
class TraceLog {
public:
    explicit TraceLog(bool store_events = true) : store_events_(store_events) {}

    void record(TimePoint time, TraceKind kind, std::string actor,
                std::string target = {}, std::string detail = {}) {
        const uint64_t seq = count_++;
        mix_u64(seq);
        mix_u64(static_cast<uint64_t>(time.ns));
        mix_u64(static_cast<uint64_t>(kind));
        mix_str(actor);
        mix_str(target);
        mix_str(detail);

        if (store_events_) {
            events_.push_back(TraceEvent{
                seq, time, kind, std::move(actor), std::move(target), std::move(detail)
            });
        }
    }

    uint64_t fingerprint() const { return hash_; }
    uint64_t event_count() const { return count_; }
    const std::vector<TraceEvent>& events() const { return events_; }

    void clear() {
        events_.clear();
        count_ = 0;
        hash_ = 0xcbf29ce484222325ULL;
    }

    // Fast deterministic 64-bit FNV-1a payload hash for content-sensitive trace fingerprints.
    static uint64_t hash_bytes(std::string_view data) noexcept {
        uint64_t h = 0xcbf29ce484222325ULL;
        for (char ch : data) {
            h ^= static_cast<uint64_t>(static_cast<unsigned char>(ch));
            h *= 0x100000001b3ULL;
        }
        return h;
    }

    static std::string hex_hash(std::string_view data) {
        uint64_t h = hash_bytes(data);
        static constexpr char kHex[] = "0123456789abcdef";
        std::string out(16, '0');
        for (int i = 15; i >= 0; --i) {
            out[static_cast<size_t>(i)] = kHex[h & 0xFULL];
            h >>= 4;
        }
        return out;
    }

    std::string to_jsonl() const {
        std::ostringstream oss;
        oss.imbue(std::locale::classic());
        for (const auto& e : events_) {
            oss << "{\"seq\":" << e.seq
                << ",\"time_ns\":" << e.time.ns
                << ",\"kind\":\"" << to_string(e.kind) << "\""
                << ",\"actor\":\"" << escape_json(e.actor) << "\""
                << ",\"target\":\"" << escape_json(e.target) << "\""
                << ",\"detail\":\"" << escape_json(e.detail) << "\"}\n";
        }
        return oss.str();
    }

    bool write_jsonl(const std::string& path) const {
        std::ofstream ofs(path, std::ios::binary);
        if (!ofs) return false;
        ofs << to_jsonl();
        ofs.close();
        return ofs.good();
    }

    static std::string escape_json(std::string_view s) {
        std::string out;
        out.reserve(s.size());
        static constexpr char kHex[] = "0123456789abcdef";
        for (char ch : s) {
            const unsigned char c = static_cast<unsigned char>(ch);
            switch (c) {
                case '"':  out += "\\\""; break;
                case '\\': out += "\\\\"; break;
                case '\b': out += "\\b";  break;
                case '\f': out += "\\f";  break;
                case '\n': out += "\\n";  break;
                case '\r': out += "\\r";  break;
                case '\t': out += "\\t";  break;
                default:
                    if (c < 0x20) {
                        out += "\\u00";
                        out += kHex[(c >> 4) & 0x0F];
                        out += kHex[c & 0x0F];
                    } else {
                        out += ch;
                    }
                    break;
            }
        }
        return out;
    }

private:
    bool store_events_ = true;
    uint64_t count_ = 0;
    uint64_t hash_ = 0xcbf29ce484222325ULL;
    std::vector<TraceEvent> events_;

    void mix_byte(uint8_t b) {
        hash_ ^= b;
        hash_ *= 0x100000001b3ULL;
    }

    void mix_u64(uint64_t v) {
        for (int i = 0; i < 8; ++i) {
            mix_byte(static_cast<uint8_t>((v >> (i * 8)) & 0xFFU));
        }
    }

    void mix_str(std::string_view s) {
        mix_u64(static_cast<uint64_t>(s.size()));
        for (char ch : s) {
            mix_byte(static_cast<uint8_t>(static_cast<unsigned char>(ch)));
        }
    }
};

} // namespace detloom
