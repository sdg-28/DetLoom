#include "detloom/linearizability.hpp"

#include <algorithm>
#include <cstdint>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace detloom {

uint64_t LinearizabilityChecker::begin_op(KvOpKind kind, std::string key, std::string input,
                                          TimePoint invoked_at, std::string new_val) {
    const uint64_t id = next_id_++;
    HistoryOp op;
    op.id = id;
    op.kind = kind;
    op.key = std::move(key);
    op.input = std::move(input);
    op.new_val = std::move(new_val);
    op.invoked_at = invoked_at;
    op.invoke_seq = next_seq_++;
    op.completed = false;
    ops_.push_back(std::move(op));
    return id;
}

void LinearizabilityChecker::finish_op(uint64_t op_id, std::string output, TimePoint completed_at) {
    for (auto it = ops_.rbegin(); it != ops_.rend(); ++it) {
        if (it->id == op_id) {
            if (it->completed || completed_at < it->invoked_at)
                throw std::invalid_argument("DetLoom: repeated or backdated completion");
            it->output = std::move(output);
            it->completed_at = completed_at;
            it->complete_seq = next_seq_++;
            it->completed = true;
            return;
        }
    }
    throw std::invalid_argument("DetLoom: unknown operation id");
}

void LinearizabilityChecker::record(HistoryOp op) {
    if (op.completed && (op.completed_at < op.invoked_at ||
        (op.completed_at == op.invoked_at && op.complete_seq && op.complete_seq < op.invoke_seq)))
        throw std::invalid_argument("DetLoom: invalid operation interval");
    if (op.id == 0) {
        op.id = next_id_++;
    } else {
        for (const auto& existing : ops_) {
            if (existing.id == op.id) {
                throw std::invalid_argument("DetLoom LinearizabilityChecker: duplicate operation id " +
                                            std::to_string(op.id));
            }
        }
        if (op.id >= next_id_) {
            next_id_ = op.id + 1;
        }
    }
    // Offline input order carries no causal information.
    if (op.invoke_seq >= next_seq_) next_seq_ = op.invoke_seq + 1;
    if (op.completed && op.complete_seq >= next_seq_) next_seq_ = op.complete_seq + 1;
    ops_.push_back(std::move(op));
}

namespace {

struct OrderKey {
    int64_t ns = 0;
    uint64_t seq = 0;

    bool operator<(const OrderKey& o) const noexcept {
        if (ns != o.ns) return ns < o.ns;
        return seq < o.seq;
    }
    bool operator>(const OrderKey& o) const noexcept { return o < *this; }
};

inline OrderKey invoke_key(const HistoryOp& op) noexcept {
    return OrderKey{op.invoked_at.ns, op.invoke_seq};
}

inline OrderKey complete_key(const HistoryOp& op) noexcept {
    if (!op.completed) {
        return OrderKey{std::numeric_limits<int64_t>::max(), std::numeric_limits<uint64_t>::max()};
    }
    return OrderKey{op.completed_at.ns, op.complete_seq ? op.complete_seq : std::numeric_limits<uint64_t>::max()};
}

bool apply_if_valid(const HistoryOp& op, const std::string& state, std::string& next_state) {
    switch (op.kind) {
        case KvOpKind::Put:
            next_state = op.input;
            return true;
        case KvOpKind::Get:
            if (!op.completed) return false;
            if (op.output == state) {
                next_state = state;
                return true;
            }
            return false;
        case KvOpKind::Cas:
            if (!op.completed) {
                if (state == op.input) {
                    next_state = op.new_val;
                    return true;
                }
                return false;
            }
            if (state == op.input && op.output == "OK") {
                next_state = op.new_val;
                return true;
            }
            if (state != op.input && op.output == "FAIL") {
                next_state = state;
                return true;
            }
            return false;
    }
    return false;
}

// Fast 64-bit bitmask solver for overlapping segments with <= 64 operations.
struct BitmaskSegmentSolver {
    const std::vector<const HistoryOp*>& ops;
    size_t max_nodes = 200'000;
    size_t nodes_visited = 0;
    bool hit_limit = false;
    bool collect_all_end_states = false;
    std::set<std::pair<uint64_t, std::string>> visited;
    std::set<std::string> end_states;

