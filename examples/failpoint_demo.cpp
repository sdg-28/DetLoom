#include "detloom/sim.hpp"

#include <iostream>
#include <memory>

// ============================================================================
// Failpoint / Buggify demo: a small deterministic worker that exercises two named
// code-internal fault points:
//   - "txn.retry":            transient error; the operation is retried once.
//   - "txn.commit.disk_full": persistent-looking failure; one recovery branch run.
//
// The worker itself does not know DetLoom's internals beyond the failpoint helper;
// fault configuration lives in the harness. Re-running this binary with the same
// seed produces the same fire sequence and the same TraceHash.
// ============================================================================

int main() {
    using namespace detloom;
    using namespace detloom::literals;

    struct RunStats {
        uint64_t retries = 0;
        uint64_t recoveries = 0;
        uint64_t trace_hash = 0;
    };

    auto run_once = [](uint64_t seed) -> RunStats {
        Sim sim(seed, false);
        sim.expect_sometimes("failpoint:txn.commit.disk_full");
        sim.set_failpoint("txn.retry", FailpointConfig{true, 0.5, 0});
        sim.set_failpoint("txn.commit.disk_full", FailpointConfig{true, 1.0, 1});

        auto retries = std::make_shared<uint64_t>(0);
        auto recoveries = std::make_shared<uint64_t>(0);

        sim.register_host("worker", [retries, recoveries](HostContext& ctx) -> Task {
            for (int i = 0; i < 12; ++i) {
                if (failpoint::should_fire("txn.commit.disk_full")) {
                    // Recovery branch: the commit failed once; the worker replays it.
                    ++(*recoveries);
                    ctx.mark_reached("recovery_branch");
                } else if (failpoint::should_fire("txn.retry")) {
                    // Transient branch: one retry after a short virtual backoff.
                    ++(*retries);
                    co_await ctx.sleep(1_ms);
                }
                co_await ctx.sleep(2_ms);
            }
        });

        sim.run_for(200_ms);

        RunStats stats;
        stats.retries = *retries;
        stats.recoveries = *recoveries;
        stats.trace_hash = sim.trace().fingerprint();
        return stats;
    };

    const RunStats first = run_once(42);
    const RunStats second = run_once(42);

    std::cout << "=== DetLoom Failpoint Demo (seed=42) ===\n";
    std::cout << "  retry branch triggered: " << first.retries << "\n";
    std::cout << "  recovery branch triggered: " << first.recoveries << "\n";
    std::cout << "  run 1 TraceHash: 0x" << std::hex << first.trace_hash << "\n";
    std::cout << "  run 2 TraceHash: 0x" << std::hex << second.trace_hash << "\n";
    std::cout << std::dec;
    std::cout << "  deterministic replay: "
              << (first.trace_hash == second.trace_hash ? "MATCH" : "MISMATCH") << "\n";

    return first.trace_hash == second.trace_hash ? 0 : 1;
}
