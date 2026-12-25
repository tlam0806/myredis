#include <gtest/gtest.h>
#include <sys/socket.h>
#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <thread>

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

// The write filter is edge-triggered and always on, so a freshly added socket
// reports writable exactly once. Consume that event so a test starts quiet.
void consume_initial_writable(Poller& p, int fd) {
    std::array<Event, 8> ev;
    ASSERT_EQ(p.wait(ev, 1000), 1);
    EXPECT_EQ(ev[0].fd, fd);
    EXPECT_TRUE(ev[0].writable);
}

}  // namespace

TEST(Poller, TimesOutWhenNothingIsReady) {
    Poller p;
    SocketPair s;
    p.add(s.a);
    consume_initial_writable(p, s.a);
    std::array<Event, 8> ev;
    EXPECT_EQ(p.wait(ev, 10), 0);
}

TEST(Poller, ReportsReadable) {
    Poller p;
    SocketPair s;
    p.add(s.a);
    consume_initial_writable(p, s.a);
    ASSERT_EQ(::write(s.b, "x", 1), 1);

    std::array<Event, 8> ev;
    ASSERT_EQ(p.wait(ev, 1000), 1);
    EXPECT_EQ(ev[0].fd, s.a);
    EXPECT_TRUE(ev[0].readable);
    EXPECT_FALSE(ev[0].writable);
}

TEST(Poller, ReadableIsLevelTriggered) {
    Poller p;
    SocketPair s;
    p.add(s.a);
    consume_initial_writable(p, s.a);
    ASSERT_EQ(::write(s.b, "x", 1), 1);

    // Nothing is read, so the socket is reported again on every wait.
    std::array<Event, 8> ev;
    ASSERT_EQ(p.wait(ev, 1000), 1);
    EXPECT_TRUE(ev[0].readable);
    ASSERT_EQ(p.wait(ev, 1000), 1);
    EXPECT_TRUE(ev[0].readable);
}

TEST(Poller, WritableIsReportedOnceAfterAdd) {
    Poller p;
    SocketPair s;
    p.add(s.a);
    consume_initial_writable(p, s.a);

    // Still writable, but no new edge, so no new event.
    std::array<Event, 8> ev;
    EXPECT_EQ(p.wait(ev, 10), 0);
}

TEST(Poller, WritableIsReportedWhenAFullSocketGetsRoom) {
    Poller p;
    SocketPair s;
    ASSERT_EQ(::fcntl(s.a, F_SETFL, O_NONBLOCK), 0);
    p.add(s.a);
    consume_initial_writable(p, s.a);

    // Fill the socket until the kernel refuses more.
    std::array<char, 4096> buf{};
    std::size_t written = 0;
    for (;;) {
        const ssize_t n = ::write(s.a, buf.data(), buf.size());
        if (n < 0) {
            ASSERT_EQ(errno, EAGAIN);
            break;
        }
        written += static_cast<std::size_t>(n);
    }
    std::array<Event, 8> ev;
    EXPECT_EQ(p.wait(ev, 10), 0);

    // The peer reads everything: the socket goes from full to having room.
    while (written > 0) {
        const ssize_t n = ::read(s.b, buf.data(), buf.size());
        ASSERT_GT(n, 0);
        written -= static_cast<std::size_t>(n);
    }
    ASSERT_EQ(p.wait(ev, 1000), 1);
    EXPECT_EQ(ev[0].fd, s.a);
    EXPECT_TRUE(ev[0].writable);
}

TEST(Poller, ReportsPeerCloseAsReadable) {
    Poller p;
    SocketPair s;
    p.add(s.a);
    consume_initial_writable(p, s.a);
    ::shutdown(s.b, SHUT_WR);

    std::array<Event, 8> ev;
    // epoll may add a writable event, once.
    const int n = p.wait(ev, 1000);
    EXPECT_EQ(std::count_if(ev.begin(), ev.begin() + n, [](const Event& e) { return e.readable; }),
              1);
    ASSERT_EQ(p.wait(ev, 1000), 1);
    EXPECT_TRUE(ev[0].readable);
    EXPECT_FALSE(ev[0].writable);
    char c;
    EXPECT_EQ(::read(s.a, &c, 1), 0);  // EOF
}

