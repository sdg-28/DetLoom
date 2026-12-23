#include "detloom/sim.hpp"
#include "demo_args.hpp"

#include <string_view>
#include <iomanip>
#include <iostream>
#include <map>
#include <memory>
#include <set>
#include <sstream>
#include <string>
#include <vector>

using namespace detloom;
using namespace detloom::literals;

namespace {

enum class Role { Follower, Candidate, Leader };

struct NodeState {
    Role role = Role::Follower;
    uint64_t current_term = 0;
    std::string voted_for;
    std::set<std::string> votes_received;
};

// Simple text wire format:
//   RV|<term>|<candidate>
//   VG|<term>|<voter>|<granted:0/1>
//   HB|<term>|<leader>
std::vector<std::string> split_pipe(const std::string& s) {
    std::vector<std::string> parts;
    std::stringstream ss(s);
    std::string item;
    while (std::getline(ss, item, '|')) {
        parts.push_back(item);
    }
    return parts;
}

void run_raft_scenario(Sim& sim, bool inject_split_brain_bug) {
    constexpr uint16_t kPort = 7000;
    const std::vector<std::string> peers = {"n0", "n1", "n2", "n3", "n4"};
    const size_t quorum = (peers.size() / 2) + 1;

    // Shared observable cluster state for the Election Safety invariant.
    // Note: in real Raft, durable state (current_term, voted_for) survives crashes.
    auto cluster = std::make_shared<std::map<std::string, NodeState>>();
    auto leaders_by_term = std::make_shared<std::map<uint64_t, std::set<std::string>>>();

    for (const auto& name : peers) {
        (*cluster)[name] = NodeState{};
    }

    FaultConfig net_cfg;
    net_cfg.min_latency = 3_ms;
    net_cfg.max_latency = 25_ms;
    net_cfg.drop_rate = 0.12;
    net_cfg.dup_rate = 0.08;
    net_cfg.reorder_rate = 0.15;
    net_cfg.reorder_max_extra = 35_ms;
    sim.set_fault_config(net_cfg);

    for (const auto& my_name : peers) {
        sim.register_host(my_name, [my_name, peers, quorum, cluster, leaders_by_term,
                                    inject_split_brain_bug](HostContext& ctx) -> Task {
            auto sock = ctx.bind_udp(kPort);
            auto& st = (*cluster)[my_name];
            // Volatile role resets on restart; durable term/voted_for persist on disk.
            st.role = Role::Follower;
            st.votes_received.clear();

            auto reset_election_deadline = [&]() {
                return ctx.sim_now() + ctx.rng().duration_range(120_ms, 260_ms);
            };
            TimePoint election_deadline = reset_election_deadline();
            TimePoint next_hb = ctx.sim_now();

            while (true) {
                Duration wait_dur = 15_ms;
                auto pkt = co_await sock->recv_from(sock, wait_dur);

                if (pkt.has_value()) {
                    auto f = split_pipe(pkt->payload);
                    if (f.size() >= 3) {
                        const std::string& type = f[0];
                        const uint64_t msg_term = std::stoull(f[1]);
                        const std::string& sender = f[2];

                        if (msg_term > st.current_term) {
                            st.current_term = msg_term;
                            st.role = Role::Follower;
                            st.voted_for.clear();
                            st.votes_received.clear();
                        }

                        if (type == "RV") {
                            bool grant = false;
                            if (msg_term == st.current_term) {
                                if (inject_split_brain_bug) {
                                    // BUG: forgets to check whether we already voted for someone else
                                    // in the same term! Under concurrent elections + partitions,
                                    // this allows two leaders to win quorum in the same term.
                                    grant = true;
                                } else {
                                    grant = st.voted_for.empty() || st.voted_for == sender;
                                }
                                if (grant) {
                                    st.voted_for = sender;
                                    election_deadline = reset_election_deadline();
                                }
                            }
                            sock->send_to(sender, kPort,
                                          "VG|" + std::to_string(st.current_term) + "|" +
                                              my_name + "|" + (grant ? "1" : "0"));
                        } else if (type == "VG" && f.size() >= 4) {
                            const bool granted = (f[3] == "1");
                            if (st.role == Role::Candidate && msg_term == st.current_term && granted) {
                                st.votes_received.insert(sender);
                                if (st.votes_received.size() >= quorum) {
                                    st.role = Role::Leader;
                                    (*leaders_by_term)[st.current_term].insert(my_name);
                                    ctx.mark_reached("leader_elected");
                                    ctx.log("elected_leader term=" + std::to_string(st.current_term));
                                    next_hb = ctx.sim_now();
                                }
                            }
                        } else if (type == "HB") {
                            if (msg_term >= st.current_term) {
                                st.role = Role::Follower;
                                election_deadline = reset_election_deadline();
                            }
                        }
                    }
                }

                const TimePoint now = ctx.sim_now();
                if (st.role == Role::Leader) {
                    if (now >= next_hb) {
                        for (const auto& p : peers) {
                            if (p != my_name) {
                                sock->send_to(p, kPort,
                                              "HB|" + std::to_string(st.current_term) + "|" + my_name);
                            }
                        }
                        next_hb = now + 45_ms;
                    }
                } else if (now >= election_deadline) {
                    // Start a new election.
                    ++st.current_term;
                    st.role = Role::Candidate;
                    st.voted_for = my_name;
                    st.votes_received.clear();
                    st.votes_received.insert(my_name);
                    election_deadline = reset_election_deadline();
                    ctx.log("start_election term=" + std::to_string(st.current_term));

                    for (const auto& p : peers) {
                        if (p != my_name) {
                            sock->send_to(p, kPort,
                                          "RV|" + std::to_string(st.current_term) + "|" + my_name);
                        }
                    }
                }
            }
        });
    }

    // Deterministic Chaos Monkey: injects asymmetric partitions and node crash/restarts.
    auto chaos_rng = std::make_shared<Rng>(sim.rng().fork("chaos"));
    for (int step = 1; step <= 12; ++step) {
        sim.schedule_after(Duration::milliseconds(step * 400), [&sim, peers, chaos_rng]() {
            const uint64_t action = chaos_rng->range_u64(0, 3);
            const size_t i = static_cast<size_t>(chaos_rng->range_u64(0, peers.size() - 1));
            const size_t j = static_cast<size_t>(chaos_rng->range_u64(0, peers.size() - 1));
            if (action == 0 && i != j) {
                sim.partition_oneway(peers[i], peers[j]);
            } else if (action == 1 && i != j) {
                sim.partition(peers[i], peers[j]);
            } else if (action == 2) {
                sim.heal_all();
            } else {
                sim.crash(peers[i]);
                sim.schedule_after(150_ms, [&sim, node = peers[i]]() { sim.restart(node); });
            }
        });
    }

    sim.expect_sometimes("leader_elected");

    // Raft Election Safety Invariant: at most ONE leader may ever be elected in a given term.
    sim.add_invariant("raft_election_safety", [leaders_by_term](const Sim&) -> std::optional<std::string> {
        for (const auto& [term, leaders] : *leaders_by_term) {
            if (leaders.size() > 1) {
                std::ostringstream oss;
                oss << "SPLIT BRAIN in term " << term << ": leaders={";
                bool first = true;
                for (const auto& l : leaders) {
                    if (!first) oss << ", ";
                    oss << l;
                    first = false;
                }
                oss << "}";
                return oss.str();
            }
        }
        return std::nullopt;
    });
}

} // namespace

