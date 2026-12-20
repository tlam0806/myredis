#pragma once

#include <cassert>
#include <cstddef>
#include <functional>
#include <memory>
#include <utility>

#include "store/hash_table.hpp"

namespace myredis {

// A HashTable that grows without stopping the world. Phase 2: replaces
// HashTable inside Store.
//
// When a plain HashTable doubles, it moves every element inside one insert: at
// 1.57M keys that one SET takes 33-47 ms, while a typical SET takes 0.04 us
// (NOTES.md, 2026-12-20). This wrapper spreads that work over many operations.
//
// Design (decided 2026-12-20):
//  - Outside a migration there is one table, `table_`, used as is.
//  - When inserting a new key would make `table_` regrow, `table_` becomes the
//    old table, and a new one with twice its capacity becomes `table_`. That
//    starts a migration. Moving tables only swaps pointers: nothing is copied.
//  - During a migration, every key is in exactly one of the two tables. find
//    and erase look in both. try_emplace looks in both, and inserts new keys
//    only into the new table: the old table never gets an insert, it only
//    shrinks.
//  - A cursor walks the old table from slot 0. Slots before the cursor are
//    always empty. One step: if the slot at the cursor holds an element, move it
//    to the new table and remove it from the old one with backward shift (so
//    the old table stays a valid Robin Hood table, and lookups there still
//    work), without advancing the cursor, because another element may have slid
//    into that slot; if it is empty, advance the cursor.
//  - Each insert of a new key does kStepsPerInsert steps before inserting. When
//    the old table is empty, the migration is over and its memory is freed.
//  - find stays const and does no migration work. migrate() lets the event loop
//    finish a migration while the server is idle (later, not in this part).
//  - Both tables use one ObjectPool, owned here, where the elements live. A
//    migration step moves an 8-byte slot from one table to the other; the
//    element itself never moves. The pool is on the heap, so moving this object
//    doesn't move it.
//
// Lookups take any type Q, as in HashTable.
//
// Pointers returned by find() and try_emplace() stay valid until that element
// is erased, or the table is cleared or destroyed: migrations move slots, not
// elements.
template <class K, class V, class Hash = std::hash<K>>
class IncrementalHashTable {
public:
    // Migration steps done by each insert of a new key while a migration is
    // under way. One step moves one element out of the old table, or skips one
    // empty slot of it. An old table with C slots holds about 0.75C elements, so
    // it needs up to 1.75C steps; the new table, with 2C slots, takes only about
    // 0.75C inserts before it would have to grow itself. 1.75 / 0.75 = 2.33,
    // rounded up.
    static constexpr std::size_t kStepsPerInsert = 3;

    // Allocates nothing.
    IncrementalHashTable() = default;

    explicit IncrementalHashTable(const Hash& hash)
        : hash_(hash), pool_(std::make_unique<Pool>()), table_(*pool_, hash, Table().grown_capacity()) {}

    // Not copyable: Store doesn't need it, and a copy made in the middle of a
    // migration would have to keep the old table's exact slot layout (a copy
    // that inserts each element again could place one before the cursor, where
    // the migration never looks).
    IncrementalHashTable(const IncrementalHashTable&) = delete;
    IncrementalHashTable& operator=(const IncrementalHashTable&) = delete;

    // `other` is left empty, with no migration under way, and can still be used.
    IncrementalHashTable(IncrementalHashTable&& other) noexcept = default;

    // Not `= default`: that would assign pool_ first, destroying this object's
    // pool while its tables still hold elements in it.
    IncrementalHashTable& operator=(IncrementalHashTable&& other) noexcept {
        IncrementalHashTable tmp(std::move(other));
        std::swap(hash_, tmp.hash_);
        std::swap(pool_, tmp.pool_);
        table_.swap(tmp.table_);
        old_.swap(tmp.old_);
        std::swap(cursor_, tmp.cursor_);
        return *this;  // tmp's destructor frees the old contents, tables first, then their pool
    }

    // Elements in both tables.
    std::size_t size() const {
        // TODO(phase 2)
        return old_.size() + table_.size();
    }

    bool empty() const { return size() == 0; }

