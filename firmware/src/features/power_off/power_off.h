#pragma once

// Power off (proto 13). See protocol.yaml, opcode POWER_OFF, and
// power_off_plan.h for the request rules.
//
// schedule() only records the request; the app_fsm task runs it on its next
// tick (run_pending), for the same reason as reboot: POWER_OFF arrives on the
// NimBLE host task (or the serial RX task), which must not sleep before the
// power goes.
//
// Sequence: POWER_OFF_RESULT goes out on the request's seq and the LoRa task
// is asked to put the radio to sleep. After kPowerOffDelayMs, and once the
// radio is asleep, the BLE link is closed, then the PMU cuts power (T-Beam)
// or, on boards without one, the board parks its rails and enters deep sleep
// until the user button wakes it.
//
// No forced pki_keystore flush, as with reboot: telemetry_task flushes it
// every 3 s.

#include <cstdint>

namespace landlink::features::power_off {

// Request a power off answered on `seq`. Returns false when one is already
// pending.
bool schedule(uint8_t seq);

// True from schedule() until the power goes. The dispatcher answers BUSY to
// every command while this holds.
bool pending();

// Called from the app_fsm task loop. Runs a scheduled power off, which never
// returns; returns at once otherwise.
void run_pending();

} // namespace landlink::features::power_off
