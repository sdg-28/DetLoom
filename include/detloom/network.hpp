#pragma once

#include "detloom/rng.hpp"
#include "detloom/scheduler.hpp"
#include "detloom/task.hpp"
#include "detloom/time.hpp"
#include "detloom/trace.hpp"

#include <coroutine>
#include <cstdint>
#include <deque>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace detloom {

// Overflow-free, pure standard C++20 exact serialization delay calculation:
// returns floor(bytes * 1e9 / bandwidth_bytes_per_sec) clamped to int64_t::max().
inline Duration compute_serialization_delay(size_t bytes, uint64_t bandwidth_bytes_per_sec) noexcept {
    if (bandwidth_bytes_per_sec == 0 || bytes == 0) return Duration::zero();
    constexpr uint64_t kNsPerSec = 1'000'000'000ULL;
    constexpr uint64_t kMaxInt64 = static_cast<uint64_t>(std::numeric_limits<int64_t>::max());
    constexpr uint64_t kMaxWholeSec = kMaxInt64 / kNsPerSec;

    const uint64_t b = static_cast<uint64_t>(bytes);
    const uint64_t whole_sec = b / bandwidth_bytes_per_sec;
    const uint64_t rem = b % bandwidth_bytes_per_sec;
    if (whole_sec > kMaxWholeSec) {
        return Duration{std::numeric_limits<int64_t>::max()};
    }

    // Exact 30-step binary long division for floor(rem * 1'000'000'000 / bw) with 0 <= rem < bw.
    uint64_t q = 0;
    uint64_t r = 0;
    for (int bit = 29; bit >= 0; --bit) {
        q <<= 1;
        if (r >= bandwidth_bytes_per_sec - r) {
            r -= (bandwidth_bytes_per_sec - r);
            ++q;
        } else {
            r += r;
        }
        if (((kNsPerSec >> bit) & 1ULL) != 0ULL) {
            if (r >= bandwidth_bytes_per_sec - rem) {
                r -= (bandwidth_bytes_per_sec - rem);
                ++q;
            } else {
                r += rem;
            }
        }
    }

    const uint64_t base_ns = whole_sec * kNsPerSec;
    const uint64_t total_ns = (q >= kMaxInt64 - base_ns) ? kMaxInt64 : (base_ns + q);
    return Duration{static_cast<int64_t>(total_ns)};
}

struct Endpoint {
    std::string host;
    uint16_t port = 0;

    auto operator<=>(const Endpoint&) const = default;
};

struct Packet {
    Endpoint from;
    Endpoint to;
    std::string payload;
    TimePoint sent_at = TimePoint::epoch();
    TimePoint delivered_at = TimePoint::epoch();
};

// Network fault injection parameters (applied deterministically per packet).
struct FaultConfig {
    Duration min_latency = Duration::milliseconds(2);
    Duration max_latency = Duration::milliseconds(15);
    double drop_rate = 0.0;      // [0.0, 1.0]
    double dup_rate = 0.0;       // [0.0, 1.0] probability to emit an extra delayed copy
    double reorder_rate = 0.0;   // [0.0, 1.0] probability to add extra reorder jitter
    Duration reorder_max_extra = Duration::milliseconds(40);
    // Optional per-directed-link bandwidth cap in bytes/sec (0 = unlimited).
    // Applies exact FIFO serialization queueing to both UDP packets and TCP segments.
    uint64_t bandwidth_bytes_per_sec = 0;
    // Optional heavy-tail latency model; when set, overrides min_latency/max_latency sampling.
    std::optional<LatencyDistribution> latency_dist;
};

class Network;

// Simulated UDP socket bound to a (host, port) inside a Sim instance.
class UdpSocket : public std::enable_shared_from_this<UdpSocket> {
public:
    struct RecvAwaiter {
        std::shared_ptr<UdpSocket> sock;
        std::weak_ptr<bool> host_alive;
        std::optional<Duration> timeout;
        std::optional<Packet> result;
        RaceContext race_ctx;

        void set_cancel_hook(CancelHookSlot slot) { race_ctx.cancel_slot = std::move(slot); }
        void set_race_context(RaceContext ctx) { race_ctx = std::move(ctx); }

        bool await_ready() noexcept;
        void await_suspend(std::coroutine_handle<> h);
        std::optional<Packet> await_resume() noexcept;
    };

