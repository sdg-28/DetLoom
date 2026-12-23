#pragma once

#include "detloom/time.hpp"

#include <cstdint>
#include <string>
#include <vector>

namespace detloom {

enum class KvOpKind : uint8_t {
    Put,
    Get,
    Cas
};

enum class LinearizabilityStatus : uint8_t {
    Linearizable,
    Violated,
    Unknown
};

struct HistoryOp {
    uint64_t id = 0;
    KvOpKind kind = KvOpKind::Get;
    std::string key;
    std::string input;    // value for Put; expected value for Cas
    std::string new_val;  // new value for Cas
    std::string output;   // observed value for Get ("" if absent); "OK"/"FAIL" for Cas
    TimePoint invoked_at = TimePoint::epoch();
    TimePoint completed_at = TimePoint::epoch();
    bool completed = true; // Keep the original aggregate initializer order.
    // Zero denotes an unknown within-tick position for imported histories.
    uint64_t invoke_seq = 0;
    uint64_t complete_seq = 0;
};

struct LinearizabilityResult {
    LinearizabilityStatus status = LinearizabilityStatus::Linearizable;
    bool linearizable = true;
    std::string failing_key;
    std::string reason;
    size_t ops_checked = 0;
    bool hit_search_limit = false;
};

// Per-key Wing & Gong / Porcupine-style linearizability checker for KV histories.
// Preserves both virtual timestamp and exact monotonic (time_ns, seq) order within the same tick.
class LinearizabilityChecker {
public:
    uint64_t begin_op(KvOpKind kind, std::string key, std::string input,
                      TimePoint invoked_at, std::string new_val = {});
    void finish_op(uint64_t op_id, std::string output, TimePoint completed_at);
    void record(HistoryOp op);

    const std::vector<HistoryOp>& history() const noexcept { return ops_; }
    size_t size() const noexcept { return ops_.size(); }
    void clear() { ops_.clear(); next_id_ = 1; next_seq_ = 1; }

    LinearizabilityResult check(const std::string& initial_value = {},
                                size_t max_nodes = 200'000) const;

private:
    uint64_t next_id_ = 1;
    uint64_t next_seq_ = 1;
    std::vector<HistoryOp> ops_;
};

} // namespace detloom
