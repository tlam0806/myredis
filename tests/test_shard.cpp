// Tests for Shard (server/shard.hpp).
//
// The first tests call run_once() on the test thread: no threads, so a failure
// points at the contract (replies, order, full queues), not at timing. The
// last ones run the real loop on its own thread and check the waking up:
// notify() and stop().
//
// The expected reply bytes come from execute() against a reference store, as
// in the CommandBatch tests: the shard must answer exactly as running each
// command alone would.

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "fake_clock.hpp"
#include "server/handler.hpp"
#include "server/shard.hpp"

using myredis::execute;
using myredis::Reply;
using myredis::Request;
using myredis::Shard;
using myredis::Store;

namespace {

using Args = std::vector<std::string>;
constexpr std::size_t kCap = Shard::kQueueCapacity;

Request request(int conn, std::uint64_t seq, Args args) {
    return Request{.conn = conn, .seq = seq, .args = std::move(args)};
}

// What execute() appends for `args` when run against `store`.
std::string expected(const Args& args, Store& store) {
    std::vector<std::string_view> views(args.begin(), args.end());
    std::string out;
    execute(views, out, store);
    return out;
}

// Calls run_once() until it has nothing left to do; returns the total handled.
std::size_t drain(Shard& shard) {
    std::size_t total = 0;
    for (int i = 0; i < 100'000; ++i) {
        const std::size_t n = shard.run_once();
        if (n == 0) return total;
        total += n;
    }
    ADD_FAILURE() << "run_once() never returned 0";
    return total;
}

std::vector<Reply> pop_all(Shard::ReplyQueue& q) {
    std::vector<Reply> replies;
    Reply r;
    while (q.try_pop(r)) replies.push_back(std::move(r));
    return replies;
}

// A shard and a reference store, both on fake clocks that move together.
struct Fixture {
    FakeClock shard_clock;
    FakeClock ref_clock;
    Shard shard;
    Store ref{ref_clock.source()};

    explicit Fixture(std::size_t lanes) : shard(lanes, shard_clock.source()) {}
};

}  // namespace

// ---- run_once(), no threads ------------------------------------------------

TEST(Shard, NothingToDoWhenQueuesAreEmpty) {
    Shard shard(2);
    EXPECT_EQ(shard.lane_count(), 2u);
    EXPECT_EQ(shard.run_once(), 0u);
    EXPECT_TRUE(shard.lane(0).replies.empty());
    EXPECT_TRUE(shard.lane(1).replies.empty());
}

TEST(Shard, ReplyCarriesTheRequestsConnAndSeq) {
    Fixture f(1);
    ASSERT_TRUE(f.shard.lane(0).requests.try_push(request(7, 42, {"PING"})));
    EXPECT_EQ(drain(f.shard), 1u);

    const auto replies = pop_all(f.shard.lane(0).replies);
    ASSERT_EQ(replies.size(), 1u);
    EXPECT_EQ(replies[0].conn, 7);
    EXPECT_EQ(replies[0].seq, 42u);
    EXPECT_EQ(replies[0].bytes, expected({"PING"}, f.ref));
}

TEST(Shard, AnswersAsExecuteWould) {
    Fixture f(1);
    const std::vector<Args> script = {
        {"SET", "k", "v"},       {"GET", "k"},        {"GET", "missing"},
        {"INCR", "n"},           {"INCR", "n"},       {"INCR", "k"},
        {"DEL", "k"},            {"GET", "k"},        {"SET", "k", std::string(100, 'x')},
        {"GET", "k"},            {"NOSUCHCOMMAND"},   {"GET"},
        {"SET", "only-a-key"},   {"PING"},
    };
    for (std::size_t i = 0; i < script.size(); ++i) {
        ASSERT_TRUE(f.shard.lane(0).requests.try_push(request(3, i, script[i])));
    }
    EXPECT_EQ(drain(f.shard), script.size());

    const auto replies = pop_all(f.shard.lane(0).replies);
    ASSERT_EQ(replies.size(), script.size());
    for (std::size_t i = 0; i < script.size(); ++i) {
        SCOPED_TRACE("command " + std::to_string(i) + ": " + script[i][0]);
        EXPECT_EQ(replies[i].seq, i);
        EXPECT_EQ(replies[i].bytes, expected(script[i], f.ref));
    }
}

