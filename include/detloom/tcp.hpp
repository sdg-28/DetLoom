#pragma once

#include "detloom/network.hpp"
#include "detloom/rng.hpp"
#include "detloom/scheduler.hpp"
#include "detloom/task.hpp"
#include "detloom/time.hpp"
#include "detloom/trace.hpp"

#include <coroutine>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace detloom {

enum class TcpError : uint8_t {
    Ok,
    ConnectionRefused,
    ConnectionReset,
    BrokenPipe,
    TimedOut,
    Closed,
    Partitioned,
    Cancelled
};

inline constexpr std::string_view to_string(TcpError err) {
    switch (err) {
        case TcpError::Ok:                return "ok";
        case TcpError::ConnectionRefused: return "connection_refused";
        case TcpError::ConnectionReset:   return "connection_reset";
        case TcpError::BrokenPipe:        return "broken_pipe";
        case TcpError::TimedOut:          return "timed_out";
        case TcpError::Closed:            return "closed";
        case TcpError::Partitioned:       return "partitioned";
        case TcpError::Cancelled:         return "cancelled";
    }
    return "unknown";
}

struct TcpConfig {
    size_t recv_buffer_bytes = 65536;  // Peer receive window size (enforces backpressure)
    size_t max_segment_bytes = 1460;   // Max chunk per simulated TCP segment
    Duration connect_timeout = Duration::seconds(2);
};

struct TcpReadResult {
    std::string data;
    TcpError error = TcpError::Ok;
    bool eof = false;

    bool ok() const noexcept { return error == TcpError::Ok; }
};

struct TcpWriteResult {
    size_t bytes_written = 0;
    TcpError error = TcpError::Ok;

    bool ok() const noexcept { return error == TcpError::Ok; }
};

class TcpStack;
class TcpListener;

// Deterministic simulated TCP stream with ordered byte delivery, receive-window backpressure,
// segment chunking, partition-resilient retransmission, graceful FIN, and host-crash RST propagation.
class TcpStream : public std::enable_shared_from_this<TcpStream> {
public:
    struct ReadAwaiter {
        std::shared_ptr<TcpStream> stream;
        size_t max_bytes = 0;
        std::optional<Duration> timeout;
        TcpReadResult result;
        RaceContext race_ctx;

        void set_cancel_hook(CancelHookSlot slot) { race_ctx.cancel_slot = std::move(slot); }
        void set_race_context(RaceContext ctx) { race_ctx = std::move(ctx); }

        bool await_ready() noexcept;
        void await_suspend(std::coroutine_handle<> h);
        TcpReadResult await_resume() noexcept;
    };

    struct WriteAwaiter {
        std::shared_ptr<TcpStream> stream;
        std::string payload;
        std::optional<Duration> timeout;
        size_t written = 0;
        TcpWriteResult result;
        RaceContext race_ctx;

        void set_cancel_hook(CancelHookSlot slot) { race_ctx.cancel_slot = std::move(slot); }
        void set_race_context(RaceContext ctx) { race_ctx = std::move(ctx); }

        bool await_ready() noexcept;
        void await_suspend(std::coroutine_handle<> h);
        TcpWriteResult await_resume() noexcept;
    };

    TcpStream(TcpStack* stack, uint64_t conn_id, Endpoint local, Endpoint remote,
              std::weak_ptr<bool> host_alive, size_t recv_buf_cap);

    uint64_t id() const noexcept { return id_; }
    const Endpoint& local_endpoint() const noexcept { return local_; }
    const Endpoint& remote_endpoint() const noexcept { return remote_; }
    bool is_closed() const noexcept { return local_closed_; }
    bool is_reset() const noexcept { return reset_received_; }
    size_t buffered_rx_bytes() const noexcept { return rx_buffer_.size(); }
    TimePoint now() const noexcept;

    // Async read up to `max_bytes`. Returns EOF when peer called shutdown_write() and buffer drained.
    ReadAwaiter read(size_t max_bytes, std::optional<Duration> timeout = std::nullopt);

    // Async write `data`. Suspends under backpressure when peer's receive buffer is full
    // or while the link to the peer is partitioned. A when_any write
    // claims completion before sending its final chunk. Earlier chunks
    // can reach the peer even if cancellation or a timeout wins.
    WriteAwaiter write(std::string data, std::optional<Duration> timeout = std::nullopt);

