#pragma once

#include "detloom/failpoint.hpp"

#include <charconv>
#include <cmath>
#include <cstdint>
#include <string>
#include <string_view>
#include <system_error>

namespace detloom::showcase {

// Locale-independent strict decimal probability parser for [0, 1].
// Accepts digits with at most one '.', at least one mantissa digit, and an optional
// decimal exponent (e/E with optional +/-). Rejects whitespace, signs, hex floats,
// NaN/Inf and any trailing characters. Using plain ASCII digit arithmetic avoids
// std::strtod's locale-dependent decimal separator (e.g. ',' under de_DE/fr_FR).
inline bool parse_probability_strict(std::string_view sv, double& out) {
    if (sv.empty()) return false;
    size_t i = 0;
    bool seen_digit = false;
    bool seen_dot = false;
    long double mantissa = 0.0L;
    int frac_digits = 0;
    while (i < sv.size()) {
        const char ch = sv[i];
        if (ch >= '0' && ch <= '9') {
            seen_digit = true;
            // Keep enough precision for any probability that can matter in [0, 1].
            if (mantissa < 1.0e17L) {
                mantissa = mantissa * 10.0L + static_cast<long double>(ch - '0');
                if (seen_dot) ++frac_digits;
            } else if (!seen_dot) {
                return false; // absurdly long integer part (> 1e17)
            } else {
                ++frac_digits; // truncate insignificant extra fractional digits
            }
            ++i;
        } else if (ch == '.' && !seen_dot) {
            seen_dot = true;
            ++i;
        } else {
            break;
        }
    }
    if (!seen_digit) return false;

    int exponent = 0;
    if (i < sv.size() && (sv[i] == 'e' || sv[i] == 'E')) {
        ++i;
        bool neg = false;
        if (i < sv.size() && (sv[i] == '+' || sv[i] == '-')) {
            neg = (sv[i] == '-');
            ++i;
        }
        if (i >= sv.size()) return false;
        int exp_abs = 0;
        while (i < sv.size() && sv[i] >= '0' && sv[i] <= '9') {
            if (exp_abs < 10000) {
                exp_abs = exp_abs * 10 + (sv[i] - '0');
            }
            ++i;
        }
        if (i != sv.size()) return false;
        exponent = neg ? -exp_abs : exp_abs;
    } else if (i != sv.size()) {
        return false;
    }

    int scale = exponent - frac_digits;
    if (scale > 0) {
        if (scale > 400) return false;
        for (int k = 0; k < scale; ++k) {
            mantissa *= 10.0L;
            if (mantissa > 1.0L) return false;
        }
    } else if (scale < 0) {
        const int steps = -scale;
        if (steps > 400) {
            mantissa = 0.0L; // underflow to zero, still a valid finite value
        } else {
            for (int k = 0; k < steps; ++k) mantissa /= 10.0L;
        }
    }
    const double value = static_cast<double>(mantissa);
    if (!std::isfinite(value) || value < 0.0 || value > 1.0) return false;
    out = value;
    return true;
}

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
        if (!parse_probability_strict(prob_sv, probability)) {
            error = "probability must be a finite number in [0, 1]";
            return false;
        }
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