// Tests for Acceptor (server/acceptor.hpp) and ThreadedServer
// (server/threaded_server.hpp).
//
// The Acceptor tests use real client threads, but start each one only when the
// test wants it: a client thread that isn't running takes sockets until its
// queue is full, and doesn't answer.

#include <arpa/inet.h>
#include <fcntl.h>
#include <gtest/gtest.h>
#include <netinet/in.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <functional>
#include <initializer_list>
#include <memory>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include "server/acceptor.hpp"
#include "server/threaded_server.hpp"

using myredis::Acceptor;
using myredis::ClientThread;
using myredis::Shard;
using myredis::ThreadedServer;

namespace {

// A write to a closed socket must fail with EPIPE, not kill the test binary.
[[maybe_unused]] const auto kIgnoreSigpipe = std::signal(SIGPIPE, SIG_IGN);

using namespace std::chrono_literals;

constexpr std::string_view kPing = "*1\r\n$4\r\nPING\r\n";
constexpr std::string_view kPong = "+PONG\r\n";

std::string command(std::initializer_list<std::string_view> args) {
    std::string out = "*" + std::to_string(args.size()) + "\r\n";
    for (std::string_view a : args) {
        out += "$" + std::to_string(a.size()) + "\r\n" + std::string(a) + "\r\n";
    }
    return out;
}

// Closes its fd at the end of the scope.
struct Fd {
    int fd = -1;
    explicit Fd(int f) : fd(f) {}
    Fd(Fd&& other) noexcept : fd(std::exchange(other.fd, -1)) {}
    Fd& operator=(Fd&&) = delete;
    ~Fd() {
        if (fd >= 0) ::close(fd);
    }
    operator int() const { return fd; }
};

void set_timeouts(int fd, int ms) {
    timeval tv{.tv_sec = ms / 1000, .tv_usec = (ms % 1000) * 1000};
    ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    ::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
}

// -1 if nothing listens there.
int connect_to(std::uint16_t port) {
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    set_timeouts(fd, 3000);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof addr) == 0) return fd;
    ::close(fd);
    return -1;
}

void send_all(int fd, std::string_view data) {
    while (!data.empty()) {
        const ssize_t n = ::write(fd, data.data(), data.size());
        if (n <= 0) return;
        data.remove_prefix(static_cast<std::size_t>(n));
    }
}

// Reads `size` bytes, or fewer on EOF, error or timeout.
std::string read_exactly(int fd, std::size_t size) {
    std::string data(size, '\0');
    std::size_t got = 0;
    while (got < size) {
        const ssize_t n = ::read(fd, data.data() + got, size - got);
        if (n <= 0) break;
        got += static_cast<std::size_t>(n);
    }
    data.resize(got);
    return data;
}

bool answers_ping(int fd) {
    send_all(fd, kPing);
    return read_exactly(fd, kPong.size()) == kPong;
}

// The other end was closed (not: nothing came before the timeout).
bool is_closed(int fd) {
    char c;
    const ssize_t n = ::read(fd, &c, 1);
    return n == 0 || (n < 0 && errno == ECONNRESET);
}

// Runs `body` on this thread, and gives up loudly if it takes too long: a
// shutdown that never ends would hang the whole test binary.
void must_finish(const char* what, const std::function<void()>& body) {
    std::atomic<bool> done{false};
    std::thread watchdog([&] {
        const auto deadline = std::chrono::steady_clock::now() + 5s;
        while (!done && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(1ms);
        }
        if (done) return;
        std::fprintf(stderr, "%s didn't finish\n", what);
        std::fflush(stderr);
        std::abort();
    });
    body();
    done = true;
    watchdog.join();
}

int open_fds() {
    int count = 0;
    for (int fd = 0; fd < 2048; ++fd) count += ::fcntl(fd, F_GETFD) >= 0;
    return count;
}

// ---- Acceptor ----------------------------------------------------------------

// One running shard, and client threads that each run only once started.
class Workers {
public:
    explicit Workers(std::size_t client_count) : shard_(client_count) {
        for (std::size_t c = 0; c < client_count; ++c) {
            clients_.push_back(std::make_unique<ClientThread>(c, std::vector<Shard*>{&shard_}));
            shard_.lane(c).on_reply = [client = clients_[c].get()] { client->wake(); };
        }
        threads_.emplace_back([this] { shard_.run(); });
    }
    ~Workers() {
        for (auto& c : clients_) c->stop();
        shard_.stop();
        for (auto& t : threads_) t.join();
    }
    void start(std::size_t c) {
        threads_.emplace_back([client = clients_[c].get()] { client->run(); });
    }
    ClientThread& client(std::size_t c) { return *clients_[c]; }
    std::vector<ClientThread*> pointers() const {
        std::vector<ClientThread*> out;
        for (auto& c : clients_) out.push_back(c.get());
        return out;
    }

private:
    Shard shard_;
    std::vector<std::unique_ptr<ClientThread>> clients_;
    std::vector<std::thread> threads_;
};

