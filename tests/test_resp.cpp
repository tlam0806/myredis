// Tests for resp::parse_command.
//
// Groups:
//   1. Basic commands
//   2. Payload with special bytes (newlines, binary, text that looks like RESP)
//   3. Incomplete input (TCP split the command anywhere)
//   4. Several commands in one buffer (pipelining)
//   5. Evil / malformed input
//   6. Complexity: re-parsing must not scan payload bytes

#include <gtest/gtest.h>

#include <chrono>
#include <initializer_list>
#include <ostream>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "protocol/resp.hpp"

using myredis::resp::kMaxArgs;
using myredis::resp::kMaxBulkLen;
using myredis::resp::kMaxHeaderLen;
using myredis::resp::Incomplete;
using myredis::resp::ProtocolError;

namespace {

// parse_command() fills a vector owned by the caller. Most tests parse one
// command at a time, so here the arguments travel with the result.
struct Command {
    std::vector<std::string_view> args;
    std::string_view rest;
};
using ParseResult = std::variant<Command, Incomplete, ProtocolError>;

ParseResult parse_command(std::string_view buf) {
    // Not empty: whatever an earlier command left there must not show up.
    std::vector<std::string_view> args{"left", "over"};
    const auto result = myredis::resp::parse_command(buf, args);
    if (auto* incomplete = std::get_if<Incomplete>(&result)) return *incomplete;
    if (auto* error = std::get_if<ProtocolError>(&result)) return *error;
    return Command{std::move(args), std::get<myredis::resp::Command>(result).rest};
}

// Encodes a command the way a real client does: an array of bulk strings.
std::string encode(std::initializer_list<std::string_view> args) {
    std::string s = "*" + std::to_string(args.size()) + "\r\n";
    for (std::string_view a : args) {
        s += "$" + std::to_string(a.size()) + "\r\n";
        s.append(a);
        s += "\r\n";
    }
    return s;
}

// Which alternative the variant holds, with readable names in failure messages.
enum class Kind { Command, Incomplete, Error };

std::ostream& operator<<(std::ostream& os, Kind k) {
    switch (k) {
        case Kind::Command: return os << "Command";
        case Kind::Incomplete: return os << "Incomplete";
        case Kind::Error: return os << "ProtocolError";
    }
    return os;
}

Kind kind_of(const ParseResult& r) {
    if (std::holds_alternative<Command>(r)) return Kind::Command;
    if (std::holds_alternative<Incomplete>(r)) return Kind::Incomplete;
    return Kind::Error;
}

Kind kind_of(std::string_view buf) { return kind_of(parse_command(buf)); }

std::vector<std::string> strings(const Command& c) {
    return std::vector<std::string>(c.args.begin(), c.args.end());
}

}  // namespace

// ---------------------------------------------------------------------------
// 1. Basic commands
// ---------------------------------------------------------------------------

TEST(Resp, ParsesHandWrittenCommand) {
    const std::string_view buf = "*2\r\n$3\r\nGET\r\n$3\r\nfoo\r\n";
    const ParseResult r = parse_command(buf);
    ASSERT_EQ(kind_of(r), Kind::Command);
    const Command& rc = std::get<Command>(r);
    EXPECT_TRUE(rc.rest.empty());
    EXPECT_EQ(strings(rc), (std::vector<std::string>{"GET", "foo"}));
}

TEST(Resp, ParsesSingleArgCommand) {
    const ParseResult r = parse_command("*1\r\n$4\r\nPING\r\n");
    ASSERT_EQ(kind_of(r), Kind::Command);
    const Command& rc = std::get<Command>(r);
    EXPECT_EQ(strings(rc), (std::vector<std::string>{"PING"}));
}

TEST(Resp, ParsesEmptyBulkString) {
    const std::string buf = encode({"SET", "a", ""});
    const ParseResult r = parse_command(buf);
    ASSERT_EQ(kind_of(r), Kind::Command);
    const Command& rc = std::get<Command>(r);
    ASSERT_EQ(rc.args.size(), 3u);
    EXPECT_EQ(rc.args[2], "");
}

