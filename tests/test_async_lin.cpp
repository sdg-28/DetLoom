#include "detloom/async.hpp"
#include "detloom/disk.hpp"
#include "detloom/linearizability.hpp"
#include "detloom/profiles.hpp"
#include "detloom/rpc.hpp"
#include "detloom/sim.hpp"
#include "detloom/tcp.hpp"

#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <limits>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

using namespace detloom;
using namespace detloom::literals;

#define SL_CHECK(cond)                                                                           \
    do {                                                                                         \
        if (!(cond)) {                                                                           \
            std::cerr << "FAIL at " << __FILE__ << ":" << __LINE__ << ": " #cond "\n";          \
            std::abort();                                                                        \
        }                                                                                        \
    } while (0)

static Task run_int_producer(std::shared_ptr<CancellationToken> tok,
                             std::shared_ptr<Channel<int>> ch,
                             std::shared_ptr<Notify> ev) {
    SL_CHECK(ch->try_send(1));
    SL_CHECK(ch->try_send(2));
    const bool sent3 = co_await ch->send(3, 100_ms);
    SL_CHECK(sent3);
    ch->close();
    ev->notify_one();
    tok->cancel();
}

static void test_cancellation_token_notify_and_channel() {
    Sim sim(2001);
    auto tok = std::make_shared<CancellationToken>();
    std::vector<int> received;
    bool notify_woke = false;
    bool saw_cancel = false;

    sim.register_host("node", [tok, &received, &notify_woke, &saw_cancel](HostContext& ctx) -> Task {
        auto ch = std::make_shared<Channel<int>>(ctx.scheduler(), ctx.name(), ctx.alive_flag(), 2);
        auto ev = std::make_shared<Notify>(ctx.scheduler(), ctx.name(), ctx.alive_flag());

        ctx.spawn(run_int_producer(tok, ch, ev));

        co_await ctx.sleep(5_ms);
        while (auto v = co_await ch->recv(50_ms)) {
            received.push_back(*v);
        }
        notify_woke = co_await ev->wait(50_ms);
        saw_cancel = tok->is_cancelled();
    });

    sim.run_for(100_ms);
    SL_CHECK(received.size() == 3 && received[0] == 1 && received[1] == 2 && received[2] == 3);
    SL_CHECK(notify_woke);
    SL_CHECK(saw_cancel);
    std::cout << "[PASS] test_cancellation_token_notify_and_channel\n";
}

static Task blocking_string_sender(std::shared_ptr<Channel<std::string>> ch,
                                   std::shared_ptr<bool> sent_ok) {
    *sent_ok = co_await ch->send(std::string("blocking_payload_must_survive"), 100_ms);
}

static Task timed_out_string_receiver(std::shared_ptr<Channel<std::string>> ch,
                                      std::shared_ptr<bool> got_timeout) {
    auto v = co_await ch->recv(5_ms);
    *got_timeout = !v.has_value();
}

static void test_channel_string_blocking_send_and_timeout_erase() {
    // Part A: Blocking SendAwaiter must NOT move-from payload when try_send fails.
    {
        Sim sim(2010);
        std::vector<std::string> got;
        auto sent_ok = std::make_shared<bool>(false);
        sim.register_host("n", [&got, sent_ok](HostContext& ctx) -> Task {
            auto ch = std::make_shared<Channel<std::string>>(ctx.scheduler(), ctx.name(), ctx.alive_flag(), 1);
            SL_CHECK(ch->try_send("first_item_filling_capacity"));
            ctx.spawn(blocking_string_sender(ch, sent_ok));
            co_await ctx.sleep(10_ms);
            auto v1 = co_await ch->recv(50_ms);
            auto v2 = co_await ch->recv(50_ms);
            SL_CHECK(v1.has_value() && v2.has_value());
            got.push_back(*v1);
            got.push_back(*v2);
        });
        sim.run_for(100_ms);
        SL_CHECK(*sent_ok);
        SL_CHECK(got.size() == 2);
        SL_CHECK(got[0] == "first_item_filling_capacity");
        SL_CHECK(got[1] == "blocking_payload_must_survive");
    }

    // Part B: Timed-out waiters are immediately erased from Channel/Notify/CancellationToken queues.
    {
        Sim sim(2011);
        auto got_timeout = std::make_shared<bool>(false);
        std::string delivered;
        size_t waiters_after_timeout = 999;
        size_t tok_cbs_after_timeout = 999;
        sim.register_host("n", [got_timeout, &delivered, &waiters_after_timeout, &tok_cbs_after_timeout](HostContext& ctx) -> Task {
            auto ch = std::make_shared<Channel<std::string>>(ctx.scheduler(), ctx.name(), ctx.alive_flag(), 1);
            auto tok = std::make_shared<CancellationToken>();
            ctx.spawn(timed_out_string_receiver(ch, got_timeout));
            for (int i = 0; i < 4; ++i) {
                const bool c = co_await tok->wait(ctx.scheduler(), ctx.name(), ctx.alive_flag(), 3_ms);
                SL_CHECK(!c);
            }
            tok_cbs_after_timeout = tok->pending_callbacks();
            co_await ctx.sleep(10_ms);
            waiters_after_timeout = ch->pending_recv_waiters();
            SL_CHECK(ch->try_send("after_timeout"));
            auto v = ch->try_recv();
            SL_CHECK(v.has_value());
            delivered = *v;
        });
        sim.run_for(60_ms);
        SL_CHECK(*got_timeout);
        SL_CHECK(waiters_after_timeout == 0);
        SL_CHECK(tok_cbs_after_timeout == 0);
        SL_CHECK(delivered == "after_timeout");
    }
    std::cout << "[PASS] test_channel_string_blocking_send_and_timeout_erase\n";
}

