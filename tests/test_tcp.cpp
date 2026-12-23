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

static void test_tcp_ordered_chunked_stream() {
    Sim sim(42);
    // Heavy reorder jitter on underlying network; TCP must still preserve strict byte order.
    FaultConfig fcfg;
    fcfg.min_latency = 1_ms;
    fcfg.max_latency = 8_ms;
    fcfg.reorder_rate = 0.7;
    fcfg.reorder_max_extra = 25_ms;
    sim.set_fault_config(fcfg);

    TcpConfig tcfg;
    tcfg.max_segment_bytes = 64;   // Force many segments
    tcfg.recv_buffer_bytes = 1024; // Small window
    sim.set_tcp_config(tcfg);

    std::string expected;
    expected.reserve(4096);
    for (int i = 0; i < 4096; ++i) {
        expected.push_back(static_cast<char>('A' + (i % 26)));
    }
    std::string received;
    bool server_eof = false;

    sim.register_host("server", [&](HostContext& ctx) -> Task {
        auto listener = ctx.bind_tcp(8080);
        auto conn = co_await listener->accept(2_s);
        CHECK(conn.has_value());
        while (true) {
            auto r = co_await (*conn)->read(128, 2_s);
            CHECK(r.ok());
            if (r.eof) {
                server_eof = true;
                break;
            }
            received.append(r.data);
        }
    });

    sim.register_host("client", [&](HostContext& ctx) -> Task {
        co_await ctx.sleep(5_ms);
        auto conn = co_await ctx.connect_tcp("server", 8080, 2_s);
        CHECK(conn.has_value());
        auto w = co_await (*conn)->write(expected, 5_s);
        CHECK(w.ok());
        CHECK(w.bytes_written == expected.size());
        (*conn)->shutdown_write();
    });

    sim.run_for(5_s);
    CHECK(server_eof);
    CHECK(received == expected);
    CHECK(sim.tcp().stats().segments_sent >= 64);
    std::cout << "[PASS] test_tcp_ordered_chunked_stream (4096 bytes in "
              << sim.tcp().stats().segments_sent << " segments)\n";
}


static void test_tcp_backpressure_and_crash_rst() {
    Sim sim(99);
    TcpConfig tcfg;
    tcfg.recv_buffer_bytes = 256;
    tcfg.max_segment_bytes = 64;
    sim.set_tcp_config(tcfg);

    bool writer_blocked_then_completed = false;
    bool client_saw_rst = false;

    sim.register_host("server", [&](HostContext& ctx) -> Task {
        auto listener = ctx.bind_tcp(9000);
        auto conn = co_await listener->accept(2_s);
        CHECK(conn.has_value());
        // Delay reading so client hits receive-window backpressure first.
        co_await ctx.sleep(100_ms);
        size_t total = 0;
        while (total < 1024) {
            auto r = co_await (*conn)->read(128, 1_s);
            CHECK(r.ok() && !r.eof);
            total += r.data.size();
            co_await ctx.sleep(10_ms);
        }
        // Keep connection open until host crashes at t=400ms.
        co_await ctx.sleep(5_s);
    });

    sim.register_host("client", [&](HostContext& ctx) -> Task {
        co_await ctx.sleep(5_ms);
        auto conn = co_await ctx.connect_tcp("server", 9000, 2_s);
        CHECK(conn.has_value());

        const TimePoint t0 = ctx.sim_now();
        auto w = co_await (*conn)->write(std::string(1024, 'X'), 2_s);
        const TimePoint t1 = ctx.sim_now();
        CHECK(w.ok() && w.bytes_written == 1024);
        // Must have blocked waiting for server to start draining at 100ms.
        CHECK((t1 - t0) >= 90_ms);
        writer_blocked_then_completed = true;

        // Now wait for server crash RST.
        auto r = co_await (*conn)->read(64, 2_s);
        if (r.error == TcpError::ConnectionReset) {
            client_saw_rst = true;
        }
    });

    sim.schedule_after(400_ms, [&]() { sim.crash("server"); });
    sim.run_for(2_s);

    CHECK(writer_blocked_then_completed);
    CHECK(client_saw_rst);
    std::cout << "[PASS] test_tcp_backpressure_and_crash_rst\n";
}


