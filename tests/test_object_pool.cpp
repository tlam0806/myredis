// Tests for ObjectPool, the pool of entries that the hash table's slots will
// point into by index (phase 2).
//
// When an ASSERT fails in the middle of a test, the test stops with objects
// still in its pool, and the pool's destructor then aborts on its "every object
// released" assert. The failure message is printed first: read it, not the
// abort.

#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <random>
#include <set>
#include <string>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

#include "store/object_pool.hpp"

using myredis::ObjectPool;

namespace {

// Counts live objects, to catch leaks (count above 0 at the end) and objects
// destroyed twice (count below 0), and counts copies and moves, to check that
// allocate() builds the object in place.
struct Tracked {
    static inline int live = 0;
    static inline int copies_and_moves = 0;
    int v;
    std::string s;

    Tracked(int x, std::string str) : v(x), s(std::move(str)) { ++live; }
    Tracked(const Tracked& other) : v(other.v), s(other.s) { ++live; ++copies_and_moves; }
    Tracked(Tracked&& other) noexcept : v(other.v), s(std::move(other.s)) { ++live; ++copies_and_moves; }
    Tracked& operator=(const Tracked&) = delete;
    Tracked& operator=(Tracked&&) = delete;
    ~Tracked() { --live; }
};

// Can't be copied or moved: only an allocate() that builds in place compiles.
struct Pinned {
    int a;
    std::string b;
    Pinned(int x, std::string y) : a(x), b(std::move(y)) {}
    Pinned(const Pinned&) = delete;
    Pinned(Pinned&&) = delete;
    Pinned& operator=(const Pinned&) = delete;
    Pinned& operator=(Pinned&&) = delete;
};

// Needs more alignment than any built-in type.
struct alignas(64) Wide {
    char c;
    explicit Wide(char x) : c(x) {}
};

// Longer than the 22 characters libc++ keeps inside a std::string, so the text
// is on the heap: reading an object that was destroyed or moved away is then
// a heap use-after-free that AddressSanitizer reports.
std::string long_text(int i) {
    return "value number " + std::to_string(i) + " is long enough to be on the heap";
}

std::size_t round_up(std::size_t n, std::size_t multiple) {
    return (n + multiple - 1) / multiple * multiple;
}

}  // namespace

// ---------------------------------------------------------------------------
// Basics
// ---------------------------------------------------------------------------

TEST(ObjectPool, StartsEmptyWithoutAllocating) {
    ObjectPool<std::string> pool;
    EXPECT_EQ(pool.size(), 0u);
    EXPECT_TRUE(pool.empty());
    EXPECT_EQ(pool.capacity(), 0u);
}

TEST(ObjectPool, AllocateBuildsTheObjectFromItsArguments) {
    ObjectPool<std::string, 8> pool;
    const auto a = pool.allocate(long_text(1));
    const auto b = pool.allocate(5, 'x');  // std::string(5, 'x')
    const auto c = pool.allocate();        // std::string()
    EXPECT_EQ(pool.size(), 3u);
    EXPECT_FALSE(pool.empty());
    EXPECT_EQ(pool[a], long_text(1));
    EXPECT_EQ(pool[b], "xxxxx");
    EXPECT_EQ(pool[c], "");

    pool[b] += "yy";  // operator[] returns the object itself, not a copy
    EXPECT_EQ(pool[b], "xxxxxyy");

    const auto& const_pool = pool;
    static_assert(std::is_same_v<decltype(const_pool[a]), const std::string&>);
    EXPECT_EQ(&const_pool[a], &pool[a]);

    pool.release(a);
    pool.release(b);
    pool.release(c);
    EXPECT_EQ(pool.size(), 0u);
    EXPECT_TRUE(pool.empty());
}

TEST(ObjectPool, IndexesOfLiveObjectsAreDistinct) {
    ObjectPool<int, 16> pool;
    std::set<ObjectPool<int, 16>::Index> seen;
    for (int i = 0; i < 1000; ++i) {
        ASSERT_TRUE(seen.insert(pool.allocate(i)).second) << "index handed out twice, allocation " << i;
    }
    // The pool says nothing about which index an allocation gets: check the
    // values through the indexes it handed out.
    int sum = 0;
    for (auto index : seen) sum += pool[index];
    EXPECT_EQ(sum, 999 * 1000 / 2);
    for (auto index : seen) pool.release(index);
}

TEST(ObjectPool, CapacityGrowsOneChunkAtATime) {
    ObjectPool<int, 8> pool;
    std::vector<ObjectPool<int, 8>::Index> indexes;
    for (int i = 0; i < 100; ++i) {
        indexes.push_back(pool.allocate(i));
        // A chunk is added only when every slot is taken.
        ASSERT_EQ(pool.capacity(), round_up(i + 1, 8)) << "after allocation " << i;
    }
    for (auto index : indexes) pool.release(index);
    EXPECT_EQ(pool.capacity(), 104u) << "releasing doesn't free chunks";
}

