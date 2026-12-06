#include <atomic>
#include <chrono>
#include <set>
#include <stdexcept>
#include <thread>

#include "limits.h"
#include "protocol.h"
#include "support.h"
#include "test_framework.h"

using namespace support;

namespace {

std::string key(int i) { return "key" + std::to_string(i); }

ClusterConfig no_auto_repair() {
    ClusterConfig cfg;
    cfg.router.auto_repair = false;
    return cfg;
}

std::string value_of(const std::string& response) {
    auto parts = protocol::split(response);
    return parts && parts->size() == 2 && (*parts)[0] == "VALUE" ? (*parts)[1] : "<not-a-value:" + response + ">";
}

bool all_nodes_equal(TestCluster& c, const std::vector<size_t>& nodes) {
    const auto first = scan(c.node_port(nodes[0]));
    for (size_t i : nodes) {
        if (scan(c.node_port(i)) != first) return false;
    }
    return true;
}

}  // namespace

// ------------------------------------------------------------------ configuration

TEST(router_validates_its_configuration) {
    TestCluster c;
    RouterOptions bad;
    bad.rf = 2;
    bad.w = 3;  // can never be satisfied
    bool threw = false;
    try {
        RouterServer r("127.0.0.1", 0, c.infos(), bad);
    } catch (const std::invalid_argument&) {
        threw = true;
    }
    CHECK(threw);

    threw = false;
    try {
        RouterServer r("127.0.0.1", 0, {}, RouterOptions{});
    } catch (const std::invalid_argument&) {
        threw = true;
    }
    CHECK(threw);

    RouterOptions big;
    big.rf = 9;  // more than the number of nodes: capped, majority quorums derived from the cap
    RouterServer capped("127.0.0.1", 0, c.infos(), big);
    CHECK_EQ(capped.rf(), size_t{3});
    CHECK_EQ(capped.write_quorum(), size_t{2});
    CHECK_EQ(capped.read_quorum(), size_t{2});
}

// ------------------------------------------------------------------ basic operations

TEST(cluster_basic_set_get_exists_delete_through_the_router) {
    TestCluster c;
    CHECK_EQ(c.cmd("PING"), std::string("PONG"));
    CHECK_EQ(c.cmd("GET|k"), std::string("NOT_FOUND"));
    CHECK_EQ(c.cmd("EXISTS|k"), std::string("NO"));
    CHECK_EQ(c.cmd("SET|k|v1"), std::string("OK"));
    CHECK_EQ(c.cmd("GET|k"), std::string("VALUE|v1"));
    CHECK_EQ(c.cmd("EXISTS|k"), std::string("YES"));
    CHECK_EQ(c.cmd("SET|k|v2"), std::string("OK"));
    CHECK_EQ(c.cmd("GET|k"), std::string("VALUE|v2"));
    CHECK_EQ(c.cmd("DELETE|k"), std::string("OK"));
    CHECK_EQ(c.cmd("GET|k"), std::string("NOT_FOUND"));
    CHECK_EQ(c.cmd("EXISTS|k"), std::string("NO"));
    CHECK_EQ(c.cmd("DELETE|k"), std::string("OK"));       // idempotent
    CHECK_EQ(c.cmd("DELETE|never-existed"), std::string("OK"));
    CHECK_EQ(c.cmd("SET|k|back"), std::string("OK"));
    CHECK_EQ(c.cmd("GET|k"), std::string("VALUE|back"));
    CHECK_EQ(c.cmd("SET|e|"), std::string("OK"));
    CHECK_EQ(c.cmd("GET|e"), std::string("VALUE|"));
}

TEST(cluster_values_with_special_bytes_roundtrip_exactly) {
    TestCluster c;
    Conn conn(c.router_port());
    const std::vector<std::string> values = {"a|b", "back\\slash", "line1\nline2", "cr\r", std::string("nul\0x", 5), "\xff\x00\x01", ""};
    int i = 0;
    for (const auto& v : values) {
        const std::string k = "sp|" + std::to_string(i++);
        CHECK_EQ(conn.call(protocol::make_set(k, v)), std::string("OK"));
        CHECK_EQ(value_of(conn.call(protocol::make_get(k))), v);
    }
    const std::string big(limits::kMaxValueBytes, 'z');  // largest allowed value
    CHECK_EQ(conn.call(protocol::make_set("big", big), 10000), std::string("OK"));
    CHECK_EQ(value_of(conn.call(protocol::make_get("big"), 10000)), big);
}