    // Whether a migration is under way: the old table still holds elements.
    bool migrating() const {
        // TODO(phase 2)
        return old_.size() > 0;
    }

    // Slots of the table that takes new keys (the new one during a migration).
    std::size_t capacity() const { return table_.capacity(); }

    // The value of `key`, or nullptr.
    template <class Q>
    V* find(const Q& key) {
        return const_cast<V*>(std::as_const(*this).find(key));
    }

    template <class Q>
    const V* find(const Q& key) const {
        const V* found = old_.find(key);
        if (found) {
            return found;
        } else {
            return table_.find(key);
        }
    }

    // Like HashTable::try_emplace: if `key` is there, returns {its value, false}
    // and leaves `args` untouched. Otherwise inserts it and returns {its value,
    // true}; if that would make the table regrow, starts a migration instead.
    // While a migration is under way, an insert of a new key first does
    // kStepsPerInsert steps of it.
    template <class Q, class... Args>
    std::pair<V*, bool> try_emplace(Q&& key, Args&&... args) {
        V* found = old_.find(key);
        if (found) {
            return std::make_pair(found, false);
        }
        if (table_.would_grow()) {
            assert(old_.empty());
            if (V* v = table_.find(key)) {
                return std::make_pair(v, false);
            }
            if (!pool_) pool_ = std::make_unique<Pool>();
            old_ = Table(*pool_, hash_, table_.grown_capacity());
            old_.swap(table_);
            cursor_ = 0;
        }
        migrate(kStepsPerInsert);
        // TODO(phase 2)
        return table_.try_emplace(std::forward<Q>(key), std::forward<Args>(args)...);
    }

    // Removes `key`. Returns whether it was there.
    template <class Q>
    bool erase(const Q& key) {
        if (old_.erase(key)) {
            if (old_.empty()) free_old();
            return true;
        } else {
            return table_.erase(key);
        }
    }

    // Removes every element and ends any migration (the old table's memory is
    // freed). Keeps the capacity of the table that takes new keys.
    void clear() {
        table_.clear();
        free_old();
    }

    // Prefetching, as in HashTable (see there). During a migration a key can be
    // in either table.
    using HashValue = typename HashTable<K, V, Hash>::HashValue;

    template <class Q>
    HashValue hash_of(const Q& key) const {
        return table_.hash_of(key);  // both tables use the same Hash
    }

    void prefetch_slot(HashValue hash) const {
        if (!migrating()) { 
            table_.prefetch_slot(hash);
        } else {
            std::size_t index = hash % old_.capacity();
            if (index >= cursor_) { // the element is still in the old table
                old_.prefetch_slot(hash);
            } else {
                table_.prefetch_slot(hash);
            }
        }
    }

    void prefetch_element(HashValue hash) const {
        if (!migrating()) { 
            table_.prefetch_element(hash);
        } else {
            std::size_t index = hash % old_.capacity();
            if (index >= cursor_) { // the element is still in the old table
                old_.prefetch_element(hash);
            } else {
                table_.prefetch_element(hash);
            }
        }
    }

    // Does up to `steps` steps of the migration under way, if any: for the event
    // loop, when the server is idle. Returns whether a migration is still under
    // way afterwards.
    bool migrate(std::size_t steps) {
        if (old_.empty()) {
            return false;
        }
        // TODO(phase 2)
        while (steps--) {
            assert(cursor_ < old_.capacity());
            if (old_.occupied_at(cursor_)) {
                old_.move_entry_to(cursor_, table_);
            } else {
                cursor_++;
            }
            if (old_.empty()) {
                free_old();
                return false;
            }
        }
        return true;
    }

private:
    void free_old() {
        old_ = Table();
    }

    using Table = HashTable<K, V, Hash>;
    using Pool = typename Table::Pool;

    Hash hash_{};
    // Declared before the tables, so it is destroyed after them: their
    // destructors release their elements into it. Null until the first insert.
    std::unique_ptr<Pool> pool_;
    Table table_;  // takes new keys
    Table old_;    // drained during a migration, empty otherwise
    std::size_t cursor_ = 0;       // the slots of old_ before it are empty
};

}  // namespace myredis