TEST(Resp, ParsesMultiDigitLengths) {
    const std::string value(1234, 'x');
    const std::string buf = encode({"SET", "k", value});
    const ParseResult r = parse_command(buf);
    ASSERT_EQ(kind_of(r), Kind::Command);
    const Command& rc = std::get<Command>(r);
    EXPECT_EQ(rc.args[2], value);
}

TEST(Resp, ArgsPointIntoInputBuffer) {
    // Zero-copy: the views must reference the caller's buffer, not a copy.
    const std::string buf = encode({"GET", "foo"});
    const ParseResult r = parse_command(buf);
    ASSERT_EQ(kind_of(r), Kind::Command);
    const Command& rc = std::get<Command>(r);
    const char* begin = buf.data();
    const char* end = buf.data() + buf.size();
    for (std::string_view a : rc.args) {
        EXPECT_GE(a.data(), begin);
        EXPECT_LE(a.data() + a.size(), end);
    }
}

// ---------------------------------------------------------------------------
// 2. Payload with special bytes
// ---------------------------------------------------------------------------

TEST(Resp, ValueMayContainCRLF) {
    // The parser must use the length, not search for "\r\n".
    const std::string buf = encode({"SET", "k", "hello\r\nworld\r\n"});
    const ParseResult r = parse_command(buf);
    ASSERT_EQ(kind_of(r), Kind::Command);
    const Command& rc = std::get<Command>(r);
    EXPECT_TRUE(rc.rest.empty());
    EXPECT_EQ(rc.args[2], "hello\r\nworld\r\n");
}

TEST(Resp, ValueMayContainBareCRorLF) {
    const std::string buf = encode({"SET", "k", "\r", "\n"});
    const ParseResult r = parse_command(buf);
    ASSERT_EQ(kind_of(r), Kind::Command);
    const Command& rc = std::get<Command>(r);
    EXPECT_EQ(rc.args[2], "\r");
    EXPECT_EQ(rc.args[3], "\n");
}

TEST(Resp, ValueMayBeArbitraryBinary) {
    std::string bytes;
    for (int i = 0; i < 256; ++i) bytes.push_back(static_cast<char>(i));  // includes '\0'
    const std::string buf = encode({"SET", "k", bytes});
    const ParseResult r = parse_command(buf);
    ASSERT_EQ(kind_of(r), Kind::Command);
    const Command& rc = std::get<Command>(r);
    EXPECT_EQ(rc.args[2], bytes);
}

TEST(Resp, ValueThatLooksLikeACommandIsJustData) {
    // A value containing RESP text must not be mistaken for a second command.
    const std::string inner = "*1\r\n$4\r\nPING\r\n";
    const std::string buf = encode({"SET", "k", inner});
    const ParseResult r = parse_command(buf);
    ASSERT_EQ(kind_of(r), Kind::Command);
    const Command& rc = std::get<Command>(r);
    EXPECT_TRUE(rc.rest.empty());
    ASSERT_EQ(rc.args.size(), 3u);
    EXPECT_EQ(rc.args[2], inner);
}

// ---------------------------------------------------------------------------
// 3. Incomplete input
// ---------------------------------------------------------------------------

TEST(Resp, EmptyBufferIsIncomplete) { EXPECT_EQ(kind_of(""), Kind::Incomplete); }

TEST(Resp, EveryStrictPrefixIsIncomplete) {
    // TCP may cut a command at ANY byte: inside a header, between '\r' and
    // '\n', inside the payload... Every strict prefix must be Incomplete,
    // never Error and never Ok.
    const std::string buf = encode({"SET", "key", "va\r\nlue", ""});
    for (std::size_t i = 0; i < buf.size(); ++i) {
        EXPECT_EQ(kind_of(std::string_view(buf).substr(0, i)), Kind::Incomplete)
            << "prefix length " << i;
    }
    EXPECT_EQ(kind_of(buf), Kind::Command);
}

