// Tests for handle_input: the loop that parses commands out of a connection's
// input buffer, executes them, and writes replies.

#include <gtest/gtest.h>

#include <chrono>
#include <string>
#include <string_view>
#include <vector>

#include "fake_clock.hpp"
#include "server/handler.hpp"

using myredis::handle_input;
using myredis::Store;

namespace {

std::string encode(const std::vector<std::string_view>& args) {
    std::string s = "*" + std::to_string(args.size()) + "\r\n";
    for (std::string_view a : args) {
        s += "$" + std::to_string(a.size()) + "\r\n";
        s.append(a);
        s += "\r\n";
    }
    return s;
}

std::size_t count_crlf(std::string_view s) {
    std::size_t n = 0;
    for (std::size_t pos = s.find("\r\n"); pos != std::string_view::npos;
         pos = s.find("\r\n", pos + 2)) {
        ++n;
    }
    return n;
}

}  // namespace

TEST(Handler, PingRepliesPong) {
    std::string in = encode({"PING"});
    std::string out;
    Store store;
    EXPECT_TRUE(handle_input(in, out, store));
    EXPECT_EQ(out, "+PONG\r\n");
    EXPECT_TRUE(in.empty());
}

TEST(Handler, CommandNamesAreCaseInsensitive) {
    std::string in = encode({"ping"}) + encode({"PiNg"});
    std::string out;
    Store store;
    EXPECT_TRUE(handle_input(in, out, store));
    EXPECT_EQ(out, "+PONG\r\n+PONG\r\n");
}

TEST(Handler, PartialCommandStaysInBuffer) {
    const std::string cmd = encode({"PING"});
    std::string in = cmd.substr(0, 5);
    std::string out;
    Store store;

    EXPECT_TRUE(handle_input(in, out, store));
    EXPECT_EQ(out, "");
    EXPECT_EQ(in, cmd.substr(0, 5));  // untouched, waiting for the rest

    in += cmd.substr(5);
    EXPECT_TRUE(handle_input(in, out, store));
    EXPECT_EQ(out, "+PONG\r\n");
    EXPECT_TRUE(in.empty());
}

TEST(Handler, PipelinedCommandsAreAnsweredInOrder) {
    std::string in = encode({"PING"}) + encode({"ECHO", "a\r\nb"}) + encode({"PING"});
    std::string out;
    Store store;
    EXPECT_TRUE(handle_input(in, out, store));
    EXPECT_EQ(out, "+PONG\r\n$4\r\na\r\nb\r\n+PONG\r\n");
    EXPECT_TRUE(in.empty());
}

TEST(Handler, KeepsOnlyTheIncompleteTail) {
    const std::string tail = encode({"ECHO", "hello"}).substr(0, 9);
    std::string in = encode({"PING"}) + tail;
    std::string out;
    Store store;
    EXPECT_TRUE(handle_input(in, out, store));
    EXPECT_EQ(out, "+PONG\r\n");
    EXPECT_EQ(in, tail);
}

TEST(Handler, UnknownCommandIsAnError) {
    std::string in = encode({"FOO"});
    std::string out;
    Store store;
    EXPECT_TRUE(handle_input(in, out, store));  // unknown command: reply, keep connection
    EXPECT_EQ(out.rfind("-ERR", 0), 0u) << out;
    EXPECT_TRUE(in.empty());
}

TEST(Handler, EchoWithWrongNumberOfArgsIsAnError) {
    // "ECHO" alone must not read past the end of the argument list. A wrong
    // argument count is not a protocol error: the next command still runs.
    std::string in = encode({"ECHO"}) + encode({"ECHO", "a", "b"}) + encode({"PING"});
    std::string out;
    Store store;
    EXPECT_TRUE(handle_input(in, out, store));
    EXPECT_EQ(out.rfind("-ERR", 0), 0u) << out;
    EXPECT_EQ(count_crlf(out), 3u) << out;  // exactly one line per command
    const std::string pong = "+PONG\r\n";
    ASSERT_GE(out.size(), pong.size());
    EXPECT_EQ(out.substr(out.size() - pong.size()), pong);
    EXPECT_TRUE(in.empty());
}

