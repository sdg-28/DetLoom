#pragma once

#include <deque>

#include "detloom/chaos.hpp"
#include "detloom/disk.hpp"
#include "detloom/failpoint.hpp"
#include "detloom/network.hpp"
#include "detloom/rng.hpp"
#include "detloom/scheduler.hpp"
#include "detloom/task.hpp"
#include "detloom/tcp.hpp"
#include "detloom/time.hpp"
#include "detloom/trace.hpp"

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace detloom {

class Sim;

// Per-host execution context passed to every simulated host coroutine.
// Serves as the clean I/O seam: clock, RNG, UDP, TCP, VirtualDisk, sleep, yield, and task spawning.
class HostContext {
public:
    struct SleepAwaiter {
        Scheduler* scheduler = nullptr;
        std::string host_name;
        std::weak_ptr<bool> host_alive;
        Duration delay = Duration::zero();
        RaceContext race_ctx;

        void set_cancel_hook(CancelHookSlot slot) { race_ctx.cancel_slot = std::move(slot); }
        void set_race_context(RaceContext ctx) { race_ctx = std::move(ctx); }

        bool await_ready() const noexcept { return false; }
        void await_suspend(std::coroutine_handle<> h) const;
        void await_resume() const noexcept {}
    };

    HostContext(Sim& sim, std::string name, Rng rng, std::shared_ptr<bool> alive,
                ClockModel* clock_model, VirtualDisk* disk)
        : sim_(sim),
          name_(std::move(name)),
          rng_(rng),
          alive_(std::move(alive)),
          clock_model_(clock_model),
          disk_(disk) {}

    HostContext(const HostContext&) = delete;
    HostContext& operator=(const HostContext&) = delete;
    HostContext(HostContext&&) = delete;
    HostContext& operator=(HostContext&&) = delete;

    const std::string& name() const noexcept { return name_; }
    bool is_alive() const noexcept { return alive_ && *alive_; }
    std::weak_ptr<bool> alive_flag() const noexcept { return alive_; }
    Scheduler* scheduler() noexcept;

    // Host's local virtual clock (reflects drift and injected clock jumps).
    TimePoint now() const noexcept;
    // True global simulation time (useful for test assertions / logging).
    TimePoint sim_now() const noexcept;

    // Isolated per-host deterministic PRNG.
    Rng& rng() noexcept { return rng_; }

    // Coroutine sleep (advances only virtual time, zero wall-clock wait).
    SleepAwaiter sleep(Duration d);
    SleepAwaiter yield();

    // Bind a simulated UDP socket on this host.
    std::shared_ptr<UdpSocket> bind_udp(uint16_t port);

    // Bind a simulated TCP listener or open a simulated TCP stream on this host.
    std::shared_ptr<TcpListener> bind_tcp(uint16_t port);
    TcpStack::ConnectAwaiter connect_tcp(const std::string& dst_host, uint16_t dst_port,
                                         std::optional<Duration> timeout = std::nullopt);

    // Persistent crash-consistent virtual disk belonging to this host (survives crash/restart).
    HostDisk disk() const noexcept { return HostDisk{disk_, alive_}; }

    // Spawn an additional background coroutine owned by this host (auto-cancelled on crash).
    void spawn(Task task);

    // Emit a structured note into the simulation trace log.
    void log(std::string detail);

    // Record that a coverage/sometimes milestone was reached by this host.
    void mark_reached(std::string_view event_name);

private:
    Sim& sim_;
    std::string name_;
    Rng rng_;
    std::shared_ptr<bool> alive_;
    ClockModel* clock_model_ = nullptr;
    VirtualDisk* disk_ = nullptr;
};

using HostFactory = std::function<Task(HostContext&)>;

// Single-threaded deterministic simulator coordinating virtual time, UDP & TCP networks,
// crash-consistent virtual disks, host lifecycles, clock skew/jumps, and structured tracing.
class Sim {
public:
    explicit Sim(uint64_t seed = 1, bool record_trace_events = true);
    ~Sim();
    Sim(const Sim&) = delete;
    Sim& operator=(const Sim&) = delete;
    Sim(Sim&&) = delete;
    Sim& operator=(Sim&&) = delete;

    uint64_t seed() const noexcept { return seed_; }
    TimePoint now() const noexcept { return scheduler_.now(); }
    Rng& rng() noexcept { return root_rng_; }
    Network& network() noexcept { return network_; }
    const Network& network() const noexcept { return network_; }
    TcpStack& tcp() noexcept { return tcp_; }
    const TcpStack& tcp() const noexcept { return tcp_; }
    Scheduler& scheduler() noexcept { return scheduler_; }
    TraceLog& trace() noexcept { return trace_; }
    const TraceLog& trace() const noexcept { return trace_; }

    // Register a host with a coroutine factory. Starts immediately at current simulation time.
    void register_host(const std::string& name, HostFactory factory,
                       ClockModel initial_clock = {});

    // Access a host's persistent VirtualDisk (for fault config or invariant checks).
    VirtualDisk* host_disk(const std::string& name);
    const VirtualDisk* host_disk(const std::string& name) const;
    void set_disk_fault_config(const DiskFaultConfig& cfg);
    void set_host_disk_fault_config(const std::string& name, const DiskFaultConfig& cfg);

    // Fault injection: crash a host (destroys volatile tasks, closes UDP/TCP, rolls back dirty disk)
    // and restart it (re-runs factory with persistent durable disk intact).
    void crash(const std::string& name);
    void restart(const std::string& name);
    bool is_alive(const std::string& name) const;
    std::vector<std::string> host_names() const;

    // Gray-failure injection: freeze a host's coroutines (GC pause / SIGSTOP) without
    // losing volatile memory or sending TCP RST, then resume all deferred wakeups in FIFO order.
    void pause_host(const std::string& name);
    void pause_host(const std::string& name, Duration duration);
    void resume_host(const std::string& name);
    bool is_paused(const std::string& name) const;

    // Fault injection: step a host's local clock forward or backward, or change drift rate.
    void jump_clock(const std::string& name, Duration delta);
    void set_clock_drift(const std::string& name, int64_t drift_ppm);
    TimePoint host_now(const std::string& name) const;

    // Convenience wrappers for network & TCP fault configs.
    void set_fault_config(const FaultConfig& cfg) { network_.set_fault_config(cfg); }
    void set_tcp_config(const TcpConfig& cfg) { tcp_.set_config(cfg); }
    void partition(const std::string& a, const std::string& b) { network_.partition(a, b); }
    void partition_oneway(const std::string& from, const std::string& to) {
        network_.partition_oneway(from, to);
    }
    void heal(const std::string& a, const std::string& b) { network_.heal(a, b); }
    void heal_all() { network_.heal_all(); }

    // Named code-internal failpoints (BUGGIFY / fail-point style). The registry holds
    // per-Sim state; sampling uses an independent seed-derived RNG stream that never
    // touches root_rng().
    FailpointRegistry& failpoints() noexcept { return failpoints_; }
    void set_failpoint(std::string_view name, FailpointConfig cfg) {
        std::lock_guard<std::mutex> lock(failpoint_binding_->mutex);
        failpoints_.configure(name, cfg);
    }
    void clear_failpoints() {
        std::lock_guard<std::mutex> lock(failpoint_binding_->mutex);
        failpoints_.clear();
    }

    // Bind the calling OS thread to this Sim's failpoint state for the duration of
    // the returned RAII guard. Intended for SUT-owned auxiliary threads (e.g. a
    // background compaction worker); see FailpointThreadBinding for the contract.
    FailpointThreadBinding bind_failpoints_to_current_thread();

    // Schedule an external chaos/control action at a specific virtual time offset.
    void schedule_after(Duration delay, std::function<void()> fn) {
        scheduler_.schedule_after(delay, std::move(fn));
    }

    // Execution termination reason.
    enum class RunStatus : uint8_t {
        Completed,
        Idle,
        InvariantViolation,
        EventBudgetExceeded,
        Inconclusive
    };

    // Execution control.
    // run_for / run_until can be called repeatedly to advance in stages.
    RunStatus run_for(Duration duration);
    RunStatus run_and_finalize(Duration duration);
    RunStatus run_until(TimePoint target_time);
    RunStatus run_until_idle(uint64_t max_events = 1'000'000);
    bool step();

    // Register an invariant checked after every simulation step AND at the end of run_until/run_for.
    // Return std::nullopt if healthy, or an error string describing the violation.
    using InvariantFn = std::function<std::optional<std::string>(const Sim&)>;
    void add_invariant(std::string name, InvariantFn fn);

    // Register a final invariant checked at the end of a campaign/shrink run or via check_final_invariants().
    using FinalInvariantFn = std::function<std::optional<std::string>(Sim&)>;
    void add_final_invariant(std::string name, FinalInvariantFn fn);
    void check_final_invariants();

    // A search budget or missing workload can prevent a verdict without
    // producing a counterexample. Violations always take precedence.
    void mark_inconclusive(std::string reason);
    const std::optional<std::string>& inconclusive_reason() const noexcept { return inconclusive_; }

    const std::optional<std::string>& violation() const noexcept { return violation_; }

    // Antithesis-style coverage-guided assertions: mark reached milestones and declare
    // events that should be exercised at least once across a simulation or campaign.
    void mark_reached(std::string_view event_name);
    void expect_sometimes(std::string event_name);
    const std::map<std::string, uint64_t>& coverage_counts() const noexcept { return coverage_counts_; }
    const std::set<std::string>& expected_sometimes() const noexcept { return expected_sometimes_; }
    std::vector<std::string> unmet_sometimes() const;

private:
    friend class HostContext;
    friend class FailpointThreadBinding;

    struct HostEntry {
        std::string name;
        HostFactory factory;
        ClockModel clock;
        uint64_t incarnation = 0;
        uint64_t pause_gen = 0;
        std::optional<TimePoint> pause_until;
        std::shared_ptr<bool> alive;
        std::unique_ptr<VirtualDisk> disk;
        std::unique_ptr<HostContext> ctx;
        std::vector<Task> tasks;
    };

    void spawn_host_task(const std::string& name, Task task);
    void start_host_locked(HostEntry& host, bool is_restart);
    void flush_garbage();
    void check_invariants();

    uint64_t seed_ = 1;
    Rng root_rng_;
    Rng net_rng_;
    Rng tcp_rng_;
    Rng failpoint_rng_;
    FailpointRegistry failpoints_;
    Scheduler scheduler_;
    TraceLog trace_;
    Network network_;
    TcpStack tcp_;
    DiskFaultConfig default_disk_cfg_;
    std::map<std::string, HostEntry> hosts_;
    uint64_t gc_tick_ = 0;
    std::vector<Task> garbage_tasks_;
    std::vector<std::unique_ptr<HostContext>> garbage_contexts_;
    std::vector<std::pair<std::string, InvariantFn>> invariants_;
    std::deque<std::pair<std::string, FinalInvariantFn>> final_invariants_;
    std::optional<std::string> violation_;
    std::optional<std::string> inconclusive_;
    std::map<std::string, uint64_t> coverage_counts_;
    std::set<std::string> expected_sometimes_;
    mutable std::mutex coverage_mutex_;
    std::shared_ptr<failpoint_detail::BindingState> failpoint_binding_;

    static void failpoint_mark_reached(void* handle, std::string_view event);
};

// Multi-seed deterministic fuzzing campaign runner with built-in determinism self-check.
struct CampaignConfig {
    uint64_t base_seed = 1;
    uint64_t num_seeds = 100;
    Duration run_duration = Duration::seconds(30);
    bool verify_determinism = true; // Re-run the first seed and any failing seed to verify bit-exact trace hash
    bool stop_on_first_failure = true;
    // 1 = single-threaded, 0 = auto-detect hardware_concurrency, >1 = N worker threads.
    // Note: when threads != 1, `scenario(sim)` must be thread-safe (no unsynchronized shared mutable captures).
    size_t threads = 1;
};

enum class DeterminismStatus : uint8_t {
    NotChecked,
    Matched,
    Mismatch
};

struct CampaignFailure {
    uint64_t seed = 0;
    TimePoint failed_at = TimePoint::epoch();
    std::string reason;
    uint64_t trace_fingerprint = 0;
    bool determinism_verified = false;
    DeterminismStatus determinism_status = DeterminismStatus::NotChecked;
};

struct CampaignResult {
    uint64_t seeds_run = 0;
    uint64_t seeds_passed = 0;
    bool determinism_ok = true;
    DeterminismStatus determinism_status = DeterminismStatus::NotChecked;
    uint64_t determinism_checked_seeds = 0;
    std::vector<CampaignFailure> failures;
    std::map<std::string, uint64_t> coverage_counts;
    std::map<std::string, uint64_t> coverage_seeds;
    std::vector<std::string> unmet_sometimes;

    std::vector<std::pair<uint64_t, std::string>> inconclusive_seeds;

    bool all_passed() const noexcept {
        return seeds_run > 0 && failures.empty() && inconclusive_seeds.empty() && determinism_ok;
    }
    bool all_coverage_met() const noexcept { return unmet_sometimes.empty(); }
};

// Shared deterministic seed runner used by both run_campaign() and replay_seed_corpus().
CampaignResult run_seed_list(const std::vector<uint64_t>& seeds,
                             Duration run_duration,
                             const std::function<void(Sim&)>& scenario,
                             size_t threads = 1,
                             bool verify_determinism = true,
                             bool stop_on_first_failure = false);

// Runs `scenario(sim)` across `cfg.num_seeds` deterministic seeds.
CampaignResult run_campaign(const CampaignConfig& cfg,
                            const std::function<void(Sim&)>& scenario);

} // namespace detloom
