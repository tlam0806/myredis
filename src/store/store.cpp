#include <memory> 
#include "store/store.hpp"
#include "util/parse_int.hpp"


namespace myredis {

Store::TimePoint Store::real_now() {
    return std::chrono::time_point_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now());
}

void Store::set(std::string_view key, std::string_view value) {
    map[std::string(key)] = Entry{std::string(value), std::nullopt};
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
    return map.erase(std::string(key));
}

bool Store::exists(std::string_view key) {
    return find(key) != nullptr;
}

std::variant<std::int64_t, Store::IncrError> Store::incr(std::string_view key) {
    find(key);
    auto [it, inserted] = map.try_emplace(std::string(key), std::to_string(0), std::nullopt);
    std::string& str = it->second.value;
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
        map.erase(std::string(key));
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
    if (!entry->expires_at) {
        return Store::NoExpiry{};
    }
    return *entry->expires_at - now_();
}

Store::Entry* Store::find(std::string_view key) {
    auto it = map.find(std::string(key));
    if (it == map.end()) {
        return nullptr;
    }
    Entry& entry = it->second;
    if (entry.expires_at && *entry.expires_at <= now_()) {
        map.erase(it);
        return nullptr;
    }
    return std::addressof(entry);
}

}  // namespace myredis
