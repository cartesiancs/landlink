#include "wifi_onboarding.h"

#include <WiFi.h>
#include <esp_wifi.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>

#include <algorithm>
#include <cstring>

#include "app/fsm/fsm.h"
#include "hal/cpu/cpu_clock.h"
#include "hal/storage/storage.h"
#include "shared/protocol/opcodes.h"
#include "shared/protocol/tlv_tags.h"
#include "shared/util/log.h"
#include "shared/util/tlv.h"
#include "transport/ble/gatt_server.h"
#include "transport/espnow/espnow_link.h"

namespace landlink::features::wifi {

namespace {
constexpr const char* kTag = "wifi";

using landlink::proto::Opcode;
using landlink::proto::TlvTag;

constexpr uint32_t kConnectTimeoutMs = 20000;
constexpr const char* kNs = "ll.wifi";

// WIFI_STATE values — MUST match the client's WifiState enum
// (src/features/provision-wifi/lib/parse-wifi.ts). The client's connect()
// promise only resolves on CONNECTED or FAILED, so these codes must be exact.
constexpr uint8_t kStateIdle = 0;
constexpr uint8_t kStateConnecting = 1;
constexpr uint8_t kStateConnected = 2;
constexpr uint8_t kStateFailed = 3;

// Connection state machine (driven entirely by tick(), i.e. wifi_task).
enum class St { Idle, Connecting, Connected };
St s_state = St::Idle;

// Pending request from the BLE thread — the only cross-thread state, guarded by
// a mutex. wifi_task copies and clears it each tick.
SemaphoreHandle_t s_mtx = nullptr;
bool s_scan_req = false;
bool s_connect_req = false;
uint8_t s_scan_seq = 0;
uint8_t s_connect_seq = 0;
char s_req_ssid[33] = {0};
char s_req_psk[65] = {0};

// Desired mesh mode (set from any thread) and applied state (wifi_task). The
// desired state is re-applied every tick until it sticks, so a failed ESP-NOW
// start retries on its own.
bool s_mesh_req_on = false;
uint8_t s_mesh_req_channel = 6;
volatile bool s_mesh_active = false;
uint8_t s_mesh_channel = 0;

// The credentials we maintain (from a connect request or loaded from NVS).
bool s_have_target = false;
char s_ssid[33] = {0};
char s_psk[65] = {0};
// The target came from a connect request and has not connected yet. Only
// credentials that connected are saved, so if it fails the saved network
// (if any) becomes the target again instead of retrying a mistyped password
// forever.
bool s_target_unproven = false;

// seq to report the in-flight connect under (0 = unsolicited, e.g. reconnect).
uint8_t s_active_seq = 0;

// Timers are kept as (start, duration) and compared as `now - start >=
// duration`, which stays right across the 49.7-day millis() wrap; an
// absolute deadline compare does not.
uint32_t s_connect_started_ms = 0;
uint32_t s_connect_limit_ms = 0;
uint32_t s_backoff_ms = 0;
uint32_t s_backoff_started_ms = 0;

bool retry_due(uint32_t now_ms) {
    return now_ms - s_backoff_started_ms >= s_backoff_ms;
}

// Async-scan overlay.
bool s_scanning = false;
uint8_t s_scan_reply_seq = 0;
// A scan request that arrived while a connect was settling or another scan
// ran. It starts as soon as it can instead of being dropped unanswered.
bool s_scan_waiting = false;
uint8_t s_scan_waiting_seq = 0;

// Whether the radio is started (esp_wifi_start). Written only on wifi_task
// (and init() before it exists); read from other tasks via radio_on().
volatile bool s_radio_on = false;

// Last emitted status, cached so it can be re-reported on demand from another
// thread (WIFI_GET_STATUS) without touching WiFi.*.
uint8_t s_pub_state = kStateIdle;
uint8_t s_pub_ip[4] = {0};
int8_t s_pub_rssi = 0;

void lock() {
    if (s_mtx) xSemaphoreTake(s_mtx, portMAX_DELAY);
}
void unlock() {
    if (s_mtx) xSemaphoreGive(s_mtx);
}

// WHY esp_wifi_start/stop and not WiFi.mode(): WiFi.mode(WIFI_OFF) also
// deinitialises the driver, and taking its buffers back later can fail once
// BLE and mbedtls have fragmented internal RAM. Stopping keeps the driver
// initialised and only powers the radio down. Arduino keeps its own "started"
// flag set throughout, so WiFi.begin()/scanNetworks() never restart a radio
// stopped here: radio_up() must run before each of them.
bool radio_up() {
    if (s_radio_on) return true;
    // Wi-Fi runs at full clock (app/services/power_rules.h). Raise it before
    // the radio starts; the power policy lowers it again once it is off.
    hal::cpu::set_fast(true);
    const esp_err_t err = esp_wifi_start();
    if (err != ESP_OK) {
        LL_LOG_E(kTag, "radio start failed err=%d", static_cast<int>(err));
        return false;
    }
    s_radio_on = true;
    LL_LOG_I(kTag, "radio on");
    return true;
}

void radio_down() {
    if (!s_radio_on) return;
    const esp_err_t err = esp_wifi_stop();
    if (err != ESP_OK) {
        LL_LOG_E(kTag, "radio stop failed err=%d", static_cast<int>(err));
        return;
    }
    s_radio_on = false;
    LL_LOG_I(kTag, "radio off");
}

void emit_status(uint8_t seq, uint8_t state, const uint8_t ip[4], int8_t rssi) {
    // Cache for WIFI_GET_STATUS replies.
    s_pub_state = state;
    if (ip) std::memcpy(s_pub_ip, ip, 4);
    else std::memset(s_pub_ip, 0, 4);
    s_pub_rssi = rssi;

    uint8_t buf[32];
    landlink::TlvBuilder b(buf, sizeof(buf));
    b.put_u8(TlvTag::WIFI_STATE, state);
    if (ip) b.put(TlvTag::WIFI_IP, ip, 4);
    b.put(TlvTag::WIFI_RSSI, reinterpret_cast<const uint8_t*>(&rssi), 1);
    landlink::transport::ble::notify_evt(Opcode::WIFI_STATUS, seq, b.data(),
                                         b.size());
}

void persist_creds() {
    hal::storage::set_wrapped(kNs, "ssid",
                              reinterpret_cast<const uint8_t*>(s_ssid),
                              std::strlen(s_ssid));
    hal::storage::set_wrapped(kNs, "psk",
                              reinterpret_cast<const uint8_t*>(s_psk),
                              std::strlen(s_psk));
}

bool load_creds() {
    uint8_t ssid[33] = {0};
    uint8_t psk[65] = {0};
    size_t sn = sizeof(ssid) - 1;
    size_t pn = sizeof(psk) - 1;
    if (!hal::storage::get_wrapped(kNs, "ssid", ssid, sn) || sn == 0) return false;
    // PSK may legitimately be empty (open network); ignore its presence result.
    if (!hal::storage::get_wrapped(kNs, "psk", psk, pn)) pn = 0;
    ssid[sn] = '\0';
    psk[pn < sizeof(psk) ? pn : sizeof(psk) - 1] = '\0';
    std::strncpy(s_ssid, reinterpret_cast<char*>(ssid), sizeof(s_ssid) - 1);
    std::strncpy(s_psk, reinterpret_cast<char*>(psk), sizeof(s_psk) - 1);
    return true;
}

void start_connect(uint8_t seq, uint32_t now_ms) {
    LL_LOG_I(kTag, "connecting ssid=%s", s_ssid);
    s_active_seq = seq;
    emit_status(seq, kStateConnecting, nullptr, 0);
    s_state = St::Connecting;
    s_connect_started_ms = now_ms;
    if (!radio_up()) {
        s_connect_limit_ms = 0;  // reported as failed right below
        return;
    }
    WiFi.begin(s_ssid, s_psk);
    s_connect_limit_ms = kConnectTimeoutMs;
}

void on_connected() {
    s_state = St::Connected;
    s_backoff_ms = 0;
    s_target_unproven = false;
    const IPAddress ip = WiFi.localIP();
    const uint8_t ip4[4] = {ip[0], ip[1], ip[2], ip[3]};
    emit_status(s_active_seq, kStateConnected, ip4,
                static_cast<int8_t>(WiFi.RSSI()));
    persist_creds();
    app::fsm::notify_wifi_up(true);
    LL_LOG_I(kTag, "connected ip=%u.%u.%u.%u", ip4[0], ip4[1], ip4[2], ip4[3]);
    s_active_seq = 0;
}

void enter_backoff(uint32_t now_ms) {
    s_state = St::Idle;
    s_backoff_ms = next_backoff_ms(s_backoff_ms);
    s_backoff_started_ms = now_ms;
}

void on_connect_failed(uint32_t now_ms) {
    LL_LOG_W(kTag, "connect failed");
    emit_status(s_active_seq, kStateFailed, nullptr, 0);
    s_active_seq = 0;
    WiFi.disconnect(/*wifioff*/ false, /*eraseap*/ false);
    if (s_target_unproven) {
        // New credentials that never connected: go back to the saved network,
        // or stop if there is none, instead of retrying them forever.
        s_target_unproven = false;
        s_backoff_ms = 0;
        if (load_creds()) {
            s_have_target = true;
            LL_LOG_I(kTag, "back to saved ssid=%s", s_ssid);
        } else {
            s_have_target = false;
            std::memset(s_ssid, 0, sizeof(s_ssid));
            std::memset(s_psk, 0, sizeof(s_psk));
        }
    }
    enter_backoff(now_ms);
}

void on_lost(uint32_t now_ms) {
    LL_LOG_W(kTag, "connection lost");
    app::fsm::notify_wifi_up(false);
    emit_status(/*unsolicited*/ 0, kStateIdle, nullptr, 0);
    enter_backoff(now_ms);
}

void start_scan(uint8_t seq) {
    LL_LOG_I(kTag, "scan start");
    s_scan_reply_seq = seq;
    if (!radio_up()) {
        // Resolve the client's scan promise with an empty terminator.
        landlink::transport::ble::notify_evt(Opcode::WIFI_SCAN_RESULT, seq,
                                             nullptr, 0);
        return;
    }
    WiFi.scanNetworks(/*async*/ true, /*show_hidden*/ true);
    s_scanning = true;
}

void poll_scan() {
    const int n = WiFi.scanComplete();
    if (n == WIFI_SCAN_RUNNING) return;

    if (n >= 0) {
        for (int i = 0; i < n; ++i) {
            const String ssid = WiFi.SSID(i);
            const int8_t rssi = static_cast<int8_t>(WiFi.RSSI(i));
            const uint8_t auth = static_cast<uint8_t>(WiFi.encryptionType(i));
            uint8_t buf[96];
            landlink::TlvBuilder b(buf, sizeof(buf));
            const uint8_t slen =
                static_cast<uint8_t>(std::min<size_t>(ssid.length(), 32));
            b.put(TlvTag::WIFI_SSID,
                  reinterpret_cast<const uint8_t*>(ssid.c_str()), slen);
            b.put(TlvTag::WIFI_RSSI, reinterpret_cast<const uint8_t*>(&rssi), 1);
            b.put_u8(TlvTag::WIFI_AUTH, auth);
            landlink::transport::ble::notify_evt(Opcode::WIFI_SCAN_RESULT,
                                                 s_scan_reply_seq, b.data(),
                                                 b.size());
        }
        WiFi.scanDelete();
    }
    // Zero-length terminator (also sent on WIFI_SCAN_FAILED so the client's
    // scan promise always resolves).
    landlink::transport::ble::notify_evt(Opcode::WIFI_SCAN_RESULT,
                                         s_scan_reply_seq, nullptr, 0);
    s_scanning = false;
}

// Applies a mesh mode change. Runs on wifi_task.
void apply_mesh_mode(bool on, uint8_t channel, uint32_t now_ms) {
    if (on) {
        if (s_mesh_active && s_mesh_channel == channel) return;
        if (s_scanning) {
            WiFi.scanDelete();
            // Resolve the client's scan promise with an empty terminator.
            landlink::transport::ble::notify_evt(Opcode::WIFI_SCAN_RESULT,
                                                 s_scan_reply_seq, nullptr, 0);
            s_scanning = false;
        }
        if (s_state != St::Idle) {
            const bool was_connected = s_state == St::Connected;
            WiFi.disconnect(/*wifioff*/ false, /*eraseap*/ false);
            s_state = St::Idle;
            if (was_connected) app::fsm::notify_wifi_up(false);
            emit_status(/*unsolicited*/ 0, kStateIdle, nullptr, 0);
        }
        s_active_seq = 0;
        if (radio_up() && landlink::transport::espnow::start(channel)) {
            s_mesh_active = true;
            s_mesh_channel = channel;
            LL_LOG_I(kTag, "mesh mode on, channel %u", static_cast<unsigned>(channel));
        } else {
            LL_LOG_E(kTag, "mesh mode start failed");
        }
        return;
    }
    if (!s_mesh_active) return;
    landlink::transport::espnow::stop();
    s_mesh_active = false;
    s_mesh_channel = 0;
    // Resume the home AP right away if we have credentials.
    s_backoff_ms = 0;
    s_backoff_started_ms = now_ms;
    LL_LOG_I(kTag, "mesh mode off");
}

} // namespace

void init() {
    s_mtx = xSemaphoreCreateMutex();
    WiFi.persistent(false);
    WiFi.mode(WIFI_STA);
    // We drive reconnects ourselves (deterministic backoff) rather than relying
    // on the Arduino auto-reconnect.
    WiFi.setAutoReconnect(false);
    WiFi.disconnect(/*wifioff*/ false, /*eraseap*/ true);

    s_radio_on = true;  // WiFi.mode(WIFI_STA) started it

    if (load_creds()) {
        s_have_target = true;
        s_active_seq = 0;       // boot auto-connect is unsolicited
        s_backoff_ms = 0;       // connect on the first tick
        LL_LOG_I(kTag, "loaded saved creds ssid=%s", s_ssid);
    } else {
        LL_LOG_I(kTag, "no saved wifi credentials");
        // Nothing to connect to. Mesh mode, a scan or a connect request
        // starts it again from tick().
        radio_down();
    }
}

void request_scan(uint8_t seq) {
    lock();
    s_scan_req = true;
    s_scan_seq = seq;
    unlock();
}

void request_connect(uint8_t seq, const char* ssid, const char* password) {
    lock();
    s_connect_req = true;
    s_connect_seq = seq;
    std::strncpy(s_req_ssid, ssid ? ssid : "", sizeof(s_req_ssid) - 1);
    s_req_ssid[sizeof(s_req_ssid) - 1] = '\0';
    std::strncpy(s_req_psk, password ? password : "", sizeof(s_req_psk) - 1);
    s_req_psk[sizeof(s_req_psk) - 1] = '\0';
    unlock();
}

bool is_connected() {
    return s_state == St::Connected;
}

void set_mesh_mode(bool on, uint8_t channel) {
    lock();
    s_mesh_req_on = on;
    s_mesh_req_channel = channel;
    unlock();
}

bool mesh_mode_active() {
    return s_mesh_active;
}

bool radio_on() {
    return s_radio_on;
}

void emit_current_status(uint8_t seq) {
    const bool connected = s_pub_state == kStateConnected;
    emit_status(seq, s_pub_state, connected ? s_pub_ip : nullptr, s_pub_rssi);
}

void tick(uint32_t now_ms) {
    // 1. Drain the cross-thread request(s).
    bool do_connect = false;
    bool do_scan = false;
    uint8_t connect_seq = 0;
    uint8_t scan_seq = 0;
    char ssid[33] = {0};
    char psk[65] = {0};
    lock();
    const bool mesh_on = s_mesh_req_on;
    const uint8_t mesh_channel = s_mesh_req_channel;
    if (s_connect_req) {
        do_connect = true;
        connect_seq = s_connect_seq;
        std::memcpy(ssid, s_req_ssid, sizeof(ssid));
        std::memcpy(psk, s_req_psk, sizeof(psk));
        s_connect_req = false;
    }
    if (s_scan_req) {
        do_scan = true;
        scan_seq = s_scan_seq;
        s_scan_req = false;
    }
    unlock();

    // 1b. Mesh mode owns the radio while active: AP connect / scan requests
    // are refused upstream (cmd_dispatch answers BAD_STATE). One that slipped
    // in just before the mesh turned on still gets its answer here, so the
    // host's promise resolves.
    if (mesh_on != s_mesh_active || (mesh_on && mesh_channel != s_mesh_channel)) {
        apply_mesh_mode(mesh_on, mesh_channel, now_ms);
    }
    if (s_mesh_active || mesh_on) {
        if (do_connect) emit_status(connect_seq, kStateFailed, nullptr, 0);
        if (do_scan) {
            landlink::transport::ble::notify_evt(Opcode::WIFI_SCAN_RESULT, scan_seq,
                                                 nullptr, 0);
        }
        if (s_scan_waiting) {
            landlink::transport::ble::notify_evt(Opcode::WIFI_SCAN_RESULT,
                                                 s_scan_waiting_seq, nullptr, 0);
            s_scan_waiting = false;
        }
        // Mesh mode was asked for but did not start: keep the radio up so
        // the retry on the next tick does not cycle it.
        return;
    }

    // 2. A fresh connect request retargets and (re)starts immediately.
    if (do_connect) {
        std::strncpy(s_ssid, ssid, sizeof(s_ssid) - 1);
        s_ssid[sizeof(s_ssid) - 1] = '\0';
        std::strncpy(s_psk, psk, sizeof(s_psk) - 1);
        s_psk[sizeof(s_psk) - 1] = '\0';
        s_have_target = true;
        s_target_unproven = true;
        s_backoff_ms = 0;
        start_connect(connect_seq, now_ms);
    }

    // 3. Scan overlay. A scan never starts while a connect is settling (it
    // would disrupt it) or while another scan runs; such a request waits.
    if (do_scan) {
        if (s_scan_waiting) {
            // A newer request replaces the waiting one; answer the old one.
            landlink::transport::ble::notify_evt(Opcode::WIFI_SCAN_RESULT,
                                                 s_scan_waiting_seq, nullptr, 0);
        }
        s_scan_waiting = true;
        s_scan_waiting_seq = scan_seq;
    }
    if (s_scan_waiting && !s_scanning && s_state != St::Connecting) {
        s_scan_waiting = false;
        start_scan(s_scan_waiting_seq);
    }
    if (s_scanning) {
        poll_scan();
    }

    // 4. Connection state machine + maintain/reconnect.
    switch (s_state) {
    case St::Connecting:
        if (WiFi.status() == WL_CONNECTED) {
            on_connected();
        } else if (now_ms - s_connect_started_ms >= s_connect_limit_ms) {
            on_connect_failed(now_ms);
        }
        break;
    case St::Connected:
        if (WiFi.status() != WL_CONNECTED) {
            on_lost(now_ms);
        }
        break;
    case St::Idle:
        if (s_have_target && retry_due(now_ms)) {
            start_connect(/*unsolicited*/ 0, now_ms);
        }
        break;
    }

    // 5. Power the radio down once nothing needs it (no AP, between reconnect
    // attempts, scan done). Whatever needs it next brings it back up first.
    RadioDemand demand;
    demand.scan_pending    = s_scanning || s_scan_waiting;
    demand.connect_pending = do_connect;
    demand.associating     = s_state != St::Idle;
    demand.retry_due       = s_have_target && retry_due(now_ms);
    if (!radio_needed(demand)) radio_down();
}

} // namespace landlink::features::wifi