static Task timed_out_notify_waiter(std::shared_ptr<Notify> ev, std::shared_ptr<bool> woken) {
    *woken = co_await ev->wait(5_ms);
}

static void test_notify_all_timeout_erase_and_signal_retention() {
    Sim sim(2012);
    auto first_woken = std::make_shared<bool>(true);
    bool second_woken = false;
    size_t waiters_after_timeout = 999;
    sim.register_host("n", [first_woken, &second_woken, &waiters_after_timeout](HostContext& ctx) -> Task {
        auto ev = std::make_shared<Notify>(ctx.scheduler(), ctx.name(), ctx.alive_flag());
        ctx.spawn(timed_out_notify_waiter(ev, first_woken));
        co_await ctx.sleep(20_ms);
        waiters_after_timeout = ev->pending_waiters();
        ev->notify_all();
        second_woken = co_await ev->wait(10_ms);
    });
    sim.run_for(60_ms);
    SL_CHECK(!*first_woken);
    SL_CHECK(waiters_after_timeout == 0);
    SL_CHECK(second_woken);
    std::cout << "[PASS] test_notify_all_timeout_erase_and_signal_retention\n";
}

static ValueTask<int> compute_async_sum(HostContext* ctx, int a, int b) {
    co_await ctx->sleep(5_ms);
    co_return a + b;
}

static ValueTask<int> throwing_value_task(HostContext* ctx) {
    co_await ctx->sleep(2_ms);
    if (ctx != nullptr) {
        throw std::runtime_error("value_task_boom");
    }
    co_return 0;
}

static Task cancel_after_delay(HostContext* ctx, std::shared_ptr<CancellationToken> tok, Duration d) {
    co_await ctx->sleep(d);
    tok->cancel();
}

static Task delayed_channel_send(HostContext* ctx, std::shared_ptr<Channel<std::string>> ch,
                                 Duration d, std::string msg) {
    co_await ctx->sleep(d);
    SL_CHECK(ch->try_send(std::move(msg)));
}

