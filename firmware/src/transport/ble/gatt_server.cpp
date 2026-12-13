#include "gatt_server.h"

#include <Arduino.h>
#include <NimBLEDevice.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include <esp_heap_caps.h>

#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstring>

#include "shared/protocol/tlv_tags.h"
#include "shared/util/log.h"
#include "transport/ble/link_pacing.h"
#include "transport/ble/log_gate.h"

namespace landlink::transport::ble {

namespace {
constexpr const char* kTag = "ble";

// UUIDs — keep in lock-step with protocol.yaml. The codegen produces
// uuids.ts for the web side; the firmware side mirrors them here in
// UPPER-case for NimBLE.
constexpr const char* kSvcUuid  = "4c4c0001-6c61-6e64-6c69-6e6b2d310001";
constexpr const char* kCmdUuid  = "4c4c0002-6c61-6e64-6c69-6e6b2d310001";
constexpr const char* kEvtUuid  = "4c4c0003-6c61-6e64-6c69-6e6b2d310001";
constexpr const char* kStUuid   = "4c4c0004-6c61-6e64-6c69-6e6b2d310001";
constexpr const char* kInfoUuid = "4c4c0005-6c61-6e64-6c69-6e6b2d310001";
constexpr const char* kOtaUuid  = "4c4c0006-6c61-6e64-6c69-6e6b2d310001";
constexpr const char* kLogUuid  = "4c4c0007-6c61-6e64-6c69-6e6b2d310001";
constexpr const char* kBulkUuid = "4c4c0008-6c61-6e64-6c69-6e6b2d310001";

NimBLEServer*         s_server   = nullptr;
NimBLEService*        s_service  = nullptr;
NimBLECharacteristic* s_cmd_chr  = nullptr;
NimBLECharacteristic* s_evt_chr  = nullptr;
NimBLECharacteristic* s_st_chr   = nullptr;
NimBLECharacteristic* s_info_chr = nullptr;
NimBLECharacteristic* s_ota_chr  = nullptr;
NimBLECharacteristic* s_log_chr  = nullptr;
NimBLECharacteristic* s_bulk_chr = nullptr;

CmdHandler      s_cmd_handler = nullptr;
OtaChunkHandler s_ota_handler = nullptr;
BulkHandler     s_bulk_handler = nullptr;
LinkLostHandler s_link_lost_handler = nullptr;
// Task that runs CMD write callbacks (the NimBLE host task). Lets handlers
// tell a BLE command apart from one relayed by serial or the remote relay,
// which call the same handler from their own tasks.
volatile TaskHandle_t s_cmd_task = nullptr;
EvtTap          s_evt_taps[kMaxTaps]   = {};
TapReady        s_evt_tap_ready[kMaxTaps] = {};
StateTap        s_state_taps[kMaxTaps] = {};
size_t          s_evt_tap_count   = 0;
size_t          s_state_tap_count = 0;

volatile bool s_connected = false;
volatile uint16_t s_conn_handle = 0xFFFF;

char s_info_fw[16]  = "";
char s_info_hw[48]  = "";
char s_info_tgt[33] = "";
uint32_t s_info_id  = 0;
uint8_t  s_info_pv  = 0;

uint8_t s_state_buf[2] = { 0, 0 };

// Device log stream (LOG characteristic, proto 11+). See log_gate.h.
// s_log_conn is the handle of the central with LOG notifications on.
// s_log_buf holds one formatted line; it is allocated on the first subscribe
// (PSRAM when the board has it) and never freed, so a device nobody streams
// from pays nothing. s_log_busy guards s_log_buf and s_log_rate: a second
// task (or a log call made while sending, e.g. from the BLE stack) drops its
// line instead of waiting.
std::atomic<uint16_t> s_log_conn{log_gate::kNoConn};
std::atomic<char*>    s_log_buf{nullptr};
std::atomic_flag      s_log_busy = ATOMIC_FLAG_INIT;
log_gate::RateWindow  s_log_rate;
uint32_t              s_log_dropped = 0;  // under s_log_busy
// millis() of the latest OTA chunk or BULK frame.
volatile uint32_t s_heavy_ms   = 0;
volatile bool     s_heavy_seen = false;

// Link pacing (link_pacing.h) and advertising speed. Written on the
// evt_flush task, except the connect/disconnect resets on the NimBLE host
// task.
volatile uint32_t  s_connected_ms = 0;
volatile link_pacing::Mode s_pace_mode = link_pacing::Mode::Central;
// Log the interval the phone chose, on the first pass after connecting.
volatile bool      s_pace_report  = false;
volatile uint32_t  s_adv_fast_until_ms = 0;
volatile bool      s_adv_slow = false;
// False after stop_advertising(): the slow phase must not restart it.
volatile bool      s_adv_wanted = false;

// Advertising intervals in 0.625 ms units.
constexpr uint16_t kAdvFastMin = 48;   // 30 ms
constexpr uint16_t kAdvFastMax = 96;   // 60 ms
constexpr uint16_t kAdvSlowMin = 244;  // 152.5 ms
constexpr uint16_t kAdvSlowMax = 338;  // 211.25 ms

void wake_flusher();

void mark_heavy_traffic() {
    s_heavy_ms = millis();
    const bool first = !s_heavy_seen;
    s_heavy_seen = true;
    // A relaxed link would starve the transfer: let the flusher ask for a
    // fast one now rather than on its next 1 s pass.
    if (first || s_pace_mode == link_pacing::Mode::Relaxed) wake_flusher();
}

void set_adv_speed(bool slow) {
    NimBLEAdvertising* adv = NimBLEDevice::getAdvertising();
    adv->setMinInterval(slow ? kAdvSlowMin : kAdvFastMin);
    adv->setMaxInterval(slow ? kAdvSlowMax : kAdvFastMax);
    s_adv_slow = slow;
}

// The phone's answer to a parameter request, and any change it makes on its
// own. NimBLEServer swallows BLE_GAP_EVENT_CONN_UPDATE, so a host listener
// reports it. Runs on the NimBLE host task.
ble_gap_event_listener s_gap_listener;

int on_gap_event(ble_gap_event* ev, void*) {
    if (ev->type != BLE_GAP_EVENT_CONN_UPDATE) return 0;
    ble_gap_conn_desc desc;
    if (ble_gap_conn_find(ev->conn_update.conn_handle, &desc) == 0) {
        LL_LOG_I(kTag, "link update status=%d interval %u.%02u ms latency %u",
                 ev->conn_update.status,
                 static_cast<unsigned>(desc.conn_itvl * 125 / 100),
                 static_cast<unsigned>(desc.conn_itvl * 125 % 100),
                 static_cast<unsigned>(desc.conn_latency));
    } else {
        LL_LOG_I(kTag, "link update status=%d", ev->conn_update.status);
    }
    return 0;
}

// Runs on the evt_flush task about once a second.
void pace_link(uint32_t now) {
    const uint16_t conn = s_conn_handle;
    if (!s_connected || conn == 0xFFFF) return;

    // The interval the phone chose at connect. Later changes are logged by
    // on_gap_event.
    if (s_pace_report) {
        s_pace_report = false;
        ble_gap_conn_desc desc;
        if (ble_gap_conn_find(conn, &desc) == 0) {
            LL_LOG_I(kTag, "link interval %u.%02u ms latency %u",
                     static_cast<unsigned>(desc.conn_itvl * 125 / 100),
                     static_cast<unsigned>(desc.conn_itvl * 125 % 100),
                     static_cast<unsigned>(desc.conn_latency));
        }
    }

    const link_pacing::Inputs in{
        true,
        now,
        s_connected_ms,
        s_heavy_seen,
        s_heavy_ms,
        s_state_buf[0] == static_cast<uint8_t>(FsmState::OTA),
        s_pace_mode,
    };
    const link_pacing::Action act = link_pacing::decide(in);
    if (act == link_pacing::Action::None) return;

    const bool relax = act == link_pacing::Action::RequestRelaxed;
    const link_pacing::Params& p = relax ? link_pacing::kRelaxed : link_pacing::kFast;
    ble_gap_upd_params params{};
    params.itvl_min            = p.itvl_min;
    params.itvl_max            = p.itvl_max;
    params.latency             = p.latency;
    params.supervision_timeout = p.timeout;
    params.min_ce_len          = BLE_GAP_INITIAL_CONN_MIN_CE_LEN;
    params.max_ce_len          = BLE_GAP_INITIAL_CONN_MAX_CE_LEN;
    const int rc = ble_gap_update_params(conn, &params);
    // Recorded even when the request fails or the phone declines it, so a
    // refusing phone is not asked again every second. The next change of
    // traffic asks again.
    s_pace_mode = relax ? link_pacing::Mode::Relaxed : link_pacing::Mode::Fast;
    LL_LOG_I(kTag, "link %s requested rc=%d", relax ? "relaxed" : "fast", rc);
}

// Runs on the evt_flush task about once a second.
void pace_advertising(uint32_t now) {
    NimBLEAdvertising* adv = NimBLEDevice::getAdvertising();
    if (s_connected) {
        // As before: one central at a time is served, so do not keep
        // advertising beside a connection (a slow restart below could race
        // a connect).
        if (adv->isAdvertising()) adv->stop();
        return;
    }
    if (!s_adv_wanted || s_adv_slow) return;
    if (static_cast<int32_t>(now - s_adv_fast_until_ms) < 0) return;
    adv->stop();
    set_adv_speed(true);
    if (!s_connected) adv->start();
    LL_LOG_I(kTag, "advertising slowed");
}

// Runs only on the NimBLE host task (LOG subscribe), so two allocations
// cannot race.
bool ensure_log_buf() {
    if (s_log_buf.load(std::memory_order_acquire) != nullptr) return true;
    constexpr size_t kBytes = log_gate::kLogLineMax + 1;
    void* p = heap_caps_malloc(kBytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (p == nullptr) p = heap_caps_malloc(kBytes, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (p == nullptr) return false;
    s_log_buf.store(static_cast<char*>(p), std::memory_order_release);
    return true;
}

// Sends `len` bytes of `buf` as one LOG notification. Single attempt: a log
// line is never worth waiting for. ble_gattc_notify_custom consumes the mbuf
// on success and on error.
void send_log_notify(uint16_t conn, const char* buf, size_t len) {
    os_mbuf* om = ble_hs_mbuf_from_flat(buf, static_cast<uint16_t>(len));
    if (om == nullptr) return;
    (void)ble_gattc_notify_custom(conn, s_log_chr->getHandle(), om);
}

// Host event queue (see evt_queue.h). s_evtq is touched only under
// s_evtq_mutex, which is held for memcpy-sized work and never across a send.
evtq::EvtQueue    s_evtq;
SemaphoreHandle_t s_evtq_mutex = nullptr;
TaskHandle_t      s_flush_task = nullptr;
// millis() before which the flusher waits after an EVT subscribe.
volatile uint32_t s_settle_until_ms = 0;
// Owned by the evt_flush task: the entry being sent and its EVT frame.
evtq::Entry s_flush_entry;
uint8_t     s_flush_frame[4 + evtq::kMaxPayload];

// Serializes direct sends on the EVT and STATE characteristics. notify_evt()
// and set_state() run on many tasks (lora_rx, the NimBLE host, serial_rx,
// telemetry, wifi, OTA). NimBLE's no-argument notify() sends the
// characteristic's shared value buffer without a lock, so two tasks doing
// setValue() + notify() could swap or lose frames, or realloc the buffer
// under a send. EVT frames now go out through notify(ptr, len) from the
// caller's own buffer; this lock keeps the senders from interleaving.
SemaphoreHandle_t s_send_mutex = nullptr;

class SendLock {
public:
    SendLock() : held_(s_send_mutex != nullptr &&
                       xSemaphoreTake(s_send_mutex, portMAX_DELAY) == pdTRUE) {}
    ~SendLock() { if (held_) xSemaphoreGive(s_send_mutex); }
    SendLock(const SendLock&) = delete;
    SendLock& operator=(const SendLock&) = delete;
private:
    bool held_;
};

class EvtqLock {
public:
    EvtqLock() : held_(s_evtq_mutex != nullptr &&
                       xSemaphoreTake(s_evtq_mutex, portMAX_DELAY) == pdTRUE) {}
    ~EvtqLock() { if (held_) xSemaphoreGive(s_evtq_mutex); }
    EvtqLock(const EvtqLock&) = delete;
    EvtqLock& operator=(const EvtqLock&) = delete;
    bool held() const { return held_; }
private:
    bool held_;
};

void wake_flusher() {
    const TaskHandle_t t = s_flush_task;
    if (t != nullptr) xTaskNotifyGive(t);
}

size_t rewind_evtq() {
    EvtqLock lock;
    return lock.held() ? s_evtq.rewind() : 0;
}

bool ble_evt_ready() {
    return s_connected && s_conn_handle != 0xFFFF && s_evt_chr != nullptr &&
           s_evt_chr->getSubscribedCount() > 0;
}

bool any_tap_ready() {
    for (size_t i = 0; i < s_evt_tap_count; ++i) {
        if (s_evt_tap_ready[i] != nullptr && s_evt_tap_ready[i]()) return true;
    }
    return false;
}

bool host_ready() { return ble_evt_ready() || any_tap_ready(); }

// WHY: NimBLECharacteristic::notify() drops the frame silently when the mbuf
// pool is full. Go to the host API so we can see the failure and retry;
// ble_gattc_notify_custom consumes the mbuf on success and error. Blocks up
// to ~200 ms, so never call it from the NimBLE host task.
bool notify_custom_retry(NimBLECharacteristic* chr,
                         const uint8_t* data, size_t len) {
    const uint16_t conn = s_conn_handle;
    if (chr == nullptr || !s_connected || conn == 0xFFFF ||
        chr->getSubscribedCount() == 0) {
        return false;
    }
    for (int attempt = 0; attempt < 40; ++attempt) {
        os_mbuf* om = ble_hs_mbuf_from_flat(data, static_cast<uint16_t>(len));
        if (om != nullptr) {
            const int rc = ble_gattc_notify_custom(conn, chr->getHandle(), om);
            if (rc == 0) return true;
            if (rc != BLE_HS_ENOMEM) return false;
        }
        vTaskDelay(pdMS_TO_TICKS(5));
    }
    return false;
}

// Send s_flush_entry to every listening host. Delivered means: BLE took it
// when BLE is listening (via = Ble), otherwise at least one ready tap took it
// (via = Tap).
bool deliver_flush_entry(uint32_t now, evtq::Via& via) {
    const size_t n = evtq::build_wire_payload(
        s_flush_entry, now, s_flush_frame + 4, sizeof(s_flush_frame) - 4);
    if (n == 0) return false;
    s_flush_frame[0] = s_flush_entry.op;
    s_flush_frame[1] = 0;  // unsolicited event
    s_flush_frame[2] = static_cast<uint8_t>(n & 0xff);
    s_flush_frame[3] = static_cast<uint8_t>((n >> 8) & 0xff);

    const bool ble_ready = ble_evt_ready();
    const bool ble_ok = ble_ready &&
        notify_custom_retry(s_evt_chr, s_flush_frame, 4 + n);
    bool tap_ok = false;
    for (size_t i = 0; i < s_evt_tap_count; ++i) {
        const bool ready = s_evt_tap_ready[i] != nullptr && s_evt_tap_ready[i]();
        s_evt_taps[i](static_cast<Opcode>(s_flush_entry.op), 0,
                      s_flush_frame + 4, n);
        tap_ok = tap_ok || ready;
    }
    via = ble_ready ? evtq::Via::Ble : evtq::Via::Tap;
    return ble_ready ? ble_ok : tap_ok;
}

[[noreturn]] void evt_flush_task(void*) {
    for (;;) {
        (void)ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(evtq::kFlushPollMs));
        pace_link(millis());
        pace_advertising(millis());
        {
            EvtqLock lock;
            if (lock.held()) (void)s_evtq.reap(millis());
        }
        if (!host_ready()) continue;

        // Give a freshly subscribed host a moment before the replay burst.
        const int32_t wait = static_cast<int32_t>(s_settle_until_ms - millis());
        if (wait > 0 && wait <= static_cast<int32_t>(evtq::kFlushSettleMs)) {
            vTaskDelay(pdMS_TO_TICKS(static_cast<uint32_t>(wait)));
        }

        size_t sent = 0;
        while (host_ready()) {
            evtq::Peeked tok;
            {
                EvtqLock lock;
                if (!lock.held() || !s_evtq.peek_unsent(s_flush_entry, tok)) break;
            }
            evtq::Via via = evtq::Via::Ble;
            if (!deliver_flush_entry(millis(), via)) break;  // retried on the next wake
            EvtqLock lock;
            // False when the link dropped mid-send (rewind bumped the epoch):
            // the entry stays unsent and goes out again after reconnecting.
            if (lock.held() && s_evtq.mark_sent(tok, millis(), via)) ++sent;
        }
        if (sent > 1) {
            LL_LOG_I(kTag, "evtq flushed %u", static_cast<unsigned>(sent));
        }
    }
}

// Pack the INFO blob:
//   [proto_version][node_id LE(4)][fw_len][fw][hw_len][hw][target_len][target]
// The target field was appended in proto 3; older parsers stop after hw.
size_t pack_info(uint8_t* buf, size_t cap) {
    const size_t fw_len  = std::strlen(s_info_fw);
    const size_t hw_len  = std::strlen(s_info_hw);
    const size_t tgt_len = std::strlen(s_info_tgt);
    const size_t total = 1 + 4 + 1 + fw_len + 1 + hw_len + 1 + tgt_len;
    if (cap < total) return 0;
    size_t pos = 0;
    buf[pos++] = s_info_pv;
    buf[pos++] = static_cast<uint8_t>(s_info_id & 0xff);
    buf[pos++] = static_cast<uint8_t>((s_info_id >> 8) & 0xff);
    buf[pos++] = static_cast<uint8_t>((s_info_id >> 16) & 0xff);
    buf[pos++] = static_cast<uint8_t>((s_info_id >> 24) & 0xff);
    buf[pos++] = static_cast<uint8_t>(fw_len);
    std::memcpy(buf + pos, s_info_fw, fw_len);  pos += fw_len;
    buf[pos++] = static_cast<uint8_t>(hw_len);
    std::memcpy(buf + pos, s_info_hw, hw_len);  pos += hw_len;
    buf[pos++] = static_cast<uint8_t>(tgt_len);
    std::memcpy(buf + pos, s_info_tgt, tgt_len); pos += tgt_len;
    return pos;
}

bool send_frame(NimBLECharacteristic* chr,
                Opcode op, uint8_t seq,
                const uint8_t* payload, size_t payload_len) {
    if (!chr) return false;
    uint8_t frame[4 + 240];
    if (payload_len > sizeof(frame) - 4) return false;
    frame[0] = static_cast<uint8_t>(op);
    frame[1] = seq;
    frame[2] = payload_len & 0xff;
    frame[3] = (payload_len >> 8) & 0xff;
    std::memcpy(frame + 4, payload, payload_len);
    SendLock lock;
    chr->notify(frame, 4 + payload_len);
    return true;
}

class ServerCb : public NimBLEServerCallbacks {
    void onConnect(NimBLEServer*, ble_gap_conn_desc* desc) override {
        s_connected_ms = millis();
        s_pace_mode    = link_pacing::Mode::Central;
        s_pace_report  = true;
        s_connected = true;
        if (desc != nullptr) s_conn_handle = desc->conn_handle;
        LL_LOG_I(kTag, "connected");
    }
    void onDisconnect(NimBLEServer*) override {
        s_connected = false;
        s_conn_handle = 0xFFFF;
        s_pace_mode = link_pacing::Mode::Central;
        const size_t rewound = rewind_evtq();
        LL_LOG_I(kTag, "disconnected (evtq rewound %u)",
                 static_cast<unsigned>(rewound));
        if (s_link_lost_handler) s_link_lost_handler();
        // Advertising was stopped on purpose (power off): stay dark.
        if (!s_adv_wanted) return;
        // Fast advertising again so the phone finds the device quickly.
        set_adv_speed(false);
        s_adv_fast_until_ms = millis() + kFastAdvMs;
        NimBLEDevice::startAdvertising();
    }
    // NimBLE calls this right after the overload above. With two centrals
    // allowed, only the one that had the log stream on clears it.
    void onDisconnect(NimBLEServer*, ble_gap_conn_desc* desc) override {
        if (desc == nullptr) return;
        uint16_t expected = desc->conn_handle;
        (void)s_log_conn.compare_exchange_strong(expected, log_gate::kNoConn);
    }
};

class CmdCb : public NimBLECharacteristicCallbacks {
    void onWrite(NimBLECharacteristic* chr) override {
        const std::string v = chr->getValue();
        if (v.size() < 4) return;
        const uint8_t* p   = reinterpret_cast<const uint8_t*>(v.data());
        const Opcode   op  = static_cast<Opcode>(p[0]);
        const uint8_t  seq = p[1];
        const uint16_t len = p[2] | (static_cast<uint16_t>(p[3]) << 8);
        if (v.size() < 4 + len) return;

        s_cmd_task = xTaskGetCurrentTaskHandle();
        bool handled = false;
        if (s_cmd_handler) handled = s_cmd_handler(op, seq, p + 4, len);
        if (!handled) {
            const uint8_t err_payload[3] = {
                static_cast<uint8_t>(proto::TlvTag::ERR_CODE), 0x01,
                static_cast<uint8_t>(proto::ErrorCode::BAD_ARG)
            };
            send_frame(s_evt_chr, Opcode::ERROR, seq,
                       err_payload, sizeof(err_payload));
        }
    }
};

class EvtCb : public NimBLECharacteristicCallbacks {
    // Runs on the NimBLE host task: only flag and wake, the flusher sends.
    void onSubscribe(NimBLECharacteristic*, ble_gap_conn_desc*,
                     uint16_t sub_value) override {
        if ((sub_value & 0x0001) != 0) {
            s_settle_until_ms = millis() + evtq::kFlushSettleMs;
            wake_flusher();
        } else if (sub_value == 0) {
            (void)rewind_evtq();
        }
    }
};

class OtaCb : public NimBLECharacteristicCallbacks {
    void onWrite(NimBLECharacteristic* chr) override {
        mark_heavy_traffic();
        if (!s_ota_handler) return;
        const std::string v = chr->getValue();
        s_ota_handler(reinterpret_cast<const uint8_t*>(v.data()), v.size());
    }
};

class BulkCb : public NimBLECharacteristicCallbacks {
    void onWrite(NimBLECharacteristic* chr) override {
        mark_heavy_traffic();
        if (!s_bulk_handler) return;
        const std::string v = chr->getValue();
        s_bulk_handler(reinterpret_cast<const uint8_t*>(v.data()), v.size());
    }
};

class InfoCb : public NimBLECharacteristicCallbacks {
    void onRead(NimBLECharacteristic* chr) override {
        uint8_t buf[kInfoMaxBytes] = { 0 };
        const size_t pos = pack_info(buf, sizeof(buf));
        chr->setValue(buf, pos);
    }
};

class LogCb : public NimBLECharacteristicCallbacks {
    // Runs on the NimBLE host task.
    void onSubscribe(NimBLECharacteristic*, ble_gap_conn_desc* desc,
                     uint16_t sub_value) override {
        if (desc == nullptr) return;
        if ((sub_value & 0x0001) != 0) {
            if (!ensure_log_buf()) {
                LL_LOG_W(kTag, "log stream: no memory");
                return;
            }
            s_log_conn.store(desc->conn_handle);
            // First line on the stream: tells the app what it is reading.
            LL_LOG_I(kTag, "log stream on (fw %s, proto %u, mtu %u, heap %u)",
                     s_info_fw, static_cast<unsigned>(s_info_pv),
                     static_cast<unsigned>(s_server ? s_server->getPeerMTU(desc->conn_handle) : 0),
                     static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)));
        } else if (sub_value == 0) {
            uint16_t expected = desc->conn_handle;
            (void)s_log_conn.compare_exchange_strong(expected, log_gate::kNoConn);
        }
    }
};

ServerCb s_server_cb;
CmdCb    s_cmd_cb;
EvtCb    s_evt_cb;
OtaCb    s_ota_cb;
BulkCb   s_bulk_cb;
InfoCb   s_info_cb;
LogCb    s_log_cb;

} // namespace

