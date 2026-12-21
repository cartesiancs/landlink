#pragma once

// Client authentication rules (proto 15), platform-free so the native tests
// compile them as is. No Arduino, FreeRTOS or mbedtls here: the crypto calls
// live in client_auth.cpp and feed their results in.
//
// Model (see protocol.yaml, "Client authentication"):
//   - Each client holds an ECDSA P-256 key pair. The device stores up to
//     kMaxClients public keys: slot 0 is the OWNER (the first client ever,
//     claimed with no code), slots 1.. are MEMBERS enrolled with a TOTP.
//   - A known client proves itself by signing a fresh device nonce
//     (challenge-response, as in WebAuthn or SSH public key auth).
//   - An unknown client enters the owner's 6-digit TOTP (RFC 6238 over
//     HOTP, RFC 4226): HMAC-SHA1, 30 s step, T0 = 0.

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace landlink::features::client_auth::policy {

inline constexpr size_t   kMaxClients   = 8;
inline constexpr uint8_t  kOwnerSlot    = 0;
inline constexpr size_t   kPubKeyLen    = 65;   // P-256 uncompressed: 0x04 || X || Y
inline constexpr size_t   kSigLen       = 64;   // raw r || s
inline constexpr size_t   kNonceLen     = 32;
inline constexpr size_t   kSecretLen    = 20;   // RFC 4226 R6: 160 bits
inline constexpr size_t   kKeyIdLen     = 8;    // SHA-256(pub)[0..8]
inline constexpr size_t   kNameMax      = 24;
inline constexpr size_t   kHmacLen      = 20;   // SHA-1
inline constexpr size_t   kBoxIvLen     = 12;
inline constexpr size_t   kBoxTagLen    = 16;
inline constexpr size_t   kBoxLen       = kBoxIvLen + kSecretLen + kBoxTagLen;
inline constexpr uint32_t kNonceTtlMs   = 30000;
inline constexpr uint32_t kStepS        = 30;
inline constexpr uint32_t kCodeModulus  = 1000000;  // 6 digits

// Five wrong codes are free; after the fifth the OTP path locks for 60 s,
// and every further failure doubles it, up to an hour.
inline constexpr uint32_t kFreeFailures = 5;
inline constexpr uint32_t kBaseLockS    = 60;
inline constexpr uint32_t kMaxLockS     = 3600;

// Domain separation for every signature and for the K-sealing HKDF.
inline constexpr char kSigDomain[]  = "landlink-auth-v1";
inline constexpr char kHkdfInfo[]   = "landlink-auth-v1 totp";
inline constexpr size_t kSigDomainLen = sizeof(kSigDomain) - 1;
inline constexpr size_t kHkdfInfoLen  = sizeof(kHkdfInfo) - 1;

enum class Purpose : uint8_t { Prove = 1, Claim = 2, Otp = 3 };

// ---------------------------------------------------------------------------
// TOTP (RFC 6238 / RFC 4226)
// ---------------------------------------------------------------------------

// Time step of a Unix time in ms. 32 bits last until the year 6053.
inline uint32_t totp_counter(uint64_t epoch_ms) {
    return static_cast<uint32_t>(epoch_ms / 1000ULL / kStepS);
}

// The HMAC input: the counter as 8 bytes, big-endian.
inline void counter_bytes(uint32_t counter, uint8_t out[8]) {
    const uint64_t c = counter;
    for (int i = 7; i >= 0; --i) {
        out[i] = static_cast<uint8_t>((c >> (8 * (7 - i))) & 0xff);
    }
}

// RFC 4226 s5.3 dynamic truncation of an HMAC-SHA1 result, mod 10^6.
inline uint32_t hotp_truncate(const uint8_t hmac[kHmacLen]) {
    const unsigned off = hmac[kHmacLen - 1] & 0x0f;
    const uint32_t bin = (static_cast<uint32_t>(hmac[off] & 0x7f) << 24) |
                         (static_cast<uint32_t>(hmac[off + 1]) << 16) |
                         (static_cast<uint32_t>(hmac[off + 2]) << 8) |
                          static_cast<uint32_t>(hmac[off + 3]);
    return bin % kCodeModulus;
}

// Compare two codes in time independent of where they differ.
inline bool codes_equal(uint32_t a, uint32_t b) {
    uint32_t diff = a ^ b;
    diff |= diff >> 16;
    diff |= diff >> 8;
    diff |= diff >> 4;
    diff |= diff >> 2;
    diff |= diff >> 1;
    return (diff & 1u) == 0;
}

// Counters a code may match: T-1, T, T+1 (skew plus reading delay), each
// only if above `floor` (the last accepted counter, or the owner's T-2), so
// a code is good once and an older one never. Returns how many it wrote.
inline size_t window(uint32_t t, uint32_t floor, uint32_t out[3]) {
    size_t n = 0;
    // T first: the common case, and the one that becomes the new floor
    // when two counters would match the same digits.
    const int64_t order[3] = { static_cast<int64_t>(t),
                               static_cast<int64_t>(t) - 1,
                               static_cast<int64_t>(t) + 1 };
    for (int64_t c : order) {
        if (c < 0 || c > 0xFFFFFFFFLL) continue;
        if (static_cast<uint32_t>(c) <= floor) continue;
        out[n++] = static_cast<uint32_t>(c);
    }
    return n;
}

// The floor after the owner sets the clock: everything shown before the
// previous step is dead, the codes on screen now still work.
inline uint32_t floor_after_owner_time(uint32_t floor, uint32_t t) {
    const uint32_t cut = t >= 2 ? t - 2 : 0;
    return cut > floor ? cut : floor;
}

// ---------------------------------------------------------------------------
// Throttling
// ---------------------------------------------------------------------------

// Lock length after `fails` consecutive wrong codes (0 = no lock).
inline uint32_t lock_seconds(uint32_t fails) {
    if (fails < kFreeFailures) return 0;
    const uint32_t doublings = fails - kFreeFailures;
    if (doublings >= 6) return kMaxLockS;  // 60 << 6 = 3840 > cap
    const uint32_t s = kBaseLockS << doublings;
    return s > kMaxLockS ? kMaxLockS : s;
}

// Seconds left of the lock that started at `locked_at_ms` (millis()), 0 once
// over. A reboot restarts the clock from boot, which only lengthens it.
inline uint32_t lock_remaining_s(uint32_t fails, uint32_t locked_at_ms,
                                 uint32_t now_ms) {
    const uint32_t lock_ms = lock_seconds(fails) * 1000u;
    if (lock_ms == 0) return 0;
    const uint32_t elapsed = now_ms - locked_at_ms;
    if (elapsed >= lock_ms) return 0;
    return (lock_ms - elapsed + 999u) / 1000u;
}

// ---------------------------------------------------------------------------
// Nonce lifetime
// ---------------------------------------------------------------------------

inline bool nonce_fresh(bool issued, uint32_t issued_ms, uint32_t now_ms) {
    return issued && (now_ms - issued_ms) < kNonceTtlMs;
}

// ---------------------------------------------------------------------------
// Signed message
// ---------------------------------------------------------------------------

// Largest extra: claim = ECDH pub (65) + name_len (1) + name (24).
inline constexpr size_t kMaxExtra   = kPubKeyLen + 1 + kNameMax;
inline constexpr size_t kMsgHeadLen = kSigDomainLen + 1 + 4 + kNonceLen + kPubKeyLen;
inline constexpr size_t kMaxMsgLen  = kMsgHeadLen + kMaxExtra;

inline void put_u32_le(uint8_t* p, uint32_t v) {
    p[0] = static_cast<uint8_t>(v & 0xff);
    p[1] = static_cast<uint8_t>((v >> 8) & 0xff);
    p[2] = static_cast<uint8_t>((v >> 16) & 0xff);
    p[3] = static_cast<uint8_t>((v >> 24) & 0xff);
}

inline void put_u64_le(uint8_t* p, uint64_t v) {
    for (int i = 0; i < 8; ++i) p[i] = static_cast<uint8_t>((v >> (8 * i)) & 0xff);
}

// "landlink-auth-v1" || purpose || node_id u32 LE || nonce || client_pub || extra.
// Returns the length, 0 when `cap` is too small or extra too long.
inline size_t build_message(Purpose purpose, uint32_t node_id,
                            const uint8_t nonce[kNonceLen],
                            const uint8_t client_pub[kPubKeyLen],
                            const uint8_t* extra, size_t extra_len,
                            uint8_t* out, size_t cap) {
    if (extra_len > kMaxExtra || cap < kMsgHeadLen + extra_len) return 0;
    size_t pos = 0;
    std::memcpy(out + pos, kSigDomain, kSigDomainLen);  pos += kSigDomainLen;
    out[pos++] = static_cast<uint8_t>(purpose);
    put_u32_le(out + pos, node_id);                     pos += 4;
    std::memcpy(out + pos, nonce, kNonceLen);           pos += kNonceLen;
    std::memcpy(out + pos, client_pub, kPubKeyLen);     pos += kPubKeyLen;
    if (extra_len > 0) {
        std::memcpy(out + pos, extra, extra_len);
        pos += extra_len;
    }
    return pos;
}

// Claim extra: ECDH pub || name_len u8 || name.
inline size_t claim_extra(const uint8_t ecdh_pub[kPubKeyLen],
                          const uint8_t* name, size_t name_len,
                          uint8_t* out, size_t cap) {
    if (name_len > kNameMax || cap < kPubKeyLen + 1 + name_len) return 0;
    std::memcpy(out, ecdh_pub, kPubKeyLen);
    out[kPubKeyLen] = static_cast<uint8_t>(name_len);
    if (name_len > 0) std::memcpy(out + kPubKeyLen + 1, name, name_len);
    return kPubKeyLen + 1 + name_len;
}

// OTP extra: code u32 LE || client_ms u64 LE || name_len u8 || name.
inline size_t otp_extra(uint32_t code, uint64_t client_ms,
                        const uint8_t* name, size_t name_len,
                        uint8_t* out, size_t cap) {
    if (name_len > kNameMax || cap < 4 + 8 + 1 + name_len) return 0;
    put_u32_le(out, code);
    put_u64_le(out + 4, client_ms);
    out[12] = static_cast<uint8_t>(name_len);
    if (name_len > 0) std::memcpy(out + 13, name, name_len);
    return 13 + name_len;
}

// ---------------------------------------------------------------------------
// Client table
// ---------------------------------------------------------------------------

// A P-256 public key in uncompressed form starts with 0x04. The curve check
// itself is mbedtls_ecp_check_pubkey in client_auth.cpp.
inline bool pubkey_shape_ok(const uint8_t* p, size_t n) {
    return n == kPubKeyLen && p != nullptr && p[0] == 0x04;
}

// First free member slot (1..kMaxClients-1), or -1 when full.
inline int first_free_member_slot(const bool used[kMaxClients]) {
    for (size_t i = 1; i < kMaxClients; ++i) {
        if (!used[i]) return static_cast<int>(i);
    }
    return -1;
}

// Stored record of one client: [role u8][pub 65][name_len u8][name].
inline constexpr size_t kRecordMax = 1 + kPubKeyLen + 1 + kNameMax;

inline size_t pack_record(uint8_t role, const uint8_t pub[kPubKeyLen],
                          const uint8_t* name, size_t name_len,
                          uint8_t* out, size_t cap) {
    if (name_len > kNameMax || cap < 2 + kPubKeyLen + name_len) return 0;
    out[0] = role;
    std::memcpy(out + 1, pub, kPubKeyLen);
    out[1 + kPubKeyLen] = static_cast<uint8_t>(name_len);
    if (name_len > 0) std::memcpy(out + 2 + kPubKeyLen, name, name_len);
    return 2 + kPubKeyLen + name_len;
}

struct Record {
    uint8_t role = 0;
    uint8_t pub[kPubKeyLen] = {};
    uint8_t name_len = 0;
    char    name[kNameMax + 1] = {};
};

inline bool unpack_record(const uint8_t* in, size_t n, Record& out) {
    if (n < 2 + kPubKeyLen) return false;
    const size_t name_len = in[1 + kPubKeyLen];
    if (name_len > kNameMax || n != 2 + kPubKeyLen + name_len) return false;
    if (!pubkey_shape_ok(in + 1, kPubKeyLen)) return false;
    out.role = in[0];
    std::memcpy(out.pub, in + 1, kPubKeyLen);
    out.name_len = static_cast<uint8_t>(name_len);
    std::memcpy(out.name, in + 2 + kPubKeyLen, name_len);
    out.name[name_len] = '\0';
    return true;
}

} // namespace landlink::features::client_auth::policy
