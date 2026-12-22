// Tests for ClientThread (server/client_thread.hpp) and shard_of.
//
// A Cluster runs real shard threads and client threads, wired as the server
// will wire them. A test talks RESP to it through a socketpair: one end is
// handed to a client thread, the test reads and writes the other.
//
// The expected bytes come from handle_input (server/handler.hpp) on a single
// Store: one connection's output must be exactly what the single-threaded
// server would send it.

#include <gtest/gtest.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <initializer_list>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "server/client_thread.hpp"
#include "server/handler.hpp"
#include "server/shard.hpp"

using myredis::ClientThread;
using myredis::handle_input;
using myredis::kCrossShardError;
using myredis::Shard;
using myredis::shard_of;
using myredis::Store;

namespace {

// A write to a closed socket must fail with EPIPE, not kill the test binary.
[[maybe_unused]] const auto kIgnoreSigpipe = std::signal(SIGPIPE, SIG_IGN);

using namespace std::chrono_literals;

// ---- RESP helpers ----------------------------------------------------------

std::string command(std::initializer_list<std::string_view> args) {
    std::string out = "*" + std::to_string(args.size()) + "\r\n";
    for (std::string_view a : args) {
        out += "$" + std::to_string(a.size()) + "\r\n";
        out += a;
        out += "\r\n";
    }
    return out;
}

// What the single-threaded server sends back for `input`, on a fresh store.
std::string reference(std::string input) {
    Store store;
    std::string out;
    handle_input(input, out, store);
    return out;
}

// A mixed pipeline over a few keys: hits, misses, errors, wrong arities,
// commands with no key. Deterministic.
std::string mixed_pipeline(std::string_view prefix, int count) {
    std::string in;
    for (int i = 0; i < count; ++i) {
        const std::string k = std::string(prefix) + "k" + std::to_string(i % 37);
        const std::string n = std::string(prefix) + "n" + std::to_string(i % 11);
        switch (i % 13) {
            case 0: in += command({"SET", k, "v" + std::to_string(i)}); break;
            case 1: in += command({"GET", k}); break;
            case 2: in += command({"INCR", n}); break;
            case 3: in += command({"DEL", k}); break;
            case 4: in += command({"EXISTS", k}); break;
            case 5: in += command({"EXPIRE", k, "100"}); break;
            case 6: in += command({"TTL", k}); break;
            case 7: in += command({"ECHO", "hello"}); break;
            case 8: in += command({"PING"}); break;
            case 9: in += command({"NOSUCHCOMMAND", k}); break;
            case 10: in += command({"GET"}); break;
            case 11: in += command({"INCR", k}); break;  // not a number, or missing
            case 12: in += command({"SET", k, "x", "EX", "50"}); break;
        }
    }
    return in;
}

// ---- socket helpers ---------------------------------------------------------

// Writes all of `data`, blocking. Stops early if the peer is gone.
void send_all(int fd, std::string_view data, std::size_t chunk = 1 << 20) {
    while (!data.empty()) {
        const std::size_t len = std::min(chunk, data.size());
        const ssize_t n = ::write(fd, data.data(), len);
        if (n <= 0) return;
        data.remove_prefix(static_cast<std::size_t>(n));
        if (chunk < 64) std::this_thread::yield();  // let reads split commands
    }
}

// Reads until `size` bytes have arrived, EOF, or nothing came for `idle`.
std::string read_bytes(int fd, std::size_t size, std::chrono::milliseconds idle = 3s) {
    std::string out;
    char buf[64 * 1024];
    while (out.size() < size) {
        pollfd p{.fd = fd, .events = POLLIN, .revents = 0};
        if (::poll(&p, 1, static_cast<int>(idle.count())) <= 0) break;
        const ssize_t n = ::read(fd, buf, sizeof buf);
        if (n <= 0) break;
        out.append(buf, static_cast<std::size_t>(n));
    }
    return out;
}

// True if the peer closed the connection (EOF) within `limit`, with no more
// bytes before it.
bool closed_without_more_bytes(int fd, std::chrono::milliseconds limit = 3s) {
    pollfd p{.fd = fd, .events = POLLIN, .revents = 0};
    if (::poll(&p, 1, static_cast<int>(limit.count())) <= 0) return false;
    char c;
    return ::read(fd, &c, 1) == 0;
}

// True if nothing at all arrives within `limit`.
bool silent_for(int fd, std::chrono::milliseconds limit) {
    pollfd p{.fd = fd, .events = POLLIN, .revents = 0};
    return ::poll(&p, 1, static_cast<int>(limit.count())) == 0;
}

// Sends `input` from another thread while this one reads, as a real client
// does: a server that stops reading while its replies are stuck must not
// deadlock the test. Returns what came back, `expected_size` bytes at most.
std::string exchange(int fd, const std::string& input, std::size_t expected_size,
                     std::size_t chunk = 1 << 20) {
    std::thread writer([&] { send_all(fd, input, chunk); });
    std::string got = read_bytes(fd, expected_size);
    writer.join();
    return got;
}

// Like EXPECT_EQ for long replies, but says where they differ instead of
// printing both in full.
testing::AssertionResult same_bytes(const std::string& got, const std::string& expected) {
    if (got == expected) return testing::AssertionSuccess();
    std::size_t i = 0;
    while (i < got.size() && i < expected.size() && got[i] == expected[i]) ++i;
    auto result = testing::AssertionFailure()
                  << "got " << got.size() << " of " << expected.size() << " bytes; ";
    if (i == got.size()) return result << "correct so far, but the rest never came";
    return result << "first difference at byte " << i << ":\n  got      "
                  << testing::PrintToString(got.substr(i, 40)) << "\n  expected "
                  << testing::PrintToString(expected.substr(i, 40));
}

// ---- the cluster -------------------------------------------------------------

// Shard threads and client threads, wired as the server will wire them.
class Cluster {
public:
    enum class Shards { kRunning, kNotStarted };

