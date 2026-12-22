// Tests for ReorderBuffer (server/reorder_buffer.hpp). No threads, no sockets.

#include "server/reorder_buffer.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <random>
#include <string>
#include <vector>

using myredis::ReorderBuffer;

namespace {

// What this drain() call appends.
std::string drained(ReorderBuffer& b) {
    std::string out;
    b.drain(out);
    return out;
}

}  // namespace

TEST(ReorderBuffer, StartsEmpty) {
    ReorderBuffer b(4);
    EXPECT_TRUE(b.empty());
    EXPECT_FALSE(b.full());
    EXPECT_EQ(drained(b), "");
}

TEST(ReorderBuffer, NumbersCommandsFromZero) {
    ReorderBuffer b(4);
    EXPECT_EQ(b.reserve(), 0u);
    EXPECT_EQ(b.reserve(), 1u);
    EXPECT_EQ(b.reserve(), 2u);
}

TEST(ReorderBuffer, HoldsRepliesBackUntilTheirTurn) {
    ReorderBuffer b(4);
    for (int i = 0; i < 3; ++i) b.reserve();

    b.put(2, "two ");
    EXPECT_EQ(drained(b), "");  // still waiting for 0
    b.put(0, "zero ");
    EXPECT_EQ(drained(b), "zero ");  // stops at the gap: 1 is missing
    b.put(1, "one ");
    EXPECT_EQ(drained(b), "one two ");
    EXPECT_EQ(drained(b), "");  // each reply comes out once
}

TEST(ReorderBuffer, DrainAppends) {
    ReorderBuffer b(4);
    b.put(b.reserve(), "new");
    std::string out = "unsent ";
    b.drain(out);
    EXPECT_EQ(out, "unsent new");
}

TEST(ReorderBuffer, EmptyOnlyOnceEveryReplyIsDrained) {
    ReorderBuffer b(4);
    b.reserve();
    b.reserve();
    EXPECT_FALSE(b.empty());  // no reply yet
    b.put(1, "b");
    b.put(0, "a");
    EXPECT_FALSE(b.empty()) << "replies arrived, but nobody has drained them";
    EXPECT_EQ(drained(b), "ab");
    EXPECT_TRUE(b.empty());
}

TEST(ReorderBuffer, FullCountsCommandsNotReplies) {
    ReorderBuffer b(3);
    for (int i = 0; i < 3; ++i) {
        EXPECT_FALSE(b.full());
        b.reserve();
    }
    EXPECT_TRUE(b.full());

    b.put(1, "b");
    EXPECT_EQ(drained(b), "");
    EXPECT_TRUE(b.full()) << "reply 1 can't leave before reply 0: no room yet";
    b.put(0, "a");
    EXPECT_TRUE(b.full()) << "only drain() makes room";
    EXPECT_EQ(drained(b), "ab");
    EXPECT_FALSE(b.full());

    EXPECT_EQ(b.reserve(), 3u);  // two slots are free again
    EXPECT_FALSE(b.full());
    EXPECT_EQ(b.reserve(), 4u);
    EXPECT_TRUE(b.full());
}

TEST(ReorderBuffer, AnOldReplyDoesNotComeBackWhenItsSlotIsReused) {
    ReorderBuffer b(2);
    for (std::uint64_t i = 0; i < 2; ++i) b.put(b.reserve(), "old");
    EXPECT_EQ(drained(b), "oldold");

    // Commands 2 and 3 use the same slots, and nobody has answered them.
    b.reserve();
    b.reserve();
    EXPECT_EQ(drained(b), "");
    b.put(3, "3");
    EXPECT_EQ(drained(b), "");
    b.put(2, "2");
    EXPECT_EQ(drained(b), "23");
}

TEST(ReorderBuffer, CapacityOfOne) {
    ReorderBuffer b(1);
    for (std::uint64_t i = 0; i < 5; ++i) {
        EXPECT_TRUE(b.empty());
        EXPECT_EQ(b.reserve(), i);
        EXPECT_TRUE(b.full());
        EXPECT_EQ(drained(b), "");
        b.put(i, std::to_string(i));
        EXPECT_EQ(drained(b), std::to_string(i));
        EXPECT_FALSE(b.full());
    }
}

// Random reserves, answers in random order and drains, far past the capacity.
// The output must be every reply once, in order, and full() / empty() must
// match a simple count of the outstanding commands.
TEST(ReorderBuffer, RandomOrderAlwaysComesOutInOrder) {
    for (const std::size_t capacity : {2u, 5u, 16u}) {  // 5: not a power of two
        SCOPED_TRACE("capacity " + std::to_string(capacity));
        std::mt19937 rng(12345);
        ReorderBuffer b(capacity);
        std::vector<std::uint64_t> unanswered;
        std::vector<bool> answered;  // by sequence number
        std::uint64_t next = 0, first = 0;  // outstanding: [first, next)
        std::string out, expected;

        for (int step = 0; step < 20'000; ++step) {
            switch (rng() % 3) {
                case 0:
                    if (next - first == capacity) break;
                    ASSERT_EQ(b.reserve(), next);
                    unanswered.push_back(next++);
                    answered.push_back(false);
                    break;
                case 1: {
                    if (unanswered.empty()) break;
                    std::swap(unanswered[rng() % unanswered.size()], unanswered.back());
                    const std::uint64_t seq = unanswered.back();
                    unanswered.pop_back();
                    b.put(seq, std::to_string(seq) + ",");
                    answered[seq] = true;
                    break;
                }
                case 2:
                    b.drain(out);
                    while (first < next && answered[first]) {
                        expected += std::to_string(first++) + ",";
                    }
                    ASSERT_EQ(out.size(), expected.size()) << "step " << step;
                    break;
            }
            ASSERT_EQ(b.full(), next - first == capacity) << "step " << step;
            ASSERT_EQ(b.empty(), next == first) << "step " << step;
        }
        EXPECT_TRUE(out == expected);
        EXPECT_GT(first, 100 * capacity);  // the ring went round many times
    }
}