static void test_tcp_partition_heal_reliable_delivery_and_connect_retry() {
    Sim sim(314);
    FaultConfig fcfg;
    fcfg.min_latency = 5_ms;
    fcfg.max_latency = 10_ms;
    sim.set_fault_config(fcfg);

    TcpConfig tcfg;
    tcfg.max_segment_bytes = 32;
    tcfg.recv_buffer_bytes = 4096;
    sim.set_tcp_config(tcfg);

    std::string expected;
    for (int i = 0; i < 512; ++i) {
        expected.push_back(static_cast<char>('a' + (i % 26)));
    }
    std::string received;
    bool server_eof = false;
    bool client_done = false;

    // Partition BEFORE connect to test SYN retry + heal wakeup.
    sim.partition("client", "server");

    sim.register_host("server", [&](HostContext& ctx) -> Task {
        auto listener = ctx.bind_tcp(7070);
        auto conn = co_await listener->accept(2_s);
        CHECK(conn.has_value());
        while (true) {
            auto r = co_await (*conn)->read(64, 2_s);
            CHECK(r.ok());
            if (r.eof) {
                server_eof = true;
                break;
            }
            received.append(r.data);
        }
    });

    sim.register_host("client", [&](HostContext& ctx) -> Task {
        co_await ctx.sleep(5_ms);
        // Starts while partitioned; must succeed after heal at 60ms.
        auto conn = co_await ctx.connect_tcp("server", 7070, 1_s);
        CHECK(conn.has_value());

        // Write first half; a partition at 90ms will hit in-flight segments and block second write.
        auto w1 = co_await (*conn)->write(expected.substr(0, 256), 1_s);
        CHECK(w1.ok() && w1.bytes_written == 256);

        co_await ctx.sleep(25_ms); // Lands inside the second partition [90ms, 180ms]
        auto w2 = co_await (*conn)->write(expected.substr(256), 1_s);
        CHECK(w2.ok() && w2.bytes_written == 256);
        (*conn)->shutdown_write();
        client_done = true;
    });

    sim.schedule_after(60_ms, [&]() { sim.heal("client", "server"); });
    sim.schedule_after(90_ms, [&]() { sim.partition("client", "server"); });
    sim.schedule_after(180_ms, [&]() { sim.heal_all(); });

    sim.run_for(2_s);
    CHECK(client_done);
    CHECK(server_eof);
    CHECK(received == expected);
    CHECK(sim.tcp().stats().retransmissions >= 1);
    std::cout << "[PASS] test_tcp_partition_heal_reliable_delivery_and_connect_retry (retransmits="
              << sim.tcp().stats().retransmissions << ")\n";
}


static void test_tcp_double_reset_idempotent() {
    Sim sim(17);
    sim.register_host("server", [&](HostContext& ctx) -> Task {
        auto listener = ctx.bind_tcp(7777);
        // Deliberately do NOT call accept(); leave connection queued in listener->pending_.
        co_await ctx.sleep(5_s);
    });
    sim.register_host("client", [&](HostContext& ctx) -> Task {
        co_await ctx.sleep(5_ms);
        auto conn = co_await ctx.connect_tcp("server", 7777, 1_s);
        CHECK(conn.has_value());
        auto r = co_await (*conn)->read(64, 2_s);
        CHECK(r.error == TcpError::ConnectionReset);
    });
    sim.schedule_after(100_ms, [&]() { sim.crash("server"); });
    sim.run_for(1_s);
    // Unaccepted pending stream must only be reset once (not once in listener->close() and again in host_streams_).
    CHECK(sim.tcp().stats().connections_reset == 1);
    std::cout << "[PASS] test_tcp_double_reset_idempotent\n";
}


static void test_coroutine_exception_after_co_await() {
    Sim sim(55);
    sim.register_host("boom", [](HostContext& ctx) -> Task {
        co_await ctx.sleep(10_ms);
        throw std::runtime_error("post-await-boom");
    });
    bool caught = false;
    try {
        sim.run_for(100_ms);
    } catch (const std::runtime_error& e) {
        caught = (std::string(e.what()) == "post-await-boom");
    }
    CHECK(caught);
    std::cout << "[PASS] test_coroutine_exception_after_co_await\n";
}


