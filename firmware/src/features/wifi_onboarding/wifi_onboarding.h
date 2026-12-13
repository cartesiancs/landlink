#pragma once

#include <cstddef>
#include <cstdint>

namespace landlink::features::wifi {

// Initialise the Wi-Fi manager: STA mode, load saved credentials from NVS, and
// arm an auto-connect if any exist. The driver stays initialised (its buffers
// are taken from internal RAM at boot), but the radio is stopped again when
// nothing needs it. Call once from setup() BEFORE spawn_tasks()
// (it touches WiFi.* on the setup thread; after boot only wifi_task does).
void init();

// Enqueue a BLE-requested scan. Non-blocking and safe from the BLE thread:
// results stream as WIFI_SCAN_RESULT EVTs from wifi_task.
void request_scan(uint8_t seq);

// Enqueue a BLE-requested connect. Non-blocking and safe from the BLE thread:
// the outcome is reported as a WIFI_STATUS EVT (carrying this seq) from
// wifi_task, which also persists the credentials on success.
void request_connect(uint8_t seq, const char* ssid, const char* password);

// Drive the Wi-Fi state machine (connect, scan, and the maintain/reconnect
// loop). Called ~every 500 ms from wifi_task; the ONLY place that touches
// WiFi.* after boot.
void tick(uint32_t now_ms);

// True while associated (the STA interface has an IP).
bool is_connected();

// Wi-Fi mesh mode. While on, the STA connection to the home AP is paused
// (disconnect, no auto-reconnect, no scans), the radio parks on `channel` and
// ESP-NOW runs. Turning it off stops ESP-NOW and resumes the saved AP
// connection. Thread-safe: records the request; tick() applies it on
// wifi_task, the only thread that touches WiFi.*.
void set_mesh_mode(bool on, uint8_t channel);

// True while mesh mode is applied (ESP-NOW owns the radio).
bool mesh_mode_active();

// True while the Wi-Fi radio is started. It runs only while something needs
// it (radio_needed below) and is stopped otherwise: a started station with no
// AP keeps its receiver on, which costs tens of mA for nothing.
bool radio_on();

// Emit a WIFI_STATUS EVT with the last-known state/ip/rssi (from cache — no
// WiFi.* call, so it is safe to call from the BLE/relay dispatch thread). Lets
// the client refresh its persisted Wi-Fi state on every (re)connect.
void emit_current_status(uint8_t seq);

// What wants the Wi-Fi radio right now. Filled by tick() on wifi_task.
struct RadioDemand {
    bool mesh_on         = false;  // mesh mode requested (ESP-NOW)
    bool scan_pending    = false;  // a scan was requested or is running
    bool connect_pending = false;  // a connect was requested
    bool associating     = false;  // connecting to, or connected to, the AP
    bool retry_due       = false;  // saved AP whose reconnect time has come
};

// The radio runs only while one of the above holds. Between reconnect
// attempts (the backoff below) it is off. Pure function so it is
// unit-testable on the native host (see test/test_wifi_backoff).
constexpr bool radio_needed(const RadioDemand& d) {
    return d.mesh_on || d.scan_pending || d.connect_pending || d.associating ||
           d.retry_due;
}

// Reconnect backoff schedule: 2 s, doubling to a 5 min cap. Each attempt
// keeps the radio on for up to 20 s, so the long cap is what keeps a device
// away from its saved AP cheap. Pure function so it is unit-testable on the
// native host (see test/test_wifi_backoff).
inline uint32_t next_backoff_ms(uint32_t cur_ms) {
    constexpr uint32_t kMin = 2000;
    constexpr uint32_t kMax = 300000;
    if (cur_ms < kMin) return kMin;
    const uint32_t next = cur_ms * 2;
    if (next > kMax || next < cur_ms) return kMax; // cap + overflow guard
    return next;
}

} // namespace landlink::features::wifi
