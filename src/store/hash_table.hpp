#pragma once

#include <algorithm>
#include <bit>
#include <cassert>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <new>
#include <utility>

#include <sys/mman.h>

#include "store/object_pool.hpp"

namespace myredis {

// Open-addressing hash table with Robin Hood probing. Phase 2: replaces
// std::unordered_map inside Store.
//
// Design (decided 2026-12-18, slots changed 2026-12-20):
//  - The array holds 8-byte slots: the key's 32-bit hash and the 32-bit index
//    of its element (key and value) in an ObjectPool. An empty slot costs 8
//    bytes instead of a whole element. The hash is compared before the key, so
//    a probe touches the pool only for a likely match, and it is reused when
//    the table grows (no rehashing of keys, and no element moves).
//  - Hash 0 marks an empty slot: a key whose hash is 0 is stored as 1. An
//    element's distance from its home slot is computed from its hash.
//  - Robin Hood insertion: an element further from its home slot takes the
//    slot of one that is closer to its own home; the displaced one moves on.
//  - Erase by backward shift, no tombstones.
//  - Capacity is 0 or a power of two (at most 2^32: the hash picks the home
//    slot), so home slot = hash & (capacity - 1). The hash is mixed first:
//    std::hash<int> returns the number itself, so without mixing keys that
//    share their low bits would all get the same home slot.
//  - Maximum load 0.75.
//
// The pool: a table built with a Pool& uses that pool and doesn't own it (the
// pool must outlive the table); IncrementalHashTable gives one pool to both of
// its tables, so a migration moves only slots. A table built without one
// creates its own pool at its first insert.
//
// Lookups take any type Q that Hash accepts and that compares with K using ==.
// With K = std::string and Hash = std::hash<std::string_view>, a lookup by
// std::string_view builds no std::string.
//
// Pointers returned by find() and try_emplace() stay valid until that element
// is erased, or the table is cleared or destroyed: elements live in the pool,
// which never moves them, not even when the table grows.
template <class K, class V, class Hash = std::hash<K>>
class HashTable {
    struct Element {
        K key;
        V value;

        template <class Q, class... Args>
        Element(std::in_place_t, Q&& k, Args&&... args)
            : key(std::forward<Q>(k)), value(std::forward<Args>(args)...) {}
    };

public:
    using Pool = ObjectPool<Element>;

    // A key's hash as the table stores it: Hash's result, mixed and narrowed.
    using HashValue = std::uint32_t;

    // Allocates nothing.
    HashTable() = default;

    explicit HashTable(const Hash& hash) : HashTable(hash, kInitialCapacity) {}

    // `capacity` must be 0 or a power of two.
    HashTable(const Hash& hash, std::size_t capacity) : hash_(hash) { allocate_slots(capacity); }

    // Uses `pool`, which must outlive the table.
    HashTable(Pool& pool, const Hash& hash, std::size_t capacity) : pool_(&pool), hash_(hash) {
        allocate_slots(capacity);
    }

    ~HashTable() noexcept {
        clear();
        if (slots_) deallocate<Slot>(slots_, capacity_);
    }

    // Not copyable: nothing needs it, and tables that share a pool would have
    // to copy elements into it.
    HashTable(const HashTable&) = delete;
    HashTable& operator=(const HashTable&) = delete;

    // Takes other's slots, and its pool, without touching any element. `other`
    // is left empty, with capacity 0 and no pool, and can still be used.
    HashTable(HashTable&& other) noexcept { swap(other); }

    HashTable& operator=(HashTable&& other) noexcept {
        HashTable tmp = std::move(other);
        swap(tmp);
        return *this;
    }

    void swap(HashTable& other) noexcept {
        std::swap(owned_pool_, other.owned_pool_);
        std::swap(pool_, other.pool_);
        std::swap(hash_, other.hash_);
        std::swap(size_, other.size_);
        std::swap(capacity_, other.capacity_);
        std::swap(slots_, other.slots_);
    }

    std::size_t size() const { return size_; }
    bool empty() const { return size_ == 0; }

    // Number of slots: 0 until the first insert, then always a power of two.
    std::size_t capacity() const { return capacity_; }

