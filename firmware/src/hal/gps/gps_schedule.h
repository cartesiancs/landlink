#pragma once

// When the GPS receiver is powered. Pure logic, no Arduino: time comes in as
// `now_ms`, so it is native-testable (test/test_gps_schedule). gps.cpp
// applies it on boards that can switch the receiver off.
//
// A receiver tracking continuously draws 25 to 45 mA, the largest load after
// the radios. The node only needs a position for its Position beacon (every
// 15 min) and for map sharing, so the receiver runs until it has a fresh fix,
// tracks a few seconds more so the fix settles, then sleeps kOffMs. With
// backup power (T-Beam) the next start is a hot start of a few seconds.
//
// Without a fix (indoors) each attempt gives up after kFixTimeoutMs, and
// after kMissesBeforeBackoff failed attempts in a row it waits kOffLongMs
// instead, so a node on a desk does not keep the receiver searching.

#include <cstdint>

namespace landlink::hal::gps::schedule {

inline constexpr uint32_t kOffMs               = 2UL * 60UL * 1000UL;
inline constexpr uint32_t kOffLongMs           = 10UL * 60UL * 1000UL;
inline constexpr uint32_t kSettleMs            = 10UL * 1000UL;
// The first attempt after boot may be a cold start. Later attempts get the
// shorter timeout even when that one failed: a receiver indoors would
// otherwise search for minutes every cycle, and under open sky a u-blox
// cold start still fixes in well under kFixTimeoutMs.
inline constexpr uint32_t kFirstFixTimeoutMs   = 5UL * 60UL * 1000UL;
inline constexpr uint32_t kFixTimeoutMs        = 90UL * 1000UL;
inline constexpr uint8_t  kMissesBeforeBackoff = 3;

enum class Action : uint8_t { None, PowerOn, PowerOff };

struct Inputs {
    bool     on;                // receiver powered now
    uint32_t now_ms;
    uint32_t phase_start_ms;    // millis() when it was last switched on or off
    bool     fixed_this_phase;  // a new fix arrived since it was switched on
    uint32_t fix_ms;            // millis() of that first new fix
    bool     ever_fixed;        // any fix since boot
    uint8_t  misses;            // failed attempts in a row (0 on the first)
};

inline uint32_t off_ms(uint8_t misses) {
    return misses >= kMissesBeforeBackoff ? kOffLongMs : kOffMs;
}

// Only the very first attempt after boot (never fixed, nothing missed yet)
// gets the cold start allowance.
inline uint32_t fix_timeout_ms(bool ever_fixed, uint8_t misses) {
    return (ever_fixed || misses > 0) ? kFixTimeoutMs : kFirstFixTimeoutMs;
}

// Unsigned differences throughout: correct across the 49.7 day millis() wrap.
inline Action decide(const Inputs& in) {
    const uint32_t in_phase = in.now_ms - in.phase_start_ms;
    if (!in.on) {
        return in_phase >= off_ms(in.misses) ? Action::PowerOn : Action::None;
    }
    if (in.fixed_this_phase) {
        return static_cast<uint32_t>(in.now_ms - in.fix_ms) >= kSettleMs
                   ? Action::PowerOff
                   : Action::None;
    }
    return in_phase >= fix_timeout_ms(in.ever_fixed, in.misses)
               ? Action::PowerOff
               : Action::None;
}

} // namespace landlink::hal::gps::schedule