TEST(Handler, EvilCommandNameCannotBreakReplyFraming) {
    // The error message quotes the command name. If the name contains CRLF
    // and is copied verbatim, the client would read the tail as an extra
    // "+OK" reply. The error must stay exactly one line.
    std::string in = encode({"FOO\r\n+OK"});
    std::string out;
    Store store;
    EXPECT_TRUE(handle_input(in, out, store));
    EXPECT_EQ(out.rfind("-ERR", 0), 0u) << out;
    EXPECT_EQ(count_crlf(out), 1u) << out;
    EXPECT_EQ(out.substr(out.size() - 2), "\r\n");
}

TEST(Handler, ProtocolErrorClosesConnection) {
    std::string in = "*x\r\n";
    std::string out;
    Store store;
    EXPECT_FALSE(handle_input(in, out, store));
    EXPECT_EQ(out.rfind("-ERR", 0), 0u) << out;
}

TEST(Handler, ManyPipelinedCommandsAreLinear) {
    // 500k PINGs already sitting in the buffer (~7 MB). Erasing the front of
    // `in` after EACH command moves the rest every time: ~500k * 3.5 MB = ~1.7 TB
    // of memmove. Walking with an offset and erasing once at the end moves
    // nothing. Measured on a Linux VM: correct version ~0.2 s, erase-per-command
    // version ~30 s.
    constexpr int kCommands = 500'000;
    const std::string ping = encode({"PING"});
    std::string in;
    in.reserve(ping.size() * kCommands);
    for (int i = 0; i < kCommands; ++i) in += ping;

    std::string out;
    Store store;
    const auto t0 = std::chrono::steady_clock::now();
    EXPECT_TRUE(handle_input(in, out, store));
    const double elapsed =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();

    EXPECT_TRUE(in.empty());
    EXPECT_EQ(out.size(), std::string("+PONG\r\n").size() * kCommands);
    EXPECT_LT(elapsed, 3.0) << kCommands << " commands took " << elapsed << " s";
}

TEST(Handler, LargeValueArrivingInSmallChunksIsLinear) {
    // ECHO <100 MB>, delivered 16 KB at a time. While the command is incomplete
    // nothing is consumed, so `in` must be left alone. Copying it on every call
    // (e.g. in = in.substr(0)) moves ~320 GB in total. Measured on a Mac at -O2:
    // erase version ~0.02 s, copying version ~46 s.
    constexpr std::size_t kValueSize = 100u * 1024 * 1024;
    constexpr std::size_t kChunk = 16 * 1024;

    // The last argument is already a bulk string, exactly what ECHO replies.
    const std::string reply =
        "$" + std::to_string(kValueSize) + "\r\n" + std::string(kValueSize, 'x') + "\r\n";
    const std::string message = "*2\r\n$4\r\nECHO\r\n" + reply;

    std::string in;
    std::string out;
    Store store;
    in.reserve(message.size());
    const auto t0 = std::chrono::steady_clock::now();
    for (std::size_t off = 0; off < message.size(); off += kChunk) {
        in.append(message, off, kChunk);
        ASSERT_TRUE(handle_input(in, out, store));
        // Give up early instead of running for a minute when it is quadratic.
        const double elapsed =
            std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
        ASSERT_LT(elapsed, 3.0) << "too slow after " << off + kChunk << " bytes";
    }
    EXPECT_TRUE(in.empty());
    EXPECT_TRUE(out == reply);  // not EXPECT_EQ: it would print 100 MB on failure
}

// ---------------------------------------------------------------------------
// PING with arguments
// ---------------------------------------------------------------------------

TEST(Handler, PingWithArgumentEchoesIt) {
    // Same as real Redis: PING takes zero or one argument.
    std::string in = encode({"PING", "hello"}) + encode({"PING", "a", "b"}) + encode({"PING"});
    std::string out;
    Store store;
    EXPECT_TRUE(handle_input(in, out, store));
    EXPECT_EQ(out.rfind("$5\r\nhello\r\n-ERR", 0), 0u) << out;
    EXPECT_EQ(count_crlf(out), 4u) << out;
}

// ---------------------------------------------------------------------------
// GET and SET
// ---------------------------------------------------------------------------

namespace {

// Runs one command in its own buffers, like a separate read from a client.
std::string run(Store& store, const std::vector<std::string_view>& args) {
    std::string in = encode(args);
    std::string out;
    EXPECT_TRUE(handle_input(in, out, store));
    EXPECT_TRUE(in.empty());
    return out;
}

bool is_one_line_error(std::string_view reply) {
    return reply.substr(0, 4) == "-ERR" && count_crlf(reply) == 1;
}

}  // namespace

