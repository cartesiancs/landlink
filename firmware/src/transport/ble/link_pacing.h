#pragma once

// BLE connection pacing: which connection parameters the device asks the
// phone for. Pure logic, no Arduino / NimBLE: time comes in as `now_ms`, so it
// is native-testable (test/test_ble_link_pacing). gatt_server.cpp applies it.
//
// Every connection event wakes the radio, so the interval sets most of the
// connected-idle current. The phone picks the interval at connect (iOS about
// 30 ms, Android HIGH priority 7.5 to 15 ms) and nothing changes it later.
// Once the link has settled and no OTA or BULK traffic is flowing, the device
// asks for a relaxed link with slave latency: the device may skip up to
// `latency` events while it has nothing to send. The phone still sends every
// interval, and a frame the device has to send goes out on the next event.
// When OTA or BULK traffic starts, it asks for a fast link again.
//
// Both sets stay inside Apple's accessory guidelines, which iOS enforces:
//   interval min >= 15 ms, interval max >= interval min + 15 ms,
//   interval max * (latency + 1) <= 2 s,
//   supervision timeout in 2..6 s and > interval max * (latency + 1) * 3.

#include <cstdint>

namespace landlink::transport::ble::link_pacing {

// Units: interval 1.25 ms, supervision timeout 10 ms (the HCI units).
struct Params {
    uint16_t itvl_min;
    uint16_t itvl_max;
    uint16_t latency;
    uint16_t timeout;
};

// 30 to 60 ms, latency 4: the device wakes every 150 to 300 ms when idle.
// A command from the phone waits at most (latency + 1) * interval.
inline constexpr Params kRelaxed{24, 48, 4, 400};
// 15 to 30 ms, no latency: OTA and media transfers.
inline constexpr Params kFast{12, 24, 0, 400};

// After connecting: service discovery, the app's attach burst and the
// event queue replay all run on the phone's own fast link.
inline constexpr uint32_t kSettleMs = 10000;
// No OTA chunk or BULK frame for this long before relaxing again.
inline constexpr uint32_t kQuietMs = 5000;

enum class Mode : uint8_t {
    Central,  // whatever the phone chose; nothing requested on this link yet
    Relaxed,
    Fast,
};

enum class Action : uint8_t { None, RequestRelaxed, RequestFast };

struct Inputs {
    bool     connected;
    uint32_t now_ms;
    uint32_t connected_ms;  // millis() at connect
    bool     heavy_seen;    // an OTA chunk or BULK frame was seen since boot
    uint32_t heavy_ms;      // millis() of the latest one
    bool     in_ota;        // FSM state is OTA
    Mode     mode;          // what was last requested on this link
};

inline bool heavy_recent(const Inputs& in) {
    if (in.in_ota) return true;
    // Unsigned difference: correct across the 49.7 day millis() wrap.
    return in.heavy_seen &&
           static_cast<uint32_t>(in.now_ms - in.heavy_ms) < kQuietMs;
}

inline Action decide(const Inputs& in) {
    if (!in.connected) return Action::None;
    if (heavy_recent(in)) {
        // The phone's own link at connect is already fast; only undo a
        // relaxed link we asked for.
        return in.mode == Mode::Relaxed ? Action::RequestFast : Action::None;
    }
    if (static_cast<uint32_t>(in.now_ms - in.connected_ms) < kSettleMs) {
        return Action::None;
    }
    return in.mode == Mode::Relaxed ? Action::None : Action::RequestRelaxed;
}

} // namespace landlink::transport::ble::link_pacing