// A connected pair: `server` is the end to hand over, already non-blocking.
struct Pair {
    int server;
    Fd test;
};
Pair make_pair_of_sockets() {
    int fds[2];
    EXPECT_EQ(::socketpair(AF_UNIX, SOCK_STREAM, 0, fds), 0);
    ::fcntl(fds[0], F_SETFL, ::fcntl(fds[0], F_GETFL) | O_NONBLOCK);
    set_timeouts(fds[1], 300);
    return {fds[0], Fd{fds[1]}};
}

// Runs an Acceptor on its own thread.
class RunningAcceptor {
public:
    explicit RunningAcceptor(std::vector<ClientThread*> clients)
        : acceptor_(0, std::move(clients)), thread_([this] { acceptor_.run(); }) {}
    ~RunningAcceptor() {
        must_finish("Acceptor::run() after stop()", [this] {
            acceptor_.stop();
            thread_.join();
        });
    }
    std::uint16_t port() const { return acceptor_.port(); }

private:
    Acceptor acceptor_;
    std::thread thread_;
};

}  // namespace

TEST(Acceptor, SpreadsConnectionsEvenly) {
    Workers workers(3);
    Acceptor acceptor(0, workers.pointers());
    std::vector<Fd> ends;
    for (int i = 0; i < 12; ++i) {
        Pair p = make_pair_of_sockets();
        ASSERT_TRUE(acceptor.hand_over(p.server)) << "connection " << i;
        ends.push_back(std::move(p.test));
    }
    // Only one of the three runs: it must have exactly a third of them.
    workers.start(1);
    int answered = 0;
    for (const Fd& fd : ends) answered += answers_ping(fd);
    EXPECT_EQ(answered, 4);
}

TEST(Acceptor, TriesTheNextClientThreadWhenOneIsFull) {
    Workers workers(2);
    std::vector<Fd> ends;
    for (std::size_t i = 0; i < ClientThread::kNewConnectionCapacity; ++i) {
        Pair p = make_pair_of_sockets();
        ASSERT_TRUE(workers.client(0).add_connection(p.server));
        ends.push_back(std::move(p.test));
    }
    // Client thread 0 is full, whichever one is next in turn.
    Acceptor acceptor(0, workers.pointers());
    workers.start(1);
    for (int i = 0; i < 4; ++i) {
        Pair p = make_pair_of_sockets();
        ASSERT_TRUE(acceptor.hand_over(p.server)) << "connection " << i;
        EXPECT_TRUE(answers_ping(p.test)) << "connection " << i;
    }
}

TEST(Acceptor, ClosesTheSocketWhenEveryClientThreadIsFull) {
    Workers workers(2);
    Acceptor acceptor(0, workers.pointers());
    std::vector<Fd> ends;
    for (std::size_t i = 0; i < 2 * ClientThread::kNewConnectionCapacity; ++i) {
        Pair p = make_pair_of_sockets();
        ASSERT_TRUE(acceptor.hand_over(p.server)) << "connection " << i;
        ends.push_back(std::move(p.test));
    }
    must_finish("hand_over() with every client thread full", [&] {
        Pair p = make_pair_of_sockets();
        EXPECT_FALSE(acceptor.hand_over(p.server));
        EXPECT_TRUE(is_closed(p.test)) << "the refused socket leaked";
    });
}

TEST(Acceptor, AcceptsConnectionsWhileRunning) {
    Workers workers(2);
    workers.start(0);
    workers.start(1);
    RunningAcceptor acceptor(workers.pointers());
    ASSERT_NE(acceptor.port(), 0);
    std::this_thread::sleep_for(50ms);  // asleep by now

    std::vector<Fd> clients;
    for (int i = 0; i < 20; ++i) {
        clients.emplace_back(connect_to(acceptor.port()));
        ASSERT_GE(clients.back().fd, 0) << "nothing listens";
    }
    for (const Fd& fd : clients) EXPECT_TRUE(answers_ping(fd));
}

