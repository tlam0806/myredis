#include "util/spsc_queue.hpp"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <thread>
#include <vector>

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

// Working inside the slots: try_reserve() + publish(), front() + pop().

TEST(SpscQueueInPlace, AnItemIsVisibleOnlyAfterPublish) {
    SpscQueue<int, 4> q;
    EXPECT_EQ(q.front(), nullptr);  // empty

    int* slot = q.try_reserve();
    ASSERT_NE(slot, nullptr);
    *slot = 7;
    EXPECT_TRUE(q.empty());
    EXPECT_EQ(q.front(), nullptr);      // not published yet
    EXPECT_EQ(q.try_reserve(), slot);   // still the same slot

    q.publish();
    EXPECT_FALSE(q.empty());
    ASSERT_NE(q.front(), nullptr);
    EXPECT_EQ(*q.front(), 7);
}

TEST(SpscQueueInPlace, AnItemStaysUntilPop) {
    SpscQueue<int, 4> q;
    for (int i = 0; i < 2; ++i) {
        int* slot = q.try_reserve();
        ASSERT_NE(slot, nullptr);
        *slot = i;
        q.publish();
    }
    int* first = q.front();
    ASSERT_NE(first, nullptr);
    EXPECT_EQ(q.front(), first);  // looking doesn't take it out
    EXPECT_EQ(*first, 0);

    q.pop();
    ASSERT_NE(q.front(), nullptr);
    EXPECT_EQ(*q.front(), 1);
    EXPECT_FALSE(q.empty());
    q.pop();
    EXPECT_EQ(q.front(), nullptr);
    EXPECT_TRUE(q.empty());
}

TEST(SpscQueueInPlace, HoldsExactlyCapacityItems) {
    SpscQueue<int, 4> q;
    for (int i = 0; i < 4; ++i) {
        int* slot = q.try_reserve();
        ASSERT_NE(slot, nullptr) << "item " << i;
        *slot = i;
        q.publish();
    }
    EXPECT_EQ(q.try_reserve(), nullptr);  // full
    EXPECT_TRUE(q.full());

    ASSERT_NE(q.front(), nullptr);
    EXPECT_EQ(q.try_reserve(), nullptr);  // the consumer isn't done with it yet
    q.pop();
    int* slot = q.try_reserve();
    ASSERT_NE(slot, nullptr);  // room again
    *slot = 4;
    q.publish();
    EXPECT_EQ(q.try_reserve(), nullptr);

    for (int i = 1; i <= 4; ++i) {
        ASSERT_NE(q.front(), nullptr) << "item " << i;
        EXPECT_EQ(*q.front(), i);
        q.pop();
    }
    EXPECT_EQ(q.front(), nullptr);
}

TEST(SpscQueueInPlace, WorksTogetherWithPushAndPop) {
    SpscQueue<int, 4> q;
    int next_in = 0, next_out = 0;
    for (int round = 0; round < 50; ++round) {
        ASSERT_TRUE(q.try_push(next_in++));
        int* slot = q.try_reserve();
        ASSERT_NE(slot, nullptr);
        *slot = next_in++;
        q.publish();

        ASSERT_NE(q.front(), nullptr);
        ASSERT_EQ(*q.front(), next_out++);
        q.pop();
        int out = -1;
        ASSERT_TRUE(q.try_pop(out));
        ASSERT_EQ(out, next_out++);
    }
    EXPECT_TRUE(q.empty());
}

// The reason these functions exist: the memory of an item stays in its slot, so
// the next item in that slot doesn't have to allocate.
TEST(SpscQueueInPlace, ASlotKeepsTheMemoryOfItsItem) {
    using Args = std::vector<std::string>;
    SpscQueue<Args, 2> q;
    const std::string old_key(40, 'a'), new_key(40, 'b');  // too long to fit inside a std::string

    const std::string* arrays[2];
    const char* texts[2];
    for (int i = 0; i < 2; ++i) {
        Args* slot = q.try_reserve();
        ASSERT_NE(slot, nullptr);
        *slot = {"GET", old_key};
        arrays[i] = slot->data();
        texts[i] = (*slot)[1].data();
        q.publish();
    }
    for (int i = 0; i < 2; ++i) {
        ASSERT_NE(q.front(), nullptr);
        EXPECT_EQ((*q.front())[1], old_key);
        q.pop();
    }
    const Args next = {"GET", new_key};
    for (int i = 0; i < 2; ++i) {
        Args* slot = q.try_reserve();
        ASSERT_NE(slot, nullptr);
        ASSERT_EQ(slot->size(), 2u) << "the old item should still be there";
        slot->assign(next.begin(), next.end());
        EXPECT_EQ(slot->data(), arrays[i]) << "the vector allocated a new array";
        EXPECT_EQ((*slot)[1].data(), texts[i]) << "the string allocated a new block";
        q.publish();
        ASSERT_NE(q.front(), nullptr);
        EXPECT_EQ((*q.front())[1], new_key);
        q.pop();
    }
}

// Two threads and a small queue, with items that own memory. A slot given away
// too early shows up as a wrong text here, or as a data race under TSan.
TEST(SpscQueueInPlace, TwoThreadsKeepEveryItemInOrder) {
    // The number is for TSan: it doesn't see writes made inside the standard
    // library's own code, such as std::string's on macOS.
    struct Item {
        int number = -1;
        std::string text;
    };
    constexpr int kCount = 300'000;
    SpscQueue<Item, 16> q;
    ASSERT_NE(q.try_reserve(), nullptr);
    const auto text = [](int i) { return std::string(30, static_cast<char>('a' + i % 26)) + std::to_string(i); };

    // So that a bug makes the test fail instead of running forever.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
    const auto late = [&] { return std::chrono::steady_clock::now() > deadline; };

    std::thread producer([&] {
        for (int i = 0; i < kCount; ++i) {
            Item* slot;
            while ((slot = q.try_reserve()) == nullptr) {
                if (late()) return;
                std::this_thread::yield();
            }
            slot->number = i;
            slot->text = text(i);
            q.publish();
        }
    });

    int received = 0, wrong = 0;
    while (received < kCount) {
        const Item* item = q.front();
        if (item == nullptr) {
            if (late()) break;
            std::this_thread::yield();
            continue;
        }
        if (item->number != received || item->text != text(received)) ++wrong;
        ++received;
        q.pop();
    }
    producer.join();

    EXPECT_EQ(received, kCount) << "some items never arrived";
    EXPECT_EQ(wrong, 0);
    EXPECT_TRUE(q.empty());
}