    UdpSocket(Network* net, Endpoint local, std::weak_ptr<bool> host_alive)
        : net_(net), local_(std::move(local)), host_alive_(std::move(host_alive)) {}

    const Endpoint& local_endpoint() const noexcept { return local_; }
    bool is_closed() const noexcept { return closed_; }

    // Non-blocking deterministic send through the simulated network.
    void send_to(const std::string& dst_host, uint16_t dst_port, std::string payload);

    // Coroutine awaitable receive; returns std::nullopt if timeout expires or socket closes.
    RecvAwaiter recv_from(std::optional<Duration> timeout = std::nullopt) {
        return RecvAwaiter{shared_from_this(), host_alive_, timeout, std::nullopt, {}};
    }

    // Legacy 2-argument overload retained for backward compatibility.
    RecvAwaiter recv_from(std::shared_ptr<UdpSocket> self,
                          std::optional<Duration> timeout = std::nullopt) {
        return RecvAwaiter{std::move(self), host_alive_, timeout, std::nullopt, {}};
    }

    // Immediate non-blocking poll.
    std::optional<Packet> try_recv();

    void close();

private:
    friend class Network;
    friend struct RecvAwaiter;

    struct Waiter {
        std::weak_ptr<bool> host_alive;
        std::coroutine_handle<> handle = nullptr;
        std::shared_ptr<bool> satisfied;
        std::shared_ptr<EventId> timer_id;
        std::optional<Packet>* out_slot = nullptr;
        RaceClaimFn try_claim;
    };

    void deliver_packet(Packet pkt);

    Network* net_ = nullptr;
    Endpoint local_;
    std::weak_ptr<bool> host_alive_;
    bool closed_ = false;
    std::deque<Packet> rx_queue_;
    std::optional<Waiter> waiter_;
};

// Deterministic virtual network supporting latency/jitter, drops, duplication,
// reordering, per-link bandwidth serialization queueing, and symmetric/asymmetric partitions.
class Network {
public:
    Network(Scheduler& scheduler, Rng& rng, TraceLog& trace)
        : scheduler_(scheduler), rng_(rng), trace_(trace) {}

    void set_fault_config(const FaultConfig& cfg) { fault_cfg_ = cfg; }
    const FaultConfig& fault_config() const noexcept { return fault_cfg_; }

    void set_on_heal(std::function<void()> cb) { on_heal_ = std::move(cb); }

    std::shared_ptr<UdpSocket> bind_udp(const std::string& host, uint16_t port,
                                        std::weak_ptr<bool> host_alive);
    void close_host_sockets(const std::string& host);

    // Directional partition: packets from `from_host` -> `to_host` are dropped.
    void partition_oneway(const std::string& from_host, const std::string& to_host);
    // Bidirectional partition: both directions dropped.
    void partition(const std::string& a, const std::string& b);
    void heal_oneway(const std::string& from_host, const std::string& to_host);
    void heal(const std::string& a, const std::string& b);
    void heal_all();

    bool is_partitioned(const std::string& from_host, const std::string& to_host) const;

    // Reserves wire-serialization time on directed link (from_host -> to_host).
    // Returns the TimePoint at which the last bit finishes serializing onto the wire.
    TimePoint reserve_link_tx(const std::string& from_host, const std::string& to_host, size_t bytes);

    void send_udp(const Endpoint& from, const Endpoint& to, std::string payload);

    Scheduler& scheduler() noexcept { return scheduler_; }

    struct Stats {
        uint64_t sent = 0;
        uint64_t delivered = 0;
        uint64_t dropped_partition = 0;
        uint64_t dropped_fault = 0;
        uint64_t dropped_no_socket = 0;
        uint64_t duplicated = 0;
    };

    const Stats& stats() const noexcept { return stats_; }

private:
    Scheduler& scheduler_;
    Rng& rng_;
    TraceLog& trace_;
    FaultConfig fault_cfg_;
    std::map<Endpoint, std::weak_ptr<UdpSocket>> sockets_;
    std::set<std::pair<std::string, std::string>> blocked_links_;
    std::map<std::pair<std::string, std::string>, TimePoint> link_busy_until_;
    std::function<void()> on_heal_;
    Stats stats_;

    Duration sample_latency();
};

} // namespace detloom