TEST(Acceptor, KeepsRunningAfterRunningOutOfFds) {
    Workers workers(1);
    workers.start(0);
    RunningAcceptor acceptor(workers.pointers());
    ASSERT_NE(acceptor.port(), 0);

    // Leave the process without a single free fd, then connect.
    const int client = ::socket(AF_INET, SOCK_STREAM, 0);
    Fd fd{client};
    set_timeouts(fd, 3000);
    rlimit normal{};
    ASSERT_EQ(::getrlimit(RLIMIT_NOFILE, &normal), 0);
    rlimit low = normal;
    low.rlim_cur = 256;
    ASSERT_EQ(::setrlimit(RLIMIT_NOFILE, &low), 0);
    std::vector<int> fillers;
    for (int f; (f = ::dup(client)) >= 0;) fillers.push_back(f);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(acceptor.port());
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    const int connected = ::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof addr);
    std::this_thread::sleep_for(20ms);  // accept() fails: no fd for this one

    // There are fds again: the next client must be served. (Not necessarily
    // the one above: macOS drops it when accept() fails, Linux keeps it.)
    for (int f : fillers) ::close(f);
    ::setrlimit(RLIMIT_NOFILE, &normal);
    ASSERT_EQ(connected, 0);
    Fd next{connect_to(acceptor.port())};
    ASSERT_GE(next.fd, 0);
    EXPECT_TRUE(answers_ping(next)) << "the acceptor gave up";
}

TEST(Acceptor, StopBeforeRunIsNotLost) {
    Workers workers(1);
    Acceptor acceptor(0, workers.pointers());
    ASSERT_NE(acceptor.port(), 0);
    must_finish("Acceptor::run() after an earlier stop()", [&] {
        acceptor.stop();
        acceptor.run();
    });
}

TEST(Acceptor, StopsListeningWhenDestroyed) {
    Workers workers(1);
    std::uint16_t port = 0;
    {
        Acceptor acceptor(0, workers.pointers());
        port = acceptor.port();
        ASSERT_NE(port, 0);
        Fd fd{connect_to(port)};
        EXPECT_GE(fd.fd, 0) << "nothing listens";
    }
    Fd fd{connect_to(port)};
    EXPECT_LT(fd.fd, 0) << "the listening socket is still open";
}

// ---- ThreadedServer ------------------------------------------------------------

namespace {

// Runs a ThreadedServer; stops and destroys it at the end of the scope.
class RunningServer {
public:
    RunningServer(std::size_t shards, std::size_t clients)
        : server_(std::make_unique<ThreadedServer>(0, shards, clients)),
          thread_([this] { server_->run(); }) {}
    ~RunningServer() { shut_down(); }
    void shut_down() {
        if (!server_) return;
        must_finish("stopping and destroying ThreadedServer", [this] {
            server_->stop();
            thread_.join();
            server_.reset();
        });
    }
    std::uint16_t port() const { return server_->port(); }

private:
    std::unique_ptr<ThreadedServer> server_;
    std::thread thread_;
};

}  // namespace

TEST(ThreadedServer, ListensOnTheGivenAddress) {
    ThreadedServer server(0, 1, 1, "0.0.0.0");  // every address, so 127.0.0.1 too
    Fd fd{connect_to(server.port())};
    EXPECT_GE(fd.fd, 0);
    EXPECT_THROW(ThreadedServer(0, 1, 1, "localhost"), std::system_error);  // not an address
    EXPECT_THROW(ThreadedServer(0, 1, 1, "192.0.2.1"), std::system_error);  // not ours
}

TEST(ThreadedServer, AnswersARequest) {
    RunningServer server(2, 2);
    ASSERT_NE(server.port(), 0);
    Fd fd{connect_to(server.port())};
    ASSERT_GE(fd.fd, 0) << "nothing listens";
    EXPECT_TRUE(answers_ping(fd));
}

TEST(ThreadedServer, RepliesWakeTheClientThread) {
    // Without on_reply, a reply waits for the client thread's 100 ms timeout.
    RunningServer server(2, 2);
    ASSERT_NE(server.port(), 0);
    Fd fd{connect_to(server.port())};
    ASSERT_GE(fd.fd, 0) << "nothing listens";
    const auto start = std::chrono::steady_clock::now();
    for (int i = 0; i < 20; ++i) ASSERT_TRUE(answers_ping(fd));
    EXPECT_LT(std::chrono::steady_clock::now() - start, 1s);
}

