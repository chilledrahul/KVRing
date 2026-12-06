#include <atomic>
#include <filesystem>
#include <fstream>
#include <map>
#include <stdexcept>
#include <thread>

#include "support.h"
#include "test_framework.h"
#include "wal.h"

namespace fs = std::filesystem;
using support::TempDir;

namespace {

struct Recovered {
    std::map<std::string, Entry> state;
    RecoveryReport report;
};

WalOptions quiet() {
    WalOptions o;
    o.log = [](const std::string&) {};
    return o;
}

Entry E(uint64_t version, const std::string& value, bool tombstone = false) {
    Entry e;
    e.version = version;
    e.value = value;
    e.tombstone = tombstone;
    return e;
}

Recovered recover(const std::string& dir, WalOptions options = quiet()) {
    Wal wal(dir, std::move(options));
    Recovered r;
    r.report = wal.recover([&](const std::string& k, const Entry& e) {
        auto it = r.state.find(k);
        if (it == r.state.end() || entry_newer(e, it->second)) r.state[k] = e;
    });
    return r;
}

void append_durable(Wal& wal, const std::string& key, const Entry& e) {
    auto lsn = wal.append(key, e);
    REQUIRE(lsn.has_value());
    REQUIRE(wal.wait_durable(*lsn));
}

std::string slurp(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

void spit(const std::string& path, const std::string& data) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out << data;
}

std::string seg(const std::string& dir, uint64_t n) { return Wal::segment_path(dir, n); }
std::string snap(const std::string& dir, uint64_t n) { return Wal::snapshot_path(dir, n); }

template <typename Fn>
bool throws_runtime_error(Fn&& fn) {
    try {
        fn();
    } catch (const std::runtime_error&) {
        return true;
    }
    return false;
}

// Writes `n` records key0..key{n-1} into a fresh log under `dir` and returns the key list.
void write_records(const std::string& dir, int n) {
    Wal wal(dir, quiet());
    wal.recover([](const std::string&, const Entry&) {});
    for (int i = 0; i < n; ++i) append_durable(wal, "key" + std::to_string(i), E(100 + i, "value" + std::to_string(i)));
}

}  // namespace

TEST(wal_fresh_directory_recovers_empty_and_is_usable) {
    TempDir dir;
    auto r = recover(dir.sub("data"));
    CHECK(r.state.empty());
    CHECK(!r.report.tail_truncated);
    CHECK(fs::exists(seg(dir.sub("data"), 1)));
    CHECK_EQ(fs::file_size(seg(dir.sub("data"), 1)), uint64_t{walfmt::kMagicSize});
}

TEST(wal_roundtrips_puts_tombstones_and_binary_values) {
    TempDir dir;
    {
        Wal wal(dir.path(), quiet());
        wal.recover([](const std::string&, const Entry&) {});
        append_durable(wal, "a", E(1, "one"));
        append_durable(wal, "bin", E(2, std::string("x\0y\xff\n|\\", 7)));
        append_durable(wal, "empty", E(3, ""));
        append_durable(wal, "gone", E(4, "", true));
        append_durable(wal, "a", E(5, "uno"));  // later version of the same key
    }
    auto r = recover(dir.path());
    CHECK_EQ(r.state.size(), size_t{4});
    CHECK_EQ(r.state["a"].value, std::string("uno"));
    CHECK_EQ(r.state["bin"].value, std::string("x\0y\xff\n|\\", 7));
    CHECK(r.state["empty"].value.empty() && !r.state["empty"].tombstone);
    CHECK(r.state["gone"].tombstone);
    CHECK_EQ(r.report.wal_records, size_t{5});
}

TEST(wal_max_size_record_roundtrips) {
    TempDir dir;
    const std::string key(1024, 'k'), value(256 * 1024, 'v');
    {
        Wal wal(dir.path(), quiet());
        wal.recover([](const std::string&, const Entry&) {});
        append_durable(wal, key, E(9, value));
    }
    auto r = recover(dir.path());
    REQUIRE(r.state.count(key) == 1);
    CHECK(r.state[key].value == value);
}