TEST(Handler, SetThenGet) {
    Store store;
    EXPECT_EQ(run(store, {"SET", "foo", "bar"}), "+OK\r\n");
    EXPECT_EQ(run(store, {"GET", "foo"}), "$3\r\nbar\r\n");
    EXPECT_EQ(run(store, {"SET", "foo", "new value"}), "+OK\r\n");
    EXPECT_EQ(run(store, {"GET", "foo"}), "$9\r\nnew value\r\n");
}

TEST(Handler, GetOfMissingKeyIsANullBulkString) {
    Store store;
    EXPECT_EQ(run(store, {"GET", "nope"}), "$-1\r\n");
    // ...which is not the same as a key that holds an empty value.
    EXPECT_EQ(run(store, {"SET", "empty", ""}), "+OK\r\n");
    EXPECT_EQ(run(store, {"GET", "empty"}), "$0\r\n\r\n");
}

TEST(Handler, GetAndSetNamesAreCaseInsensitiveButKeysAreNot) {
    Store store;
    EXPECT_EQ(run(store, {"set", "Key", "v"}), "+OK\r\n");
    EXPECT_EQ(run(store, {"gEt", "Key"}), "$1\r\nv\r\n");
    EXPECT_EQ(run(store, {"GET", "key"}), "$-1\r\n");
}

TEST(Handler, ValuesAreBinarySafe) {
    Store store;
    const std::string value("a\r\n$-1\r\n\0b", 10);
    EXPECT_EQ(run(store, {"SET", "k", value}), "+OK\r\n");
    EXPECT_EQ(run(store, {"GET", "k"}), "$10\r\n" + value + "\r\n");
}

TEST(Handler, PipelinedGetSeesTheSetBeforeIt) {
    std::string in = encode({"GET", "k"}) + encode({"SET", "k", "1"}) + encode({"GET", "k"}) +
                     encode({"SET", "k", "2"}) + encode({"GET", "k"});
    std::string out;
    Store store;
    EXPECT_TRUE(handle_input(in, out, store));
    EXPECT_EQ(out, "$-1\r\n+OK\r\n$1\r\n1\r\n+OK\r\n$1\r\n2\r\n");
}

TEST(Handler, StoredValueSurvivesReuseOfTheInputBuffer) {
    // One connection, one `in`: the bytes of the SET are erased and overwritten
    // by the next request. The store must not point into them.
    const std::string value(1000, 'v');
    std::string in = encode({"SET", "k", value});
    in.reserve(8192);  // keep the same allocation for the next request
    std::string out;
    Store store;
    EXPECT_TRUE(handle_input(in, out, store));
    in += encode({"ECHO", std::string(4000, '#')});
    EXPECT_TRUE(handle_input(in, out, store));

    out.clear();
    in += encode({"GET", "k"});
    EXPECT_TRUE(handle_input(in, out, store));
    EXPECT_EQ(out, "$1000\r\n" + value + "\r\n");
}

TEST(Handler, GetAndSetCheckTheNumberOfArgs) {
    Store store;
    EXPECT_TRUE(is_one_line_error(run(store, {"GET"})));
    EXPECT_TRUE(is_one_line_error(run(store, {"GET", "a", "b"})));
    EXPECT_TRUE(is_one_line_error(run(store, {"SET"})));
    EXPECT_TRUE(is_one_line_error(run(store, {"SET", "k"})));
    EXPECT_TRUE(is_one_line_error(run(store, {"SET", "k", "v", "junk"})));
    EXPECT_EQ(run(store, {"GET", "k"}), "$-1\r\n");  // a rejected SET stores nothing
}

// ---------------------------------------------------------------------------
// DEL and EXISTS
// ---------------------------------------------------------------------------

TEST(Handler, DelRepliesWithTheNumberOfKeysRemoved) {
    Store store;
    run(store, {"SET", "a", "1"});
    run(store, {"SET", "b", "2"});
    run(store, {"SET", "c", "3"});
    EXPECT_EQ(run(store, {"DEL", "a", "nope", "b"}), ":2\r\n");
    EXPECT_EQ(run(store, {"GET", "a"}), "$-1\r\n");
    EXPECT_EQ(run(store, {"GET", "b"}), "$-1\r\n");
    EXPECT_EQ(run(store, {"GET", "c"}), "$1\r\n3\r\n");
    EXPECT_EQ(run(store, {"DEL", "a"}), ":0\r\n");  // nothing removed is not an error
}

