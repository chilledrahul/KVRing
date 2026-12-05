#include "hlc.h"

#include <algorithm>
#include <chrono>

uint64_t HybridClock::system_now_ms() {
    using namespace std::chrono;
    return static_cast<uint64_t>(
        duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count());
}

uint64_t HybridClock::next() {
    const uint64_t wall = from_ms(now_());
    uint64_t prev = last_.load();
    for (;;) {
        const uint64_t candidate = std::max(wall, prev + 1);
        if (last_.compare_exchange_weak(prev, candidate)) return candidate;
    }
}

void HybridClock::observe(uint64_t seen) {
    uint64_t prev = last_.load();
    while (prev < seen && !last_.compare_exchange_weak(prev, seen)) {
    }
}
