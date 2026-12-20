// Tests for IncrementalHashTable (store/incremental_hash_table.hpp) and for the
// three hooks it needs from HashTable.

#include <gtest/gtest.h>

#include <cstddef>
#include <memory>
#include <random>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <vector>

#include "store/hash_table.hpp"
#include "store/incremental_hash_table.hpp"

using myredis::HashTable;
using myredis::IncrementalHashTable;

namespace {

// No single operation may copy or move more values than this. A migration step
// moves one element, plus whatever Robin Hood displacement and backward shift
// move with it; a table that doubles all at once moves every element.
// Measured on a correct draft: at most 323. A plain HashTable moved 589,829
// values in the one insert that doubled it at 196,609 keys.
constexpr long kMaxMovesPerOperation = 2000;

// Every hash function below counts its calls here.
long hash_calls = 0;

struct IntHash {
    std::size_t operator()(int key) const {
        ++hash_calls;
        return std::hash<int>{}(key);
    }
};

// Every key gets the same hash: one long cluster, the worst case.
struct ConstantHash {
    std::size_t value = 0;
    std::size_t operator()(int) const {
        ++hash_calls;
        return value;
    }
};

// A weak hash: 64 neighbouring keys share a hash, which makes long clusters, so
// a backward shift often slides another element into the slot just emptied.
struct CoarseHash {
    std::size_t operator()(int key) const {
        ++hash_calls;
        return static_cast<std::size_t>(key) / 64;
    }
};

// Counts live objects, to catch leaks (count above 0 at the end) and objects
// destroyed twice (count below 0), and every copy or move, to measure how much
// work an operation does.
struct Tracked {
    static inline int live = 0;
    static inline long moves = 0;
    int v;

    explicit Tracked(int x) : v(x) { ++live; }
    Tracked(const Tracked& other) : v(other.v) {
        ++live;
        ++moves;
    }
    Tracked(Tracked&& other) noexcept : v(other.v) {
        ++live;
        ++moves;
    }
    Tracked& operator=(const Tracked& other) {
        v = other.v;
        ++moves;
        return *this;
    }
    Tracked& operator=(Tracked&& other) noexcept {
        v = other.v;
        ++moves;
        return *this;
    }
    ~Tracked() { --live; }

    bool operator==(const Tracked& other) const { return v == other.v; }
};

struct TrackedHash {
    std::size_t operator()(const Tracked& t) const {
        ++hash_calls;
        return std::hash<int>{}(t.v);
    }
};

using Table = IncrementalHashTable<int, int, IntHash>;

int same(int k) { return k; }

// Inserts the keys first, first + 1, ... until a migration starts while the
// table holds at least `min_size` keys. `value(k)` makes the value of key k.
// Returns the first key not inserted, or -1 if no migration started.
template <class T, class MakeValue>
int insert_until_a_migration_starts(T& t, int first, std::size_t min_size, MakeValue value) {
    for (int k = first; k < first + (1 << 21); ++k) {
        const bool was_migrating = t.migrating();
        t.try_emplace(k, value(k));
        if (!was_migrating && t.migrating() && t.size() >= min_size) return k + 1;
    }
    return -1;
}

// Checks that keys [0, end) are there with value k, except the erased ones.
template <class T, class IsErased>
void expect_keys(const T& t, int end, IsErased is_erased) {
    for (int k = 0; k < end; ++k) {
        const auto* v = t.find(k);
        if (is_erased(k)) {
            ASSERT_EQ(v, nullptr) << "key " << k << " was erased";
        } else {
            ASSERT_NE(v, nullptr) << "key " << k << " is missing";
            ASSERT_EQ(*v, k) << "key " << k;
        }
    }
}

bool none(int) { return false; }

}  // namespace

// ---------------------------------------------------------------------------
// The hooks in HashTable
// ---------------------------------------------------------------------------

