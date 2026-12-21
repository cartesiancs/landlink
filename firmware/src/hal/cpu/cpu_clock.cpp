#include "cpu_clock.h"

#include <Arduino.h>

#include <mutex>

#include "shared/util/log.h"

namespace landlink::hal::cpu {

namespace {
constexpr const char* kTag = "cpu";

// Serialises clock switches: the power policy (wifi_task) and boost holders
// (client auth worker) run on different tasks.
std::mutex s_mu;
bool       s_base_fast = true;  // Arduino boots at 240 MHz until the policy runs
uint32_t   s_boosts    = 0;

void apply_locked(bool log) {
    const uint32_t want = (s_base_fast || s_boosts > 0) ? kFastMhz : kSlowMhz;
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
    if (log) {
        LL_LOG_I(kTag, "clock %u -> %u MHz", static_cast<unsigned>(was),
                 static_cast<unsigned>(want));
    }
}
} // namespace

void set_fast(bool fast) {
    const std::lock_guard<std::mutex> lock(s_mu);
    s_base_fast = fast;
    apply_locked(/*log=*/true);
}

void boost_begin() {
    const std::lock_guard<std::mutex> lock(s_mu);
    ++s_boosts;
    apply_locked(/*log=*/false);
}

void boost_end() {
    const std::lock_guard<std::mutex> lock(s_mu);
    if (s_boosts > 0) --s_boosts;
    apply_locked(/*log=*/false);
}

uint32_t mhz() { return getCpuFrequencyMhz(); }

} // namespace landlink::hal::cpu