bool init(uint32_t node_id) {
    s_info_id = node_id;
    if (s_evtq_mutex == nullptr) s_evtq_mutex = xSemaphoreCreateMutex();
    if (s_send_mutex == nullptr) s_send_mutex = xSemaphoreCreateMutex();

    char name[32];
    std::snprintf(name, sizeof(name), "Landlink-%04X",
                  static_cast<unsigned>(node_id & 0xFFFF));

    NimBLEDevice::init(name);
    (void)ble_gap_event_listener_register(&s_gap_listener, on_gap_event, nullptr);
    NimBLEDevice::setPower(ESP_PWR_LVL_P9);
    NimBLEDevice::setMTU(247);

    s_server = NimBLEDevice::createServer();
    s_server->setCallbacks(&s_server_cb);

    s_service = s_server->createService(kSvcUuid);

    s_cmd_chr  = s_service->createCharacteristic(kCmdUuid,  NIMBLE_PROPERTY::WRITE);
    s_cmd_chr->setCallbacks(&s_cmd_cb);

    s_evt_chr  = s_service->createCharacteristic(kEvtUuid,  NIMBLE_PROPERTY::NOTIFY);
    s_evt_chr->setCallbacks(&s_evt_cb);
    s_st_chr   = s_service->createCharacteristic(kStUuid,
        NIMBLE_PROPERTY::READ | NIMBLE_PROPERTY::NOTIFY);
    s_st_chr->setValue(s_state_buf, sizeof(s_state_buf));

    s_info_chr = s_service->createCharacteristic(kInfoUuid, NIMBLE_PROPERTY::READ);
    s_info_chr->setCallbacks(&s_info_cb);

    s_ota_chr  = s_service->createCharacteristic(kOtaUuid,
        NIMBLE_PROPERTY::WRITE_NR);
    s_ota_chr->setCallbacks(&s_ota_cb);

    s_log_chr  = s_service->createCharacteristic(kLogUuid,  NIMBLE_PROPERTY::NOTIFY);
    s_log_chr->setCallbacks(&s_log_cb);

    s_bulk_chr = s_service->createCharacteristic(kBulkUuid,
        NIMBLE_PROPERTY::WRITE_NR | NIMBLE_PROPERTY::NOTIFY);
    s_bulk_chr->setCallbacks(&s_bulk_cb);

    s_service->start();
    LL_LOG_I(kTag, "GATT ready, adv name=%s", name);
    return true;
}