    bool solve(uint64_t used_mask, const std::string& state, size_t completed_remaining) {
        if (completed_remaining == 0) {
            end_states.insert(state);
            return !collect_all_end_states;
        }
        if (++nodes_visited > max_nodes) {
            hit_limit = true;
            return false;
        }
        auto key = std::make_pair(used_mask, state);
        if (!visited.insert(std::move(key)).second) {
            return false;
        }

        std::optional<OrderKey> min_completed;
        for (size_t i = 0; i < ops.size(); ++i) {
            if (((used_mask >> i) & 1ULL) == 0ULL && ops[i]->completed) {
                const OrderKey ck = complete_key(*ops[i]);
                if (!min_completed.has_value() || ck < *min_completed) {
                    min_completed = ck;
                }
            }
        }

        for (size_t i = 0; i < ops.size(); ++i) {
            if (((used_mask >> i) & 1ULL) != 0ULL) continue;
            if (min_completed.has_value() && invoke_key(*ops[i]) > *min_completed) {
                continue;
            }
            std::string next_state;
            if (!apply_if_valid(*ops[i], state, next_state)) continue;

            const uint64_t next_mask = used_mask | (1ULL << i);
            const size_t next_rem = ops[i]->completed ? (completed_remaining - 1) : completed_remaining;
            if (solve(next_mask, next_state, next_rem)) {
                return true;
            }
            if (hit_limit) return false;
        }
        return false;
    }
};

// General vector-based fallback solver for single overlapping segments with > 64 operations.
struct VectorSegmentSolver {
    const std::vector<const HistoryOp*>& ops;
    size_t max_nodes = 200'000;
    size_t nodes_visited = 0;
    bool hit_limit = false;
    bool collect_all_end_states = false;
    std::vector<uint8_t> used;
    std::set<std::pair<std::vector<uint8_t>, std::string>> visited;
    std::set<std::string> end_states;

