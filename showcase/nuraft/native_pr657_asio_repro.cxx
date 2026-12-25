// Standalone, zero-DetLoom, REAL Asio TCP reproducer for eBay/NuRaft#695
// on unmodified eBay/NuRaft master (063bb93e5d56200e75209c7651de39e44bfc2694):
//
//   1. `n8`  -> N8_peer_last_log_idx_too_large (src/handle_append_entries.cxx:498)
//   2. `n16` -> N16_snapshot_for_peer_not_found (src/handle_snapshot_sync.cxx:121)
//
// Runs 3 real nuraft::raft_launcher nodes communicating over real 127.0.0.1
// kernel TCP sockets via unmodified nuraft::asio_service + real OS threads
// (zero DetLoom headers, zero FakeNetwork, zero patches to NuRaft).
//
// Scenario (pure real-world failure sequence):
//   1. Partition S1 from {S2, S3}; S1 appends uncommitted entries in term 1.
//   2. Majority {S2, S3} elects S2 (term 2), commits 8 entries, and compacts log
//      at snapshot idx=10.
//   3. Heal S1; S2 starts multi-object snapshot sync to S1 over real TCP.
//   4. Right after S1 receives chunk 0 (setting persistent is_receiving_snapshot=true),
//      S2 gets partitioned off mid-snapshot (simulating Leader failure mid-transfer).
//   5. {S1, S3} elect S3 (term 3) over real TCP. S3 sends normal AppendEntries to S1;
//      S1 replies (RECEIVING_SNAPSHOT, next_idx=S1.next_slot) -> Leader S3 aborts!

#include "in_memory_state_mgr.hxx"
#include "libnuraft/nuraft.hxx"

#include <atomic>
#include <chrono>
#include <cstring>
#include <iostream>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using namespace nuraft;

namespace {

class ConsoleLogger : public logger {
public:
    explicit ConsoleLogger(std::string prefix) : prefix_(std::move(prefix)) {}
    void put_details(int level, const char* /*src*/, const char* func,
                     size_t line, const std::string& log_line) override {
        if (level <= 3) {
            std::cerr << "[" << prefix_ << " L" << level << " " << func << ":" << line
                      << "] " << log_line << "\n" << std::flush;
        }
    }
    void set_level(int /*l*/) override {}
    int get_level() override { return 3; }
private:
    std::string prefix_;
};

class ReportingStateMgr : public inmem_state_mgr {
public:
    ReportingStateMgr(int srv_id, const std::string& endpoint)
        : inmem_state_mgr(srv_id, endpoint), id_(srv_id) {}

    void system_exit(const int exit_code) override {
        std::cerr << "[REAL_ASIO_TCP_FATAL_EXIT] node=S" << id_
                  << " exit_code=" << exit_code << "\n" << std::flush;
    }
private:
    int id_;
};

// Minimal multi-object (3 chunks) state machine so snapshot sync spans multiple real TCP RPCs.
class MultiChunkSm : public state_machine {
public:
    MultiChunkSm(int id,
                 std::atomic<int>* isolated_node_id,
                 std::atomic<int>* maj_leader_id,
                 std::atomic<bool>* s1_got_obj0)
        : id_(id),
          isolated_node_id_(isolated_node_id),
          maj_leader_id_(maj_leader_id),
          s1_got_obj0_(s1_got_obj0) {}

    ptr<buffer> commit(const ulong log_idx, buffer& data) override {
        std::lock_guard<std::mutex> lk(mu_);
        last_idx_ = log_idx;
        std::string s(reinterpret_cast<const char*>(data.data_begin()), data.size());
        kv_[log_idx] = std::move(s);
        return nullptr;
    }

    void create_snapshot(snapshot& s, async_result<bool>::handler_type& when_done) override {
        {
            std::lock_guard<std::mutex> lk(mu_);
            ptr<buffer> sb = s.serialize();
            last_snp_ = snapshot::deserialize(*sb);
        }
        ptr<std::exception> nil_err(nullptr);
        bool ok = true;
        when_done(ok, nil_err);
    }

    ptr<snapshot> last_snapshot() override {
        std::lock_guard<std::mutex> lk(mu_);
        return last_snp_;
    }

    int read_logical_snp_obj(snapshot& s, void*& user_ctx, ulong obj_id,
                             ptr<buffer>& data_out, bool& is_last_obj) override {
        (void)s;
        user_ctx = nullptr;
        data_out = buffer::alloc(64);
        std::memset(data_out->data_begin(), static_cast<int>('A' + (obj_id % 26)), 64);
        data_out->pos(0);
        is_last_obj = (obj_id >= 2);
        return 0;
    }

