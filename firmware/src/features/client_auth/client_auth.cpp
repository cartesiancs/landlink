#include "client_auth.h"

#include <Arduino.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <mbedtls/ecdh.h>
#include <mbedtls/ecdsa.h>
#include <mbedtls/ecp.h>
#include <mbedtls/gcm.h>
#include <mbedtls/md.h>

#include <cstring>

#include "features/auto_reply/wall_clock.h"
#include "features/client_auth/auth_policy.h"
#include "features/client_auth/client_store.h"
#include "hal/cpu/cpu_clock.h"
#include "shared/config/owner_name.h"
#include "shared/protocol/tlv_tags.h"
#include "shared/util/hkdf.h"
#include "shared/util/log.h"
#include "shared/util/tlv.h"
#include "shared/util/x25519.h"
#include "transport/ble/gatt_server.h"
#include "transport/serial/serial_link.h"

namespace landlink::features::client_auth {

namespace {
constexpr const char* kTag = "auth";

using proto::AuthRole;
using proto::AuthStatus;
using proto::ErrorCode;
using proto::Opcode;
using proto::TlvTag;

// Largest CMD payload we accept here. The longest valid one, AUTH_CLAIM
// with a 24-byte name, is 159 B.
constexpr size_t kMaxPayload = 176;
// One command per link (two BLE centrals, the serial session) plus an
// owner TIME_SET note.
constexpr UBaseType_t kQueueDepth = 4;

enum class Kind : uint8_t { Cmd, OwnerTime };

struct Event {
    Kind     kind = Kind::Cmd;
    Origin   origin;
    uint8_t  op  = 0;
    uint8_t  seq = 0;
    uint16_t len = 0;
    uint8_t  data[kMaxPayload] = {};
};

QueueHandle_t s_queue   = nullptr;
uint32_t      s_node_id = 0;

// Challenge state per link: up to two BLE centrals plus the serial session.
// Only poll() (app_fsm task) touches it.
struct Pending {
    bool     used    = false;
    Origin   origin;
    bool     has_key = false;
    uint8_t  client_pub[policy::kPubKeyLen] = {};
    bool     nonce_issued = false;
    uint8_t  nonce[policy::kNonceLen] = {};
    uint32_t nonce_ms = 0;
    uint32_t touched_ms = 0;
};
Pending s_pending[3];

// millis() when the current OTP lock began. Boot counts as its start, so a
// power cycle never shortens a lock (fails survives in NVS).
uint32_t s_locked_at_ms = 0;

// ---------------------------------------------------------------------------
// Links
// ---------------------------------------------------------------------------

uint32_t current_epoch(const Origin& o) {
    if (o.link == Link::Serial) return transport::serial_link::session_epoch();
    return transport::ble::conn_epoch(o.conn);
}

bool same_link(const Origin& a, const Origin& b) {
    if (a.link != b.link) return false;
    return a.link == Link::Serial || a.conn == b.conn;
}

bool set_auth(const Origin& o, int8_t slot) {
    if (o.link == Link::Serial) {
        return transport::serial_link::set_session_auth(o.epoch, slot);
    }
    return transport::ble::set_conn_auth(o.conn, o.epoch, slot);
}

Pending* pending_for(const Origin& o, bool create) {
    Pending* oldest = nullptr;
    for (Pending& p : s_pending) {
        if (p.used && same_link(p.origin, o)) {
            if (p.origin.epoch == o.epoch) return &p;
            // Same handle or serial port, but a newer link: start over.
            if (!create) return nullptr;
            p = Pending{};
            p.used = true;
            p.origin = o;
            return &p;
        }
    }
    if (!create) return nullptr;
    for (Pending& p : s_pending) {
        // Free, or left behind by a link that has gone.
        if (!p.used || current_epoch(p.origin) != p.origin.epoch) {
            p = Pending{};
            p.used = true;
            p.origin = o;
            return &p;
        }
        if (oldest == nullptr || static_cast<int32_t>(p.touched_ms - oldest->touched_ms) < 0) {
            oldest = &p;
        }
    }
    *oldest = Pending{};
    oldest->used = true;
    oldest->origin = o;
    return oldest;
}

// Takes the link's nonce if it is still valid. Single use: whatever the
// proof turns out to be, the next attempt needs a new AUTH_HELLO.
bool take_nonce(Pending* p, uint8_t out[policy::kNonceLen]) {
    if (p == nullptr || !p->has_key) return false;
    const bool fresh = policy::nonce_fresh(p->nonce_issued, p->nonce_ms, millis());
    p->nonce_issued = false;
    if (!fresh) return false;
    std::memcpy(out, p->nonce, policy::kNonceLen);
    return true;
}

// ---------------------------------------------------------------------------
// Crypto (mbedtls)
// ---------------------------------------------------------------------------

int rng(void*, unsigned char* out, size_t len) {
    return util::x25519::random_callback(nullptr, out, len);
}

bool random_bytes(uint8_t* out, size_t len) {
    return rng(nullptr, out, len) == 0;
}

bool sha256(const uint8_t* in, size_t len, uint8_t out[32]) {
    const mbedtls_md_info_t* md = mbedtls_md_info_from_type(MBEDTLS_MD_SHA256);
    return md != nullptr && mbedtls_md(md, in, len, out) == 0;
}

bool hmac_sha1(const uint8_t* key, size_t key_len,
               const uint8_t* in, size_t len, uint8_t out[policy::kHmacLen]) {
    const mbedtls_md_info_t* md = mbedtls_md_info_from_type(MBEDTLS_MD_SHA1);
    return md != nullptr && mbedtls_md_hmac(md, key, key_len, in, len, out) == 0;
}

// A well-formed P-256 point (on the curve, not infinity).
bool point_valid(const uint8_t pub[policy::kPubKeyLen]) {
    if (!policy::pubkey_shape_ok(pub, policy::kPubKeyLen)) return false;
    mbedtls_ecp_group grp;
    mbedtls_ecp_point q;
    mbedtls_ecp_group_init(&grp);
    mbedtls_ecp_point_init(&q);
    const bool ok =
        mbedtls_ecp_group_load(&grp, MBEDTLS_ECP_DP_SECP256R1) == 0 &&
        mbedtls_ecp_point_read_binary(&grp, &q, pub, policy::kPubKeyLen) == 0 &&
        mbedtls_ecp_check_pubkey(&grp, &q) == 0;
    mbedtls_ecp_point_free(&q);
    mbedtls_ecp_group_free(&grp);
    return ok;
}

// ECDSA P-256 / SHA-256 over `msg`, signature as raw r || s (WebCrypto).
bool verify_sig(const uint8_t pub[policy::kPubKeyLen],
                const uint8_t* msg, size_t msg_len,
                const uint8_t sig[policy::kSigLen]) {
    uint8_t hash[32];
    if (!sha256(msg, msg_len, hash)) return false;
    mbedtls_ecp_group grp;
    mbedtls_ecp_point q;
    mbedtls_mpi r;
    mbedtls_mpi s;
    mbedtls_ecp_group_init(&grp);
    mbedtls_ecp_point_init(&q);
    mbedtls_mpi_init(&r);
    mbedtls_mpi_init(&s);
    const bool ok =
        mbedtls_ecp_group_load(&grp, MBEDTLS_ECP_DP_SECP256R1) == 0 &&
        mbedtls_ecp_point_read_binary(&grp, &q, pub, policy::kPubKeyLen) == 0 &&
        mbedtls_ecp_check_pubkey(&grp, &q) == 0 &&
        mbedtls_mpi_read_binary(&r, sig, 32) == 0 &&
        mbedtls_mpi_read_binary(&s, sig + 32, 32) == 0 &&
        mbedtls_ecdsa_verify(&grp, hash, sizeof(hash), &q, &r, &s) == 0;
    mbedtls_mpi_free(&s);
    mbedtls_mpi_free(&r);
    mbedtls_ecp_point_free(&q);
    mbedtls_ecp_group_free(&grp);
    return ok;
}

// Seals K for the owner: ephemeral P-256 ECDH with the client's ephemeral
// key, HKDF-SHA256 (salt = nonce, info = kHkdfInfo || node_id), AES-256-GCM.
bool seal_secret(const uint8_t client_ecdh[policy::kPubKeyLen],
                 const uint8_t nonce[policy::kNonceLen],
                 const uint8_t secret[policy::kSecretLen],
                 uint8_t eph_pub[policy::kPubKeyLen],
                 uint8_t box[policy::kBoxLen]) {
    uint8_t shared[32];
    bool ok = false;
    {
        mbedtls_ecp_group grp;
        mbedtls_mpi d;
        mbedtls_mpi z;
        mbedtls_ecp_point q;
        mbedtls_ecp_point qp;
        mbedtls_ecp_group_init(&grp);
        mbedtls_mpi_init(&d);
        mbedtls_mpi_init(&z);
        mbedtls_ecp_point_init(&q);
        mbedtls_ecp_point_init(&qp);
        size_t olen = 0;
        ok = mbedtls_ecp_group_load(&grp, MBEDTLS_ECP_DP_SECP256R1) == 0 &&
             mbedtls_ecp_point_read_binary(&grp, &qp, client_ecdh, policy::kPubKeyLen) == 0 &&
             mbedtls_ecp_check_pubkey(&grp, &qp) == 0 &&
             mbedtls_ecp_gen_keypair(&grp, &d, &q, rng, nullptr) == 0 &&
             mbedtls_ecdh_compute_shared(&grp, &z, &qp, &d, rng, nullptr) == 0 &&
             mbedtls_mpi_write_binary(&z, shared, sizeof(shared)) == 0 &&
             mbedtls_ecp_point_write_binary(&grp, &q, MBEDTLS_ECP_PF_UNCOMPRESSED,
                                            &olen, eph_pub, policy::kPubKeyLen) == 0 &&
             olen == policy::kPubKeyLen;
        mbedtls_ecp_point_free(&qp);
        mbedtls_ecp_point_free(&q);
        mbedtls_mpi_free(&z);
        mbedtls_mpi_free(&d);
        mbedtls_ecp_group_free(&grp);
    }
    if (!ok) return false;

    uint8_t node[4];
    policy::put_u32_le(node, s_node_id);
    uint8_t info[policy::kHkdfInfoLen + 4];
    std::memcpy(info, policy::kHkdfInfo, policy::kHkdfInfoLen);
    std::memcpy(info + policy::kHkdfInfoLen, node, 4);
    uint8_t kek[32];
    ok = landlink::hkdf_sha256(nonce, policy::kNonceLen, shared, sizeof(shared),
                               info, sizeof(info), kek, sizeof(kek));
    std::memset(shared, 0, sizeof(shared));
    if (!ok) return false;

    uint8_t* iv  = box;
    uint8_t* ct  = box + policy::kBoxIvLen;
    uint8_t* tag = ct + policy::kSecretLen;
    if (!random_bytes(iv, policy::kBoxIvLen)) return false;
    mbedtls_gcm_context gcm;
    mbedtls_gcm_init(&gcm);
    ok = mbedtls_gcm_setkey(&gcm, MBEDTLS_CIPHER_ID_AES, kek, 256) == 0 &&
         mbedtls_gcm_crypt_and_tag(&gcm, MBEDTLS_GCM_ENCRYPT, policy::kSecretLen,
                                   iv, policy::kBoxIvLen, node, sizeof(node),
                                   secret, ct, policy::kBoxTagLen, tag) == 0;
    mbedtls_gcm_free(&gcm);
    std::memset(kek, 0, sizeof(kek));
    return ok;
}

uint32_t code_at(const uint8_t secret[policy::kSecretLen], uint32_t counter, bool& ok) {
    uint8_t msg[8];
    policy::counter_bytes(counter, msg);
    uint8_t mac[policy::kHmacLen];
    ok = hmac_sha1(secret, policy::kSecretLen, msg, sizeof(msg), mac);
    return ok ? policy::hotp_truncate(mac) : 0;
}

bool key_id(const uint8_t pub[policy::kPubKeyLen], uint8_t out[policy::kKeyIdLen]) {
    uint8_t hash[32];
    if (!sha256(pub, policy::kPubKeyLen, hash)) return false;
    std::memcpy(out, hash, policy::kKeyIdLen);
    return true;
}

// ---------------------------------------------------------------------------
// Replies
// ---------------------------------------------------------------------------

void reply_error_retry(const Origin& o, uint8_t seq, ErrorCode code, uint32_t retry_s) {
    uint8_t buf[3 + 4];
    landlink::TlvBuilder b(buf, sizeof(buf));
    b.put_u8(TlvTag::ERR_CODE, static_cast<uint8_t>(code));
    if (retry_s > 0) {
        b.put_u16(TlvTag::AUTH_RETRY_S,
                  static_cast<uint16_t>(retry_s > 0xFFFF ? 0xFFFF : retry_s));
    }
    (void)reply(o, Opcode::ERROR, seq, b.data(), b.size());
}

uint32_t lock_remaining_s() {
    return policy::lock_remaining_s(store::fails(), s_locked_at_ms, millis());
}

// ---------------------------------------------------------------------------
// Handlers (app_fsm task, through poll())
// ---------------------------------------------------------------------------

// Reads an optional AUTH_CLIENT_NAME: <= kNameMax bytes of clean UTF-8.
bool read_name(landlink::TlvReader& r, const uint8_t*& name, size_t& len) {
    name = nullptr;
    len = 0;
    landlink::Tlv t;
    if (!r.find(TlvTag::AUTH_CLIENT_NAME, t)) return true;
    if (t.len > policy::kNameMax || !owner_name::is_clean_utf8(t.data, t.len)) return false;
    name = t.data;
    len = t.len;
    return true;
}

bool read_fixed(landlink::TlvReader& r, TlvTag tag, size_t len, const uint8_t*& out) {
    landlink::Tlv t;
    if (!r.find(tag, t) || t.len != len) return false;
    out = t.data;
    return true;
}

void on_hello(const Origin& o, uint8_t seq, const uint8_t* payload, size_t len) {
    landlink::TlvReader r(payload, len);
    const uint8_t* pub = nullptr;
    if (!read_fixed(r, TlvTag::AUTH_CLIENT_KEY, policy::kPubKeyLen, pub) || !point_valid(pub)) {
        reply_error(o, seq, ErrorCode::BAD_ARG);
        return;
    }
    Pending* p = pending_for(o, /*create=*/true);
    // A link proves one client at a time: starting over drops what it had.
    (void)set_auth(o, -1);
    std::memcpy(p->client_pub, pub, policy::kPubKeyLen);
    p->has_key = true;
    p->touched_ms = millis();
    if (!random_bytes(p->nonce, policy::kNonceLen)) {
        p->nonce_issued = false;
        reply_error(o, seq, ErrorCode::INTERNAL);
        return;
    }
    p->nonce_issued = true;
    p->nonce_ms = millis();

    AuthStatus status = AuthStatus::UNCLAIMED;
    int slot = -1;
    if (store::claimed()) {
        slot = store::find(pub);
        status = slot >= 0 ? AuthStatus::KNOWN : AuthStatus::UNKNOWN;
    }
    uint8_t buf[3 + (2 + policy::kNonceLen) + 3 + 4];
    landlink::TlvBuilder b(buf, sizeof(buf));
    b.put_u8(TlvTag::AUTH_STATUS, static_cast<uint8_t>(status));
    b.put(TlvTag::AUTH_NONCE, p->nonce, static_cast<uint8_t>(policy::kNonceLen));
    if (slot >= 0) {
        b.put_u8(TlvTag::AUTH_ROLE, static_cast<uint8_t>(
            slot == policy::kOwnerSlot ? AuthRole::OWNER : AuthRole::MEMBER));
    }
    if (status == AuthStatus::UNKNOWN) {
        const uint32_t retry = lock_remaining_s();
        if (retry > 0) b.put_u16(TlvTag::AUTH_RETRY_S, static_cast<uint16_t>(retry));
    }
    (void)reply(o, Opcode::AUTH_CHALLENGE, seq, b.data(), b.size());
}

// AUTH_RESULT, with K sealed to `ecdh` when given (owner only).
void send_result(const Origin& o, uint8_t seq, int slot,
                 const uint8_t* ecdh, const uint8_t nonce[policy::kNonceLen]) {
    uint8_t buf[3 + (2 + policy::kPubKeyLen) + (2 + policy::kBoxLen)];
    landlink::TlvBuilder b(buf, sizeof(buf));
    const bool owner = slot == policy::kOwnerSlot;
    b.put_u8(TlvTag::AUTH_ROLE, static_cast<uint8_t>(owner ? AuthRole::OWNER : AuthRole::MEMBER));
    if (owner && ecdh != nullptr) {
        uint8_t secret[policy::kSecretLen];
        uint8_t eph[policy::kPubKeyLen];
        uint8_t box[policy::kBoxLen];
        const bool sealed = store::secret(secret) && seal_secret(ecdh, nonce, secret, eph, box);
        std::memset(secret, 0, sizeof(secret));
        if (!sealed) {
            reply_error(o, seq, ErrorCode::CRYPTO_FAIL);
            return;
        }
        b.put(TlvTag::AUTH_ECDH_PUB, eph, static_cast<uint8_t>(policy::kPubKeyLen));
        b.put(TlvTag::AUTH_SECRET_BOX, box, static_cast<uint8_t>(policy::kBoxLen));
    }
    (void)reply(o, Opcode::AUTH_RESULT, seq, b.data(), b.size());
}

void log_client(const char* what, const uint8_t pub[policy::kPubKeyLen], int slot) {
    uint8_t id[policy::kKeyIdLen] = {};
    (void)key_id(pub, id);
    LL_LOG_I(kTag, "%s: slot %d key %02x%02x%02x%02x", what, slot, id[0], id[1], id[2], id[3]);
}

void on_prove(const Origin& o, uint8_t seq, const uint8_t* payload, size_t len) {
    Pending* p = pending_for(o, /*create=*/false);
    uint8_t nonce[policy::kNonceLen];
    if (!take_nonce(p, nonce)) {
        reply_error(o, seq, ErrorCode::BAD_STATE);
        return;
    }
    landlink::TlvReader r(payload, len);
    const uint8_t* sig = nullptr;
    if (!read_fixed(r, TlvTag::AUTH_SIG, policy::kSigLen, sig)) {
        reply_error(o, seq, ErrorCode::BAD_ARG);
        return;
    }
    const uint8_t* ecdh = nullptr;
    landlink::Tlv t;
    if (r.find(TlvTag::AUTH_ECDH_PUB, t)) {
        if (t.len != policy::kPubKeyLen) {
            reply_error(o, seq, ErrorCode::BAD_ARG);
            return;
        }
        ecdh = t.data;
    }
    // Looked up again: the client may have been removed since its HELLO.
    const int slot = store::find(p->client_pub);
    uint8_t msg[policy::kMaxMsgLen];
    const size_t n = policy::build_message(policy::Purpose::Prove, s_node_id, nonce,
                                           p->client_pub, ecdh,
                                           ecdh != nullptr ? policy::kPubKeyLen : 0,
                                           msg, sizeof(msg));
    if (slot < 0 || n == 0 || !verify_sig(p->client_pub, msg, n, sig)) {
        LL_LOG_W(kTag, "prove refused");
        reply_error(o, seq, ErrorCode::AUTH_FAILED);
        return;
    }
    if (!set_auth(o, static_cast<int8_t>(slot))) return;  // link gone
    log_client("authenticated", p->client_pub, slot);
    send_result(o, seq, slot, ecdh, nonce);
}

void on_claim(const Origin& o, uint8_t seq, const uint8_t* payload, size_t len) {
    Pending* p = pending_for(o, /*create=*/false);
    uint8_t nonce[policy::kNonceLen];
    if (!take_nonce(p, nonce) || store::claimed()) {
        reply_error(o, seq, ErrorCode::BAD_STATE);
        return;
    }
    landlink::TlvReader r(payload, len);
    const uint8_t* ecdh = nullptr;
    const uint8_t* sig = nullptr;
    const uint8_t* name = nullptr;
    size_t name_len = 0;
    if (!read_fixed(r, TlvTag::AUTH_ECDH_PUB, policy::kPubKeyLen, ecdh) ||
        !read_fixed(r, TlvTag::AUTH_SIG, policy::kSigLen, sig) ||
        !read_name(r, name, name_len)) {
        reply_error(o, seq, ErrorCode::BAD_ARG);
        return;
    }
    uint8_t extra[policy::kMaxExtra];
    const size_t extra_len = policy::claim_extra(ecdh, name, name_len, extra, sizeof(extra));
    uint8_t msg[policy::kMaxMsgLen];
    const size_t n = policy::build_message(policy::Purpose::Claim, s_node_id, nonce,
                                           p->client_pub, extra, extra_len, msg, sizeof(msg));
    if (extra_len == 0 || n == 0 || !verify_sig(p->client_pub, msg, n, sig)) {
        LL_LOG_W(kTag, "claim refused: bad signature");
        reply_error(o, seq, ErrorCode::AUTH_FAILED);
        return;
    }
    if (!point_valid(ecdh)) {
        reply_error(o, seq, ErrorCode::BAD_ARG);
        return;
    }
    uint8_t secret[policy::kSecretLen];
    if (!random_bytes(secret, sizeof(secret))) {
        reply_error(o, seq, ErrorCode::INTERNAL);
        return;
    }
    const bool stored = store::claim(p->client_pub, name, name_len, secret);
    std::memset(secret, 0, sizeof(secret));
    if (!stored) {
        reply_error(o, seq, ErrorCode::STORAGE_FAIL);
        return;
    }
    if (!set_auth(o, static_cast<int8_t>(policy::kOwnerSlot))) return;
    log_client("claimed", p->client_pub, policy::kOwnerSlot);
    // If this reply is lost, the owner proves its key next time and asks for
    // K again with AUTH_PROVE + AUTH_ECDH_PUB.
    send_result(o, seq, policy::kOwnerSlot, ecdh, nonce);
}

void on_otp(const Origin& o, uint8_t seq, const uint8_t* payload, size_t len) {
    Pending* p = pending_for(o, /*create=*/false);
    uint8_t nonce[policy::kNonceLen];
    if (!take_nonce(p, nonce) || !store::claimed() || store::find(p->client_pub) >= 0) {
        reply_error(o, seq, ErrorCode::BAD_STATE);
        return;
    }
    const uint32_t locked = lock_remaining_s();
    if (locked > 0) {
        reply_error_retry(o, seq, ErrorCode::AUTH_LOCKED, locked);
        return;
    }
    bool used[policy::kMaxClients];
    for (size_t i = 0; i < policy::kMaxClients; ++i) used[i] = store::slot_used(i);
    if (policy::first_free_member_slot(used) < 0) {
        reply_error(o, seq, ErrorCode::NO_SPACE);
        return;
    }

    landlink::TlvReader r(payload, len);
    const uint8_t* code_raw = nullptr;
    const uint8_t* ms_raw = nullptr;
    const uint8_t* sig = nullptr;
    const uint8_t* name = nullptr;
    size_t name_len = 0;
    if (!read_fixed(r, TlvTag::OTP_CODE, 4, code_raw) ||
        !read_fixed(r, TlvTag::TIMESTAMP_MS, 8, ms_raw) ||
        !read_fixed(r, TlvTag::AUTH_SIG, policy::kSigLen, sig) ||
        !read_name(r, name, name_len)) {
        reply_error(o, seq, ErrorCode::BAD_ARG);
        return;
    }
    const uint32_t code = static_cast<uint32_t>(code_raw[0]) |
                          (static_cast<uint32_t>(code_raw[1]) << 8) |
                          (static_cast<uint32_t>(code_raw[2]) << 16) |
                          (static_cast<uint32_t>(code_raw[3]) << 24);
    uint64_t client_ms = 0;
    for (int i = 7; i >= 0; --i) client_ms = (client_ms << 8) | ms_raw[i];

    uint8_t extra[policy::kMaxExtra];
    const size_t extra_len = policy::otp_extra(code, client_ms, name, name_len, extra, sizeof(extra));
    uint8_t msg[policy::kMaxMsgLen];
    const size_t n = policy::build_message(policy::Purpose::Otp, s_node_id, nonce,
                                           p->client_pub, extra, extra_len, msg, sizeof(msg));
    bool sig_ok = extra_len != 0 && n != 0 && verify_sig(p->client_pub, msg, n, sig);

    // The device's own clock when it has one; otherwise the client's, which
    // the floor keeps from reaching back to codes already spent.
    uint64_t now_ms = 0;
    const bool trusted = auto_reply::wall_clock::now(now_ms);
    if (!trusted) now_ms = client_ms;

    bool matched = false;
    uint32_t matched_counter = 0;
    uint8_t secret[policy::kSecretLen];
    if (sig_ok && code < policy::kCodeModulus && store::secret(secret)) {
        uint32_t window[3];
        const size_t count = policy::window(policy::totp_counter(now_ms), store::floor(), window);
        // Every candidate is computed, so the time taken does not say which
        // step matched.
        for (size_t i = 0; i < count; ++i) {
            bool ok = false;
            const uint32_t expected = code_at(secret, window[i], ok);
            if (ok && policy::codes_equal(expected, code) && !matched) {
                matched = true;
                matched_counter = window[i];
            }
        }
        std::memset(secret, 0, sizeof(secret));
    }

    if (!matched) {
        const uint32_t fails = store::fails() + 1;
        (void)store::set_fails(fails);
        const uint32_t lock = policy::lock_seconds(fails);
        if (lock > 0) s_locked_at_ms = millis();
        LL_LOG_W(kTag, "otp refused (%s, %u failure(s), lock %u s)",
                 sig_ok ? "wrong code" : "bad signature",
                 static_cast<unsigned>(fails), static_cast<unsigned>(lock));
        reply_error_retry(o, seq, ErrorCode::AUTH_FAILED, lock);
        return;
    }

    (void)store::set_floor(matched_counter);
    (void)store::set_fails(0);
    if (!trusted) (void)auto_reply::wall_clock::set_host_time(client_ms);
    const int slot = store::enroll(p->client_pub, name, name_len);
    if (slot < 0) {
        reply_error(o, seq, slot == -1 ? ErrorCode::NO_SPACE : ErrorCode::STORAGE_FAIL);
        return;
    }
    if (!set_auth(o, static_cast<int8_t>(slot))) return;
    log_client("enrolled", p->client_pub, slot);
    send_result(o, seq, slot, nullptr, nonce);
}

// Owner-only commands need the link to be authenticated as slot 0.
bool require_owner(const Origin& o, uint8_t seq) {
    const int8_t slot = auth_slot(o);
    if (slot < 0) {
        reply_error(o, seq, ErrorCode::UNAUTHED);
        return false;
    }
    if (slot != static_cast<int8_t>(policy::kOwnerSlot)) {
        reply_error(o, seq, ErrorCode::NOT_OWNER);
        return false;
    }
    return true;
}

void on_clients_get(const Origin& o, uint8_t seq) {
    if (!require_owner(o, seq)) return;
    uint8_t count = 0;
    for (size_t i = 0; i < policy::kMaxClients; ++i) {
        policy::Record rec;
        if (!store::get(i, rec)) continue;
        uint8_t id[policy::kKeyIdLen];
        if (!key_id(rec.pub, id)) continue;
        uint8_t buf[3 + 3 + (2 + policy::kKeyIdLen) + (2 + policy::kNameMax)];
        landlink::TlvBuilder b(buf, sizeof(buf));
        b.put_u8(TlvTag::AUTH_SLOT, static_cast<uint8_t>(i));
        b.put_u8(TlvTag::AUTH_ROLE, static_cast<uint8_t>(
            i == policy::kOwnerSlot ? AuthRole::OWNER : AuthRole::MEMBER));
        b.put(TlvTag::AUTH_KEY_ID, id, static_cast<uint8_t>(policy::kKeyIdLen));
        b.put(TlvTag::AUTH_CLIENT_NAME, reinterpret_cast<const uint8_t*>(rec.name), rec.name_len);
        if (reply(o, Opcode::AUTH_CLIENT_RESULT, seq, b.data(), b.size())) ++count;
        // Paced like other streamed answers, so the BLE buffers keep up.
        vTaskDelay(pdMS_TO_TICKS(20));
    }
    uint8_t buf[3];
    landlink::TlvBuilder b(buf, sizeof(buf));
    b.put_u8(TlvTag::AUTH_CLIENT_COUNT, count);
    (void)reply(o, Opcode::AUTH_CLIENTS_DONE, seq, b.data(), b.size());
}

void on_client_remove(const Origin& o, uint8_t seq, const uint8_t* payload, size_t len) {
    if (!require_owner(o, seq)) return;
    landlink::TlvReader r(payload, len);
    const uint8_t* slot_raw = nullptr;
    const uint8_t* id = nullptr;
    if (!read_fixed(r, TlvTag::AUTH_SLOT, 1, slot_raw) ||
        !read_fixed(r, TlvTag::AUTH_KEY_ID, policy::kKeyIdLen, id)) {
        reply_error(o, seq, ErrorCode::BAD_ARG);
        return;
    }
    const size_t slot = slot_raw[0];
    if (slot == policy::kOwnerSlot || slot >= policy::kMaxClients) {
        reply_error(o, seq, ErrorCode::BAD_ARG);
        return;
    }
    policy::Record rec;
    if (!store::get(slot, rec)) {
        reply_error(o, seq, ErrorCode::NOT_FOUND);
        return;
    }
    uint8_t actual[policy::kKeyIdLen];
    if (!key_id(rec.pub, actual) || std::memcmp(actual, id, policy::kKeyIdLen) != 0) {
        reply_error(o, seq, ErrorCode::BAD_ARG);
        return;
    }
    if (!store::remove(slot)) {
        reply_error(o, seq, ErrorCode::STORAGE_FAIL);
        return;
    }
    log_client("removed", rec.pub, static_cast<int>(slot));
    uint8_t buf[3];
    landlink::TlvBuilder b(buf, sizeof(buf));
    b.put_u8(TlvTag::AUTH_SLOT, static_cast<uint8_t>(slot));
    (void)reply(o, Opcode::AUTH_CLIENT_RESULT, seq, b.data(), b.size());
    // After the answer: the removed client's live link loses its auth now.
    transport::ble::revoke_auth_slot(static_cast<int8_t>(slot));
    transport::serial_link::revoke_auth_slot(static_cast<int8_t>(slot));
}

void on_owner_time() {
    uint64_t now_ms = 0;
    if (!auto_reply::wall_clock::now(now_ms)) return;
    const uint32_t next =
        policy::floor_after_owner_time(store::floor(), policy::totp_counter(now_ms));
    if (next != store::floor()) (void)store::set_floor(next);
}

void handle(const Event& ev) {
    if (ev.kind == Kind::OwnerTime) {
        on_owner_time();
        return;
    }
    // The link may have closed while this waited in the queue.
    if (current_epoch(ev.origin) != ev.origin.epoch) return;
    const auto op = static_cast<Opcode>(ev.op);
    // P-256 work (signature checks, ECDH) takes about 2 s per operation at
    // the 80 MHz power-saving clock; run it at full speed.
    const bool heavy =
        op == Opcode::AUTH_PROVE || op == Opcode::AUTH_CLAIM || op == Opcode::AUTH_OTP;
    if (heavy) {
        hal::cpu::boost_begin();
#if CONFIG_IDF_TARGET_ESP32
        // Classic ESP32: its ~5 KB of mbedtls scratch would leave internal
        // RAM nearly empty for the radio stacks meanwhile; use PSRAM.
        util::x25519::mbedtls_prefer_psram(true);
#endif
    }
    switch (op) {
    case Opcode::AUTH_HELLO:         on_hello(ev.origin, ev.seq, ev.data, ev.len); break;
    case Opcode::AUTH_PROVE:         on_prove(ev.origin, ev.seq, ev.data, ev.len); break;
    case Opcode::AUTH_CLAIM:         on_claim(ev.origin, ev.seq, ev.data, ev.len); break;
    case Opcode::AUTH_OTP:           on_otp(ev.origin, ev.seq, ev.data, ev.len); break;
    case Opcode::AUTH_CLIENTS_GET:   on_clients_get(ev.origin, ev.seq); break;
    case Opcode::AUTH_CLIENT_REMOVE: on_client_remove(ev.origin, ev.seq, ev.data, ev.len); break;
    default: break;
    }
    if (heavy) {
#if CONFIG_IDF_TARGET_ESP32
        util::x25519::mbedtls_prefer_psram(false);
#endif
        hal::cpu::boost_end();
    }
}

bool enqueue(const Event& ev) {
    return s_queue != nullptr && xQueueSend(s_queue, &ev, 0) == pdTRUE;
}
} // namespace

bool init(uint32_t node_id) {
    if (s_queue != nullptr) return true;
    s_node_id = node_id;
    store::load();
    s_locked_at_ms = millis();
    s_queue = xQueueCreate(kQueueDepth, sizeof(Event));
    if (s_queue == nullptr) {
        LL_LOG_E(kTag, "queue alloc failed");
        return false;
    }
    return true;
}

void poll() {
    if (s_queue == nullptr) return;
    // WHY static: an Event is ~190 B and poll() runs on one task only.
    static Event ev;
    if (xQueueReceive(s_queue, &ev, 0) == pdTRUE) handle(ev);
}

bool handles(Opcode op) {
    switch (op) {
    case Opcode::AUTH_HELLO:
    case Opcode::AUTH_PROVE:
    case Opcode::AUTH_CLAIM:
    case Opcode::AUTH_OTP:
    case Opcode::AUTH_CLIENTS_GET:
    case Opcode::AUTH_CLIENT_REMOVE:
        return true;
    default:
        return false;
    }
}

bool post(const Origin& origin, Opcode op, uint8_t seq,
          const uint8_t* payload, size_t len) {
    if (len > kMaxPayload) {
        reply_error(origin, seq, ErrorCode::BAD_ARG);
        return true;
    }
    Event ev;
    ev.kind = Kind::Cmd;
    ev.origin = origin;
    ev.op = static_cast<uint8_t>(op);
    ev.seq = seq;
    ev.len = static_cast<uint16_t>(len);
    if (len > 0) std::memcpy(ev.data, payload, len);
    return enqueue(ev);
}

int8_t auth_slot(const Origin& o) {
    if (o.link == Link::Serial) return transport::serial_link::session_auth(o.epoch);
    return transport::ble::conn_auth(o.conn, o.epoch);
}

bool reply(const Origin& o, Opcode op, uint8_t seq, const uint8_t* payload, size_t len) {
    if (o.link == Link::Serial) {
        return transport::serial_link::reply_evt(o.epoch, op, seq, payload, len);
    }
    return transport::ble::notify_evt_to(o.conn, o.epoch, op, seq, payload, len);
}

void reply_error(const Origin& o, uint8_t seq, ErrorCode code) {
    reply_error_retry(o, seq, code, 0);
}

void note_owner_time() {
    Event ev;
    ev.kind = Kind::OwnerTime;
    (void)enqueue(ev);
}

} // namespace landlink::features::client_auth
