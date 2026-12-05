#include <algorithm>
#include <atomic>
#include <thread>

#include "crc32.h"
#include "entry.h"
#include "hlc.h"
#include "test_framework.h"

TEST(crc32_matches_standard_check_value) {
    CHECK_EQ(crc32("123456789", 9), 0xCBF43926u);  // the canonical CRC-32 test vector
    CHECK_EQ(crc32("", 0), 0u);
}

TEST(crc32_is_chainable) {
    const uint32_t whole = crc32("123456789", 9);
    CHECK_EQ(crc32("456789", 6, crc32("123", 3)), whole);
}

TEST(crc32_detects_single_bit_flips) {
    std::string data = "the quick brown fox";
    const uint32_t original = crc32(data.data(), data.size());
    for (size_t i = 0; i < data.size(); ++i) {
        for (int bit = 0; bit < 8; ++bit) {
            data[i] = static_cast<char>(data[i] ^ (1 << bit));
            CHECK(crc32(data.data(), data.size()) != original);
            data[i] = static_cast<char>(data[i] ^ (1 << bit));
        }
    }
}

TEST(clock_is_strictly_increasing_even_if_wall_clock_stalls_or_steps_back) {
    std::atomic<uint64_t> now{1000};
    HybridClock clock([&] { return now.load(); });
    const uint64_t a = clock.next();
    const uint64_t b = clock.next();  // wall clock did not move
    CHECK(b > a);
    now = 500;  // wall clock steps backwards
    const uint64_t c = clock.next();
    CHECK(c > b);
    now = 2000;
    const uint64_t d = clock.next();
    CHECK_EQ(HybridClock::physical_ms(d), uint64_t{2000});
    CHECK(d > c);
}

TEST(clock_observe_moves_the_clock_past_foreign_versions) {
    HybridClock clock;
    const uint64_t far_future = HybridClock::from_ms(HybridClock::system_now_ms() + 60000);
    clock.observe(far_future);
    CHECK(clock.next() > far_future);
    const uint64_t before = clock.last();
    clock.observe(1);  // an old version must not move it backwards
    CHECK_EQ(clock.last(), before);
}

TEST(clock_never_issues_duplicates_across_threads) {
    HybridClock clock;
    constexpr int kThreads = 8, kPerThread = 20000;
    std::vector<std::vector<uint64_t>> out(kThreads);
    std::vector<std::thread> threads;
    for (int t = 0; t < kThreads; ++t) {
        threads.emplace_back([&, t] {
            for (int i = 0; i < kPerThread; ++i) out[t].push_back(clock.next());
        });
    }
    for (auto& th : threads) th.join();
    std::vector<uint64_t> all;
    for (auto& v : out) {
        CHECK(std::is_sorted(v.begin(), v.end()));  // monotonic per thread
        all.insert(all.end(), v.begin(), v.end());
    }
    std::sort(all.begin(), all.end());
    CHECK(std::adjacent_find(all.begin(), all.end()) == all.end());
    CHECK_EQ(all.size(), size_t{kThreads} * kPerThread);
}

TEST(entry_order_is_total_and_deterministic) {
    Entry old_put{1, false, "a"}, new_put{2, false, "b"}, del_same{2, true, ""}, big{2, false, "z"};
    CHECK(entry_newer(new_put, old_put));
    CHECK(!entry_newer(old_put, new_put));
    CHECK(!entry_newer(new_put, new_put));  // equal: not newer (idempotent apply)
    CHECK(entry_newer(del_same, new_put));  // tie: delete beats write
    CHECK(!entry_newer(new_put, del_same));
    CHECK(entry_newer(big, new_put));       // tie between writes: larger value wins, same on every replica
    CHECK(!entry_newer(new_put, big));
}
