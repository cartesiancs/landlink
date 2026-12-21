#pragma once

// USB serial host link. Carries the same Landlink CMD / EVT / STATE / INFO
// traffic as the BLE GATT service, wrapped in the framing from
// shared/protocol/serial_frame.h (see protocol.yaml `serial`).
//
// Session model: the link is idle until the host sends any valid frame. From
// then on EVT / STATE / LOG frames are written to the port and the plain-text
// logger is muted (log.h routes lines through write_log). The session ends
// after kSessionTimeoutMs without a valid host frame (the host sends
// KEEPALIVE every 20 s) or, on boards whose Serial is the native USB
// Serial/JTAG controller, once the USB link has stayed down for
// presence::kGoneAfterMs. Shorter link gaps only hold queued events back
// (host_presence.h).

#include <cstddef>
#include <cstdint>

#include "transport/ble/gatt_server.h"

namespace landlink::transport::serial_link {

inline constexpr uint32_t kSessionTimeoutMs = 60000;

// Start the RX task and register the EVT / STATE taps on the BLE server.
// `handler` receives CMD frames exactly like a BLE CMD write. Call after
// ble::init(). Serial must already be running (log::init()).
bool init(transport::ble::CmdHandler handler);

// True while a host session is open. Cheap; safe from any task.
bool is_active();

// True when called from inside a CMD handler that the serial RX task is
// running, i.e. the command arrived over USB serial. Same idea as
// transport::ble::cmd_from_ble().
bool cmd_from_serial();

// Client authentication (proto 15), the serial twin of the BLE per-link API
// (gatt_server.h). The session epoch changes when a session starts or ends
// and on every INFO_REQ; 0 means no session. Until the session's client
// authenticates, EVT broadcasts and queued events are not written to it.
uint32_t session_epoch();
// Client slot of the session, or -1 (unauthenticated, or `epoch` is stale).
int8_t session_auth(uint32_t epoch);
bool   set_session_auth(uint32_t epoch, int8_t slot);
// A client was removed: the session loses its auth if it was that client.
void   revoke_auth_slot(int8_t slot);
// One EVT to the session's host whatever its auth state, if still `epoch`.
bool   reply_evt(uint32_t epoch, transport::ble::Opcode op, uint8_t seq,
                 const uint8_t* payload, size_t len);

// Write one LOG frame (no trailing newline expected; one is stripped if
// present). No-op when no session is active. Lines longer than the frame
// payload limit are truncated.
void write_log(const char* line, size_t len);

// printf-style variant used by log.h: formats "[<level>][<tag>] <message>"
// into the link's shared TX buffer and writes it as one LOG frame. Avoids a
// per-call stack buffer in the (sometimes small-stack) logging task.
void write_logf(char level, const char* tag, const char* fmt, ...);

} // namespace landlink::transport::serial_link
