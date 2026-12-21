#pragma once

// Pure power decisions, kept free of Arduino so they are native-testable
// (test/test_power_rules). power_policy.cpp gathers the inputs.

namespace landlink::app::services::power {

struct ClockInputs {
    bool wifi_radio_on = false;  // Wi-Fi station or ESP-NOW mesh running
    bool ota_active    = false;  // firmware update session open
};

// Full speed only while it is needed:
// - Wi-Fi: Meshtastic upstream keeps 240 MHz whenever Wi-Fi is up, because
//   the radio was unstable at lower clocks. Media transfers ride ESP-NOW, so
//   they are covered here too.
// - OTA: flash writes, hashing and the signature check on the image.
// BLE, LoRa and the mesh crypto run at 80 MHz, as they do on upstream.
// Client auth P-256 math raises the clock itself while it runs
// (hal::cpu::boost_begin), so it is not an input here.
constexpr bool want_fast_cpu(const ClockInputs& in) {
    return in.wifi_radio_on || in.ota_active;
}

} // namespace landlink::app::services::power
