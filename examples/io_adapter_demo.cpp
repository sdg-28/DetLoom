#include "detloom/profiles.hpp"
#include "detloom/sim.hpp"

#include <iostream>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

// ============================================================================
// 1. Existing "production" protocol module depending ONLY on abstract I/O
//    (zero dependency on DetLoom headers).
// ============================================================================

struct Transport {
    virtual ~Transport() = default;
    virtual void send(const std::string& peer, const std::string& msg) = 0;
    virtual int64_t now_ms() const = 0;
};

class PingPongNode {
public:
    PingPongNode(std::string id, std::vector<std::string> peers, std::shared_ptr<Transport> transport)
        : id_(std::move(id)), peers_(std::move(peers)), transport_(std::move(transport)) {}

    void on_tick() {
        for (const auto& peer : peers_) {
            if (peer == id_) continue;
            transport_->send(peer, "PING:" + id_ + ":" + std::to_string(++seq_));
            ++pings_sent_;
        }
    }

    void on_message(const std::string& from, const std::string& msg) {
        if (msg.rfind("PING:", 0) == 0) {
            ++pings_received_;
            transport_->send(from, "PONG:" + id_);
        } else if (msg.rfind("PONG:", 0) == 0) {
            ++pongs_received_;
            last_pong_ms_ = transport_->now_ms();
        }
    }

    uint64_t pings_sent() const noexcept { return pings_sent_; }
    uint64_t pings_received() const noexcept { return pings_received_; }
    uint64_t pongs_received() const noexcept { return pongs_received_; }
    int64_t last_pong_ms() const noexcept { return last_pong_ms_; }

private:
    std::string id_;
    std::vector<std::string> peers_;
    std::shared_ptr<Transport> transport_;
    uint64_t seq_ = 0;
    uint64_t pings_sent_ = 0;
    uint64_t pings_received_ = 0;
    uint64_t pongs_received_ = 0;
    int64_t last_pong_ms_ = -1;
};

// ============================================================================
// 2. Thin DetLoom adapter bridging the abstract Transport into UdpSocket
// ============================================================================

class DetLoomTransportAdapter final : public Transport {
public:
    static constexpr uint16_t kPort = 9000;

    DetLoomTransportAdapter(detloom::HostContext& ctx, std::shared_ptr<detloom::UdpSocket> sock)
        : ctx_(ctx), sock_(std::move(sock)) {}

    void send(const std::string& peer, const std::string& msg) override {
        sock_->send_to(peer, kPort, msg);
    }

    int64_t now_ms() const override {
        return ctx_.now().ns / 1'000'000;
    }

private:
    detloom::HostContext& ctx_;
    std::shared_ptr<detloom::UdpSocket> sock_;
};

int main() {
    using namespace detloom;
    using namespace detloom::literals;

    const std::vector<std::string> cluster = {"a", "b", "c"};
    auto profile = FaultProfile::wan_jitter();

    Sim sim(42, false);
    apply_profile(sim, profile);

    std::map<std::string, uint64_t> pong_counts;
    for (const auto& name : cluster) {
        sim.register_host(name, [cluster, &pong_counts](HostContext& ctx) -> Task {
            auto sock = ctx.bind_udp(DetLoomTransportAdapter::kPort);
            // Hold Transport via shared_ptr inside PingPongNode so child coroutines never dangle.
            auto adapter = std::make_shared<DetLoomTransportAdapter>(ctx, sock);
            auto node = std::make_shared<PingPongNode>(ctx.name(), cluster, adapter);

            auto recv_loop = [](std::shared_ptr<UdpSocket> s, std::shared_ptr<PingPongNode> n) -> Task {
                while (!s->is_closed()) {
                    auto pkt = co_await s->recv_from(100_ms);
                    if (s->is_closed()) break;
                    if (!pkt.has_value()) continue;
                    n->on_message(pkt->from.host, pkt->payload);
                }
            };
            ctx.spawn(recv_loop(sock, node));

            for (int i = 0; i < 10; ++i) {
                node->on_tick();
                co_await ctx.sleep(200_ms);
            }
            co_await ctx.sleep(500_ms);
            pong_counts[ctx.name()] = node->pongs_received();
        });
    }

    sim.run_for(3_s);

    std::cout << "=== DetLoom I/O Adapter Demo (profile=" << profile.name << ") ===\n";
    uint64_t total_pongs = 0;
    for (const auto& [name, count] : pong_counts) {
        std::cout << "  node " << name << ": pongs_received=" << count << "\n";
        total_pongs += count;
    }
    std::cout << "Total pongs: " << total_pongs
              << " | TraceHash: 0x" << std::hex << sim.trace().fingerprint() << std::dec << "\n";
    return total_pongs > 0 ? 0 : 1;
}
