#pragma once

#include <charconv>
#include <string_view>

namespace demo {

template <typename UInt>
bool parse_unsigned(std::string_view sv, UInt& value) {
    const auto [ptr, ec] = std::from_chars(sv.data(), sv.data() + sv.size(), value);
    return ec == std::errc{} && ptr == sv.data() + sv.size();
}

} // namespace demo
