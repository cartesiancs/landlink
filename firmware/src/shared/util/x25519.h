#pragma once

// Shared X25519 / RNG primitives. Originally inlined into lora_pairing; lifted
// here so the Meshtastic PKI module (mesh/crypto/pki) can use the same
// audited primitives without depending on the pairing feature slice.
//
// The RNG is a long-lived `mbedtls_entropy + mbedtls_ctr_drbg` pair seeded
// from the device's hardware entropy source by init_rng() at boot. The
// Arduino-ESP32 mbedtls is built without MBEDTLS_THREADING_C, so the DRBG
// has no lock of its own: every function here that touches it (keygen,
// ECDH, which draws blinding values, and random_callback) takes one shared
// lock. That makes them safe to call from any task, after init_rng().

#include <cstddef>
#include <cstdint>

namespace landlink::util::x25519 {

// Routes mbedtls allocations to internal RAM first and PSRAM second. The
// Arduino build pins mbedtls to internal RAM, which Wi-Fi, BLE and task
// stacks exhaust on classic ESP32 boards; X25519 then failed with
// MBEDTLS_ERR_MPI_ALLOC_FAILED. No effect on boards without PSRAM. Call once
// in setup(), before any task uses mbedtls.
bool install_mbedtls_allocator();

// Makes mbedtls take PSRAM first (true) or internal RAM first (false, the
// order install_mbedtls_allocator() sets) for the allocations that follow,
// on every task. For bursts that would otherwise drain internal RAM: one
// P-256 operation holds about 5 KB at once, nearly all a classic ESP32 has
// left. Blocks are freed with heap_caps_free either way, so they may cross a
// switch. Not nestable: client_auth is the only caller.
void mbedtls_prefer_psram(bool on);

// Creates the RNG lock and seeds the shared CTR-DRBG. Call once in setup(),
// before any task starts. Returns false only if mbedtls entropy seeding fails
// (very rare; treat as hardware fault); later calls retry the seeding.
bool init_rng();

// Generates a fresh Curve25519 keypair using the shared RNG. priv/pub are
// 32-byte little-endian scalars matching Meshtastic / RFC 7748 wire format.
bool make_keypair(uint8_t priv[32], uint8_t pub[32]);

// X25519 ECDH. shared[0..31] is filled with the raw scalar product (NOT yet
// hashed — callers that need a symmetric key must apply SHA-256 themselves,
// which is what the Meshtastic PKI module does).
bool compute_shared(const uint8_t priv[32],
                    const uint8_t peer_pub[32],
                    uint8_t       shared[32]);

// Wraps the shared CTR-DRBG so callers that already plumb a
// mbedtls-style RNG callback can reuse this seeded context without
// inheriting our internals.
int random_callback(void* unused, uint8_t* out, size_t len);

} // namespace landlink::util::x25519
