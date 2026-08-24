#include <mutex>

#include "kv_store.h"

bool KVStore::set(const std::string& key, const std::string& value) {
    if (key.empty()) return false;
    std::unique_lock lock(mutex_);
    store_[key] = value;
    return true;
}

std::optional<std::string> KVStore::get(const std::string& key) const {
    std::shared_lock lock(mutex_);
    auto it = store_.find(key);
    if (it == store_.end()) return std::nullopt;
    return it->second;
}

bool KVStore::remove(const std::string& key) {
    std::unique_lock lock(mutex_);
    return store_.erase(key) > 0;
}

bool KVStore::exists(const std::string& key) const {
    std::shared_lock lock(mutex_);
    return store_.find(key) != store_.end();
}

std::vector<std::pair<std::string, std::string>> KVStore::snapshot() const {
    std::shared_lock lock(mutex_);
    return {store_.begin(), store_.end()};
}

size_t KVStore::size() const {
    std::shared_lock lock(mutex_);
    return store_.size();
}