static void test_concurrent_await_throws() {
    Sim sim(66);
    sim.register_host("dup_udp", [](HostContext& ctx) -> Task {
        auto sock = ctx.bind_udp(5000);
        ctx.spawn([](std::shared_ptr<UdpSocket> s) -> Task {
            auto p = co_await s->recv_from(1_s);
            (void)p;
        }(sock));
        co_await ctx.sleep(1_ms);
        auto p = co_await sock->recv_from(1_s);
        (void)p;
    });
    bool caught = false;
    try {
        sim.run_for(100_ms);
    } catch (const std::logic_error&) {
        caught = true;
    }
    CHECK(caught);
    std::cout << "[PASS] test_concurrent_await_throws\n";
}


static void test_tcp_post_partition_multi_segment_no_deadlock() {
    Sim sim(101);
    FaultConfig fc;
    fc.min_latency = 10_ms;
    fc.max_latency = 10_ms;
    sim.set_fault_config(fc);

    TcpConfig tc;
    tc.max_segment_bytes = 4; // Force multiple segments
    sim.tcp().set_config(tc);

    std::string received;
    bool got_eof = false;

    sim.register_host("server", [&received, &got_eof](HostContext& ctx) -> Task {
        auto listener = ctx.bind_tcp(9100);
        auto conn = co_await listener->accept(2_s);
        CHECK(conn.has_value());
        while (ctx.is_alive()) {
            auto r = co_await (*conn)->read(64, 500_ms);
            CHECK(r.ok());
            if (r.eof) {
                got_eof = true;
                break;
            }
            received.append(r.data);
        }
    });

    sim.register_host("client", [](HostContext& ctx) -> Task {
        auto conn = co_await ctx.connect_tcp("server", 9100, 1_s);
        CHECK(conn.has_value());
        // Enqueue seq=1 ("AAAA") and seq=2 ("BBBB") before partition hits at +5ms
        auto w1 = co_await (*conn)->write("AAAABBBB", 500_ms);
        CHECK(w1.ok());
        // Partition is active at [25ms, 45ms]; wait until 46ms (after heal, before retry at 50ms)
        co_await ctx.sleep(26_ms);
        // Enqueue seq=3 ("CCCC") + FIN while seq=1 is still waiting on its retry timer
        auto w2 = co_await (*conn)->write("CCCC", 500_ms);
        CHECK(w2.ok());
        (*conn)->shutdown_write();
    });

    // Connection completes at 20ms (2*10ms). Client sends AAAABBBB at 20ms (due 30ms).
    // Partition at [25ms, 45ms]: seq=1 stalls at 30ms -> retry scheduled for 50ms.
    // Heal at 45ms, client sends CCCC+FIN at 46ms -> must NOT deadlock seq=2 or seq=3 or FIN!
    sim.scheduler().schedule_after(25_ms, [&]() { sim.network().partition("client", "server"); });
    sim.scheduler().schedule_after(45_ms, [&]() { sim.network().heal("client", "server"); });

    sim.run_for(500_ms);
    CHECK(received == "AAAABBBBCCCC");
    CHECK(got_eof);
    std::cout << "[PASS] test_tcp_post_partition_multi_segment_no_deadlock\n";
}