TEST(router_rejects_malformed_requests) {
    TestCluster c;
    const std::pair<std::string, std::string> cases[] = {
        {"", "ERR|bad_command"},
        {"NOPE", "ERR|unknown_command"},
        {"SET|k", "ERR|usage"},
        {"SET|k|v|x", "ERR|usage"},
        {"GET", "ERR|usage"},
        {"DELETE|a|b", "ERR|usage"},
        {"EXISTS", "ERR|usage"},
        {"SET||v", "ERR|empty_key"},
        {"GET|", "ERR|empty_key"},
        {"SET|" + std::string(limits::kMaxKeyBytes + 1, 'k') + "|v", "ERR|too_large"},
        {"SET|k|" + std::string(limits::kMaxValueBytes + 1, 'v'), "ERR|too_large"},
        {"SET|k|bad\\x", "ERR|bad_escape"},
        {"GET|k\\", "ERR|bad_escape"},
    };
    Conn conn(c.router_port());
    for (const auto& [request, expected] : cases) CHECK_EQ(conn.call(request), expected);
    CHECK_EQ(conn.call("PING"), std::string("PONG"));
    const std::string status = conn.call("STATUS");
    CHECK(status.rfind("STATUS|rf=3|w=2|r=2|", 0) == 0);
}

// ------------------------------------------------------------------ replication

TEST(cluster_replicates_each_key_to_exactly_rf_nodes_chosen_by_the_ring) {
    ClusterConfig cfg;
    cfg.router.rf = 2;
    TestCluster c(cfg);
    HashRing ring(cfg.router.vnodes);
    for (const auto& n : c.infos()) ring.add_node(n);

    for (int i = 0; i < 100; ++i) {
        const std::string k = key(i);
        REQUIRE(c.cmd(protocol::make_set(k, "v" + std::to_string(i))) == "OK");
        std::set<std::string> expected;
        for (const auto& n : ring.replicas(k, 2)) expected.insert(n.id);
        REQUIRE(expected.size() == 2);

        std::vector<Entry> held;
        for (size_t n = 0; n < 3; ++n) {
            const auto e = getv(c.node_port(n), k);
            const bool should_hold = expected.count(c.infos()[n].id) == 1;
            CHECK_EQ(e.has_value(), should_hold);
            if (e) held.push_back(*e);
        }
        REQUIRE(held.size() == 2);
        CHECK(held[0] == held[1]);  // identical version and value on both replicas
    }
}

TEST(cluster_with_rf1_spreads_keys_across_nodes) {
    ClusterConfig cfg;
    cfg.router.rf = 1;
    TestCluster c(cfg);
    for (int i = 0; i < 300; ++i) REQUIRE(c.cmd(protocol::make_set(key(i), "v")) == "OK");
    size_t total = 0;
    for (size_t n = 0; n < 3; ++n) {
        const auto held = scan(c.node_port(n)).size();
        CHECK(held > 50);  // none is starved
        total += held;
    }
    CHECK_EQ(total, size_t{300});  // each key lives on exactly one node
}

TEST(cluster_all_replicas_hold_the_same_entry_after_writes) {
    TestCluster c;
    for (int i = 0; i < 50; ++i) c.cmd(protocol::make_set(key(i), "v1"));
    for (int i = 0; i < 50; i += 2) c.cmd(protocol::make_set(key(i), "v2"));
    for (int i = 0; i < 50; i += 5) c.cmd(protocol::make_delete(key(i)));
    CHECK(all_nodes_equal(c, {0, 1, 2}));
}

// ------------------------------------------------------------------ failures and recovery

TEST(cluster_detects_a_dead_node_and_keeps_serving_with_a_quorum) {
    TestCluster c;
    for (int i = 0; i < 20; ++i) REQUIRE(c.cmd(protocol::make_set(key(i), "before")) == "OK");
    c.stop_node(0);
    REQUIRE(c.wait_router_sees(0, false));
    CHECK(c.cmd("STATUS").find("=down") != std::string::npos);

    for (int i = 0; i < 20; ++i) {
        CHECK_EQ(c.cmd(protocol::make_set(key(i), "during")), std::string("OK"));  // 2 of 3 acknowledge
        CHECK_EQ(c.cmd(protocol::make_get(key(i))), std::string("VALUE|during"));
    }
}

