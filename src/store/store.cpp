#include "store/store.hpp"
#include "util/parse_int.hpp"


namespace myredis {

Store::TimePoint Store::real_now() {
    return std::chrono::time_point_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now());
}

void Store::set(std::string_view key, std::string_view value) {
    *map.try_emplace(key).first = Entry{std::string(value), kNever};
}

std::optional<std::string_view> Store::get(std::string_view key) {
    Entry* entry = find(key);
    if (entry == nullptr) {
        return std::nullopt;
    }
    return entry->value;
}

bool Store::del(std::string_view key) {
    find(key);
    return map.erase(key);
}

bool Store::exists(std::string_view key) {
    return find(key) != nullptr;
}

std::variant<std::int64_t, Store::IncrError> Store::incr(std::string_view key) {
    find(key);
    auto [entry, inserted] = map.try_emplace(key, std::to_string(0), kNever);
    std::string& str = entry->value;
    const std::optional<std::int64_t> value = parse_int(str);
    if (!value) {
        return IncrError::kNotAnInteger;
    }
    if (*value == std::numeric_limits<std::int64_t>::max()) {
        return IncrError::kOverflow;
    }
    str = std::to_string(*value + 1);
    return *value + 1;
}

bool Store::expire(std::string_view key, std::chrono::milliseconds ttl) {
    // TODO(phase 1): implement. Make tests/test_store.cpp pass.
    Entry* entry = find(key);
    if (entry == nullptr) {
        return false;
    }
    if (ttl.count() <= 0) {
        map.erase(key);
        return true;
    }
    entry->expires_at = now_() + ttl;
    return true;
}

std::variant<std::chrono::milliseconds, Store::NoExpiry, Store::NoSuchKey> Store::ttl(
    std::string_view key) {
    // TODO(phase 1): implement.
    Entry* entry = find(key);
    if (entry == nullptr) {
        return Store::NoSuchKey{};
    }
    if (entry->expires_at == kNever) {
        return Store::NoExpiry{};
    }
    return entry->expires_at - now_();
}

Store::Entry* Store::find(std::string_view key) {
    Entry* entry = map.find(key);
    if (entry == nullptr) {
        return nullptr;
    }
    if (entry->expires_at != kNever && entry->expires_at <= now_()) {
        map.erase(key);  // a second lookup: the table has no erase by position
        return nullptr;
    }
    return entry;
}

}  // namespace myredis
