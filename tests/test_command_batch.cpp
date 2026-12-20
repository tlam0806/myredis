// Tests for CommandBatch (server/command_batch.hpp) and InputHandler
// (server/handler.hpp).
//
// CommandBatch must answer exactly as running execute() on each command in
// turn; InputHandler exactly as handle_input, which parses and runs one command
// at a time. Those simple versions are the references here. Prefetching only
// changes the time, so these tests can't see whether it happens: the benchmark
// does.

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <random>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "fake_clock.hpp"
#include "server/command_batch.hpp"
#include "server/handler.hpp"

using myredis::CommandBatch;
using myredis::execute;
using myredis::handle_input;
using myredis::InputHandler;
using myredis::Store;

namespace {

constexpr std::size_t kGroup = CommandBatch::kGroupSize;

using Words = std::vector<std::string>;

// Commands as CommandBatch gets them: views into strings this object owns.
struct Commands {
    std::vector<Words> owned;
    std::vector<CommandBatch::Command> views;

    void add(Words words) {
        owned.push_back(std::move(words));
    }
    // Call after the last add(): `owned` doesn't move any more.
    std::span<const CommandBatch::Command> span() {
        views.clear();
        for (const Words& w : owned) views.emplace_back(w.begin(), w.end());
        return views;
    }
};

// A store with a clock the test moves by hand, one per side of a comparison.
struct Side {
    FakeClock clock;
    Store store{clock.source()};
    std::string in;
    std::string out;
};

// Runs `commands` on both sides, the reference one command at a time, and
// checks the replies agree.
void run_both(Side& ref, Side& got, CommandBatch& batch, std::span<const CommandBatch::Command> commands) {
    for (const auto& c : commands) execute(c, ref.out, ref.store);
    batch.run(commands, got.out, got.store);
    ASSERT_EQ(got.out, ref.out);
}

std::string encode(const Words& args) {
    std::string s = "*" + std::to_string(args.size()) + "\r\n";
    for (const std::string& a : args) {
        s += "$" + std::to_string(a.size()) + "\r\n";
        s += a;
        s += "\r\n";
    }
    return s;
}

// Feeds `bytes` to both sides as one read, the reference through handle_input,
// and checks they agree.
void feed(Side& ref, Side& got, InputHandler& handler, std::string_view bytes) {
    ref.in += bytes;
    got.in += bytes;
    const bool ref_ok = handle_input(ref.in, ref.out, ref.store);
    const bool got_ok = handler.handle(got.in, got.out, got.store);
    ASSERT_EQ(got_ok, ref_ok);
    ASSERT_EQ(got.out, ref.out);
    if (ref_ok) {  // after a protocol error the connection closes: `in` doesn't matter
        ASSERT_EQ(got.in, ref.in) << "the unconsumed bytes must stay in `in`, and only them";
    }
}

// What GET answers for each of `keys`.
std::string read_back(Store& store, const std::vector<std::string>& keys) {
    std::string out;
    for (const std::string& k : keys) execute({"GET", k}, out, store);
    return out;
}

// A random command on `key_space` keys, or one with no key, or an error.
Words random_command(std::mt19937& rng, int key_space) {
    auto pick = [&](int n) { return static_cast<int>(rng() % static_cast<unsigned>(n)); };
    auto key = [&] { return "key:" + std::to_string(pick(key_space)); };
    switch (pick(12)) {
        case 0: case 1: case 2: return {"GET", key()};
        case 3: case 4: return {"SET", key(), std::to_string(pick(1000))};
        case 5: return {"DEL", key(), key()};
        case 6: return {"EXISTS", key()};
        case 7: return {"INCR", key()};
        case 8: return {"EXPIRE", key(), std::to_string(pick(3) - 1)};
        case 9: return {"TTL", key()};
        case 10: return {"SET", key(), "v", "EX", "1"};
        default: return pick(2) ? Words{"PING"} : Words{"gEt", key(), "extra"};
    }
}

}  // namespace

// ---------------------------------------------------------------------------
// CommandBatch: runs parsed commands
// ---------------------------------------------------------------------------

TEST(CommandBatch, NoCommandsDoNothing) {
    Side got;
    CommandBatch batch;
    batch.run({}, got.out, got.store);
    EXPECT_TRUE(got.out.empty());
    EXPECT_EQ(got.store.size(), 0u);
}