    // Graceful half-close (sends ordered FIN to peer).
    void shutdown_write();

    // Full local close (sends FIN if not already sent).
    void close();

    // Immediate abortive reset (sends RST to peer; retries if link is temporarily partitioned).
    void reset();

private:
    friend class TcpStack;
    friend struct ReadAwaiter;
    friend struct WriteAwaiter;

    struct ReadWaiter {
        std::weak_ptr<bool> host_alive;
        std::coroutine_handle<> handle = nullptr;
        std::shared_ptr<bool> satisfied;
        std::shared_ptr<EventId> timer_id;
        size_t max_bytes = 0;
        TcpReadResult* out_slot = nullptr;
        RaceClaimFn try_claim;
        bool defer_consume = false;
        bool resume_queued = false;
    };

    struct WriteWaiter {
        std::weak_ptr<bool> host_alive;
        std::coroutine_handle<> handle = nullptr;
        std::shared_ptr<bool> satisfied;
        std::shared_ptr<EventId> timer_id;
        std::string remaining;
        size_t written_so_far = 0;
        TcpWriteResult* out_slot = nullptr;
        RaceClaimFn try_claim;
    };

    enum class SegmentKind : uint8_t { Data, Fin, Rst };

    struct PendingSegment {
        uint64_t seq = 0;
        SegmentKind kind = SegmentKind::Data;
        std::string data;
        TimePoint deliver_at = TimePoint::epoch();
    };

    void attach_peer(std::weak_ptr<TcpStream> peer) { peer_ = std::move(peer); }

    // Called on arrival at this stream from peer.
    void on_deliver_bytes(std::string chunk);
    void complete_read();
    void on_deliver_fin();
    void on_deliver_rst();
    void on_peer_window_opened();
    void on_network_heal();

    size_t peer_free_window() const noexcept;
    void enqueue_segment(SegmentKind kind, std::string chunk);
    void schedule_head_delivery(TimePoint at);
    void attempt_deliver(uint64_t timer_gen);
    void transmit_chunk(std::string chunk);
    void resume_write_waiter_if_possible();
    void fail_read_waiter(TcpError err);
    void fail_write_waiters(TcpError err);
    void fail_waiters(TcpError err);

    TcpStack* stack_ = nullptr;
    uint64_t id_ = 0;
    Endpoint local_;
    Endpoint remote_;
    std::weak_ptr<bool> host_alive_;
    std::weak_ptr<TcpStream> peer_;

    size_t recv_buf_cap_ = 65536;
    std::string rx_buffer_;
    size_t in_flight_to_peer_ = 0;
    TimePoint last_send_delivery_ = TimePoint::epoch();

    uint64_t next_tx_seq_ = 1;
    std::deque<PendingSegment> pending_tx_;
    uint64_t head_timer_gen_ = 0;
    bool stalled_on_partition_ = false;
    Duration retry_backoff_ = Duration::milliseconds(20);

    bool local_write_closed_ = false;
    bool local_closed_ = false;
    bool peer_fin_received_ = false;
    bool reset_received_ = false;
    bool reset_sent_ = false;

    std::optional<ReadWaiter> read_waiter_;
    std::deque<WriteWaiter> write_waiters_;
};

// Deterministic simulated TCP listener bound to (host, port).
class TcpListener : public std::enable_shared_from_this<TcpListener> {
public:
    struct AcceptAwaiter {
        std::shared_ptr<TcpListener> listener;
        std::optional<Duration> timeout;
        std::optional<std::shared_ptr<TcpStream>> result;
        RaceContext race_ctx;

        void set_cancel_hook(CancelHookSlot slot) { race_ctx.cancel_slot = std::move(slot); }
        void set_race_context(RaceContext ctx) { race_ctx = std::move(ctx); }

        bool await_ready() noexcept;
        void await_suspend(std::coroutine_handle<> h);
        std::optional<std::shared_ptr<TcpStream>> await_resume() noexcept;
    };

    TcpListener(TcpStack* stack, Endpoint local, std::weak_ptr<bool> host_alive)
        : stack_(stack), local_(std::move(local)), host_alive_(std::move(host_alive)) {}