TEST(cluster_node_rejoin_is_repaired_automatically) {
    TestCluster c;
    for (int i = 0; i < 30; ++i) REQUIRE(c.cmd(protocol::make_set(key(i), "v1")) == "OK");
    c.stop_node(1);
    REQUIRE(c.wait_router_sees(1, false));
    for (int i = 0; i < 30; ++i) REQUIRE(c.cmd(protocol::make_set(key(i), "v2")) == "OK");
    for (int i = 0; i < 30; i += 3) REQUIRE(c.cmd(protocol::make_delete(key(i))) == "OK");
    for (int i = 30; i < 40; ++i) REQUIRE(c.cmd(protocol::make_set(key(i), "new")) == "OK");

    c.start_node(1);
    REQUIRE(c.wait_router_sees(1, true));
    // No manual step: the router notices the node came back and brings it in sync.
    CHECK(wait_until([&] { return all_nodes_equal(c, {0, 1, 2}); }, 10000));
    for (int i = 0; i < 30; ++i) {
        const std::string expected = i % 3 == 0 ? "NOT_FOUND" : "VALUE|v2";
        CHECK_EQ(c.cmd(protocol::make_get(key(i))), expected);
    }
    CHECK_EQ(scan(c.node_port(1)).size(), size_t{40});
}

TEST(cluster_deleted_keys_do_not_come_back_when_a_stale_node_rejoins) {
    // The v1 bug: DELETE skipped the node that was down, which then still held the value and
    // resurrected it on the first read after it came back.
    TestCluster c(no_auto_repair());  // prove the guarantee holds even before any repair runs
    REQUIRE(c.cmd("SET|victim|secret") == "OK");
    REQUIRE(getv(c.node_port(2), "victim").has_value());

    c.stop_node(2);
    REQUIRE(c.wait_router_sees(2, false));
    REQUIRE(c.cmd("DELETE|victim") == "OK");

    c.start_node(2);
    REQUIRE(c.wait_router_sees(2, true));
    CHECK(!getv(c.node_port(2), "victim")->tombstone);  // the rejoined node still has the stale live value
    CHECK_EQ(c.cmd("GET|victim"), std::string("NOT_FOUND"));  // ...but the quorum read sees the newer tombstone
    CHECK_EQ(c.cmd("EXISTS|victim"), std::string("NO"));
    CHECK(getv(c.node_port(2), "victim")->tombstone);  // and read repair fixed that node on the spot
}

TEST(cluster_read_repair_fixes_a_stale_replica) {
    TestCluster c(no_auto_repair());
    REQUIRE(c.cmd("SET|k|old") == "OK");
    c.stop_node(0);
    REQUIRE(c.wait_router_sees(0, false));
    REQUIRE(c.cmd("SET|k|new") == "OK");
    c.start_node(0);
    REQUIRE(c.wait_router_sees(0, true));

    CHECK_EQ(getv(c.node_port(0), "k")->value, std::string("old"));  // stale
    CHECK_EQ(c.cmd("GET|k"), std::string("VALUE|new"));              // never returns the stale value
    CHECK_EQ(getv(c.node_port(0), "k")->value, std::string("new"));  // repaired by the read
}

TEST(cluster_read_repair_resolves_arbitrary_divergence_deterministically) {
    TestCluster c(no_auto_repair());
    put(c.node_port(0), "a", "old", 10);
    put(c.node_port(1), "a", "newest", 20);  // node 2 has nothing
    CHECK_EQ(c.cmd("GET|a"), std::string("VALUE|newest"));
    for (size_t n = 0; n < 3; ++n) CHECK_EQ(getv(c.node_port(n), "a")->value, std::string("newest"));

    put(c.node_port(0), "tie", "aaa", 30);  // same version, different values on different nodes
    put(c.node_port(1), "tie", "zzz", 30);
    CHECK_EQ(c.cmd("GET|tie"), std::string("VALUE|zzz"));  // larger value wins, on every replica
    for (size_t n = 0; n < 3; ++n) CHECK_EQ(getv(c.node_port(n), "tie")->value, std::string("zzz"));

    put(c.node_port(0), "dt", "x", 40);  // a write and a delete with the same version: delete wins
    tomb(c.node_port(1), "dt", 40);
    CHECK_EQ(c.cmd("GET|dt"), std::string("NOT_FOUND"));
    for (size_t n = 0; n < 3; ++n) CHECK(getv(c.node_port(n), "dt")->tombstone);
}