TEST(HashTableHooks, WouldGrowSaysWhetherTheNextInsertRegrows) {
    HashTable<int, int> t;
    for (int k = 0; k < 100'000; ++k) {
        const std::size_t before = t.capacity();
        const bool predicted = t.would_grow();
        t.try_emplace(k, k);
        ASSERT_EQ(predicted, t.capacity() != before)
            << "before inserting key " << k << ": size " << k << ", capacity " << before;
    }
}

TEST(HashTableHooks, OccupiedAtMatchesTheElements) {
    HashTable<int, int> t;
    auto count_occupied = [&] {
        std::size_t n = 0;
        for (std::size_t i = 0; i < t.capacity(); ++i) n += t.occupied_at(i) ? 1 : 0;
        return n;
    };
    for (int k = 0; k < 1000; ++k) t.try_emplace(k, k);
    EXPECT_EQ(count_occupied(), 1000u);
    for (int k = 0; k < 1000; k += 3) t.erase(k);
    EXPECT_EQ(count_occupied(), t.size());
    t.clear();
    EXPECT_EQ(count_occupied(), 0u);
}

namespace {

// Empties `from` into `to` slot by slot with move_entry_to, as a migration does,
// and checks after every move that both tables still find all their keys.
template <class H>
void drain_slot_by_slot(H hash, int n) {
    // A migration's two tables share one pool: only slots move between them.
    typename HashTable<int, int, H>::Pool pool;
    HashTable<int, int, H> from(pool, hash, 0);
    HashTable<int, int, H> to(pool, hash, 0);
    for (int k = 0; k < n; ++k) from.try_emplace(k, -k);
    to.reserve(static_cast<std::size_t>(n));

    long hash_calls_in_moves = 0;
    std::size_t moves = 0;
    std::size_t i = 0;
    while (i < from.capacity()) {
        if (!from.occupied_at(i)) {
            ++i;
            continue;
        }
        const long calls_before = hash_calls;
        from.move_entry_to(i, to);  // i stays: another element may slide into slot i
        hash_calls_in_moves += hash_calls - calls_before;
        ++moves;
        ASSERT_LE(moves, static_cast<std::size_t>(n)) << "more moves than elements";
        ASSERT_EQ(from.size() + to.size(), static_cast<std::size_t>(n));
        if (moves % 64 == 0 || from.size() < 70) {
            for (int k = 0; k < n; ++k) {
                const int* in_from = from.find(k);
                const int* in_to = to.find(k);
                ASSERT_TRUE((in_from == nullptr) != (in_to == nullptr))
                    << "key " << k << " must be in exactly one table, after " << moves << " moves";
                ASSERT_EQ(in_from ? *in_from : *in_to, -k) << "key " << k;
            }
        }
    }
    EXPECT_EQ(from.size(), 0u);
    EXPECT_EQ(to.size(), static_cast<std::size_t>(n));
    EXPECT_EQ(hash_calls_in_moves, 0) << "move_entry_to must reuse the stored hash";
    for (int k = 0; k < n; ++k) {
        ASSERT_NE(to.find(k), nullptr) << k;
        ASSERT_EQ(*to.find(k), -k);
    }
}

}  // namespace

TEST(HashTableHooks, MoveEntryToKeepsBothTablesValid) {
    {
        SCOPED_TRACE("a good hash");
        drain_slot_by_slot(IntHash{}, 3000);
    }
    {
        SCOPED_TRACE("a weak hash: long clusters, slots refilled by backward shift");
        drain_slot_by_slot(CoarseHash{}, 3000);
    }
    {
        SCOPED_TRACE("one cluster holding every key");
        drain_slot_by_slot(ConstantHash{12345}, 300);
    }
}

// ---------------------------------------------------------------------------
// IncrementalHashTable: basics
// ---------------------------------------------------------------------------

