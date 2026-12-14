#pragma once

// Keeps mention commands from flooding the channel. Pure, used only on the
// LoRa RX task (test/test_auto_guard).
//
//   - A chat that is itself a reply or a reaction (Data.reply_id set) never
//     triggers. Every automatic reply carries reply_id, so two nodes whose
//     rules answer each other stop after one round.
//   - A chat that came through an MQTT gateway never triggers: its sender
//     may be nowhere near this node's radio.
//   - One answer per (rule, sender) every kCooldownMs.
//   - At most kRepliesPerMinute answers in any 60 s (a sliding window: a
//     fixed one-minute window would let twice that through across its edge).

#include <cstddef>
#include <cstdint>

namespace landlink::features::auto_reply {

inline constexpr uint32_t kCooldownMs       = 30000;
inline constexpr size_t   kRepliesPerMinute = 6;
inline constexpr uint32_t kBudgetWindowMs   = 60000;

// At most N events in any `window_ms`: the times of the last N allowed
// events, one of which must have left the window before another is allowed.
// Wrap-safe.
template <size_t N>
class SlidingLimiter {
public:
    bool allow(uint32_t now_ms, uint32_t window_ms) {
        size_t free_slot = N;
        for (size_t i = 0; i < N; ++i) {
            if (!used_[i] || static_cast<uint32_t>(now_ms - at_ms_[i]) >= window_ms) {
                free_slot = i;
                break;
            }
        }
        if (free_slot == N) return false;
        used_[free_slot]  = true;
        at_ms_[free_slot] = now_ms;
        return true;
    }

private:
    bool     used_[N]  = {};
    uint32_t at_ms_[N] = {};
};

inline bool may_trigger(bool has_reply_id, bool emoji, bool via_mqtt) {
    return !has_reply_id && !emoji && !via_mqtt;
}

template <size_t N>
class CooldownTable {
public:
    // True (and remembered) when this (slot, src) did not run within
    // `cooldown_ms`. A full table forgets the entry heard longest ago.
    bool allow(uint8_t slot, uint32_t src, uint32_t now_ms, uint32_t cooldown_ms) {
        size_t oldest = 0;
        uint32_t oldest_age = 0;
        for (size_t i = 0; i < N; ++i) {
            Entry& e = entries_[i];
            if (!e.used) {
                oldest = i;
                oldest_age = UINT32_MAX;
                continue;
            }
            const uint32_t age = static_cast<uint32_t>(now_ms - e.at_ms);
            if (e.slot == slot && e.src == src) {
                if (age < cooldown_ms) return false;
                e.at_ms = now_ms;
                return true;
            }
            if (oldest_age != UINT32_MAX && age >= oldest_age) {
                oldest = i;
                oldest_age = age;
            }
        }
        Entry& e = entries_[oldest];
        e.used  = true;
        e.slot  = slot;
        e.src   = src;
        e.at_ms = now_ms;
        return true;
    }

    // A rule slot was replaced or deleted: its cooldowns no longer apply.
    void forget_slot(uint8_t slot) {
        for (Entry& e : entries_) {
            if (e.used && e.slot == slot) e.used = false;
        }
    }

private:
    struct Entry {
        bool     used  = false;
        uint8_t  slot  = 0;
        uint32_t src   = 0;
        uint32_t at_ms = 0;
    };
    Entry entries_[N] = {};
};

} // namespace landlink::features::auto_reply
