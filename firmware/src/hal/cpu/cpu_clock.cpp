#include "cpu_clock.h"

#include <Arduino.h>

#include "shared/util/log.h"

namespace landlink::hal::cpu {

namespace {
constexpr const char* kTag = "cpu";
} // namespace

void set_fast(bool fast) {
    const uint32_t want = fast ? kFastMhz : kSlowMhz;
    const uint32_t was  = getCpuFrequencyMhz();
    if (was == want) return;
    // setCpuFrequencyMhz also updates the FreeRTOS tick divisor and the UART
    // baud dividers, so delays and logs stay correct across the switch.
    // WHY flush: bytes still leaving the UART while the clock source changes
    // came out garbled on a T-Beam. Let the log line in flight finish first.
    Serial.flush();
    if (!setCpuFrequencyMhz(want)) {
        LL_LOG_E(kTag, "clock %u -> %u MHz failed", static_cast<unsigned>(was),
                 static_cast<unsigned>(want));
        return;
    }
    LL_LOG_I(kTag, "clock %u -> %u MHz", static_cast<unsigned>(was),
             static_cast<unsigned>(want));
}

uint32_t mhz() { return getCpuFrequencyMhz(); }

} // namespace landlink::hal::cpu
