#pragma once

// Lightweight deterministic failpoint / buggify registry (FoundationDB BUGGIFY and
// fail-rs fail_point style). Named fault points are embedded in error-handling, retry
// and recovery branches of the SUT adapter; the active Sim decides deterministically,
// seed-derived per-call whether each point fires.
//
// Determinism rules enforced here:
//   - Failpoint sampling draws from an independent Rng stream forked from the seed
//     (tag "failpoint"). It never consumes Sim::root_rng(), so existing traces and
//     fingerprints are unaffected when no failpoint is configured or triggered.
//   - Missing / disabled / capped / probability-0 points return false WITHOUT drawing
//     a sample, so they do not advance the independent stream.
//   - All state lives in the per-Sim registry; thread-local state is a per-thread stack
//     of shared_ptr binding states. There is no process-global mutable shared state.

#include "detloom/rng.hpp"

#include <atomic>
#include <cmath>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace detloom {

class Sim;

// Configuration for one named failpoint.
//   - enabled:        master switch; false => should_fire() is always false.
//   - probability:    chance of firing on each evaluation, clamped to [0, 1].
//                     NaN is treated as 0.0 (never fires).
//   - max_fires:      maximum number of times this point may fire. 0 means unlimited.
struct FailpointConfig {
    bool enabled = false;
    double probability = 1.0;
    uint64_t max_fires = 0;
};

// Runtime state of one registered failpoint: its (normalized) config plus the count of
// times it has fired in the current simulation.
struct FailpointState {
    FailpointConfig config;
    uint64_t fires = 0;
};

// Normalize a config: NaN -> 0.0, values outside [0, 1] are clamped to the nearest
// bound. Invalid inputs are never rejected with an exception; they are made safe.
inline FailpointConfig normalize_failpoint_config(FailpointConfig c) {
    if (std::isnan(c.probability)) {
        c.probability = 0.0;
    } else if (c.probability < 0.0) {
        c.probability = 0.0;
    } else if (c.probability > 1.0) {
        c.probability = 1.0;
    }
    return c;
}

// Per-Sim registry of named failpoints. Entries are only created for names explicitly
// configured via configure()/set(); erase() and clear() drop entries, so the map
// cannot grow unboundedly through unrelated call sites.
class FailpointRegistry {
public:
    // Register or re-arm a failpoint. Re-configuring an existing name resets its fire
    // count to zero (re-arm semantics).
    void configure(std::string_view name, FailpointConfig cfg) {
        const std::string key(name);
        auto [it, inserted] = entries_.emplace(key, FailpointState{});
        it->second.config = normalize_failpoint_config(cfg);
        if (!inserted) {
            it->second.fires = 0;
        }
    }

    // Alias for configure().
    void set(std::string_view name, FailpointConfig cfg) { configure(name, cfg); }

    // Remove a failpoint. Unknown names are a no-op.
    void erase(std::string_view name) {
        entries_.erase(std::string(name));
    }

    // Remove every failpoint.
    void clear() noexcept { entries_.clear(); }

    bool contains(std::string_view name) const {
        return entries_.find(std::string(name)) != entries_.end();
    }

    uint64_t fires(std::string_view name) const {
        auto it = entries_.find(std::string(name));
        return it == entries_.end() ? 0ULL : it->second.fires;
    }

    // Read-only view of all configured points and their counts (for assertions/demos).
    const std::map<std::string, FailpointState>& snapshot() const noexcept { return entries_; }

    // Evaluate a failpoint on the active Sim's independent RNG stream.
    // Returns true when the point fires; draws a sample only when the point is
    // enabled, below its fire cap, and probability is strictly between 0 and 1.
    // `mark` records a coverage milestone when the point fires.
    bool evaluate(std::string_view name, Rng& rng,
                  const std::function<void(std::string_view)>& mark) {
        auto it = entries_.find(std::string(name));
        if (it == entries_.end()) return false;

        FailpointState& st = it->second;
        if (!st.config.enabled) return false;
        if (st.config.max_fires > 0 && st.fires >= st.config.max_fires) return false;

        const double p = st.config.probability;
        if (p <= 0.0) return false;

        const bool fire = (p >= 1.0) || rng.chance(p);
        if (!fire) return false;

        ++st.fires;
        if (mark) {
            mark(std::string("failpoint:") + std::string(name));
        }
        return true;
    }

private:
    std::map<std::string, FailpointState> entries_;
};