TEST(IncrementalHashTable, StartsEmpty) {
    Table t;
    EXPECT_EQ(t.size(), 0u);
    EXPECT_TRUE(t.empty());
    EXPECT_FALSE(t.migrating());
    EXPECT_EQ(t.find(1), nullptr);
    EXPECT_FALSE(t.erase(1));
    EXPECT_FALSE(t.migrate(100));
}

TEST(IncrementalHashTable, InsertFindErase) {
    IncrementalHashTable<int, std::unique_ptr<int>> t;
    for (int k = 0; k < 5; ++k) {
        auto [v, inserted] = t.try_emplace(k, std::make_unique<int>(10 * k));
        ASSERT_TRUE(inserted) << k;
        ASSERT_NE(v, nullptr);
        EXPECT_EQ(**v, 10 * k);
    }
    EXPECT_EQ(t.size(), 5u);

    auto keep = std::make_unique<int>(-1);
    auto [v, inserted] = t.try_emplace(3, std::move(keep));
    EXPECT_FALSE(inserted);
    EXPECT_EQ(**v, 30) << "the existing value stays";
    EXPECT_NE(keep, nullptr) << "args are left untouched when the key is there";  // NOLINT

    **t.find(2) = 21;  // values can be changed in place
    EXPECT_EQ(**t.find(2), 21);

    const auto& c = t;
    static_assert(std::is_same_v<decltype(c.find(1)), const std::unique_ptr<int>*>);
    EXPECT_NE(c.find(1), nullptr);
    EXPECT_EQ(c.find(9), nullptr);

    EXPECT_TRUE(t.erase(3));
    EXPECT_FALSE(t.erase(3));
    EXPECT_EQ(t.find(3), nullptr);
    EXPECT_EQ(t.size(), 4u);
}

TEST(IncrementalHashTable, StringKeysCanBeLookedUpWithStringViews) {
    IncrementalHashTable<std::string, int, std::hash<std::string_view>> t;
    std::vector<std::string> keys;
    for (int i = 0; i < 5000; ++i) keys.push_back("key:" + std::to_string(i));
    std::size_t migrations = 0;
    for (int i = 0; i < 5000; ++i) {
        const bool was_migrating = t.migrating();
        ASSERT_TRUE(t.try_emplace(std::string_view(keys[i]), i).second) << i;
        migrations += (!was_migrating && t.migrating()) ? 1 : 0;
    }
    EXPECT_GE(migrations, 5u);
    for (int i = 0; i < 5000; ++i) {
        const int* v = t.find(std::string_view(keys[i]));
        ASSERT_NE(v, nullptr) << keys[i];
        ASSERT_EQ(*v, i);
    }
    EXPECT_EQ(t.find(std::string_view("key:")), nullptr);
    EXPECT_TRUE(t.erase(std::string_view("key:17")));
    EXPECT_EQ(t.size(), 4999u);
}

// ---------------------------------------------------------------------------
// IncrementalHashTable: migrations
// ---------------------------------------------------------------------------

TEST(IncrementalHashTable, StartsAMigrationInsteadOfRegrowing) {
    Table t;
    int end = -1;
    std::size_t capacity_before = 0;
    for (int k = 0; k < 100'000; ++k) {
        capacity_before = t.capacity();
        t.try_emplace(k, k);
        if (t.migrating()) {
            end = k + 1;
            break;
        }
    }
    ASSERT_GT(end, 0) << "no migration started in 100,000 inserts";
    EXPECT_EQ(t.capacity(), 2 * capacity_before) << "the new table has twice the slots";
    EXPECT_EQ(t.size(), static_cast<std::size_t>(end));
    expect_keys(t, end, none);
}

