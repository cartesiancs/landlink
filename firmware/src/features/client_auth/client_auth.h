#pragma once

// Client authentication (proto 15). See protocol.yaml "Client
// authentication" for the wire protocol and auth_policy.h for the rules.
//
// The transports (BLE per connection, USB serial per session) hold the auth
// state of each link and filter what they send; this module decides it.
// AUTH_* commands are queued and verified by poll() on the app_fsm task
// (app/services/tasks.cpp), which shares its 8 KB stack with remote admin:
// a P-256 signature check takes about 0.7 s even at full clock and must not
// stall the NimBLE host or serial RX tasks. No task of its own, because
// internal RAM on classic ESP32 boards has no room for another stack.

#include <cstddef>
#include <cstdint>

#include "shared/protocol/opcodes.h"

namespace landlink::features::client_auth {

enum class Link : uint8_t { Ble = 0, Serial = 1 };

// Where a command came from. `epoch` identifies the link instance (a BLE
// connection, a serial session); 0 means it is gone.
struct Origin {
    Link     link  = Link::Ble;
    uint16_t conn  = 0xFFFF;  // BLE connection handle; unused for serial
    uint32_t epoch = 0;
};

// Loads the client table and makes the command queue. Call once in setup(), after
// hal::storage::init(), ble::init() and x25519::init_rng().
bool init(uint32_t node_id);

// The opcodes this module answers (AUTH_HELLO, AUTH_PROVE, AUTH_CLAIM,
// AUTH_OTP, AUTH_CLIENTS_GET, AUTH_CLIENT_REMOVE).
bool handles(proto::Opcode op);

// Queues one of those commands for poll() (the payload is copied). An
// oversized payload is answered with BAD_ARG here. False when the queue is
// full; the caller answers BUSY.
bool post(const Origin& origin, proto::Opcode op, uint8_t seq,
          const uint8_t* payload, size_t len);

// Handles one queued command, if any, and returns; never waits. Call from
// the app_fsm task loop only. P-256 work holds it for up to ~1.5 s.
void poll();

// Client slot the link authenticated as (0 = owner), -1 when it has not.
int8_t auth_slot(const Origin& origin);

// One EVT to this link only, whatever its auth state.
bool reply(const Origin& origin, proto::Opcode op, uint8_t seq,
           const uint8_t* payload, size_t len);
void reply_error(const Origin& origin, uint8_t seq, proto::ErrorCode code);

// The owner just set the device clock (TIME_SET): every code older than the
// previous step stops working (otp_floor).
void note_owner_time();

} // namespace landlink::features::client_auth
