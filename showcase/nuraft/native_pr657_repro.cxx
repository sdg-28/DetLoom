// Standalone, zero-DetLoom native eBay/NuRaft reproducer for two fatal Leader exits
// on unmodified eBay/NuRaft master (063bb93e5d56200e75209c7651de39e44bfc2694):
//
//   1. `n8`  -> N8_peer_last_log_idx_too_large (src/handle_append_entries.cxx:498)
//               Introduced by PR #657 (18aa1fb2): RECEIVING_SNAPSHOT sets
//               p->set_next_log_idx(resp.get_next_idx()) with no upper-bound clamp.
//   2. `n16` -> N16_snapshot_for_peer_not_found (src/handle_snapshot_sync.cxx:121)
//               Companion fatal exit even when resp.get_next_idx() <= leader cur_nxt_idx,
//               whenever follower's uncommitted tail > leader's last_snapshot_idx.
//
// Uses ONLY eBay/NuRaft's own FakeNetwork, inmem_log_store, TestSm, and TestMgr
// (ordered transport, zero UDP reordering, zero DetLoom headers or adapters).
//
// See docs/CASE_STUDY_NURAFT.md for copy-paste build & run commands.

#include "debugging_options.hxx"
#include "fake_network.hxx"
#include "raft_package_fake.hxx"

#include "raft_params.hxx"
#include "test_common.h"

#include <iostream>
#include <string>
#include <vector>

using namespace nuraft;
using namespace raft_functional_common;

static void append_async(RaftPkg& leader, const std::string& payload) {
    ptr<buffer> msg = buffer::alloc(payload.size() + 1);
    msg->put(payload);
    msg->pos(0);
    std::vector<ptr<buffer>> batch = {msg};
    leader.raftServer->append_entries(batch);
}

