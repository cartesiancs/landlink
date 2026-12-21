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

// The base clock: kFastMhz (true) or kSlowMhz (false). No-op when already
// there. app/services/power_policy sets it from its rules; a running boost
// keeps the clock at kFastMhz until it ends. Safe from any task.
void set_fast(bool fast);

// Holds the clock at kFastMhz while CPU-heavy work runs, whatever the base.
// For short bursts: client auth P-256 math takes about 2 s per signature
// check at kSlowMhz with the prebuilt mbedtls. Nestable, any task; every
// boost_begin needs one boost_end. Boost switches are not logged.
void boost_begin();
void boost_end();

class ScopedBoost {
public:
    ScopedBoost() { boost_begin(); }
    ~ScopedBoost() { boost_end(); }
    ScopedBoost(const ScopedBoost&)            = delete;
    ScopedBoost& operator=(const ScopedBoost&) = delete;
};

// Current CPU clock in MHz.
uint32_t mhz();

} // namespace landlink::hal::cpu