TEST(Resp, IncompleteWhenPayloadNotFullyArrived) {
    // Header says 10 bytes, only 3 arrived. Must wait, not fail.
    EXPECT_EQ(kind_of("*1\r\n$10\r\nabc"), Kind::Incomplete);
}

// ---------------------------------------------------------------------------
// 4. Several commands in one buffer (pipelining)
// ---------------------------------------------------------------------------

TEST(Resp, ConsumesOnlyTheFirstCommand) {
    const std::string first = encode({"SET", "foo", "bar"});
    const std::string second = encode({"GET", "foo"});
    const std::string buf = first + second;

    const ParseResult r1 = parse_command(buf);
    ASSERT_EQ(kind_of(r1), Kind::Command);
    const Command& r1c = std::get<Command>(r1);
    EXPECT_EQ(r1c.rest, second);
    EXPECT_EQ(strings(r1c), (std::vector<std::string>{"SET", "foo", "bar"}));

    const ParseResult r2 = parse_command(r1c.rest);
    ASSERT_EQ(kind_of(r2), Kind::Command);
    const Command& r2c = std::get<Command>(r2);
    EXPECT_EQ(strings(r2c), (std::vector<std::string>{"GET", "foo"}));
}

TEST(Resp, FullCommandFollowedByPartialOne) {
    const std::string first = encode({"PING"});
    const std::string second = encode({"ECHO", "hello"});
    const std::string buf = first + second.substr(0, second.size() - 3);

    const ParseResult r1 = parse_command(buf);
    ASSERT_EQ(kind_of(r1), Kind::Command);
    const Command& r1c = std::get<Command>(r1);
    EXPECT_EQ(buf.size() - r1c.rest.size(), first.size());
    EXPECT_EQ(kind_of(r1c.rest), Kind::Incomplete);
}

TEST(Resp, WalksThroughManyCommandsWithAnOffset) {
    std::string buf;
    for (int i = 0; i < 1000; ++i) buf += encode({"SET", "k" + std::to_string(i), "v"});

    std::string_view rest = buf;
    int count = 0;
    while (!rest.empty()) {
        const ParseResult r = parse_command(rest);
        ASSERT_EQ(kind_of(r), Kind::Command) << "command " << count;
        const Command& rc = std::get<Command>(r);
        EXPECT_EQ(rc.args[1], "k" + std::to_string(count));
        rest = rc.rest;
        ++count;
    }
    EXPECT_EQ(count, 1000);
}

TEST(Resp, ReusesTheCallersVector) {
    // The point of filling the caller's vector: once it is big enough, parsing
    // allocates nothing for the arguments.
    const std::string buf = encode({"SET", "key", "value"}) + encode({"GET", "key"});
    std::vector<std::string_view> args;
    const auto first = myredis::resp::parse_command(buf, args);
    ASSERT_TRUE(std::holds_alternative<myredis::resp::Command>(first));
    EXPECT_EQ(args, (std::vector<std::string_view>{"SET", "key", "value"}));

    const std::string_view* const memory = args.data();
    const std::string_view rest = std::get<myredis::resp::Command>(first).rest;
    const auto second = myredis::resp::parse_command(rest, args);
    ASSERT_TRUE(std::holds_alternative<myredis::resp::Command>(second));
    EXPECT_EQ(args, (std::vector<std::string_view>{"GET", "key"}));
    EXPECT_EQ(args.data(), memory) << "the vector's memory was replaced";
}

// ---------------------------------------------------------------------------
// 5. Evil / malformed input
// ---------------------------------------------------------------------------

TEST(Resp, RejectsWrongLeadingByte) {
    EXPECT_EQ(kind_of("+PING\r\n"), Kind::Error);
    EXPECT_EQ(kind_of(":1\r\n"), Kind::Error);
    EXPECT_EQ(kind_of("$4\r\nPING\r\n"), Kind::Error);  // bulk string, not an array
    // Inline commands ("PING\r\n", used by telnet) are not supported.
    EXPECT_EQ(kind_of("PING\r\n"), Kind::Error);
}