    const Endpoint& local_endpoint() const noexcept { return local_; }
    bool is_closed() const noexcept { return closed_; }

    AcceptAwaiter accept(std::optional<Duration> timeout = std::nullopt);
    void close();

private:
    friend class TcpStack;
    friend struct AcceptAwaiter;

    struct Waiter {
        std::weak_ptr<bool> host_alive;
        std::coroutine_handle<> handle = nullptr;
        std::shared_ptr<bool> satisfied;
        std::shared_ptr<EventId> timer_id;
        std::optional<std::shared_ptr<TcpStream>>* out_slot = nullptr;
        RaceClaimFn try_claim;
    };

    void enqueue_connection(std::shared_ptr<TcpStream> stream);

    TcpStack* stack_ = nullptr;
    Endpoint local_;
    std::weak_ptr<bool> host_alive_;
    bool closed_ = false;
    std::deque<std::shared_ptr<TcpStream>> pending_;
    std::optional<Waiter> waiter_;
};

// Coordinates all deterministic TCP listeners and streams across a Sim instance.
class TcpStack {
public:
    struct ConnectAwaiter {
        TcpStack* stack = nullptr;
        std::string src_host;
        std::weak_ptr<bool> src_alive;
        Endpoint dst;
        Duration timeout = Duration::seconds(2);
        std::optional<std::shared_ptr<TcpStream>> result;

        bool await_ready() const noexcept { return false; }
        void await_suspend(std::coroutine_handle<> h);
        std::optional<std::shared_ptr<TcpStream>> await_resume() noexcept { return std::move(result); }
    };

    struct Stats {
        uint64_t connections_opened = 0;
        uint64_t connections_refused = 0;
        uint64_t connections_reset = 0;
        uint64_t bytes_sent = 0;
        uint64_t bytes_delivered = 0;
        uint64_t segments_sent = 0;
        uint64_t retransmissions = 0;
    };

    TcpStack(Scheduler& scheduler, Network& network, Rng& rng, TraceLog& trace)
        : scheduler_(scheduler), network_(network), rng_(rng), trace_(trace) {}

    void set_config(const TcpConfig& cfg) { cfg_ = cfg; }
    const TcpConfig& config() const noexcept { return cfg_; }
    const Stats& stats() const noexcept { return stats_; }

    std::shared_ptr<TcpListener> bind(const std::string& host, uint16_t port,
                                      std::weak_ptr<bool> host_alive);

    ConnectAwaiter connect(const std::string& src_host, std::weak_ptr<bool> src_alive,
                           const std::string& dst_host, uint16_t dst_port,
                           std::optional<Duration> timeout = std::nullopt);

    // Called by Sim::crash(host) to close listeners and send RST on all active streams of `host`.
    void on_host_crash(const std::string& host);

    // Called by Network::heal() / Network::heal_all() to wake partitioned connects/writes/retransmits.
    void on_network_heal();

    Scheduler& scheduler() noexcept { return scheduler_; }
    Network& network() noexcept { return network_; }
    TraceLog& trace() noexcept { return trace_; }
    Duration sample_oneway_latency();

private:
    friend class TcpStream;
    friend class TcpListener;
    friend struct ConnectAwaiter;

    struct PendingConnect {
        std::string src_host;
        std::string dst_host;
        std::shared_ptr<bool> done;
        std::shared_ptr<bool> stalled_on_partition;
        std::function<void()> retry_now;
    };

    uint16_t alloc_ephemeral_port(const std::string& host);
    void track_stream(const std::shared_ptr<TcpStream>& s);
    void register_pending_connect(std::string src_host, std::string dst_host,
                                  std::shared_ptr<bool> done,
                                  std::shared_ptr<bool> stalled_on_partition,
                                  std::function<void()> retry_now);

    Scheduler& scheduler_;
    Network& network_;
    Rng& rng_;
    TraceLog& trace_;
    TcpConfig cfg_;
    Stats stats_;

    uint64_t next_conn_id_ = 1;
    std::map<std::string, uint16_t> next_ephemeral_port_;
    std::map<Endpoint, std::weak_ptr<TcpListener>> listeners_;
    std::map<std::string, std::vector<std::weak_ptr<TcpStream>>> host_streams_;
    std::vector<PendingConnect> pending_connects_;
};

} // namespace detloom