bool start_advertising() {
    NimBLEAdvertising* adv = NimBLEDevice::getAdvertising();
    adv->addServiceUUID(kSvcUuid);
    adv->setScanResponse(true);
    set_adv_speed(false);
    s_adv_fast_until_ms = millis() + kFastAdvMs;
    s_adv_wanted = true;
    return adv->start();
}

void stop_advertising() {
    s_adv_wanted = false;
    NimBLEDevice::getAdvertising()->stop();
}

bool notify_evt(Opcode op, uint8_t seq,
                const uint8_t* payload, size_t payload_len) {
    const bool ok = send_frame(s_evt_chr, op, seq, payload, payload_len);
    // Mirror to the other transports (remote relay, serial link).
    for (size_t i = 0; i < s_evt_tap_count; ++i) {
        s_evt_taps[i](op, seq, payload, payload_len);
    }
    return ok;
}

bool notify_evt_queued(Opcode op, EvtClass cls,
                       const uint8_t* payload, size_t payload_len) {
    evtq::PushResult r = evtq::PushResult::Rejected;
    uint32_t dropped = 0;
    {
        EvtqLock lock;
        if (!lock.held()) return false;
        r = s_evtq.push(static_cast<uint8_t>(op), cls, payload, payload_len,
                        millis());
        dropped = s_evtq.dropped();
    }
    if (r == evtq::PushResult::Rejected) {
        LL_LOG_W(kTag, "evtq reject op=0x%02x len=%u",
                 static_cast<unsigned>(op), static_cast<unsigned>(payload_len));
        return false;
    }
    if (r == evtq::PushResult::QueuedEvicted) {
        LL_LOG_W(kTag, "evtq full, evicted oldest (dropped=%u)",
                 static_cast<unsigned>(dropped));
    }
    wake_flusher();
    return true;
}

