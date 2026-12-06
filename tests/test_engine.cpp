#include <atomic>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <stdexcept>
#include <thread>

#include "engine.h"
#include "limits.h"
#include "support.h"
#include "test_framework.h"

namespace fs = std::filesystem;
using support::TempDir;

namespace {

EngineOptions options(const std::string& dir, bool fast_sync = true) {
    EngineOptions o;
    o.dir = dir;
    o.wal.log = [](const std::string&) {};
    if (fast_sync) o.wal.sync_override = [] { return true; };  // exercise group commit without real fsyncs
    return o;
}

}  // namespace

TEST(engine_put_get_remove_basics) {
    TempDir dir;
    Engine e(options(dir.path()));
    e.open();
    CHECK(!e.get("k").has_value());
    uint64_t v1 = 0, v2 = 0, v3 = 0;
    CHECK(e.put("k", "one", 0, &v1) == Engine::Status::Applied);
    CHECK_EQ(e.get("k").value_or("?"), std::string("one"));
    CHECK(e.put("k", "two", 0, &v2) == Engine::Status::Applied);
    CHECK(v2 > v1);
    CHECK_EQ(e.get("k").value_or("?"), std::string("two"));
    CHECK(e.remove("k", 0, &v3) == Engine::Status::Applied);
    CHECK(v3 > v2);
    CHECK(!e.get("k").has_value());
    CHECK(e.get_entry("k")->tombstone);
}

TEST(engine_ignores_older_versions_without_logging_them) {
    TempDir dir;
    Engine e(options(dir.path()));
    e.open();
    CHECK(e.put("k", "new", 100) == Engine::Status::Applied);
    const auto bytes = e.stats().wal_bytes;
    CHECK(e.put("k", "stale", 50) == Engine::Status::Ignored);
    CHECK(e.put("k", "new", 100) == Engine::Status::Ignored);  // idempotent retry
    CHECK(e.remove("k", 60) == Engine::Status::Ignored);       // a stale delete cannot kill a newer write
    CHECK_EQ(e.stats().wal_bytes, bytes);                      // nothing was appended
    CHECK_EQ(e.get("k").value_or("?"), std::string("new"));
}

TEST(engine_validates_sizes) {
    TempDir dir;
    Engine e(options(dir.path()));
    e.open();
    CHECK(e.put("", "v") == Engine::Status::Invalid);
    CHECK(e.put(std::string(limits::kMaxKeyBytes + 1, 'k'), "v") == Engine::Status::Invalid);
    CHECK(e.put("k", std::string(limits::kMaxValueBytes + 1, 'v')) == Engine::Status::Invalid);
    CHECK(e.remove("") == Engine::Status::Invalid);
    CHECK(e.put(std::string(limits::kMaxKeyBytes, 'k'), std::string(limits::kMaxValueBytes, 'v')) == Engine::Status::Applied);
}

TEST(engine_state_survives_restart_including_deletes) {
    TempDir dir;
    uint64_t delete_version = 0;
    {
        Engine e(options(dir.path(), /*fast_sync=*/false));  // real fsync path
        e.open();
        e.put("keep", "v");
        e.put("gone", "v");
        e.remove("gone", 0, &delete_version);
    }
    Engine e(options(dir.path(), false));
    const auto& report = e.open();
    CHECK_EQ(report.wal_records, size_t{3});
    CHECK_EQ(e.get("keep").value_or("?"), std::string("v"));
    CHECK(!e.get("gone").has_value());
    // The tombstone survived, so an old replicated write cannot resurrect the key.
    CHECK(e.put("gone", "zombie", delete_version - 1) == Engine::Status::Ignored);
    CHECK(!e.get("gone").has_value());
    // And the clock restarted past everything recovered.
    uint64_t next = 0;
    e.put("fresh", "v", 0, &next);
    CHECK(next > delete_version);
}

TEST(engine_log_order_and_memory_order_cannot_diverge) {
    // v1 appended to the WAL and updated memory under different locks, so racing writers to
    // one key could leave the log and memory disagreeing after a restart.
    for (int round = 0; round < 6; ++round) {
        TempDir dir;
        const std::string key = "hot";
        std::optional<Entry> live;
        {
            Engine e(options(dir.path()));
            e.open();
            std::vector<std::thread> threads;
            for (int t = 0; t < 8; ++t) {
                threads.emplace_back([&, t] {
                    for (int i = 0; i < 150; ++i) {
                        const auto s = e.put(key, "t" + std::to_string(t) + "-" + std::to_string(i));
                        // Ignored is legitimate: a racing writer with a newer version got in first.
                        CHECK(s == Engine::Status::Applied || s == Engine::Status::Ignored);
                    }
                });
            }
            for (auto& th : threads) th.join();
            live = e.get_entry(key);
        }
        Engine again(options(dir.path()));
        again.open();
        REQUIRE(live.has_value());
        CHECK(again.get_entry(key) == live);
    }
}

TEST(engine_concurrent_writers_on_many_keys_keep_the_newest_version) {
    TempDir dir;
    std::mutex m;
    std::map<std::string, std::pair<uint64_t, std::string>> newest;  // key -> (version, value)
    {
        Engine e(options(dir.path()));
        e.open();
        std::vector<std::thread> threads;
        for (int t = 0; t < 6; ++t) {
            threads.emplace_back([&, t] {
                for (int i = 0; i < 300; ++i) {
                    const std::string key = "k" + std::to_string((t * 31 + i) % 25);
                    const std::string value = std::to_string(t) + ":" + std::to_string(i);
                    uint64_t version = 0;
                    const auto status = e.put(key, value, 0, &version);
                    CHECK(status == Engine::Status::Applied || status == Engine::Status::Ignored);
                    std::lock_guard<std::mutex> lock(m);  // the final value is the max assigned version either way
                    if (newest[key].first < version) newest[key] = {version, value};
                }
            });
        }
        for (auto& th : threads) th.join();
        for (const auto& [k, vv] : newest) CHECK_EQ(e.get(k).value_or("?"), vv.second);
    }
    Engine again(options(dir.path()));
    again.open();
    for (const auto& [k, vv] : newest) CHECK_EQ(again.get(k).value_or("?"), vv.second);
}