TEST(cluster_repair_command_converges_all_replicas) {
    TestCluster c(no_auto_repair());
    c.stop_node(2);
    REQUIRE(c.wait_router_sees(2, false));
    for (int i = 0; i < 40; ++i) REQUIRE(c.cmd(protocol::make_set(key(i), "v")) == "OK");
    for (int i = 0; i < 10; ++i) REQUIRE(c.cmd(protocol::make_delete(key(i))) == "OK");
    c.start_node(2);
    REQUIRE(c.wait_router_sees(2, true));
    CHECK(!all_nodes_equal(c, {0, 1, 2}));  // diverged, as expected without repair

    const std::string result = c.cmd("REPAIR");
    CHECK(result.rfind("OK|", 0) == 0);
    CHECK(result.find("pushed=0") == std::string::npos);  // it actually had work to do
    CHECK(all_nodes_equal(c, {0, 1, 2}));
    CHECK_EQ(c.cmd("REPAIR").find("pushed=0") != std::string::npos, true);  // second pass: nothing left
}

// ------------------------------------------------------------------ quorum semantics

TEST(cluster_without_a_quorum_it_errors_instead_of_lying) {
    TestCluster c;
    REQUIRE(c.cmd("SET|exists|yes") == "OK");
    c.stop_node(1);
    c.stop_node(2);
    REQUIRE(c.wait_router_sees(1, false));
    REQUIRE(c.wait_router_sees(2, false));

    // v1 answered NOT_FOUND / NO here. The honest answer is "I can't tell".
    CHECK_EQ(c.cmd("GET|exists"), std::string("ERR|unavailable"));
    CHECK_EQ(c.cmd("EXISTS|exists"), std::string("ERR|unavailable"));
    CHECK_EQ(c.cmd("SET|new|v"), std::string("ERR|unavailable"));
    CHECK_EQ(c.cmd("DELETE|exists"), std::string("ERR|unavailable"));
    CHECK(!getv(c.node_port(0), "new").has_value());  // refused up front: nothing was partially written

    c.start_node(1);  // quorum restored (2 of 3)
    REQUIRE(c.wait_router_sees(1, true));
    CHECK_EQ(c.cmd("SET|new|v"), std::string("OK"));
    CHECK_EQ(c.cmd("GET|exists"), std::string("VALUE|yes"));
}

TEST(cluster_with_weaker_quorums_stays_available_with_one_node) {
    ClusterConfig cfg;
    cfg.router.w = 1;
    cfg.router.r = 1;
    TestCluster c(cfg);
    c.stop_node(1);
    c.stop_node(2);
    REQUIRE(c.wait_router_sees(1, false));
    REQUIRE(c.wait_router_sees(2, false));
    CHECK_EQ(c.cmd("SET|k|v"), std::string("OK"));
    CHECK_EQ(c.cmd("GET|k"), std::string("VALUE|v"));
}

TEST(cluster_persists_across_a_full_node_restart) {
    TestCluster c;
    for (int i = 0; i < 25; ++i) REQUIRE(c.cmd(protocol::make_set(key(i), "v" + std::to_string(i))) == "OK");
    c.cmd("DELETE|key3");
    for (size_t n = 0; n < 3; ++n) c.stop_node(n);
    for (size_t n = 0; n < 3; ++n) c.start_node(n);
    for (size_t n = 0; n < 3; ++n) REQUIRE(c.wait_router_sees(n, true));
    for (int i = 0; i < 25; ++i) {
        const std::string expected = i == 3 ? "NOT_FOUND" : "VALUE|v" + std::to_string(i);
        CHECK_EQ(c.cmd(protocol::make_get(key(i))), expected);
    }
}

// ------------------------------------------------------------------ concurrency & networking

