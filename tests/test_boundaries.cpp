#include "detloom/async.hpp"
#include "detloom/linearizability.hpp"
#include "detloom/rpc.hpp"
#include "detloom/sim.hpp"

#include <iostream>
#include <limits>
#include <memory>
#include <stdexcept>
#include <string>

using namespace detloom;
using namespace detloom::literals;

#define CHECK(cond) do { if (!(cond)) throw std::runtime_error(#cond); } while (false)

static ValueTask<int> delayed_work(HostContext& ctx, int& effects) {
    co_await ctx.sleep(10_ms);
    ++effects;
    co_await ctx.sleep(10_ms);
    ++effects;
    co_return effects;
}

static ValueTask<int> nested_work(HostContext& ctx, int& effects) {
    const int result = co_await delayed_work(ctx, effects);
    ++effects;
    co_return result;
}

static void cancellation_unwinds_losers() {
    int effects = 0;
    bool finished = false;
    Sim sim;
    sim.register_host("h", [&](HostContext& ctx) -> Task {
        auto race = co_await when_any(ctx, nested_work(ctx, effects), ctx.sleep(1_ms));
        CHECK(race.index() == 1 && effects == 0);
        finished = true;
    });
    CHECK(sim.run_until_idle() == Sim::RunStatus::Idle);
    CHECK(finished && effects == 0);
    CHECK(sim.now() == TimePoint::epoch() + 1_ms);
    std::cout << "[PASS] cancellation_unwinds_losers\n";
}

// One complete frame, or a header split from the body. The last segment
// can arrive before, at, or after the competing timer.
static void rpc_race_preserves_frame() {
    for (bool split : {false, true}) {
        for (int delta : {-1, 0, 1}) {
            Sim sim;
            FaultConfig net;
            net.min_latency = net.max_latency = 1_ms;
            sim.set_fault_config(net);
            const Duration timeout = Duration::milliseconds((split ? 3 : 1) + delta);
            bool finished = false;
            sim.register_host("server", [&, timeout](HostContext& ctx) -> Task {
                auto listener = ctx.bind_tcp(9452);
                auto conn = co_await listener->accept();
                CHECK(conn.has_value());
                rpc::FrameDecoder decoder;
                auto raced = co_await when_any(ctx, rpc::recv_rpc(*conn, decoder, 20_ms),
                                               ctx.sleep(timeout));
                if (delta < 0) CHECK(raced.index() == 1);
                if (delta > 0) CHECK(raced.index() == 0);
                rpc::RpcReadResult result;
                if (raced.index() == 0) {
                    result = std::move(std::get<0>(raced));
                } else {
                    result = co_await rpc::recv_rpc(*conn, decoder, 10_ms);
                }
                CHECK(result.ok() && result.message->body == "hello");
                CHECK(result.message->request_id == 42);
                auto extra = co_await rpc::recv_rpc(*conn, decoder, 2_ms);
                CHECK(extra.error == TcpError::TimedOut && decoder.buffered_bytes() == 0);
                finished = true;
            });
            sim.register_host("client", [split](HostContext& ctx) -> Task {
                auto conn = co_await ctx.connect_tcp("server", 9452);
                CHECK(conn.has_value());
                rpc::RpcMessage msg{2, 42, "hello"};
                const auto frame = rpc::encode_frame(msg.encode());
                if (split) {
                    const auto first = co_await (*conn)->write(frame.substr(0, 4));
                    CHECK(first.ok());
                    co_await ctx.sleep(2_ms);
                }
                const auto last = co_await (*conn)->write(frame.substr(split ? 4 : 0));
                CHECK(last.ok());
                co_await ctx.sleep(30_ms);
            });
            CHECK(sim.run_until_idle() == Sim::RunStatus::Idle);
            CHECK(finished && sim.tcp().stats().bytes_delivered == 21);
            CHECK(sim.now() == TimePoint::epoch() + (split ? 34_ms : 32_ms));
        }
    }
    std::cout << "[PASS] rpc_race_preserves_frame\n";
}

