#pragma once

// Mention commands (proto 14): rules stored on the device that answer a chat
// on their own, with or without a host connected (features/auto_reply).
//
// The LoRa RX task only decides (addressed? which rule? allowed? within the
// limits?) and queues a 16 B job. The answer is composed and sent by poll()
// on the app_fsm task, which also streams the rules for AUTO_RULES_GET one
// frame per pass so a burst never empties the BLE buffer pool.

#include <cstddef>
#include <cstdint>

#include "mesh/meshtastic/data_pb.h"
#include "mesh/meshtastic/frame.h"
#include "mesh/meshtastic/router.h"
#include "shared/protocol/opcodes.h"

namespace landlink::app::services::auto_reply {

// Loads the rules, the trusted list and the time zone, and creates the job
// queue. Call from setup() after storage and before the radio runs.
void init();

// A TEXT_MESSAGE_APP addressed to this node or broadcast (lora_rx task).
// Never blocks.
void on_chat(uint8_t channel_index,
             const mesh::meshtastic::Header& h,
             const mesh::meshtastic::DataMessage& data,
             const mesh::meshtastic::RxContext& ctx);

// Sends at most one queued answer and one AUTO_RULES_GET frame. Called from
// the app_fsm loop; never blocks.
void poll();

// Command handlers (command tasks, under cmd_dispatch's lock). OK means the
// handler answered on `seq`; anything else is for the caller to send as an
// ERROR.
proto::ErrorCode handle_rules_get(uint8_t seq);
proto::ErrorCode handle_rule_set(uint8_t seq, const uint8_t* payload, size_t len);
proto::ErrorCode handle_rule_delete(uint8_t seq, const uint8_t* payload, size_t len);
proto::ErrorCode handle_trusted_set(uint8_t seq, const uint8_t* payload, size_t len);
proto::ErrorCode handle_time_set(uint8_t seq, const uint8_t* payload, size_t len);

} // namespace landlink::app::services::auto_reply