TEST(ObjectPool, ReleasedSlotsAreReused) {
    ObjectPool<std::string, 16> pool;
    std::vector<ObjectPool<std::string, 16>::Index> indexes;
    for (int i = 0; i < 100; ++i) indexes.push_back(pool.allocate(long_text(i)));
    const std::size_t capacity = pool.capacity();
    EXPECT_EQ(capacity, 112u);

    // Release everything, allocate as many again: no new chunk.
    for (auto index : indexes) pool.release(index);
    indexes.clear();
    for (int i = 0; i < 100; ++i) indexes.push_back(pool.allocate(long_text(i)));
    EXPECT_EQ(pool.capacity(), capacity);

    // Release every other object, in a scattered order, then fill the holes.
    for (std::size_t i = 0; i < indexes.size(); i += 2) pool.release(indexes[i]);
    for (std::size_t i = 0; i < indexes.size(); i += 2) indexes[i] = pool.allocate(long_text(1000 + static_cast<int>(i)));
    EXPECT_EQ(pool.capacity(), capacity);
    EXPECT_EQ(pool.size(), 100u);
    for (std::size_t i = 0; i < indexes.size(); ++i) {
        const int expected = i % 2 == 0 ? 1000 + static_cast<int>(i) : static_cast<int>(i);
        ASSERT_EQ(pool[indexes[i]], long_text(expected)) << i;
    }
    for (auto index : indexes) pool.release(index);
}

TEST(ObjectPool, BuildsInPlaceAndDestroysExactlyOnce) {
    Tracked::live = 0;
    Tracked::copies_and_moves = 0;
    {
        ObjectPool<Tracked, 4> pool;
        std::vector<ObjectPool<Tracked, 4>::Index> indexes;
        for (int i = 0; i < 50; ++i) indexes.push_back(pool.allocate(i, long_text(i)));
        EXPECT_EQ(Tracked::live, 50);
        EXPECT_EQ(Tracked::copies_and_moves, 0) << "allocate() must build the object in place";

        for (int i = 0; i < 50; i += 2) pool.release(indexes[static_cast<std::size_t>(i)]);
        EXPECT_EQ(Tracked::live, 25) << "release() must destroy the object";

        for (int i = 0; i < 50; i += 2) indexes[static_cast<std::size_t>(i)] = pool.allocate(-i, long_text(-i));
        EXPECT_EQ(Tracked::live, 50);
        EXPECT_EQ(Tracked::copies_and_moves, 0) << "growing or reusing slots must not move objects";
        for (int i = 0; i < 50; ++i) {
            const int expected = i % 2 == 0 ? -i : i;
            ASSERT_EQ(pool[indexes[static_cast<std::size_t>(i)]].v, expected);
            ASSERT_EQ(pool[indexes[static_cast<std::size_t>(i)]].s, long_text(expected));
        }
        for (auto index : indexes) pool.release(index);
        EXPECT_EQ(Tracked::live, 0);
    }
    EXPECT_EQ(Tracked::live, 0) << "the pool must not destroy released objects again";
}

TEST(ObjectPool, WorksWithTypesThatCannotBeMoved) {
    ObjectPool<Pinned, 4> pool;
    std::vector<ObjectPool<Pinned, 4>::Index> indexes;
    for (int i = 0; i < 20; ++i) indexes.push_back(pool.allocate(i, long_text(i)));
    for (int i = 0; i < 20; ++i) {
        ASSERT_EQ(pool[indexes[static_cast<std::size_t>(i)]].a, i);
        ASSERT_EQ(pool[indexes[static_cast<std::size_t>(i)]].b, long_text(i));
    }
    for (auto index : indexes) pool.release(index);
}

// ---------------------------------------------------------------------------
// Memory layout
// ---------------------------------------------------------------------------