    // With kNotStarted, requests pile up in the queues until start_shards().
    Cluster(std::size_t shard_count, std::size_t client_count,
            Shards shards = Shards::kRunning) {
        std::vector<Shard*> shard_ptrs;
        for (std::size_t s = 0; s < shard_count; ++s) {
            shards_.push_back(std::make_unique<Shard>(client_count));
            shard_ptrs.push_back(shards_.back().get());
        }
        for (std::size_t c = 0; c < client_count; ++c) {
            clients_.push_back(std::make_unique<ClientThread>(c, shard_ptrs));
        }
        for (auto& shard : shards_) {
            for (std::size_t c = 0; c < client_count; ++c) {
                shard->lane(c).on_reply = [client = clients_[c].get()] { client->wake(); };
            }
        }
        if (shards == Shards::kRunning) start_shards();
        for (auto& client : clients_) start([c = client.get()] { c->run(); });
    }

    // Stops the client threads first (they push to the shards), then the
    // shards. A thread that doesn't return would hang the whole test binary:
    // give up loudly instead.
    ~Cluster() {
        for (auto& c : clients_) c->stop();
        for (auto& s : shards_) s->stop();
        const auto deadline = std::chrono::steady_clock::now() + 5s;
        while (done_count() < threads_.size() && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(1ms);
        }
        if (done_count() < threads_.size()) {
            std::fprintf(stderr, "Cluster: a thread's run() didn't return after stop()\n");
            std::fflush(stderr);
            std::abort();
        }
        for (auto& t : threads_) t.join();
    }

    void start_shards() {
        for (auto& shard : shards_) start([s = shard.get()] { s->run(); });
    }