TEST(IncrementalHashTable, FindsAndKeepsEveryKeyDuringAMigration) {
    IncrementalHashTable<int, std::unique_ptr<int>> t;
    auto make = [](int k) { return std::make_unique<int>(k); };
    const int end = insert_until_a_migration_starts(t, 0, 1000, make);
    ASSERT_GT(end, 0) << "no migration started";

    // Right after the start, most keys are still in the old table.
    for (int k = 0; k < end; ++k) {
        const std::unique_ptr<int>* v = t.find(k);
        ASSERT_NE(v, nullptr) << k;
        ASSERT_EQ(**v, k);
        auto keep = std::make_unique<int>(-1);
        auto [existing, inserted] = t.try_emplace(k, std::move(keep));
        ASSERT_FALSE(inserted) << "key " << k << " is already there, maybe in the old table";
        ASSERT_EQ(**existing, k);
        ASSERT_NE(keep, nullptr) << k;  // NOLINT
    }
    EXPECT_EQ(t.size(), static_cast<std::size_t>(end));
}

TEST(IncrementalHashTable, EraseWorksInBothTablesDuringAMigration) {
    Table t;
    int end = insert_until_a_migration_starts(t, 0, 1000, same);
    ASSERT_GT(end, 0) << "no migration started";
    // New keys go to the new table and move some old ones there too: now both
    // tables hold keys.
    const int stop = end + end / 4;
    for (int k = end; k < stop; ++k) t.try_emplace(k, k);
    end = stop;
    ASSERT_TRUE(t.migrating()) << "the migration should still be under way";

    auto erased = [](int k) { return k % 3 == 0; };
    std::size_t erased_count = 0;
    for (int k = 0; k < end; ++k) {
        if (!erased(k)) continue;
        ASSERT_TRUE(t.erase(k)) << k;
        ++erased_count;
    }
    for (int k = 0; k < end; k += 3) ASSERT_FALSE(t.erase(k)) << "key " << k << " is already gone";
    EXPECT_EQ(t.size(), static_cast<std::size_t>(end) - erased_count);
    expect_keys(t, end, erased);

    while (t.migrate(16)) {
    }
    EXPECT_FALSE(t.migrating());
    EXPECT_EQ(t.size(), static_cast<std::size_t>(end) - erased_count);
    expect_keys(t, end, erased);
}

