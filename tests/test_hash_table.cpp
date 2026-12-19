// Tests for HashTable, the Robin Hood hash table that will replace
// std::unordered_map inside Store (phase 2).

#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <memory>
#include <random>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <vector>

#if defined(__APPLE__)
#include <mach/mach.h>
#elif defined(__linux__)
#include <fstream>
#include <unistd.h>
#endif

#include "store/hash_table.hpp"

using myredis::HashTable;

namespace {

// With a good hash and Robin Hood probing, no element should be further than
// this from its home slot in the tables below (at most about 76% full).
// Measured on a correct draft: 22-24 over 29 random seeds. Plain linear
// probing reached 113-225 on the same keys.
constexpr std::size_t kShortProbe = 40;

bool is_power_of_two(std::size_t n) {
    return n != 0 && (n & (n - 1)) == 0;
}

// Counts live objects, to catch leaks (count above 0 at the end) and objects
// destroyed twice (count below 0). It has no default constructor on purpose:
// the table must not need one, so its slots can't be a std::vector of
// default-built elements.
struct Tracked {
    static inline int live = 0;
    int v;

    explicit Tracked(int x) : v(x) { ++live; }
    Tracked(const Tracked& other) : v(other.v) { ++live; }
    Tracked(Tracked&& other) noexcept : v(other.v) { ++live; }
    Tracked& operator=(const Tracked&) = default;
    Tracked& operator=(Tracked&&) noexcept = default;
    ~Tracked() { --live; }

    bool operator==(const Tracked& other) const { return v == other.v; }
};

struct TrackedHash {
    std::size_t operator()(const Tracked& t) const { return std::hash<int>{}(t.v); }
};

using TrackedTable = HashTable<Tracked, Tracked, TrackedHash>;

// Every key gets the same hash: the worst case.
struct ConstantHash {
    std::size_t value = 0;
    std::size_t operator()(int) const { return value; }
};

// A weak hash: 64 neighbouring keys share a hash, which makes long clusters.
struct CoarseHash {
    std::size_t operator()(int key) const { return static_cast<std::size_t>(key) / 64; }
};

using StringTable = HashTable<std::string, int, std::hash<std::string_view>>;

}  // namespace

// ---------------------------------------------------------------------------
// Basics
// ---------------------------------------------------------------------------

TEST(HashTable, StartsEmptyWithoutAllocating) {
    HashTable<int, int> t;
    EXPECT_EQ(t.size(), 0u);
    EXPECT_TRUE(t.empty());
    EXPECT_EQ(t.capacity(), 0u);
    EXPECT_EQ(t.find(1), nullptr);
    EXPECT_FALSE(t.erase(1));
    EXPECT_EQ(t.max_probe_distance(), 0u);
}

TEST(HashTable, InsertThenFind) {
    HashTable<int, int> t;
    auto [v, inserted] = t.try_emplace(7, 70);
    ASSERT_NE(v, nullptr);
    EXPECT_TRUE(inserted);
    EXPECT_EQ(*v, 70);
    EXPECT_EQ(t.size(), 1u);
    EXPECT_FALSE(t.empty());

    ASSERT_NE(t.find(7), nullptr);
    EXPECT_EQ(*t.find(7), 70);
    EXPECT_EQ(t.find(8), nullptr);

    *t.find(7) = 71;  // values can be changed in place
    EXPECT_EQ(*t.find(7), 71);
}

TEST(HashTable, FindWorksOnAConstTable) {
    HashTable<int, int> t;
    t.try_emplace(1, 10);
    const auto& c = t;
    static_assert(std::is_same_v<decltype(c.find(1)), const int*>);
    ASSERT_NE(c.find(1), nullptr);
    EXPECT_EQ(*c.find(1), 10);
    EXPECT_EQ(c.find(2), nullptr);
}