    // The value of `key`, or nullptr.
    template <class Q>
    V* find(const Q& key) {
        return const_cast<V*>(std::as_const(*this).find(key));
    }

    template <class Q>
    const V* find(const Q& key) const {
        if (size_ == 0) return nullptr;
        auto [found, index] = find_impl(key, get_hash(key));
        return found ? &element_at(index).value : nullptr;
    }

    // If `key` is missing: inserts it with a value built from `args`, and returns
    // {that value, true}. If it is there: returns {its value, false} and leaves
    // `args` untouched (not even moved from), like std::unordered_map.
    template <class Q, class... Args>
    std::pair<V*, bool> try_emplace(Q&& key, Args&&... args) {
        if (would_grow()) {
            rehash(grown_capacity());
        }
        return try_emplace_with_hash(get_hash(key), std::forward<Q>(key), std::forward<Args>(args)...);
    }

    // Removes `key`. Returns whether it was there.
    template <class Q>
    bool erase(const Q& key) {
        if (size_ == 0) {
            return false;
        }
        auto [found, index] = find_impl(key, get_hash(key));
        if (!found) {
            return false;
        }
        pool_->release(slots_[index].element);
        remove_slot_at(index);
        return true;
    }

    // Removes every element. Keeps the capacity.
    void clear() {
        for (std::size_t i = 0; i < capacity_; ++i) {
            if (slots_[i].hash != kEmpty) {
                pool_->release(slots_[i].element);
                slots_[i].hash = kEmpty;
            }
        }
        size_ = 0;
    }

    // Makes room for `n` elements: inserting up to n of them causes no regrowth.
    // Never shrinks the table.
    void reserve(std::size_t n) {
        n = std::bit_ceil(static_cast<std::size_t>(std::ceil(n / kMaxLoadFactor)));
        if (n > capacity_) {
            rehash(n);
        }
    }

    // Longest distance, in slots, between an element and its home slot (0 when
    // the table is empty). For tests and stats: Robin Hood keeps it short.
    std::size_t max_probe_distance() const {
        std::size_t ret = 0;
        for (std::size_t index = 0; index < capacity_; ++index) {
            if (slots_[index].hash == kEmpty) continue;
            ret = std::max(ret, distance_at(index, slots_[index].hash));
        }
        return ret;
    }

    // -----------------------------------------------------------------------
    // Hooks for IncrementalHashTable (store/incremental_hash_table.hpp), which
    // drains one table into another a few slots at a time.
    // -----------------------------------------------------------------------

    // True when inserting one more key that isn't in the table yet would make
    // the table regrow.
    bool would_grow() const {
        return size() == capacity() || load_factor() > kMaxLoadFactor;
    }

    // The capacity the table grows to.
    std::size_t grown_capacity() const {
        return std::max(kInitialCapacity, capacity_ * 2);
    }

    // Whether slot `index` (less than capacity()) holds an element.
    bool occupied_at(std::size_t index) const {
        return slots_[index].hash != kEmpty;
    }

    // Moves the element in slot `index` (which must hold one) into `other`,
    // which must use the same pool, must not hold its key yet, and must have
    // room for it without growing. Only the slot moves: the element stays where
    // it is in the pool, and Hash is not called. Removes the slot from this
    // table with backward shift: afterwards, slot `index` may hold another
    // element that slid back into it.
    void move_entry_to(std::size_t index, HashTable& other) {
        assert(occupied_at(index));
        assert(other.pool_ == pool_);
        assert(other.size_ < other.capacity_);
        other.place(slots_[index]);
        ++other.size_;
        remove_slot_at(index);
    }

    // -----------------------------------------------------------------------
    // Prefetching, for a caller that knows which keys it will look up next
    // (CommandBatch, src/server/command_batch.hpp).
    //
    //   const auto h = table.hash_of(key);   // once per key
    //   table.prefetch_slot(h);              // early
    //   ...                                  // other work while the line loads
    //   const V* v = table.prefetch_element(h);  // later: the slot is in cache now
    //   ...                                  // later still: v's members, e.g. a
    //                                        // buffer it points to, can be prefetched
    //   table.find(key);                     // the real lookup, mostly cache hits
    //
    // The prefetch functions are hints: they change nothing, so a hint that is
    // wrong (the table changed in between, or the key isn't there) costs time
    // but never correctness. They work on any table, also one with capacity 0,
    // and never block.
    // -----------------------------------------------------------------------

