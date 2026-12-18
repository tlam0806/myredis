#include <gtest/gtest.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <chrono>
#include <csignal>
#include <ctime>
#include <string>
#include <string_view>
#include <thread>

#include "server/server.hpp"

namespace {

// Like main(): a write to a closed socket must fail with EPIPE, not kill the
// whole test binary.
[[maybe_unused]] const auto kIgnoreSigpipe = std::signal(SIGPIPE, SIG_IGN);

int connect_to(uint16_t port) {
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    timeval tv{.tv_sec = 2, .tv_usec = 0};  // never hang the test suite
    ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    ::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    EXPECT_EQ(::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof addr), 0);
    return fd;
}

void send_all(int fd, std::string_view request) {
    EXPECT_EQ(::write(fd, request.data(), request.size()),
              static_cast<ssize_t>(request.size()));
}

// Reads until a full line ("...\r\n") has arrived. For short replies only: gives
// up after a few KB, so a server that sends garbage forever can't hang the test.
std::string read_reply(int fd) {
    std::string reply;
    char buf[512];
    while (reply.size() < 4096 &&
           (reply.size() < 2 || reply.compare(reply.size() - 2, 2, "\r\n") != 0)) {
        const ssize_t n = ::read(fd, buf, sizeof buf);
        if (n <= 0) break;
        reply.append(buf, static_cast<std::size_t>(n));
    }
    return reply;
}

std::string roundtrip(int fd, std::string_view request) {
    send_all(fd, request);
    return read_reply(fd);
}

// Reads exactly `size` bytes, or fewer on EOF / timeout.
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

constexpr std::string_view kPing = "*1\r\n$4\r\nPING\r\n";

// Far bigger than the socket buffers, so the server can't write it in one go.
const std::string& big_reply() {
    static const std::string reply = [] {
        constexpr std::size_t kSize = 32u * 1024 * 1024;
        return "$" + std::to_string(kSize) + "\r\n" + std::string(kSize, 'x') + "\r\n";
    }();
    return reply;
}
std::string big_echo() { return "*2\r\n$4\r\nECHO\r\n" + big_reply(); }

// CPU time used by this process (the server thread included) while the caller
// just sleeps. A busy event loop uses ~0.3 s, an idle one ~0.
double cpu_seconds_while_waiting() {
    const std::clock_t t0 = std::clock();
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    return static_cast<double>(std::clock() - t0) / CLOCKS_PER_SEC;
}

}  // namespace

// End-to-end check of the event loop over a real TCP socket.
// Also a good target for the TSan build: run() and stop() are on different threads.
TEST(ServerSmoke, RepliesToARequest) {
    myredis::Server server(/*port=*/0);
    std::thread loop([&] { server.run(); });

    const int fd = connect_to(server.port());
    const std::string reply = roundtrip(fd, "*1\r\n$4\r\nPING\r\n");
    EXPECT_EQ(reply, "+PONG\r\n");

    ::close(fd);
    server.stop();
    loop.join();
}

TEST(ServerSmoke, AnswersCommandsSentRightBeforeHalfClose) {
    // The client sends a command and immediately stops sending, so the server
    // sees the bytes and the EOF together. It must still execute the command
    // and reply before closing.
    myredis::Server server(/*port=*/0);
    std::thread loop([&] { server.run(); });

    for (int i = 0; i < 20; ++i) {
        const int fd = connect_to(server.port());
        send_all(fd, "*1\r\n$3\r\nFOO\r\n");
        EXPECT_EQ(::shutdown(fd, SHUT_WR), 0);

        const std::string reply = read_reply(fd);
        EXPECT_EQ(reply.rfind("-ERR", 0), 0u) << "connection " << i << ": '" << reply << "'";
        char c;
        EXPECT_EQ(::read(fd, &c, 1), 0) << "the server should close after replying";
        ::close(fd);
    }

    server.stop();
    loop.join();
}