    void save_logical_snp_obj(snapshot& s, ulong& obj_id, buffer& data,
                              bool is_first_obj, bool is_last_obj) override {
        (void)s; (void)data; (void)is_first_obj; (void)is_last_obj;
        if (id_ == 1 && obj_id == 0 && !s1_got_obj0_->exchange(true)) {
            // Leader fails/partitions mid-snapshot right after delivering chunk 0 to S1.
            const int ldr = maj_leader_id_->load();
            if (ldr > 0) {
                isolated_node_id_->store(ldr);
            }
        }
        ++obj_id;
    }

    bool apply_snapshot(snapshot& s) override {
        std::lock_guard<std::mutex> lk(mu_);
        ptr<buffer> sb = s.serialize();
        last_snp_ = snapshot::deserialize(*sb);
        last_idx_ = s.get_last_log_idx();
        return true;
    }

    ulong last_commit_index() override {
        std::lock_guard<std::mutex> lk(mu_);
        return last_idx_;
    }

private:
    int id_;
    std::atomic<int>* isolated_node_id_;
    std::atomic<int>* maj_leader_id_;
    std::atomic<bool>* s1_got_obj0_;
    std::mutex mu_;
    ulong last_idx_ = 0;
    std::map<ulong, std::string> kv_;
    ptr<snapshot> last_snp_;
};

void append_entry(ptr<raft_server> srv, const std::string& payload, bool wait_ok) {
    ptr<buffer> msg = buffer::alloc(payload.size());
    std::memcpy(msg->data_begin(), payload.data(), payload.size());
    msg->pos(0);
    auto res = srv->append_entries({msg});
    if (wait_ok && res) {
        res->get();
    }
}

bool wait_until(const std::function<bool()>& pred, int timeout_ms) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (std::chrono::steady_clock::now() < deadline) {
        if (pred()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return pred();
}

} // namespace

int main(int argc, char** argv) {
    const std::string which = (argc > 1) ? argv[1] : "n8";
    if (which != "n8" && which != "n16") {
        std::cerr << "Usage: " << argv[0] << " [n8|n16]\n";
        return 2;
    }

    constexpr int kPorts[3] = {21101, 21102, 21103};
    std::atomic<int> isolated_node_id{0}; // 0 = no partition, 1/2/3 = isolated node ID
    std::atomic<int> maj_leader_id{0};
    std::atomic<bool> s1_got_obj0{false};

    raft_launcher launchers[3];
    ptr<MultiChunkSm> sms[3];
    ptr<raft_server> srvs[3];

    for (int i = 0; i < 3; ++i) {
        const int id = i + 1;
        const std::string ep = "127.0.0.1:" + std::to_string(kPorts[i]);
        auto sm = cs_new<MultiChunkSm>(id, &isolated_node_id, &maj_leader_id, &s1_got_obj0);
        auto smgr = cs_new<ReportingStateMgr>(id, ep);
        auto lg = cs_new<ConsoleLogger>("S" + std::to_string(id));
        sms[i] = sm;

        asio_service::options aopt;
        aopt.thread_pool_size_ = 2;
        aopt.invoke_req_cb_on_empty_meta_ = true;
        // Official asio_service callback modeling a clean network partition of isolated_node_id.
        aopt.read_req_meta_ = [id, &isolated_node_id](const asio_service::meta_cb_params& p,
                                                      const std::string&) -> bool {
            const int iso = isolated_node_id.load();
            if (iso == 0) return true;
            if (id == iso && p.src_id_ != iso) return false;
            if (id != iso && p.src_id_ == iso) return false;
            return true;
        };

        raft_params params;
        params.with_hb_interval(80);
        params.with_election_timeout_lower(180);
        params.with_election_timeout_upper(320);
        params.with_client_req_timeout(2000);
        params.with_reserved_log_items(0);
        params.with_snapshot_enabled(5);
        params.with_log_sync_stopping_gap(1);
        params.with_max_append_size(100);
        params.return_method_ = raft_params::blocking;

        raft_server::init_options iopt;
        iopt.skip_initial_election_timeout_ = (id != 1);

        srvs[i] = launchers[i].init(sm, smgr, lg, kPorts[i], aopt, params, iopt);
        if (!srvs[i]) {
            std::cerr << "Failed to launch S" << id << "\n";
            return 1;
        }
        if (id == 1 && !wait_until([&]() { return srvs[i]->is_initialized(); }, 5000)) {
            std::cerr << "Failed to initialize S1\n";
            return 1;
        }
    }

    // Step 0: Form real 3-node TCP cluster on 127.0.0.1:21101..21103 with S1 as initial Leader.
    if (!wait_until([&]() { return srvs[0]->is_leader(); }, 5000)) {
        std::cerr << "S1 failed to become initial leader\n";
        return 1;
    }
    for (int id = 2; id <= 3; ++id) {
        srv_config sc(id, "127.0.0.1:" + std::to_string(kPorts[id - 1]));
        auto r = srvs[0]->add_srv(sc);
        if (!r || !r->get_accepted()) {
            std::cerr << "add_srv S" << id << " failed\n";
            return 1;
        }
        wait_until([&]() {
            return srvs[0]->get_config()->get_servers().size() == static_cast<size_t>(id);
        }, 5000);
    }
    std::cout << "[step0] Formed 3-node real Asio TCP cluster on 127.0.0.1:21101..21103 (Leader=S1)\n"
              << std::flush;

    // Step 1: Isolate S1 over real TCP and append uncommitted entries to S1 while still in term 1.
    isolated_node_id.store(1);
    const size_t s1_uncommitted = (which == "n8") ? 14 : 9;
    std::vector<std::thread> writers;
    for (size_t i = 0; i < s1_uncommitted; ++i) {
        writers.emplace_back([&, i]() {
            append_entry(srvs[0], "s1_uncommitted_" + std::to_string(i), false);
        });
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(120));
    std::cout << "[step1] Isolated S1 over TCP; S1 next_slot="
              << (srvs[0]->get_last_log_idx() + 1) << "\n" << std::flush;

    // Step 2: Wait for {S2, S3} to elect a new Leader in term >= 2 over real TCP.
    int maj_leader = -1;
    int maj_follower = -1;
    if (!wait_until([&]() {
            if (srvs[1]->is_leader()) { maj_leader = 1; maj_follower = 2; return true; }
            if (srvs[2]->is_leader()) { maj_leader = 2; maj_follower = 1; return true; }
            return false;
        }, 6000)) {
        std::cerr << "Majority {S2, S3} failed to elect a leader\n";
        return 1;
    }
    maj_leader_id.store(maj_leader + 1);
    std::cout << "[step2] Majority elected S" << (maj_leader + 1)
              << " (term=" << srvs[maj_leader]->get_term() << ")\n" << std::flush;

    // Step 3: Commit 8 entries on {S2, S3} -> creates snapshot at idx=10 and compacts log.
    for (size_t i = 0; i < 8; ++i) {
        append_entry(srvs[maj_leader], "maj_" + std::to_string(i), true);
    }
    wait_until([&]() {
        auto s = sms[maj_leader]->last_snapshot();
        auto sf = sms[maj_follower]->last_snapshot();
        return s && sf && s->get_last_log_idx() >= 10 && sf->get_last_log_idx() >= 10;
    }, 5000);
    std::cout << "[step3] Majority committed & compacted: S" << (maj_leader + 1)
              << " next_slot=" << (srvs[maj_leader]->get_last_log_idx() + 1)
              << " snp=" << sms[maj_leader]->last_snapshot()->get_last_log_idx()
              << " | S1 next_slot=" << (srvs[0]->get_last_log_idx() + 1) << "\n" << std::flush;

    // Step 4: Heal S1; as soon as S1 receives chunk 0 (is_receiving_snapshot=true),
    // MultiChunkSm automatically isolates maj_leader (simulating mid-snapshot Leader failure).
    isolated_node_id.store(0);
    if (!wait_until([&]() { return s1_got_obj0.load(); }, 5000)) {
        std::cerr << "S1 did not receive snapshot chunk 0\n";
        return 1;
    }
    std::cout << "[step4] S1 received chunk 0 (is_receiving_snapshot="
              << srvs[0]->is_receiving_snapshot() << ", next_slot="
              << (srvs[0]->get_last_log_idx() + 1)
              << "); isolated S" << (maj_leader + 1) << " mid-snapshot!\n" << std::flush;

    // Step 5: Wait for {S1, maj_follower} to elect maj_follower over real TCP ->
    // maj_follower sends AppendEntries to S1 -> S1 replies RECEIVING_SNAPSHOT -> FATAL EXIT!
    if (!wait_until([&]() { return srvs[maj_follower]->is_leader(); }, 6000)) {
        std::cerr << "Failover to S" << (maj_follower + 1) << " failed\n";
        return 1;
    }
    std::cout << "[step5] New leader S" << (maj_follower + 1)
              << " elected (term=" << srvs[maj_follower]->get_term()
              << ", cur_nxt_idx=" << (srvs[maj_follower]->get_last_log_idx() + 1)
              << ", snp=" << sms[maj_follower]->last_snapshot()->get_last_log_idx()
              << ") over real TCP. Waiting for S" << (maj_follower + 1)
              << " -> S1 AppendEntries...\n" << std::flush;

    std::this_thread::sleep_for(std::chrono::milliseconds(3000));

    std::cout << "[SURVIVED] Leader S" << (maj_follower + 1) << " survived over real Asio TCP!\n";
    isolated_node_id.store(0);
    for (auto& t : writers) if (t.joinable()) t.join();
    for (int i = 0; i < 3; ++i) launchers[i].shutdown(2);
    return 0;
}
