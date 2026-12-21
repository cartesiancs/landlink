#include "serial_link.h"

#include <Arduino.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/stream_buffer.h>
#include <freertos/task.h>

#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstring>

#include "shared/protocol/opcodes.h"
#include "shared/protocol/tlv_tags.h"
#include "shared/protocol/serial_frame.h"
#include "shared/util/log.h"
#include "transport/serial/host_listen.h"
#include "transport/serial/host_presence.h"

// Boards whose Serial is the native USB Serial/JTAG controller (HWCDC).
#if defined(ARDUINO_USB_MODE) && ARDUINO_USB_MODE && \
    defined(ARDUINO_USB_CDC_ON_BOOT) && ARDUINO_USB_CDC_ON_BOOT
#define LL_SERIAL_NATIVE_USB 1
#else
#define LL_SERIAL_NATIVE_USB 0
#endif

namespace landlink::transport::serial_link {

namespace {

namespace sf = landlink::proto::serial_frame;
using landlink::proto::FsmState;
using landlink::proto::Opcode;

constexpr const char* kTag = "serial";

// Landlink EVT/CMD frame header inside a serial payload: [op][seq][len LE].
constexpr size_t kLlHeaderLen = 4;

// RX task. The stack matches the NimBLE host task (8 KB, see platformio.ini)
// plus headroom, because CMD handlers run on it exactly as they run on the
// NimBLE host task for BLE writes (CHANNEL_SET needs the deep stack).
constexpr uint32_t   kRxStack      = 10240;
constexpr UBaseType_t kRxPriority  = 3;
constexpr BaseType_t kRxCore       = 0;
constexpr uint32_t   kRxIdleMs     = 5;

// How long a writer waits for the TX mutex, and on native USB for room in the
// TX stream. Log lines give up quickly (they are dropped); protocol frames
// wait longer.
constexpr TickType_t kFrameWait = pdMS_TO_TICKS(500);
constexpr TickType_t kLogWait   = pdMS_TO_TICKS(50);

#if LL_SERIAL_NATIVE_USB
// WHY: Arduino-ESP32 2.0.x HWCDC::write() flushes the USB TX FIFO from the
// calling task while the HWCDC interrupt, on the core that ran
// Serial.begin(), copies buffered bytes into that FIFO. A write from the
// other core can flush the FIFO in the middle of that copy, and the
// interrupt drops the rest of its 64-byte chunk without checking. Measured
// 2026-12-14 on a XIAO ESP32-S3: 9 of 600 command answers arrived cut short,
// 1 of 600 once every writer ran on the interrupt's core. So writers queue
// whole frames here and one TX task on the interrupt's core is the only
// caller of Serial.write().
constexpr size_t      kTxStreamBytes = 4096;
constexpr size_t      kTxChunk       = 256;
constexpr uint32_t    kTxStack       = 3072;
constexpr UBaseType_t kTxPriority    = 4;
StreamBufferHandle_t  s_tx_stream    = nullptr;
#endif

transport::ble::CmdHandler s_handler = nullptr;
SemaphoreHandle_t          s_tx_mutex = nullptr;
TaskHandle_t               s_rx_task  = nullptr;
std::atomic<bool>          s_active{false};
std::atomic<uint32_t>      s_last_rx_ms{0};
// Client authentication (proto 15), per host session like a BLE link. The
// epoch changes whenever the session starts, ends or the host probes the
// port again (INFO_REQ), which also drops the auth: a reopened port proves
// itself afresh. s_auth is the client slot, -1 until AUTH_* passes.
std::atomic<uint32_t>      s_epoch{1};
std::atomic<int8_t>        s_auth{-1};
// Whether the session's host reads EVT frames; gates queued events.
listen::HostListen         s_listen;
// Native USB link gaps vs. a host that left. Only touched by the RX task.
presence::HostPresence     s_presence;

// A host frame confirms queued events written at least this long before it,
// so the host had time to read them off the port.
constexpr uint32_t kTapConfirmMarginMs = 1000;

// Shared TX frame buffer, guarded by s_tx_mutex. Static so tap callers
// (often small-stack tasks) do not need a 1 KB stack buffer.
uint8_t s_tx_buf[sf::kMaxFrameLen + 1];

void on_rx_frame(uint8_t chan, const uint8_t* payload, size_t len, void* ctx);

// Only touched by the RX task.
sf::Parser s_parser(&on_rx_frame, nullptr);

// Native USB Serial/JTAG (HWCDC) reports whether USB start-of-frames arrive.
// The raw signal also drops for a moment while the host stays attached (see
// host_presence.h), so it only holds queued events back; the RX task ends the
// session once it stays down. It cannot see the host closing the port, which
// falls back to the keepalive timeout. USB-UART bridges expose nothing.
bool link_up() {
#if LL_SERIAL_NATIVE_USB
    return HWCDC::isPlugged();
#else
    return true;
#endif
}

bool tx_lock(TickType_t wait) {
    if (s_tx_mutex == nullptr) return false;
    if (xPortInIsrContext()) return false;
    // A write that logs while holding the lock would corrupt the shared
    // buffer (and a plain mutex would deadlock). Drop the nested write.
    if (xSemaphoreGetMutexHolder(s_tx_mutex) == xTaskGetCurrentTaskHandle()) {
        return false;
    }
    return xSemaphoreTake(s_tx_mutex, wait) == pdTRUE;
}

void tx_unlock() { xSemaphoreGive(s_tx_mutex); }

// Push one encoded frame to the port. Caller holds the TX lock. On native
// USB the whole frame is queued for the TX task, or dropped if no room
// frees up within `wait`; a frame is never cut short.
void port_write(const uint8_t* frame, size_t n, TickType_t wait) {
#if LL_SERIAL_NATIVE_USB
    if (s_tx_stream == nullptr) return;
    const TickType_t start = xTaskGetTickCount();
    while (xStreamBufferSpacesAvailable(s_tx_stream) < n) {
        if (xTaskGetTickCount() - start >= wait) return;
        vTaskDelay(1);
    }
    // Writers are serialized by the TX lock, so this cannot come up short.
    (void)xStreamBufferSend(s_tx_stream, frame, n, 0);
#else
    (void)wait;
    Serial.write(frame, n);
#endif
}

// Frame the payload already written at s_tx_buf + kHeaderLen and push it to
// the port. Caller holds the TX lock.
void tx_send_locked(uint8_t chan, size_t payload_len, TickType_t wait) {
    const size_t n = sf::encode_in_place(chan, s_tx_buf, payload_len,
                                         sizeof(s_tx_buf));
    if (n > 0) port_write(s_tx_buf, n, wait);
}

void send_frame(uint8_t chan, const uint8_t* payload, size_t len) {
    if (len > sf::kMaxPayload || (len > 0 && payload == nullptr)) return;
    if (!tx_lock(kFrameWait)) return;
    if (len > 0) std::memcpy(s_tx_buf + sf::kHeaderLen, payload, len);
    tx_send_locked(chan, len, kFrameWait);
    tx_unlock();
}

// EVT payload is the full Landlink frame, byte-identical to the BLE EVT
// notify value: [opcode][seq][len LE][payload].
void send_evt(Opcode op, uint8_t seq, const uint8_t* payload, size_t len) {
    if (len > sf::kMaxPayload - kLlHeaderLen) return;
    if (len > 0 && payload == nullptr) return;
    if (!tx_lock(kFrameWait)) return;
    uint8_t* f = s_tx_buf + sf::kHeaderLen;
    f[0] = static_cast<uint8_t>(op);
    f[1] = seq;
    f[2] = static_cast<uint8_t>(len & 0xff);
    f[3] = static_cast<uint8_t>((len >> 8) & 0xff);
    if (len > 0) std::memcpy(f + kLlHeaderLen, payload, len);
    tx_send_locked(sf::chan::kEvt, kLlHeaderLen + len, kFrameWait);
    tx_unlock();
}

void send_state_now() {
    uint8_t st[2];
    if (transport::ble::get_state(st, sizeof(st)) == sizeof(st)) {
        send_frame(sf::chan::kState, st, sizeof(st));
    }
}

void send_info() {
    uint8_t info[transport::ble::kInfoMaxBytes];
    const size_t n = transport::ble::get_info(info, sizeof(info));
    if (n > 0) send_frame(sf::chan::kInfoResp, info, n);
}

void restart_auth() {
    s_auth.store(-1);
    s_epoch.fetch_add(1);
}

// BLE taps: mirror every EVT / STATE emission while a host session is open.
// EVTs only once the session's client has authenticated; STATE always (it
// is readable over BLE without auth too).
void on_evt(Opcode op, uint8_t seq, const uint8_t* payload, size_t len) {
    if (!is_active() || s_auth.load() < 0) return;
    send_evt(op, seq, payload, len);
}

void on_state(FsmState state, uint8_t flags) {
    if (!is_active()) return;
    const uint8_t st[2] = { static_cast<uint8_t>(state), flags };
    send_frame(sf::chan::kState, st, sizeof(st));
}

// Any valid host frame opens or refreshes the session. On open, push the
// current STATE since serial has no equivalent of reading the STATE
// characteristic.
void touch_session() {
    const bool was_active = is_active();
    s_last_rx_ms.store(millis());
    s_active.store(true);
    if (!was_active) {
        restart_auth();
        s_listen.session_started();
        send_state_now();
        LL_LOG_I(kTag, "host session started");
    }
}

// Release, rewind or confirm queued events (ble::notify_evt_queued) based on
// what the host just sent. See host_listen.h.
void note_host_frame(uint8_t chan) {
    switch (s_listen.on_frame(chan)) {
    case listen::Action::Kick:
        transport::ble::kick_evt_queue();
        break;
    case listen::Action::Rewind:
        LL_LOG_I(kTag, "host restarted on an open session");
        transport::ble::evt_link_lost();
        break;
    case listen::Action::Confirm:
        transport::ble::confirm_evt_tap_delivery(millis() - kTapConfirmMarginMs);
        break;
    case listen::Action::None:
        break;
    }
}

void handle_cmd_frame(const uint8_t* p, size_t len) {
    if (len < kLlHeaderLen) return;
    const Opcode   op   = static_cast<Opcode>(p[0]);
    const uint8_t  seq  = p[1];
    const uint16_t plen = static_cast<uint16_t>(
        p[2] | (static_cast<uint16_t>(p[3]) << 8));
    if (len < kLlHeaderLen + plen) return;

    bool handled = false;
    if (s_handler != nullptr) handled = s_handler(op, seq, p + kLlHeaderLen, plen);
    if (!handled) {
        // Same generic reply the BLE CMD path sends for an unknown opcode.
        // Serial only: the BLE path answers its own unknown opcodes.
        const uint8_t err_payload[3] = {
            static_cast<uint8_t>(proto::TlvTag::ERR_CODE), 0x01,
            static_cast<uint8_t>(proto::ErrorCode::BAD_ARG) };
        send_evt(Opcode::ERROR, seq, err_payload, sizeof(err_payload));
    }
}

void on_rx_frame(uint8_t chan, const uint8_t* payload, size_t len, void*) {
    touch_session();
    note_host_frame(chan);
    switch (chan) {
    case sf::chan::kCmd:
        handle_cmd_frame(payload, len);
        break;
    case sf::chan::kInfoReq:
        // The app probes with INFO_REQ each time it opens the port: whoever
        // holds it now has to authenticate again.
        restart_auth();
        send_info();
        break;
    case sf::chan::kKeepalive:
    default:
        // KEEPALIVE only refreshes the session. Device-to-host channels and
        // unknown channels arriving here are ignored.
        break;
    }
}

void end_session(const char* why) {
    s_active.store(false);
    restart_auth();
    s_listen.session_ended();
    s_parser.reset();
    // Queued events the host never confirmed are sent again.
    transport::ble::evt_link_lost();
    LL_LOG_I(kTag, "host session ended (%s)", why);
}

// Momentary link gaps are routine on native USB (about one a minute on the
// XIAO), so they are summarized: the first one after boot, then at most one
// line per kGapReportMs. RX task only.
constexpr uint32_t kGapReportMs = 10UL * 60UL * 1000UL;
uint32_t s_gap_count       = 0;
uint32_t s_gap_longest_ms  = 0;
uint32_t s_gap_reported_ms = 0;  // 0: nothing reported yet

void note_gap(uint32_t now, uint32_t gap_ms) {
    ++s_gap_count;
    if (gap_ms > s_gap_longest_ms) s_gap_longest_ms = gap_ms;
    if (s_gap_reported_ms != 0 && now - s_gap_reported_ms < kGapReportMs) return;
    LL_LOG_I(kTag, "usb link gaps: %u, longest %u ms (session kept)",
             static_cast<unsigned>(s_gap_count),
             static_cast<unsigned>(s_gap_longest_ms));
    s_gap_count       = 0;
    s_gap_longest_ms  = 0;
    s_gap_reported_ms = now | 1u;
}

// RX task, between reads: track the USB link and end the session on the
// keepalive timeout or once the host has really gone.
void poll_session() {
    const uint32_t now = millis();
    const presence::Event ev = s_presence.update(link_up(), now);
    if (!s_active.load()) return;
    if (now - s_last_rx_ms.load(std::memory_order_relaxed) >= kSessionTimeoutMs) {
        end_session("keepalive timeout");
        return;
    }
    if (s_presence.gone()) {
        end_session("usb host gone");
        return;
    }
    if (ev == presence::Event::GapEnded) {
        // Queued events held during the gap go out now.
        if (s_listen.listening()) transport::ble::kick_evt_queue();
        note_gap(now, s_presence.last_gap_ms());
    }
}

[[noreturn]] void rx_task(void*) {
    uint8_t rx[256];
    for (;;) {
        const int avail = Serial.available();
        if (avail > 0) {
            const size_t want = static_cast<size_t>(avail) < sizeof(rx)
                ? static_cast<size_t>(avail) : sizeof(rx);
            const size_t n = Serial.read(rx, want);
            s_parser.feed(rx, n);
            vTaskDelay(1);
            continue;
        }
        poll_session();
        vTaskDelay(pdMS_TO_TICKS(kRxIdleMs));
    }
}

#if LL_SERIAL_NATIVE_USB
// The only caller of Serial.write() while a session is open (see
// s_tx_stream). Runs on the HWCDC interrupt's core. Bytes are held through a
// momentary link gap, since HWCDC overwrites its oldest buffered bytes while
// the link is down, and dropped once the session has ended.
[[noreturn]] void tx_task(void*) {
    uint8_t chunk[kTxChunk];
    for (;;) {
        const size_t n = xStreamBufferReceive(s_tx_stream, chunk, sizeof(chunk),
                                              portMAX_DELAY);
        if (n == 0) continue;
        while (!link_up() && s_active.load()) vTaskDelay(1);
        if (!s_active.load()) continue;
        Serial.write(chunk, n);
    }
}
#endif

// TapReady for the queued-event flusher: an open session whose host reads
// EVT frames, with the USB link up right now. Queued events wait out a link
// gap here and poll_session() kicks the queue when it ends.
bool host_listening() {
    return s_listen.listening() && is_active() && link_up() && s_auth.load() >= 0;
}

} // namespace

bool init(transport::ble::CmdHandler handler) {
    if (s_tx_mutex != nullptr) return true;
    s_handler = handler;
    s_tx_mutex = xSemaphoreCreateMutex();
    if (s_tx_mutex == nullptr) {
        LL_LOG_E(kTag, "tx mutex alloc failed");
        return false;
    }
#if LL_SERIAL_NATIVE_USB
    // HWCDC allocated its interrupt on the core that ran Serial.begin():
    // log::init() at the top of setup(), the same task that calls init().
    s_tx_stream = xStreamBufferCreate(kTxStreamBytes, 1);
    if (s_tx_stream == nullptr ||
        xTaskCreatePinnedToCore(tx_task, "serial_tx", kTxStack, nullptr,
                                kTxPriority, nullptr, xPortGetCoreID()) != pdPASS) {
        LL_LOG_E(kTag, "tx task create failed");
        return false;
    }
#endif
    if (!transport::ble::add_evt_tap(&on_evt, &host_listening) ||
        !transport::ble::add_state_tap(&on_state)) {
        LL_LOG_W(kTag, "no free BLE tap slot; EVT/STATE will not reach serial");
    }
    if (xTaskCreatePinnedToCore(rx_task, "serial_rx", kRxStack, nullptr,
                                kRxPriority, &s_rx_task, kRxCore) != pdPASS) {
        LL_LOG_E(kTag, "rx task create failed");
        return false;
    }
    LL_LOG_I(kTag, "serial link ready");
    return true;
}

bool is_active() {
    if (!s_active.load(std::memory_order_relaxed)) return false;
    // A momentary USB link gap does not close the session: poll_session()
    // ends it once the host has really gone (host_presence.h).
    return millis() - s_last_rx_ms.load(std::memory_order_relaxed) < kSessionTimeoutMs;
}

bool cmd_from_serial() {
    const TaskHandle_t t = s_rx_task;
    return t != nullptr && xTaskGetCurrentTaskHandle() == t;
}

uint32_t session_epoch() { return is_active() ? s_epoch.load() : 0; }

int8_t session_auth(uint32_t epoch) {
    if (epoch == 0 || s_epoch.load() != epoch || !is_active()) return -1;
    return s_auth.load();
}

bool set_session_auth(uint32_t epoch, int8_t slot) {
    if (epoch == 0 || s_epoch.load() != epoch || !is_active()) return false;
    s_auth.store(slot);
    // Events queued while nobody listened go out now.
    if (slot >= 0) transport::ble::kick_evt_queue();
    return true;
}

void revoke_auth_slot(int8_t slot) {
    if (slot < 0) return;
    int8_t expected = slot;
    if (s_auth.compare_exchange_strong(expected, -1)) {
        LL_LOG_I(kTag, "client removed, session unauthenticated");
    }
}

bool reply_evt(uint32_t epoch, Opcode op, uint8_t seq,
               const uint8_t* payload, size_t len) {
    if (epoch == 0 || s_epoch.load() != epoch || !is_active()) return false;
    send_evt(op, seq, payload, len);
    return true;
}

void write_log(const char* line, size_t len) {
    if (line == nullptr || !is_active()) return;
    while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r')) --len;
    if (len > sf::kMaxPayload) len = sf::kMaxPayload;
    if (!tx_lock(kLogWait)) return;
    std::memcpy(s_tx_buf + sf::kHeaderLen, line, len);
    tx_send_locked(sf::chan::kLog, len, kLogWait);
    tx_unlock();
}

void write_logf(char level, const char* tag, const char* fmt, ...) {
    if (fmt == nullptr || !is_active()) return;
    if (!tx_lock(kLogWait)) return;
    char* out = reinterpret_cast<char*>(s_tx_buf + sf::kHeaderLen);
    // +1: room for vsnprintf's terminator; the buffer has kCrcLen bytes of
    // slack past kMaxPayload, so this never overruns it.
    const size_t cap = sf::kMaxPayload + 1;
    int head = std::snprintf(out, cap, "[%c][%s] ", level, tag ? tag : "?");
    if (head < 0) head = 0;
    size_t len = static_cast<size_t>(head) < cap ? static_cast<size_t>(head) : cap - 1;
    if (len < cap - 1) {
        va_list ap;
        va_start(ap, fmt);
        const int body = std::vsnprintf(out + len, cap - len, fmt, ap);
        va_end(ap);
        if (body > 0) len += static_cast<size_t>(body);
        if (len > cap - 1) len = cap - 1;
    }
    while (len > 0 && (out[len - 1] == '\n' || out[len - 1] == '\r')) --len;
    tx_send_locked(sf::chan::kLog, len, kLogWait);
    tx_unlock();
}

} // namespace landlink::transport::serial_link