static void test_tcp_heal_precision_no_healthy_disturbance_or_connect_storm() {
    // Part A: Unrelated heal() must not disturb a healthy in-flight TCP stream.
    {
        auto run_healthy = [](bool inject_unrelated_heals) -> std::pair<int64_t, uint64_t> {
            Sim sim(202, true);
            FaultConfig fc;
            fc.min_latency = 5_ms;
            fc.max_latency = 40_ms;
            sim.set_fault_config(fc);

            int64_t arrival_ns = 0;
            sim.register_host("srv", [&arrival_ns](HostContext& ctx) -> Task {
                auto l = ctx.bind_tcp(9200);
                auto c = co_await l->accept(1_s);
                CHECK(c.has_value());
                auto r = co_await (*c)->read(32, 1_s);
                CHECK(r.ok() && r.data == "ping");
                arrival_ns = ctx.now().ns;
            });
            sim.register_host("cli", [](HostContext& ctx) -> Task {
                auto c = co_await ctx.connect_tcp("srv", 9200, 1_s);
                CHECK(c.has_value());
                auto w = co_await (*c)->write("ping", 1_s);
                CHECK(w.ok());
            });
            if (inject_unrelated_heals) {
                for (int t = 1; t <= 10; ++t) {
                    sim.scheduler().schedule_after(Duration::milliseconds(t * 5), [&]() {
                        sim.network().heal("other_a", "other_b");
                    });
                }
            }
            sim.run_for(500_ms);
            return {arrival_ns, sim.tcp().stats().retransmissions};
        };

        auto [t_base, r_base] = run_healthy(false);
        auto [t_heal, r_heal] = run_healthy(true);
        CHECK(t_base > 0);
        CHECK(t_base == t_heal);
        CHECK(r_base == 0 && r_heal == 0);
    }

    // Part B: Unrelated heal() while A<->B is partitioned must not cause connect retry storm.
    {
        auto run_partitioned_connect = [](bool inject_unrelated_heals) -> uint64_t {
            Sim sim(203);
            FaultConfig fc;
            fc.min_latency = 5_ms;
            fc.max_latency = 5_ms;
            sim.set_fault_config(fc);

            sim.register_host("srv", [](HostContext& ctx) -> Task {
                auto l = ctx.bind_tcp(9201);
                auto c = co_await l->accept(1_s);
                (void)c;
            });
            sim.register_host("cli", [](HostContext& ctx) -> Task {
                auto c = co_await ctx.connect_tcp("srv", 9201, 200_ms);
                CHECK(!c.has_value());
            });

            sim.network().partition("cli", "srv");
            if (inject_unrelated_heals) {
                for (int t = 1; t <= 8; ++t) {
                    sim.scheduler().schedule_after(Duration::milliseconds(t * 20), [&]() {
                        sim.network().heal("x", "y");
                    });
                }
            }
            sim.run_for(300_ms);
            return sim.tcp().stats().retransmissions;
        };

        const uint64_t base_rtx = run_partitioned_connect(false);
        const uint64_t storm_rtx = run_partitioned_connect(true);
        CHECK(base_rtx > 0);
        CHECK(storm_rtx == base_rtx);
    }

    std::cout << "[PASS] test_tcp_heal_precision_no_healthy_disturbance_or_connect_storm\n";
}


static void test_tcp_write_waiter_wakes_broken_pipe_on_peer_close() {
    Sim sim(303);
    FaultConfig fc;
    fc.min_latency = 2_ms;
    fc.max_latency = 2_ms;
    sim.set_fault_config(fc);

    TcpConfig tc;
    tc.recv_buffer_bytes = 64;
    sim.tcp().set_config(tc);

    TcpError write_err = TcpError::Ok;
    int64_t wake_ms = 0;

    sim.register_host("server", [](HostContext& ctx) -> Task {
        auto l = ctx.bind_tcp(9300);
        auto c = co_await l->accept(1_s);
        CHECK(c.has_value());
        // Never read; close after 30ms while client is blocked on backpressure.
        co_await ctx.sleep(30_ms);
        (*c)->close();
    });

    sim.register_host("client", [&write_err, &wake_ms](HostContext& ctx) -> Task {
        auto c = co_await ctx.connect_tcp("server", 9300, 1_s);
        CHECK(c.has_value());
        std::string payload(256, 'Z'); // Exceeds 64-byte recv window -> blocks
        auto w = co_await (*c)->write(payload, 500_ms);
        write_err = w.error;
        wake_ms = ctx.now().ns / 1'000'000;
    });

    sim.run_for(600_ms);
    CHECK(write_err == TcpError::BrokenPipe);
    CHECK(wake_ms < 100); // Woke immediately on peer close, did not wait 500ms timeout
    std::cout << "[PASS] test_tcp_write_waiter_wakes_broken_pipe_on_peer_close\n";
}