namespace failpoint_detail {

// Coverage milestone callback installed by the active Sim. Kept as an opaque handle +
// free function pointer so this header never needs the complete Sim type.
using MarkReachedFn = void (*)(void* handle, std::string_view event);

// Shared binding state for one Sim. The raw pointers (registry/rng/sim_handle) belong
// to the Sim; the `alive` flag gates every use of them. The state object is heap-owned
// and held by shared_ptr, so it outlives the Sim even after the thread-local stack
// still holds a stale entry; reading `alive` after destruction therefore never
// dereferences freed memory.
struct BindingState {
    FailpointRegistry* registry = nullptr;
    Rng* rng = nullptr;
    void* sim_handle = nullptr;
    MarkReachedFn mark_reached = nullptr;
    // Serializes evaluations/queries on this binding and gates Sim-owned raw
    // pointers. A Sim destructor locks this mutex before clearing `alive`, so an
    // in-flight evaluation on a bound helper thread either completes before the
    // Sim is destroyed or observes `alive == false` without touching freed memory.
    mutable std::mutex mutex;
    std::atomic<bool> alive{true};
};

// Per-thread stack of bindings for Sim objects constructed on this thread. The back is
// the active binding; an empty stack means no Sim is bound on this thread. Entries are
// shared_ptr so a binding state survives the Sim it describes until the thread exits.
// Defined once in sim.cpp (external linkage): a non-trivial thread_local object cannot
// be an inline header definition, or its TLS init function clashes at link time.
extern thread_local std::vector<std::shared_ptr<BindingState>> g_tl_stack;

// Returns the active binding state for the current thread, or nullptr when the stack
// is empty. The returned shared_ptr keeps the state alive for the caller's use.
inline std::shared_ptr<BindingState> current_state() noexcept {
    if (g_tl_stack.empty()) return nullptr;
    return g_tl_stack.back();
}

} // namespace failpoint_detail

// RAII binding of the current OS thread to a live Sim's failpoint state.
//
// This is the explicit escape hatch for SUT-owned auxiliary OS threads (for
// example a background compaction worker) that evaluate DETLOOM_FAILPOINT
// outside the simulator's single-threaded scheduler. Construct the binding once
// at the top of the worker entry point and destroy it before the thread exits.
//
// Contract:
//   - The constructor pushes the Sim's BindingState onto the current thread's
//     thread-local stack; the destructor removes that same entry. Nested or
//     repeated bindings are allowed and unwind in LIFO order.
//   - The bound thread must not be the only thread responsible for keeping the
//     Sim alive; if the Sim is destroyed first, subsequent failpoint helpers on
//     this thread safely see the binding as inactive. The guard itself remains
//     safe to destroy afterwards.
//   - Multiple bound threads that evaluate the same Sim's failpoints are
//     memory-safe (evaluations are serialized per binding), but the order in
//     which they draw from the shared failpoint RNG depends on OS scheduling.
//     Determinism is only guaranteed when at most one bound thread evaluates
//     failpoints at a time (e.g. a single worker drained by the simulation
//     thread), or when evaluations are disabled / probability 0 / capped.
//   - Thread-local helpers remain bound until the guard is destroyed; do not
//     leak a guard past the lifetime of the thread. Destroy the guard on the same
//     thread that constructed it.
//   - Configure/clear failpoints on the Sim's own thread while bound workers are
//     quiescent. Direct registry reads such as sim.failpoints().snapshot()/fires()
//     and the reference accessors coverage_counts()/expected_sometimes() do not
//     take the binding lock; read them only after joined/drained bound workers.
class FailpointThreadBinding {
public:
    FailpointThreadBinding() noexcept = default;
    explicit FailpointThreadBinding(Sim& sim);
    ~FailpointThreadBinding();
    FailpointThreadBinding(const FailpointThreadBinding&) = delete;
    FailpointThreadBinding& operator=(const FailpointThreadBinding&) = delete;
    FailpointThreadBinding(FailpointThreadBinding&&) = delete;
    FailpointThreadBinding& operator=(FailpointThreadBinding&&) = delete;