TEST(Handler, ExistsRepliesWithTheNumberOfKeysFound) {
    Store store;
    run(store, {"SET", "a", "1"});
    run(store, {"SET", "empty", ""});
    EXPECT_EQ(run(store, {"EXISTS", "a"}), ":1\r\n");
    EXPECT_EQ(run(store, {"EXISTS", "nope"}), ":0\r\n");
    EXPECT_EQ(run(store, {"EXISTS", "a", "nope", "empty"}), ":2\r\n");
}

TEST(Handler, RepeatedKeysBehaveLikeRealRedis) {
    // EXISTS counts every mention; DEL can only remove a key once.
    Store store;
    run(store, {"SET", "a", "1"});
    EXPECT_EQ(run(store, {"EXISTS", "a", "a", "a"}), ":3\r\n");
    EXPECT_EQ(run(store, {"DEL", "a", "a", "a"}), ":1\r\n");
}

TEST(Handler, DelAndExistsNeedAtLeastOneKey) {
    Store store;
    EXPECT_TRUE(is_one_line_error(run(store, {"DEL"})));
    EXPECT_TRUE(is_one_line_error(run(store, {"EXISTS"})));
}

TEST(Handler, DelAndExistsNamesAreCaseInsensitive) {
    Store store;
    run(store, {"SET", "k", "v"});
    EXPECT_EQ(run(store, {"exists", "k"}), ":1\r\n");
    EXPECT_EQ(run(store, {"dEl", "k"}), ":1\r\n");
}

TEST(Handler, DelOfManyKeysRepliesWithAMultiDigitNumber) {
    constexpr int kKeys = 1000;
    Store store;
    std::string in = "*" + std::to_string(kKeys + 1) + "\r\n$3\r\nDEL\r\n";
    for (int i = 0; i < kKeys; ++i) {
        const std::string key = "key:" + std::to_string(i);
        store.set(key, "v");
        in += "$" + std::to_string(key.size()) + "\r\n" + key + "\r\n";
    }
    std::string out;
    EXPECT_TRUE(handle_input(in, out, store));
    EXPECT_EQ(out, ":1000\r\n");
    EXPECT_FALSE(store.exists("key:0"));
    EXPECT_FALSE(store.exists("key:999"));
}

TEST(Handler, PipelinedDelTakesEffectInOrder) {
    std::string in = encode({"SET", "k", "1"}) + encode({"DEL", "k"}) + encode({"EXISTS", "k"}) +
                     encode({"SET", "k", "2"}) + encode({"GET", "k"});
    std::string out;
    Store store;
    EXPECT_TRUE(handle_input(in, out, store));
    EXPECT_EQ(out, "+OK\r\n:1\r\n:0\r\n+OK\r\n$1\r\n2\r\n");
}

// ---------------------------------------------------------------------------
// INCR
// ---------------------------------------------------------------------------

TEST(Handler, IncrRepliesWithTheNewNumber) {
    Store store;
    EXPECT_EQ(run(store, {"INCR", "n"}), ":1\r\n");
    EXPECT_EQ(run(store, {"incr", "n"}), ":2\r\n");
    EXPECT_EQ(run(store, {"GET", "n"}), "$1\r\n2\r\n");
    run(store, {"SET", "n", "-5"});
    EXPECT_EQ(run(store, {"INCR", "n"}), ":-4\r\n");
    run(store, {"SET", "n", "9223372036854775806"});
    EXPECT_EQ(run(store, {"INCR", "n"}), ":9223372036854775807\r\n");
}

TEST(Handler, IncrErrorsUseTheSameTextAsRealRedis) {
    Store store;
    run(store, {"SET", "text", "hello"});
    EXPECT_EQ(run(store, {"INCR", "text"}), "-ERR value is not an integer or out of range\r\n");
    EXPECT_EQ(run(store, {"GET", "text"}), "$5\r\nhello\r\n");
    run(store, {"SET", "max", "9223372036854775807"});
    EXPECT_EQ(run(store, {"INCR", "max"}), "-ERR increment or decrement would overflow\r\n");
    EXPECT_EQ(run(store, {"GET", "max"}), "$19\r\n9223372036854775807\r\n");
}

