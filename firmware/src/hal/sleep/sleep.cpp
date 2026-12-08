#include "sleep.h"

#include <Arduino.h>
#include <driver/gpio.h>
#include <driver/rtc_io.h>
#include <esp_sleep.h>

#include "shared/config/board.h"
#include "shared/util/log.h"

namespace landlink::hal::sleep {

namespace {
constexpr const char* kTag = "sleep";

// A pin held through deep sleep, and the level it is driven to first.
// kKeep latches whatever its driver left there (it already switched the part
// off, e.g. the RF front end or the battery divider).
enum class Level : uint8_t { Low, High, Keep };
struct HeldPin {
    uint8_t pin;
    Level   level;
};

constexpr Level level_of(bool high) { return high ? Level::High : Level::Low; }

constexpr HeldPin kHeldPins[] = {
    // SX1262 NSS idles HIGH; a falling edge wakes the radio from sleep.
    { pins::kLoraNss, Level::High },
#if LL_BOARD_HAS_LED
    { pins::kStatusLed, level_of(!LL_BOARD_LED_ACTIVE_HIGH) },
#endif
#if LL_BOARD_HAS_VEXT
    { pins::kVext, level_of(!LL_BOARD_VEXT_ON_HIGH) },
#endif
#if LL_BOARD_HAS_GPS_EN
    { pins::kGpsEnable, level_of(!LL_BOARD_GPS_EN_ACTIVE_HIGH) },
#endif
#if LL_BOARD_LORA_FEM == LL_FEM_HELTEC_V4
    // Driven LOW by fem::power_off() on the LoRa task.
    { pins::kFemPower, Level::Keep },
    { pins::kFemEnable, Level::Keep },
#endif
#if LL_BOARD_HAS_BATT_ADC && LL_BOARD_BATT_ADC_CTRL != LL_BATT_CTRL_NONE
    // pmu.cpp leaves the divider disabled between samples.
    { pins::kBattAdcCtrl, Level::Keep },
#endif
};

constexpr gpio_num_t gpio(uint8_t pin) { return static_cast<gpio_num_t>(pin); }
} // namespace

bool on_boot() {
    const bool from_sleep = esp_reset_reason() == ESP_RST_DEEPSLEEP;
    const bool by_button =
        from_sleep && esp_sleep_get_wakeup_cause() == ESP_SLEEP_WAKEUP_EXT0;
    if (from_sleep) {
        gpio_deep_sleep_hold_dis();
        for (const HeldPin& h : kHeldPins) gpio_hold_dis(gpio(h.pin));
        // ext0 left the button pad on the RTC mux; hand it back to the GPIO
        // matrix so the button driver can read it.
        if (rtc_gpio_is_valid_gpio(gpio(pins::kUserButton))) {
            rtc_gpio_deinit(gpio(pins::kUserButton));
        }
        LL_LOG_I(kTag, "woke from power off (%s)", by_button ? "button" : "other");
    }
    return by_button;
}

void power_off() {
    for (const HeldPin& h : kHeldPins) {
        if (h.level != Level::Keep) {
            pinMode(h.pin, OUTPUT);
            digitalWrite(h.pin, h.level == Level::High ? HIGH : LOW);
        }
        gpio_hold_en(gpio(h.pin));
    }
    gpio_deep_sleep_hold_en();

    // Wake on the user button. Every board's button sits on an RTC-capable
    // pin; ext0 keeps the RTC peripherals powered so the pull holds.
    const gpio_num_t button = gpio(pins::kUserButton);
#if LL_BOARD_BUTTON_PULL_UP
    rtc_gpio_pullup_en(button);    // fails harmlessly on input-only pads
    rtc_gpio_pulldown_dis(button);
#else
    rtc_gpio_pulldown_en(button);
    rtc_gpio_pullup_dis(button);
#endif
    const esp_err_t err =
        esp_sleep_enable_ext0_wakeup(button, LL_BOARD_BUTTON_ACTIVE_LOW ? 0 : 1);
    if (err != ESP_OK) {
        LL_LOG_E(kTag, "button wake not armed err=%d", static_cast<int>(err));
    }

    LL_LOG_W(kTag, "deep sleep until the button is pressed");
    delay(20);  // let the log line leave the UART
    esp_deep_sleep_start();
}

} // namespace landlink::hal::sleep