TEST(Resp, ErrorCarriesASafeReason) {
    const ParseResult r = parse_command("*x\r\n");
    const auto* err = std::get_if<ProtocolError>(&r);
    ASSERT_NE(err, nullptr);
    EXPECT_FALSE(err->reason.empty());
    // The reason goes into a "-ERR ..." reply line, so it must not contain CR/LF.
    EXPECT_EQ(err->reason.find('\r'), std::string_view::npos);
    EXPECT_EQ(err->reason.find('\n'), std::string_view::npos);
}

TEST(Resp, RejectsEmptyOrNullArray) {
    // A command needs at least a name.
    EXPECT_EQ(kind_of("*0\r\n"), Kind::Error);
    EXPECT_EQ(kind_of("*-1\r\n"), Kind::Error);
}

TEST(Resp, RejectsBadArrayCount) {
    EXPECT_EQ(kind_of("*\r\n"), Kind::Error);
    EXPECT_EQ(kind_of("*x\r\n"), Kind::Error);
    EXPECT_EQ(kind_of("*2x\r\n"), Kind::Error);
    EXPECT_EQ(kind_of("*-2\r\n"), Kind::Error);
    EXPECT_EQ(kind_of("* 2\r\n"), Kind::Error);
    EXPECT_EQ(kind_of("*+2\r\n"), Kind::Error);
}

TEST(Resp, RejectsBadBulkLength) {
    EXPECT_EQ(kind_of("*1\r\n$\r\n"), Kind::Error);
    EXPECT_EQ(kind_of("*1\r\n$abc\r\n"), Kind::Error);
    EXPECT_EQ(kind_of("*1\r\n$-5\r\n"), Kind::Error);
    EXPECT_EQ(kind_of("*1\r\n$+4\r\nPING\r\n"), Kind::Error);
    // Null bulk string is valid in a reply, but not as a command argument.
    EXPECT_EQ(kind_of("*1\r\n$-1\r\n"), Kind::Error);
}

TEST(Resp, RejectsNestedArray) {
    EXPECT_EQ(kind_of("*1\r\n*1\r\n$4\r\nPING\r\n"), Kind::Error);
}

TEST(Resp, RejectsWrongBytesAfterPayload) {
    // Length says 4, but the client actually sent 5 bytes: "PINGx".
    EXPECT_EQ(kind_of("*1\r\n$4\r\nPINGx\r\n"), Kind::Error);
    EXPECT_EQ(kind_of("*1\r\n$4\r\nPING\rx"), Kind::Error);
    // ...but a missing terminator is just "not arrived yet".
    EXPECT_EQ(kind_of("*1\r\n$4\r\nPING"), Kind::Incomplete);
    EXPECT_EQ(kind_of("*1\r\n$4\r\nPING\r"), Kind::Incomplete);
}

TEST(Resp, RejectsBareLFOrCRInHeader) {
    EXPECT_EQ(kind_of("*1\n$4\r\nPING\r\n"), Kind::Error);
    EXPECT_EQ(kind_of("*1\rx"), Kind::Error);
    EXPECT_EQ(kind_of("*1\r\n$4\nPING\r\n"), Kind::Error);
}

TEST(Resp, RejectsLengthThatOverflows) {
    // Must be detected without signed-overflow UB (the asan preset runs UBSan).
    EXPECT_EQ(kind_of("*1\r\n$99999999999999999999\r\n"), Kind::Error);
    EXPECT_EQ(kind_of("*99999999999999999999\r\n"), Kind::Error);
}

TEST(Resp, RejectsTooLargeBulkImmediately) {
    // Don't wait for 512 MB + 1 bytes that will never be accepted.
    const std::string buf = "*1\r\n$" + std::to_string(kMaxBulkLen + 1) + "\r\n";
    EXPECT_EQ(kind_of(buf), Kind::Error);
    // The limit itself is still allowed (just incomplete here).
    const std::string ok = "*1\r\n$" + std::to_string(kMaxBulkLen) + "\r\n";
    EXPECT_EQ(kind_of(ok), Kind::Incomplete);
}

