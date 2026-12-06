#include <algorithm>
#include <map>
#include <random>
#include <set>
#include <thread>

#include "kv_store.h"
#include "test_framework.h"

namespace {
Entry E(uint64_t version, const std::string& value, bool tombstone = false) {
    Entry e;
    e.version = version;
    e.value = value;
    e.tombstone = tombstone;
    return e;
}
}  // namespace

TEST(store_last_write_wins_by_version) {
    KVStore s;
    CHECK(s.apply("k", E(10, "a")));
    CHECK(!s.apply("k", E(5, "old")));    // older: ignored
    CHECK(!s.apply("k", E(10, "a")));     // identical: no-op
    CHECK(s.apply("k", E(11, "b")));
    CHECK_EQ(s.get("k").value_or("?"), std::string("b"));
    CHECK_EQ(s.get_entry("k")->version, uint64_t{11});
}

TEST(store_tombstone_hides_value_but_blocks_stale_resurrection) {
    KVStore s;
    s.apply("k", E(10, "v"));
    CHECK(s.apply("k", E(20, "", true)));  // delete
    CHECK(!s.get("k").has_value());
    CHECK(!s.exists("k"));
    CHECK(s.get_entry("k").has_value());   // the tombstone itself is still stored
    CHECK(!s.apply("k", E(15, "stale")));  // a replica replaying an old write cannot bring it back
    CHECK(!s.exists("k"));
    CHECK(s.apply("k", E(30, "again")));   // a genuinely newer write does
    CHECK_EQ(s.get("k").value_or("?"), std::string("again"));
}

TEST(store_apply_is_order_independent) {
    // The property that makes replay/replication/repair share one code path.
    std::vector<std::pair<std::string, Entry>> ops;
    std::mt19937 rng(7);
    for (int i = 0; i < 2000; ++i) {
        ops.push_back({"k" + std::to_string(rng() % 20), E(1 + rng() % 500, std::to_string(rng() % 7), rng() % 4 == 0)});
        if (ops.back().second.tombstone) ops.back().second.value.clear();
    }
    KVStore forward, shuffled, twice;
    for (const auto& [k, e] : ops) forward.apply(k, e);
    auto copy = ops;
    std::shuffle(copy.begin(), copy.end(), rng);
    for (const auto& [k, e] : copy) shuffled.apply(k, e);
    for (const auto& [k, e] : ops) twice.apply(k, e);
    for (const auto& [k, e] : ops) twice.apply(k, e);  // replaying everything again changes nothing
    for (int i = 0; i < 20; ++i) {
        const std::string k = "k" + std::to_string(i);
        CHECK(forward.get_entry(k) == shuffled.get_entry(k));
        CHECK(forward.get_entry(k) == twice.get_entry(k));
    }
}

TEST(store_purge_removes_only_old_tombstones) {
    KVStore s;
    s.apply("live", E(5, "v"));
    s.apply("old-del", E(10, "", true));
    s.apply("new-del", E(100, "", true));
    CHECK_EQ(s.purge_tombstones(50), size_t{1});
    CHECK(!s.get_entry("old-del").has_value());
    CHECK(s.get_entry("new-del").has_value());
    CHECK(s.get_entry("live").has_value());
    const auto counts = s.counts();
    CHECK_EQ(counts.live, size_t{1});
    CHECK_EQ(counts.tombstones, size_t{1});
}

TEST(store_snapshot_covers_every_key_exactly_once) {
    KVStore s;
    for (int i = 0; i < 1000; ++i) s.apply("key" + std::to_string(i), E(1 + i, "v"));
    std::set<std::string> seen;
    size_t total = 0;
    for (size_t shard = 0; shard < KVStore::kShards; ++shard) {
        for (const auto& [k, e] : s.snapshot_shard(shard)) {
            seen.insert(k);
            ++total;
        }
    }
    CHECK_EQ(total, size_t{1000});
    CHECK_EQ(seen.size(), size_t{1000});
    size_t via_for_each = 0;
    s.for_each([&](const std::string&, const Entry&) { ++via_for_each; });
    CHECK_EQ(via_for_each, size_t{1000});
}

TEST(store_concurrent_applies_converge_to_the_sequential_result) {
    constexpr int kThreads = 8, kOps = 5000, kKeys = 50;
    std::vector<std::vector<std::pair<std::string, Entry>>> plan(kThreads);
    std::mt19937 rng(42);
    for (auto& ops : plan) {
        for (int i = 0; i < kOps; ++i) {
            ops.push_back({"k" + std::to_string(rng() % kKeys), E(1 + rng() % 100000, std::to_string(rng()), rng() % 5 == 0)});
            if (ops.back().second.tombstone) ops.back().second.value.clear();
        }
    }
    KVStore expected, concurrent;
    for (const auto& ops : plan)
        for (const auto& [k, e] : ops) expected.apply(k, e);

    std::vector<std::thread> threads;
    for (int t = 0; t < kThreads; ++t) {
        threads.emplace_back([&, t] {
            for (const auto& [k, e] : plan[t]) concurrent.apply(k, e);
            // readers interleave with writers
            for (int i = 0; i < 200; ++i) concurrent.get("k" + std::to_string(i % kKeys));
        });
    }
    for (auto& th : threads) th.join();
    for (int i = 0; i < kKeys; ++i) {
        const std::string k = "k" + std::to_string(i);
        CHECK(expected.get_entry(k) == concurrent.get_entry(k));
    }
}
