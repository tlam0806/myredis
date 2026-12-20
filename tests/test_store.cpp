// Tests for Store: the key-value data behind GET and SET.

#include <gtest/gtest.h>

#include <chrono>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <variant>

#include "fake_clock.hpp"
#include "store/store.hpp"

using myredis::Store;

TEST(Store, MissingKeyHasNoValue) {
    Store s;
    EXPECT_EQ(s.get("nope"), std::nullopt);
    EXPECT_EQ(s.get("nope"), std::nullopt);  // looking it up must not create it
}

TEST(Store, GetReturnsWhatWasSet) {
    Store s;
    s.set("foo", "bar");
    s.set("one", "1");
    EXPECT_EQ(s.get("foo"), "bar");
    EXPECT_EQ(s.get("one"), "1");
    EXPECT_EQ(s.get("fo"), std::nullopt);
    EXPECT_EQ(s.get("FOO"), std::nullopt);  // keys are case-sensitive
}

TEST(Store, SetReplacesTheOldValue) {
    Store s;
    s.set("k", "first");
    s.set("k", "a much longer value that does not fit in a small string buffer");
    EXPECT_EQ(s.get("k"), "a much longer value that does not fit in a small string buffer");
    s.set("k", "x");
    EXPECT_EQ(s.get("k"), "x");
}

TEST(Store, EmptyValueIsNotAMissingKey) {
    Store s;
    s.set("k", "");
    ASSERT_TRUE(s.get("k").has_value());
    EXPECT_EQ(s.get("k"), "");
}

TEST(Store, EmptyKeyIsAllowed) {
    Store s;
    EXPECT_EQ(s.get(""), std::nullopt);
    s.set("", "v");
    EXPECT_EQ(s.get(""), "v");
}

TEST(Store, KeysAndValuesAreBinarySafe) {
    // Two keys that differ only after a '\0' are different keys.
    const std::string k1("a\0b", 3);
    const std::string k2("a\0c", 3);
    const std::string v("\0\r\n\xff", 4);
    Store s;
    s.set(k1, v);
    s.set(k2, "other");
    EXPECT_EQ(s.get(k1), v);
    EXPECT_EQ(s.get(k2), "other");
    EXPECT_EQ(s.get("a"), std::nullopt);
}

TEST(Store, KeepsItsOwnCopy) {
    // In the server, key and value point into a buffer that is reused for the
    // next request. Short and long strings are stored differently (small string
    // optimization), so check both.
    Store s;
    std::string key = "key";
    std::string short_value = "short";
    std::string long_key(100, 'k');
    std::string long_value(1000, 'v');
    s.set(key, short_value);
    s.set(long_key, long_value);

    key.assign(key.size(), '#');
    short_value.assign(short_value.size(), '#');
    long_key.assign(long_key.size(), '#');
    long_value.assign(long_value.size(), '#');

    EXPECT_EQ(s.get("key"), "short");
    EXPECT_EQ(s.get(std::string(100, 'k')), std::string(1000, 'v'));
}

TEST(Store, HoldsManyKeys) {
    // Enough keys to make the table grow and move its entries many times.
    constexpr int kKeys = 100'000;
    Store s;
    for (int i = 0; i < kKeys; ++i) s.set("key:" + std::to_string(i), std::to_string(i * 7));
    for (int i = 0; i < kKeys; ++i) {
        ASSERT_EQ(s.get("key:" + std::to_string(i)), std::to_string(i * 7)) << "key " << i;
    }
    EXPECT_EQ(s.get("key:" + std::to_string(kKeys)), std::nullopt);
}

TEST(Store, StoresAreIndependent) {
    // No global state: in phase 3 every thread has its own store.
    Store a;
    Store b;
    a.set("k", "from a");
    EXPECT_EQ(b.get("k"), std::nullopt);
    b.set("k", "from b");
    EXPECT_EQ(a.get("k"), "from a");
}

TEST(Store, DelRemovesTheKey) {
    Store s;
    s.set("a", "1");
    s.set("b", "2");
    EXPECT_TRUE(s.del("a"));
    EXPECT_EQ(s.get("a"), std::nullopt);
    EXPECT_EQ(s.get("b"), "2");  // the others are untouched
    EXPECT_FALSE(s.del("a"));    // already gone
    EXPECT_FALSE(s.del("never existed"));
    EXPECT_EQ(s.get("b"), "2");
}

TEST(Store, KeyCanBeSetAgainAfterDel) {
    Store s;
    s.set("k", "old");
    EXPECT_TRUE(s.del("k"));
    s.set("k", "new");
    EXPECT_EQ(s.get("k"), "new");
    EXPECT_TRUE(s.del("k"));
}