static void test_value_task_and_cancellation_safe_when_any() {
    // Part A: ValueTask return, exception, empty-handle guard, and Channel cancellation-safe when_any.
    {
        Sim sim(2013);
        int sum = 0;
        bool caught_ex = false;
        bool caught_empty = false;
        size_t win_idx = 99;
        size_t waiters_after_cancel = 999;
        std::string survived_msg;

        sim.register_host("n", [&](HostContext& ctx) -> Task {
            sum = co_await compute_async_sum(&ctx, 19, 23);
            try {
                (void)co_await throwing_value_task(&ctx);
            } catch (const std::runtime_error& e) {
                caught_ex = (std::string(e.what()) == "value_task_boom");
            }
            try {
                ValueTask<int> empty_task;
                (void)co_await empty_task;
            } catch (const std::logic_error&) {
                caught_empty = true;
            }

            // Race ch->recv() (no timeout) against ctx.sleep(5_ms): sleep wins, losing recv MUST be
            // unregistered so the message arriving at 15ms is NOT swallowed!
            auto ch = std::make_shared<Channel<std::string>>(ctx.scheduler(), ctx.name(), ctx.alive_flag(), 4);
            ctx.spawn(delayed_channel_send(&ctx, ch, 15_ms, "must_not_be_eaten"));

            auto raced = co_await when_any(ctx, ch->recv(), ctx.sleep(5_ms));
            win_idx = raced.index();
            waiters_after_cancel = ch->pending_recv_waiters();

            auto next = co_await ch->recv(50_ms);
            SL_CHECK(next.has_value());
            survived_msg = *next;
        });

        sim.run_for(120_ms);
        SL_CHECK(sum == 42);
        SL_CHECK(caught_ex);
        SL_CHECK(caught_empty);
        SL_CHECK(win_idx == 1);
        SL_CHECK(waiters_after_cancel == 0);
        SL_CHECK(survived_msg == "must_not_be_eaten");
    }

    // Part B: Cancellation-safe when_any on single-waiter TcpStream::read and UdpSocket::recv_from.
    {
        Sim sim(2015);
        std::string tcp_got;
        std::string udp_got;

        sim.register_host("srv", [&tcp_got, &udp_got](HostContext& ctx) -> Task {
            auto l = ctx.bind_tcp(9300);
            auto udp = ctx.bind_udp(9301);
            auto c = co_await l->accept(200_ms);
            SL_CHECK(c.has_value() && *c);

            auto tok = std::make_shared<CancellationToken>();
            ctx.spawn(cancel_after_delay(&ctx, tok, 5_ms));

            // Cancel wins over TcpStream::read; losing read waiter MUST be unregistered so next read() works!
            auto r1 = co_await when_any(
                ctx,
                (*c)->read(64),
                tok->wait(ctx.scheduler(), ctx.name(), ctx.alive_flag(), 100_ms));
            SL_CHECK(r1.index() == 1 && std::get<1>(r1));

            auto tcp_res = co_await (*c)->read(64, 100_ms);
            SL_CHECK(tcp_res.ok() && !tcp_res.eof);
            tcp_got = tcp_res.data;

            // Sleep wins over UdpSocket::recv_from; losing UDP waiter MUST be unregistered!
            auto r2 = co_await when_any(ctx, udp->recv_from(), ctx.sleep(5_ms));
            SL_CHECK(r2.index() == 1);

            auto udp_pkt = co_await udp->recv_from(100_ms);
            SL_CHECK(udp_pkt.has_value());
            udp_got = udp_pkt->payload;
        });

        sim.register_host("cli", [](HostContext& ctx) -> Task {
            auto c = co_await ctx.connect_tcp("srv", 9300, 200_ms);
            SL_CHECK(c.has_value() && *c);
            auto udp = ctx.bind_udp(9302);
            co_await ctx.sleep(25_ms);
            auto w = co_await (*c)->write("tcp_survives_cancel", 100_ms);
            SL_CHECK(w.ok());
            co_await ctx.sleep(25_ms);
            udp->send_to("srv", 9301, "udp_survives_cancel");
        });

        sim.run_for(200_ms);
        SL_CHECK(tcp_got == "tcp_survives_cancel");
        SL_CHECK(udp_got == "udp_survives_cancel");
    }
    std::cout << "[PASS] test_value_task_and_cancellation_safe_when_any\n";
}

static Task tcp_writer_task(std::shared_ptr<TcpStream> stream,
                            std::string payload,
                            std::shared_ptr<std::vector<TcpError>> errs) {
    auto r = co_await stream->write(payload, 500_ms);
    errs->push_back(r.error);
}

static void test_tcp_concurrent_fifo_writes() {
    Sim sim(2002);
    FaultConfig fc;
    fc.min_latency = 1_ms;
    fc.max_latency = 2_ms;
    sim.set_fault_config(fc);

    TcpConfig tc;
    tc.recv_buffer_bytes = 64;
    tc.max_segment_bytes = 32;
    sim.set_tcp_config(tc);

    std::string server_got;
    auto errs = std::make_shared<std::vector<TcpError>>();

    sim.register_host("server", [&server_got](HostContext& ctx) -> Task {
        auto listener = ctx.bind_tcp(9000);
        auto acc = co_await listener->accept(500_ms);
        SL_CHECK(acc.has_value() && *acc != nullptr);
        auto stream = *acc;
        co_await ctx.sleep(30_ms);
        while (true) {
            auto r = co_await stream->read(256, 200_ms);
            if (r.error == TcpError::Closed || r.error == TcpError::ConnectionReset) break;
            if (r.error == TcpError::Ok) {
                if (r.eof) break;
                server_got.append(r.data);
            }
        }
    });

    sim.register_host("client", [errs](HostContext& ctx) -> Task {
        co_await ctx.sleep(2_ms);
        auto conn = co_await ctx.connect_tcp("server", 9000, 500_ms);
        SL_CHECK(conn.has_value() && *conn != nullptr);
        auto stream = *conn;

        ctx.spawn(tcp_writer_task(stream, std::string(80, 'A'), errs));
        ctx.spawn(tcp_writer_task(stream, std::string(80, 'B'), errs));
        co_await ctx.sleep(300_ms);
        stream->shutdown_write();
    });

    sim.run_for(500_ms);
    SL_CHECK(errs->size() == 2);
    SL_CHECK((*errs)[0] == TcpError::Ok && (*errs)[1] == TcpError::Ok);
    SL_CHECK(server_got.size() == 160);
    SL_CHECK(server_got.substr(0, 80) == std::string(80, 'A'));
    SL_CHECK(server_got.substr(80, 80) == std::string(80, 'B'));
    std::cout << "[PASS] test_tcp_concurrent_fifo_writes\n";
}

