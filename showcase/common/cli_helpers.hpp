#pragma once

#include <charconv>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>

namespace detloom::showcase {

template <typename T>
bool parse_int_strict(std::string_view sv, T& out) {
    if (sv.empty()) return false;
    T parsed = 0;
    const char* begin = sv.data();
    const char* end = sv.data() + sv.size();
    auto res = std::from_chars(begin, end, parsed);
    if (res.ec != std::errc{} || res.ptr != end) return false;
    out = parsed;
    return true;
}

template <typename Map>
std::string summarize_diff(const Map& expected, const Map& actual) {
    std::ostringstream oss;
    size_t shown = 0;
    for (const auto& [k, v] : expected) {
        auto it = actual.find(k);
        if (it == actual.end()) {
            if (shown++ < 4) oss << "missing(" << k << ") ";
        } else if (it->second != v) {
            if (shown++ < 4) oss << "mismatch(" << k << ": exp_len=" << v.size()
                                 << ", act_len=" << it->second.size() << ") ";
        }
    }
    for (const auto& [k, v] : actual) {
        if (!expected.contains(k)) {
            if (shown++ < 4) oss << "extra(" << k << ", len=" << v.size() << ") ";
        }
    }
    return oss.str();
}

} // namespace detloom::showcase