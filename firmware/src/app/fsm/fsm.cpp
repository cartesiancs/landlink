#include "fsm.h"

#include <Arduino.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>

#include "hal/led/led.h"
#include "shared/util/log.h"
#include "transport/ble/gatt_server.h"

namespace landlink::app::fsm {

namespace {
constexpr const char* kTag = "fsm";

constexpr uint32_t kPairingWindowMs = 60000;

State    s_state = State::BOOT;
uint8_t  s_flags = 0;
uint32_t s_pairing_started_ms = 0;
// State to return to when an OTA session ends without rebooting.
State    s_pre_ota_state = State::UNPROVISIONED;

// The notify_* events come from many tasks on both cores (app_fsm, button,
// wifi, OTA, the command tasks), and each one is a read-modify-write of
// s_state / s_flags: without a lock two of them could lose a flag bit or
// interleave enter(). Recursive so a future notify_* may call another.
// Before init() creates it (boot, single-threaded) the lock is a no-op.
SemaphoreHandle_t s_mtx = nullptr;

class Lock {
public:
    Lock() : held_(s_mtx != nullptr &&
                   xSemaphoreTakeRecursive(s_mtx, portMAX_DELAY) == pdTRUE) {}
    ~Lock() { if (held_) xSemaphoreGiveRecursive(s_mtx); }
    Lock(const Lock&) = delete;
    Lock& operator=(const Lock&) = delete;
private:
    bool held_;
};

void publish() {
    landlink::transport::ble::set_state(s_state, s_flags);
}

void enter(State to) {
    if (to == s_state) return;
    LL_LOG_I(kTag, "%u -> %u", static_cast<unsigned>(s_state),
                                static_cast<unsigned>(to));
    s_state = to;

    using namespace hal::led;
    switch (s_state) {
    case State::BOOT:
    case State::SELF_TEST:        set_pattern(Pattern::SlowPulse); break;
    case State::UNPROVISIONED:    set_pattern(Pattern::SlowPulse); break;
    case State::PAIRING:          set_pattern(Pattern::FastBlink); break;
    case State::WIFI_PROVISIONING:set_pattern(Pattern::DoubleBlink); break;
    case State::LORA_PAIRING:     set_pattern(Pattern::TripleBlink); break;
    case State::READY:            set_pattern(Pattern::HeartBeat); break;
    case State::OTA:              set_pattern(Pattern::FastBlink); break;
    case State::FACTORY_RESET:    set_pattern(Pattern::ErrorFlash); break;
    case State::FAULT:            set_pattern(Pattern::ErrorFlash); break;
    }
    publish();
}
} // namespace

void init() {
    if (s_mtx == nullptr) s_mtx = xSemaphoreCreateRecursiveMutex();
    Lock lock;
    s_state = State::BOOT;
    s_flags = 0;
    publish();
}

void tick() {
    Lock lock;
    switch (s_state) {
    case State::BOOT:
        enter(State::SELF_TEST);
        break;

    case State::SELF_TEST:
        // Peripherals bring themselves up in main.cpp before FSM runs,
        // so if we arrive here we assume hardware is OK.
        enter(State::UNPROVISIONED);
        break;

    case State::PAIRING:
        // Elapsed time, not a deadline compare: wrap-safe across the
        // 49.7-day millis() rollover.
        if (millis() - s_pairing_started_ms >= kPairingWindowMs) {
            s_flags &= ~bits::kPairingWindow;
            enter(State::UNPROVISIONED);
        }
        break;

    default:
        break;
    }
}

State current() { Lock lock; return s_state; }
uint8_t flags() { Lock lock; return s_flags; }

void notify_button_long() {
    Lock lock;
    if (s_state == State::UNPROVISIONED || s_state == State::READY) {
        s_pairing_started_ms = millis();
        s_flags |= bits::kPairingWindow;
        enter(State::PAIRING);
    }
}

void notify_factory_reset() {
    Lock lock;
    enter(State::FACTORY_RESET);
}

void notify_ble_connected(bool v) {
    Lock lock;
    if (v) s_flags |= bits::kBleConnected;
    else   s_flags &= ~bits::kBleConnected;
    publish();
}

void notify_wifi_up(bool v) {
    Lock lock;
    if (v) s_flags |= bits::kWifiUp;
    else   s_flags &= ~bits::kWifiUp;
    // Wi-Fi coming up completes provisioning; advance to READY. enter()
    // publishes the new state+flags, so no separate publish() is needed.
    if (v && s_state == State::WIFI_PROVISIONING) {
        enter(State::READY);
        return;
    }
    publish();
}

void notify_pair_confirmed() {
    Lock lock;
    s_flags &= ~bits::kPairingWindow;
    s_flags |= bits::kProvisioned;
    enter(State::WIFI_PROVISIONING);
}

void notify_ota_begin() {
    Lock lock;
    if (s_state != State::OTA) s_pre_ota_state = s_state;
    s_flags |= bits::kOtaActive;
    enter(State::OTA);
}

void notify_ota_end(bool ok) {
    Lock lock;
    s_flags &= ~bits::kOtaActive;
    // A failed or aborted update leaves the running image untouched, so the
    // device simply carries on where it was. A successful one reboots.
    (void)ok;
    if (s_state == State::OTA) {
        enter(s_pre_ota_state);
    } else {
        publish();
    }
}

void notify_fault(const char* why) {
    LL_LOG_E(kTag, "fault: %s", why);
    Lock lock;
    enter(State::FAULT);
}

} // namespace landlink::app::fsm
