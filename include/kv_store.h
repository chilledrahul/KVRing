#pragma once
#include <array>
#include <cstdint>
#include <functional>
#include <optional>
#include <shared_mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "entry.h"

// In-memory versioned map, split into independently locked shards (v1 had one global lock).
//
// apply() is a last-write-wins merge, so it is commutative and idempotent: replaying the
// same records in any order, or twice, yields the same state. That property is what lets
// WAL replay, snapshots, replication and repair all share one code path.
class KVStore {
public:
    static constexpr size_t kShards = 16;

    // Stores `e` if it is newer than the current entry. Returns true if the state changed.
    bool apply(const std::string& key, Entry e);

    std::optional<Entry> get_entry(const std::string& key) const;       // includes tombstones
    std::optional<std::string> get(const std::string& key) const;       // live values only
    bool exists(const std::string& key) const;

    // Copies one shard under its lock; callers do slow work (network, disk) on the copy.
    std::vector<std::pair<std::string, Entry>> snapshot_shard(size_t shard) const;
    void for_each(const std::function<void(const std::string&, const Entry&)>& fn) const;

    // Removes tombstones whose version is older than `older_than`. Returns how many.
    size_t purge_tombstones(uint64_t older_than);

    struct Counts {
        size_t live = 0;
        size_t tombstones = 0;
    };
    Counts counts() const;

private:
    struct Shard {
        mutable std::shared_mutex mutex;
        std::unordered_map<std::string, Entry> map;
    };
    Shard& shard_for(const std::string& key) const;

    mutable std::array<Shard, kShards> shards_;
};
