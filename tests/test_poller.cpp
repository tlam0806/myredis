#include <gtest/gtest.h>
#include <sys/socket.h>
#include <unistd.h>

#include <array>

#include "net/poller.hpp"

using myredis::net::Event;
using myredis::net::Poller;

namespace {

struct SocketPair {
    int a = -1, b = -1;
    SocketPair() {
        int fds[2];
        EXPECT_EQ(::socketpair(AF_UNIX, SOCK_STREAM, 0, fds), 0);
        a = fds[0];
        b = fds[1];
    }
    ~SocketPair() {
        ::close(a);
        ::close(b);
    }
};

}  // namespace

TEST(Poller, TimesOutWhenNothingIsReady) {
    Poller p;
    SocketPair s;
    p.add(s.a, /*want_read=*/true, /*want_write=*/false);
    std::array<Event, 8> ev;
    EXPECT_EQ(p.wait(ev, 10), 0);
}

TEST(Poller, ReportsReadable) {
    Poller p;
    SocketPair s;
    p.add(s.a, true, false);
    ASSERT_EQ(::write(s.b, "x", 1), 1);

    std::array<Event, 8> ev;
    ASSERT_EQ(p.wait(ev, 1000), 1);
    EXPECT_EQ(ev[0].fd, s.a);
    EXPECT_TRUE(ev[0].readable);
    EXPECT_FALSE(ev[0].writable);
}

TEST(Poller, ReportsWritableOnlyWhenRequested) {
    Poller p;
    SocketPair s;
    p.add(s.a, false, false);
    std::array<Event, 8> ev;
    EXPECT_EQ(p.wait(ev, 10), 0);

    p.modify(s.a, false, true);
    ASSERT_EQ(p.wait(ev, 1000), 1);
    EXPECT_EQ(ev[0].fd, s.a);
    EXPECT_TRUE(ev[0].writable);
}

TEST(Poller, ReportsPeerCloseAsReadable) {
    Poller p;
    SocketPair s;
    p.add(s.a, true, false);
    ::shutdown(s.b, SHUT_WR);

    std::array<Event, 8> ev;
    ASSERT_EQ(p.wait(ev, 1000), 1);
    EXPECT_TRUE(ev[0].readable);
    char c;
    EXPECT_EQ(::read(s.a, &c, 1), 0);  // EOF
}

TEST(Poller, RemoveStopsEvents) {
    Poller p;
    SocketPair s;
    p.add(s.a, true, false);
    p.remove(s.a);
    ASSERT_EQ(::write(s.b, "x", 1), 1);
    std::array<Event, 8> ev;
    EXPECT_EQ(p.wait(ev, 10), 0);
}