    // The hash the table uses for `key` (any Q that Hash accepts).
    template <class Q>
    HashValue hash_of(const Q& key) const {
        return get_hash(key);
    }

    // Asks the CPU to start loading the cache line of the home slot of a key
    // whose hash is `hash`.
    void prefetch_slot(HashValue hash) const {
        if (capacity() == 0) {
            return;
        }
        __builtin_prefetch(&slots_[hash & (capacity() - 1)]);
    }

    // Asks the CPU to start loading the element that a key whose hash is
    // `hash` most likely refers to (both of its cache lines, if it crosses
    // one). Reads slots to find it: call it after prefetch_slot(hash) had time
    // to bring them into cache.
    //
    // Returns that element's value, or nullptr if no slot has this hash. Only
    // a hint, never a lookup result: it may be another key's value (two keys
    // can share a 32-bit hash), and it is valid only until the table next
    // changes. Computing it reads nothing of the element, so it doesn't wait
    // for the line to arrive.
    const V* prefetch_element(HashValue hash) const {
        if (capacity() == 0) {
            return nullptr;
        }
        if (pool_ == nullptr) {
            return nullptr;
        }
        std::size_t index = hash & (capacity() - 1);
        std::size_t cur = 0;
        while (slots_[index].hash != kEmpty && distance_at(index, slots_[index].hash) >= cur) {
            if (hash == slots_[index].hash) {
                const Element* ptr = &(*pool_)[slots_[index].element];
                __builtin_prefetch(ptr);
                __builtin_prefetch(reinterpret_cast<const char*>(ptr) + sizeof(*ptr) - 1);
                return &ptr->value;
            }
            ++cur;
            index = increase_index(index);
        }
        return nullptr;
    }

private:
    using Index = typename Pool::Index;

    struct Slot {
        HashValue hash;  // kEmpty: no element
        Index element;   // the element's index in the pool, when hash != kEmpty
    };
    static_assert(sizeof(Slot) == 8);

    static constexpr std::size_t kInitialCapacity = 8;
    static constexpr double kMaxLoadFactor = 0.75;
    static constexpr HashValue kEmpty = 0;

    // Arrays of at least this many bytes come straight from the OS (mmap), so
    // munmap gives them back as soon as the table regrows or is destroyed:
    // macOS malloc would keep them. Below it, mmap would cost two system calls
    // and a whole page (16 KiB on Apple M chips) per array, so small tables,
    // which are the many and the ones that regrow most often, use malloc.
    static constexpr std::size_t kMmapThreshold = std::size_t{1} << 20;  // 1 MiB

    struct FindResult {
        bool found;
        std::size_t index;
    };

    template <typename T>
    static T* allocate(std::size_t n) {
        std::size_t bytes = n * sizeof(T);
        if (bytes >= kMmapThreshold) {
            void* p = mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
            if (p == MAP_FAILED) throw std::bad_alloc();  // MAP_FAILED is (void*)-1, not nullptr
            return static_cast<T*>(p);
        } else {
            return std::allocator<T>{}.allocate(n);
        }
    }

    template <typename T>
    static void deallocate(T* ptr, std::size_t n) {
        std::size_t bytes = n * sizeof(T);
        if (bytes >= kMmapThreshold) {
            munmap(ptr, bytes);
        } else {
            std::allocator<T>{}.deallocate(ptr, n);
        }
    }

    // Sets capacity_ and slots_ to `capacity` empty slots (none for 0).
    void allocate_slots(std::size_t capacity) {
        assert(capacity == 0 || std::has_single_bit(capacity));
        assert(capacity <= (std::size_t{1} << 32));
        capacity_ = capacity;
        slots_ = capacity ? allocate<Slot>(capacity) : nullptr;
        std::uninitialized_fill_n(slots_, capacity, Slot{kEmpty, 0});
    }

    // The pool, created at the first insert into a table built without one.
    Pool& pool() {
        if (!pool_) {
            owned_pool_ = std::make_unique<Pool>();
            pool_ = owned_pool_.get();
        }
        return *pool_;
    }