static void test_rpc_async_read_frame_and_recv_rpc() {
    Sim sim(2014);
    TcpConfig tc;
    tc.max_segment_bytes = 5; // Heavy fragmentation
    sim.set_tcp_config(tc);

    std::vector<rpc::RpcMessage> received;
    sim.register_host("srv", [&received](HostContext& ctx) -> Task {
        auto l = ctx.bind_tcp(9100);
        auto c = co_await l->accept(500_ms);
        SL_CHECK(c.has_value() && *c);
        rpc::FrameDecoder dec;
        for (int i = 0; i < 2; ++i) {
            auto rr = co_await rpc::recv_rpc(*c, dec, 500_ms, 7);
            SL_CHECK(rr.ok());
            received.push_back(std::move(*rr.message));
        }
    });
    sim.register_host("cli", [](HostContext& ctx) -> Task {
        auto c = co_await ctx.connect_tcp("srv", 9100, 500_ms);
        SL_CHECK(c.has_value() && *c);
        rpc::RpcMessage m1{7, 101, "alpha"};
        const auto w1 = co_await rpc::send_rpc(*c, m1, 500_ms);
        SL_CHECK(w1.ok());
        rpc::RpcMessage m2{8, 102, std::string(64, 'Q')};
        const auto w2 = co_await rpc::send_rpc(*c, m2, 500_ms);
        SL_CHECK(w2.ok());
    });
    sim.run_for(1_s);
    SL_CHECK(received.size() == 2);
    SL_CHECK(received[0].method == 7 && received[0].request_id == 101 && received[0].body == "alpha");
    SL_CHECK(received[1].method == 8 && received[1].request_id == 102 && received[1].body == std::string(64, 'Q'));
    std::cout << "[PASS] test_rpc_async_read_frame_and_recv_rpc\n";
}

static void test_disk_pwrite_pread_truncate_errors_and_crash_reorder() {
    Sim sim(2003);
    std::string slice;
    bool eio_seen = false;
    bool enospc_seen = false;
    bool trunc_enospc_seen = false;
    int phase = 0;

    sim.register_host("n1", [&slice, &eio_seen, &enospc_seen, &trunc_enospc_seen, &phase](HostContext& ctx) -> Task {
        if (phase == 0) {
            auto r1 = co_await ctx.disk().write_file("a.dat", "hello world");
            SL_CHECK(r1.ok() && r1.bytes == 11);
            auto r2 = co_await ctx.disk().pwrite("a.dat", 6, "SIMLM");
            SL_CHECK(r2.ok() && r2.bytes == 5);
            auto rd = co_await ctx.disk().pread("a.dat", 0, 11);
            SL_CHECK(rd.has_value());
            slice = *rd;
            auto tr = co_await ctx.disk().ftruncate("a.dat", 5);
            SL_CHECK(tr.ok() && tr.bytes == 5);
        } else if (phase == 1) {
            auto r = co_await ctx.disk().write_file("b.dat", "x");
            enospc_seen = (r.error == DiskError::NoSpace);
            auto tr = co_await ctx.disk().ftruncate("a.dat", 1024);
            trunc_enospc_seen = (tr.error == DiskError::NoSpace);
        } else {
            auto r = co_await ctx.disk().fsync("a.dat");
            eio_seen = (r.error == DiskError::IoError);
        }
    });

    DiskFaultConfig cfg;
    cfg.crash_reorder_rate = 1.0;
    sim.set_disk_fault_config(cfg);

    sim.run_for(40_ms);
    SL_CHECK(slice == "hello SIMLM");

    sim.crash("n1");
    auto* d = sim.host_disk("n1");
    SL_CHECK(d != nullptr);
    SL_CHECK(d->stats().crash_reordered_persists == 1);
    SL_CHECK(d->read_durable_sync("a.dat") == std::optional<std::string>{"hello"});

    phase = 1;
    DiskFaultConfig err_cfg;
    err_cfg.enospc_rate = 1.0;
    sim.set_disk_fault_config(err_cfg);
    sim.restart("n1");
    sim.run_for(40_ms);
    SL_CHECK(enospc_seen);
    SL_CHECK(trunc_enospc_seen);
    SL_CHECK(d->stats().enospc_errors == 2);

    phase = 2;
    DiskFaultConfig io_cfg;
    io_cfg.io_error_rate = 1.0;
    sim.set_disk_fault_config(io_cfg);
    sim.crash("n1");
    sim.restart("n1");
    sim.run_for(40_ms);
    SL_CHECK(eio_seen);
    SL_CHECK(d->stats().io_errors == 1);
    std::cout << "[PASS] test_disk_pwrite_pread_truncate_errors_and_crash_reorder\n";
}