TEST(ServerSmoke, IdleConnectionUsesNoCpu) {
    // A socket is writable almost all the time. If the server keeps asking for
    // write readiness with nothing to send, the poller never sleeps.
    myredis::Server server(/*port=*/0);
    std::thread loop([&] { server.run(); });

    const int fd = connect_to(server.port());
    EXPECT_EQ(roundtrip(fd, kPing), "+PONG\r\n");
    EXPECT_LT(cpu_seconds_while_waiting(), 0.1);

    ::close(fd);
    server.stop();
    loop.join();
}

TEST(ServerSmoke, SlowReaderGetsTheWholeReply) {
    myredis::Server server(/*port=*/0);
    std::thread loop([&] { server.run(); });

    const int slow = connect_to(server.port());
    send_all(slow, big_echo());

    // `slow` is not reading, so its socket buffer is full. The server must wait
    // for it without spinning and without blocking other clients.
    EXPECT_LT(cpu_seconds_while_waiting(), 0.15);
    const int other = connect_to(server.port());
    EXPECT_EQ(roundtrip(other, kPing), "+PONG\r\n");

    const std::string reply = read_exactly(slow, big_reply().size());
    EXPECT_EQ(reply.size(), big_reply().size());
    EXPECT_TRUE(reply == big_reply()) << "reply bytes are wrong or out of order";

    // The connection is back to normal: usable, and idle again.
    EXPECT_EQ(roundtrip(slow, kPing), "+PONG\r\n");
    EXPECT_LT(cpu_seconds_while_waiting(), 0.1);

    ::close(other);
    ::close(slow);
    server.stop();
    loop.join();
}

TEST(ServerSmoke, HalfCloseStillDeliversALargeReply) {
    myredis::Server server(/*port=*/0);
    std::thread loop([&] { server.run(); });

    const int fd = connect_to(server.port());
    send_all(fd, big_echo());
    EXPECT_EQ(::shutdown(fd, SHUT_WR), 0);

    // A socket at EOF stays readable forever: the server must stop asking.
    EXPECT_LT(cpu_seconds_while_waiting(), 0.15);

    const std::string reply = read_exactly(fd, big_reply().size());
    EXPECT_EQ(reply.size(), big_reply().size());
    EXPECT_TRUE(reply == big_reply()) << "reply bytes are wrong or out of order";
    char c;
    EXPECT_EQ(::read(fd, &c, 1), 0) << "the server should close after the last byte";

    ::close(fd);
    server.stop();
    loop.join();
}

TEST(ServerSmoke, ProtocolErrorIsReportedThenClosed) {
    myredis::Server server(/*port=*/0);
    std::thread loop([&] { server.run(); });

    const int fd = connect_to(server.port());
    send_all(fd, std::string(kPing) + "*x\r\n");
    const std::string reply = read_exactly(fd, 1024);  // everything up to EOF
    EXPECT_EQ(reply.rfind("+PONG\r\n-ERR", 0), 0u) << reply;
    char c;
    EXPECT_EQ(::read(fd, &c, 1), 0) << "the server should close after a protocol error";

    ::close(fd);
    server.stop();
    loop.join();
}

TEST(ServerSmoke, ConnectionsShareTheSameData) {
    myredis::Server server(/*port=*/0);
    std::thread loop([&] { server.run(); });

    const int writer = connect_to(server.port());
    EXPECT_EQ(roundtrip(writer, "*3\r\n$3\r\nSET\r\n$1\r\nk\r\n$5\r\nhello\r\n"), "+OK\r\n");
    ::close(writer);  // the data must outlive the connection that wrote it

    const int reader = connect_to(server.port());
    send_all(reader, "*2\r\n$3\r\nGET\r\n$1\r\nk\r\n");
    const std::string expected = "$5\r\nhello\r\n";
    EXPECT_EQ(read_exactly(reader, expected.size()), expected);

    ::close(reader);
    server.stop();
    loop.join();
}
