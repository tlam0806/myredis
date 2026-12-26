#pragma once

#include <condition_variable>
#include <cstddef>
#include <functional>
#include <memory>
#include <mutex>
#include <string_view>
#include <vector>

#include "server/messages.hpp"
#include "store/store.hpp"
#include "util/spsc_queue.hpp"

namespace myredis {

// Phase 3: one shard of the keys, owned by one thread. Only that thread touches
// its Store, so commands run without locks.
//
// A shard has one Lane per client thread: a request queue (the client thread
// pushes, the shard pops) and a reply queue (the shard pushes, the client
// thread pops). Every queue has exactly one producer and one consumer.
//
// Contract:
//  - Each request gets exactly one reply, with the request's conn and seq,
//    and the bytes execute() (server/handler.hpp) would append for its args
//    when run against this shard's store.
//  - A lane's replies come out in the order of its requests. Requests run in
//    the order they were popped, and two lanes may interleave in any order.
//  - A reply queue may be full (its client thread is slow to drain it). The
//    shard must then neither block nor drop a reply, and keep serving the
//    other lanes.
//
// Waking up (decided while implementing step 1):
//  - A client thread pushes a request, then calls notify().
//  - run() sleeps while every request queue is empty, and must not miss a
//    notify() that comes while it is deciding to sleep.
//  - stop() makes run() return, even if it is asleep.
//
// Waking a client thread (step 2):
//  - A client thread sleeps in kevent, not on this shard. Whoever wires the
//    threads sets each lane's on_reply to wake that lane's client thread
//    (ClientThread::wake()).
//  - Waking is a system call, so on_reply (if set) isn't called for every reply:
//    only after a push that leaves the lane with no more requests, or with a
//    full reply queue. Otherwise the shard comes back to this lane, and that
//    later push does the check again: no reply is left without a wakeup.
//  - Each lane is judged alone: a busy lane must not delay another's wakeup.
//  - A lane whose reply queue is full is skipped; if nothing else is left the
//    shard goes to sleep. Only a notify() wakes it again, so whoever makes
//    room in a full reply queue must make sure one comes.
//
// Not decided yet: grouping requests for prefetching (CommandBatch).
class Shard {
public:
    static constexpr std::size_t kQueueCapacity = 1024;
    using RequestQueue = SpscQueue<Request, kQueueCapacity>;
    using ReplyQueue = SpscQueue<Reply, kQueueCapacity>;

    struct Lane {
        RequestQueue requests;
        ReplyQueue replies;
        // Called on the shard thread when replies are waiting in this lane and
        // it is time to fetch them; not once per reply.
        // Set before the shard thread starts, never changed after.
        std::function<void()> on_reply;
    };

    // `lanes`: the number of client threads. `now`: the store's clock, for
    // tests that move it by hand; the real clock otherwise.
    explicit Shard(std::size_t lanes);
    Shard(std::size_t lanes, std::function<Store::TimePoint()> now);
    Shard(const Shard&) = delete;
    Shard& operator=(const Shard&) = delete;

    std::size_t lane_count() const { return lanes_.size(); }
    // The lane of client thread `i`.
    Lane& lane(std::size_t i) { return *lanes_[i]; }

    // Handles the requests that can be handled right now, without blocking,
    // and returns how many it handled. Called by run(); tests call it directly
    // to check the contract without threads.
    std::size_t run_once();

    // The shard thread's loop: run_once(), sleep while there is nothing to do,
    // until stop().
    void run();

    // Any thread: wake run() up, because a request queue may have something.
    void notify();

    // Any thread: make run() return.
    void stop();

private:
    // A handled request stays in its slot, so that the next one there reuses its
    // memory; but only up to this much, or one large request per slot would be
    // held forever.
    static constexpr std::size_t kMaxKeptBytes = 4096;

    // Lanes are big (two queues of kQueueCapacity slots) and must not move:
    // each sits in its own allocation.
    std::vector<std::unique_ptr<Lane>> lanes_;
    Store store_;
    // The current request's args as execute() takes them. A member, so its
    // capacity is reused and running a request allocates nothing for it.
    std::vector<std::string_view> views_;

    // run() sleeps on cv_ until notified_ or stop_ is set; m_ guards both.
    // notified_ starts true so the first pass drains without waiting, and is
    // cleared before each drain: a notify() during the drain sets it again, so
    // run() can't sleep through a request pushed meanwhile.
    std::condition_variable cv_;
    std::mutex m_;
    bool notified_ = true;
    bool stop_ = false;
};

}  // namespace myredis
