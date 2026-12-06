#pragma once
#include <atomic>
#include <cstdint>
#include <functional>
#include <utility>

// Hybrid logical clock: version = (wall-clock milliseconds << 16) | logical counter.
//
// next() is strictly increasing even if the wall clock stalls or steps backwards, and
// observe() lets a process move its clock past versions it has seen from others, so a later
// local write is never ordered before a write it has already read.
class HybridClock {
public:
    static constexpr unsigned kCounterBits = 16;
    using NowFn = std::function<uint64_t()>;  // milliseconds since the Unix epoch

    explicit HybridClock(NowFn now = &HybridClock::system_now_ms) : now_(std::move(now)) {}

    uint64_t next();
    void observe(uint64_t seen);
    uint64_t last() const { return last_.load(); }

    static uint64_t physical_ms(uint64_t version) { return version >> kCounterBits; }
    static uint64_t from_ms(uint64_t ms) { return ms << kCounterBits; }
    static uint64_t system_now_ms();

private:
    NowFn now_;
    std::atomic<uint64_t> last_{0};
};
