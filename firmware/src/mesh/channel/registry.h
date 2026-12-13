#pragma once

// Channel registry. Single canonical channel array used by the Meshtastic
// router and the Wi-Fi mesh. A channel is the Meshtastic concept of a
// (name, PSK) pair: max 8 slots indexed 0..7, slot 0 is "Primary" and cannot
// be deleted.
//
// For each slot we precompute:
//   * key     - expanded ChannelKey (16 or 32 B), used for Meshtastic AES-CTR
//               encrypt/decrypt.
//   * mt_hash - Meshtastic 1-byte channel hash (header byte 13) used to filter
//               incoming frames before a decrypt attempt.
//
// Concurrency: readers on different tasks and cores (lora_rx, the senders,
// the Wi-Fi mesh, the command tasks) only ever get copies, taken under a
// short lock, so a slot is never seen half-written. Writers are serialized,
// build the new slot off to the side, persist it, and swap it in at the end:
// a failed NVS write leaves the previous slot in place.
//
// Persistence: NVS namespace "ll.ch". Per slot N in 0..7:
//   nN (plain blob): UTF-8 name (no NUL, <=12 B)
//   pN (wrapped):    raw PSK bytes (1/16/32)
//   rN (plain u8):   role
//   lN (plain u8):   psk_raw_len (so reader knows blob length unambiguously)
//
// Migration: on init_from_nvs(), if slot 0 is empty and the legacy
// `ll.net/key` (32-B wrapped network key) exists, it is copied into slot 0
// with name "Primary" and role=primary so already-paired Landlink devices
// preserve their network key across the upgrade. Otherwise slot 0 is seeded
// with (active preset name, PSK index 1), the canonical Meshtastic default
// ("LongFast" on the default preset).
//
// Modem presets: upstream hashes an unnamed primary channel with the active
// preset's name, so stock nodes on MediumFast use "MediumFast". Unnamed slots
// hash with the active preset name (shared/config/modem_preset.h), and a
// primary channel still named after a preset follows the preset (see
// follow_preset()).

#include <cstddef>
#include <cstdint>

#include "mesh/meshtastic/channel.h"

namespace landlink::mesh::channel {

inline constexpr uint8_t kMaxSlots         = 8;
inline constexpr uint8_t kMaxNameBytes     = 12;

enum Role : uint8_t {
    RolePrimary   = 0,
    RoleSecondary = 1,
    RoleDisabled  = 2,
};

struct Slot {
    bool                       occupied     = false;
    uint8_t                    index        = 0;
    char                       name[kMaxNameBytes + 1] = { 0 };  // +NUL
    uint8_t                    role         = RoleSecondary;
    uint8_t                    psk_raw[32]  = { 0 };
    uint8_t                    psk_raw_len  = 0;                 // 1 / 16 / 32
    meshtastic::ChannelKey     key;
    uint8_t                    mt_hash      = 0;
};

// What the routers need to encrypt or decrypt on a slot.
struct Crypto {
    meshtastic::ChannelKey key;
    uint8_t                mt_hash = 0;
};

// Load all slots from NVS and run migration. Idempotent; safe to call once
// at boot. Returns true on success (incl. fresh device with no NVS yet).
bool init_from_nvs();

// Copies slot `index` into `out`. Returns false (out untouched) when the
// slot is unoccupied or out of range.
bool get(uint8_t index, Slot& out);

// Copies only the key and hash of slot `index` (smaller than a Slot, for the
// per-frame paths). Returns false when the slot is unoccupied.
bool get_crypto(uint8_t index, Crypto& out);

// True when slot `index` is occupied.
bool occupied(uint8_t index);

// Snapshot occupied slots, sorted by index. `out` must hold up to kMaxSlots
// entries. Returns the number written.
size_t list(Slot* out, size_t cap);

// Upsert a slot. Validates index (0..7), name length (<=12 B, may be empty
// to use the index as the display name), PSK length (1/16/32). Recomputes
// derived keys + hash, persists to NVS, then replaces the slot. On failure
// the previous slot stays as it was.
bool add_or_update(uint8_t index,
                   const char* name,
                   const uint8_t* psk_raw, size_t psk_raw_len,
                   uint8_t role);

// Remove a slot. Refuses index 0 (Primary is mandatory) and keeps the slot
// when clearing it from NVS fails.
bool remove(uint8_t index);

// Monotonic counter incremented after each successful mutation. Consumers
// that cache derived keys read it before copying a slot and recompute when
// it moves.
uint32_t epoch();

// Bring the registry in line with the active modem preset
// (modem_preset::get()). Rehashes unnamed slots and, when slot 0 still
// carries a preset's default name ("LongFast", ...) that differs from the
// active one, renames it to the active preset's name (PSK and role kept) and
// persists it. A name the user chose is left alone. Returns true when slot 0
// was renamed, so the caller can tell the host. The epoch moves on any
// change.
bool follow_preset();

} // namespace landlink::mesh::channel