static void paused_event_identity() {
    Scheduler scheduler;
    std::string order;
    scheduler.pause_host("h");
    auto owner = std::make_shared<char>('a');
    std::weak_ptr<char> weak = owner;
    auto a = scheduler.schedule_host_now("h", [&, owner] { order += *owner; });
    owner.reset();
    auto b = scheduler.schedule_host_now("h", [&] { order += 'b'; });
    scheduler.schedule_host_now("h", [&] { order += 'c'; });
    CHECK(scheduler.step_next() && scheduler.step_next() && scheduler.step_next());
    CHECK(scheduler.empty() && scheduler.pending_count() == 0);
    CHECK(!weak.expired());
    scheduler.cancel_event(a);
    CHECK(weak.expired());
    scheduler.schedule_now([&] { order += 'd'; });
    scheduler.resume_host("h");
    CHECK(scheduler.pending_count() == 3);
    scheduler.cancel_event(b);
    scheduler.cancel_event(b);
    CHECK(scheduler.pending_count() == 2);
    CHECK(scheduler.step_next() && scheduler.step_next());
    CHECK(order == "dc" && scheduler.empty() && scheduler.pending_count() == 0);
    scheduler.reset();
    scheduler.schedule_now([&] { order += 'e'; });
    scheduler.cancel_event(a);
    CHECK(scheduler.step_next() && order == "dce");
    std::cout << "[PASS] paused_event_identity\n";
}

static void torn_recreation() {
    for (bool append : {false, true}) {
        Sim sim;
        DiskFaultConfig cfg;
        cfg.torn_write_rate = 1;
        sim.set_disk_fault_config(cfg);
        sim.register_host("db", [append](HostContext& ctx) -> Task {
            auto d = ctx.disk();
            const auto op0 = co_await d.write_file("f", "OLDTAIL");
            CHECK(op0.ok());
            const auto op1 = co_await d.fsync("f");
            CHECK(op1.ok());
            const auto op2 = co_await d.remove_file("f");
            CHECK(op2.ok());
            if (append) {
                const auto op3 = co_await d.append("f", "ab");
                CHECK(op3.ok());
            } else {
                const auto op4 = co_await d.pwrite("f", 0, "ab");
                CHECK(op4.ok());
            }
            const auto too_large = co_await d.pwrite("f", std::numeric_limits<size_t>::max(), "xx");
            CHECK(too_large.error == DiskError::NoSpace);
        });
        sim.run_for(50_ms);
        sim.crash("db");
        CHECK(sim.host_disk("db")->read_durable_sync("f") == "a");
    }
    std::cout << "[PASS] torn_recreation\n";
}

static void final_verdicts() {
    Sim sim;
    sim.add_final_invariant("finish", [](const Sim&) -> std::optional<std::string> {
        return "missing";
    });
    CHECK(sim.run_for(1_ms) == Sim::RunStatus::Completed);
    CHECK(sim.run_and_finalize(1_ms) == Sim::RunStatus::InvariantViolation);
    auto result = run_seed_list({1, 2, 3}, 1_ms, [](Sim& s) {
        if (s.seed() == 2) s.mark_inconclusive("search limit");
    }, 2);
    CHECK(!result.all_passed() && result.seeds_run == 3 && result.seeds_passed == 2);
    CHECK(result.failures.empty() && result.inconclusive_seeds.size() == 1);
    CHECK(result.inconclusive_seeds.front().first == 2);
    CHECK(result.inconclusive_seeds.front().second == "search limit");
    std::cout << "[PASS] final_verdicts\n";
}

