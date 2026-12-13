#pragma once

#include <cstdint>

// Device-wide power policy: decides the CPU clock from what the radios and
// transfers are doing, and logs one power status line for measurements.
//
// The decision is a pure function (power_rules.h) so it is native-testable;
// this module only gathers the inputs and applies the result.

namespace landlink::app::services::power {

// Re-evaluate the CPU clock. Runs on wifi_task right after the Wi-Fi state
// machine, so every clock change happens on one task.
void tick();

// One `[pwr]` line: CPU clock, Wi-Fi radio, BLE link pacing, GPS power,
// battery voltage and (AXP192 only) battery discharge current. Called from
// the telemetry task every kStatusPeriodMs.
void log_status();

inline constexpr uint32_t kStatusPeriodMs = 60000;

} // namespace landlink::app::services::power
