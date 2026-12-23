#include "detloom/profiles.hpp"

#include <charconv>
#include <fstream>
#include <locale>
#include <sstream>

namespace detloom {

std::string FaultProfile::describe() const {
    std::ostringstream os;
    os.imbue(std::locale::classic());
    os << name
       << " net(drop=" << network.drop_rate
       << ",dup=" << network.dup_rate
       << ",reorder=" << network.reorder_rate
       << ",bw=" << network.bandwidth_bytes_per_sec
       << ") disk(torn=" << disk.torn_write_rate
       << ",bitrot=" << disk.bit_rot_rate
       << ",eio=" << disk.io_error_rate
       << ",enospc=" << disk.enospc_rate
       << ",crash_reorder=" << disk.crash_reorder_rate
       << ") chaos(n=" << chaos.num_events
       << ",oneway=" << chaos.oneway_partition_ratio << ")";
    return os.str();
}

FaultProfile FaultProfile::clean_lan() {
    FaultProfile p;
    p.name = "clean_lan";
    p.network.min_latency = Duration::microseconds(200);
    p.network.max_latency = Duration::milliseconds(2);
    p.network.drop_rate = 0.0;
    p.network.dup_rate = 0.0;
    p.network.reorder_rate = 0.0;

    p.disk.min_io_latency = Duration::microseconds(50);
    p.disk.max_io_latency = Duration::microseconds(500);
    p.disk.fsync_min_latency = Duration::microseconds(200);
    p.disk.fsync_max_latency = Duration::milliseconds(2);
    p.disk.torn_write_rate = 0.0;
    p.disk.bit_rot_rate = 0.0;

    p.chaos.num_events = 0;
    return p;
}

FaultProfile FaultProfile::wan_jitter() {
    FaultProfile p;
    p.name = "wan_jitter";
    p.network.min_latency = Duration::milliseconds(15);
    p.network.max_latency = Duration::milliseconds(45);
    p.network.drop_rate = 0.03;
    p.network.dup_rate = 0.01;
    p.network.reorder_rate = 0.05;
    p.network.reorder_max_extra = Duration::milliseconds(80);
    p.network.latency_dist = LatencyDistribution{
        Duration::milliseconds(15),
        Duration::milliseconds(45),
        0.02,
        Duration::milliseconds(100),
        Duration::milliseconds(300),
        2
    };

    p.chaos.num_events = 12;
    p.chaos.crash_weight = 0.15;
    p.chaos.partition_weight = 0.45;
    p.chaos.heal_weight = 0.25;
    p.chaos.clock_jump_weight = 0.15;
    return p;
}

FaultProfile FaultProfile::asymmetric_split_brain() {
    FaultProfile p;
    p.name = "asymmetric_split_brain";
    p.network.min_latency = Duration::milliseconds(3);
    p.network.max_latency = Duration::milliseconds(20);
    p.network.drop_rate = 0.02;
    p.network.reorder_rate = 0.03;

    p.chaos.num_events = 24;
    p.chaos.crash_weight = 0.10;
    p.chaos.partition_weight = 0.50;
    p.chaos.oneway_partition_ratio = 0.75;
    p.chaos.heal_weight = 0.20;
    p.chaos.clock_jump_weight = 0.20;
    p.chaos.max_clock_jump = Duration::milliseconds(500);
    return p;
}

FaultProfile FaultProfile::gc_pause_storm() {
    FaultProfile p;
    p.name = "gc_pause_storm";
    p.network.min_latency = Duration::milliseconds(2);
    p.network.max_latency = Duration::milliseconds(15);
    p.network.drop_rate = 0.01;

    p.chaos.num_events = 22;
    p.chaos.crash_weight = 0.10;
    p.chaos.partition_weight = 0.20;
    p.chaos.heal_weight = 0.15;
    p.chaos.clock_jump_weight = 0.10;
    p.chaos.pause_weight = 0.45;
    p.chaos.min_pause_duration = Duration::milliseconds(100);
    p.chaos.max_pause_duration = Duration::milliseconds(600);
    return p;
}

FaultProfile FaultProfile::slow_disk_tail() {
    FaultProfile p;
    p.name = "slow_disk_tail";
    p.disk.min_io_latency = Duration::microseconds(100);
    p.disk.max_io_latency = Duration::milliseconds(2);
    p.disk.io_latency_dist = LatencyDistribution{
        Duration::microseconds(100),
        Duration::milliseconds(2),
        0.02,
        Duration::milliseconds(20),
        Duration::milliseconds(120),
        2
    };
    p.disk.fsync_min_latency = Duration::milliseconds(1);
    p.disk.fsync_max_latency = Duration::milliseconds(5);
    p.disk.fsync_latency_dist = LatencyDistribution{
        Duration::milliseconds(1),
        Duration::milliseconds(5),
        0.03,
        Duration::milliseconds(40),
        Duration::milliseconds(250),
        2
    };
    p.disk.torn_write_rate = 0.35;
    p.disk.bit_rot_rate = 0.005;

    p.chaos.num_events = 16;
    p.chaos.crash_weight = 0.45;
    p.chaos.partition_weight = 0.20;
    p.chaos.heal_weight = 0.15;
    p.chaos.clock_jump_weight = 0.10;
    p.chaos.pause_weight = 0.10;
    return p;
}

FaultProfile FaultProfile::harsh_chaos() {
    FaultProfile p;
    p.name = "harsh_chaos";
    p.network.min_latency = Duration::milliseconds(2);
    p.network.max_latency = Duration::milliseconds(30);
    p.network.drop_rate = 0.06;
    p.network.dup_rate = 0.03;
    p.network.reorder_rate = 0.08;
    p.network.reorder_max_extra = Duration::milliseconds(100);
    p.network.latency_dist = LatencyDistribution{
        Duration::milliseconds(2),
        Duration::milliseconds(30),
        0.03,
        Duration::milliseconds(80),
        Duration::milliseconds(280),
        2
    };

    p.disk.torn_write_rate = 0.40;
    p.disk.bit_rot_rate = 0.005;
    p.disk.crash_reorder_rate = 0.15;
    p.disk.fsync_latency_dist = LatencyDistribution{
        Duration::milliseconds(1),
        Duration::milliseconds(6),
        0.02,
        Duration::milliseconds(40),
        Duration::milliseconds(200),
        2
    };

    p.chaos.num_events = 30;
    p.chaos.crash_weight = 0.25;
    p.chaos.partition_weight = 0.30;
    p.chaos.heal_weight = 0.15;
    p.chaos.clock_jump_weight = 0.15;
    p.chaos.pause_weight = 0.15;
    return p;
}

FaultProfile generate_swarm_profile(Rng& rng, std::string name) {
    FaultProfile p;
    p.name = std::move(name);

    const bool enable_drop = rng.chance(0.5);
    const bool enable_dup = rng.chance(0.5);
    const bool enable_reorder = rng.chance(0.5);
    const bool enable_tail_net = rng.chance(0.5);
    const bool enable_bw_cap = rng.chance(0.35);

    p.network.min_latency = Duration::microseconds(static_cast<int64_t>(rng.range_u64(200, 10'000)));
    p.network.max_latency = p.network.min_latency + Duration::milliseconds(static_cast<int64_t>(rng.range_u64(1, 35)));
    p.network.drop_rate = enable_drop ? (0.01 + 0.09 * rng.next_double()) : 0.0;
    p.network.dup_rate = enable_dup ? (0.01 + 0.05 * rng.next_double()) : 0.0;
    p.network.reorder_rate = enable_reorder ? (0.02 + 0.12 * rng.next_double()) : 0.0;
    p.network.reorder_max_extra = Duration::milliseconds(static_cast<int64_t>(rng.range_u64(10, 120)));
    if (enable_tail_net) {
        p.network.latency_dist = LatencyDistribution{
            p.network.min_latency,
            p.network.max_latency,
            0.01 + 0.04 * rng.next_double(),
            Duration::milliseconds(40),
            Duration::milliseconds(220),
            2
        };
    }
    if (enable_bw_cap) {
        p.network.bandwidth_bytes_per_sec = rng.range_u64(64 * 1024, 2 * 1024 * 1024);
    }

    const bool enable_torn = rng.chance(0.5);
    const bool enable_bitrot = rng.chance(0.25);
    const bool enable_eio = rng.chance(0.3);
    const bool enable_enospc = rng.chance(0.2);
    const bool enable_crash_reorder = rng.chance(0.4);
    const bool enable_tail_disk = rng.chance(0.5);

    p.disk.torn_write_rate = enable_torn ? (0.15 + 0.45 * rng.next_double()) : 0.0;
    p.disk.bit_rot_rate = enable_bitrot ? (0.001 + 0.009 * rng.next_double()) : 0.0;
    p.disk.io_error_rate = enable_eio ? (0.005 + 0.03 * rng.next_double()) : 0.0;
    p.disk.enospc_rate = enable_enospc ? (0.005 + 0.02 * rng.next_double()) : 0.0;
    p.disk.crash_reorder_rate = enable_crash_reorder ? (0.1 + 0.4 * rng.next_double()) : 0.0;
    if (enable_tail_disk) {
        p.disk.fsync_latency_dist = LatencyDistribution{
            Duration::milliseconds(1),
            Duration::milliseconds(6),
            0.02 + 0.04 * rng.next_double(),
            Duration::milliseconds(25),
            Duration::milliseconds(180),
            2
        };
    }

    const bool enable_crash = rng.chance(0.6);
    const bool enable_partition = rng.chance(0.65);
    const bool enable_clock = rng.chance(0.45);
    const bool enable_pause = rng.chance(0.5);

    p.chaos.num_events = static_cast<size_t>(rng.range_u64(4, 28));
    p.chaos.crash_weight = enable_crash ? (0.1 + 0.4 * rng.next_double()) : 0.0;
    p.chaos.partition_weight = enable_partition ? (0.15 + 0.45 * rng.next_double()) : 0.0;
    p.chaos.heal_weight = enable_partition ? (0.15 + 0.25 * rng.next_double()) : 0.0;
    p.chaos.oneway_partition_ratio = rng.chance(0.5) ? rng.next_double() : 0.0;
    p.chaos.clock_jump_weight = enable_clock ? (0.05 + 0.25 * rng.next_double()) : 0.0;
    p.chaos.pause_weight = enable_pause ? (0.1 + 0.35 * rng.next_double()) : 0.0;
    if (!enable_crash && !enable_partition && !enable_clock && !enable_pause) {
        p.chaos.num_events = 0;
    }
    return p;
}

void apply_profile(Sim& sim, const FaultProfile& profile) {
    sim.set_fault_config(profile.network);
    sim.set_disk_fault_config(profile.disk);
}

bool save_seed_corpus(const std::string& path, const std::vector<uint64_t>& seeds) {
    std::ofstream out(path, std::ios::trunc);
    if (!out) return false;
    out.imbue(std::locale::classic());
    out << "# DetLoom seed corpus\n";
    for (uint64_t s : seeds) {
        out << s << '\n';
    }
    return static_cast<bool>(out);
}

std::optional<std::vector<uint64_t>> try_load_seed_corpus(const std::string& path) {
    std::ifstream in(path);
    if (!in) return std::nullopt;
    std::vector<uint64_t> seeds;
    std::string line;
    while (std::getline(in, line)) {
        const size_t first = line.find_first_not_of(" \t\r\n");
        if (first == std::string::npos || line[first] == '#') continue;
        const size_t last = line.find_last_not_of(" \t\r\n");
        const char* begin = line.data() + first;
        const char* end = line.data() + last + 1;
        uint64_t s = 0;
        const auto [ptr, ec] = std::from_chars(begin, end, s, 10);
        if (ec == std::errc{} && ptr == end) {
            seeds.push_back(s);
        }
    }
    return seeds;
}

std::vector<uint64_t> load_seed_corpus(const std::string& path) {
    auto opt = try_load_seed_corpus(path);
    return opt.value_or(std::vector<uint64_t>{});
}

CampaignResult replay_seed_corpus(const std::vector<uint64_t>& seeds,
                                  Duration run_duration,
                                  const std::function<void(Sim&)>& scenario,
                                  size_t threads,
                                  bool verify_determinism,
                                  bool stop_on_first_failure) {
    return run_seed_list(seeds, run_duration, scenario, threads, verify_determinism, stop_on_first_failure);
}

} // namespace detloom