void start_evt_flusher() {
    if (s_flush_task != nullptr || s_evtq_mutex == nullptr) return;
    TaskHandle_t t = nullptr;
    // Below lora_rx (7) and wifi (2 on core 0, same priority: round robin).
    xTaskCreatePinnedToCore(evt_flush_task, "evt_flush", 4096, nullptr, 2, &t, 0);
    s_flush_task = t;
    wake_flusher();  // events queued during boot
}

void kick_evt_queue() { wake_flusher(); }

void evt_link_lost() {
    const size_t n = rewind_evtq();
    if (n > 0) LL_LOG_I(kTag, "evtq rewound %u", static_cast<unsigned>(n));
    wake_flusher();
}

void confirm_evt_tap_delivery(uint32_t sent_before_ms) {
    EvtqLock lock;
    if (lock.held()) (void)s_evtq.confirm_tap_before(sent_before_ms);
}

void set_state(FsmState state, uint8_t flags) {
    {
        SendLock lock;
        s_state_buf[0] = static_cast<uint8_t>(state);
        s_state_buf[1] = flags;
        if (s_st_chr) {
            // STATE is readable, so its stored value is updated too.
            s_st_chr->setValue(s_state_buf, sizeof(s_state_buf));
            s_st_chr->notify(s_state_buf, sizeof(s_state_buf));
        }
    }
    for (size_t i = 0; i < s_state_tap_count; ++i) {
        s_state_taps[i](state, flags);
    }
}

