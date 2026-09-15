#pragma once
// Deterministic virtual clock for reproducible headless runs.
//
// Enabled with J2ME_VCLOCK=1. When on, every clock the game can observe
// (System.currentTimeMillis, Thread.sleep wake-ups, the default Random
// seed) reads from a counter that only advances at well-defined points:
//   * +1 ms per currentTimeMillis() call (so busy-wait loops terminate),
//   * +tick per headless Display::flush (16 ms unless --tick-ms says otherwise),
//   * to the earliest wake-up when every thread is asleep.
// Two runs with the same scripted input then execute the same instruction
// stream, which is what the static-recompilation regression harness diffs.
#include <chrono>
#include <cstdint>

namespace vclock {

inline bool     enabled = false;
inline uint64_t now     = 0;
// Fixed epoch so currentTimeMillis looks like a plausible 2008 date to
// games that format it. 1,200,000,000,000 ms ≈ 2008-01-10.
inline constexpr uint64_t kEpochMs = 1200000000000ull;

inline uint64_t steady_ms() {
    if (enabled) return now;
    return (uint64_t)std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}

// System.currentTimeMillis(): virtual epoch + counter, ticking 1 ms/call.
inline int64_t current_time_millis_or(int64_t real) {
    if (!enabled) return real;
    return (int64_t)(kEpochMs + now++);
}

inline void advance(uint64_t ms) { if (enabled) now += ms; }

} // namespace vclock