TEST(wal_torn_tail_at_every_cut_point_is_truncated_not_trusted) {
    // v1 accepted a half-written line as a valid (shortened) value. Cut the final record at
    // every possible byte and verify recovery keeps exactly the intact prefix.
    TempDir base;
    write_records(base.path(), 10);
    const std::string original = slurp(seg(base.path(), 1));
    const size_t last_size = walfmt::encode_record("key9", E(109, "value9")).size();

    for (size_t cut = 1; cut <= last_size; ++cut) {
        TempDir dir;
        spit(seg(dir.path(), 1), original.substr(0, original.size() - cut));
        auto r = recover(dir.path());
        CHECK_EQ(r.state.size(), size_t{9});
        CHECK(r.state.count("key9") == 0);
        if (cut == last_size) {
            CHECK(!r.report.tail_truncated);  // cut exactly on a record boundary: nothing damaged
        } else {
            CHECK(r.report.tail_truncated);
            CHECK_EQ(r.report.truncated_bytes, uint64_t{last_size - cut});
        }
        CHECK_EQ(fs::file_size(seg(dir.path(), 1)), original.size() - last_size);  // file repaired in place

        // The repaired log accepts new writes and they survive another recovery.
        {
            Wal wal(dir.path(), quiet());
            wal.recover([](const std::string&, const Entry&) {});
            append_durable(wal, "after", E(500, "x"));
        }
        auto again = recover(dir.path());
        CHECK_EQ(again.state.size(), size_t{10});
        CHECK(!again.report.tail_truncated);
    }
}

TEST(wal_any_single_byte_corruption_in_last_record_is_detected) {
    TempDir base;
    write_records(base.path(), 6);
    const std::string original = slurp(seg(base.path(), 1));
    const size_t last_size = walfmt::encode_record("key5", E(105, "value5")).size();
    for (size_t i = original.size() - last_size; i < original.size(); ++i) {
        TempDir dir;
        std::string damaged = original;
        damaged[i] = static_cast<char>(damaged[i] ^ 0x5A);
        spit(seg(dir.path(), 1), damaged);
        auto r = recover(dir.path());
        CHECK_EQ(r.state.size(), size_t{5});  // the corrupt record is dropped, never half-applied
        CHECK(r.state.count("key5") == 0);
        CHECK(r.report.tail_truncated);
    }
}

TEST(wal_trailing_garbage_is_truncated) {
    TempDir dir;
    write_records(dir.path(), 4);
    const auto size = fs::file_size(seg(dir.path(), 1));
    spit(seg(dir.path(), 1), slurp(seg(dir.path(), 1)) + std::string("\x01\x02garbage-after-crash"));
    auto r = recover(dir.path());
    CHECK_EQ(r.state.size(), size_t{4});
    CHECK(r.report.tail_truncated);
    CHECK_EQ(fs::file_size(seg(dir.path(), 1)), size);
}

TEST(wal_torn_header_recovers_as_empty) {
    TempDir dir;
    spit(seg(dir.path(), 1), "KVR");  // crashed while writing the 8-byte header
    auto r = recover(dir.path());
    CHECK(r.state.empty());
    {
        Wal wal(dir.path(), quiet());
        wal.recover([](const std::string&, const Entry&) {});
        append_durable(wal, "k", E(1, "v"));
    }
    CHECK_EQ(recover(dir.path()).state.size(), size_t{1});
}

TEST(wal_foreign_file_is_refused_not_overwritten) {
    TempDir dir;
    spit(seg(dir.path(), 1), "NOTAWAL!and some payload");
    CHECK(throws_runtime_error([&] { recover(dir.path()); }));
    CHECK_EQ(slurp(seg(dir.path(), 1)), std::string("NOTAWAL!and some payload"));  // untouched
}

TEST(wal_recovery_is_idempotent) {
    TempDir dir;
    write_records(dir.path(), 5);
    auto first = recover(dir.path());
    auto second = recover(dir.path());
    CHECK(first.state == second.state);
    CHECK(!second.report.tail_truncated);
}

TEST(wal_corruption_in_a_non_final_segment_is_fatal) {
    TempDir dir;
    {
        Wal wal(dir.path(), quiet());
        wal.recover([](const std::string&, const Entry&) {});
        append_durable(wal, "a", E(1, "one"));
        append_durable(wal, "b", E(2, "two"));
        REQUIRE(wal.rotate() == 2);
        append_durable(wal, "c", E(3, "three"));
    }
    std::string s1 = slurp(seg(dir.path(), 1));
    s1[s1.size() - 3] = static_cast<char>(s1[s1.size() - 3] ^ 0xFF);
    spit(seg(dir.path(), 1), s1);
    CHECK(throws_runtime_error([&] { recover(dir.path()); }));  // refuse to guess
}