size_t get_info(uint8_t* buf, size_t cap) {
    return pack_info(buf, cap);
}

size_t get_state(uint8_t* buf, size_t cap) {
    if (buf == nullptr || cap < sizeof(s_state_buf)) return 0;
    buf[0] = s_state_buf[0];
    buf[1] = s_state_buf[1];
    return sizeof(s_state_buf);
}

bool add_evt_tap(EvtTap tap, TapReady ready) {
    if (tap == nullptr || s_evt_tap_count >= kMaxTaps) return false;
    s_evt_taps[s_evt_tap_count] = tap;
    s_evt_tap_ready[s_evt_tap_count] = ready;
    ++s_evt_tap_count;  // publish after the slot is filled
    return true;
}

bool add_state_tap(StateTap tap) {
    if (tap == nullptr || s_state_tap_count >= kMaxTaps) return false;
    s_state_taps[s_state_tap_count] = tap;
    ++s_state_tap_count;
    return true;
}

void set_info(const char* firmware_version, const char* hardware_rev,
              const char* firmware_target,
              uint32_t node_id, uint8_t proto_version) {
    std::strncpy(s_info_fw,  firmware_version, sizeof(s_info_fw) - 1);
    std::strncpy(s_info_hw,  hardware_rev,     sizeof(s_info_hw) - 1);
    std::strncpy(s_info_tgt, firmware_target,  sizeof(s_info_tgt) - 1);
    s_info_id = node_id;
    s_info_pv = proto_version;
}