TEST(HashTable, TryEmplaceKeepsTheExistingValue) {
    HashTable<int, std::unique_ptr<int>> t;
    t.try_emplace(1, std::make_unique<int>(10));
    auto p = std::make_unique<int>(20);
    auto [v, inserted] = t.try_emplace(1, std::move(p));
    EXPECT_FALSE(inserted);
    ASSERT_NE(v, nullptr);
    ASSERT_NE(*v, nullptr);
    EXPECT_EQ(**v, 10);
    EXPECT_NE(p, nullptr) << "the argument must not be moved from when the key exists";
    EXPECT_EQ(t.size(), 1u);
}

TEST(HashTable, EraseRemovesOnlyThatKey) {
    HashTable<int, int> t;
    for (int k = 0; k < 10; ++k) t.try_emplace(k, k * 10);
    EXPECT_TRUE(t.erase(3));
    EXPECT_FALSE(t.erase(3));
    EXPECT_EQ(t.size(), 9u);
    EXPECT_EQ(t.find(3), nullptr);
    for (int k = 0; k < 10; ++k) {
        if (k == 3) continue;
        ASSERT_NE(t.find(k), nullptr) << k;
        EXPECT_EQ(*t.find(k), k * 10) << k;
    }
    auto [v, inserted] = t.try_emplace(3, 33);
    EXPECT_TRUE(inserted);
    ASSERT_NE(v, nullptr);
    EXPECT_EQ(*v, 33);
}

TEST(HashTable, StringKeysCanBeLookedUpWithStringViews) {
    const std::string keys[] = {"", "a", "key:1", std::string("a\0b", 3), std::string("a\0c", 3),
                                std::string(100, 'x')};
    StringTable t;
    for (int i = 0; i < 6; ++i) {
        EXPECT_TRUE(t.try_emplace(std::string_view(keys[i]), i).second) << i;
    }
    for (int i = 0; i < 6; ++i) {
        const int* v = t.find(std::string_view(keys[i]));
        ASSERT_NE(v, nullptr) << i;
        EXPECT_EQ(*v, i);
    }
    EXPECT_EQ(t.find(std::string_view("a\0d", 3)), nullptr);
    EXPECT_EQ(t.find(std::string_view("key:")), nullptr);
    EXPECT_TRUE(t.erase(std::string_view("key:1")));
    EXPECT_EQ(t.size(), 5u);
}

TEST(HashTable, HoldsManyKeys) {
    constexpr int n = 100'000;
    HashTable<int, int> t;
    for (int k = 0; k < n; ++k) ASSERT_TRUE(t.try_emplace(k, -k).second) << k;
    EXPECT_EQ(t.size(), static_cast<std::size_t>(n));
    for (int k = 0; k < n; ++k) {
        const int* v = t.find(k);
        ASSERT_NE(v, nullptr) << k;
        ASSERT_EQ(*v, -k);
    }
    EXPECT_EQ(t.find(n), nullptr);

    for (int k = 0; k < n; k += 2) ASSERT_TRUE(t.erase(k)) << k;
    EXPECT_EQ(t.size(), static_cast<std::size_t>(n / 2));
    for (int k = 0; k < n; ++k) ASSERT_EQ(t.find(k) != nullptr, k % 2 == 1) << k;
}

// ---------------------------------------------------------------------------
// Size of the table
// ---------------------------------------------------------------------------

TEST(HashTable, CapacityIsAPowerOfTwoAndNeverTooFull) {
    HashTable<int, int> t;
    for (int k = 0; k < 20'000; ++k) {
        t.try_emplace(k, k);
        const std::size_t cap = t.capacity();
        ASSERT_TRUE(is_power_of_two(cap)) << cap;
        // At most 95% full, and not mostly empty either.
        ASSERT_LE(t.size() * 100, cap * 95) << "size " << t.size() << ", capacity " << cap;
        ASSERT_LE(cap, std::max<std::size_t>(64, 4 * t.size())) << "size " << t.size();
    }
}

