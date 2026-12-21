#include "cmd_gate.h"

#include "app/services/cmd_dispatch.h"
#include "features/client_auth/client_auth.h"
#include "transport/ble/gatt_server.h"
#include "transport/serial/serial_link.h"

namespace landlink::app::services {

namespace {
namespace auth = features::client_auth;
using landlink::proto::ErrorCode;
using landlink::proto::Opcode;

bool gate(const auth::Origin& origin, Opcode op, uint8_t seq,
          const uint8_t* payload, size_t payload_len) {
    if (auth::handles(op)) {
        if (!auth::post(origin, op, seq, payload, payload_len)) {
            auth::reply_error(origin, seq, ErrorCode::BUSY);
        }
        return true;
    }
    const int8_t slot = auth::auth_slot(origin);
    if (slot < 0) {
        auth::reply_error(origin, seq, ErrorCode::UNAUTHED);
        return true;
    }
    const bool handled = handle_cmd(op, seq, payload, payload_len);
    // The owner's clock is the one its codes run on: once it has set the
    // device clock, codes shown before the previous step stop working.
    if (handled && op == Opcode::TIME_SET && slot == 0) auth::note_owner_time();
    return handled;
}
} // namespace

bool handle_ble_cmd(Opcode op, uint8_t seq, const uint8_t* payload, size_t payload_len) {
    auth::Origin origin;
    origin.link  = auth::Link::Ble;
    origin.conn  = transport::ble::cmd_conn();
    origin.epoch = transport::ble::conn_epoch(origin.conn);
    return gate(origin, op, seq, payload, payload_len);
}

bool handle_serial_cmd(Opcode op, uint8_t seq, const uint8_t* payload, size_t payload_len) {
    auth::Origin origin;
    origin.link  = auth::Link::Serial;
    origin.epoch = transport::serial_link::session_epoch();
    return gate(origin, op, seq, payload, payload_len);
}

} // namespace landlink::app::services