void set_cmd_handler(CmdHandler h)      { s_cmd_handler = h; }
void set_bulk_handler(BulkHandler h)    { s_bulk_handler = h; }

bool notify_bulk(const uint8_t* data, size_t len) {
    if (data == nullptr || len == 0) return false;
    mark_heavy_traffic();
    return notify_custom_retry(s_bulk_chr, data, len);
}

uint16_t peer_mtu() {
    const uint16_t conn = s_conn_handle;
    if (s_server == nullptr || !s_connected || conn == 0xFFFF) return 23;
    const uint16_t mtu = s_server->getPeerMTU(conn);
    return mtu < 23 ? 23 : mtu;
}
void set_ota_chunk_handler(OtaChunkHandler h) { s_ota_handler = h; }
void set_link_lost_handler(LinkLostHandler h) { s_link_lost_handler = h; }

bool cmd_from_ble() {
    const TaskHandle_t t = s_cmd_task;
    return t != nullptr && xTaskGetCurrentTaskHandle() == t;
}

bool is_connected() { return s_connected; }

LinkInfo link_info() {
    LinkInfo info;
    info.adv_slow = s_adv_slow;
    const uint16_t conn = s_conn_handle;
    if (!s_connected || conn == 0xFFFF) return info;
    info.connected = true;
    switch (s_pace_mode) {
    case link_pacing::Mode::Central: info.pace = "central"; break;
    case link_pacing::Mode::Relaxed: info.pace = "relaxed"; break;
    case link_pacing::Mode::Fast:    info.pace = "fast";    break;
    }
    ble_gap_conn_desc desc;
    if (ble_gap_conn_find(conn, &desc) == 0) {
        info.interval_ms = static_cast<uint16_t>(desc.conn_itvl * 5 / 4);
        info.latency     = desc.conn_latency;
    }
    return info;
}

