#pragma once

// Client authentication gate (proto 15) in front of handle_cmd(). The BLE
// and USB serial transports hand CMD frames here, not to handle_cmd()
// directly:
//   - AUTH_* are queued for client_auth (verified on the app_fsm task),
//     which answers that link only.
//   - Anything else from a link that has not authenticated is answered with
//     ERROR(UNAUTHED) on that link only and never reaches a feature.
//   - Authenticated commands run through handle_cmd() as before.
// Internal callers (remote admin through emit_setting(), the disabled relay)
// keep calling handle_cmd() directly.

#include <cstddef>
#include <cstdint>

#include "shared/protocol/opcodes.h"

namespace landlink::app::services {

// Registered as the BLE CMD handler (runs on the NimBLE host task).
bool handle_ble_cmd(landlink::proto::Opcode op, uint8_t seq,
                    const uint8_t* payload, size_t payload_len);

// Registered as the USB serial CMD handler (runs on serial_rx).
bool handle_serial_cmd(landlink::proto::Opcode op, uint8_t seq,
                       const uint8_t* payload, size_t payload_len);

} // namespace landlink::app::services