int main(int argc, char** argv) {
    bool inject_bug = false;
    uint64_t base_seed = 1;
    uint64_t num_seeds = 100;
    size_t threads = 1;

    auto usage = [] {
        std::cerr << "Usage: raft_election_demo [--inject-bug] [--seeds N>0] [--seed N] [--threads N]\n";
        return 2;
    };
    for (int i = 1; i < argc; ++i) {
        std::string_view arg(argv[i]);
        if (arg == "--inject-bug") {
            inject_bug = true;
        } else if (arg == "--seeds" && i + 1 < argc) {
            if (!demo::parse_unsigned(argv[++i], num_seeds) || num_seeds == 0 ||
                num_seeds > std::vector<uint64_t>{}.max_size()) return usage();
        } else if (arg == "--seed" && i + 1 < argc) {
            if (!demo::parse_unsigned(argv[++i], base_seed)) return usage();
            num_seeds = 1;
        } else if (arg == "--threads" && i + 1 < argc) {
            if (!demo::parse_unsigned(argv[++i], threads)) return usage();
        } else {
            return usage();
        }
    }

    CampaignConfig cfg;
    cfg.base_seed = base_seed;
    cfg.num_seeds = num_seeds;
    cfg.run_duration = 5_s;
    cfg.verify_determinism = true;
    cfg.stop_on_first_failure = true;
    cfg.threads = threads;

    std::cout << "DetLoom Raft Election DST Campaign | mode="
              << (inject_bug ? "BUG_INJECTED" : "CLEAN")
              << " | base_seed=" << cfg.base_seed
              << " | num_seeds=" << cfg.num_seeds
              << " | threads=" << cfg.threads << "\n";

    auto result = run_campaign(cfg, [inject_bug](Sim& sim) {
        run_raft_scenario(sim, inject_bug);
    });

    std::cout << "Seeds run: " << result.seeds_run
              << " | Passed: " << result.seeds_passed
              << " | Determinism verified: " << (result.determinism_ok ? "YES" : "NO")
              << " (" << result.determinism_checked_seeds << " seeds checked)"
              << " | Coverage met: " << (result.all_coverage_met() ? "YES" : "NO") << "\n";

    if (!result.failures.empty()) {
        const auto& f = result.failures.front();
        std::cout << "\n[BUG CAUGHT!]\n"
                  << "  Seed:        " << f.seed << "\n"
                  << "  VirtualTime: " << std::fixed << std::setprecision(2)
                  << Duration{f.failed_at.ns}.to_ms() << " ms\n"
                  << "  Violation:   " << f.reason << "\n"
                  << "  TraceHash:   0x" << std::hex << f.trace_fingerprint << std::dec << "\n"
                  << "  ReplayOK:    " << (f.determinism_verified ? "YES (bit-exact)" : "NO") << "\n"
                  << "  Repro Cmd:   raft_election_demo --inject-bug --seed " << f.seed << "\n";
        return inject_bug && result.determinism_ok ? 0 : 1;
    }

    if (inject_bug) {
        std::cout << "No bug triggered in " << cfg.num_seeds << " seeds (try increasing --seeds).\n";
        return 1;
    }

    if (!result.all_passed()) return 1;
    if (!result.all_coverage_met()) {
        std::cout << "UNMET COVERAGE ASSERTIONS:";
        for (const auto& name : result.unmet_sometimes) {
            std::cout << " " << name;
        }
        std::cout << "\n";
        return 1;
    }

    std::cout << "ALL " << result.seeds_passed << " SEEDS PASSED ELECTION SAFETY.\n";
    return 0;
}