void disconnect() {
    const uint16_t conn = s_conn_handle;
    if (s_server == nullptr || !s_connected || conn == 0xFFFF) return;
    s_server->disconnect(conn);
}

bool evt_subscribed() {
    return s_evt_chr != nullptr && s_evt_chr->getSubscribedCount() > 0;
}

bool log_subscribed() {
    return s_log_conn.load(std::memory_order_relaxed) != log_gate::kNoConn &&
           s_log_buf.load(std::memory_order_relaxed) != nullptr;
}

void write_logf(char level, const char* tag, const char* fmt, ...) {
    if (fmt == nullptr || xPortInIsrContext()) return;
    const uint16_t conn = s_log_conn.load(std::memory_order_relaxed);
    char* const buf = s_log_buf.load(std::memory_order_acquire);
    if (conn == log_gate::kNoConn || buf == nullptr ||
        s_log_chr == nullptr || s_server == nullptr) {
        return;
    }
    const uint16_t mtu = s_server->getPeerMTU(conn);
    const uint32_t now = millis();
    const log_gate::Inputs in{
        conn,
        mtu,
        s_state_buf[0] == static_cast<uint8_t>(FsmState::OTA),
        s_heavy_seen,
        s_heavy_ms,
        now,
        os_msys_num_free(),
    };
    // Also the recursion guard: a log call made while this one sends (the
    // BLE stack, a lower priority task preempted mid-line) returns here.
    if (s_log_busy.test_and_set(std::memory_order_acquire)) return;
    if (!log_gate::may_send(in) ||
        !log_gate::take(s_log_rate, now, log_gate::kMaxLinesPerSec)) {
        ++s_log_dropped;
        s_log_busy.clear(std::memory_order_release);
        return;
    }
    const size_t cap = log_gate::payload_cap(mtu);

    // Lines lost since the last one that went out: say so once, ahead of
    // this line. The notice does not count against the rate limit.
    if (s_log_dropped > 0) {
        const int n = std::snprintf(buf, cap + 1, "[W][log] dropped %u lines",
                                    static_cast<unsigned>(s_log_dropped));
        if (n > 0) {
            send_log_notify(conn, buf, static_cast<size_t>(n) < cap ? static_cast<size_t>(n) : cap);
        }
        s_log_dropped = 0;
    }

    int head = std::snprintf(buf, cap + 1, "[%c][%s] ", level, tag ? tag : "?");
    if (head < 0) head = 0;
    size_t len = static_cast<size_t>(head) < cap ? static_cast<size_t>(head) : cap;
    if (len < cap) {
        va_list ap;
        va_start(ap, fmt);
        const int body = std::vsnprintf(buf + len, cap + 1 - len, fmt, ap);
        va_end(ap);
        if (body > 0) len += static_cast<size_t>(body);
        if (len > cap) len = cap;
    }
    while (len > 0 && (buf[len - 1] == '\n' || buf[len - 1] == '\r')) --len;
    len = log_gate::utf8_clamp(buf, len);
    if (len > 0) send_log_notify(conn, buf, len);
    s_log_busy.clear(std::memory_order_release);
}

} // namespace landlink::transport::ble