static int run_case(const std::string& which) {
    reset_log_files();
    ptr<FakeNetworkBase> f_base = cs_new<FakeNetworkBase>();

    RaftPkg s1(f_base, 1, "S1");
    RaftPkg s2(f_base, 2, "S2");
    RaftPkg s3(f_base, 3, "S3");
    std::vector<RaftPkg*> pkgs = {&s1, &s2, &s3};

    raft_params params;
    params.with_election_timeout_lower(0);
    params.with_election_timeout_upper(10000);
    params.with_hb_interval(5000);
    params.with_client_req_timeout(1000000);
    params.with_reserved_log_items(0);
    params.with_snapshot_enabled(5);
    params.with_log_sync_stopping_gap(1);
    params.return_method_ = raft_params::async_handler;
    params.use_bg_thread_for_urgent_commit_ = false;

    CHK_Z(launch_servers(pkgs, &params));
    CHK_Z(make_group(pkgs));

    // Step 1: Isolate S1 (still thinks it is Leader in term 1) and append uncommitted entries.
    s1.fNet->goesOffline();
    const size_t s1_uncommitted = (which == "n8") ? 12 : 8;
    for (size_t i = 0; i < s1_uncommitted; ++i) {
        append_async(s1, "s1_uncommitted_" + std::to_string(i));
    }
    s1.fNet->makeReqFailAll("S2");
    s1.fNet->makeReqFailAll("S3");
    std::cout << "[step1] S1 isolated uncommitted tail: next_slot="
              << (s1.raftServer->get_last_log_idx() + 1) << "\n";

    // Step 2: Elect S2 in term 2 among {S2, S3}.
    s3.fTimer->invoke(timer_task_type::election_timer);
    s3.fNet->execReqResp();
    s2.fTimer->invoke(timer_task_type::election_timer);
    s2.fNet->execReqResp(); // pre-vote
    s2.fNet->execReqResp(); // vote
    s2.fNet->execReqResp(); // initial append
    CHK_TRUE(s2.raftServer->is_leader());

    // Step 3: Commit 8 entries on {S2, S3} -> multi-object snapshot at idx=10, next_slot=13.
    // New leader S3 in term 3 will have cur_nxt_idx=14, last_snapshot_idx=10:
    //   - n8:  S1 has next_slot=16 > cur_nxt_idx=14 -> N8_peer_last_log_idx_too_large
    //   - n16: S1 has next_slot=12 <= cur_nxt_idx=14, last_log_idx=11 > snp=10 -> N16
    for (size_t i = 0; i < 8; ++i) {
        append_async(s2, "maj_" + std::to_string(i));
        s2.fNet->execReqResp("S3");
        s2.fNet->execReqResp("S3");
        s2.fNet->makeReqFail("S1");
        CHK_Z(wait_for_sm_exec({&s2, &s3}, COMMIT_TIMEOUT_SEC));
    }

    auto s2_snp = s2.getTestSm()->last_snapshot();
    auto s3_snp = s3.getTestSm()->last_snapshot();
    std::cout << "[step3] Majority state: S2 next_slot=" << (s2.raftServer->get_last_log_idx() + 1)
              << " snp=" << (s2_snp ? s2_snp->get_last_log_idx() : 0)
              << " | S3 next_slot=" << (s3.raftServer->get_last_log_idx() + 1)
              << " snp=" << (s3_snp ? s3_snp->get_last_log_idx() : 0)
              << " | S1 next_slot=" << (s1.raftServer->get_last_log_idx() + 1) << "\n";

    // Step 4: Heal S1; S2 starts snapshot transfer so S1 sets persistent
    // state_->is_receiving_snapshot() = true while retaining its uncommitted tail.
    s1.fNet->goesOnline();
    for (int iter = 0; iter < 30 && !s1.raftServer->is_receiving_snapshot(); ++iter) {
        s2.fTimer->invoke(timer_task_type::heartbeat_timer);
        s2.fNet->execReqResp("S1");
    }
    std::cout << "[step4] S1 is_receiving_snapshot=" << s1.raftServer->is_receiving_snapshot()
              << " S1 next_slot=" << (s1.raftServer->get_last_log_idx() + 1) << "\n";
    CHK_TRUE(s1.raftServer->is_receiving_snapshot());

    // Step 5: Mid-snapshot leadership failover to S3 (term 3, ordered FakeNetwork).
    s2.raftServer->yield_leadership(true, 3);
    s2.fNet->execReqResp("S3");
    s3.fTimer->invoke(timer_task_type::election_timer);
    s3.fNet->execReqResp("S2");
    s3.fNet->makeReqFail("S1");
    s3.fNet->execReqResp("S2");
    s3.fNet->makeReqFail("S1");
    s3.fNet->execReqResp("S2");
    s3.fNet->makeReqFail("S1");
    CHK_TRUE(s3.raftServer->is_leader());

    std::cout << "[step5] New leader S3 elected (term=" << s3.raftServer->get_term()
              << ", cur_nxt_idx=" << (s3.raftServer->get_last_log_idx() + 1)
              << ", snp_idx=" << (s3.getTestSm()->last_snapshot()
                                      ? s3.getTestSm()->last_snapshot()->get_last_log_idx()
                                      : 0)
              << "). Sending normal AppendEntries to S1 (receiving_snapshot=true, next_slot="
              << (s1.raftServer->get_last_log_idx() + 1) << ")...\n"
              << std::flush;

    // Step 6: Wait past default 50ms peer reconnect backoff, then let S3 talk to S1.
    // S1 declines with (next_idx=S1.next_slot, extra_order=RECEIVING_SNAPSHOT) -> S3 aborts.
    TestSuite::sleep_ms(60);
    for (int i = 0; i < 4; ++i) {
        s3.fTimer->invoke(timer_task_type::heartbeat_timer);
        s3.fNet->execReqResp("S1");
    }

    std::cout << "[SURVIVED] Leader S3 did not crash!\n";
    s1.raftServer->shutdown();
    s2.raftServer->shutdown();
    s3.raftServer->shutdown();
    f_base->destroy();
    return 0;
}

int main(int argc, char** argv) {
    const std::string which = (argc > 1) ? argv[1] : "n8";
    if (which != "n8" && which != "n16") {
        std::cerr << "Usage: " << argv[0] << " [n8|n16]\n";
        return 2;
    }
    return run_case(which);
}