TEST(IncrementalHashTable, TheMigrationEndsBeforeTheNewTableIsFull) {
    // Inserts alone must finish each migration before the new table would have
    // to grow by itself, which would move all of its elements at once.
    Table t;
    std::size_t migrations = 0;
    for (int k = 0; k < 300'000; ++k) {
        const bool was_migrating = t.migrating();
        const std::size_t capacity = t.capacity();
        t.try_emplace(k, k);
        if (was_migrating) {
            ASSERT_EQ(t.capacity(), capacity)
                << "the new table regrew during a migration, at key " << k
                << ": kStepsPerInsert is too small";
        } else if (t.migrating()) {
            ++migrations;
        }
    }
    EXPECT_GE(migrations, 10u);
    EXPECT_EQ(t.size(), 300'000u);
}

TEST(IncrementalHashTable, MigrateFinishesTheJobWithoutInserts) {
    Table t;
    const int end = insert_until_a_migration_starts(t, 0, 10'000, same);
    ASSERT_GT(end, 0) << "no migration started";
    const std::size_t capacity = t.capacity();
    const std::size_t old_capacity = capacity / 2;

    EXPECT_TRUE(t.migrate(0)) << "zero steps do nothing";
    std::size_t calls = 0;
    while (t.migrate(1)) {
        ++calls;
        // A step moves one element or skips one empty slot, so a migration takes
        // at most (old capacity + old elements) < 2 * old capacity steps.
        ASSERT_LE(calls, 2 * old_capacity) << "the migration doesn't end";
    }
    EXPECT_GE(calls, old_capacity / 2) << "one step does more than one step's work";
    EXPECT_FALSE(t.migrating());
    EXPECT_EQ(t.capacity(), capacity) << "finishing the migration doesn't resize the new table";
    EXPECT_EQ(t.size(), static_cast<std::size_t>(end));
    expect_keys(t, end, none);
    EXPECT_FALSE(t.migrate(5)) << "nothing left to do";
}

TEST(IncrementalHashTable, NoOperationMovesManyElements) {
    IncrementalHashTable<int, Tracked> t;
    long worst = 0;
    int worst_key = -1;
    auto measure = [&](int key, auto&& operation) {
        const long before = Tracked::moves;
        operation();
        if (Tracked::moves - before > worst) {
            worst = Tracked::moves - before;
            worst_key = key;
        }
    };
    for (int k = 0; k < 200'000; ++k) measure(k, [&] { t.try_emplace(k, k); });
    EXPECT_LE(worst, kMaxMovesPerOperation)
        << "inserting key " << worst_key << " moved " << worst << " values";

    worst = 0;
    for (int k = 0; k < 200'000; k += 2) measure(k, [&] { t.erase(k); });
    for (int k = 200'000; k < 300'000; ++k) measure(k, [&] { t.try_emplace(k, k); });
    EXPECT_LE(worst, kMaxMovesPerOperation)
        << "erasing or inserting key " << worst_key << " moved " << worst << " values";
}

TEST(IncrementalHashTable, ClearEndsTheMigrationAndKeepsTheCapacity) {
    Table t;
    const int end = insert_until_a_migration_starts(t, 0, 1000, same);
    ASSERT_GT(end, 0) << "no migration started";
    const std::size_t capacity = t.capacity();

    t.clear();
    EXPECT_EQ(t.size(), 0u);
    EXPECT_FALSE(t.migrating());
    EXPECT_EQ(t.capacity(), capacity);
    expect_keys(t, end, [](int) { return true; });
    EXPECT_FALSE(t.erase(1));

    // The kept capacity holds the same keys again without a migration.
    for (int k = 0; k < end; ++k) ASSERT_TRUE(t.try_emplace(k, k).second) << k;
    EXPECT_FALSE(t.migrating());
    EXPECT_EQ(t.capacity(), capacity);
    expect_keys(t, end, none);
}

TEST(IncrementalHashTable, DestroysEveryObjectExactlyOnce) {
    using TrackedTable = IncrementalHashTable<Tracked, Tracked, TrackedHash>;
    Tracked::live = 0;
    {
        TrackedTable t;
        // Fill until a migration starts with at least 1000 keys.
        int end = 0;
        while (end < (1 << 20)) {
            const bool was_migrating = t.migrating();
            t.try_emplace(Tracked(end), end);
            ++end;
            if (!was_migrating && t.migrating() && t.size() >= 1000) break;
        }
        ASSERT_TRUE(t.migrating()) << "no migration started";
        EXPECT_EQ(Tracked::live, 2 * end) << "a key and a value per element";

        for (int k = 0; k < end; k += 3) t.erase(Tracked(k));
        EXPECT_EQ(Tracked::live, 2 * static_cast<int>(t.size()));

        t.try_emplace(Tracked(1), 999);  // already there: builds nothing that stays
        EXPECT_EQ(Tracked::live, 2 * static_cast<int>(t.size()));

        t.clear();  // in the middle of the migration
        EXPECT_EQ(Tracked::live, 0) << "clear destroys the elements of both tables";

        // Fill again, and let the table be destroyed during a migration.
        end = 0;
        while (end < (1 << 20)) {
            const bool was_migrating = t.migrating();
            t.try_emplace(Tracked(end), end);
            ++end;
            if (!was_migrating && t.migrating() && t.size() >= 1000) break;
        }
        ASSERT_TRUE(t.migrating()) << "no migration started";
    }
    EXPECT_EQ(Tracked::live, 0) << "every object destroyed exactly once";
}

TEST(IncrementalHashTable, MovingTakesEverythingEvenDuringAMigration) {
    static_assert(std::is_nothrow_move_constructible_v<Table>);
    static_assert(std::is_nothrow_move_assignable_v<Table>);
    static_assert(!std::is_copy_constructible_v<Table>);
    static_assert(!std::is_copy_assignable_v<Table>);

    Table a;
    int end = insert_until_a_migration_starts(a, 0, 1000, same);
    ASSERT_GT(end, 0) << "no migration started";

    Table b(std::move(a));
    EXPECT_TRUE(b.migrating());
    EXPECT_EQ(b.size(), static_cast<std::size_t>(end));
    EXPECT_EQ(a.size(), 0u);  // NOLINT(bugprone-use-after-move)
    EXPECT_FALSE(a.migrating());
    expect_keys(b, end, none);

    // b carries on with the migration it took over.
    for (int k = end; k < 2 * end; ++k) b.try_emplace(k, k);
    end *= 2;
    while (b.migrate(8)) {
    }
    expect_keys(b, end, none);

    // a can still be used.
    a.try_emplace(7, 7);
    ASSERT_NE(a.find(7), nullptr);
    EXPECT_EQ(*a.find(7), 7);

    // Move assignment destroys the elements the target held, in both tables.
    Tracked::live = 0;
    {
        IncrementalHashTable<int, Tracked> c;
        IncrementalHashTable<int, Tracked> d;
        const int c_end = insert_until_a_migration_starts(c, 0, 1000, [](int k) { return Tracked(k); });
        ASSERT_GT(c_end, 0);
        for (int k = 0; k < 10; ++k) d.try_emplace(k, k);
        c = std::move(d);
        EXPECT_EQ(Tracked::live, 10) << "c's own elements were destroyed";
        EXPECT_EQ(c.size(), 10u);
    }
    EXPECT_EQ(Tracked::live, 0);
}

// ---------------------------------------------------------------------------
// IncrementalHashTable: random operations against std::unordered_map
// ---------------------------------------------------------------------------

namespace {

// Random inserts, erases, lookups, changes in place and migrate() calls. The key
// space grows during the run, so the table keeps growing through migrations.
template <class H>
void random_operations(H hash, int max_keys, int steps, unsigned seed) {
    IncrementalHashTable<int, int, H> t(hash);
    std::unordered_map<int, int> ref;
    std::mt19937 rng(seed);
    std::size_t migrations = 0;
    for (int i = 0; i < steps; ++i) {
        const int key_space = 8 + static_cast<int>(static_cast<long>(max_keys - 8) * i / steps);
        const int key = static_cast<int>(rng() % static_cast<unsigned>(key_space));
        const bool was_migrating = t.migrating();
        switch (rng() % 10) {
            case 0:
            case 1:
            case 2:
            case 3: {
                const int value = static_cast<int>(rng() % 1000);
                auto [v, inserted] = t.try_emplace(key, value);
                auto [it, ref_inserted] = ref.try_emplace(key, value);
                ASSERT_EQ(inserted, ref_inserted) << "step " << i << ", key " << key;
                ASSERT_NE(v, nullptr);
                ASSERT_EQ(*v, it->second) << "step " << i << ", key " << key;
                ASSERT_EQ(v, t.find(key)) << "try_emplace must return the element's own address";
                break;
            }
            case 4:
            case 5:
                ASSERT_EQ(t.erase(key), ref.erase(key) == 1) << "step " << i << ", key " << key;
                break;
            case 6:
            case 7: {
                const int* v = t.find(key);
                const auto it = ref.find(key);
                ASSERT_EQ(v != nullptr, it != ref.end()) << "step " << i << ", key " << key;
                if (v) {
                    ASSERT_EQ(*v, it->second) << "step " << i << ", key " << key;
                }
                break;
            }
            case 8:
                t.migrate(rng() % 4);
                break;
            case 9:
                if (int* v = t.find(key)) {
                    *v = static_cast<int>(rng() % 1000);
                    ref[key] = *v;
                }
                break;
        }
        ASSERT_EQ(t.size(), ref.size()) << "step " << i;
        migrations += (!was_migrating && t.migrating()) ? 1 : 0;
        if (i % 20'000 == 19'999) {
            for (const auto& [k, value] : ref) {
                const int* v = t.find(k);
                ASSERT_NE(v, nullptr) << "step " << i << ", key " << k;
                ASSERT_EQ(*v, value) << "step " << i << ", key " << k;
            }
        }
    }
    EXPECT_GE(migrations, 5u) << "the test should go through several migrations";
}

}  // namespace

TEST(IncrementalHashTable, RandomOperationsMatchStdUnorderedMap) {
    random_operations(IntHash{}, 20'000, 300'000, 1);
}

TEST(IncrementalHashTable, RandomOperationsWithAWeakHash) {
    random_operations(CoarseHash{}, 5000, 300'000, 2);
}

TEST(IncrementalHashTable, RandomOperationsWhenEveryKeyCollides) {
    random_operations(ConstantHash{777}, 300, 60'000, 3);
}

// ---------------------------------------------------------------------------
// Prefetching
// ---------------------------------------------------------------------------

TEST(IncrementalHashTable, PrefetchWorksBeforeTheFirstInsertAndAfterClear) {
    Table t;  // no pool, no slots
    t.prefetch_slot(t.hash_of(1));
    t.prefetch_element(t.hash_of(1));

    for (int k = 0; k < 1000; ++k) t.try_emplace(k, k);
    t.clear();
    for (int k = 0; k < 2000; ++k) {
        t.prefetch_slot(t.hash_of(k));
        t.prefetch_element(t.hash_of(k));
    }
    EXPECT_EQ(t.size(), 0u);
}

// During a migration, keys are in either table. The hints must read both
// safely, and must not do migration steps: they are const, and a GET that only
// prefetches must not move anything.
TEST(IncrementalHashTable, PrefetchDuringAMigrationChangesNothing) {
    Table t;
    const int end = insert_until_a_migration_starts(t, 0, 1000, same);
    ASSERT_GT(end, 0);
    for (int k = end; k < end + 50; ++k) t.try_emplace(k, k);  // some steps done
    ASSERT_TRUE(t.migrating());

    const std::size_t size = t.size();
    std::vector<const int*> where;
    for (int k = 0; k < end + 50; ++k) where.push_back(t.find(k));

    std::vector<Table::HashValue> hashes;
    for (int k = 0; k < 2 * end; ++k) hashes.push_back(t.hash_of(k));
    hash_calls = 0;
    const Table& ct = t;
    for (auto h : hashes) {
        ct.prefetch_slot(h);
        ct.prefetch_element(h);
    }
    EXPECT_EQ(hash_calls, 0) << "the hints take the hash: they must not compute it again";
    EXPECT_TRUE(t.migrating());
    EXPECT_EQ(t.size(), size);
    for (int k = 0; k < end + 50; ++k) ASSERT_EQ(t.find(k), where[k]) << k;
}

// Hints computed during a migration, used after it ended and the old table
// was freed (and the other way round).
TEST(IncrementalHashTable, StaleHintsAcrossMigrationsAreSafe) {
    Table t;
    std::vector<Table::HashValue> hashes;
    for (int k = 0; k < 300'000; ++k) {
        hashes.push_back(t.hash_of(k));
        t.try_emplace(k, k);
        if (k % 7 == 0) t.erase(k / 2);
        const Table::HashValue h = hashes[(static_cast<std::size_t>(k) * 2654435761u) % hashes.size()];
        t.prefetch_slot(h);
        t.prefetch_element(h);
    }
    // Key j was erased if some k < 300,000 with k % 7 == 0 has k / 2 == j.
    expect_keys(t, 300'000, [](int j) {
        return ((2 * j) % 7 == 0 && 2 * j < 300'000) || ((2 * j + 1) % 7 == 0 && 2 * j + 1 < 300'000);
    });
}