TEST(Store, ExistsLooksAtTheKeyNotTheValue) {
    Store s;
    EXPECT_FALSE(s.exists("k"));
    EXPECT_FALSE(s.exists("k"));  // asking must not create it
    s.set("k", "");
    EXPECT_TRUE(s.exists("k"));  // an empty value is still a value
    EXPECT_TRUE(s.del("k"));
    EXPECT_FALSE(s.exists("k"));
}

TEST(Store, SurvivesManyDeletes) {
    // Delete every other key, then check that each remaining key is still
    // reachable. Easy for std::unordered_map; a classic bug in the open
    // addressing table of phase 2.
    constexpr int kKeys = 10'000;
    const auto key = [](int i) { return "key:" + std::to_string(i); };
    Store s;
    for (int i = 0; i < kKeys; ++i) s.set(key(i), std::to_string(i));
    for (int i = 0; i < kKeys; i += 2) ASSERT_TRUE(s.del(key(i))) << "key " << i;
    for (int i = 0; i < kKeys; ++i) {
        ASSERT_EQ(s.exists(key(i)), i % 2 == 1) << "key " << i;
        if (i % 2 == 1) ASSERT_EQ(s.get(key(i)), std::to_string(i)) << "key " << i;
    }
}

namespace {

using IncrError = Store::IncrError;
constexpr std::int64_t kMax = std::numeric_limits<std::int64_t>::max();
constexpr std::int64_t kMin = std::numeric_limits<std::int64_t>::min();

// Readable result of incr() for EXPECT_EQ: the number, or the kind of error.
std::string incr(Store& s, std::string_view key) {
    const auto r = s.incr(key);
    if (const auto* n = std::get_if<std::int64_t>(&r)) return std::to_string(*n);
    return std::get<IncrError>(r) == IncrError::kOverflow ? "overflow" : "not an integer";
}

}  // namespace

TEST(Store, IncrAddsOneAndStoresTheResult) {
    Store s;
    s.set("n", "10");
    EXPECT_EQ(incr(s, "n"), "11");
    EXPECT_EQ(s.get("n"), "11");  // stored as text
    EXPECT_EQ(incr(s, "n"), "12");
    s.set("n", "99");
    EXPECT_EQ(incr(s, "n"), "100");  // one more digit
    EXPECT_EQ(s.get("n"), "100");
}

TEST(Store, IncrOfMissingKeyStartsAtZero) {
    Store s;
    EXPECT_EQ(incr(s, "n"), "1");
    EXPECT_EQ(s.get("n"), "1");
    EXPECT_EQ(incr(s, "n"), "2");
    EXPECT_TRUE(s.del("n"));
    EXPECT_EQ(incr(s, "n"), "1");
}

TEST(Store, IncrWorksOnNegativeNumbers) {
    Store s;
    s.set("n", "-2");
    EXPECT_EQ(incr(s, "n"), "-1");
    EXPECT_EQ(incr(s, "n"), "0");
    EXPECT_EQ(incr(s, "n"), "1");
    s.set("n", std::to_string(kMin));
    EXPECT_EQ(incr(s, "n"), std::to_string(kMin + 1));
}

TEST(Store, IncrRefusesWhatIsNotAnInteger) {
    // Checked against real Redis. Leading zeros and "-0" are refused too:
    // std::from_chars accepts them, so parsing alone is not enough.
    const std::string_view bad[] = {
        "", " ", "hello", "10abc", "abc10", " 10", "10 ", "+5", "1.5", "0x10", "-", "--1",
        "010", "00", "-0", "-01",
        "9223372036854775808", "-9223372036854775809", "99999999999999999999999",
        std::string_view("1\0", 2),
    };
    for (const std::string_view value : bad) {
        Store s;
        s.set("k", value);
        EXPECT_EQ(incr(s, "k"), "not an integer") << "value '" << value << "'";
        EXPECT_EQ(s.get("k"), value) << "the value must not change";
    }
}

TEST(Store, IncrDetectsOverflow) {
    Store s;
    s.set("n", std::to_string(kMax - 1));
    EXPECT_EQ(incr(s, "n"), std::to_string(kMax));
    EXPECT_EQ(incr(s, "n"), "overflow");
    EXPECT_EQ(incr(s, "n"), "overflow");
    EXPECT_EQ(s.get("n"), std::to_string(kMax));  // unchanged
}

// ---------------------------------------------------------------------------
// Expiry
// ---------------------------------------------------------------------------

namespace {

using std::chrono::milliseconds;
using std::chrono::seconds;

// Readable result of ttl() for EXPECT_EQ.
std::string ttl(Store& s, std::string_view key) {
    const auto r = s.ttl(key);
    if (const auto* left = std::get_if<milliseconds>(&r)) return std::to_string(left->count()) + " ms";
    return std::holds_alternative<Store::NoExpiry>(r) ? "no expiry" : "no such key";
}

}  // namespace