static void compatibility_and_limits() {
    HistoryOp old{1, KvOpKind::Put, "k", "X", "", "", TimePoint{1}, TimePoint{2}, false};
    CHECK(!old.completed && old.invoke_seq == 0 && old.complete_seq == 0);
    if constexpr (sizeof(size_t) >= 8) {
        CHECK(compute_serialization_delay(9'223'372'036ULL, 1).ns == 9'223'372'036'000'000'000LL);
        CHECK(compute_serialization_delay(9'223'372'037ULL, 1).ns == std::numeric_limits<int64_t>::max());
    }
    std::cout << "[PASS] compatibility_and_limits\n";
}

static void saturated_delivery() {
    constexpr auto limit = std::numeric_limits<int64_t>::max();
    static_assert((Duration{limit} + 1_ns).ns == limit);
    static_assert((1_ns + TimePoint{limit}).ns == limit);
    static_assert((Duration{-limit} + Duration{-2}).ns == -limit - 1);
    Sim s;
    FaultConfig cfg;
    cfg.min_latency = cfg.max_latency = 1_ms;
    cfg.dup_rate = 1;
    cfg.bandwidth_bytes_per_sec = 1;
    s.set_fault_config(cfg);
    s.run_until(TimePoint{limit - 100});
    s.network().send_udp({"a", 1}, {"b", 2}, "x");
    bool fired = false;
    s.scheduler().schedule_host_after("a", 1_ms, [&] { fired = true; });
    s.run_for(99_ns);
    CHECK(!fired && s.scheduler().pending_count() == 3);
    s.run_for(2_ms);
    CHECK(fired && s.now().ns == limit && s.scheduler().empty());
    if constexpr (sizeof(size_t) >= 8) {
        Sim tcp;
        tcp.set_fault_config(cfg);
        bool received = false;
        tcp.register_host("b", [&](HostContext& ctx) -> Task {
            auto listener = ctx.bind_tcp(9753);
            auto c = co_await listener->accept();
            CHECK(c);
            auto read = co_await (*c)->read(1);
            CHECK(read.data == "x" && tcp.now().ns == limit);
            received = true;
        });
        tcp.register_host("a", [&](HostContext& ctx) -> Task {
            auto c = co_await ctx.connect_tcp("b", 9753);
            CHECK(c);
            tcp.network().reserve_link_tx("a", "b", std::numeric_limits<size_t>::max());
            auto sent = co_await (*c)->write("x");
            CHECK(sent.ok());
            co_await ctx.sleep(Duration{limit});
        });
        tcp.run_for(1_s);
        CHECK(!received && tcp.tcp().stats().bytes_sent == 1);
        tcp.run_until_idle(100);
        CHECK(received);
    }
    std::cout << "[PASS] saturated_delivery\n";
}

static void offline_history() {
    for (bool reverse : {false, true}) {
        for (bool point : {false, true}) {
            HistoryOp put{1, KvOpKind::Put, "k", "v", "", "OK", TimePoint{point ? 10 : 0}, TimePoint{10}};
            HistoryOp get{2, KvOpKind::Get, "k", "", "", "", TimePoint{10}, TimePoint{point ? 10 : 20}};
            LinearizabilityChecker lc;
            lc.record(reverse ? get : put);
            lc.record(reverse ? put : get);
            CHECK(lc.check().linearizable && lc.history()[0].invoke_seq == 0);
            lc.clear();
            put.complete_seq = 2;
            get.invoke_seq = 3;
            lc.record(get);
            lc.record(put);
            CHECK(lc.check().status == LinearizabilityStatus::Violated);
        }
    }
    LinearizabilityChecker lc;
    auto id = lc.begin_op(KvOpKind::Put, "k", "x", TimePoint{5});
    for (int t : {4, 5, 6}) {
        bool rejected = false;
        try { lc.finish_op(id, "OK", TimePoint{t}); }
        catch (const std::invalid_argument&) { rejected = true; }
        CHECK(rejected == (t != 5));
    }
    CHECK(lc.history()[0].completed_at == TimePoint{5});
    std::cout << "[PASS] offline_history\n";
}

static void disk_extent_crash() {
    Sim sim;
    DiskFaultConfig cfg;
    cfg.torn_write_rate = 1;
    sim.set_disk_fault_config(cfg);
    bool done = false;
    sim.register_host("db", [&](HostContext& ctx) -> Task {
        auto d = ctx.disk();
        co_await d.write_file("f", "AAAAAAAAAA");
        co_await d.fsync("f");
        co_await d.pwrite("f", 0, "BB");
        co_await d.ftruncate("f", 20);
        co_await d.write_file("g", "kept");
        co_await d.fsync("g");
        co_await d.append("g", "");
        cfg.io_error_rate = 1;
        sim.set_host_disk_fault_config("db", cfg);
        auto rename = co_await d.rename_file("g", "h");
        auto remove = co_await d.remove_file("g");
        CHECK(rename.error == DiskError::IoError && remove.error == DiskError::IoError);
        done = true;
    });
    sim.run_for(100_ms);
    CHECK(done);
    sim.crash("db");
    auto* disk = sim.host_disk("db");
    auto data = disk->read_durable_sync("f");
    CHECK(data && data->size() > 10 && data->substr(0, 10) == "BAAAAAAAAA");
    CHECK(disk->read_durable_sync("g") == "kept" && !disk->exists("h"));
    CHECK(disk->stats().torn_writes == 1 && disk->stats().rollbacks == 1);
    std::cout << "[PASS] disk_extent_crash\n";
}

struct SleepProxy {
    HostContext& ctx;
    auto operator co_await() const { return ctx.sleep(5_ms); }
};

static Task void_work(HostContext& ctx, int& effects) {
    co_await ctx.sleep(20_ms);
    ++effects;
}

static ValueTask<int> mixed_work(HostContext& ctx, int& effects) {
    co_await void_work(ctx, effects);
    co_return ++effects;
}

static Task custom_work(HostContext& ctx, int& effects) {
    co_await SleepProxy{ctx};
    ++effects;
}

static void void_cancellation() {
    int effects = 0;
    bool done = false;
    Sim sim;
    sim.register_host("a", [&](HostContext& ctx) -> Task {
        auto winner = co_await when_any(ctx, void_work(ctx, effects), mixed_work(ctx, effects),
                                        custom_work(ctx, effects), ctx.sleep(1_ms));
        CHECK(winner.index() == 3);
        done = true;
    });
    sim.run_until_idle();
    CHECK(done && effects == 0 && sim.now() == TimePoint::epoch() + 1_ms);
    std::cout << "[PASS] void_cancellation\n";
}

static void racing_writes() {
    Sim sim;
    TcpConfig cfg;
    cfg.recv_buffer_bytes = 1;
    sim.set_tcp_config(cfg);
    bool done = false;
    sim.register_host("a", [](HostContext& ctx) -> Task {
        auto listener = ctx.bind_tcp(7345);
        auto c = co_await listener->accept();
        CHECK(c);
        co_await ctx.sleep(10_ms);
        auto first = co_await (*c)->read(1, 20_ms);
        auto second = co_await (*c)->read(1, 20_ms);
        CHECK(first.data == "a" && second.data == "b");
    });
    sim.register_host("b", [&](HostContext& ctx) -> Task {
        auto c = co_await ctx.connect_tcp("a", 7345);
        CHECK(c);
        auto rejected = (*c)->write("x");
        rejected.set_race_context({nullptr, [] { return false; }});
        CHECK(rejected.await_ready() && rejected.await_resume().error == TcpError::Cancelled);
        auto first = co_await (*c)->write("a");
        CHECK(first.ok());
        auto result = co_await when_any(ctx, (*c)->write("b"), (*c)->write("c"), ctx.sleep(50_ms));
        CHECK(result.index() == 0 && std::get<0>(result).ok());
        done = true;
        co_await ctx.sleep(25_ms);
    });
    sim.run_until_idle();
    CHECK(done && sim.tcp().stats().bytes_sent == 2);
    std::cout << "[PASS] racing_writes\n";
}

int main() {
    saturated_delivery();
    offline_history();
    disk_extent_crash();
    void_cancellation();
    racing_writes();
    cancellation_unwinds_losers();
    rpc_race_preserves_frame();
    paused_event_identity();
    torn_recreation();
    final_verdicts();
    compatibility_and_limits();
}