static void test_network_and_tcp_bandwidth_queueing_exact_math() {
    // Part A: Exact 64-bit math on 10 GB/s link with 9.5 GB payload -> must be 0.95s, NOT 292 years!
    {
        const uint64_t bw_10gbs = 10'000'000'000ULL;
        const size_t bytes_9500mb = 9'500'000'000ULL;
        const Duration d = compute_serialization_delay(bytes_9500mb, bw_10gbs);
        SL_CHECK(d == Duration::milliseconds(950));
    }

    // Part B: Per-directed-link FIFO queueing on back-to-back UDP packets (2 x 1000B @ 100KB/s => 11ms and 21ms).
    {
        Sim sim(2004);
        FaultConfig fc;
        fc.min_latency = 1_ms;
        fc.max_latency = 1_ms;
        fc.bandwidth_bytes_per_sec = 100'000;
        sim.set_fault_config(fc);

        std::vector<TimePoint> arrivals;
        sim.register_host("b", [&arrivals](HostContext& ctx) -> Task {
            auto sock = ctx.bind_udp(7000);
            for (int i = 0; i < 2; ++i) {
                auto pkt = co_await sock->recv_from(100_ms);
                SL_CHECK(pkt.has_value());
                arrivals.push_back(ctx.sim_now());
            }
        });
        sim.register_host("a", [](HostContext& ctx) -> Task {
            auto sock = ctx.bind_udp(7001);
            sock->send_to("b", 7000, std::string(1000, 'x'));
            sock->send_to("b", 7000, std::string(1000, 'y'));
            co_return;
        });

        sim.run_for(100_ms);
        SL_CHECK(arrivals.size() == 2);
        SL_CHECK(arrivals[0] == TimePoint::epoch() + 11_ms);
        SL_CHECK(arrivals[1] == TimePoint::epoch() + 21_ms);
    }

    // Part C: TCP segments also obey bandwidth serialization delay (4000B @ 100KB/s => >= 40ms).
    {
        Sim sim(2005);
        FaultConfig fc;
        fc.min_latency = 1_ms;
        fc.max_latency = 1_ms;
        fc.bandwidth_bytes_per_sec = 100'000;
        sim.set_fault_config(fc);

        TimePoint done_at = TimePoint::epoch();
        sim.register_host("srv", [&done_at](HostContext& ctx) -> Task {
            auto l = ctx.bind_tcp(9200);
            auto c = co_await l->accept(200_ms);
            SL_CHECK(c.has_value() && *c);
            size_t total = 0;
            while (total < 4000) {
                auto r = co_await (*c)->read(4096, 200_ms);
                SL_CHECK(r.ok() && !r.eof);
                total += r.data.size();
            }
            done_at = ctx.sim_now();
        });
        sim.register_host("cli", [](HostContext& ctx) -> Task {
            auto c = co_await ctx.connect_tcp("srv", 9200, 200_ms);
            SL_CHECK(c.has_value() && *c);
            auto w = co_await (*c)->write(std::string(4000, 'T'), 200_ms);
            SL_CHECK(w.ok() && w.bytes_written == 4000);
        });
        sim.run_for(200_ms);
        SL_CHECK(done_at >= TimePoint::epoch() + 42_ms);
    }
    std::cout << "[PASS] test_network_and_tcp_bandwidth_queueing_exact_math\n";
}

static void test_swarm_profile_determinism() {
    Rng r1(42);
    Rng r2(42);
    for (int i = 0; i < 8; ++i) {
        const auto p1 = generate_swarm_profile(r1, "swarm_" + std::to_string(i));
        const auto p2 = generate_swarm_profile(r2, "swarm_" + std::to_string(i));
        SL_CHECK(p1.describe() == p2.describe());
    }
    std::cout << "[PASS] test_swarm_profile_determinism\n";
}

