#include "server/shard.hpp"

#include <cassert>
#include <utility>

#include "server/handler.hpp"

namespace myredis {

namespace {

std::vector<std::unique_ptr<Shard::Lane>> make_lanes(std::size_t count) {
    std::vector<std::unique_ptr<Shard::Lane>> lanes;
    lanes.reserve(count);
    for (std::size_t i = 0; i < count; ++i) lanes.push_back(std::make_unique<Shard::Lane>());
    return lanes;
}

// Heap memory that the request holds on to: capacities, not sizes, because a
// string or vector that gets a shorter content keeps its old memory.
std::size_t memory_taken(const Request& request) {
    std::size_t bytes = request.args.capacity() * sizeof(std::string);
    for (const std::string& arg : request.args) bytes += arg.capacity();
    return bytes;
}

}  // namespace

Shard::Shard(std::size_t lanes) : lanes_(make_lanes(lanes)) {}

Shard::Shard(std::size_t lanes, std::function<Store::TimePoint()> now)
    : lanes_(make_lanes(lanes)), store_(std::move(now)) {}

std::size_t Shard::run_once() {
    std::size_t handled = 0;
    for (std::size_t i = 0; i < lanes_.size(); ++i) {
        RequestQueue& requests = lanes_[i]->requests;
        ReplyQueue& replies = lanes_[i]->replies;
        if (requests.empty()) continue;
        if (replies.full()) continue;
        ++handled;
        Request* request = requests.front();
        assert(request != nullptr);
        Reply* reply = replies.try_reserve();
        assert(reply != nullptr);
        reply->conn = request->conn;
        reply->seq = request->seq;
        views_.assign(request->args.begin(), request->args.end());
        reply->bytes.clear();  // the slot may hold an old reply, and execute() appends
        execute(views_, reply->bytes, store_);
        // views_ points into the request: it must stay as it is until here, and
        // after pop() the slot belongs to the client thread.
        if (memory_taken(*request) > kMaxKeptBytes) {
            request->args = std::vector<std::string>();
        }
        requests.pop();
        replies.publish();
        if (lanes_[i]->on_reply) {
            if (requests.empty() || replies.full()) {
                lanes_[i]->on_reply();
            }
        }
    }
    return handled;
}

void Shard::run() {
    while (true) {
        {
            std::unique_lock<std::mutex> lock(m_);
            cv_.wait(lock, [&] {
                return stop_ || notified_;
            });
            if (stop_) return;
            notified_ = false;
        }
        while (run_once());
    }
}

void Shard::notify() {
    {
        std::unique_lock<std::mutex> lock(m_);
        notified_ = true;
    }
    cv_.notify_one();
}

void Shard::stop() {
    {
        std::unique_lock<std::mutex> lock(m_);
        stop_ = true;
    }
    cv_.notify_one();
}

}  // namespace myredis
