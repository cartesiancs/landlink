#pragma once

// Persistent client table and TOTP state (NVS namespace ll.auth, cleared by
// a factory reset). Keys:
//   c0..c7  one client per slot: [role][pub 65][name_len][name]
//           (auth_policy.h pack_record); c0 is the owner
//   k       the 20-byte TOTP secret, AES-GCM wrapped (hal::storage)
//   floor   highest TOTP counter no longer accepted
//   fails   wrong codes since the last success (drives the lockout)
//
// Not thread safe on its own: only client_auth's poll() (app_fsm task) and
// init() call it.

#include <cstddef>
#include <cstdint>

#include "features/client_auth/auth_policy.h"

namespace landlink::features::client_auth::store {

inline constexpr const char* kNamespace = "ll.auth";

// Loads everything into RAM. A half-written claim (secret without owner, or
// owner without secret) loads as unclaimed so the next client claims afresh.
void load();

bool claimed();
bool slot_used(size_t slot);
// Copy of a slot's record; false when empty.
bool get(size_t slot, policy::Record& out);
// Slot holding this public key, or -1.
int find(const uint8_t pub[policy::kPubKeyLen]);

// Writes the secret, then the owner record. False on a storage failure, in
// which case nothing is claimed.
bool claim(const uint8_t pub[policy::kPubKeyLen],
           const uint8_t* name, size_t name_len,
           const uint8_t secret[policy::kSecretLen]);

// Enrolls a member in the first free slot. Returns the slot, -1 when full,
// -2 on a storage failure.
int enroll(const uint8_t pub[policy::kPubKeyLen],
           const uint8_t* name, size_t name_len);

// Removes a member (never the owner). False when empty, the owner slot, or
// the write failed.
bool remove(size_t slot);

// The owner's TOTP secret; false when unclaimed.
bool secret(uint8_t out[policy::kSecretLen]);

uint32_t floor();
bool     set_floor(uint32_t floor);
uint32_t fails();
bool     set_fails(uint32_t fails);

} // namespace landlink::features::client_auth::store
