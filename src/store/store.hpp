#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>

#include "store/incremental_hash_table.hpp"

namespace myredis {

// The key-value data of one server (phase 3: of one shard, owned by one thread).
// Keys and values are arbitrary bytes: they may be empty or contain '\0', "\r\n"...
//
// A key can have an expiry time. Once that time has passed, the key is gone:
// every function below must behave as if it had been deleted. Nothing runs in
// the background; an expired key is removed when it is next looked up.
class Store {
public:
    
    // Milliseconds, like Redis. (In nanoseconds, a 64-bit time only reaches 292
    // years, so a long EXPIRE would overflow.)
    using TimePoint =
        std::chrono::time_point<std::chrono::steady_clock, std::chrono::milliseconds>;

    // The expiry time of a key that never expires. A value of its own instead of
    // an optional: optional<TimePoint> takes 16 bytes (8 for the time, 1 for the
    // flag, 7 of padding), which made each hash table slot 72 bytes instead of
    // 64 with libc++. No real expiry reaches it. Never compute with it
    // (kNever + x overflows): compare with it first.
    static constexpr TimePoint kNever = TimePoint::max();

    struct Entry {
        std::string value;
        TimePoint expires_at = kNever;
        Entry(std::string_view other_value, TimePoint other_expires_at) :
            value(std::string(other_value)),
            expires_at(other_expires_at)
        {}
    };

    // `now` tells the current time. Tests pass a clock they can move by hand.
    explicit Store(std::function<TimePoint()> now = real_now) : now_(std::move(now)) {}

    // Inserts `key`, or replaces its value and removes its expiry. Copies both:
    // the caller's views usually point into a connection's input buffer, which is
    // erased right after.
    void set(std::string_view key, std::string_view value);

    // The value of `key`, or nullopt if there is no such key (an empty value is
    // not the same as no value). The view points into the store: use it before
    // the next call that isn't const.
    std::optional<std::string_view> get(std::string_view key);

    // Removes `key`. Returns whether it was there.
    bool del(std::string_view key);

    // Whether `key` is there, even if its value is empty.
    bool exists(std::string_view key);

    enum class IncrError { kNotAnInteger, kOverflow };

    // Adds 1 to the number stored at `key` (a missing key counts as 0) and
    // returns the new number. Numbers are stored as decimal text, so get()
    // returns them as strings. On error the value is left unchanged:
    //  - kNotAnInteger: the value is not a 64-bit integer written the way
    //    std::to_string would write it ("+5", " 5", "05", "-0" are refused).
    //  - kOverflow: the value is already the largest 64-bit integer.
    // An existing key keeps its expiry.
    std::variant<std::int64_t, IncrError> incr(std::string_view key);

    // The longest ttl expire() accepts: now + ttl can't overflow.
    static constexpr std::chrono::milliseconds kMaxTtl{std::numeric_limits<std::int64_t>::max() / 2};

    // Makes `key` expire `ttl` from now, replacing any earlier expiry. If `ttl`
    // is zero or negative, the key is deleted right away. Returns whether the
    // key was there.
    bool expire(std::string_view key, std::chrono::milliseconds ttl);

    struct NoSuchKey {};
    struct NoExpiry {};

    // How long `key` has left to live.
    std::variant<std::chrono::milliseconds, NoExpiry, NoSuchKey> ttl(std::string_view key);

    // Prefetching (see HashTable): hints that change nothing, for a caller that
    // knows which keys come next. Call hash_of once per key, prefetch_slot early,
    // prefetch_element later, then the real operation. prefetch_element returns
    // the entry it found (a hint, valid until the store next changes), so the
    // caller can prefetch the value's buffer once the entry has arrived.
    using KeyHash = std::uint32_t;
    KeyHash hash_of(std::string_view key) const { return map.hash_of(key); }
    void prefetch_slot(KeyHash hash) const { map.prefetch_slot(hash); }
    const Entry* prefetch_element(KeyHash hash) const { return map.prefetch_element(hash); }

    // Number of keys held in memory, including expired ones that nobody has
    // looked up since.
    std::size_t size() const { return map.size(); }

private:
    Entry* find(std::string_view key);

    static TimePoint real_now();

    std::function<TimePoint()> now_;

    // Our own open-addressing table (phase 2), which grows a few elements at a
    // time instead of all at once, so no SET stalls the server while it doubles.
    // Hashing by string_view lets every lookup use the caller's view directly,
    // without building a std::string. Entries live in a pool and never move, so
    // an Entry* stays valid until that key is erased.
    IncrementalHashTable<std::string, Entry, std::hash<std::string_view>> map;
    static_assert(std::is_same_v<KeyHash, decltype(map)::HashValue>);
};

}  // namespace myredis
