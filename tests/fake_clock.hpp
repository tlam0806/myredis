#pragma once

#include <chrono>

#include "store/store.hpp"

// A clock that only moves when a test says so, so that testing a 10 second
// expiry doesn't take 10 seconds.
//
//   FakeClock clock;
//   Store store(clock.source());
//   clock.advance(std::chrono::seconds(10));
class FakeClock {
public:
    // The store keeps a reference to this clock: it must outlive the store.
    auto source() {
        return [this] { return now_; };
    }
    void advance(std::chrono::milliseconds d) { now_ += d; }

private:
    // Not zero, so that "no expiry" can't be confused with the current time.
    myredis::Store::TimePoint now_{std::chrono::hours(1000)};
};
