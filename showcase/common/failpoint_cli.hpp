#pragma once

#include "detloom/failpoint.hpp"

#include <charconv>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <string>
#include <string_view>
#include <system_error>

namespace detloom::showcase {

// CLI representation of one bounded code-internal failpoint.
// Syntax: name[:probability[:max_fires]]
// Defaults: probability=1.0, max_fires=1 (0 means unlimited).
struct FailpointCliSpec {
    std::string name;
    double probability = 1.0;
    uint64_t max_fires = 1;
};

inline bool parse_failpoint_spec(std::string_view spec,
                                 FailpointCliSpec& out,
                                 std::string& error) {
    if (spec.empty()) {
        error = "empty failpoint spec";
        return false;
    }
    const size_t first = spec.find(':');
    const std::string_view name = spec.substr(0, first);
    if (name.empty() || name.size() > 128) {
        error = "failpoint name must be 1..128 characters";
        return false;
    }
    for (char ch : name) {
        const bool ok = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
                        (ch >= '0' && ch <= '9') || ch == '_' || ch == '.' || ch == '-';
        if (!ok) {
            error = "failpoint name allows only [A-Za-z0-9_.-]";
            return false;
        }
    }

    double probability = 1.0;
    uint64_t max_fires = 1;
    if (first != std::string_view::npos) {
        const size_t second = spec.find(':', first + 1);
        if (second != std::string_view::npos && spec.find(':', second + 1) != std::string_view::npos) {
            error = "too many ':' separators";
            return false;
        }
        const std::string_view prob_sv = (second == std::string_view::npos)
            ? spec.substr(first + 1)
            : spec.substr(first + 1, second - first - 1);
        if (prob_sv.empty()) {
            error = "empty probability";
            return false;
        }
        const std::string prob_str(prob_sv);
        char* end = nullptr;
        const double v = std::strtod(prob_str.c_str(), &end);
        if (!end || end != prob_str.c_str() + prob_str.size() || !std::isfinite(v) ||
            v < 0.0 || v > 1.0) {
            error = "probability must be a finite number in [0, 1]";
            return false;
        }
        probability = v;
        if (second != std::string_view::npos) {
            const std::string_view cap_sv = spec.substr(second + 1);
            if (cap_sv.empty()) {
                error = "empty max_fires";
                return false;
            }
            uint64_t parsed = 0;
            const char* begin = cap_sv.data();
            const char* cap_end = cap_sv.data() + cap_sv.size();
            auto res = std::from_chars(begin, cap_end, parsed);
            if (res.ec != std::errc{} || res.ptr != cap_end) {
                error = "max_fires must be an unsigned integer (0 = unlimited)";
                return false;
            }
            max_fires = parsed;
        }
    }

    out.name = std::string(name);
    out.probability = probability;
    out.max_fires = max_fires;
    return true;
}

inline FailpointConfig to_failpoint_config(const FailpointCliSpec& spec) {
    return FailpointConfig{/*enabled=*/true, spec.probability, spec.max_fires};
}

} // namespace detloom::showcase