TEST(Handler, IncrNeedsExactlyOneKey) {
    Store store;
    EXPECT_TRUE(is_one_line_error(run(store, {"INCR"})));
    EXPECT_TRUE(is_one_line_error(run(store, {"INCR", "a", "b"})));
    EXPECT_EQ(run(store, {"EXISTS", "a", "b"}), ":0\r\n");
}

TEST(Handler, PipelinedIncrsAddUp) {
    std::string in;
    std::string expected;
    for (int i = 1; i <= 1000; ++i) {
        in += encode({"INCR", "hits"});
        expected += ":" + std::to_string(i) + "\r\n";
    }
    std::string out;
    Store store;
    EXPECT_TRUE(handle_input(in, out, store));
    EXPECT_EQ(out, expected);
}

// ---------------------------------------------------------------------------
// EXPIRE and TTL. Every expected reply was checked against real Redis.
// ---------------------------------------------------------------------------

TEST(Handler, ExpireAndTtl) {
    FakeClock clock;
    Store store(clock.source());
    EXPECT_EQ(run(store, {"TTL", "k"}), ":-2\r\n");  // no such key
    EXPECT_EQ(run(store, {"EXPIRE", "k", "10"}), ":0\r\n");
    run(store, {"SET", "k", "v"});
    EXPECT_EQ(run(store, {"TTL", "k"}), ":-1\r\n");  // no expiry
    EXPECT_EQ(run(store, {"EXPIRE", "k", "10"}), ":1\r\n");
    EXPECT_EQ(run(store, {"ttl", "k"}), ":10\r\n");
    clock.advance(std::chrono::seconds(4));
    EXPECT_EQ(run(store, {"TTL", "k"}), ":6\r\n");
    EXPECT_EQ(run(store, {"GET", "k"}), "$1\r\nv\r\n");
    clock.advance(std::chrono::seconds(7));
    EXPECT_EQ(run(store, {"GET", "k"}), "$-1\r\n");
    EXPECT_EQ(run(store, {"TTL", "k"}), ":-2\r\n");
}

TEST(Handler, TtlRoundsToTheNearestSecond) {
    FakeClock clock;
    Store store(clock.source());
    run(store, {"SET", "k", "v"});
    run(store, {"EXPIRE", "k", "3"});
    clock.advance(std::chrono::milliseconds(300));  // 2700 ms left
    EXPECT_EQ(run(store, {"TTL", "k"}), ":3\r\n");
    clock.advance(std::chrono::milliseconds(400));  // 2300 ms left
    EXPECT_EQ(run(store, {"TTL", "k"}), ":2\r\n");
    clock.advance(std::chrono::milliseconds(2000));  // 300 ms left: alive, but 0
    EXPECT_EQ(run(store, {"TTL", "k"}), ":0\r\n");
    EXPECT_EQ(run(store, {"EXISTS", "k"}), ":1\r\n");
}

TEST(Handler, ExpireWithZeroOrNegativeTimeDeletesTheKey) {
    for (const std::string_view t : {"0", "-1", "-100"}) {
        FakeClock clock;
        Store store(clock.source());
        run(store, {"SET", "k", "v"});
        EXPECT_EQ(run(store, {"EXPIRE", "k", t}), ":1\r\n") << t;
        EXPECT_EQ(run(store, {"EXISTS", "k"}), ":0\r\n") << t;
        EXPECT_EQ(run(store, {"EXPIRE", "k", t}), ":0\r\n") << t;
    }
}

TEST(Handler, ExpireRefusesWhatIsNotAnInteger) {
    FakeClock clock;
    Store store(clock.source());
    run(store, {"SET", "k", "v"});
    for (const std::string_view t : {"abc", "", "1.5", "10x", " 5", "+5", "010", "9223372036854775808"}) {
        EXPECT_EQ(run(store, {"EXPIRE", "k", t}), "-ERR value is not an integer or out of range\r\n")
            << "'" << t << "'";
    }
    EXPECT_EQ(run(store, {"TTL", "k"}), ":-1\r\n");  // nothing changed
    // The number is checked even if the key doesn't exist.
    EXPECT_EQ(run(store, {"EXPIRE", "nope", "abc"}),
              "-ERR value is not an integer or out of range\r\n");
}

