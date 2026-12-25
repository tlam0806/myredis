#pragma once

#include <cstddef>
#include <string_view>
#include <variant>
#include <vector>

namespace myredis::resp {




// Limits that protect the server from hostile or broken clients.
inline constexpr std::size_t kMaxBulkLen = 512 * 1024 * 1024;  // same limit as real Redis
// Much lower than real Redis (1M): parse_command re-reads every header on each
// call, so this bounds the cost of a client that drips a huge command slowly.
inline constexpr std::size_t kMaxArgs = 10'000;
// Max bytes between the type byte ('*' or '$') and "\r\n" in a header.
// A header longer than this is an error, so a client can't make us wait
// forever by sending digits without ever ending the line.
inline constexpr std::size_t kMaxHeaderLen = 32;

// A full command was found at the front of the buffer.
struct Command {
    // Bytes of the input used by this command; the next command starts here.
    std::string_view rest;
};

// The buffer is a valid prefix of a command: wait for more bytes.
struct Incomplete {};

// The buffer can never become a valid command, however many bytes arrive.
struct ProtocolError {
    // Short human-readable reason, sent back to the client in the error reply.
    // Must point to static storage (a string literal) and must never contain
    // client bytes or "\r\n", so it can't break reply framing.
    std::string_view reason;
};

// Exactly one of the three outcomes. Using a variant (not a struct with a
// status field) makes it impossible to read `args` when there is no command.
using ParseResult = std::variant<Command, Incomplete, ProtocolError>;



// Parses ONE command from the front of `buf`.
//
// A command is a RESP array of bulk strings: *N\r\n then N times $L\r\n<L bytes>\r\n.
// Pure function: keeps no state between calls. Thanks to length prefixes it
// never needs to look at the payload bytes, so re-parsing from the start after
// every read costs O(number of args), whatever the payload size. kMaxArgs keeps
// that small.
//
// On success, `args` holds the command name and its arguments. They point INTO
// the input buffer (no copy), so they are valid only while that buffer's memory
// is not modified. What `args` held before is dropped, but its memory is reused:
// pass the same vector again to parse without allocating. On Incomplete or
// ProtocolError its contents mean nothing.
ParseResult parse_command(std::string_view buf, std::vector<std::string_view>& args);
// HeaderResult read_header(std::string_view buf, char type);


}  // namespace myredis::resp
