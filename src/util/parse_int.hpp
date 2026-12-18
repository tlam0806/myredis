#pragma once

#include <charconv>  // std::from_chars
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>  // std::errc

namespace myredis {

// The number in `text`, or nullopt unless it is a 64-bit integer written exactly
// as std::to_string would write it ("", "+5", " 5", "5x", "05" and "-0" are refused).
inline std::optional<std::int64_t> parse_int(std::string_view text) {
    const char* end = text.data() + text.size();
    std::int64_t value = 0;
    auto [ptr, ec] = std::from_chars(text.data(), end, value);
    if (ec != std::errc{} || ptr != end) {
        return std::nullopt;
    }
    // from_chars accepts "05" and "-0". Real Redis does not.
    if (std::to_string(value) != text) {
        return std::nullopt;
    }
    return value;
}

}  // namespace myredis