TEST(CommandBatch, AnswersEveryCommandInOrder) {
    Side got;
    CommandBatch batch;
    Commands c;
    c.add({"SET", "a", "1"});
    c.add({"GET", "a"});
    c.add({"PING"});
    c.add({"GET", "missing"});
    batch.run(c.span(), got.out, got.store);
    EXPECT_EQ(got.out, "+OK\r\n$1\r\n1\r\n+PONG\r\n$-1\r\n");
}

TEST(CommandBatch, AppendsToWhatIsAlreadyInTheOutput) {
    Side got;
    CommandBatch batch;
    got.out = "earlier replies\r\n";
    Commands c;
    c.add({"PING"});
    batch.run(c.span(), got.out, got.store);
    EXPECT_EQ(got.out, "earlier replies\r\n+PONG\r\n");
}

// Every number of commands around kGroupSize: a group that is full, one short,
// one over, several groups, and a partial last group.
TEST(CommandBatch, AnswersLikeExecuteWhateverTheNumberOfCommands) {
    const std::size_t counts[] = {1, 2, kGroup - 1, kGroup, kGroup + 1, 2 * kGroup,
                                  2 * kGroup + 1, 3 * kGroup - 1, 100, 1000};
    const std::vector<std::string> keys = {"k0", "k1", "k2", "k3", "k4", "k5", "k6"};
    for (std::size_t n : counts) {
        SCOPED_TRACE(std::to_string(n) + " commands");
        Side ref, got;
        CommandBatch batch;
        Commands c;
        for (std::size_t i = 0; i < n; ++i) {
            const std::string& key = keys[i % keys.size()];
            if (i % 3 == 0) {
                c.add({"SET", key, std::to_string(i)});
            } else {
                c.add({"GET", key});
            }
        }
        ASSERT_NO_FATAL_FAILURE(run_both(ref, got, batch, c.span()));
        EXPECT_EQ(read_back(got.store, keys), read_back(ref.store, keys));
    }
}

// The prefetches of a group happen before any of its commands runs, but each
// command must still see the effect of every command before it.
TEST(CommandBatch, ACommandSeesEveryEarlierCommandOfItsGroup) {
    Side got;
    CommandBatch batch;
    Commands c;
    for (Words w : std::vector<Words>{
             {"GET", "k"},  {"SET", "k", "5"}, {"GET", "k"}, {"INCR", "k"},
             {"GET", "k"},  {"DEL", "k"},      {"GET", "k"}, {"EXISTS", "k"},
             {"INCR", "k"}, {"SET", "k", "x"}, {"GET", "k"}, {"DEL", "k", "k"},
             {"GET", "k"},  {"SET", "j", "y"}, {"EXISTS", "j"},
         }) {
        c.add(std::move(w));
    }
    batch.run(c.span(), got.out, got.store);
    EXPECT_EQ(got.out,
              "$-1\r\n+OK\r\n$1\r\n5\r\n:6\r\n"
              "$1\r\n6\r\n:1\r\n$-1\r\n:0\r\n"
              ":1\r\n+OK\r\n$1\r\nx\r\n:1\r\n"
              "$-1\r\n+OK\r\n:1\r\n");
}

TEST(CommandBatch, CommandsWithoutAKeyAndErrorsAnswerAsUsual) {
    Side ref, got;
    CommandBatch batch;
    Commands c;
    for (int round = 0; round < 3; ++round) {
        c.add({"PING"});
        c.add({"PING", "hello"});
        c.add({"ECHO", "x"});
        c.add({"NOSUCHCOMMAND", "k"});
        c.add({"GET"});            // wrong number of arguments
        c.add({"GET", "a", "b"});  // wrong number of arguments
        c.add({"get", ""});        // empty key, lower case
        c.add({"SET", "", "empty key"});
        c.add({"GET", ""});
        c.add({"EXPIRE", "", "notanumber"});
    }
    ASSERT_NO_FATAL_FAILURE(run_both(ref, got, batch, c.span()));
}

