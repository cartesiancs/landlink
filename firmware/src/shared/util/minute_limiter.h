#pragma once

// A fixed one-minute window counter: at most `limit` events per window, the
// window starting at the first event after the previous one ran out. Pure
// and not thread-safe; callers keep each instance on one task or under their
// own lock. Unit-tested in test/test_minute_limiter.

#include <cstdint>

namespace landlink::util {

struct MinuteLimiter {
    uint32_t window_ms = 0;
    uint8_t  count     = 0;
    bool     started   = false;

    // Counts the event and returns true when it fits in the current window.
    // Wrap-safe: millis() rolling over after ~49 days only starts a window.
    bool allow(uint32_t now_ms, uint8_t limit) {
        if (!started || static_cast<uint32_t>(now_ms - window_ms) >= 60000UL) {
            started   = true;
            window_ms = now_ms;
            count     = 0;
        }
        if (count >= limit) return false;
        ++count;
        return true;
    }
};

} // namespace landlink::util