TEST(Poller, RemoveStopsEvents) {
    Poller p;
    SocketPair s;
    p.add(s.a);
    p.remove(s.a);
    ASSERT_EQ(::write(s.b, "x", 1), 1);
    std::array<Event, 8> ev;
    EXPECT_EQ(p.wait(ev, 10), 0);
}

TEST(Poller, WakeFromAnotherThreadEndsAWait) {
    Poller p;
    std::thread waker([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        p.wake();
    });
    std::array<Event, 8> ev;
    const int n = p.wait(ev, 2000);
    waker.join();
    ASSERT_EQ(n, 1);
    EXPECT_TRUE(ev[0].woken);
    EXPECT_EQ(ev[0].fd, -1);
    EXPECT_FALSE(ev[0].readable);
    EXPECT_FALSE(ev[0].writable);
}

TEST(Poller, WakeBeforeWaitIsNotLost) {
    Poller p;
    p.wake();  // nobody is waiting yet
    std::array<Event, 8> ev;
    ASSERT_EQ(p.wait(ev, 1000), 1);
    EXPECT_TRUE(ev[0].woken);
}

TEST(Poller, SeveralWakesGiveOneEvent) {
    Poller p;
    p.wake();
    p.wake();
    p.wake();
    std::array<Event, 8> ev;
    ASSERT_EQ(p.wait(ev, 1000), 1);
    EXPECT_TRUE(ev[0].woken);
    EXPECT_EQ(p.wait(ev, 10), 0);  // reported once, then reset
}

TEST(Poller, WakeComesWithSocketEvents) {
    Poller p;
    SocketPair s;
    p.add(s.a);
    consume_initial_writable(p, s.a);
    ASSERT_EQ(::write(s.b, "x", 1), 1);
    p.wake();

    std::array<Event, 8> ev;
    ASSERT_EQ(p.wait(ev, 1000), 2);
    const bool first_is_wake = ev[0].woken;
    const Event& sock = first_is_wake ? ev[1] : ev[0];
    const Event& wake = first_is_wake ? ev[0] : ev[1];
    EXPECT_TRUE(wake.woken);
    EXPECT_EQ(sock.fd, s.a);
    EXPECT_TRUE(sock.readable);
    EXPECT_FALSE(sock.woken);
}

TEST(Poller, StopReadingSilencesDataAndPeerClose) {
    Poller p;
    SocketPair s;
    p.add(s.a);
    consume_initial_writable(p, s.a);
    p.stop_reading(s.a);
    ASSERT_EQ(::write(s.b, "x", 1), 1);
    ::shutdown(s.b, SHUT_WR);

    // epoll may report writable when the peer closes, but only once: a
    // connection waiting for its last replies must not keep the thread busy.
    std::array<Event, 8> ev;
    const int n = p.wait(ev, 10);
    for (int i = 0; i < n; ++i) EXPECT_FALSE(ev[i].readable);
    EXPECT_EQ(p.wait(ev, 10), 0);
}

TEST(Poller, StopReadingKeepsWritableEvents) {
    Poller p;
    SocketPair s;
    p.add(s.a);
    p.stop_reading(s.a);
    consume_initial_writable(p, s.a);
}

TEST(Poller, RemoveAfterStopReadingStopsWritableEvents) {
    Poller p;
    SocketPair s;
    p.add(s.a);
    p.stop_reading(s.a);
    p.remove(s.a);  // before the initial writable event was taken

    std::array<Event, 8> ev;
    EXPECT_EQ(p.wait(ev, 10), 0);
}

TEST(Poller, RemovingTwiceDoesNothing) {
    Poller p;
    SocketPair s;
    p.add(s.a);
    p.remove(s.a);
    EXPECT_NO_THROW(p.remove(s.a));

    ASSERT_EQ(::write(s.b, "x", 1), 1);
    std::array<Event, 8> ev;
    EXPECT_EQ(p.wait(ev, 10), 0);  // still removed
}
