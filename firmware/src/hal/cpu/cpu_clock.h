#pragma once

#include <cstdint>

// CPU clock switch between a low-power and a full-speed setting.
//
// Without CONFIG_PM_ENABLE (the prebuilt Arduino core does not set it) there
// is no automatic frequency scaling, so the clock is set explicitly. 80 MHz is
// the lowest setting that keeps APB at 80 MHz, so UART, I2C and SPI timing do
// not change when switching.

namespace landlink::hal::cpu {

inline constexpr uint32_t kSlowMhz = 80;
inline constexpr uint32_t kFastMhz = 240;

// Switch to kFastMhz (true) or kSlowMhz (false). No-op when already there.
// Call from one task only (app/services/power_policy runs it on wifi_task).
void set_fast(bool fast);

// Current CPU clock in MHz.
uint32_t mhz();

} // namespace landlink::hal::cpu