TEST(HashTable, ReserveAvoidsRegrowing) {
    HashTable<int, int> t;
    t.reserve(1000);
    const std::size_t cap = t.capacity();
    ASSERT_TRUE(is_power_of_two(cap)) << cap;
    for (int k = 0; k < 1000; ++k) t.try_emplace(k, k);
    EXPECT_EQ(t.capacity(), cap) << "no regrowth for the 1000 reserved elements";

    t.reserve(10);
    EXPECT_EQ(t.capacity(), cap) << "reserve never shrinks";

    t.reserve(5000);  // grows a table that already holds elements
    EXPECT_GE(t.capacity(), 5000u);
    for (int k = 0; k < 1000; ++k) {
        ASSERT_NE(t.find(k), nullptr) << k;
        ASSERT_EQ(*t.find(k), k);
    }
}

// ---------------------------------------------------------------------------
// Collisions and Robin Hood
// ---------------------------------------------------------------------------

TEST(HashTable, WorksWhenEveryKeyCollides) {
    // One cluster of 300 elements. With 20 different constants, the cluster
    // starts at different places, so some of them wrap past the end of the
    // array back to slot 0.
    for (std::size_t c = 0; c < 20; ++c) {
        SCOPED_TRACE("every key hashes to " + std::to_string(c));
        HashTable<int, int, ConstantHash> t(ConstantHash{c});
        for (int k = 0; k < 300; ++k) ASSERT_TRUE(t.try_emplace(k, k).second) << k;
        EXPECT_EQ(t.max_probe_distance(), 299u) << "300 elements, all with the same home slot";

        for (int k = 0; k < 300; k += 3) ASSERT_TRUE(t.erase(k)) << k;
        EXPECT_EQ(t.max_probe_distance(), t.size() - 1)
            << "backward shift closes every gap that erase leaves";
        for (int k = 0; k < 300; ++k) {
            const int* v = t.find(k);
            if (k % 3 == 0) {
                ASSERT_EQ(v, nullptr) << k;
            } else {
                ASSERT_NE(v, nullptr) << k;
                ASSERT_EQ(*v, k);
            }
        }

        for (int k = 0; k < 300; k += 3) ASSERT_TRUE(t.try_emplace(k, -k).second) << k;
        EXPECT_EQ(t.size(), 300u);
        for (int k = 0; k < 300; ++k) {
            const int* v = t.find(k);
            ASSERT_NE(v, nullptr) << k;
            ASSERT_EQ(*v, k % 3 == 0 ? -k : k);
        }
    }
}