TEST(ObjectPool, ObjectsNeverMoveWhenThePoolGrows) {
    ObjectPool<std::string, 4> pool;
    const auto first = pool.allocate(long_text(0));
    std::string* const address = &pool[first];

    std::vector<ObjectPool<std::string, 4>::Index> indexes;
    for (int i = 1; i <= 10'000; ++i) indexes.push_back(pool.allocate(long_text(i)));
    ASSERT_GE(pool.capacity(), 10'001u);

    EXPECT_EQ(&pool[first], address) << "adding chunks must not move existing objects";
    EXPECT_EQ(*address, long_text(0)) << "a pointer taken before growing must still work";
    for (int i = 1; i <= 10'000; ++i) {
        ASSERT_EQ(pool[indexes[static_cast<std::size_t>(i - 1)]], long_text(i)) << i;
    }
    pool.release(first);
    for (auto index : indexes) pool.release(index);
}

TEST(ObjectPool, RespectsTheAlignmentOfT) {
    ObjectPool<Wide, 16> pool;
    std::vector<ObjectPool<Wide, 16>::Index> indexes;
    for (int i = 0; i < 300; ++i) {
        indexes.push_back(pool.allocate(static_cast<char>(i)));
        const auto address = reinterpret_cast<std::uintptr_t>(&pool[indexes.back()]);
        ASSERT_EQ(address % alignof(Wide), 0u) << "object " << i << " is misaligned";
    }
    for (int i = 0; i < 300; ++i) {
        ASSERT_EQ(pool[indexes[static_cast<std::size_t>(i)]].c, static_cast<char>(i));
    }
    for (auto index : indexes) pool.release(index);
}

TEST(ObjectPool, WorksWithObjectsSmallerThanAnIndex) {
    // A released slot must remember the next free one somewhere, even when T
    // is 1 byte.
    ObjectPool<std::uint8_t, 32> pool;
    std::vector<ObjectPool<std::uint8_t, 32>::Index> indexes;
    for (int i = 0; i < 1000; ++i) indexes.push_back(pool.allocate(static_cast<std::uint8_t>(i)));
    const std::size_t capacity = pool.capacity();
    for (std::size_t i = 1; i < indexes.size(); i += 2) pool.release(indexes[i]);
    for (std::size_t i = 1; i < indexes.size(); i += 2) indexes[i] = pool.allocate(static_cast<std::uint8_t>(255 - i % 256));
    EXPECT_EQ(pool.capacity(), capacity);
    for (std::size_t i = 0; i < indexes.size(); ++i) {
        const auto expected = static_cast<std::uint8_t>(i % 2 == 0 ? i % 256 : 255 - i % 256);
        ASSERT_EQ(pool[indexes[i]], expected) << i;
    }
    for (auto index : indexes) pool.release(index);
}

TEST(ObjectPool, ReserveAvoidsGrowing) {
    ObjectPool<std::string, 64> pool;
    pool.reserve(1000);
    const std::size_t capacity = pool.capacity();
    EXPECT_GE(capacity, 1000u);
    EXPECT_EQ(capacity % 64, 0u);
    EXPECT_EQ(pool.size(), 0u);

    std::vector<ObjectPool<std::string, 64>::Index> indexes;
    for (int i = 0; i < 1000; ++i) indexes.push_back(pool.allocate(long_text(i)));
    EXPECT_EQ(pool.capacity(), capacity) << "reserve(1000) then 1000 allocations";

    pool.reserve(10);
    EXPECT_EQ(pool.capacity(), capacity) << "reserve never shrinks";

    // reserve counts the objects already there.
    pool.reserve(3000);
    const std::size_t bigger = pool.capacity();
    EXPECT_GE(bigger, 3000u);
    for (int i = 1000; i < 3000; ++i) indexes.push_back(pool.allocate(long_text(i)));
    EXPECT_EQ(pool.capacity(), bigger);
    for (int i = 0; i < 3000; ++i) ASSERT_EQ(pool[indexes[static_cast<std::size_t>(i)]], long_text(i));
    for (auto index : indexes) pool.release(index);
}

TEST(ObjectPool, LargeChunksWorkLikeSmallOnes) {
    // The default chunk size, past the first chunk.
    ObjectPool<std::string> pool;
    const std::size_t n = ObjectPool<std::string>::kChunkSize + 1000;
    std::vector<ObjectPool<std::string>::Index> indexes;
    indexes.reserve(n);
    for (std::size_t i = 0; i < n; ++i) indexes.push_back(pool.allocate(std::to_string(i)));
    EXPECT_EQ(pool.capacity(), 2 * ObjectPool<std::string>::kChunkSize);
    for (std::size_t i = 0; i < n; i += 997) ASSERT_EQ(pool[indexes[i]], std::to_string(i));
    for (auto index : indexes) pool.release(index);
    EXPECT_TRUE(pool.empty());
}

// ---------------------------------------------------------------------------
// Moving and destroying
// ---------------------------------------------------------------------------

static_assert(!std::is_copy_constructible_v<ObjectPool<std::string>>);
static_assert(!std::is_copy_assignable_v<ObjectPool<std::string>>);
static_assert(std::is_nothrow_move_constructible_v<ObjectPool<std::string>>);
static_assert(std::is_nothrow_move_assignable_v<ObjectPool<std::string>>);

TEST(ObjectPool, MovingTakesTheChunks) {
    ObjectPool<std::string, 8> a;
    std::vector<ObjectPool<std::string, 8>::Index> indexes;
    for (int i = 0; i < 50; ++i) indexes.push_back(a.allocate(long_text(i)));
    std::string* const address = &a[indexes[7]];

    ObjectPool<std::string, 8> b(std::move(a));
    EXPECT_EQ(b.size(), 50u);
    EXPECT_EQ(b.capacity(), 56u);
    EXPECT_EQ(&b[indexes[7]], address) << "a move takes the chunks, it doesn't copy objects";
    for (int i = 0; i < 50; ++i) ASSERT_EQ(b[indexes[static_cast<std::size_t>(i)]], long_text(i));

    // The moved-from pool is empty and still usable.
    EXPECT_EQ(a.size(), 0u);      // NOLINT(bugprone-use-after-move)
    EXPECT_EQ(a.capacity(), 0u);  // NOLINT(bugprone-use-after-move)
    const auto in_a = a.allocate(long_text(-1));
    EXPECT_EQ(a[in_a], long_text(-1));
    a.release(in_a);

    // Move assignment into a pool with no live objects, but a chunk of its own,
    // which the assignment must free rather than hand to `b`.
    ObjectPool<std::string, 8> c;
    c.release(c.allocate(long_text(-2)));
    ASSERT_EQ(c.capacity(), 8u);
    c = std::move(b);
    EXPECT_EQ(c.size(), 50u);
    EXPECT_EQ(&c[indexes[7]], address);
    EXPECT_EQ(b.size(), 0u);      // NOLINT(bugprone-use-after-move)
    EXPECT_EQ(b.capacity(), 0u);  // NOLINT(bugprone-use-after-move)

    // The new owner keeps working: release some, reuse the slots.
    for (std::size_t i = 0; i < indexes.size(); i += 3) c.release(indexes[i]);
    for (std::size_t i = 0; i < indexes.size(); i += 3) indexes[i] = c.allocate(long_text(500));
    EXPECT_EQ(c.capacity(), 56u);
    for (auto index : indexes) c.release(index);
}

#ifndef NDEBUG
TEST(ObjectPoolDeathTest, DestroyingAPoolThatStillHoldsObjectsIsCaught) {
    // The pool can't destroy objects it doesn't know are live, so this is a
    // bug in the owner, caught by an assert in debug builds.
    EXPECT_DEATH(
        {
            ObjectPool<int> pool;
            pool.allocate(1);
        },
        "");
}
#endif

// ---------------------------------------------------------------------------
// Random operations
// ---------------------------------------------------------------------------

TEST(ObjectPool, RandomOperationsMatchAModel) {
    // Small chunks, so indexes cross many chunk boundaries.
    using Pool = ObjectPool<std::string, 16>;
    std::mt19937 rng(11);
    Pool pool;
    std::unordered_map<Pool::Index, std::string> model;
    std::vector<Pool::Index> live;  // the keys of model, to pick one at random
    std::size_t peak = 0;
    for (int step = 0; step < 200'000; ++step) {
        // Drift between growing and shrinking, so slots are released and
        // reused many times.
        const bool grow_phase = (step / 20'000) % 2 == 0;
        const unsigned op = rng() % 10;
        if (live.empty() || op < (grow_phase ? 5u : 3u)) {
            std::string text = long_text(step);
            const Pool::Index index = pool.allocate(text);
            ASSERT_EQ(model.count(index), 0u) << "step " << step << ": index " << index << " is still live";
            model.emplace(index, std::move(text));
            live.push_back(index);
        } else if (op < 7) {
            const std::size_t pick = rng() % live.size();
            const Pool::Index index = live[pick];
            pool.release(index);
            model.erase(index);
            live[pick] = live.back();
            live.pop_back();
        } else if (op < 9) {
            const Pool::Index index = live[rng() % live.size()];
            ASSERT_EQ(pool[index], model.at(index)) << "step " << step;
        } else {
            const Pool::Index index = live[rng() % live.size()];
            pool[index] = model.at(index) = long_text(-step);
        }
        ASSERT_EQ(pool.size(), model.size()) << "step " << step;
        peak = std::max(peak, model.size());
        ASSERT_EQ(pool.capacity() % 16, 0u) << "step " << step;
        ASSERT_LE(pool.capacity(), round_up(peak, 16))
            << "step " << step << ": a chunk was added while a released slot was free";
    }
    for (const auto& [index, text] : model) ASSERT_EQ(pool[index], text);
    for (auto index : live) pool.release(index);
    EXPECT_TRUE(pool.empty());
}