static void test_linearizability_checker_segmented_and_incomplete_writes() {
    auto tp = [](int64_t ms) { return TimePoint::epoch() + Duration::milliseconds(ms); };

    // Valid concurrent history across 30 disjoint time segments (120 ops total; fast via partitioning)
    {
        LinearizabilityChecker chk;
        for (int s = 0; s < 30; ++s) {
            const int64_t base = s * 100;
            const std::string v = "v" + std::to_string(s);
            const uint64_t p = chk.begin_op(KvOpKind::Put, "k", v, tp(base));
            const uint64_t g = chk.begin_op(KvOpKind::Get, "k", "", tp(base + 10));
            chk.finish_op(p, "OK", tp(base + 20));
            chk.finish_op(g, v, tp(base + 30));
        }
        auto res = chk.check();
        SL_CHECK(res.linearizable && !res.hit_search_limit);
    }
    // Invalid stale read
    {
        LinearizabilityChecker chk;
        const uint64_t id1 = chk.begin_op(KvOpKind::Put, "k", "v1", tp(0));
        chk.finish_op(id1, "OK", tp(5));
        const uint64_t id2 = chk.begin_op(KvOpKind::Put, "k", "v2", tp(10));
        chk.finish_op(id2, "OK", tp(20));
        const uint64_t id3 = chk.begin_op(KvOpKind::Get, "k", "", tp(25));
        chk.finish_op(id3, "v1", tp(35));
        auto res = chk.check();
        SL_CHECK(!res.linearizable);
        SL_CHECK(res.failing_key == "k");
    }
    // Incomplete Put observed by subsequent Get -> linearizable
    {
        LinearizabilityChecker chk;
        (void)chk.begin_op(KvOpKind::Put, "k", "ghost_v", tp(0));
        const uint64_t g = chk.begin_op(KvOpKind::Get, "k", "", tp(10));
        chk.finish_op(g, "ghost_v", tp(20));
        SL_CHECK(chk.check().linearizable);
    }
    // Incomplete Put NOT observed -> also linearizable
    {
        LinearizabilityChecker chk;
        (void)chk.begin_op(KvOpKind::Put, "k", "ghost_v", tp(0));
        const uint64_t g = chk.begin_op(KvOpKind::Get, "k", "", tp(10));
        chk.finish_op(g, "", tp(20));
        SL_CHECK(chk.check().linearizable);
    }
    std::cout << "[PASS] test_linearizability_checker_segmented_and_incomplete_writes\n";
}

