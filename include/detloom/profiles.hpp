#pragma once

#include "detloom/chaos.hpp"
#include "detloom/disk.hpp"
#include "detloom/network.hpp"
#include "detloom/rng.hpp"
#include "detloom/sim.hpp"

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace detloom {

// Reusable fault-injection preset combining network, storage, and chaos parameters.
struct FaultProfile {
    std::string name;
    FaultConfig network;
    DiskFaultConfig disk;
    ChaosConfig chaos;

    std::string describe() const;

    static FaultProfile clean_lan();
    static FaultProfile wan_jitter();
    static FaultProfile asymmetric_split_brain();
    static FaultProfile gc_pause_storm();
    static FaultProfile slow_disk_tail();
    static FaultProfile harsh_chaos();
};

// Swarm Testing (Groce et al.): randomly enables/disables fault features per seed
// so extreme combinations are explored instead of diluted by a fixed average profile.
FaultProfile generate_swarm_profile(Rng& rng, std::string name = "swarm");

// Apply a FaultProfile's network and default disk configs to a Sim instance.
void apply_profile(Sim& sim, const FaultProfile& profile);

// Seed corpus persistence helpers for regression CI.
bool save_seed_corpus(const std::string& path, const std::vector<uint64_t>& seeds);
std::vector<uint64_t> load_seed_corpus(const std::string& path);
// Returns std::nullopt if the file cannot be opened or contains no valid seeds.
std::optional<std::vector<uint64_t>> try_load_seed_corpus(const std::string& path);

// Replays an explicit list of regression seeds deterministically (optionally multi-threaded).
CampaignResult replay_seed_corpus(const std::vector<uint64_t>& seeds,
                                  Duration run_duration,
                                  const std::function<void(Sim&)>& scenario,
                                  size_t threads = 1,
                                  bool verify_determinism = true,
                                  bool stop_on_first_failure = false);

} // namespace detloom
