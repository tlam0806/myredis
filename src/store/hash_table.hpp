#pragma once

#include <cstddef>
#include <functional>
#include <optional>
#include <utility>
#include <vector>
#include <memory>
#include <cstdint>
#include <bit>
#include <cmath>
#include <sys/mman.h> 
#include <new>
#include <algorithm>

namespace myredis {

// Open-addressing hash table with Robin Hood probing. Phase 2: replaces
// std::unordered_map inside Store.
//
// Design (decided 2026-12-18):
//  - One array of slots, no node per element. Each entry holds the key, the
//    value and the key's hash. The hash is compared before the key (cheap), and
//    reused when the table grows (no rehashing of keys).
//  - Robin Hood insertion: an element further from its home entry takes the entry
//    of one that is closer to its own home; the displaced one moves on.
//  - Erase by backward shift, no tombstones.
//  - Capacity is 0 or a power of two, so entry = hash & (capacity - 1). The hash
//    is mixed first: std::hash<int> returns the number itself, so without mixing
//    keys that share their low bits would all get the same home entry.
//  - Maximum load: your choice, between 50% and 95%. Tune it with the benchmark.
//
// Lookups take any type Q that Hash accepts and that compares with K using ==.
// With K = std::string and Hash = std::hash<std::string_view>, a lookup by
// std::string_view builds no std::string.
//
// Pointers returned by find() and try_emplace() are invalidated by the next
// try_emplace(), erase(), clear() or reserve(): those may move elements.
template <class K, class V, class Hash = std::hash<K>>
class HashTable {
public:
    HashTable() = default;
    explicit HashTable(const Hash& hash) : 
        hash_(hash),
        capacity_(kInitialCapacity),
        distances_(allocate<Distance>(kInitialCapacity)),
        entries_(allocate<Entry>(kInitialCapacity))
    {
        std::fill_n(distances_, capacity_, Distance{0});
    }

    void swap(HashTable& other) noexcept {
        std::swap(hash_, other.hash_);
        std::swap(size_, other.size_);
        std::swap(capacity_, other.capacity_);
        std::swap(distances_, other.distances_);
        std::swap(entries_, other.entries_);
    }

    HashTable(const Hash& hash, std::size_t capacity) : 
        hash_(hash),
        capacity_(capacity),
        distances_(allocate<Distance>(capacity)),
        entries_(allocate<Entry>(capacity))
    {
        std::fill_n(distances_, capacity_, Distance{0});
    }

    ~HashTable() noexcept {
        clear();
        if (entries_) deallocate<Entry>(entries_, capacity_);
        if (distances_) deallocate<Distance>(distances_, capacity_);
    }


    // Deep copy: the two tables share nothing afterwards.
    HashTable(const HashTable& other) :
        HashTable(other.hash_, other.capacity_)
    {
        for (std::size_t index = 0; index < other.capacity_; ++index) {
            if (!other.distances_[index]) continue;
            const Entry& entry = other.entries_[index];
            try_emplace_with_hash(entry.hash, entry.key, entry.value);
        }
    }

    // Takes other's slots without copying elements. `other` is left empty, with
    // capacity 0, and can still be used.
    HashTable(HashTable&& other) noexcept {
        swap(other);
    }

    HashTable& operator=(HashTable other) noexcept {
        swap(other);
        return *this;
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
        if (capacity_ == 0) return nullptr;
        auto [found, index, distance] = find_impl(key);
        return found ? &entries_[index].value : nullptr;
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
        if (capacity_ == 0) {
            return false;
        }
        // TODO(phase 2)
        auto [found, index, distance] = find_impl(key);
        if (!found) {
            return false;
        }
        erase_at(index);
        return true;
    }

    // Removes every element. Keeps the capacity.
    void clear() {
        // TODO(phase 2)
        for (std::size_t i = 0; i < capacity_; ++i) {
            if (distances_[i] > 0) {
                std::destroy_at(entries_ + i);
                distances_[i] = 0;
            }
        }
        size_ = 0;
    }

    // Makes room for `n` elements: inserting up to n of them causes no regrowth.
    // Never shrinks the table.
    void reserve(std::size_t n) {
        n = std::bit_ceil((std::size_t)std::ceil(n / kMaxLoadFactor));
        if (n > capacity_) {
            rehash(n);
        }
    }

