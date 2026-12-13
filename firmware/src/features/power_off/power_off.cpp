#include "power_off.h"

#include <Arduino.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include <atomic>

#include "features/power_off/power_off_plan.h"
#include "hal/pmu/pmu.h"
#include "hal/sleep/sleep.h"
#include "shared/protocol/opcodes.h"
#include "shared/util/log.h"
#include "transport/ble/gatt_server.h"
#include "transport/lora/sx1262_driver.h"

namespace landlink::features::power_off {

namespace {
using landlink::proto::Opcode;

constexpr const char* kTag = "power_off";

// pending: a power off was requested (the dispatcher refuses commands from
// here). ready: s_seq below is filled in and the app_fsm task may run it.
std::atomic<bool> s_pending{ false };
std::atomic<bool> s_ready{ false };
uint8_t           s_seq = 0;

void wait_for_radio_sleep() {
    const uint32_t start = millis();
    while (!transport::lora::asleep()) {
        if (millis() - start >= kRadioSleepTimeoutMs) {
            LL_LOG_W(kTag, "radio did not go to sleep in time");
            return;
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }
}

[[noreturn]] void run(const uint8_t seq) {
    LL_LOG_W(kTag, "power off requested");
    transport::ble::notify_evt(Opcode::POWER_OFF_RESULT, seq, nullptr, 0);
    // The LoRa task puts the radio to sleep between packets while the notify
    // leaves.
    transport::lora::request_sleep();
    vTaskDelay(pdMS_TO_TICKS(kPowerOffDelayMs));
    // Usually asleep long before this; a packet on the air holds it up to
    // kRadioSleepTimeoutMs. Waited out before the link closes, so the device
    // is not left advertising (and taking new links) meanwhile.
    wait_for_radio_sleep();
    // Close the link ourselves so the phone sees the drop now. Stop
    // advertising first: the disconnect would otherwise re-advertise and a
    // phone could reconnect during the grace period below.
    transport::ble::stop_advertising();
    transport::ble::disconnect();
    vTaskDelay(pdMS_TO_TICKS(kDisconnectGraceMs));
    LL_LOG_W(kTag, "powering off");
    // Returns only when the board has no PMU or the PMU kept it on.
    hal::pmu::shutdown();
    hal::sleep::power_off();
}
} // namespace

bool schedule(uint8_t seq) {
    bool expected = false;
    if (!s_pending.compare_exchange_strong(expected, true)) return false;
    s_seq = seq;
    s_ready.store(true);
    return true;
}

bool pending() {
    return s_pending.load();
}

void run_pending() {
    if (!s_ready.load()) return;
    run(s_seq);
}

} // namespace landlink::features::power_off