TEST(wal_missing_segments_are_detected) {
    TempDir dir;
    {
        Wal wal(dir.path(), quiet());
        wal.recover([](const std::string&, const Entry&) {});
        append_durable(wal, "a", E(1, "x"));
        REQUIRE(wal.rotate() == 2);
        append_durable(wal, "b", E(2, "x"));
        REQUIRE(wal.rotate() == 3);
        append_durable(wal, "c", E(3, "x"));
    }
    {  // gap in the middle
        TempDir copy;
        for (auto& p : fs::directory_iterator(dir.path())) fs::copy(p.path(), copy.path());
        fs::remove(seg(copy.path(), 2));
        CHECK(throws_runtime_error([&] { recover(copy.path()); }));
    }
    {  // first segment gone and no snapshot to cover for it
        TempDir copy;
        for (auto& p : fs::directory_iterator(dir.path())) fs::copy(p.path(), copy.path());
        fs::remove(seg(copy.path(), 1));
        CHECK(throws_runtime_error([&] { recover(copy.path()); }));
    }
}

TEST(wal_snapshot_plus_tail_segments_recover_and_old_files_are_removed) {
    TempDir dir;
    std::map<std::string, Entry> state;
    {
        Wal wal(dir.path(), quiet());
        wal.recover([](const std::string&, const Entry&) {});
        for (int i = 0; i < 20; ++i) {
            state["k" + std::to_string(i)] = E(10 + i, "v" + std::to_string(i));
            append_durable(wal, "k" + std::to_string(i), state["k" + std::to_string(i)]);
        }
        state["k3"] = E(99, "", true);
        append_durable(wal, "k3", state["k3"]);

        const uint64_t next = wal.rotate();
        REQUIRE(next == 2);
        REQUIRE(wal.write_snapshot(next, [&](const Wal::Apply& emit) {
            for (const auto& [k, e] : state) emit(k, e);
        }));
        CHECK(!fs::exists(seg(dir.path(), 1)));  // superseded segment deleted after the snapshot is durable
        CHECK(fs::exists(snap(dir.path(), 2)));

        state["k5"] = E(200, "updated");
        append_durable(wal, "k5", state["k5"]);  // lands in segment 2, after the snapshot
        state["new"] = E(201, "n");
        append_durable(wal, "new", state["new"]);
    }
    auto r = recover(dir.path());
    CHECK(r.state == state);
    CHECK_EQ(r.report.snapshot_seq, uint64_t{2});
    CHECK_EQ(r.report.snapshot_records, size_t{20});
    CHECK_EQ(r.report.wal_records, size_t{2});
}

TEST(wal_snapshot_overlapping_the_tail_is_harmless) {
    // Online checkpoints can capture a record that is also present in the new segment.
    TempDir dir;
    {
        Wal wal(dir.path(), quiet());
        wal.recover([](const std::string&, const Entry&) {});
        append_durable(wal, "a", E(1, "old"));
        const uint64_t next = wal.rotate();
        append_durable(wal, "a", E(2, "new"));  // written to the new segment...
        REQUIRE(wal.write_snapshot(next, [&](const Wal::Apply& emit) {
            emit("a", E(2, "new"));  // ...and ALSO already visible to the snapshot scan
        }));
    }
    auto r = recover(dir.path());
    CHECK_EQ(r.state["a"].value, std::string("new"));
    CHECK_EQ(r.state.size(), size_t{1});
}

TEST(wal_leftover_snapshot_tmp_is_ignored_and_cleaned) {
    TempDir dir;
    write_records(dir.path(), 3);
    spit(snap(dir.path(), 7) + ".tmp", "half-written junk");
    auto r = recover(dir.path());
    CHECK_EQ(r.state.size(), size_t{3});
    CHECK(!fs::exists(snap(dir.path(), 7) + ".tmp"));
}

TEST(wal_damaged_snapshot_with_deleted_history_is_fatal_not_silently_empty) {
    TempDir dir;
    {
        Wal wal(dir.path(), quiet());
        wal.recover([](const std::string&, const Entry&) {});
        append_durable(wal, "a", E(1, "x"));
        const uint64_t next = wal.rotate();
        REQUIRE(wal.write_snapshot(next, [&](const Wal::Apply& emit) { emit("a", E(1, "x")); }));
    }
    std::string s = slurp(snap(dir.path(), 2));
    s.resize(s.size() - 5);  // lop off part of the footer
    spit(snap(dir.path(), 2), s);
    CHECK(throws_runtime_error([&] { recover(dir.path()); }));  // segment 1 is gone: data would be lost
}

TEST(wal_legacy_v1_log_is_ignored_with_a_warning) {
    TempDir dir;
    spit(dir.sub("wal.log"), "SET|k|v\n");
    std::vector<std::string> messages;
    WalOptions o = quiet();
    o.log = [&](const std::string& m) { messages.push_back(m); };
    auto r = recover(dir.path(), o);
    CHECK(r.state.empty());
    REQUIRE(messages.size() == 1);
    CHECK(messages[0].find("legacy") != std::string::npos);
    CHECK(fs::exists(dir.sub("wal.log")));  // never deleted
}