TEST(Handler, ExpireRefusesTimesThatDoNotFit) {
    // Valid 64-bit integers, but not once they are converted to milliseconds
    // and added to the current time.
    FakeClock clock;
    Store store(clock.source());
    run(store, {"SET", "k", "v"});
    for (const std::string_view t :
         {"9223372036854775807", "9223372036854775", "-9223372036854775808"}) {
        EXPECT_EQ(run(store, {"EXPIRE", "k", t}), "-ERR invalid expire time in 'expire' command\r\n")
            << t;
    }
    EXPECT_EQ(run(store, {"TTL", "k"}), ":-1\r\n");  // nothing changed
    // Very long is fine, as long as it fits (about 30,000 years).
    EXPECT_EQ(run(store, {"EXPIRE", "k", "1000000000000"}), ":1\r\n");
    EXPECT_EQ(run(store, {"TTL", "k"}), ":1000000000000\r\n");
}

TEST(Handler, ExpireAndTtlCheckTheNumberOfArgs) {
    Store store;
    EXPECT_TRUE(is_one_line_error(run(store, {"EXPIRE"})));
    EXPECT_TRUE(is_one_line_error(run(store, {"EXPIRE", "k"})));
    EXPECT_TRUE(is_one_line_error(run(store, {"EXPIRE", "k", "1", "2"})));
    EXPECT_TRUE(is_one_line_error(run(store, {"TTL"})));
    EXPECT_TRUE(is_one_line_error(run(store, {"TTL", "a", "b"})));
}

TEST(Handler, SetClearsTheExpiryButIncrKeepsIt) {
    FakeClock clock;
    Store store(clock.source());
    std::string in = encode({"SET", "n", "1"}) + encode({"EXPIRE", "n", "100"}) +
                     encode({"INCR", "n"}) + encode({"TTL", "n"}) + encode({"SET", "n", "1"}) +
                     encode({"TTL", "n"});
    std::string out;
    EXPECT_TRUE(handle_input(in, out, store));
    EXPECT_EQ(out, "+OK\r\n:1\r\n:2\r\n:100\r\n+OK\r\n:-1\r\n");
}

// ---------------------------------------------------------------------------
// SET with EX and PX. Every expected reply was checked against real Redis.
// ---------------------------------------------------------------------------