TEST(Shard, KeepsEachLanesOrder) {
    // Two lanes, each on its own keys: whatever order the shard takes the
    // lanes in, each lane's replies must come in its own order.
    Fixture f(2);
    std::vector<Args> sent[2];
    for (std::uint64_t i = 0; i < 50; ++i) {
        for (int lane = 0; lane < 2; ++lane) {
            const std::string key = "lane" + std::to_string(lane);
            Args args = (i % 3 == 0) ? Args{"GET", key} : Args{"INCR", key};
            ASSERT_TRUE(f.shard.lane(lane).requests.try_push(request(lane, i, args)));
            sent[lane].push_back(std::move(args));
        }
    }
    EXPECT_EQ(drain(f.shard), 100u);

    for (int lane = 0; lane < 2; ++lane) {
        SCOPED_TRACE("lane " + std::to_string(lane));
        const auto replies = pop_all(f.shard.lane(lane).replies);
        ASSERT_EQ(replies.size(), sent[lane].size());
        for (std::size_t i = 0; i < replies.size(); ++i) {
            EXPECT_EQ(replies[i].conn, lane);
            EXPECT_EQ(replies[i].seq, i);
            EXPECT_EQ(replies[i].bytes, expected(sent[lane][i], f.ref));
        }
    }
}

TEST(Shard, FullReplyQueueNeitherBlocksNorDropsAndOtherLanesGoOn) {
    Fixture f(2);
    Shard::Lane& slow = f.shard.lane(0);
    Shard::Lane& other = f.shard.lane(1);

    // Fill the slow lane's reply queue: its client thread isn't draining it.
    for (std::uint64_t i = 0; i < kCap; ++i) {
        ASSERT_TRUE(slow.requests.try_push(request(0, i, {"INCR", "a"})));
    }
    EXPECT_EQ(drain(f.shard), kCap);

    // One more request on the slow lane, and one on the other lane.
    ASSERT_TRUE(slow.requests.try_push(request(0, kCap, {"INCR", "a"})));
    ASSERT_TRUE(other.requests.try_push(request(1, 0, {"INCR", "b"})));
    drain(f.shard);  // must return: no blocking on the full queue

    // The other lane was served.
    auto other_replies = pop_all(other.replies);
    ASSERT_EQ(other_replies.size(), 1u);
    EXPECT_EQ(other_replies[0].bytes, ":1\r\n");

    // The slow lane drains one reply; the extra one must now come out, and
    // none may be missing or repeated.
    Reply r;
    ASSERT_TRUE(slow.replies.try_pop(r));
    EXPECT_EQ(r.seq, 0u);
    drain(f.shard);
    auto rest = pop_all(slow.replies);
    ASSERT_EQ(rest.size(), kCap);
    for (std::size_t i = 0; i < rest.size(); ++i) {
        EXPECT_EQ(rest[i].seq, i + 1);
        EXPECT_EQ(rest[i].bytes, ":" + std::to_string(i + 2) + "\r\n");
    }
}

TEST(Shard, CallsOnReplyOfTheLanesItAnswered) {
    Fixture f(3);
    int calls[3] = {0, 0, 0};
    for (int i = 0; i < 3; ++i) f.shard.lane(i).on_reply = [&calls, i] { ++calls[i]; };

    EXPECT_EQ(f.shard.run_once(), 0u);
    EXPECT_EQ(calls[0] + calls[1] + calls[2], 0) << "called with nothing pushed";

    // Lanes 0 and 2 get requests, lane 1 doesn't.
    ASSERT_TRUE(f.shard.lane(0).requests.try_push(request(1, 0, {"PING"})));
    ASSERT_TRUE(f.shard.lane(2).requests.try_push(request(2, 0, {"PING"})));
    ASSERT_TRUE(f.shard.lane(2).requests.try_push(request(2, 1, {"PING"})));
    drain(f.shard);

    EXPECT_GE(calls[0], 1);
    EXPECT_EQ(calls[1], 0) << "lane 1 got no reply";
    EXPECT_GE(calls[2], 1);
}

