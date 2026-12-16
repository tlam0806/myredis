#include <gtest/gtest.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <string>
#include <string_view>
#include <thread>

#include "server/server.hpp"

namespace {

int connect_to(uint16_t port) {
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    timeval tv{.tv_sec = 2, .tv_usec = 0};  // never hang the test suite
    ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    EXPECT_EQ(::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof addr), 0);
    return fd;
}

// Sends `request` and reads until a full line ("...\r\n") has arrived.
std::string roundtrip(int fd, std::string_view request) {
    EXPECT_EQ(::write(fd, request.data(), request.size()),
              static_cast<ssize_t>(request.size()));
    std::string reply;
    char buf[512];
    while (reply.size() < 2 || reply.compare(reply.size() - 2, 2, "\r\n") != 0) {
        const ssize_t n = ::read(fd, buf, sizeof buf);
        if (n <= 0) break;
        reply.append(buf, static_cast<std::size_t>(n));
    }
    return reply;
}

}  // namespace

// End-to-end check of the event loop over a real TCP socket.
// Also a good target for the TSan build: run() and stop() are on different threads.
TEST(ServerSmoke, RepliesToARequest) {
    myredis::Server server(/*port=*/0);
    std::thread loop([&] { server.run(); });

    const int fd = connect_to(server.port());
    const std::string reply = roundtrip(fd, "*1\r\n$4\r\nPING\r\n");

    // The phase-0 stub answers every request with an error.
    // TODO(phase 1): once PING is implemented, expect "+PONG\r\n" here.
    EXPECT_EQ(reply, "-ERR not implemented yet\r\n");

    ::close(fd);
    server.stop();
    loop.join();
}