    const Element& element_at(std::size_t index) const { return (*pool_)[slots_[index].element]; }
    Element& element_at(std::size_t index) { return (*pool_)[slots_[index].element]; }

    static HashValue mix(std::size_t h) noexcept {
        h ^= h >> 33;  h *= 0xff51afd7ed558ccdULL;
        h ^= h >> 33;  h *= 0xc4ceb9fe1a85ec53ULL;
        h ^= h >> 33;
        HashValue ret = static_cast<HashValue>(h);
        return ret != kEmpty ? ret : 1;
    }

    template <typename Q>
    HashValue get_hash(const Q& key) const {
        return mix(hash_(key));
    }

    double load_factor() const noexcept {
        return 1.0 * size() / capacity();
    }

    std::size_t distance_at(std::size_t index, HashValue hash) const {
        return (index - hash) & (capacity_ - 1);
    }

    std::size_t increase_index(std::size_t index) const noexcept {
        if (++index == capacity_) index = 0;
        return index;
    }

    // Moves every slot into a new array of `new_capacity` slots. Elements stay
    // where they are in the pool.
    void rehash(std::size_t new_capacity) {
        Slot* old_slots = slots_;
        const std::size_t old_capacity = capacity_;
        allocate_slots(new_capacity);
        for (std::size_t index = 0; index < old_capacity; ++index) {
            if (old_slots[index].hash != kEmpty) place(old_slots[index]);
        }
        if (old_slots) deallocate<Slot>(old_slots, old_capacity);
    }

    template <class Q>
    FindResult find_impl(const Q& key, HashValue hash) const {
        std::size_t index = hash & (capacity_ - 1);
        std::size_t cur = 0;
        while (slots_[index].hash != kEmpty && distance_at(index, slots_[index].hash) >= cur) {
            if (slots_[index].hash == hash && element_at(index).key == key) {
                return {true, index};
            }
            index = increase_index(index);
            ++cur;
        }
        return {false, index};
    }

    // Puts `slot`, whose key isn't in the table, in its place by Robin Hood
    // insertion. There must be a free slot. Doesn't change size_.
    void place(Slot slot) {
        place_from(slot, slot.hash & (capacity_ - 1), 0);
    }

    // Robin Hood insertion of `slot`, which is `cur` slots from its home at
    // slot `index`, onwards.
    void place_from(Slot slot, std::size_t index, std::size_t cur) {
        while (slots_[index].hash != kEmpty) {
            const std::size_t distance = distance_at(index, slots_[index].hash);
            if (cur > distance) {
                std::swap(slot, slots_[index]);
                cur = distance;
            }
            index = increase_index(index);
            ++cur;
        }
        slots_[index] = slot;
    }

    // Backward shift from slot `index`, whose element has been released or
    // handed to another table.
    void remove_slot_at(std::size_t index) {
        std::size_t next_index = increase_index(index);
        while (slots_[next_index].hash != kEmpty && distance_at(next_index, slots_[next_index].hash) != 0) {
            slots_[index] = slots_[next_index];
            index = next_index;
            next_index = increase_index(next_index);
        }
        slots_[index].hash = kEmpty;
        --size_;
    }

    template <class Q, class... Args>
    std::pair<V*, bool> try_emplace_with_hash(HashValue hash, Q&& key, Args&&... args) {
        const auto [found, index] = find_impl(key, hash);
        if (found) {
            return {&element_at(index).value, false};
        }
        // Not found: find_impl stopped where `key` belongs (an empty slot, or the
        // first element closer to its home than `key` would be).
        const Index element = pool().allocate(std::in_place, std::forward<Q>(key), std::forward<Args>(args)...);
        place_from(Slot{hash, element}, index, distance_at(index, hash));
        ++size_;
        return {&(*pool_)[element].value, true};
    }

    std::unique_ptr<Pool> owned_pool_;  // set only when the table created its own pool
    Pool* pool_ = nullptr;
    Hash hash_{};
    std::size_t size_ = 0;
    std::size_t capacity_ = 0;
    Slot* slots_ = nullptr;
};

}  // namespace myredis