TEST(Shard, OnReplyRunsAfterTheRepliesArePushed) {
    // The client thread on_reply wakes looks for replies right away: they
    // must already be in the queue when it is called.
    Fixture f(1);
    int calls = 0;
    bool empty_when_called = false;
    f.shard.lane(0).on_reply = [&] {
        ++calls;
        if (f.shard.lane(0).replies.empty()) empty_when_called = true;
    };
    ASSERT_TRUE(f.shard.lane(0).requests.try_push(request(1, 0, {"PING"})));
    drain(f.shard);
    EXPECT_GE(calls, 1);
    EXPECT_FALSE(empty_when_called);
}

TEST(Shard, WakesOncePerBatchAfterItsLastReply) {
    Fixture f(1);
    std::vector<std::size_t> replies_at_wake;
    f.shard.lane(0).on_reply = [&] {
        replies_at_wake.push_back(pop_all(f.shard.lane(0).replies).size());
    };
    for (int i = 0; i < 50; ++i) {
        ASSERT_TRUE(f.shard.lane(0).requests.try_push(request(7, i, {"PING"})));
    }
    EXPECT_EQ(drain(f.shard), 50u);
    EXPECT_EQ(replies_at_wake, std::vector<std::size_t>{50});
}

TEST(Shard, WakesWhenTheReplyQueueFillsUp) {
    // One more request than there is room for replies: the shard has to stop
    // with work left, and only the client thread can make room.
    Fixture f(1);
    int wakes = 0;
    f.shard.lane(0).on_reply = [&] { ++wakes; };
    Reply old;
    ASSERT_TRUE(f.shard.lane(0).replies.try_push(std::move(old)));
    for (std::size_t i = 0; i < kCap; ++i) {
        ASSERT_TRUE(f.shard.lane(0).requests.try_push(request(7, i, {"PING"})));
    }
    EXPECT_EQ(drain(f.shard), kCap - 1);
    EXPECT_FALSE(f.shard.lane(0).requests.empty());
    EXPECT_EQ(wakes, 1);
}

TEST(Shard, ABusyLaneDoesNotDelayAnothersWakeup) {
    Fixture f(2);
    int wakes[2] = {0, 0};
    for (int i = 0; i < 2; ++i) f.shard.lane(i).on_reply = [&wakes, i] { ++wakes[i]; };
    ASSERT_TRUE(f.shard.lane(0).requests.try_push(request(7, 0, {"PING"})));
    for (int i = 0; i < 100; ++i) {
        ASSERT_TRUE(f.shard.lane(1).requests.try_push(request(8, i, {"PING"})));
    }
    // Lane 0's only reply is ready after the first pass; lane 1 has 99 to go.
    f.shard.run_once();
    EXPECT_EQ(wakes[0], 1);
    EXPECT_EQ(wakes[1], 0);
    drain(f.shard);
    EXPECT_EQ(wakes[0], 1);
    EXPECT_EQ(wakes[1], 1);
}

TEST(Shard, NoOnReplyIsFine) {
    Fixture f(1);  // on_reply left empty: tests and lanes not wired yet
    ASSERT_TRUE(f.shard.lane(0).requests.try_push(request(1, 0, {"PING"})));
    EXPECT_EQ(drain(f.shard), 1u);
}

// ---- the memory of a slot ------------------------------------------------------
//
// A handled request stays in its slot, so that the next one there can reuse its
// memory. These tests look at the slot after run_once() has given it back; that
// is fine only because no other thread uses the queue.

namespace {

// Heap memory that `args` holds on to, used or not. Counts a short text too,
// although it may sit inside the std::string itself.
std::size_t held_bytes(const Args& args) {
    std::size_t bytes = args.capacity() * sizeof(std::string);
    for (const std::string& arg : args) bytes += arg.capacity();
    return bytes;
}

// There are kQueueCapacity slots per lane, so this is up to 16 MB per lane.
constexpr std::size_t kMostHeldPerSlot = 16 * 1024;

}  // namespace

TEST(ShardMemory, KeepsTheMemoryOfASmallRequest) {
    Fixture f(1);
    auto& lane = f.shard.lane(0);
    ASSERT_TRUE(lane.requests.try_push(request(1, 0, {"SET", std::string(40, 'k'), std::string(100, 'v')})));
    const Args& slot = lane.requests.front()->args;
    const std::string* array = slot.data();
    const char* key = slot[1].data();
    const char* value = slot[2].data();

    ASSERT_EQ(drain(f.shard), 1u);
    ASSERT_EQ(slot.size(), 3u) << "the strings must stay alive to be reused";
    EXPECT_EQ(slot.data(), array);
    EXPECT_EQ(slot[1].data(), key);
    EXPECT_EQ(slot[2].data(), value);
    EXPECT_GE(slot[1].capacity(), 40u);
    EXPECT_GE(slot[2].capacity(), 100u);
}

