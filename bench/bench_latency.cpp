// How long does a request wait for its reply, at a fixed load?
//
// redis-benchmark sends the next request only after a reply. When the server
// stalls for 10 ms, it stops sending too, so the stall is counted once per
// connection and not for every request that would have arrived in those 10 ms
// ("coordinated omission"). Here the send times are drawn up front (random, at a
// fixed average rate) and never wait for replies. Latency is measured from the
// time a request was due, so every request that a stall delays is counted.
//
//   myredis_bench_latency PORT RATE BATCH [SECONDS]
//
//   RATE   requests per second, all connections together
//   BATCH  requests that a client sends at once (its pipeline)
//
// 90% GET, 10% SET, on 100,000 keys loaded first. Prints one line:
//   achieved/s p50 p90 p99 p99.9 p99.99 max client_p99.9    (latencies in us)
// client_p99.9 is how late this program itself sent: if it is not far below the
// server's numbers, they mostly measure this program.
// The threads never sleep, so on Linux each one takes a CPU for itself, the last
// ones of the machine: keep the server off them (scripts/latency.py does).
// Two busy threads on one CPU take turns of 3 ms, which would hide everything else.

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <random>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace {

using Clock = std::chrono::steady_clock;
using std::chrono::nanoseconds;

constexpr int kThreads = 2;
constexpr int kConnections = 25;  // per thread
constexpr int kKeys = 100'000;
constexpr auto kWarmup = std::chrono::milliseconds(500);
constexpr auto kDrain = std::chrono::seconds(2);
constexpr std::string_view kGetReply = "$3\r\nxxx\r\n";
constexpr std::string_view kSetReply = "+OK\r\n";

[[noreturn]] void die(const char* what) {
    std::perror(what);
    std::exit(1);
}

void append_command(std::string& out, bool set, int key) {
    char buf[80];
    const int n = std::snprintf(buf, sizeof buf,
                                set ? "*3\r\n$3\r\nSET\r\n$16\r\nkey:%012d\r\n$3\r\nxxx\r\n"
                                    : "*2\r\n$3\r\nGET\r\n$16\r\nkey:%012d\r\n",
                                key);
    out.append(buf, static_cast<std::size_t>(n));
}

void take_own_cpu([[maybe_unused]] unsigned index) {
#if defined(__linux__)
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(std::thread::hardware_concurrency() - 1 - index, &set);
    if (pthread_setaffinity_np(pthread_self(), sizeof set, &set) != 0) die("pthread_setaffinity_np");
#endif
}

int connect_to(int port) {
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) die("socket");
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(static_cast<std::uint16_t>(port));
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof addr) < 0) die("connect");
    int one = 1;
    ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    return fd;
}

struct Pending {
    Clock::time_point due;
    bool set;
    bool counted;  // false during the warmup
};

struct Connection {
    int fd = -1;
    std::string out;  // what the socket did not take yet
    std::string in;   // the start of an incomplete reply
    std::deque<Pending> pending;
};

struct Result {
    std::vector<std::uint32_t> latencies;  // ns
    std::vector<std::uint32_t> send_delays;
    Clock::time_point last_reply;
    std::size_t lost = 0;
};

std::uint32_t ns_between(Clock::time_point a, Clock::time_point b) {
    const auto ns = std::chrono::duration_cast<nanoseconds>(b - a).count();
    return static_cast<std::uint32_t>(std::clamp<long long>(ns, 0, UINT32_MAX));
}

void flush(Connection& c) {
    while (!c.out.empty()) {
        const ssize_t n = ::write(c.fd, c.out.data(), c.out.size());
        if (n < 0) {
            if (errno == EAGAIN || errno == EINTR) return;
            die("write");
        }
        c.out.erase(0, static_cast<std::size_t>(n));
    }
}

void read_replies(Connection& c, Result& result) {
    char buf[64 * 1024];
    const ssize_t n = ::read(c.fd, buf, sizeof buf);
    if (n < 0 && (errno == EAGAIN || errno == EINTR)) return;
    if (n <= 0) die("read");
    const auto now = Clock::now();
    c.in.append(buf, static_cast<std::size_t>(n));
    std::string_view rest = c.in;
    while (!c.pending.empty()) {
        const Pending& p = c.pending.front();
        const std::string_view expected = p.set ? kSetReply : kGetReply;
        if (rest.size() < expected.size()) break;
        if (!rest.starts_with(expected)) {
            std::fprintf(stderr, "unexpected reply: %.40s\n", std::string(rest).c_str());
            std::exit(1);
        }
        if (p.counted) result.latencies.push_back(ns_between(p.due, now));
        rest.remove_prefix(expected.size());
        c.pending.pop_front();
        result.last_reply = now;
    }
    c.in.erase(0, c.in.size() - rest.size());
}

