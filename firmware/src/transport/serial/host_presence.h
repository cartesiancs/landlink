#pragma once

// Decides when a native USB host has really gone away, for the serial host
// session. Pure logic, unit-tested on the native host
// (test/test_serial_host_presence).
//
// HWCDC::isPlugged() (Arduino-ESP32 2.0.x) turns false after about 5 ms
// without a USB start-of-frame. On an ESP32-S3 XIAO it read false for a
// moment about once a minute while the Mac kept the port open (measured
// 2026-12-14). Ending the session on that first false sample cleared the
// host's listening state, so the app saw no chats until it next sent a CMD.
//
// Now a gap only holds queued events back. The session ends once the link
// has stayed down for kGoneAfterMs (unplugged, or the bus suspended), or on
// the keepalive timeout as before.

#include <cstdint>

namespace landlink::transport::serial_link::presence {

// How long the link must stay down before the host counts as gone.
inline constexpr uint32_t kGoneAfterMs = 3000;

enum class Event : uint8_t {
    None,
    GapStarted,  // the link just went down
    GapEnded,    // the link came back before kGoneAfterMs (see last_gap_ms)
    Gone,        // down for kGoneAfterMs: the host left. Reported once.
    Back,        // the link came back after Gone (see last_gap_ms)
};

// Only the serial RX task touches an instance, so it needs no locking.
class HostPresence {
public:
    // Feed the raw link state on every poll. `now_ms` is millis(); the math
    // is wrap-safe.
    Event update(bool up, uint32_t now_ms) {
        if (up) {
            if (!down_) return Event::None;
            down_        = false;
            last_gap_ms_ = now_ms - down_since_;
            if (gone_) {
                gone_ = false;
                return Event::Back;
            }
            return Event::GapEnded;
        }
        if (!down_) {
            down_       = true;
            down_since_ = now_ms;
            return Event::GapStarted;
        }
        if (!gone_ && now_ms - down_since_ >= kGoneAfterMs) {
            gone_ = true;
            return Event::Gone;
        }
        return Event::None;
    }

    bool down() const { return down_; }
    bool gone() const { return gone_; }
    // Length of the most recent gap that ended (GapEnded or Back).
    uint32_t last_gap_ms() const { return last_gap_ms_; }

private:
    bool     down_        = false;
    bool     gone_        = false;
    uint32_t down_since_  = 0;
    uint32_t last_gap_ms_ = 0;
};

} // namespace landlink::transport::serial_link::presence