TEST(engine_checkpoint_compacts_log_and_preserves_state) {
    TempDir dir;
    {
        Engine e(options(dir.path()));
        e.open();
        for (int i = 0; i < 50; ++i) e.put("k" + std::to_string(i), "v" + std::to_string(i));
        e.remove("k7");
        REQUIRE(e.checkpoint());
        CHECK_EQ(e.stats().checkpoints, uint64_t{1});
        CHECK(!fs::exists(Wal::segment_path(dir.path(), 1)));
        CHECK(fs::exists(Wal::snapshot_path(dir.path(), 2)));
        e.put("after", "checkpoint");
    }
    Engine e(options(dir.path()));
    const auto& report = e.open();
    CHECK_EQ(report.snapshot_seq, uint64_t{2});
    CHECK_EQ(e.get("k3").value_or("?"), std::string("v3"));
    CHECK(!e.get("k7").has_value());
    CHECK_EQ(e.get("after").value_or("?"), std::string("checkpoint"));
}

TEST(engine_checkpoint_purges_expired_tombstones_only) {
    TempDir dir;
    auto o = options(dir.path());
    o.tombstone_grace = std::chrono::milliseconds(0);
    Engine e(o);
    e.open();
    e.put("a", "v");
    e.remove("a");
    CHECK_EQ(e.stats().tombstones, size_t{1});
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
    REQUIRE(e.checkpoint());
    CHECK_EQ(e.stats().tombstones, size_t{0});
    CHECK(!e.get("a").has_value());

    TempDir dir2;
    auto keep = options(dir2.path());  // default 24h grace
    Engine e2(keep);
    e2.open();
    e2.put("a", "v");
    e2.remove("a");
    REQUIRE(e2.checkpoint());
    CHECK_EQ(e2.stats().tombstones, size_t{1});  // recent tombstones are kept
}

TEST(engine_checkpoint_racing_with_writers_never_loses_acknowledged_writes) {
    // The dangerous window: a write appended to segment N but not yet applied when the
    // snapshot is taken. The write gate must make that impossible.
    TempDir dir;
    std::mutex m;
    std::map<std::string, std::string> acked;
    {
        Engine e(options(dir.path()));
        e.open();
        std::atomic<bool> stop{false};
        std::vector<std::thread> writers;
        for (int t = 0; t < 4; ++t) {
            writers.emplace_back([&, t] {
                // Bounded: unbounded writers make every snapshot larger than the last (quadratic work),
                // which on a slow or single-core machine never lets the checkpoint loop finish.
                for (int i = 0; i < 1500 && !stop.load(); ++i) {
                    const std::string key = "w" + std::to_string(t) + "-" + std::to_string(i);
                    const std::string value = "v" + std::to_string(i);
                    if (e.put(key, value) == Engine::Status::Applied) {
                        std::lock_guard<std::mutex> lock(m);
                        acked[key] = value;
                    }
                    std::this_thread::yield();
                }
            });
        }
        for (int i = 0; i < 25; ++i) {
            CHECK(e.checkpoint());
            std::this_thread::sleep_for(std::chrono::milliseconds(3));
        }
        stop = true;
        for (auto& w : writers) w.join();
        CHECK(e.stats().checkpoints >= 25);
    }
    CHECK(acked.size() > 100);
    Engine e(options(dir.path()));
    e.open();
    size_t missing = 0;
    for (const auto& [k, v] : acked) {
        if (e.get(k).value_or("<missing>") != v) ++missing;
    }
    CHECK_EQ(missing, size_t{0});
}

TEST(engine_checkpoints_automatically_when_the_log_grows) {
    TempDir dir;
    auto o = options(dir.path());
    o.wal.checkpoint_bytes = 4096;
    Engine e(o);
    e.open();
    for (int i = 0; i < 300; ++i) e.put("key" + std::to_string(i), std::string(40, 'x'));
    CHECK(support::wait_until([&] { return e.stats().checkpoints >= 1; }, 5000));
    CHECK_EQ(e.stats().live_keys, size_t{300});
}

TEST(engine_does_not_acknowledge_or_expose_a_write_whose_fsync_failed) {
    TempDir dir;
    auto o = options(dir.path());
    o.wal.sync_override = [] { return false; };
    Engine e(o);
    e.open();
    CHECK(e.put("k", "v") == Engine::Status::IoError);
    CHECK(!e.get("k").has_value());  // visibility follows durability
    CHECK(!e.stats().wal_healthy);
    CHECK(e.put("k2", "v") == Engine::Status::IoError);  // stays failed
    CHECK(!e.checkpoint());
}

TEST(engine_opening_a_corrupt_directory_throws) {
    TempDir dir;
    {
        std::ofstream out(Wal::segment_path(dir.path(), 1), std::ios::binary);
        out << "this is not a wal file at all";
    }
    Engine e(options(dir.path()));
    bool threw = false;
    try {
        e.open();
    } catch (const std::runtime_error&) {
        threw = true;
    }
    CHECK(threw);
}
