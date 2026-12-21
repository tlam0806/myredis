#include "util/spsc_queue.hpp"

#include <gtest/gtest.h>

#include <atomic>
#include <cstdint>
#include <memory>
#include <thread>

using myredis::SpscQueue;

TEST(SpscQueue, StartsEmpty) {
    SpscQueue<int, 4> q;
    EXPECT_TRUE(q.empty());
    int out = -1;
    EXPECT_FALSE(q.try_pop(out));
    EXPECT_EQ(out, -1);  // untouched
}

TEST(SpscQueue, PopsInPushOrder) {
    SpscQueue<int, 8> q;
    for (int i = 0; i < 5; ++i) ASSERT_TRUE(q.try_push(i));
    EXPECT_FALSE(q.empty());
    for (int i = 0; i < 5; ++i) {
        int out = -1;
        ASSERT_TRUE(q.try_pop(out));
        EXPECT_EQ(out, i);
    }
    EXPECT_TRUE(q.empty());
}

TEST(SpscQueue, HoldsExactlyCapacityItems) {
    SpscQueue<int, 4> q;
    for (int i = 0; i < 4; ++i) ASSERT_TRUE(q.try_push(i));
    EXPECT_FALSE(q.try_push(99));  // full

    int out = -1;
    ASSERT_TRUE(q.try_pop(out));
    EXPECT_EQ(out, 0);
    EXPECT_TRUE(q.try_push(4));  // one slot free again
    EXPECT_FALSE(q.try_push(5));

    for (int i = 1; i <= 4; ++i) {
        ASSERT_TRUE(q.try_pop(out));
        EXPECT_EQ(out, i);  // 99 and 5 were never stored
    }
    EXPECT_FALSE(q.try_pop(out));
}

TEST(SpscQueue, FullTellsWhetherAPushWouldFail) {
    SpscQueue<int, 4> q;
    for (int i = 0; i < 4; ++i) {
        EXPECT_FALSE(q.full());
        ASSERT_TRUE(q.try_push(i));
    }
    EXPECT_TRUE(q.full());
    EXPECT_FALSE(q.try_push(4));

    int out = -1;
    ASSERT_TRUE(q.try_pop(out));
    EXPECT_FALSE(q.full());  // the consumer made room: full() must see it
    EXPECT_TRUE(q.try_push(4));
    EXPECT_TRUE(q.full());
}

TEST(SpscQueue, WrapsAroundManyTimes) {
    SpscQueue<int, 4> q;
    int next_push = 0, next_pop = 0;
    // Push 3, pop 2 each round: positions run far past the capacity.
    for (int round = 0; round < 100; ++round) {
        for (int k = 0; k < 3 && q.try_push(next_push); ++k) ++next_push;
        for (int k = 0; k < 2; ++k) {
            int out = -1;
            if (!q.try_pop(out)) break;
            ASSERT_EQ(out, next_pop++);
        }
    }
    int out = -1;
    while (q.try_pop(out)) ASSERT_EQ(out, next_pop++);
    EXPECT_EQ(next_pop, next_push);
    EXPECT_GT(next_push, 100);
}

TEST(SpscQueue, MovesOnlyTypes) {
    SpscQueue<std::unique_ptr<int>, 2> q;
    ASSERT_TRUE(q.try_push(std::make_unique<int>(7)));
    ASSERT_TRUE(q.try_push(std::make_unique<int>(8)));

    auto rejected = std::make_unique<int>(9);
    EXPECT_FALSE(q.try_push(std::move(rejected)));
    ASSERT_NE(rejected, nullptr);  // a failed push doesn't consume the value
    EXPECT_EQ(*rejected, 9);

    std::unique_ptr<int> out;
    ASSERT_TRUE(q.try_pop(out));
    EXPECT_EQ(*out, 7);
    ASSERT_TRUE(q.try_pop(out));
    EXPECT_EQ(*out, 8);
}

TEST(SpscQueue, CountersAndSlotsAreOnSeparateCacheLines) {
    EXPECT_GE(sizeof(SpscQueue<int, 4>), 3 * myredis::kCacheLine);
    EXPECT_EQ(alignof(SpscQueue<int, 4>), myredis::kCacheLine);
}

// One producer thread, one consumer thread, a small queue so both sides keep
// hitting full and empty. Every value must arrive once, in order. Run it under
// the tsan preset too: TSan reports a missing acquire/release as a data race
// on the slots.
TEST(SpscQueue, TwoThreadsKeepEveryValueInOrder) {
    constexpr std::uint64_t kCount = 1'000'000;
    SpscQueue<std::uint64_t, 64> q;

    std::thread producer([&] {
        for (std::uint64_t i = 0; i < kCount; ++i) {
            while (!q.try_push(i)) std::this_thread::yield();
        }
    });

    std::uint64_t expected = 0;
    bool in_order = true;
    while (expected < kCount) {
        std::uint64_t v;
        if (!q.try_pop(v)) {
            std::this_thread::yield();
            continue;
        }
        if (v != expected) in_order = false;
        ++expected;
    }
    producer.join();

    EXPECT_TRUE(in_order);
    EXPECT_TRUE(q.empty());
}

// The shard checks full() before taking a request it can't answer. Across
// threads, a false from full() must still guarantee the push that follows.
TEST(SpscQueue, PushAfterNotFullAlwaysSucceedsAcrossThreads) {
    constexpr std::uint64_t kCount = 1'000'000;
    SpscQueue<std::uint64_t, 64> q;
    std::atomic<bool> push_failed = false;

    std::thread producer([&] {
        for (std::uint64_t i = 0; i < kCount; ++i) {
            while (q.full()) std::this_thread::yield();
            if (!q.try_push(i)) push_failed = true;
        }
    });

    std::uint64_t expected = 0;
    bool in_order = true;
    while (expected < kCount && !push_failed) {
        std::uint64_t v;
        if (!q.try_pop(v)) {
            std::this_thread::yield();
            continue;
        }
        if (v != expected) in_order = false;
        ++expected;
    }
    producer.join();

    EXPECT_FALSE(push_failed);
    EXPECT_TRUE(in_order);
}