    // True while this guard holds a binding (default-constructed guards are inactive).
    bool active() const noexcept { return static_cast<bool>(state_); }
    explicit operator bool() const noexcept { return active(); }

private:
    friend class Sim;
    explicit FailpointThreadBinding(std::shared_ptr<failpoint_detail::BindingState> state);
    std::shared_ptr<failpoint_detail::BindingState> state_;
};

// Free helpers callable from SUT code running on a simulation thread or on an
// auxiliary OS thread explicitly bound with FailpointThreadBinding.
//
// Lifecycle / threading contract:
//   - These helpers read/write only the current thread's binding and the active Sim's
//     own registry. They must be called from the simulation thread that owns the Sim,
//     or from an auxiliary thread that holds a FailpointThreadBinding for that Sim.
//   - A Sim should be constructed and destructed on the same thread. The recommended
//     contract is same-thread construction and destruction.
//   - Destructing a Sim on another thread is memory-safe but not recommended: the
//     destructor cannot remove the entry from the original thread's stack. That stack
//     keeps a shared_ptr to the (now inactive) binding state, so no dangling pointer
//     is dereferenced; helpers see `alive == false` and return false / 0. The stale
//     placeholder is reclaimed when the original thread exits.
//   - Nested Sim objects should be destructed in LIFO order. Non-LIFO deletion on the
//     same thread is safe: the destructor removes its own stack entry from wherever it
//     sits, leaving the other (live) Sim's entry as the active back.
//   - After a Sim has been destroyed, its failpoints must not be referenced; helpers
//     on an expired binding return false / 0 without touching freed memory.
//   - If the SUT spawns its own OS threads, those threads must route back to a
//     simulation thread (e.g. via Scheduler::schedule_host_now) or explicitly hold a
//     FailpointThreadBinding for the Sim before touching a failpoint; a thread without
//     a live bound Sim observes all failpoints as inactive.
namespace failpoint {

// Evaluate the named failpoint on the active Sim.
//   - No bound Sim, expired binding, unregistered name, disabled, capped, or
//     probability 0 => false.
//   - On a successful fire, the coverage milestone "failpoint:<name>" is recorded.
inline bool should_fire(std::string_view name) {
    const auto st = failpoint_detail::current_state();
    if (!st) return false;
    std::lock_guard<std::mutex> lock(st->mutex);
    if (!st->alive.load(std::memory_order_acquire)) return false;
    if (!st->registry || !st->rng || !st->mark_reached) return false;
    const bool fired = st->registry->evaluate(name, *st->rng, [st](std::string_view event) {
        st->mark_reached(st->sim_handle, event);
    });
    // Release the binding lock before touching non-binding state; the callback
    // above already ran while the lock was held so Sim destruction cannot race it.
    return fired;
}

// True iff the named failpoint has fired at least once in the active Sim so far.
// Read-only: never samples the RNG stream and never changes state.
inline bool triggered(std::string_view name) {
    const auto st = failpoint_detail::current_state();
    if (!st) return false;
    std::lock_guard<std::mutex> lock(st->mutex);
    if (!st->alive.load(std::memory_order_acquire) || !st->registry) return false;
    return st->registry->fires(name) > 0;
}

// Number of times the named failpoint has fired in the active Sim so far.
inline uint64_t fire_count(std::string_view name) {
    const auto st = failpoint_detail::current_state();
    if (!st) return 0;
    std::lock_guard<std::mutex> lock(st->mutex);
    if (!st->alive.load(std::memory_order_acquire) || !st->registry) return 0;
    return st->registry->fires(name);
}

} // namespace failpoint

} // namespace detloom

// C++ macro alias, usable from plain adapter code:
//   if (DETLOOM_FAILPOINT("txn.commit.disk_full")) { ...recover... }
#define DETLOOM_FAILPOINT(name) ::detloom::failpoint::should_fire(name)