// Enough new keys to go through several migrations of the table, so the
// prefetches run while keys are spread over two tables.
TEST(CommandBatch, AnswersLikeExecuteThroughMigrations) {
    Side ref, got;
    CommandBatch batch;
    constexpr int kKeys = 100'000;
    std::vector<std::string> keys;
    for (int k = 0; k < kKeys; ++k) keys.push_back("key:" + std::to_string(k));
    for (int first = 0; first < kKeys; first += 100) {
        Commands c;
        for (int k = first; k < first + 100; ++k) {
            c.add({"SET", keys[k], std::to_string(k)});
            c.add({"GET", keys[(k * 7919) % (k + 1)]});
        }
        ASSERT_NO_FATAL_FAILURE(run_both(ref, got, batch, c.span())) << "starting at key " << first;
    }
    EXPECT_EQ(got.store.size(), static_cast<std::size_t>(kKeys));
    EXPECT_EQ(read_back(got.store, keys), read_back(ref.store, keys));
}

TEST(CommandBatch, ExpiredKeysLookMissing) {
    Side ref, got;
    CommandBatch batch;
    Commands set;
    for (int i = 0; i < 40; ++i) {
        set.add({"SET", "k" + std::to_string(i), "v", "PX", std::to_string(i % 2 ? 100 : 100'000)});
    }
    ASSERT_NO_FATAL_FAILURE(run_both(ref, got, batch, set.span()));
    ref.clock.advance(std::chrono::seconds(1));
    got.clock.advance(std::chrono::seconds(1));
    Commands read;
    for (int i = 0; i < 40; ++i) read.add({"GET", "k" + std::to_string(i)});
    for (int i = 0; i < 40; ++i) read.add({"TTL", "k" + std::to_string(i)});
    ASSERT_NO_FATAL_FAILURE(run_both(ref, got, batch, read.span()));
}

// Random commands on a few keys or many, run in calls of random sizes on one
// CommandBatch, with time passing between calls.
TEST(CommandBatch, RandomCommandsAnswerLikeExecute) {
    for (unsigned seed = 1; seed <= 20; ++seed) {
        SCOPED_TRACE("seed " + std::to_string(seed));
        std::mt19937 rng(seed);
        const int key_space = seed % 2 ? 20 : 3000;
        Side ref, got;
        CommandBatch batch;
        for (int call = 0; call < 60; ++call) {
            Commands c;
            const int n = static_cast<int>(rng() % 120);
            for (int i = 0; i < n; ++i) c.add(random_command(rng, key_space));
            ASSERT_NO_FATAL_FAILURE(run_both(ref, got, batch, c.span())) << "call " << call;
            if (rng() % 4 == 0) {
                const std::chrono::milliseconds d(rng() % 1500);
                ref.clock.advance(d);
                got.clock.advance(d);
            }
        }
    }
}

// ---------------------------------------------------------------------------
// InputHandler: parses a connection's input, then runs it with a CommandBatch
// ---------------------------------------------------------------------------

TEST(InputHandler, EmptyInputDoesNothing) {
    Side got;
    InputHandler handler;
    EXPECT_TRUE(handler.handle(got.in, got.out, got.store));
    EXPECT_TRUE(got.out.empty());
    EXPECT_TRUE(got.in.empty());
}

TEST(InputHandler, AnswersEveryCommandAndConsumesIt) {
    Side got;
    InputHandler handler;
    got.in = encode({"SET", "a", "1"}) + encode({"GET", "a"}) + encode({"PING"});
    EXPECT_TRUE(handler.handle(got.in, got.out, got.store));
    EXPECT_EQ(got.out, "+OK\r\n$1\r\n1\r\n+PONG\r\n");
    EXPECT_TRUE(got.in.empty());
}

TEST(InputHandler, AnswersLikeHandleInputForManyCommandsInOneRead) {
    for (std::size_t n : {std::size_t{1}, kGroup, kGroup + 1, std::size_t{1000}}) {
        SCOPED_TRACE(std::to_string(n) + " commands in one read");
        Side ref, got;
        InputHandler handler;
        std::string bytes;
        for (std::size_t i = 0; i < n; ++i) {
            const std::string key = "k" + std::to_string(i % 7);
            bytes += i % 3 == 0 ? encode({"SET", key, std::to_string(i)}) : encode({"GET", key});
        }
        ASSERT_NO_FATAL_FAILURE(feed(ref, got, handler, bytes));
    }
}

TEST(InputHandler, LeavesAnIncompleteCommandInTheBuffer) {
    InputHandler handler;
    std::string bytes;
    for (int i = 0; i < 20; ++i) bytes += encode({"SET", "k" + std::to_string(i), "v"});
    const std::string last = encode({"GET", "k3"});
    for (std::size_t cut = 1; cut < last.size(); cut += 3) {
        SCOPED_TRACE("the last command cut after " + std::to_string(cut) + " bytes");
        Side ref, got;
        ASSERT_NO_FATAL_FAILURE(feed(ref, got, handler, bytes + last.substr(0, cut)));
        EXPECT_EQ(got.in, last.substr(0, cut));
        ASSERT_NO_FATAL_FAILURE(feed(ref, got, handler, last.substr(cut)));
        EXPECT_TRUE(got.in.empty());
    }
}

TEST(InputHandler, RunsTheCommandsBeforeAProtocolErrorThenStops) {
    for (std::size_t before : {std::size_t{0}, std::size_t{1}, kGroup - 1, kGroup, kGroup + 3}) {
        SCOPED_TRACE(std::to_string(before) + " good commands before the error");
        Side ref, got;
        InputHandler handler;
        std::string bytes;
        for (std::size_t i = 0; i < before; ++i) bytes += encode({"SET", "k" + std::to_string(i), "v"});
        bytes += "*1\r\n$x\r\n";  // not a length
        bytes += encode({"SET", "after", "v"});
        ASSERT_NO_FATAL_FAILURE(feed(ref, got, handler, bytes));
        EXPECT_NE(got.out.find("-ERR"), std::string::npos);
        EXPECT_EQ(read_back(got.store, {"k0", "after"}), read_back(ref.store, {"k0", "after"}));
    }
}

// One InputHandler serves every connection of a server: what one call parsed
// must not leak into the next call, on another connection's buffer.
TEST(InputHandler, OneObjectServesSeveralConnections) {
    Side ref_a, got_a, ref_b, got_b;
    InputHandler handler;
    std::string a, b;
    for (int i = 0; i < 50; ++i) {
        a += encode({"SET", "a" + std::to_string(i), "va"});
        b += encode({"GET", "b" + std::to_string(i % 5)});
        b += encode({"SET", "b" + std::to_string(i), "vb"});
    }
    // Reads that end in the middle of a command, alternating connections.
    for (std::size_t pos_a = 0, pos_b = 0; pos_a < a.size() || pos_b < b.size();) {
        const std::size_t na = std::min<std::size_t>(37, a.size() - pos_a);
        ASSERT_NO_FATAL_FAILURE(feed(ref_a, got_a, handler, std::string_view(a).substr(pos_a, na)));
        pos_a += na;
        const std::size_t nb = std::min<std::size_t>(101, b.size() - pos_b);
        ASSERT_NO_FATAL_FAILURE(feed(ref_b, got_b, handler, std::string_view(b).substr(pos_b, nb)));
        pos_b += nb;
    }
    EXPECT_TRUE(got_a.in.empty());
    EXPECT_TRUE(got_b.in.empty());
}

// Random commands split into reads of random sizes, so reads end anywhere:
// inside a command, at a group boundary, or not.
TEST(InputHandler, RandomStreamsAnswerLikeHandleInput) {
    for (unsigned seed = 1; seed <= 20; ++seed) {
        SCOPED_TRACE("seed " + std::to_string(seed));
        std::mt19937 rng(seed);
        std::string stream;
        for (int i = 0; i < 3000; ++i) stream += encode(random_command(rng, seed % 2 ? 20 : 3000));

        Side ref, got;
        InputHandler handler;
        for (std::size_t pos = 0; pos < stream.size();) {
            const std::size_t n = std::min<std::size_t>(1 + rng() % 3000, stream.size() - pos);
            ASSERT_NO_FATAL_FAILURE(feed(ref, got, handler, std::string_view(stream).substr(pos, n)))
                << "read at byte " << pos;
            pos += n;
            if (rng() % 4 == 0) {  // time passes between reads
                const std::chrono::milliseconds d(rng() % 1500);
                ref.clock.advance(d);
                got.clock.advance(d);
            }
        }
        EXPECT_TRUE(got.in.empty());
    }
}
