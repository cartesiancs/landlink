#pragma once

// Power off for boards without a PMU (and the fallback when a PMU keeps the
// board on): ESP32 deep sleep until the user button is pressed.
//
// Deep sleep lets go of every GPIO, so pins that keep a part switched off are
// latched (pad hold) on the way down: the Vext rail, the GNSS enable, the
// Heltec V4 RF front end, the battery divider enable, the status LED, and the
// SX1262 chip select (a falling NSS would wake the radio out of its sleep).
// on_boot() releases the same pins on the way up, before any driver touches
// them. Waking from deep sleep is a full boot; RAM is not kept.

namespace landlink::hal::sleep {

// Call first in setup(), before any pin is driven. Releases the pad holds a
// power off left on and reports whether the user button woke the board from
// one (so the button driver can ignore that press).
bool on_boot();

// Latches the pins above in their off state, arms the user button as the
// wake source and enters deep sleep. The radio must already be asleep
// (transport::lora::request_sleep). Never returns.
[[noreturn]] void power_off();

} // namespace landlink::hal::sleep
