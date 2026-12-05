#include <algorithm>
#include <map>
#include <set>

#include "hash_ring.h"
#include "test_framework.h"

namespace {

HashRing make_ring(int nodes, size_t vnodes = 128) {
    HashRing ring(vnodes);
    for (int i = 0; i < nodes; ++i) ring.add_node({"n" + std::to_string(i), "h", i});
    return ring;
}

std::string key(int i) { return "key" + std::to_string(i); }

}  // namespace

TEST(ring_hash_is_stable_across_builds) {
    // Pinned values: if these change, key placement changes and existing clusters would
    // disagree with new routers. (std::hash would NOT give this guarantee.)
    CHECK_EQ(HashRing::hash(""), 14087677454934409008ULL);
    CHECK_EQ(HashRing::hash("hello"), 17575560079636620544ULL);
    CHECK_EQ(HashRing::hash("node-1#0"), 6260937466038451447ULL);
    CHECK_EQ(HashRing::hash("user:1"), 12811569239937780479ULL);
}

TEST(ring_empty_ring_has_no_owner) {
    HashRing ring;
    CHECK(ring.empty());
    CHECK(ring.primary("k") == nullptr);
    CHECK(ring.replicas("k", 3).empty());
}

TEST(ring_distributes_keys_evenly) {
    auto ring = make_ring(3);
    std::map<std::string, int> count;
    constexpr int kKeys = 30000;
    for (int i = 0; i < kKeys; ++i) ++count[ring.primary(key(i))->id];
    REQUIRE(count.size() == 3);
    for (const auto& [id, n] : count) {
        const double share = static_cast<double>(n) / kKeys;
        CHECK(share > 0.27 && share < 0.40);  // ideal is 0.333
    }
}

TEST(ring_adding_a_node_moves_only_about_a_quarter_of_keys_and_only_to_the_new_node) {
    auto before = make_ring(3);
    auto after = make_ring(4);
    int moved = 0;
    constexpr int kKeys = 30000;
    for (int i = 0; i < kKeys; ++i) {
        const auto& a = before.primary(key(i))->id;
        const auto& b = after.primary(key(i))->id;
        if (a != b) {
            ++moved;
            CHECK_EQ(b, std::string("n3"));  // consistent hashing: keys only move TO the new node
        }
    }
    const double fraction = static_cast<double>(moved) / kKeys;
    CHECK(fraction > 0.15 && fraction < 0.35);  // ideal 1/4
}

TEST(ring_removing_a_node_only_remaps_that_nodes_keys) {
    auto ring = make_ring(4);
    std::map<int, std::string> owner;
    for (int i = 0; i < 5000; ++i) owner[i] = ring.primary(key(i))->id;
    ring.remove_node("n1");
    for (int i = 0; i < 5000; ++i) {
        const auto& now = ring.primary(key(i))->id;
        CHECK(now != "n1");
        if (owner[i] != "n1") CHECK_EQ(now, owner[i]);
    }
}

TEST(ring_replicas_are_distinct_ordered_and_capped) {
    auto ring = make_ring(3);
    for (int i = 0; i < 500; ++i) {
        const auto two = ring.replicas(key(i), 2);
        REQUIRE(two.size() == 2);
        CHECK(two[0].id != two[1].id);
        CHECK_EQ(two[0].id, ring.primary(key(i))->id);  // first replica is the primary

        const auto many = ring.replicas(key(i), 10);  // more than nodes: capped, still distinct
        CHECK_EQ(many.size(), size_t{3});
        std::set<std::string> ids;
        for (const auto& n : many) ids.insert(n.id);
        CHECK_EQ(ids.size(), size_t{3});

        CHECK(ring.replicas(key(i), 0).empty());
        const auto again = ring.replicas(key(i), 2);
        CHECK_EQ(again[0].id, two[0].id);
        CHECK_EQ(again[1].id, two[1].id);
    }
}

TEST(ring_replica_indices_match_replicas) {
    auto ring = make_ring(5);
    for (int i = 0; i < 200; ++i) {
        const auto idx = ring.replica_indices(key(i), 3);
        const auto nodes = ring.replicas(key(i), 3);
        REQUIRE(idx.size() == nodes.size());
        for (size_t j = 0; j < idx.size(); ++j) CHECK_EQ(ring.nodes()[idx[j]].id, nodes[j].id);
    }
}

TEST(ring_duplicate_add_is_ignored_and_single_vnode_works) {
    HashRing ring(1);
    ring.add_node({"a", "h", 1});
    ring.add_node({"a", "h", 1});
    ring.add_node({"b", "h", 2});
    CHECK_EQ(ring.nodes().size(), size_t{2});
    for (int i = 0; i < 100; ++i) CHECK(ring.primary(key(i)) != nullptr);
    HashRing zero(0);  // clamped to at least one virtual node
    zero.add_node({"a", "h", 1});
    CHECK(zero.primary("k") != nullptr);
}

TEST(ring_more_virtual_nodes_means_better_balance) {
    const auto spread = [](size_t vnodes) {
        auto ring = make_ring(4, vnodes);
        std::map<std::string, int> count;
        for (int i = 0; i < 20000; ++i) ++count[ring.primary(key(i))->id];
        int lo = 1 << 30, hi = 0;
        for (const auto& [id, n] : count) {
            lo = std::min(lo, n);
            hi = std::max(hi, n);
        }
        return hi - lo;
    };
    CHECK(spread(256) < spread(2));
}