TEST(wal_fsync_failure_is_sticky_and_never_acknowledged) {
    TempDir dir;
    std::atomic<int> sync_calls{0};
    WalOptions o = quiet();
    o.sync_override = [&] {
        ++sync_calls;
        return false;  // a failing disk
    };
    Wal wal(dir.path(), o);
    wal.recover([](const std::string&, const Entry&) {});
    auto lsn = wal.append("k", E(1, "v"));
    REQUIRE(lsn.has_value());
    CHECK(!wal.wait_durable(*lsn));  // NOT acknowledged
    CHECK(!wal.healthy());
    CHECK(!wal.append("k2", E(2, "v")).has_value());  // refuses further writes
    CHECK(!wal.wait_durable(*lsn));
    CHECK_EQ(sync_calls.load(), 1);  // and never retries fsync after it failed
    CHECK_EQ(wal.rotate(), uint64_t{0});
}

TEST(wal_group_commit_batches_concurrent_writers_into_few_fsyncs) {
    TempDir dir;
    std::atomic<int> sync_calls{0};
    WalOptions o = quiet();
    o.sync_override = [&] {
        ++sync_calls;
        std::this_thread::sleep_for(std::chrono::milliseconds(3));  // a slow disk
        return true;
    };
    constexpr int kThreads = 16, kPerThread = 40;
    {
        Wal wal(dir.path(), o);
        wal.recover([](const std::string&, const Entry&) {});
        std::vector<std::thread> threads;
        for (int t = 0; t < kThreads; ++t) {
            threads.emplace_back([&, t] {
                for (int i = 0; i < kPerThread; ++i) {
                    auto lsn = wal.append("k" + std::to_string(t) + "-" + std::to_string(i), E(1 + i, "v"));
                    CHECK(lsn.has_value() && wal.wait_durable(*lsn));
                }
            });
        }
        for (auto& th : threads) th.join();
    }
    CHECK(sync_calls.load() * 2 <= kThreads * kPerThread);  // far fewer fsyncs than commits
    CHECK_EQ(recover(dir.path()).state.size(), size_t{kThreads * kPerThread});
}

TEST(wal_fsync_policies) {
    {  // Never: no fsync is ever issued by writes
        TempDir dir;
        std::atomic<int> calls{0};
        WalOptions o = quiet();
        o.fsync = WalOptions::Fsync::Never;
        o.sync_override = [&] { return ++calls, true; };
        Wal wal(dir.path(), o);
        wal.recover([](const std::string&, const Entry&) {});
        for (int i = 0; i < 20; ++i) append_durable(wal, "k" + std::to_string(i), E(1 + i, "v"));
        CHECK_EQ(calls.load(), 0);
    }
    {  // Always: every acknowledged write was preceded by an fsync
        TempDir dir;
        std::atomic<int> calls{0};
        WalOptions o = quiet();
        o.sync_override = [&] { return ++calls, true; };
        Wal wal(dir.path(), o);
        wal.recover([](const std::string&, const Entry&) {});
        append_durable(wal, "k", E(1, "v"));
        CHECK(calls.load() >= 1);
    }
    {  // Interval: writes return immediately, a background thread syncs
        TempDir dir;
        std::atomic<int> calls{0};
        WalOptions o = quiet();
        o.fsync = WalOptions::Fsync::Interval;
        o.interval = std::chrono::milliseconds(20);
        o.sync_override = [&] { return ++calls, true; };
        Wal wal(dir.path(), o);
        wal.recover([](const std::string&, const Entry&) {});
        append_durable(wal, "k", E(1, "v"));
        CHECK(support::wait_until([&] { return calls.load() > 0; }, 3000));
    }
}

TEST(wal_needs_checkpoint_tracks_active_segment_size) {
    TempDir dir;
    WalOptions o = quiet();
    o.checkpoint_bytes = 2000;
    Wal wal(dir.path(), o);
    wal.recover([](const std::string&, const Entry&) {});
    CHECK(!wal.needs_checkpoint());
    for (int i = 0; i < 100; ++i) append_durable(wal, "key" + std::to_string(i), E(1 + i, std::string(50, 'x')));
    CHECK(wal.needs_checkpoint());
    const uint64_t next = wal.rotate();
    REQUIRE(next != 0);
    CHECK(!wal.needs_checkpoint());  // fresh segment
}
