#include "kv_store.h"

#include <mutex>

KVStore::Shard& KVStore::shard_for(const std::string& key) const {
    return shards_[std::hash<std::string>{}(key) % kShards];
}

bool KVStore::apply(const std::string& key, Entry e) {
    Shard& shard = shard_for(key);
    std::unique_lock<std::shared_mutex> lock(shard.mutex);
    auto it = shard.map.find(key);
    if (it == shard.map.end()) {
        shard.map.emplace(key, std::move(e));
        return true;
    }
    if (!entry_newer(e, it->second)) return false;
    it->second = std::move(e);
    return true;
}

std::optional<Entry> KVStore::get_entry(const std::string& key) const {
    const Shard& shard = shard_for(key);
    std::shared_lock<std::shared_mutex> lock(shard.mutex);
    auto it = shard.map.find(key);
    if (it == shard.map.end()) return std::nullopt;
    return it->second;
}

std::optional<std::string> KVStore::get(const std::string& key) const {
    const Shard& shard = shard_for(key);
    std::shared_lock<std::shared_mutex> lock(shard.mutex);
    auto it = shard.map.find(key);
    if (it == shard.map.end() || it->second.tombstone) return std::nullopt;
    return it->second.value;
}

bool KVStore::exists(const std::string& key) const {
    const Shard& shard = shard_for(key);
    std::shared_lock<std::shared_mutex> lock(shard.mutex);
    auto it = shard.map.find(key);
    return it != shard.map.end() && !it->second.tombstone;
}

std::vector<std::pair<std::string, Entry>> KVStore::snapshot_shard(size_t shard) const {
    const Shard& s = shards_[shard % kShards];
    std::shared_lock<std::shared_mutex> lock(s.mutex);
    return {s.map.begin(), s.map.end()};
}

void KVStore::for_each(const std::function<void(const std::string&, const Entry&)>& fn) const {
    for (size_t i = 0; i < kShards; ++i) {
        for (const auto& [key, entry] : snapshot_shard(i)) fn(key, entry);
    }
}

size_t KVStore::purge_tombstones(uint64_t older_than) {
    size_t removed = 0;
    for (auto& shard : shards_) {
        std::unique_lock<std::shared_mutex> lock(shard.mutex);
        for (auto it = shard.map.begin(); it != shard.map.end();) {
            if (it->second.tombstone && it->second.version < older_than) {
                it = shard.map.erase(it);
                ++removed;
            } else {
                ++it;
            }
        }
    }
    return removed;
}

KVStore::Counts KVStore::counts() const {
    Counts c;
    for (const auto& shard : shards_) {
        std::shared_lock<std::shared_mutex> lock(shard.mutex);
        for (const auto& [key, entry] : shard.map) {
            (entry.tombstone ? c.tombstones : c.live)++;
        }
    }
    return c;
}