    // Longest distance, in slots, between an element and its home entry (0 when
    // the table is empty). For tests and stats: Robin Hood keeps it short.
    std::size_t max_probe_distance() const {
        // TODO(phase 2)
        Distance distance = 0;
        for (std::size_t index = 0; index < capacity_; ++index) {
            if (!distances_[index]) continue;
            distance = std::max(distance, static_cast<Distance>(distances_[index] - 1));
        }
        return distance;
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

    std::size_t grown_capacity() const { 
        return std::max(kInitialCapacity, capacity_ * 2); 
    }

    // Whether slot `index` (less than capacity()) holds an element.
    bool occupied_at(std::size_t index) const {
        return distances_[index] > 0;
    }

    // Moves the element in slot `index` (which must hold one) into `other`,
    // which must not hold its key yet, and removes it from this table with
    // backward shift: afterwards, slot `index` may hold another element that
    // slid back into it. Reuses the stored hash: Hash is not called.
    void move_entry_to(std::size_t index, HashTable& other) {
        // TODO(phase 2)
        if (distances_[index] == 0) {
            return;
        }
        Entry& entry = entries_[index];
        other.try_emplace_with_hash(entry.hash, std::move(entry.key), std::move(entry.value));
        erase_at(index);
    }

private:
    constexpr static std::size_t kInitialCapacity = 8;
    constexpr static double kMaxLoadFactor = 0.75;
    using Distance = std::uint16_t; // 0 for empty, otherwise distance + 1

    // Arrays of at least this many bytes come straight from the OS (mmap), so
    // munmap gives them back as soon as the table regrows or is destroyed:
    // macOS malloc would keep them. Below it, mmap would cost two system calls
    // and a whole page (16 KiB on Apple M chips) per array, so small tables,
    // which are the many and the ones that regrow most often, use malloc.
    constexpr static std::size_t kMmapThreshold = std::size_t{1} << 20;  // 1 MiB

    void erase_at(std::size_t index) {
        std::size_t next_index = increase_index(index);
        while (distances_[next_index] > 1) { 
            entries_[index] = std::move(entries_[next_index]);
            distances_[index] = distances_[next_index] - 1;
            index = next_index;
            next_index = increase_index(next_index);
        }
        std::destroy_at(entries_ + index);
        distances_[index] = 0;
        --size_;
    }

    template<typename T>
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

    template<typename T>
    static void deallocate(T* ptr, std::size_t n) {
        std::size_t bytes = n * sizeof(T);
        if (bytes >= kMmapThreshold) {
            munmap(ptr, bytes);
        } else {
            std::allocator<T>{}.deallocate(ptr, n);
        }
    }

    static std::size_t mix(std::size_t h) noexcept {
        h ^= h >> 33;  h *= 0xff51afd7ed558ccdULL;
        h ^= h >> 33;  h *= 0xc4ceb9fe1a85ec53ULL;
        h ^= h >> 33;
        return h;
    }

    template<typename Q>
    std::size_t get_hash(const Q& key) const {
        return mix(hash_(key));
    }

    struct Entry {
        K key;
        V value;
        std::size_t hash;
    };

    struct FindResult {
        bool found;
        std::size_t index;
        Distance distance;
    };

    double load_factor() const noexcept {
        return 1.0 * size() / capacity();
    }

    void rehash(std::size_t new_capacity) {
        HashTable new_table(hash_, new_capacity);
        for (std::size_t index = 0; index < capacity_; ++index) {
            if (!distances_[index]) continue;
            Entry& entry = entries_[index];
            new_table.try_emplace_with_hash(entry.hash, std::move(entry.key), std::move(entry.value));
        }
        swap(new_table);
    }    

    template<typename Q>
    FindResult find_impl(const Q& key) const {
        std::size_t hash = get_hash(key);
        return find_impl(key, hash);
    }

    std::size_t increase_index(std::size_t index) const noexcept {
        if (++index == capacity_) index = 0;
        return index;
    }

    template <class Q>
    FindResult find_impl(const Q& key, std::size_t hash) const {
        std::size_t index = hash & (capacity_ - 1);
        Distance cur = 1;
        while (distances_[index] >= cur) {
            if (distances_[index] == cur && hash == entries_[index].hash && key == entries_[index].key) {
                return {true, index, cur};
            }
            index = increase_index(index);
            ++cur;
        }
        return {false, index, cur};
    }

    template <class Q, class... Args>
    std::pair<V*, bool> try_emplace_with_hash(std::size_t hash, Q&& key, Args&&... args) {
        // TODO(phase 2)
        std::size_t index = hash & (capacity_ - 1);
        Distance cur = 1;
        std::optional<Entry> entry;
        V* ret = nullptr;
        while (distances_[index]) {
            if (distances_[index] == cur && hash == entries_[index].hash && key == entries_[index].key) {
                return std::make_pair(&entries_[index].value, false);
            }
            if (cur > distances_[index]) {
                std::swap(cur, distances_[index]);
                if (!entry) {
                    entry = Entry(
                        K(std::forward<Q>(key)),
                        V(std::forward<Args>(args)...),
                        hash
                    );
                    std::swap(*entry, entries_[index]);
                    ret = &entries_[index].value;
                } else {
                    std::swap(*entry, entries_[index]);
                }
            }
            index = increase_index(index);
            ++cur;
        } 
        if (!entry) {
            entry = Entry(
                K(std::forward<Q>(key)),
                V(std::forward<Args>(args)...),
                hash
            );
        }
        std::construct_at(entries_ + index, std::move(*entry));
        distances_[index] = cur;
        ++size_;
        if (ret == nullptr) {
            ret = &entries_[index].value;
        }
        return std::make_pair(ret, true);
    }
    
    Hash hash_{};
    std::size_t size_ = 0;
    std::size_t capacity_ = 0;

    Distance* distances_ = nullptr; 
    Entry* entries_ = nullptr;
};

}  // namespace myredis
