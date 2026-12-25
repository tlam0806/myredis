#include "protocol/resp.hpp"
#include <charconv>      // std::from_chars
#include <system_error>  // std::errc
#include <utility>

namespace myredis::resp {

namespace {

struct Header {
long long value;
std::string_view rest;
};  

struct Argument {
    std::string_view value;
    std::string_view rest;
};

using HeaderResult = std::variant<Header, Incomplete, ProtocolError>;
using ArgumentResult = std::variant<Argument, Incomplete, ProtocolError>;

HeaderResult read_header(std::string_view buf, char type) {
    if (buf.empty()) {
        return Incomplete{}; 
    }
    if (buf[0] != type) {
        return ProtocolError{"invalid type"};
    }

    std::string_view header_str = buf.substr(1, kMaxHeaderLen + 1); // include \r 
    auto pos = header_str.find('\r');
    if (pos == std::string_view::npos) {
        if (header_str.size() > kMaxHeaderLen) {
            return ProtocolError{"header length exceeds"};
        } else {
            return Incomplete{};
        }
    } else {
        std::size_t after_pos = 1 + pos + 1;
        if (after_pos >= buf.size()) {
            return Incomplete{};
        }
        if (buf[after_pos] != '\n') {
            return ProtocolError{"expected LF after CR"};
        }
    }
    long long value;
    auto end = header_str.begin() + pos;
    auto [ptr, ec] = std::from_chars(header_str.begin(), end, value);
    if (ec != std::errc{} || ptr != end) {
        return ProtocolError{"invalid header"};
    }
    return Header{value, buf.substr(pos + 3)};
}

ArgumentResult read_argument(std::string_view buf) {
    HeaderResult read_arg_len = read_header(buf, '$');
    if (auto* incomplete = std::get_if<Incomplete>(&read_arg_len)) {
        return *incomplete;
    } 
    if (auto* error = std::get_if<ProtocolError>(&read_arg_len)) {
        return *error;
    }
    auto [arg_len, rest] = std::get<Header>(read_arg_len);
    buf = rest;
    if (arg_len < 0 || arg_len > (long long)kMaxBulkLen) {
        return ProtocolError{"invalid argument length"};
    }
    if ((long long)buf.size() < arg_len + 2) {
        return Incomplete{};
    }
    if (buf[arg_len] != '\r' ) {
        return ProtocolError{"CR not found"};
    }
    if (buf[arg_len + 1] != '\n') {
        return ProtocolError{"LF not found"};
    }
    return Argument{std::string_view(buf.begin(), buf.begin() + arg_len), buf.substr(arg_len + 2)};
}
}

ParseResult parse_command(std::string_view buf, std::vector<std::string_view>& args) {
    HeaderResult found_args_num = read_header(buf, '*');
    if (auto* incomplete = std::get_if<Incomplete>(&found_args_num)) {
        return *incomplete;
    } 
    if (auto* error = std::get_if<ProtocolError>(&found_args_num)) {
        return *error;
    }
    auto [args_num, after_args_num] = std::get<Header>(found_args_num);
    buf = after_args_num;
    if (args_num <= 0 || args_num > (long long)kMaxArgs) {
        return ProtocolError{"invalid number of arguments"};
    }
    args.reserve(args_num);
    args.clear();
    while (args_num-- > 0) {
        ArgumentResult found_argument = read_argument(buf);
        if (auto* incomplete = std::get_if<Incomplete>(&found_argument)) {
            return *incomplete;
        } 
        if (auto* error = std::get_if<ProtocolError>(&found_argument)) {
            return *error;
        }   
        auto [argument, after_argument] = std::get<Argument>(found_argument);
        args.push_back(argument);
        buf = after_argument;
    }
    return Command{buf};
}


}  // namespace myredis::resp
