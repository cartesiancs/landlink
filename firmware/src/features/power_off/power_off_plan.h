#pragma once

// Platform-free power off rules, shared by power_off.cpp and the native
// tests. Header-only with no Arduino deps.
//
// Power off only turns the device off. Nothing is erased: the node id,
// channels, Wi-Fi and radio settings come back exactly as they were when
// someone presses the button again.

#include <cstdint>

#include "shared/protocol/opcodes.h"
#include "shared/util/node_id_token.h"

namespace landlink::features::power_off {

// Delay between the reply and the power off, so the notify leaves the radio
// before the link drops. Same as the reboot, OTA commit and factory reset.
inline constexpr uint32_t kPowerOffDelayMs = 500;

// Delay between closing the BLE link and cutting power, so the terminate
// reaches the phone and it sees the drop at once instead of waiting out the
// supervision timeout.
inline constexpr uint32_t kDisconnectGraceMs = 100;

// How long to wait for the LoRa task to put the radio to sleep. It only
// picks the request up between packets, and the longest packet on the
// slowest preset (LONG_MODERATE, 237 B) is on the air for about 5 s.
inline constexpr uint32_t kRadioSleepTimeoutMs = 6000;

struct Request {
    bool     node_id_present = false;  // NODE_ID TLV found with len == 4
    uint32_t node_id         = 0;
    uint32_t own_node_id     = 0;
    bool     local_transport = false;  // arrived over BLE or USB serial
    // USB power is present: the command came over USB serial, or the PMU
    // sees VBUS. A board without a PMU cannot sense a USB charger.
    bool     usb_powered     = false;
    bool     ota_active      = false;
    bool     busy            = false;  // a reboot, factory reset or power off is pending
};

// Decides whether a POWER_OFF command may run. Order matters: a busy device
// answers BUSY whatever else is wrong, then the transport is checked, then
// the confirm token, then USB power. Same order as reboot::check_request.
//
// There is deliberately no remote admin path: a node powered off over LoRa
// stays off until someone reaches its button, so a relay on a mast or a
// drone would be lost to the mesh.
inline landlink::proto::ErrorCode check_request(const Request& req) {
    using landlink::proto::ErrorCode;
    if (req.busy || req.ota_active) return ErrorCode::BUSY;
    if (!req.local_transport) return ErrorCode::BAD_STATE;
    if (!req.node_id_present || req.node_id != req.own_node_id) {
        return ErrorCode::BAD_ARG;
    }
    if (req.usb_powered) return ErrorCode::USB_POWERED;
    return ErrorCode::OK;
}

using landlink::util::read_node_id;

} // namespace landlink::features::power_off