// v2.3.1 Regression Suite: P0-1 same-tick races, P1-2 RPC cancel propagation,
// CancellationToken crash cleanup, P1-5 same-tick linearizability & tri-state status, RPC truncated EOF.
static void test_when_any_same_tick_races_and_rpc_cancel() {
    // 1. Channel recv vs same-tick 5ms timeout (send scheduled before timeout fires)
    {
        Sim sim(901, false);
        int winner = -1;
        int got = -1;
        int remaining = -1;
        std::shared_ptr<Channel<int>> ch_ref;

        sim.register_host("h", [&](HostContext& ctx) -> Task {
            ch_ref = std::make_shared<Channel<int>>(ctx.scheduler(), ctx.name(), ctx.alive_flag(), 4);
            // Schedule send at 5ms BEFORE starting when_any(recv, sleep(5ms))
            sim.schedule_after(5_ms, [ch_ref]() { (void)ch_ref->try_send(42); });
            auto res = co_await when_any(ctx, ch_ref->recv(), ctx.sleep(5_ms));
            winner = static_cast<int>(res.index());
            if (winner == 0 && std::get<0>(res).has_value()) {
                got = *std::get<0>(res);
            }
            if (auto r = ch_ref->try_recv(); r.has_value()) {
                remaining = *r;
            }
        });
        sim.run_for(20_ms);
        // Must NEVER lose 42: either winner==0 got 42, or winner==1 left 42 in queue
        SL_CHECK((winner == 0 && got == 42 && remaining == -1) ||
                 (winner == 1 && got == -1 && remaining == 42));
    }

    // 2. UDP recv_from vs same-tick 5ms timeout
    {
        Sim sim(902, false);
        FaultConfig fc;
        fc.min_latency = 5_ms;
        fc.max_latency = 5_ms;
        sim.set_fault_config(fc);

        int winner = -1;
        bool got_pkt = false;
        bool left_in_queue = false;

        sim.register_host("srv", [&](HostContext& ctx) -> Task {
            auto sock = ctx.bind_udp(8800);
            auto res = co_await when_any(ctx, sock->recv_from(), ctx.sleep(5_ms));
            winner = static_cast<int>(res.index());
            if (winner == 0 && std::get<0>(res).has_value() && std::get<0>(res)->payload == "ping") {
                got_pkt = true;
            }
            if (auto rem = sock->try_recv(); rem.has_value() && rem->payload == "ping") {
                left_in_queue = true;
            }
        });
        sim.register_host("cli", [](HostContext& ctx) -> Task {
            auto sock = ctx.bind_udp(8801);
            sock->send_to("srv", 8800, "ping");
            co_return;
        });
        sim.run_for(20_ms);
        SL_CHECK(sim.network().stats().delivered == 1);
        SL_CHECK((winner == 0 && got_pkt && !left_in_queue) ||
                 (winner == 1 && !got_pkt && left_in_queue));
    }

    // 3. Dual-channel same-tick push: ch1->try_send("m1"); ch2->try_send("m2");
    {
        Sim sim(903, false);
        int winner = -1;
        std::string got;
        std::optional<std::string> ch2_rem;

        sim.register_host("h", [&](HostContext& ctx) -> Task {
            auto ch1 = std::make_shared<Channel<std::string>>(ctx.scheduler(), ctx.name(), ctx.alive_flag(), 4);
            auto ch2 = std::make_shared<Channel<std::string>>(ctx.scheduler(), ctx.name(), ctx.alive_flag(), 4);
            sim.schedule_after(5_ms, [ch1, ch2]() {
                SL_CHECK(ch1->try_send("m1"));
                SL_CHECK(ch2->try_send("m2"));
            });
            auto res = co_await when_any(ctx, ch1->recv(), ch2->recv());
            winner = static_cast<int>(res.index());
            if (winner == 0 && std::get<0>(res).has_value()) got = *std::get<0>(res);
            ch2_rem = ch2->try_recv();
        });
        sim.run_for(20_ms);
        SL_CHECK(winner == 0);
        SL_CHECK(got == "m1");
        SL_CHECK(ch2_rem.has_value() && *ch2_rem == "m2");
    }

    // 4. Cancelled sleep(10_s) in when_any must NOT advance virtual time under run_until_idle()
    {
        Sim sim(904, false);
        sim.register_host("h", [](HostContext& ctx) -> Task {
            auto ch = std::make_shared<Channel<int>>(ctx.scheduler(), ctx.name(), ctx.alive_flag(), 4);
            ctx.spawn([](HostContext* c, std::shared_ptr<Channel<int>> chan) -> Task {
                co_await c->sleep(3_ms);
                (void)chan->try_send(7);
            }(&ctx, ch));
            auto res = co_await when_any(ctx, ch->recv(), ctx.sleep(10_s));
            SL_CHECK(res.index() == 0);
            SL_CHECK(std::get<0>(res).has_value() && *std::get<0>(res) == 7);
        });
        auto status = sim.run_until_idle();
        SL_CHECK(status == Sim::RunStatus::Idle);
        SL_CHECK(sim.now() < TimePoint::epoch() + 100_ms);
    }

    // 5. P1-2: rpc::recv_rpc cancelled by when_any must unregister TcpStream::read_waiter_
    {
        Sim sim(905, false);
        FaultConfig fc;
        fc.min_latency = 1_ms;
        fc.max_latency = 1_ms;
        sim.set_fault_config(fc);

        bool re_read_ok = false;
        sim.register_host("srv", [](HostContext& ctx) -> Task {
            auto l = ctx.bind_tcp(9500);
            auto c = co_await l->accept(100_ms);
            SL_CHECK(c.has_value());
            co_await ctx.sleep(10_ms);
            auto wr = co_await (*c)->write("hello", 50_ms);
            SL_CHECK(wr.ok());
            co_await ctx.sleep(50_ms);
        });
        sim.register_host("cli", [&](HostContext& ctx) -> Task {
            auto c = co_await ctx.connect_tcp("srv", 9500, 100_ms);
            SL_CHECK(c.has_value());
            rpc::FrameDecoder dec;
            auto res = co_await when_any(ctx, rpc::recv_rpc(*c, dec, 50_ms), ctx.sleep(2_ms));
            SL_CHECK(res.index() == 1);
            // Immediately re-awaiting read on the same TcpStream must NOT throw concurrent read!
            auto r2 = co_await (*c)->read(64, 50_ms);
            re_read_ok = r2.ok() && r2.data == "hello";
        });
        sim.run_for(100_ms);
        SL_CHECK(re_read_ok);
    }

    // 6. RPC truncated frame at EOF reports protocol_error == true
    {
        Sim sim(906, false);
        FaultConfig fc;
        fc.min_latency = 1_ms;
        fc.max_latency = 1_ms;
        sim.set_fault_config(fc);

        bool saw_eof = false;
        bool saw_proto_err = false;
        bool was_ok = true;
        sim.register_host("srv", [](HostContext& ctx) -> Task {
            auto l = ctx.bind_tcp(9501);
            auto c = co_await l->accept(100_ms);
            SL_CHECK(c.has_value());
            // Send 4-byte header claiming 20 bytes, plus only 1 payload byte (5 bytes total), then FIN.
            std::string truncated("\x00\x00\x00\x14X", 5);
            auto wr = co_await (*c)->write(std::move(truncated), 50_ms);
            SL_CHECK(wr.ok());
            (*c)->shutdown_write();
            co_await ctx.sleep(50_ms);
        });
        sim.register_host("cli", [&](HostContext& ctx) -> Task {
            auto c = co_await ctx.connect_tcp("srv", 9501, 100_ms);
            SL_CHECK(c.has_value());
            rpc::FrameDecoder dec;
            auto rr = co_await rpc::recv_rpc(*c, dec, 50_ms);
            saw_eof = rr.eof;
            saw_proto_err = rr.protocol_error;
            was_ok = rr.ok();
        });
        sim.run_for(100_ms);
        SL_CHECK(saw_eof);
        SL_CHECK(saw_proto_err);
        SL_CHECK(!was_ok);
    }

    std::cout << "[PASS] test_when_any_same_tick_races_and_rpc_cancel\n";
}