    bool solve(const std::string& state, size_t completed_remaining) {
        if (completed_remaining == 0) {
            end_states.insert(state);
            return !collect_all_end_states;
        }
        if (++nodes_visited > max_nodes) {
            hit_limit = true;
            return false;
        }
        auto key = std::make_pair(used, state);
        if (!visited.insert(std::move(key)).second) {
            return false;
        }

        std::optional<OrderKey> min_completed;
        for (size_t i = 0; i < ops.size(); ++i) {
            if (!used[i] && ops[i]->completed) {
                const OrderKey ck = complete_key(*ops[i]);
                if (!min_completed.has_value() || ck < *min_completed) {
                    min_completed = ck;
                }
            }
        }

        for (size_t i = 0; i < ops.size(); ++i) {
            if (used[i]) continue;
            if (min_completed.has_value() && invoke_key(*ops[i]) > *min_completed) {
                continue;
            }
            std::string next_state;
            if (!apply_if_valid(*ops[i], state, next_state)) continue;

            used[i] = 1;
            const size_t next_rem = ops[i]->completed ? (completed_remaining - 1) : completed_remaining;
            if (solve(next_state, next_rem)) {
                return true;
            }
            used[i] = 0;
            if (hit_limit) return false;
        }
        return false;
    }
};

bool check_key_history(std::vector<const HistoryOp*>& kops,
                       const std::string& initial_value,
                       size_t max_nodes,
                       bool& out_hit_limit) {
    std::sort(kops.begin(), kops.end(), [](const HistoryOp* a, const HistoryOp* b) {
        const OrderKey ai = invoke_key(*a);
        const OrderKey bi = invoke_key(*b);
        if (ai < bi || bi < ai) return ai < bi;
        return complete_key(*a) < complete_key(*b);
    });

    std::vector<std::vector<const HistoryOp*>> segments;
    std::vector<const HistoryOp*> current;
    OrderKey current_max_end{std::numeric_limits<int64_t>::min(), 0};
    bool has_incomplete_in_current = false;

    for (const HistoryOp* op : kops) {
        if (!current.empty() && !has_incomplete_in_current && invoke_key(*op) > current_max_end) {
            segments.push_back(std::move(current));
            current.clear();
            current_max_end = OrderKey{std::numeric_limits<int64_t>::min(), 0};
        }
        current.push_back(op);
        if (!op->completed) {
            has_incomplete_in_current = true;
        } else {
            const OrderKey ck = complete_key(*op);
            if (current_max_end < ck) {
                current_max_end = ck;
            }
        }
    }
    if (!current.empty()) {
        segments.push_back(std::move(current));
    }

    std::set<std::string> frontier_states{initial_value};
    size_t remaining_budget = max_nodes;

    for (size_t seg_idx = 0; seg_idx < segments.size(); ++seg_idx) {
        auto& seg = segments[seg_idx];
        const bool is_last = (seg_idx + 1 == segments.size());
        size_t completed_count = 0;
        for (const auto* op : seg) {
            if (op->completed) ++completed_count;
        }
        std::sort(seg.begin(), seg.end(), [](const HistoryOp* a, const HistoryOp* b) {
            const OrderKey ac = complete_key(*a);
            const OrderKey bc = complete_key(*b);
            if (ac < bc || bc < ac) return ac < bc;
            return invoke_key(*a) < invoke_key(*b);
        });

        std::set<std::string> next_frontier;
        for (const std::string& init_state : frontier_states) {
            if (remaining_budget == 0) {
                out_hit_limit = true;
                return false;
            }
            if (seg.size() <= 64u) {
                BitmaskSegmentSolver solver{seg, remaining_budget, 0, false, !is_last, {}, {}};
                solver.solve(0ULL, init_state, completed_count);
                remaining_budget = (solver.nodes_visited >= remaining_budget)
                                       ? 0
                                       : (remaining_budget - solver.nodes_visited);
                if (solver.hit_limit) {
                    out_hit_limit = true;
                    return false;
                }
                if (is_last && !solver.end_states.empty()) {
                    return true;
                }
                next_frontier.insert(solver.end_states.begin(), solver.end_states.end());
            } else {
                VectorSegmentSolver solver{
                    seg, remaining_budget, 0, false, !is_last, std::vector<uint8_t>(seg.size(), 0), {}, {}};
                solver.solve(init_state, completed_count);
                remaining_budget = (solver.nodes_visited >= remaining_budget)
                                       ? 0
                                       : (remaining_budget - solver.nodes_visited);
                if (solver.hit_limit) {
                    out_hit_limit = true;
                    return false;
                }
                if (is_last && !solver.end_states.empty()) {
                    return true;
                }
                next_frontier.insert(solver.end_states.begin(), solver.end_states.end());
            }
        }
        if (next_frontier.empty()) {
            return false;
        }
        frontier_states = std::move(next_frontier);
    }

    return true;
}

} // namespace

LinearizabilityResult LinearizabilityChecker::check(const std::string& initial_value,
                                                    size_t max_nodes) const {
    LinearizabilityResult res;
    std::map<std::string, std::vector<const HistoryOp*>> by_key;
    for (const auto& op : ops_) {
        if (!op.completed && op.kind == KvOpKind::Get) continue;
        by_key[op.key].push_back(&op);
        ++res.ops_checked;
    }

    for (auto& [key, kops] : by_key) {
        bool hit_limit = false;
        if (!check_key_history(kops, initial_value, max_nodes, hit_limit)) {
            res.status = hit_limit ? LinearizabilityStatus::Unknown : LinearizabilityStatus::Violated;
            res.linearizable = false;
            res.failing_key = key;
            res.hit_search_limit = hit_limit;
            res.reason = hit_limit
                             ? ("search limit exceeded on key '" + key + "'")
                             : ("history on key '" + key + "' is not linearizable (" +
                                std::to_string(kops.size()) + " ops)");
            return res;
        }
    }
    res.status = LinearizabilityStatus::Linearizable;
    res.linearizable = true;
    return res;
}

} // namespace detloom