static void test_tcp_on_deliver_rst_clears_pending_tx() {
    Sim sim(501);
    FaultConfig fc;
    fc.min_latency = 5_ms;
    fc.max_latency = 5_ms;
    sim.set_fault_config(fc);

    sim.register_host("server", [](HostContext& ctx) -> Task {
        auto l = ctx.bind_tcp(9400);
        auto c = co_await l->accept(1_s);
        CHECK(c.has_value());
        co_await ctx.sleep(30_ms);
        // Send RST back to client along the unpartitioned B->A direction.
        (*c)->reset();
        // Keep server alive until end of test so peer_ weak_ptr stays valid.
        co_await ctx.sleep(400_ms);
    });

    sim.register_host("client", [](HostContext& ctx) -> Task {
        auto c = co_await ctx.connect_tcp("server", 9400, 1_s);
        CHECK(c.has_value());
        auto w = co_await (*c)->write("stalled_data", 1_s);
        CHECK(w.ok());
        co_await ctx.sleep(400_ms);
    });

    // One-way partition client->server after connect completes at 10ms, before data arrives at 15ms.
    sim.scheduler().schedule_after(12_ms, [&]() { sim.network().partition_oneway("client", "server"); });
    sim.run_for(500_ms);

    // Client stalled at 15ms, retried once at 35ms, and received RST around 45ms.
    // Once RST is delivered, pending_tx_ must be cleared so retries stop (well under 5, not 10+).
    CHECK(sim.tcp().stats().retransmissions >= 1);
    CHECK(sim.tcp().stats().retransmissions <= 3);
    std::cout << "[PASS] test_tcp_on_deliver_rst_clears_pending_tx (rtx="
              << sim.tcp().stats().retransmissions << ")\n";
}


static void test_tcp_shutdown_write_wakes_blocked_writer_and_keeps_read_alive() {
    Sim sim(502);
    FaultConfig fc;
    fc.min_latency = 2_ms;
    fc.max_latency = 2_ms;
    sim.set_fault_config(fc);
    TcpConfig tc;
    tc.recv_buffer_bytes = 1; // 1-byte recv window -> 3-byte write blocks under backpressure
    sim.set_tcp_config(tc);

    bool writer_finished = false;
    TcpWriteResult write_res{};
    std::string client_read_reply;

    sim.register_host("server", [](HostContext& ctx) -> Task {
        auto l = ctx.bind_tcp(9450);
        auto c = co_await l->accept(100_ms);
        CHECK(c.has_value());
        co_await ctx.sleep(20_ms);
        auto w = co_await (*c)->write("pong", 50_ms);
        CHECK(w.ok());
        auto r = co_await (*c)->read(16, 50_ms);
        CHECK(r.ok() && r.data == "a");
        co_await ctx.sleep(50_ms);
    });

    sim.register_host("client", [&](HostContext& ctx) -> Task {
        auto c = co_await ctx.connect_tcp("server", 9450, 100_ms);
        CHECK(c.has_value());
        auto stream = *c;
        ctx.spawn([](HostContext* c2, std::shared_ptr<TcpStream> writer) -> Task {
            co_await c2->sleep(10_ms);
            writer->shutdown_write();
        }(&ctx, stream));
        write_res = co_await stream->write("abc");
        writer_finished = true;
        // Read side must still work after shutdown_write().
        while (client_read_reply.size() < 4) {
            auto r = co_await stream->read(16, 100_ms);
            CHECK(r.ok() && !r.eof && !r.data.empty());
            client_read_reply += r.data;
        }
    });

    auto st = sim.run_until_idle();
    CHECK(st == Sim::RunStatus::Idle);
    CHECK(writer_finished);
    CHECK(write_res.bytes_written == 1);
    CHECK(write_res.error == TcpError::BrokenPipe);
    CHECK(client_read_reply == "pong");
    std::cout << "[PASS] test_tcp_shutdown_write_wakes_blocked_writer_and_keeps_read_alive\n";
}


int main() {
    test_tcp_ordered_chunked_stream();
    test_tcp_backpressure_and_crash_rst();
    test_tcp_partition_heal_reliable_delivery_and_connect_retry();
    test_tcp_double_reset_idempotent();
    test_coroutine_exception_after_co_await();
    test_concurrent_await_throws();
    test_tcp_post_partition_multi_segment_no_deadlock();
    test_tcp_heal_precision_no_healthy_disturbance_or_connect_storm();
    test_tcp_write_waiter_wakes_broken_pipe_on_peer_close();
    test_tcp_on_deliver_rst_clears_pending_tx();
    test_tcp_shutdown_write_wakes_blocked_writer_and_keeps_read_alive();
    std::cout << "tests/test_tcp.cpp: " << 11 << " tests passed.\n";
    return 0;
}