static void test_cancellation_token_crash_cleanup_and_lin_order_tristate() {
    // 1. Shared CancellationToken across 100 crash/restart cycles must retain 0 dead callbacks.
    {
        Sim sim(907, false);
        auto tok = std::make_shared<CancellationToken>();
        sim.register_host("n", [tok](HostContext& ctx) -> Task {
            (void)co_await tok->wait(ctx.scheduler(), ctx.name(), ctx.alive_flag());
        });
        for (int i = 1; i <= 100; ++i) {
            sim.run_for(1_ms);
            sim.restart("n");
        }
        sim.run_for(1_ms);
        sim.crash("n");
        SL_CHECK(tok->pending_callbacks() == 0);
    }

    // 2. P1-5: Same-tick sequential Put(1ns->2ns) followed by stale Get(2ns->3ns) must be Violated.
    {
        LinearizabilityChecker lc;
        uint64_t w = lc.begin_op(KvOpKind::Put, "k", "X", TimePoint{1});
        lc.finish_op(w, "OK", TimePoint{2});
        uint64_t r = lc.begin_op(KvOpKind::Get, "k", "", TimePoint{2});
        lc.finish_op(r, "", TimePoint{3});
        auto res = lc.check();
        SL_CHECK(res.status == LinearizabilityStatus::Violated);
        SL_CHECK(!res.linearizable);
    }

    // 3. P1-5: Search limit exceeded yields Unknown (not Violated), and duplicate op ID throws.
    {
        LinearizabilityChecker lc;
        uint64_t id1 = lc.begin_op(KvOpKind::Put, "k", "1", TimePoint{1});
        uint64_t id2 = lc.begin_op(KvOpKind::Put, "k", "2", TimePoint{1});
        lc.finish_op(id1, "OK", TimePoint{10});
        lc.finish_op(id2, "OK", TimePoint{10});
        auto res = lc.check("", /*max_nodes=*/1);
        SL_CHECK(res.status == LinearizabilityStatus::Unknown);
        SL_CHECK(res.hit_search_limit);

        bool dup_threw = false;
        try {
            HistoryOp dup;
            dup.id = id1;
            dup.key = "k";
            lc.record(std::move(dup));
        } catch (const std::invalid_argument&) {
            dup_threw = true;
        }
        SL_CHECK(dup_threw);
    }

    std::cout << "[PASS] test_cancellation_token_crash_cleanup_and_lin_order_tristate\n";
}

int main() {
    test_cancellation_token_notify_and_channel();
    test_channel_string_blocking_send_and_timeout_erase();
    test_notify_all_timeout_erase_and_signal_retention();
    test_value_task_and_cancellation_safe_when_any();
    test_tcp_concurrent_fifo_writes();
    test_rpc_async_read_frame_and_recv_rpc();
    test_disk_pwrite_pread_truncate_errors_and_crash_reorder();
    test_network_and_tcp_bandwidth_queueing_exact_math();
    test_swarm_profile_determinism();
    test_linearizability_checker_segmented_and_incomplete_writes();
    test_when_any_same_tick_races_and_rpc_cancel();
    test_cancellation_token_crash_cleanup_and_lin_order_tristate();
    std::cout << "tests/test_async_lin.cpp: 12 tests passed.\n";
    return 0;
}
