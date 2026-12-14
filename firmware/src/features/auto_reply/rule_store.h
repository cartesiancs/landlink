#pragma once

// The stored mention-command rules and the MY_DEVICES list (NVS ll.auto:
// one blob per slot r0..r7, plus "trusted"), mirrored in a RAM table that
// the LoRa RX task matches against. Writers (the command tasks) save to NVS
// first and only then update the table; every table access copies under a
// spinlock, so the RX task never waits on flash.

#include <cstddef>
#include <cstdint>

#include "features/auto_reply/auto_rule.h"
#include "features/auto_reply/command_match.h"
#include "shared/protocol/opcodes.h"

namespace landlink::features::auto_reply::store {

inline constexpr const char* kNamespace = "ll.auto";
// AUTO_RULE_SET without AUTO_RULE_ID: take the first free slot.
inline constexpr uint8_t kNewSlot = 0xFF;

// Loads every stored rule (a corrupt blob drops that rule only) and the
// trusted list. Call once at boot before the radio delivers chats.
void init();

// Copies the rule in `slot`; false when the slot is empty. `gen` changes
// every time the slot is written or cleared.
bool get(uint8_t slot, Rule& out, uint16_t* gen = nullptr);
size_t count();

// Creates (slot == kNewSlot) or replaces a rule. BAD_ARG for an invalid
// rule or a trigger another rule already has (after normalising), NO_SPACE
// when every slot is taken, NOT_FOUND to replace an empty slot,
// STORAGE_FAIL when NVS refuses. The slot used goes to `out_slot`.
proto::ErrorCode put(uint8_t slot, const Rule& rule, uint8_t& out_slot);
proto::ErrorCode remove(uint8_t slot);

size_t trusted(uint32_t* out, size_t cap);
// Replaces the MY_DEVICES list (already validated: real, distinct ids).
// Skips the flash write when nothing changed.
proto::ErrorCode set_trusted(const uint32_t* ids, size_t count);

struct Hit {
    uint8_t    slot       = 0;
    uint16_t   gen        = 0;
    Action     action     = Action::ReplyText;
    Permission permission = Permission::Everyone;
};

enum class Find : uint8_t { None, Denied, Hit };

// The enabled rule whose trigger equals the normalised command, and whether
// the sender may run it. LoRa RX task; no flash access.
Find find(const char* norm, size_t norm_len, Addressed how, const Inbound& in, Hit& out);

} // namespace landlink::features::auto_reply::store
