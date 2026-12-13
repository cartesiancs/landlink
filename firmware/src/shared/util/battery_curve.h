#pragma once

// Li-ion state of charge from the cell voltage.
//
// A straight 3.3 to 4.2 V line overstates how fast a cell drains: right after
// unplugging, the voltage falls from 4.2 V to about 4.0 V within minutes
// while little charge is used, then stays flat for most of the discharge.
// This follows the open-circuit voltage curve Meshtastic upstream uses for
// LiPo cells (OCV_ARRAY in src/power.h), with linear steps between the
// 10% points. Pure, so the native tests cover it (test/test_battery_curve).

#include <cstddef>
#include <cstdint>

namespace landlink::battery {

// mV at 100%, 90%, ..., 0%.
inline constexpr uint16_t kOcvMv[] = {
    4190, 4050, 3990, 3890, 3800, 3720, 3630, 3530, 3420, 3300, 3100,
};
inline constexpr size_t kOcvPoints = sizeof(kOcvMv) / sizeof(kOcvMv[0]);

// 0..100. A reading of 0 mV (nothing measured) gives 0; callers that can
// tell "unknown" from "empty" check for it first.
constexpr uint8_t percent_from_mv(uint16_t mv) {
    if (mv >= kOcvMv[0]) return 100;
    if (mv <= kOcvMv[kOcvPoints - 1]) return 0;
    for (size_t i = 1; i < kOcvPoints; ++i) {
        if (mv >= kOcvMv[i]) {
            const uint32_t hi   = kOcvMv[i - 1];
            const uint32_t lo   = kOcvMv[i];
            const uint32_t base = static_cast<uint32_t>(kOcvPoints - 1 - i) * 10U;
            return static_cast<uint8_t>(base + (mv - lo) * 10U / (hi - lo));
        }
    }
    return 0;
}

} // namespace landlink::battery
