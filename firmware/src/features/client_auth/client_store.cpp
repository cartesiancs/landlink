#include "client_store.h"

#include <cstring>

#include "hal/storage/storage.h"
#include "shared/util/log.h"

namespace landlink::features::client_auth::store {

namespace {
constexpr const char* kTag = "auth";
constexpr const char* kSecretKey = "k";
constexpr const char* kFloorKey  = "floor";
constexpr const char* kFailsKey  = "fails";

bool           s_used[policy::kMaxClients] = {};
policy::Record s_rec[policy::kMaxClients];
uint8_t        s_secret[policy::kSecretLen] = {};
bool           s_has_secret = false;
uint32_t       s_floor = 0;
uint32_t       s_fails = 0;

// "c0".."c7". Callers pass slot < kMaxClients.
void slot_key(size_t slot, char out[4]) {
    out[0] = 'c';
    out[1] = static_cast<char>('0' + (slot % 10));
    out[2] = '\0';
}

bool write_slot(size_t slot, uint8_t role, const uint8_t pub[policy::kPubKeyLen],
                const uint8_t* name, size_t name_len) {
    uint8_t buf[policy::kRecordMax];
    const size_t n = policy::pack_record(role, pub, name, name_len, buf, sizeof(buf));
    if (n == 0) return false;
    char key[4];
    slot_key(slot, key);
    if (!hal::storage::set_blob(kNamespace, key, buf, n)) return false;
    policy::Record rec;
    if (!policy::unpack_record(buf, n, rec)) return false;
    s_rec[slot] = rec;
    s_used[slot] = true;
    return true;
}
} // namespace

void load() {
    for (size_t i = 0; i < policy::kMaxClients; ++i) {
        s_used[i] = false;
        char key[4];
        slot_key(i, key);
        uint8_t buf[policy::kRecordMax];
        size_t n = sizeof(buf);
        // An empty slot reads back as zero bytes.
        if (!hal::storage::get_blob(kNamespace, key, buf, n) || n == 0) continue;
        policy::Record rec;
        if (!policy::unpack_record(buf, n, rec)) {
            LL_LOG_W(kTag, "slot %u unreadable, ignored", static_cast<unsigned>(i));
            continue;
        }
        s_rec[i] = rec;
        s_used[i] = true;
    }
    size_t sn = sizeof(s_secret);
    s_has_secret = hal::storage::get_wrapped(kNamespace, kSecretKey, s_secret, sn) &&
                   sn == policy::kSecretLen;
    if (s_used[policy::kOwnerSlot] != s_has_secret) {
        // A claim cut short between its two writes: start over.
        LL_LOG_W(kTag, "incomplete claim, device stays unclaimed");
        s_used[policy::kOwnerSlot] = false;
        s_has_secret = false;
    }
    // Members without an owner cannot exist (only the owner enrolls them
    // through its codes); drop them with the half claim.
    if (!s_used[policy::kOwnerSlot]) {
        for (size_t i = 1; i < policy::kMaxClients; ++i) s_used[i] = false;
    }
    hal::storage::get_u32(kNamespace, kFloorKey, s_floor, 0);
    hal::storage::get_u32(kNamespace, kFailsKey, s_fails, 0);
    size_t count = 0;
    for (bool u : s_used) count += u ? 1 : 0;
    LL_LOG_I(kTag, "%s, %u client(s)", claimed() ? "claimed" : "unclaimed",
             static_cast<unsigned>(count));
}

bool claimed() { return s_used[policy::kOwnerSlot] && s_has_secret; }

bool slot_used(size_t slot) {
    return slot < policy::kMaxClients && s_used[slot];
}

bool get(size_t slot, policy::Record& out) {
    if (!slot_used(slot)) return false;
    out = s_rec[slot];
    return true;
}

int find(const uint8_t pub[policy::kPubKeyLen]) {
    for (size_t i = 0; i < policy::kMaxClients; ++i) {
        if (s_used[i] && std::memcmp(s_rec[i].pub, pub, policy::kPubKeyLen) == 0) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

bool claim(const uint8_t pub[policy::kPubKeyLen],
           const uint8_t* name, size_t name_len,
           const uint8_t secret_in[policy::kSecretLen]) {
    if (claimed()) return false;
    // Secret first: an owner record without it would load as unclaimed
    // anyway, but this order never leaves a usable owner without a secret.
    if (!hal::storage::set_wrapped(kNamespace, kSecretKey, secret_in, policy::kSecretLen)) {
        return false;
    }
    std::memcpy(s_secret, secret_in, policy::kSecretLen);
    s_has_secret = true;
    if (!write_slot(policy::kOwnerSlot, 0, pub, name, name_len)) {
        s_has_secret = false;
        (void)hal::storage::erase_key(kNamespace, kSecretKey);
        return false;
    }
    // A fresh owner starts with a clean slate.
    (void)set_fails(0);
    return true;
}

int enroll(const uint8_t pub[policy::kPubKeyLen],
           const uint8_t* name, size_t name_len) {
    const int slot = policy::first_free_member_slot(s_used);
    if (slot < 0) return -1;
    if (!write_slot(static_cast<size_t>(slot), 1, pub, name, name_len)) return -2;
    return slot;
}

bool remove(size_t slot) {
    if (slot == policy::kOwnerSlot || !slot_used(slot)) return false;
    char key[4];
    slot_key(slot, key);
    if (!hal::storage::erase_key(kNamespace, key)) return false;
    s_used[slot] = false;
    return true;
}

bool secret(uint8_t out[policy::kSecretLen]) {
    if (!claimed()) return false;
    std::memcpy(out, s_secret, policy::kSecretLen);
    return true;
}

uint32_t floor() { return s_floor; }

// The RAM copy changes even when NVS refuses the write: replay protection
// and the lockout must hold for this boot whatever the flash does.
bool set_floor(uint32_t floor_in) {
    if (floor_in == s_floor) return true;
    s_floor = floor_in;
    return hal::storage::set_u32(kNamespace, kFloorKey, floor_in);
}

uint32_t fails() { return s_fails; }

bool set_fails(uint32_t fails_in) {
    if (fails_in == s_fails) return true;
    s_fails = fails_in;
    return hal::storage::set_u32(kNamespace, kFailsKey, fails_in);
}

} // namespace landlink::features::client_auth::store