TEST(StoreExpiry, TtlTellsTheThreeCasesApart) {
    FakeClock clock;
    Store s(clock.source());
    EXPECT_EQ(ttl(s, "k"), "no such key");
    s.set("k", "v");
    EXPECT_EQ(ttl(s, "k"), "no expiry");
    EXPECT_TRUE(s.expire("k", seconds(10)));
    EXPECT_EQ(ttl(s, "k"), "10000 ms");
    clock.advance(milliseconds(2500));
    EXPECT_EQ(ttl(s, "k"), "7500 ms");
}

TEST(StoreExpiry, ExpireOfMissingKeyReturnsFalse) {
    FakeClock clock;
    Store s(clock.source());
    EXPECT_FALSE(s.expire("k", seconds(10)));
    EXPECT_FALSE(s.exists("k"));  // and must not create it
    EXPECT_FALSE(s.expire("k", seconds(-1)));
}

TEST(StoreExpiry, KeyLivesUntilItsTimeIsUp) {
    FakeClock clock;
    Store s(clock.source());
    s.set("k", "v");
    s.set("other", "w");
    EXPECT_TRUE(s.expire("k", seconds(10)));
    clock.advance(milliseconds(9'999));
    EXPECT_EQ(s.get("k"), "v");
    EXPECT_EQ(ttl(s, "k"), "1 ms");
    clock.advance(milliseconds(2));
    EXPECT_EQ(s.get("k"), std::nullopt);
    EXPECT_EQ(s.get("other"), "w");
}

TEST(StoreExpiry, EveryFunctionTreatsAnExpiredKeyAsMissing) {
    // A new store for each check: the first lookup may delete the key, which
    // would hide a bug in the functions called after it.
    const auto with_expired_key = [](auto check) {
        FakeClock clock;
        Store s(clock.source());
        s.set("k", "5");
        EXPECT_TRUE(s.expire("k", seconds(10)));
        clock.advance(seconds(11));
        check(s);
    };
    with_expired_key([](Store& s) { EXPECT_EQ(s.get("k"), std::nullopt); });
    with_expired_key([](Store& s) { EXPECT_FALSE(s.exists("k")); });
    with_expired_key([](Store& s) { EXPECT_FALSE(s.del("k")); });
    with_expired_key([](Store& s) { EXPECT_EQ(ttl(s, "k"), "no such key"); });
    with_expired_key([](Store& s) { EXPECT_FALSE(s.expire("k", seconds(10))); });
    with_expired_key([](Store& s) {
        // INCR starts again from zero, and the old expiry must not come back.
        EXPECT_EQ(incr(s, "k"), "1");
        EXPECT_EQ(ttl(s, "k"), "no expiry");
    });
    with_expired_key([](Store& s) {
        s.set("k", "new");
        EXPECT_EQ(s.get("k"), "new");
        EXPECT_EQ(ttl(s, "k"), "no expiry");
    });
}

TEST(StoreExpiry, SetRemovesTheExpiry) {
    FakeClock clock;
    Store s(clock.source());
    s.set("k", "old");
    EXPECT_TRUE(s.expire("k", seconds(10)));
    s.set("k", "new");
    EXPECT_EQ(ttl(s, "k"), "no expiry");
    clock.advance(seconds(11));
    EXPECT_EQ(s.get("k"), "new");
}

TEST(StoreExpiry, IncrKeepsTheExpiry) {
    FakeClock clock;
    Store s(clock.source());
    s.set("n", "5");
    EXPECT_TRUE(s.expire("n", seconds(10)));
    clock.advance(seconds(4));
    EXPECT_EQ(incr(s, "n"), "6");
    EXPECT_EQ(ttl(s, "n"), "6000 ms");  // not restarted either
    clock.advance(seconds(7));
    EXPECT_EQ(s.get("n"), std::nullopt);
}

TEST(StoreExpiry, DelForgetsTheExpiry) {
    FakeClock clock;
    Store s(clock.source());
    s.set("n", "5");
    EXPECT_TRUE(s.expire("n", seconds(10)));
    EXPECT_TRUE(s.del("n"));
    EXPECT_EQ(incr(s, "n"), "1");
    EXPECT_EQ(ttl(s, "n"), "no expiry");
}

TEST(StoreExpiry, NewExpiryReplacesTheOldOne) {
    FakeClock clock;
    Store s(clock.source());
    s.set("k", "v");
    EXPECT_TRUE(s.expire("k", seconds(10)));
    EXPECT_TRUE(s.expire("k", seconds(100)));  // longer
    EXPECT_EQ(ttl(s, "k"), "100000 ms");
    clock.advance(seconds(50));
    EXPECT_EQ(s.get("k"), "v");
    EXPECT_TRUE(s.expire("k", seconds(1)));  // shorter, counted from now
    EXPECT_EQ(ttl(s, "k"), "1000 ms");
    clock.advance(seconds(2));
    EXPECT_FALSE(s.exists("k"));
}

TEST(StoreExpiry, ZeroOrNegativeTtlDeletesTheKey) {
    for (const seconds t : {seconds(0), seconds(-1), seconds(-1'000'000)}) {
        FakeClock clock;
        Store s(clock.source());
        s.set("k", "v");
        EXPECT_TRUE(s.expire("k", t)) << "the key was there";
        EXPECT_FALSE(s.exists("k")) << t.count() << " s";
    }
}

TEST(StoreExpiry, VeryLongTtlDoesNotOverflow) {
    FakeClock clock;
    Store s(clock.source());
    s.set("k", "v");
    EXPECT_TRUE(s.expire("k", Store::kMaxTtl));
    EXPECT_EQ(s.get("k"), "v");
    clock.advance(std::chrono::hours(24 * 365 * 1000));
    EXPECT_EQ(s.get("k"), "v");
}

TEST(StoreExpiry, LookingUpAnExpiredKeyFreesItsMemory) {
    FakeClock clock;
    Store s(clock.source());
    for (const char* k : {"a", "b", "c"}) {
        s.set(k, "v");
        EXPECT_TRUE(s.expire(k, seconds(10)));
    }
    s.set("stays", "v");
    EXPECT_EQ(s.size(), 4u);
    clock.advance(seconds(11));
    EXPECT_EQ(s.get("a"), std::nullopt);
    EXPECT_EQ(s.size(), 3u);
    EXPECT_FALSE(s.exists("b"));
    EXPECT_EQ(s.size(), 2u);
    EXPECT_EQ(s.get("stays"), "v");
    EXPECT_EQ(s.size(), 2u);
}

// The expiry is a plain TimePoint, with kNever for "no expiry", not an
// optional<TimePoint> (16 bytes with its flag and padding). With libc++ this
// keeps each hash table slot at 64 bytes: key 24, value 24, expiry 8, hash 8.
TEST(StoreExpiry, EntryIsTheValueAndTheExpiryWithNoPadding) {
    static_assert(sizeof(Store::Entry) == sizeof(std::string) + sizeof(Store::TimePoint),
                  "Store::Entry grew: check the type of expires_at");
}

// Reading the clock is a call through std::function plus a read of the system
// clock, about 7 ns. When find() read it for every key, GET with 1M keys went
// from 57 to 78 ns (NOTES.md). A key with no expiry must not need the clock.
TEST(StoreExpiry, KeysWithoutExpiryDontReadTheClock) {
    int reads = 0;
    Store s([&reads] {
        ++reads;
        return Store::TimePoint{std::chrono::hours(1000)};
    });
    s.set("k", "v");
    s.set("n", "41");
    EXPECT_EQ(s.get("k"), "v");
    EXPECT_TRUE(s.exists("k"));
    EXPECT_EQ(ttl(s, "k"), "no expiry");
    EXPECT_EQ(std::get<std::int64_t>(s.incr("n")), 42);
    EXPECT_TRUE(s.del("k"));
    EXPECT_EQ(reads, 0);
}

TEST(StoreExpiry, UsesTheRealClockByDefault) {
    Store s;
    s.set("k", "v");
    EXPECT_TRUE(s.expire("k", milliseconds(30)));
    EXPECT_TRUE(s.exists("k"));
    std::this_thread::sleep_for(milliseconds(60));
    EXPECT_FALSE(s.exists("k"));
}

// Prefetching is a hint: it must not change the store, not even remove an
// expired key the way a lookup does.
TEST(Store, PrefetchChangesNothing) {
    FakeClock clock;
    Store s(clock.source());
    s.prefetch_slot(s.hash_of("empty store"));
    s.prefetch_element(s.hash_of("empty store"));

    for (int i = 0; i < 1000; ++i) s.set("k" + std::to_string(i), "v");
    for (int i = 0; i < 1000; i += 2) s.expire("k" + std::to_string(i), std::chrono::seconds(1));
    clock.advance(std::chrono::seconds(2));
    ASSERT_EQ(s.size(), 1000u) << "expired keys stay until they are looked up";

    for (int i = 0; i < 2000; ++i) {
        const Store::KeyHash h = s.hash_of("k" + std::to_string(i));
        s.prefetch_slot(h);
        s.prefetch_element(h);
    }
    EXPECT_EQ(s.size(), 1000u) << "a prefetch must not remove expired keys";
    EXPECT_EQ(s.get("k1"), "v");
    EXPECT_EQ(s.get("k0"), std::nullopt);
}