TEST(Resp, RejectsTooManyArgsImmediately) {
    // A tiny message announcing a huge array: must fail fast, and the parser
    // must not reserve memory for that many args before they arrive.
    const std::string buf = "*" + std::to_string(kMaxArgs + 1) + "\r\n";
    EXPECT_EQ(kind_of(buf), Kind::Error);
}

TEST(Resp, AcceptsExactlyMaxArgs) {
    // The limit itself is still allowed.
    std::string buf = "*" + std::to_string(kMaxArgs) + "\r\n";
    for (std::size_t i = 0; i < kMaxArgs; ++i) buf += "$1\r\na\r\n";
    const ParseResult r = parse_command(buf);
    ASSERT_EQ(kind_of(r), Kind::Command);
    const Command& rc = std::get<Command>(r);
    EXPECT_EQ(rc.args.size(), kMaxArgs);
    EXPECT_TRUE(rc.rest.empty());
}

TEST(Resp, RejectsEndlessHeader) {
    // A client that sends digits forever and never "\r\n" must not keep us waiting.
    EXPECT_EQ(kind_of("*" + std::string(100, '1')), Kind::Error);
    EXPECT_EQ(kind_of("*1\r\n$" + std::string(100, '1')), Kind::Error);
    // A short header without terminator is just incomplete.
    EXPECT_EQ(kind_of("*12"), Kind::Incomplete);
}

TEST(Resp, AcceptsHeaderOfExactlyMaxLength) {
    // Leading zeros pad the count to exactly kMaxHeaderLen bytes. A parser that
    // looks for "\r\n" in a window one byte too short never sees the '\n' and
    // answers Incomplete forever.
    const std::string count = std::string(kMaxHeaderLen - 1, '0') + "1";
    const std::string tail = "\r\n$4\r\nPING\r\n";
    const ParseResult r = parse_command("*" + count + tail);
    EXPECT_EQ(kind_of(r), Kind::Command);
    // One byte more is too long.
    EXPECT_EQ(kind_of("*0" + count + tail), Kind::Error);
}

// ---------------------------------------------------------------------------
// 6. Complexity
// ---------------------------------------------------------------------------

namespace {

double seconds_since(std::chrono::steady_clock::time_point t0) {
    return std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
}

}  // namespace

TEST(RespComplexity, LargeValueArrivingInSmallChunksIsLinear) {
    // SET k <100 MB>, delivered 16 KB at a time, re-parsed from the start after
    // every chunk (~6400 parses). A parser that only reads headers does a few
    // dozen bytes of work per parse. One that scans the payload does ~320 GB of
    // work in total. Measured on a Linux VM: correct version ~0.07 s, scanning
    // version ~140 s.
    constexpr std::size_t kValueSize = 100u * 1024 * 1024;
    constexpr std::size_t kChunk = 16 * 1024;

    std::string message = "*3\r\n$3\r\nSET\r\n$1\r\nk\r\n$" + std::to_string(kValueSize) + "\r\n";
    message.append(kValueSize, 'x');
    message += "\r\n";

    std::string in;
    in.reserve(message.size());
    std::size_t parses = 0;
    const auto t0 = std::chrono::steady_clock::now();
    for (std::size_t off = 0; off < message.size(); off += kChunk) {
        in.append(message, off, kChunk);
        const ParseResult r = parse_command(in);
        ++parses;
        if (in.size() < message.size()) {
            ASSERT_EQ(kind_of(r), Kind::Incomplete) << "after " << in.size() << " bytes";
        } else {
            ASSERT_EQ(kind_of(r), Kind::Command);
            const Command& rc = std::get<Command>(r);
            EXPECT_TRUE(rc.rest.empty());
            EXPECT_EQ(rc.args[2].size(), kValueSize);
        }
        // Give up early instead of running for minutes when the parser is quadratic.
        ASSERT_LT(seconds_since(t0), 3.0) << "too slow after " << parses << " parses";
    }
    const double elapsed = seconds_since(t0);
    EXPECT_LT(elapsed, 3.0) << parses << " parses took " << elapsed << " s";
}
