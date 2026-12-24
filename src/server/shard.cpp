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
        Request request;
        [[maybe_unused]] const bool popped = requests.try_pop(request);
        assert(popped);
        Reply reply;
        reply.conn = request.conn;
        reply.seq = request.seq;
        views_.assign(request.args.begin(), request.args.end());
        execute(views_, reply.bytes, store_);
        [[maybe_unused]] const bool pushed = replies.try_push(std::move(reply));
        assert(pushed);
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
