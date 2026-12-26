#include "server/client_thread.hpp"

#include <unistd.h>

#include <array>
#include <cassert>
#include <cerrno>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "protocol/resp.hpp"
#include "server/handler.hpp"

namespace myredis {

std::size_t shard_of(std::string_view key, std::size_t shard_count) {
    return std::hash<std::string_view>{}(key) % shard_count;
}

namespace {

// The reply to a command that must not go to a shard, or nullopt if it should.
// For now only one case: a DEL or EXISTS whose keys are on different shards.
std::optional<std::string_view> local_reply(const std::vector<std::string_view>& args,
                                            std::size_t shard_count) {
    if (args.size() < 3) return std::nullopt;  // at most one key
    if (!is_command(args[0], "DEL") && !is_command(args[0], "EXISTS")) return std::nullopt;
    const std::size_t first = shard_of(args[1], shard_count);
    for (std::size_t i = 2; i < args.size(); ++i) {
        if (shard_of(args[i], shard_count) != first) return kCrossShardError;
    }
    return std::nullopt;
}

}  // namespace

ClientThread::ClientThread(std::size_t index, std::vector<Shard*> shards)
    : index_(index), shards_(std::move(shards)), should_notify_(shards_.size(), false) {}

ClientThread::~ClientThread() {
    // Handed over, but never picked up by run().
    int fd;
    while (new_connections_.try_pop(fd)) ::close(fd);
    while (!conns_.empty()) close_conn(conns_.begin()->first);
}

bool ClientThread::add_connection(int fd) {
    if (!new_connections_.try_push(fd)) return false;
    wake();
    return true;
}

void ClientThread::wake() {
    poller_.wake();
}

void ClientThread::run() {
    std::array<net::Event, 256> events;
    while (stopping_.load(std::memory_order_relaxed) == false) {
        while (true) {
            int fd;
            if (!new_connections_.try_pop(fd)) break;
            poller_.add(fd);
            conns_.emplace(fd, Connection{});
        }
        drain_replies();
        visiting_.clear();
        std::swap(visiting_, to_visit_);
        for (int fd : visiting_) {
            auto it = conns_.find(fd);
            if (it == conns_.end()) continue;
            Connection& conn = it->second;
            conn.visit_marked = false;
            dispatch(fd, conn);
            write_socket(fd, conn);
            close_if_done(fd, conn);
        }
        const int n = poller_.wait(events, /*timeout_ms=*/100);
        for (int i = 0; i < n; ++i) {
            const net::Event& ev = events[i];
            auto it = conns_.find(ev.fd);
            if (it == conns_.end()) continue;  // closed earlier in this batch
            Connection& conn = it->second;
            int fd = ev.fd;
            if (ev.error) {
                mark_broken(ev.fd, it->second);
            }
            read_socket(fd, conn);
            dispatch(fd, conn);
            write_socket(fd, conn);
            close_if_done(fd, conn);
        }
    }
}

void ClientThread::visit_later(int fd, Connection& c) {
    if (c.visit_marked) return;
    c.visit_marked = true;
    to_visit_.push_back(fd);
}

void ClientThread::stop() {
    stopping_.store(true, std::memory_order_relaxed);
    wake();
}

void ClientThread::read_socket(int fd, Connection& c) {
    if (c.stop_read) {
        return;
    }
    char buf[16 * 1024];
    while (true) {
        ssize_t n = read(fd, buf, sizeof(buf));
        if (n > 0) {
            c.in.append(buf, n);
            if (n < (ssize_t)sizeof(buf)) {
                break;
            }
            continue;
        }
        if (n == 0) {
            stop_reading(fd, c);
            break;
        }
        if (n == -1) {
            if (errno == EAGAIN) break;
            if (errno == EINTR) continue;
            mark_broken(fd, c);
            return;
        }
    }
}

void ClientThread::write_socket(int fd, Connection& c) {
    c.replies.drain(c.out);
    while (c.out.size() && !c.stop_write) {
        ssize_t n = write(fd, c.out.data(), c.out.size());
        if (n == -1) {
            if (errno == EAGAIN) break;
            mark_broken(fd, c);
            return;
        }
        c.out.erase(0, n);
    }
}

void ClientThread::stop_reading(int fd, Connection& c) {
    if (c.stop_read) return;
    c.stop_read = true;
    poller_.stop_reading(fd);
}

void ClientThread::mark_broken(int fd, Connection& c) {
    c.stop_read = true;
    c.stop_write = true;
    c.in.clear();
    poller_.remove(fd);
}

void ClientThread::close_conn(int fd) {
    poller_.remove(fd);
    ::close(fd);
    conns_.erase(fd);
}

void ClientThread::close_if_done(int fd, Connection& c) {
    if (c.stop_read && c.out.empty() && c.replies.empty() && !c.visit_marked) {
        close_conn(fd);
        return;
    }
    if (c.stop_write && c.replies.empty() && !c.visit_marked) {
        close_conn(fd);
        return;
    }
}

void ClientThread::dispatch(int fd, Connection& c) {
    c.in = dispatch_impl(fd, c);
    for (std::size_t index = 0; index < shards_.size(); ++index) {
        if (should_notify_[index]) {
            should_notify_[index] = false;
            shards_[index]->notify();
        }
    }
}

std::string_view ClientThread::dispatch_impl(int fd, Connection& c) {
    std::string_view buffer = c.in;
    while (buffer.size()) {
        c.replies.drain(c.out);
        if (c.replies.full()) {
            visit_later(fd, c);
            return buffer;
        }
        resp::ParseResult parse_result = resp::parse_command(buffer, args_);
        if (auto* error = std::get_if<resp::ProtocolError>(&parse_result)) {
            c.replies.put(c.replies.reserve(), "-ERR " + std::string(error->reason) + "\r\n");
            buffer = "";
            stop_reading(fd, c);
            return buffer;
        }
        if (std::holds_alternative<resp::Incomplete>(parse_result)) {
            break;
        }
        std::string_view rest = std::get<resp::Command>(parse_result).rest;
        if (auto reply = local_reply(args_, shards_.size())) {
            c.replies.put(c.replies.reserve(), std::string(*reply));
            buffer = rest;
            continue;
        }
        const std::size_t shard_index = args_.size() < 2 ? 0 : shard_of(args_[1], shards_.size());
        Shard* shard = shards_[shard_index];
        Shard::Lane& lane = shard->lane(index_);
        if (lane.requests.full()) {
            visit_later(fd, c);
            return buffer;
        }
        Request* req = lane.requests.try_reserve();
        assert(req != nullptr);
        req->conn = fd;
        req->seq = c.replies.reserve();
        req->args.assign(args_.begin(), args_.end());   // string_view → string, copies the bytes
        lane.requests.publish();
        should_notify_[shard_index] = true;
        buffer = rest;
    }
    return buffer;
}

void ClientThread::drain_replies() {
    for (Shard* shard : shards_) {
        Shard::Lane& lane = shard->lane(index_);
        bool popped_any = false;
        while (Reply* reply = lane.replies.front()) {
            popped_any = true;
            // Always there: a connection stays open while it has commands in
            // flight.
            auto it = conns_.find(reply->conn);
            assert(it != conns_.end());
            Connection& conn = it->second;
            conn.replies.put(reply->seq, std::move(reply->bytes));
            conn.replies.drain(conn.out);
            visit_later(reply->conn, conn);
            lane.replies.pop();
        }
        // The shard skips a lane whose reply queue is full, and may have gone
        // to sleep with requests left in it. There is room now.
        if (popped_any) shard->notify();
    }
}

}  // namespace myredis