TEST(ShardMemory, GivesBackALargeValue) {
    Fixture f(1);
    auto& lane = f.shard.lane(0);
    ASSERT_TRUE(lane.requests.try_push(request(1, 0, {"SET", "k", std::string(1'000'000, 'v')})));
    const Args& slot = lane.requests.front()->args;

    ASSERT_EQ(drain(f.shard), 1u);
    EXPECT_LE(held_bytes(slot), kMostHeldPerSlot);
    EXPECT_EQ(pop_all(lane.replies).at(0).bytes, "+OK\r\n");
}

// No single argument is large, but together they are.
TEST(ShardMemory, GivesBackManySmallArguments) {
    Fixture f(1);
    auto& lane = f.shard.lane(0);
    Args args = {"DEL"};
    for (int i = 0; i < 5'000; ++i) args.push_back(std::string(100, 'k') + std::to_string(i));
    ASSERT_TRUE(lane.requests.try_push(request(1, 0, std::move(args))));
    const Args& slot = lane.requests.front()->args;

    ASSERT_EQ(drain(f.shard), 1u);
    EXPECT_LE(held_bytes(slot), kMostHeldPerSlot);
    EXPECT_EQ(pop_all(lane.replies).at(0).bytes, ":0\r\n");
}

// Every request here is small, about 3 KB. But the long argument moves to the
// next position each time the slot is used, and a string never shrinks: what
// counts is the memory the strings hold, not the length of their texts.
TEST(ShardMemory, DoesNotCollectMemoryOverManySmallRequests) {
    Fixture f(1);
    auto& lane = f.shard.lane(0);
    const Args* slot = nullptr;  // the first slot; it comes round every kCap requests
    for (std::size_t round = 0; round < 40; ++round) {
        Args args(41, "k");
        args[0] = "DEL";
        args[1 + round] = std::string(1500, 'k');
        for (std::size_t i = 0; i < kCap; ++i) {
            // Filled in place, as the client thread does.
            Request* r = lane.requests.try_reserve();
            ASSERT_NE(r, nullptr);
            r->args.assign(args.begin(), args.end());
            lane.requests.publish();
            if (slot == nullptr) slot = &r->args;
        }
        ASSERT_EQ(drain(f.shard), kCap);
        pop_all(lane.replies);
        ASSERT_LE(held_bytes(*slot), kMostHeldPerSlot) << "after " << round + 1 << " requests in this slot";
    }
}

// A reply slot may still hold the text of an old reply: here the client only
// reads the bytes, and doesn't move them out.
TEST(ShardMemory, AReplyDoesNotContainTheOldReplyOfItsSlot) {
    Fixture f(1);
    auto& lane = f.shard.lane(0);
    for (std::size_t i = 0; i < 2 * kCap; ++i) {
        ASSERT_TRUE(lane.requests.try_push(request(1, i, {"ECHO", std::to_string(i)})));
        ASSERT_EQ(drain(f.shard), 1u);
        const Reply* reply = lane.replies.front();
        ASSERT_NE(reply, nullptr);
        ASSERT_EQ(reply->bytes, expected({"ECHO", std::to_string(i)}, f.ref)) << "request " << i;
        lane.replies.pop();
    }
}

// ---- run() on its own thread ---------------------------------------------

namespace {

// Runs a shard's loop on its own thread. The shard lives on the heap and the
// thread holds it too, so a test that fails because run() never returns can
// give the thread up (detach) instead of hanging or crashing.
class ShardThread {
public:
    explicit ShardThread(std::size_t lanes)
        : shard_(std::make_shared<Shard>(lanes)), done_(std::make_shared<std::atomic<bool>>()) {
        thread_ = std::thread([shard = shard_, done = done_] {
            shard->run();
            done->store(true);
        });
    }
    ~ShardThread() {
        if (thread_.joinable()) stop_and_join();
    }

    Shard& shard() { return *shard_; }
    bool finished() const { return done_->load(); }

    // stop(), then wait up to `limit` for run() to return.
    bool stop_and_join(std::chrono::milliseconds limit = std::chrono::seconds(2)) {
        shard_->stop();
        const auto deadline = std::chrono::steady_clock::now() + limit;
        while (!done_->load() && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        if (!done_->load()) {
            thread_.detach();
            return false;
        }
        thread_.join();
        return true;
    }

private:
    std::shared_ptr<Shard> shard_;
    std::shared_ptr<std::atomic<bool>> done_;
    std::thread thread_;
};

// Waits up to `limit` for a reply on `q`.
bool wait_reply(Shard::ReplyQueue& q, Reply& out,
                std::chrono::milliseconds limit = std::chrono::seconds(2)) {
    const auto deadline = std::chrono::steady_clock::now() + limit;
    while (!q.try_pop(out)) {
        if (std::chrono::steady_clock::now() >= deadline) return false;
        std::this_thread::yield();
    }
    return true;
}

}  // namespace

TEST(ShardThread, ServesRequestsUntilStopped) {
    ShardThread t(1);
    // Give run() time to go to sleep: the request must wake it.
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    EXPECT_FALSE(t.finished()) << "run() returned before stop()";

    ASSERT_TRUE(t.shard().lane(0).requests.try_push(request(5, 0, {"SET", "k", "v"})));
    t.shard().notify();
    Reply r;
    ASSERT_TRUE(wait_reply(t.shard().lane(0).replies, r)) << "no reply: notify() didn't wake run()?";
    EXPECT_EQ(r.conn, 5);
    EXPECT_EQ(r.bytes, "+OK\r\n");

    EXPECT_TRUE(t.stop_and_join()) << "run() didn't return after stop()";
}

TEST(ShardThread, StopWakesASleepingShard) {
    ShardThread t(1);
    std::this_thread::sleep_for(std::chrono::milliseconds(50));  // asleep by now
    EXPECT_FALSE(t.finished()) << "run() returned before stop()";
    EXPECT_TRUE(t.stop_and_join()) << "run() didn't return after stop()";
}

// The client sends one request and waits for its reply before sending the
// next, so most pushes land just as the shard is deciding to go back to sleep:
// the moment a lost wakeup happens. A lost one leaves the request in the queue
// and the shard asleep, and wait_reply() times out.
//
// A race only shows when the timing falls in its window, so this can pass with
// a lost-wakeup bug: it caught a broken copy in most runs, not all. One client
// thread, because a second one's notify() would wake the shard and hide the
// lost one. Reason about the sleep code too; don't rely on this test alone.
void round_trips(Shard& shard, std::size_t lane, std::uint64_t count, std::atomic<bool>& ok) {
    Shard::Lane& l = shard.lane(lane);
    const std::string key = "k" + std::to_string(lane);
    for (std::uint64_t i = 0; i < count; ++i) {
        while (!l.requests.try_push(request(static_cast<int>(lane), i, {"INCR", key}))) {
            std::this_thread::yield();
        }
        shard.notify();
        Reply r;
        if (!wait_reply(l.replies, r) || r.seq != i ||
            r.bytes != ":" + std::to_string(i + 1) + "\r\n") {
            ok = false;
            return;
        }
    }
}

TEST(ShardThread, NoLostWakeups) {
    ShardThread t(1);
    std::atomic<bool> ok = true;
    round_trips(t.shard(), 0, 200'000, ok);
    EXPECT_TRUE(ok) << "a reply was missing, late or wrong";
    EXPECT_TRUE(t.stop_and_join());
}

// Two client threads at once: notify() is called from two threads, and each
// lane must still get every reply.
TEST(ShardThread, TwoClientThreadsAtOnce) {
    ShardThread t(2);
    std::atomic<bool> ok[2] = {true, true};
    std::thread other([&] { round_trips(t.shard(), 1, 50'000, ok[1]); });
    round_trips(t.shard(), 0, 50'000, ok[0]);
    other.join();
    EXPECT_TRUE(ok[0]) << "lane 0: a reply was missing, late or wrong";
    EXPECT_TRUE(ok[1]) << "lane 1: a reply was missing, late or wrong";
    EXPECT_TRUE(t.stop_and_join());
}