TEST(HashTable, MixesTheHashBeforeUsingItsLowBits) {
    // std::hash<int> returns the number itself. Multiples of 1024 all end in
    // ten 0 bits: without mixing, they would all get the same home slot.
    HashTable<int, int> t;
    for (int k = 0; k < 20'000; ++k) t.try_emplace(k * 1024, k);
    EXPECT_LE(t.max_probe_distance(), kShortProbe);
    for (int k = 0; k < 20'000; ++k) {
        ASSERT_NE(t.find(k * 1024), nullptr) << k;
        ASSERT_EQ(*t.find(k * 1024), k);
    }
}

TEST(HashTable, RobinHoodKeepsProbesShort) {
    // 150,000 different random keys: the first 100,000 go in now, the rest later.
    std::mt19937 rng(1);
    std::vector<int> keys(150'000);
    for (int i = 0; i < 150'000; ++i) keys[i] = i;
    std::shuffle(keys.begin(), keys.end(), rng);
    for (int& k : keys) k = k * 7919 + static_cast<int>(rng() % 7919);  // spread out, still different

    HashTable<int, int> t;
    for (int i = 0; i < 100'000; ++i) ASSERT_TRUE(t.try_emplace(keys[i], i).second) << i;
    EXPECT_LE(t.max_probe_distance(), kShortProbe) << "after inserting";

    // Churn: erase half, insert 50,000 new keys. Backward shift must keep the
    // distances as short as in a fresh table.
    for (int i = 0; i < 50'000; ++i) ASSERT_TRUE(t.erase(keys[i])) << i;
    for (int i = 100'000; i < 150'000; ++i) ASSERT_TRUE(t.try_emplace(keys[i], i).second) << i;
    EXPECT_EQ(t.size(), 100'000u);
    EXPECT_LE(t.max_probe_distance(), kShortProbe) << "after erasing and inserting";
}

namespace {

// Random inserts, erases, lookups and updates, checked against
// std::unordered_map after every step.
template <class Hash>
void check_against_std_unordered_map(const Hash& hash, int key_space, int steps) {
    std::mt19937 rng(7);
    HashTable<int, int, Hash> t(hash);
    std::unordered_map<int, int> model;
    for (int i = 0; i < steps; ++i) {
        const int k = static_cast<int>(rng() % static_cast<unsigned>(key_space));
        const int value = static_cast<int>(rng());
        switch (rng() % 8) {
            case 0:
            case 1:
            case 2: {
                auto [v, inserted] = t.try_emplace(k, value);
                auto [it, model_inserted] = model.try_emplace(k, value);
                ASSERT_EQ(inserted, model_inserted) << "step " << i << ", key " << k;
                ASSERT_NE(v, nullptr) << "step " << i;
                ASSERT_EQ(*v, it->second) << "step " << i;
                break;
            }
            case 3:
            case 4:
                ASSERT_EQ(t.erase(k), model.erase(k) == 1) << "step " << i << ", key " << k;
                break;
            case 5: {
                int* v = t.find(k);
                auto it = model.find(k);
                ASSERT_EQ(v != nullptr, it != model.end()) << "step " << i << ", key " << k;
                if (v != nullptr) *v = it->second = value;
                break;
            }
            default: {
                const int* v = t.find(k);
                auto it = model.find(k);
                ASSERT_EQ(v != nullptr, it != model.end()) << "step " << i << ", key " << k;
                if (v != nullptr) ASSERT_EQ(*v, it->second) << "step " << i;
            }
        }
        ASSERT_EQ(t.size(), model.size()) << "step " << i;

        if (i % 100'000 == 99'999) {
            t.clear();
            model.clear();
        }
        if (i % 10'000 == 0) {
            for (const auto& [mk, mv] : model) {
                const int* v = t.find(mk);
                ASSERT_NE(v, nullptr) << "step " << i << ", key " << mk;
                ASSERT_EQ(*v, mv) << "step " << i;
            }
        }
    }
}

}  // namespace

TEST(HashTable, RandomOperationsMatchStdUnorderedMap) {
    check_against_std_unordered_map(std::hash<int>{}, 5000, 300'000);
}

TEST(HashTable, RandomOperationsWithAWeakHash) {
    check_against_std_unordered_map(CoarseHash{}, 5000, 300'000);
}

// ---------------------------------------------------------------------------
// Memory: every object built is destroyed exactly once
// ---------------------------------------------------------------------------

TEST(HashTable, DestroysEveryObjectItCreates) {
    Tracked::live = 0;
    {
        TrackedTable t;
        for (int k = 0; k < 1000; ++k) t.try_emplace(Tracked(k), k * 10);
        EXPECT_EQ(Tracked::live, 2 * 1000) << "one key and one value per element, after regrowing";

        for (int k = 0; k < 1000; k += 2) t.erase(Tracked(k));
        EXPECT_EQ(Tracked::live, 2 * 500) << "after erase";

        t.try_emplace(Tracked(1), 0);  // already there
        EXPECT_EQ(Tracked::live, 2 * 500) << "after inserting a key that exists";

        const std::size_t cap = t.capacity();
        t.clear();
        EXPECT_EQ(Tracked::live, 0) << "after clear";
        EXPECT_EQ(t.size(), 0u);
        EXPECT_EQ(t.capacity(), cap) << "clear keeps the capacity";
        EXPECT_EQ(t.find(Tracked(1)), nullptr);

        for (int k = 0; k < 100; ++k) t.try_emplace(Tracked(k), k);
        EXPECT_EQ(Tracked::live, 2 * 100);
    }
    EXPECT_EQ(Tracked::live, 0) << "the destructor must destroy what is left";
}

TEST(HashTable, WorksWithMoveOnlyValues) {
    HashTable<int, std::unique_ptr<int>> t;
    for (int k = 0; k < 10'000; ++k) t.try_emplace(k, std::make_unique<int>(k));  // regrowth moves them
    for (int k = 0; k < 10'000; k += 2) t.erase(k);  // backward shift moves them
    for (int k = 1; k < 10'000; k += 2) {
        auto* v = t.find(k);
        ASSERT_NE(v, nullptr) << k;
        ASSERT_NE(*v, nullptr) << k;
        ASSERT_EQ(**v, k);
    }
}

TEST(HashTable, CopiesAreDeepAndIndependent) {
    Tracked::live = 0;
    {
        TrackedTable a;
        for (int k = 0; k < 100; ++k) a.try_emplace(Tracked(k), k);

        TrackedTable b(a);
        EXPECT_EQ(b.size(), 100u);
        EXPECT_EQ(Tracked::live, 4 * 100);

        ASSERT_NE(a.find(Tracked(1)), nullptr);
        a.find(Tracked(1))->v = -1;
        a.erase(Tracked(2));
        ASSERT_NE(b.find(Tracked(1)), nullptr);
        EXPECT_EQ(b.find(Tracked(1))->v, 1) << "changing a must not change b";
        EXPECT_NE(b.find(Tracked(2)), nullptr);

        TrackedTable c;
        c.try_emplace(Tracked(500), 5);
        c = b;
        EXPECT_EQ(c.size(), 100u);
        EXPECT_EQ(c.find(Tracked(500)), nullptr) << "assignment replaces the old contents";

        const TrackedTable& alias = c;
        c = alias;  // assigning a table to itself
        EXPECT_EQ(c.size(), 100u);
        ASSERT_NE(c.find(Tracked(3)), nullptr);
        EXPECT_EQ(c.find(Tracked(3))->v, 3);

        EXPECT_EQ(Tracked::live, 2 * (99 + 100 + 100));
    }
    EXPECT_EQ(Tracked::live, 0);
}

TEST(HashTable, MoveTakesTheSlotsAndLeavesAnEmptyTable) {
    static_assert(std::is_nothrow_move_constructible_v<HashTable<std::string, std::string>>);
    static_assert(std::is_nothrow_move_assignable_v<HashTable<std::string, std::string>>);
    Tracked::live = 0;
    {
        TrackedTable a;
        for (int k = 0; k < 100; ++k) a.try_emplace(Tracked(k), k);
        const Tracked* before = a.find(Tracked(5));

        TrackedTable b(std::move(a));
        EXPECT_EQ(b.size(), 100u);
        EXPECT_EQ(b.find(Tracked(5)), before) << "a move takes the array, it doesn't copy elements";
        EXPECT_EQ(Tracked::live, 2 * 100);

        EXPECT_EQ(a.size(), 0u);  // NOLINT(bugprone-use-after-move)
        EXPECT_EQ(a.capacity(), 0u);
        EXPECT_EQ(a.find(Tracked(5)), nullptr);
        a.try_emplace(Tracked(1), 1);  // still usable
        EXPECT_EQ(a.size(), 1u);

        TrackedTable c;
        for (int k = 0; k < 10; ++k) c.try_emplace(Tracked(1000 + k), k);
        c = std::move(b);
        EXPECT_EQ(c.size(), 100u);
        EXPECT_EQ(c.find(Tracked(1000)), nullptr);
        EXPECT_EQ(b.size(), 0u);  // NOLINT(bugprone-use-after-move)
        EXPECT_EQ(Tracked::live, 2 * (100 + 1)) << "c's old elements must be destroyed";
    }
    EXPECT_EQ(Tracked::live, 0);
}

TEST(HashTable, CopiesAndMovesKeepTheHashFunction) {
    HashTable<int, int, ConstantHash> a(ConstantHash{12345});
    for (int k = 0; k < 50; ++k) a.try_emplace(k, k);
    HashTable<int, int, ConstantHash> b(a);
    HashTable<int, int, ConstantHash> c(std::move(a));
    for (int k = 0; k < 50; ++k) {
        ASSERT_NE(b.find(k), nullptr) << "copy, key " << k;
        ASSERT_NE(c.find(k), nullptr) << "move, key " << k;
    }
}

// ---------------------------------------------------------------------------
// Large tables: their memory goes back to the OS when they are freed
// ---------------------------------------------------------------------------

namespace {

constexpr std::size_t kMiB = 1024 * 1024;

// Memory of the whole process as the OS counts it: phys_footprint on macOS
// (what Activity Monitor shows), the resident set on Linux.
std::size_t os_memory_bytes() {
#if defined(__APPLE__)
    task_vm_info_data_t info{};
    mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
    task_info(mach_task_self(), TASK_VM_INFO, reinterpret_cast<task_info_t>(&info), &count);
    return static_cast<std::size_t>(info.phys_footprint);
#elif defined(__linux__)
    long total_pages = 0;
    long resident_pages = 0;
    std::ifstream("/proc/self/statm") >> total_pages >> resident_pages;
    return static_cast<std::size_t>(resident_pages) * static_cast<std::size_t>(sysconf(_SC_PAGESIZE));
#endif
}

}  // namespace

// The same operations as the tests above, on a table large enough to use the
// big-table allocation path: 600,000 elements of 16 bytes need 2^20 slots,
// so 16 MiB of entries and 2 MiB of distances.
TEST(HashTable, LargeTablesWorkLikeSmallOnes) {
    constexpr int kKeys = 600'000;
    Tracked::live = 0;
    {
        TrackedTable a;
        for (int k = 0; k < kKeys; ++k) ASSERT_TRUE(a.try_emplace(Tracked(k), k).second) << k;
        ASSERT_GE(a.capacity(), std::size_t{1} << 20);
        EXPECT_EQ(Tracked::live, 2 * kKeys);

        for (int k = 0; k < kKeys; k += 3) ASSERT_TRUE(a.erase(Tracked(k))) << k;
        const int left = kKeys - (kKeys + 2) / 3;
        EXPECT_EQ(a.size(), static_cast<std::size_t>(left));

        TrackedTable b(a);  // a deep copy of a large table
        EXPECT_EQ(Tracked::live, 2 * 2 * left);

        TrackedTable c(std::move(b));  // takes b's arrays
        EXPECT_EQ(b.size(), 0u);       // NOLINT(bugprone-use-after-move)
        EXPECT_EQ(b.capacity(), 0u);

        a.clear();
        EXPECT_EQ(Tracked::live, 2 * left) << "only c's elements are left";

        for (int k = 0; k < kKeys; ++k) {
            const Tracked* v = c.find(Tracked(k));
            if (k % 3 == 0) {
                ASSERT_EQ(v, nullptr) << k;
            } else {
                ASSERT_NE(v, nullptr) << k;
                ASSERT_EQ(v->v, k);
            }
        }
    }
    EXPECT_EQ(Tracked::live, 0) << "every object destroyed exactly once";
}

// When a large table grows or is destroyed, the memory of its arrays must go
// back to the OS, not stay inside malloc. 1,000,000 keys of 16 bytes end in
// 2^21 slots (36 MiB), after 18 regrowths that each free the previous arrays.
//
// macOS malloc keeps large freed blocks for later, and so does ASan (its
// quarantine), so this fails until the big arrays come from mmap and go back
// with munmap. glibc on Linux already returns large blocks, so there it can
// pass before that change in a build without ASan.
TEST(HashTable, GivesTheMemoryOfLargeTablesBackToTheOs) {
    const std::size_t before = os_memory_bytes();
    {
        HashTable<int, int> t;
        for (int k = 0; k < 1'000'000; ++k) t.try_emplace(k, k);
        const std::size_t grown = os_memory_bytes();
        ASSERT_GT(grown, before + 24 * kMiB) << "the test needs a table that really uses memory";
    }
    const std::size_t after = os_memory_bytes();
    EXPECT_LT(after, before + 8 * kMiB)
        << "the process still holds " << (after - before) / kMiB
        << " MiB more than before the table existed: freed arrays stayed in malloc";
}