TEST(ThreadedServer, EveryClientThreadSeesTheSameData) {
    RunningServer server(3, 4);
    ASSERT_NE(server.port(), 0);
    // More connections than client threads, all incrementing the same keys.
    constexpr int kClients = 12, kRounds = 300, kKeys = 7;
    std::vector<std::thread> threads;
    for (int c = 0; c < kClients; ++c) {
        threads.emplace_back([&] {
            Fd fd{connect_to(server.port())};
            std::string input;
            for (int r = 0; r < kRounds; ++r) {
                for (int k = 0; k < kKeys; ++k) input += command({"INCR", "n" + std::to_string(k)});
            }
            send_all(fd, input + std::string(kPing));
            // The replies' lengths vary: read until the PONG at the end.
            std::string got;
            char buf[4096];
            while (!got.ends_with(kPong)) {
                const ssize_t n = ::read(fd, buf, sizeof buf);
                if (n <= 0) break;
                got.append(buf, static_cast<std::size_t>(n));
            }
            EXPECT_TRUE(got.ends_with(kPong));
        });
    }
    for (auto& t : threads) t.join();

    Fd fd{connect_to(server.port())};
    ASSERT_GE(fd.fd, 0);
    for (int k = 0; k < kKeys; ++k) {
        send_all(fd, command({"GET", "n" + std::to_string(k)}));
        const std::string expected = "$4\r\n" + std::to_string(kClients * kRounds) + "\r\n";
        EXPECT_EQ(read_exactly(fd, expected.size()), expected) << "key " << k;
    }
}

TEST(ThreadedServer, KeepsThePipelineInOrder) {
    RunningServer server(4, 2);
    ASSERT_NE(server.port(), 0);
    Fd fd{connect_to(server.port())};
    ASSERT_GE(fd.fd, 0) << "nothing listens";
    std::string input, expected;
    for (int i = 0; i < 3000; ++i) {
        const std::string key = "k" + std::to_string(i), value = std::to_string(i);
        input += command({"SET", key, value}) + command({"GET", key});
        expected += "+OK\r\n$" + std::to_string(value.size()) + "\r\n" + value + "\r\n";
    }
    std::thread writer([&] { send_all(fd, input); });
    const std::string got = read_exactly(fd, expected.size());
    writer.join();
    EXPECT_EQ(got.size(), expected.size());
    EXPECT_TRUE(got == expected) << "replies are wrong or out of order";
}

TEST(ThreadedServer, CanBeDestroyedWithoutRunning) {
    must_finish("destroying a ThreadedServer that never ran", [] {
        ThreadedServer server(0, 2, 2);
        EXPECT_NE(server.port(), 0);
    });
}

TEST(ThreadedServer, ShutsDownWhileClientsAreBusy) {
    for (int round = 0; round < 10; ++round) {
        RunningServer server(3, 3);
        ASSERT_NE(server.port(), 0);
        std::vector<Fd> clients;
        for (int c = 0; c < 9; ++c) {
            clients.emplace_back(connect_to(server.port()));
            ASSERT_GE(clients.back().fd, 0) << "nothing listens";
        }
        std::string input;
        for (int i = 0; i < 500; ++i) input += command({"INCR", "n" + std::to_string(i % 20)});
        for (const Fd& fd : clients) send_all(fd, input);
        server.shut_down();  // commands and replies are still on their way

        // Every client is told: end of stream (or a reset), not silence.
        for (const Fd& fd : clients) {
            char buf[4096];
            ssize_t n;
            while ((n = ::read(fd, buf, sizeof buf)) > 0) {
            }
            EXPECT_TRUE(n == 0 || errno == ECONNRESET) << "the connection was left open";
        }
    }
}

TEST(ThreadedServer, DoesNotLeakFds) {
    const int before = open_fds();
    {
        RunningServer server(2, 3);
        ASSERT_NE(server.port(), 0);
        for (int i = 0; i < 300; ++i) {
            Fd fd{connect_to(server.port())};
            ASSERT_GE(fd.fd, 0) << "nothing listens";
            ASSERT_TRUE(answers_ping(fd)) << "connection " << i;
        }
        // Closed one by one as the clients leave, not only at the end.
        const auto deadline = std::chrono::steady_clock::now() + 2s;
        while (open_fds() > before + 50 && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(10ms);
        }
        EXPECT_LE(open_fds(), before + 50);
    }
    EXPECT_EQ(open_fds(), before);
}

TEST(ThreadedServer, IdleUsesNoCpu) {
    RunningServer server(3, 3);
    ASSERT_NE(server.port(), 0);
    Fd fd{connect_to(server.port())};
    ASSERT_GE(fd.fd, 0) << "nothing listens";
    ASSERT_TRUE(answers_ping(fd));
    const std::clock_t start = std::clock();
    std::this_thread::sleep_for(300ms);
    EXPECT_LT(static_cast<double>(std::clock() - start) / CLOCKS_PER_SEC, 0.1);
}