TEST(cluster_handles_concurrent_clients) {
    TestCluster c;
    constexpr int kClients = 8, kOps = 100;
    std::vector<std::thread> threads;
    for (int t = 0; t < kClients; ++t) {
        threads.emplace_back([&, t] {
            Conn conn(c.router_port());
            CHECK(conn.ok());
            for (int i = 0; i < kOps; ++i) {
                const std::string k = "c" + std::to_string(t) + "-" + std::to_string(i);
                CHECK_EQ(conn.call(protocol::make_set(k, "v" + k)), std::string("OK"));
                CHECK_EQ(value_of(conn.call(protocol::make_get(k))), "v" + k);
            }
        });
    }
    for (auto& th : threads) th.join();
    for (int t = 0; t < kClients; ++t) {
        for (int i = 0; i < kOps; i += 17) {
            const std::string k = "c" + std::to_string(t) + "-" + std::to_string(i);
            CHECK_EQ(value_of(c.cmd(protocol::make_get(k))), "v" + k);
        }
    }
}

TEST(cluster_concurrent_writers_to_one_key_leave_every_replica_identical) {
    TestCluster c;
    std::vector<std::thread> threads;
    for (int t = 0; t < 4; ++t) {
        threads.emplace_back([&, t] {
            Conn conn(c.router_port());
            for (int i = 0; i < 60; ++i) {
                CHECK_EQ(conn.call(protocol::make_set("hot", "w" + std::to_string(t) + "-" + std::to_string(i))),
                         std::string("OK"));
            }
        });
    }
    for (auto& th : threads) th.join();
    const auto e0 = getv(c.node_port(0), "hot");
    REQUIRE(e0.has_value());
    CHECK(*e0 == *getv(c.node_port(1), "hot"));
    CHECK(*e0 == *getv(c.node_port(2), "hot"));
    CHECK_EQ(value_of(c.cmd("GET|hot")), e0->value);
}

TEST(router_reuses_connections_instead_of_opening_one_per_hop) {
    // v1: a fresh TCP connection per forwarded request, plus one more per health ping.
    TestCluster c;
    Conn client(c.router_port());
    for (int i = 0; i < 20; ++i) client.call(protocol::make_set(key(i), "warm"));  // fill the pools
    uint64_t before = 0;
    for (size_t n = 0; n < 3; ++n) before += c.node(n).accepted_connections();

    for (int i = 0; i < 300; ++i) {
        REQUIRE(client.call(protocol::make_set(key(i), "v")) == "OK");
        REQUIRE(client.call(protocol::make_get(key(i))).rfind("VALUE|", 0) == 0);
    }
    uint64_t after = 0;
    for (size_t n = 0; n < 3; ++n) after += c.node(n).accepted_connections();
    CHECK(after - before <= 15);  // 600 client requests -> ~1800 node requests over a handful of connections
}

TEST(router_transparently_retries_on_connections_made_stale_by_a_node_restart) {
    TestCluster c;
    for (int i = 0; i < 10; ++i) REQUIRE(c.cmd(protocol::make_set(key(i), "v")) == "OK");  // pools are warm
    c.stop_node(0);
    c.start_node(0);  // every pooled connection to node 0 is now dead
    Conn client(c.router_port());
    for (int i = 0; i < 40; ++i) {
        CHECK_EQ(client.call(protocol::make_set(key(i), "after")), std::string("OK"));
        CHECK_EQ(client.call(protocol::make_get(key(i))), std::string("VALUE|after"));
    }
}

TEST(router_survives_clients_that_disconnect_mid_conversation) {
    TestCluster c;
    for (int round = 0; round < 30; ++round) {
        Conn conn(c.router_port());
        std::string batch;
        for (int i = 0; i < 300; ++i) batch += "GET|k\n";
        conn.send_raw(batch);  // closes without reading: v1's router died here (SIGPIPE)
    }
    CHECK_EQ(c.cmd("PING"), std::string("PONG"));
    CHECK_EQ(c.cmd("SET|still|alive"), std::string("OK"));
}

TEST(router_stops_promptly_with_open_client_connections) {
    TestCluster c;
    std::vector<std::unique_ptr<Conn>> clients;
    for (int i = 0; i < 4; ++i) {
        clients.push_back(std::make_unique<Conn>(c.router_port()));
        CHECK_EQ(clients.back()->call("PING"), std::string("PONG"));
    }
    const auto start = std::chrono::steady_clock::now();
    c.stop_router();
    CHECK(std::chrono::steady_clock::now() - start < std::chrono::seconds(3));
    c.start_router();  // and it can come back on the same port
    CHECK_EQ(c.cmd("PING"), std::string("PONG"));
}