TEST(Handler, SetWithExExpiresAfterThatManySeconds) {
    FakeClock clock;
    Store store(clock.source());
    EXPECT_EQ(run(store, {"SET", "k", "v", "EX", "10"}), "+OK\r\n");
    EXPECT_EQ(run(store, {"TTL", "k"}), ":10\r\n");
    clock.advance(std::chrono::milliseconds(9'999));
    EXPECT_EQ(run(store, {"GET", "k"}), "$1\r\nv\r\n");
    clock.advance(std::chrono::milliseconds(2));
    EXPECT_EQ(run(store, {"GET", "k"}), "$-1\r\n");
}

TEST(Handler, SetWithPxExpiresAfterThatManyMilliseconds) {
    FakeClock clock;
    Store store(clock.source());
    EXPECT_EQ(run(store, {"SET", "k", "v", "PX", "1500"}), "+OK\r\n");
    clock.advance(std::chrono::milliseconds(1'499));
    EXPECT_EQ(run(store, {"GET", "k"}), "$1\r\nv\r\n");
    clock.advance(std::chrono::milliseconds(2));
    EXPECT_EQ(run(store, {"GET", "k"}), "$-1\r\n");
}

TEST(Handler, SetOptionsIgnoreCase) {
    FakeClock clock;
    Store store(clock.source());
    EXPECT_EQ(run(store, {"SET", "k", "v", "ex", "10"}), "+OK\r\n");
    EXPECT_EQ(run(store, {"TTL", "k"}), ":10\r\n");
    EXPECT_EQ(run(store, {"SET", "k", "v", "Px", "20000"}), "+OK\r\n");
    EXPECT_EQ(run(store, {"TTL", "k"}), ":20\r\n");
}

TEST(Handler, EverySetReplacesTheValueAndTheExpiry) {
    FakeClock clock;
    Store store(clock.source());
    run(store, {"SET", "k", "1", "EX", "100"});
    EXPECT_EQ(run(store, {"SET", "k", "2", "EX", "10"}), "+OK\r\n");
    EXPECT_EQ(run(store, {"GET", "k"}), "$1\r\n2\r\n");
    EXPECT_EQ(run(store, {"TTL", "k"}), ":10\r\n");
    EXPECT_EQ(run(store, {"INCR", "k"}), ":3\r\n");
    EXPECT_EQ(run(store, {"TTL", "k"}), ":10\r\n");
    EXPECT_EQ(run(store, {"SET", "k", "4"}), "+OK\r\n");
    EXPECT_EQ(run(store, {"TTL", "k"}), ":-1\r\n");
}

TEST(Handler, SetWithAVeryLongExpiry) {
    FakeClock clock;
    Store store(clock.source());
    EXPECT_EQ(run(store, {"SET", "k", "v", "EX", "1000000000000"}), "+OK\r\n");
    EXPECT_EQ(run(store, {"TTL", "k"}), ":1000000000000\r\n");
    EXPECT_EQ(run(store, {"SET", "k", "v", "PX", "1000000000000000"}), "+OK\r\n");
    EXPECT_EQ(run(store, {"TTL", "k"}), ":1000000000000\r\n");
}

TEST(Handler, SetTreatsOptionNamesAsDataBeforeTheOptions) {
    FakeClock clock;
    Store store(clock.source());
    EXPECT_EQ(run(store, {"SET", "EX", "v", "EX", "10"}), "+OK\r\n");  // key "EX"
    EXPECT_EQ(run(store, {"GET", "EX"}), "$1\r\nv\r\n");
    EXPECT_EQ(run(store, {"SET", "k", "PX"}), "+OK\r\n");  // value "PX"
    EXPECT_EQ(run(store, {"GET", "k"}), "$2\r\nPX\r\n");
}

TEST(Handler, SetWithABadOptionChangesNothing) {
    const std::string syntax = "-ERR syntax error\r\n";
    const std::string not_int = "-ERR value is not an integer or out of range\r\n";
    const std::string bad_time = "-ERR invalid expire time in 'set' command\r\n";
    const struct {
        std::vector<std::string_view> options;  // what comes after SET k new
        std::string reply;
    } cases[] = {
        {{"EX"}, syntax},  // no number
        {{"PX"}, syntax},
        {{"FOO"}, syntax},
        {{"FOO", "10"}, syntax},
        {{"10", "EX"}, syntax},
        {{"EX", "10", "FOO"}, syntax},
        {{"EX", "10", "PX", "10"}, syntax},       // one or the other
        {{"EX", "abc", "FOO"}, syntax},           // syntax is checked before the number
        {{"EX", "abc"}, not_int},
        {{"PX", "abc"}, not_int},
        {{"EX", ""}, not_int},
        {{"EX", "010"}, not_int},
        {{"PX", "+5"}, not_int},
        {{"EX", "1.5"}, not_int},
        {{"EX", "PX"}, not_int},
        {{"EX", "9223372036854775808"}, not_int},
        {{"EX", "0"}, bad_time},                  // unlike EXPIRE, which deletes the key
        {{"EX", "-1"}, bad_time},
        {{"PX", "0"}, bad_time},
        {{"PX", "-1"}, bad_time},
        {{"EX", "9223372036854775"}, bad_time},   // does not fit once it's a time
        {{"EX", "9223372036854775807"}, bad_time},
        {{"PX", "9223372036854775807"}, bad_time},
        {{"EX", "-9223372036854775808"}, bad_time},
        {{"PX", "-9223372036854775808"}, bad_time},
    };
    for (const auto& c : cases) {
        std::string shown = "SET k new";
        for (const std::string_view o : c.options) shown += " '" + std::string(o) + "'";
        SCOPED_TRACE(shown);
        FakeClock clock;
        Store store(clock.source());
        run(store, {"SET", "k", "old"});
        run(store, {"EXPIRE", "k", "500"});

        std::vector<std::string_view> args = {"SET", "k", "new"};
        args.insert(args.end(), c.options.begin(), c.options.end());
        EXPECT_EQ(run(store, args), c.reply);
        EXPECT_EQ(run(store, {"GET", "k"}), "$3\r\nold\r\n");
        EXPECT_EQ(run(store, {"TTL", "k"}), ":500\r\n");

        args[1] = "missing";
        EXPECT_EQ(run(store, args), c.reply);
        EXPECT_EQ(run(store, {"EXISTS", "missing"}), ":0\r\n");
    }
}