void client(int port, double batches_per_second, int batch, double seconds, Clock::time_point start,
            unsigned index, Result& result) {
    take_own_cpu(index);
    std::vector<Connection> conns(kConnections);
    std::vector<pollfd> fds;
    for (Connection& c : conns) {
        c.fd = connect_to(port);
        ::fcntl(c.fd, F_SETFL, O_NONBLOCK);
        fds.push_back({c.fd, POLLIN, 0});
    }
    const auto expected = static_cast<std::size_t>(batches_per_second * batch * seconds * 1.1);
    result.latencies.reserve(expected);
    result.send_delays.reserve(expected / static_cast<std::size_t>(batch));

    std::mt19937_64 rng(index + 1);
    // Exponential gaps: independent clients, so sometimes several come at once.
    std::exponential_distribution<double> gap(batches_per_second);
    const auto next_gap = [&] { return nanoseconds(static_cast<long long>(gap(rng) * 1e9)); };
    const auto measure_from = start + kWarmup;
    const auto end = measure_from + nanoseconds(static_cast<long long>(seconds * 1e9));
    auto due = start + next_gap();

    while (true) {
        auto now = Clock::now();
        // At most a few sends before looking at the replies again.
        for (int i = 0; i < 8 && due <= now && due < end; ++i) {
            Connection& c = conns[rng() % conns.size()];
            const bool counted = due >= measure_from;
            for (int k = 0; k < batch; ++k) {
                const bool set = rng() % 10 == 0;
                append_command(c.out, set, static_cast<int>(rng() % kKeys));
                c.pending.push_back({due, set, counted});
            }
            now = Clock::now();
            if (counted) result.send_delays.push_back(ns_between(due, now));
            flush(c);
            due += next_gap();
        }
        if (::poll(fds.data(), fds.size(), 0) > 0) {
            for (std::size_t i = 0; i < fds.size(); ++i) {
                if (fds[i].revents) read_replies(conns[i], result);
            }
        }
        bool waiting = false;
        for (Connection& c : conns) {
            if (!c.out.empty()) flush(c);
            waiting |= !c.pending.empty();
        }
        if (due >= end && (!waiting || now > end + kDrain)) break;
    }
    for (Connection& c : conns) {
        result.lost += c.pending.size();
        ::close(c.fd);
    }
}

void load_keys(int port) {
    const int fd = connect_to(port);
    for (int key = 0; key < kKeys;) {
        std::string out;
        std::size_t replies = 0;
        for (int i = 0; i < 100; ++i, ++key, replies += kSetReply.size()) append_command(out, true, key);
        if (::write(fd, out.data(), out.size()) != static_cast<ssize_t>(out.size())) die("write");
        char buf[4096];
        while (replies > 0) {
            const ssize_t n = ::read(fd, buf, std::min(sizeof buf, replies));
            if (n <= 0) die("read");
            replies -= static_cast<std::size_t>(n);
        }
    }
    ::close(fd);
}

double percentile_us(const std::vector<std::uint32_t>& sorted, double p) {
    if (sorted.empty()) return 0;
    const auto i = static_cast<std::size_t>(p / 100 * static_cast<double>(sorted.size()));
    return sorted[std::min(i, sorted.size() - 1)] / 1000.0;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 4) {
        std::fprintf(stderr, "usage: %s PORT RATE BATCH [SECONDS]\n", argv[0]);
        return 2;
    }
    const int port = std::atoi(argv[1]);
    const double rate = std::atof(argv[2]);
    const int batch = std::atoi(argv[3]);
    const double seconds = argc > 4 ? std::atof(argv[4]) : 3;
    if (rate <= 0 || batch <= 0 || seconds <= 0) return 2;

    load_keys(port);
    std::vector<Result> results(kThreads);
    std::vector<std::thread> threads;
    const auto start = Clock::now() + std::chrono::milliseconds(100);
    for (int t = 0; t < kThreads; ++t) {
        threads.emplace_back(client, port, rate / batch / kThreads, batch, seconds, start,
                             static_cast<unsigned>(t), std::ref(results[static_cast<std::size_t>(t)]));
    }
    for (std::thread& t : threads) t.join();

    std::vector<std::uint32_t> all, delays;
    auto last = start;
    std::size_t lost = 0;
    for (const Result& r : results) {
        all.insert(all.end(), r.latencies.begin(), r.latencies.end());
        delays.insert(delays.end(), r.send_delays.begin(), r.send_delays.end());
        last = std::max(last, r.last_reply);
        lost += r.lost;
    }
    if (lost > 0) std::fprintf(stderr, "%zu requests had no reply 2 s after the end\n", lost);
    std::sort(all.begin(), all.end());
    std::sort(delays.begin(), delays.end());
    const double took = std::chrono::duration<double>(last - start - kWarmup).count();
    std::printf("%.0f", static_cast<double>(all.size()) / took);
    for (double p : {50.0, 90.0, 99.0, 99.9, 99.99, 100.0}) std::printf(" %.1f", percentile_us(all, p));
    std::printf(" %.1f\n", percentile_us(delays, 99.9));
}
