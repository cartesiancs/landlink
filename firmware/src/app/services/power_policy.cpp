#include "power_policy.h"

#include <cstdio>

#include "app/services/power_rules.h"
#include "features/ota/ota.h"
#include "features/wifi_onboarding/wifi_onboarding.h"
#include "hal/cpu/cpu_clock.h"
#include "hal/gps/gps.h"
#include "hal/pmu/pmu.h"
#include "shared/util/log.h"
#include "transport/ble/gatt_server.h"

namespace landlink::app::services::power {

namespace {
constexpr const char* kTag = "pwr";

const char* gps_label(hal::gps::Power p) {
    switch (p) {
    case hal::gps::Power::None:     return "none";
    case hal::gps::Power::On:       return "on";
    case hal::gps::Power::Off:      return "off";
    case hal::gps::Power::AlwaysOn: return "always";
    }
    return "?";
}
} // namespace

void tick() {
    ClockInputs in;
    in.wifi_radio_on = features::wifi::radio_on();
    in.ota_active    = features::ota::active();
    hal::cpu::set_fast(want_fast_cpu(in));
}

void log_status() {
    const transport::ble::LinkInfo link = transport::ble::link_info();
    // ble=adv-fast|adv-slow, or the live link: central|relaxed|fast plus the
    // interval and slave latency the phone granted.
    char ble[32];
    if (!link.connected) {
        std::snprintf(ble, sizeof(ble), "%s", link.adv_slow ? "adv-slow" : "adv-fast");
    } else {
        std::snprintf(ble, sizeof(ble), "%s/%ums/lat%u",
                      link.pace,
                      static_cast<unsigned>(link.interval_ms),
                      static_cast<unsigned>(link.latency));
    }
    LL_LOG_I(kTag, "cpu=%u wifi=%s ble=%s gps=%s batt=%umV dis=%dmA",
             static_cast<unsigned>(hal::cpu::mhz()),
             features::wifi::radio_on() ? "on" : "off",
             ble,
             gps_label(hal::gps::power()),
             static_cast<unsigned>(hal::pmu::battery_mv()),
             static_cast<int>(hal::pmu::battery_discharge_ma()));
}

} // namespace landlink::app::services::power