    // A new connection handed to client thread `client`; returns the test's end.
    int connect(std::size_t client = 0) {
        int fds[2];
        EXPECT_EQ(::socketpair(AF_UNIX, SOCK_STREAM, 0, fds), 0);
        const int flags = ::fcntl(fds[0], F_GETFL);
        ::fcntl(fds[0], F_SETFL, flags | O_NONBLOCK);
        EXPECT_TRUE(clients_[client]->add_connection(fds[0]));
        // A server that stops reading must fail the test, not block its
        // writer forever.
        timeval tv{.tv_sec = 5, .tv_usec = 0};
        ::setsockopt(fds[1], SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
        return fds[1];
    }

    // Whether every thread is still running (none returned before stop()).
    bool all_running() const { return done_count() == 0; }

private:
    template <typename F>
    void start(F body) {
        auto done = std::make_shared<std::atomic<bool>>(false);
        done_.push_back(done);
        threads_.emplace_back([body, done] {
            body();
            done->store(true);
        });
    }
    std::size_t done_count() const {
        std::size_t n = 0;
        for (const auto& d : done_) n += d->load();
        return n;
    }

    std::vector<std::unique_ptr<Shard>> shards_;
    std::vector<std::unique_ptr<ClientThread>> clients_;
    std::vector<std::shared_ptr<std::atomic<bool>>> done_;
    std::vector<std::thread> threads_;
};

// Closes the test's end of a connection when the test ends. Not copyable: a
// copy would close the same fd twice.
struct Fd {
    int fd;
    Fd(int f) : fd(f) {}
    Fd(const Fd&) = delete;
    Fd& operator=(const Fd&) = delete;
    ~Fd() { ::close(fd); }
    operator int() const { return fd; }
};

// Two keys on different shards, and a third on the first one's shard.
struct KeysByShard {
    std::string a, b, same_as_a;
};
KeysByShard keys_for(std::size_t shard_count) {
    KeysByShard k{"key:0", "", ""};
    const std::size_t sa = shard_of(k.a, shard_count);
    for (int i = 1; i < 10'000 && (k.b.empty() || k.same_as_a.empty()); ++i) {
        std::string key = "key:" + std::to_string(i);
        const std::size_t s = shard_of(key, shard_count);
        if (s != sa && k.b.empty()) k.b = key;
        if (s == sa && k.same_as_a.empty()) k.same_as_a = key;
    }
    return k;
}

}  // namespace

// ---- shard_of ----------------------------------------------------------------

TEST(ShardOf, IsInRangeAndDeterministic) {
    for (std::size_t shards : {1u, 2u, 3u, 4u, 7u}) {
        for (int i = 0; i < 1000; ++i) {
            const std::string key = "key:" + std::to_string(i);
            const std::size_t s = shard_of(key, shards);
            EXPECT_LT(s, shards);
            EXPECT_EQ(shard_of(key, shards), s);
        }
    }
    EXPECT_LT(shard_of("", 4), 4u);
}

TEST(ShardOf, SpreadsKeysEvenly) {
    for (std::size_t shards : {2u, 3u, 4u, 8u}) {
        SCOPED_TRACE("shards: " + std::to_string(shards));
        constexpr int kKeys = 100'000;
        std::vector<int> count(shards, 0);
        for (int i = 0; i < kKeys; ++i) ++count[shard_of("key:" + std::to_string(i), shards)];
        const double even = static_cast<double>(kKeys) / static_cast<double>(shards);
        for (std::size_t s = 0; s < shards; ++s) {
            EXPECT_GT(count[s], 0.9 * even) << "shard " << s;
            EXPECT_LT(count[s], 1.1 * even) << "shard " << s;
        }
    }
}

// ---- one connection ------------------------------------------------------------

TEST(ClientThread, AnswersPing) {
    Cluster cluster(2, 1);
    Fd fd{cluster.connect()};
    const std::string input = command({"PING"});
    EXPECT_EQ(exchange(fd, input, 7), "+PONG\r\n");
}

TEST(ClientThread, PicksUpAConnectionWhileAsleep) {
    Cluster cluster(2, 1);
    std::this_thread::sleep_for(50ms);  // every thread asleep by now
    EXPECT_TRUE(cluster.all_running()) << "a run() returned before stop()";
    Fd fd{cluster.connect()};
    EXPECT_EQ(exchange(fd, command({"SET", "k", "v"}) + command({"GET", "k"}), 12),
              "+OK\r\n$1\r\nv\r\n");
}

TEST(ClientThread, MatchesTheSingleThreadedServerOnAPipeline) {
    // Four shards: consecutive commands go to different shards, which answer
    // in any order. The replies must still come out in command order.
    Cluster cluster(4, 1);
    Fd fd{cluster.connect()};
    const std::string input = mixed_pipeline("", 3000);
    const std::string expected = reference(input);
    EXPECT_TRUE(same_bytes(exchange(fd, input, expected.size()), expected));
}

TEST(ClientThread, CommandsSplitAcrossReads) {
    Cluster cluster(3, 1);
    Fd fd{cluster.connect()};
    const std::string input = mixed_pipeline("", 300);
    const std::string expected = reference(input);
    EXPECT_TRUE(same_bytes(exchange(fd, input, expected.size(), /*chunk=*/7), expected));
}

TEST(ClientThread, LargeValuesAndReplies) {
    // Replies far bigger than the socket buffer: written in several pieces.
    Cluster cluster(2, 1);
    Fd fd{cluster.connect()};
    const std::string big(2 << 20, 'x');
    std::string input = command({"SET", "big", big});
    for (int i = 0; i < 3; ++i) input += command({"GET", "big"}) + command({"PING"});
    const std::string expected = reference(input);
    EXPECT_TRUE(same_bytes(exchange(fd, input, expected.size()), expected));
}

TEST(ClientThread, MoreCommandsThanTheInFlightLimit) {
    Cluster cluster(2, 1);
    Fd fd{cluster.connect()};
    std::string input;
    for (std::size_t i = 0; i < 10 * ClientThread::kMaxInFlight; ++i) {
        input += command({"INCR", "n" + std::to_string(i % 5)});
    }
    const std::string expected = reference(input);
    EXPECT_TRUE(same_bytes(exchange(fd, input, expected.size()), expected));
}

TEST(ClientThread, MultiKeyCommandsMustStayOnOneShard) {
    Cluster cluster(4, 1);
    Fd fd{cluster.connect()};
    const KeysByShard k = keys_for(4);
    ASSERT_FALSE(k.b.empty());
    ASSERT_FALSE(k.same_as_a.empty());

    const std::string input = command({"SET", k.a, "1"}) + command({"SET", k.b, "2"}) +
                              command({"SET", k.same_as_a, "3"}) +
                              command({"EXISTS", k.a, k.same_as_a}) +  // one shard: 2
                              command({"DEL", k.a, k.b}) +             // two shards: refused
                              command({"EXISTS", k.a, k.b}) +          // two shards: refused
                              command({"GET", k.b}) +                  // the DEL didn't run
                              command({"DEL", k.a, k.same_as_a}) +     // one shard: 2
                              command({"PING"});
    const std::string expected = std::string("+OK\r\n+OK\r\n+OK\r\n") + ":2\r\n" +
                                 std::string(kCrossShardError) + std::string(kCrossShardError) +
                                 "$1\r\n2\r\n" + ":2\r\n" + "+PONG\r\n";
    EXPECT_TRUE(same_bytes(exchange(fd, input, expected.size()), expected));
}

TEST(ClientThread, ProtocolErrorAnswersEarlierCommandsThenCloses) {
    Cluster cluster(3, 1);
    Fd fd{cluster.connect()};
    const std::string input = mixed_pipeline("", 200) + "*1\r\n$x\r\n";
    const std::string expected = reference(input);
    ASSERT_NE(expected.find("-ERR"), std::string::npos);
    EXPECT_TRUE(same_bytes(exchange(fd, input, expected.size()), expected));
    EXPECT_TRUE(closed_without_more_bytes(fd)) << "the connection should be closed";
}

TEST(ClientThread, ClientClosingItsSideGetsEveryReplyThenEof) {
    Cluster cluster(3, 1);
    Fd fd{cluster.connect()};
    const std::string input = mixed_pipeline("", 2000);
    const std::string expected = reference(input);
    std::thread writer([&] {
        send_all(fd, input);
        ::shutdown(fd, SHUT_WR);  // "no more commands", still reading
    });
    const std::string got = read_bytes(fd, expected.size());
    writer.join();
    EXPECT_TRUE(same_bytes(got, expected));
    EXPECT_TRUE(closed_without_more_bytes(fd)) << "the connection should be closed";
}

TEST(ClientThread, RepliesOfAClosedConnectionDontReachTheNextOne) {
    Cluster cluster(3, 1);
    {
        // Send a lot and go away at once: replies are still at the shards.
        Fd gone{cluster.connect()};
        std::string input;
        for (int i = 0; i < 3000; ++i) input += command({"INCR", "x" + std::to_string(i % 7)});
        send_all(gone, input);
    }
    // The next connections will likely get the same fd number on the server.
    for (int round = 0; round < 3; ++round) {
        Fd fd{cluster.connect()};
        const std::string input = command({"SET", "y", "1"}) + command({"GET", "y"});
        EXPECT_EQ(exchange(fd, input, 12), "+OK\r\n$1\r\n1\r\n");
        EXPECT_TRUE(silent_for(fd, 100ms)) << "bytes that belong to an older connection";
    }
}

// ---- many connections, many threads --------------------------------------------

TEST(ClientThread, ManyConnectionsOnTwoClientThreads) {
    // 8 connections with long pipelines, 4 on each client thread, 3 shards:
    // a shard's reply queue to a client thread fills up while that thread is
    // busy, so the full-queue path is used.
    constexpr int kConns = 8;
    Cluster cluster(3, 2);
    std::vector<std::unique_ptr<Fd>> fds;
    std::vector<std::string> inputs, expected, got(kConns);
    for (int c = 0; c < kConns; ++c) {
        fds.push_back(std::unique_ptr<Fd>(new Fd{cluster.connect(c % 2)}));
        // Each connection on its own keys: then its output is deterministic.
        inputs.push_back(mixed_pipeline("c" + std::to_string(c) + ":", 4000));
        expected.push_back(reference(inputs.back()));
    }
    std::vector<std::thread> threads;
    for (int c = 0; c < kConns; ++c) {
        threads.emplace_back([&, c] { got[c] = exchange(*fds[c], inputs[c], expected[c].size()); });
    }
    for (auto& t : threads) t.join();
    for (int c = 0; c < kConns; ++c) {
        EXPECT_EQ(got[c].size(), expected[c].size()) << "connection " << c;
        EXPECT_TRUE(got[c] == expected[c]) << "connection " << c << ": wrong bytes";
    }
}

TEST(ClientThread, ConnectionPausedWithNothingInFlightIsRetried) {
    // Connection A fills the shard's request queue. B's only command then
    // doesn't fit, so B is paused with nothing in flight. Every reply that
    // comes back belongs to A, and B's bytes were already read, so no socket
    // event comes for B either: the client thread must retry B by itself.
    static_assert(ClientThread::kMaxInFlight >= Shard::kQueueCapacity,
                  "one connection must be able to fill a request queue");
    Cluster cluster(1, 1, Cluster::Shards::kNotStarted);
    Fd a{cluster.connect()};
    Fd b{cluster.connect()};

    std::string fill;
    for (std::size_t i = 0; i < Shard::kQueueCapacity; ++i) fill += command({"GET", "a"});
    send_all(a, fill);
    std::this_thread::sleep_for(100ms);  // A's commands are in the queue: full
    send_all(b, command({"GET", "b"}));
    std::this_thread::sleep_for(100ms);  // B was read, and is paused
    cluster.start_shards();

    const std::string expected_a = reference(fill);
    EXPECT_TRUE(same_bytes(read_bytes(a, expected_a.size()), expected_a));
    EXPECT_EQ(read_bytes(b, 5), "$-1\r\n") << "B was never retried";
}

TEST(ClientThread, StopReturnsWithConnectionsOpen) {
    auto cluster = std::make_unique<Cluster>(2, 1);
    Fd fd{cluster->connect()};
    EXPECT_EQ(exchange(fd, command({"PING"}), 7), "+PONG\r\n");
    cluster.reset();  // aborts the binary if run() doesn't return
    EXPECT_TRUE(closed_without_more_bytes(fd)) << "~ClientThread should close the connection";
}

TEST(ClientThread, AReplyMadeByTheClientThreadIsSentWithNothingElseInFlight) {
    // No shard is involved, so no shard reply comes along to push it out.
    Cluster cluster(4, 1);
    const KeysByShard k = keys_for(4);
    ASSERT_FALSE(k.b.empty());
    {
        Fd fd{cluster.connect()};
        EXPECT_EQ(exchange(fd, command({"DEL", k.a, k.b}), kCrossShardError.size()),
                  kCrossShardError);
    }
    Fd fd{cluster.connect()};
    const std::string garbage = "*x\r\n";
    const std::string expected = reference(garbage);
    EXPECT_TRUE(same_bytes(exchange(fd, garbage, expected.size()), expected));
    EXPECT_TRUE(closed_without_more_bytes(fd));
}

TEST(ClientThread, ClosingItsSideWhilePausedStillRunsEveryCommand) {
    // The client is done sending before the shards start, so most commands are
    // still waiting in the connection when its end of stream is read.
    Cluster cluster(1, 1, Cluster::Shards::kNotStarted);
    Fd fd{cluster.connect()};
    std::string input;
    for (std::size_t i = 0; i < 3 * ClientThread::kMaxInFlight; ++i) input += command({"INCR", "n"});
    send_all(fd, input);
    ::shutdown(fd, SHUT_WR);
    std::this_thread::sleep_for(100ms);
    cluster.start_shards();

    const std::string expected = reference(input);
    EXPECT_TRUE(same_bytes(read_bytes(fd, expected.size()), expected));
    EXPECT_TRUE(closed_without_more_bytes(fd));
}

TEST(ClientThread, AReplyMadeByTheClientThreadWaitsWhenTheInFlightLimitIsReached) {
    // kMaxInFlight commands are at the shards when the refused DEL comes: it
    // has no free place yet, and must not take another command's.
    Cluster cluster(4, 1, Cluster::Shards::kNotStarted);
    Fd fd{cluster.connect()};
    const KeysByShard k = keys_for(4);
    ASSERT_FALSE(k.b.empty());
    std::string gets;
    for (std::size_t i = 0; i < ClientThread::kMaxInFlight; ++i) {
        gets += command({"GET", i % 2 == 0 ? k.a : k.b});
    }
    send_all(fd, gets + command({"DEL", k.a, k.b}));
    std::this_thread::sleep_for(100ms);
    cluster.start_shards();

    const std::string expected = reference(gets) + std::string(kCrossShardError);
    EXPECT_TRUE(same_bytes(read_bytes(fd, expected.size()), expected));
}
