// Native unit test for the channel registry.
//
// The registry depends on:
//   * hal::storage::*    (NVS access)
//   * meshtastic::channel.cpp (PSK expansion + hash)
//
// Real storage uses Arduino Preferences (ESP-IDF), which does not link on the
// native host. This test provides a minimal in-memory shim (with a switch to
// make writes fail) so we can exercise the registry's slot logic, migration
// path, role validation, failure handling and epoch counter without a board.

#include <unity.h>

#include <cstring>
#include <map>
#include <string>
#include <vector>

#include "mesh/meshtastic/channel.h"
// Pull the meshtastic channel hash/expand impl into this translation unit.
#include "../../src/mesh/meshtastic/channel.cpp"

// --- In-memory storage shim -------------------------------------------------

namespace landlink::hal::storage {

namespace {
// Set by a test to make every write fail, like a full or worn NVS.
bool g_fail_writes = false;

std::map<std::string, std::vector<uint8_t>>& blobs() {
    static std::map<std::string, std::vector<uint8_t>> s;
    return s;
}
std::string make_key(const char* ns, const char* key) {
    return std::string(ns) + "/" + key;
}
} // namespace

bool init() { blobs().clear(); g_fail_writes = false; return true; }

bool get_u8(const char* ns, const char* key, uint8_t& out, uint8_t def) {
    const auto it = blobs().find(make_key(ns, key));
    if (it == blobs().end() || it->second.size() != 1) {
        out = def;
        return false;
    }
    out = it->second[0];
    return true;
}
bool set_u8(const char* ns, const char* key, uint8_t v) {
    if (g_fail_writes) return false;
    blobs()[make_key(ns, key)] = { v };
    return true;
}
bool get_blob(const char* ns, const char* key, uint8_t* buf, size_t& len) {
    const auto it = blobs().find(make_key(ns, key));
    if (it == blobs().end()) { len = 0; return false; }
    if (it->second.size() > len) { len = it->second.size(); return false; }
    len = it->second.size();
    std::memcpy(buf, it->second.data(), len);
    return true;
}
bool set_blob(const char* ns, const char* key, const uint8_t* buf, size_t len) {
    if (g_fail_writes) return false;
    std::vector<uint8_t> v(buf, buf + len);
    blobs()[make_key(ns, key)] = std::move(v);
    return true;
}
bool erase_namespace(const char* ns) {
    const std::string prefix = std::string(ns) + "/";
    for (auto it = blobs().begin(); it != blobs().end(); ) {
        if (it->first.compare(0, prefix.size(), prefix) == 0) {
            it = blobs().erase(it);
        } else {
            ++it;
        }
    }
    return true;
}

// Wrapped storage: the registry only cares that round-trips return the same
// bytes. Skip the AES-GCM wrap and store plain.
bool set_wrapped(const char* ns, const char* key,
                 const uint8_t* plain, size_t plain_len) {
    return set_blob(ns, key, plain, plain_len);
}
bool get_wrapped(const char* ns, const char* key,
                 uint8_t* plain, size_t& plain_len) {
    return get_blob(ns, key, plain, plain_len);
}

uint32_t node_id() { return 0xDEADBEEFu; }
void     efuse_mac(uint8_t out[6]) { std::memset(out, 0, 6); }

} // namespace landlink::hal::storage

// Now compile the registry against the shims above.
#include "mesh/channel/registry.h"
#include "../../src/mesh/channel/registry.cpp"

// Don't `using namespace` here: the registry's `remove(uint8_t)` collides
// with stdio's `remove(const char*)` (delete-a-file) under macOS's libc.
// Call through the full namespace path instead.
namespace ch = landlink::mesh::channel;

// Copy of slot `index`; fails the test when it is empty.
ch::Slot slot_at(uint8_t index) {
    ch::Slot s;
    TEST_ASSERT_TRUE_MESSAGE(ch::get(index, s), "slot unexpectedly empty");
    return s;
}

void fail_writes(bool on) { landlink::hal::storage::g_fail_writes = on; }

void setUp() {
    landlink::hal::storage::init();  // clear all slots
    landlink::modem_preset::set(landlink::proto::ModemPreset::LONG_FAST);
}
void tearDown() {}

void test_init_seeds_slot_zero_with_longfast_when_no_legacy() {
    TEST_ASSERT_TRUE(ch::init_from_nvs());
    const ch::Slot s = slot_at(0);
    TEST_ASSERT_EQUAL_STRING("LongFast", s.name);
    TEST_ASSERT_EQUAL_UINT8(ch::RolePrimary, s.role);
    TEST_ASSERT_EQUAL_UINT8(1, s.psk_raw_len);
    TEST_ASSERT_EQUAL_UINT8(0x01, s.psk_raw[0]);
    TEST_ASSERT_EQUAL_UINT8(0x08, s.mt_hash);  // matches the LongFast vector
}

void test_init_migrates_legacy_network_key() {
    uint8_t legacy[32];
    for (int i = 0; i < 32; ++i) legacy[i] = static_cast<uint8_t>(0xC0 + i);
    landlink::hal::storage::set_wrapped("ll.net", "key", legacy, 32);

    TEST_ASSERT_TRUE(ch::init_from_nvs());
    const ch::Slot s = slot_at(0);
    TEST_ASSERT_EQUAL_STRING("Primary", s.name);
    TEST_ASSERT_EQUAL_UINT8(32, s.psk_raw_len);
    for (int i = 0; i < 32; ++i) {
        TEST_ASSERT_EQUAL_UINT8(legacy[i], s.psk_raw[i]);
    }
}

void test_add_and_remove_secondary_slot() {
    TEST_ASSERT_TRUE(ch::init_from_nvs());
    const uint32_t before = ch::epoch();

    uint8_t psk[16];
    for (int i = 0; i < 16; ++i) psk[i] = static_cast<uint8_t>(i + 1);

    TEST_ASSERT_TRUE(ch::add_or_update(3, "team", psk, 16, ch::RoleSecondary));
    TEST_ASSERT_EQUAL_UINT32(before + 1, ch::epoch());
    const ch::Slot added = slot_at(3);
    TEST_ASSERT_EQUAL_STRING("team", added.name);
    TEST_ASSERT_EQUAL_UINT8(ch::RoleSecondary, added.role);

    ch::Slot listed[ch::kMaxSlots];
    TEST_ASSERT_EQUAL_size_t(2, ch::list(listed, ch::kMaxSlots));  // slot 0 + slot 3

    TEST_ASSERT_TRUE(ch::remove(3));
    TEST_ASSERT_FALSE(ch::occupied(3));
    TEST_ASSERT_EQUAL_size_t(1, ch::list(listed, ch::kMaxSlots));
}

void test_remove_index_zero_refused() {
    TEST_ASSERT_TRUE(ch::init_from_nvs());
    TEST_ASSERT_FALSE(ch::remove(0));
    TEST_ASSERT_TRUE(ch::occupied(0));
}

void test_add_rejects_role_mismatch_on_slot_zero() {
    TEST_ASSERT_TRUE(ch::init_from_nvs());
    uint8_t psk[16] = { 0 };
    // slot 0 must be primary; secondary on slot 0 is rejected.
    TEST_ASSERT_FALSE(ch::add_or_update(0, "x", psk, 16, ch::RoleSecondary));
    // slot 3 must not be primary.
    TEST_ASSERT_FALSE(ch::add_or_update(3, "y", psk, 16, ch::RolePrimary));
}

void test_add_rejects_bad_psk_length() {
    TEST_ASSERT_TRUE(ch::init_from_nvs());
    uint8_t psk[7] = { 0 };
    TEST_ASSERT_FALSE(ch::add_or_update(2, "z", psk, 7, ch::RoleSecondary));
}

void test_init_seeds_slot_zero_with_active_preset_name() {
    landlink::modem_preset::set(landlink::proto::ModemPreset::MEDIUM_FAST);
    TEST_ASSERT_TRUE(ch::init_from_nvs());
    const ch::Slot s = slot_at(0);
    TEST_ASSERT_EQUAL_STRING("MediumFast", s.name);
    TEST_ASSERT_EQUAL_UINT8(0x1F, s.mt_hash);
}

void test_follow_preset_renames_default_primary() {
    TEST_ASSERT_TRUE(ch::init_from_nvs());
    const uint32_t before = ch::epoch();
    landlink::modem_preset::set(landlink::proto::ModemPreset::MEDIUM_FAST);
    TEST_ASSERT_TRUE(ch::follow_preset());
    const ch::Slot s = slot_at(0);
    TEST_ASSERT_EQUAL_STRING("MediumFast", s.name);
    TEST_ASSERT_EQUAL_UINT8(ch::RolePrimary, s.role);
    TEST_ASSERT_EQUAL_UINT8(1, s.psk_raw_len);
    TEST_ASSERT_EQUAL_UINT8(0x01, s.psk_raw[0]);
    TEST_ASSERT_EQUAL_UINT8(0x1F, s.mt_hash);
    TEST_ASSERT_EQUAL_UINT32(before + 1, ch::epoch());
    // Persisted: a reload keeps the new name.
    TEST_ASSERT_TRUE(ch::init_from_nvs());
    TEST_ASSERT_EQUAL_STRING("MediumFast", slot_at(0).name);
    // Already in line: nothing to do.
    TEST_ASSERT_FALSE(ch::follow_preset());
    // And back.
    landlink::modem_preset::set(landlink::proto::ModemPreset::LONG_FAST);
    TEST_ASSERT_TRUE(ch::follow_preset());
    TEST_ASSERT_EQUAL_STRING("LongFast", slot_at(0).name);
    TEST_ASSERT_EQUAL_UINT8(0x08, slot_at(0).mt_hash);
}

void test_follow_preset_keeps_user_named_primary() {
    TEST_ASSERT_TRUE(ch::init_from_nvs());
    uint8_t psk[16];
    for (int i = 0; i < 16; ++i) psk[i] = static_cast<uint8_t>(i + 1);
    TEST_ASSERT_TRUE(ch::add_or_update(0, "MyMesh", psk, 16, ch::RolePrimary));
    landlink::modem_preset::set(landlink::proto::ModemPreset::SHORT_FAST);
    TEST_ASSERT_FALSE(ch::follow_preset());
    TEST_ASSERT_EQUAL_STRING("MyMesh", slot_at(0).name);
}

void test_follow_preset_rehashes_unnamed_slots() {
    TEST_ASSERT_TRUE(ch::init_from_nvs());
    const uint8_t one = 0x01;
    TEST_ASSERT_TRUE(ch::add_or_update(2, "", &one, 1, ch::RoleSecondary));
    TEST_ASSERT_EQUAL_UINT8(0x08, slot_at(2).mt_hash);  // hashes as LongFast
    const uint32_t before = ch::epoch();
    landlink::modem_preset::set(landlink::proto::ModemPreset::MEDIUM_FAST);
    TEST_ASSERT_TRUE(ch::follow_preset());  // slot 0 renamed too
    TEST_ASSERT_EQUAL_UINT8(0x1F, slot_at(2).mt_hash);
    TEST_ASSERT_EQUAL_STRING("", slot_at(2).name);
    TEST_ASSERT_TRUE(ch::epoch() > before);
}

void test_failed_persist_keeps_previous_slot() {
    TEST_ASSERT_TRUE(ch::init_from_nvs());
    const ch::Slot before = slot_at(0);
    const uint32_t epoch = ch::epoch();
    uint8_t psk[16];
    for (int i = 0; i < 16; ++i) psk[i] = static_cast<uint8_t>(0x40 + i);
    fail_writes(true);
    // The old code emptied the slot before writing and left it empty on
    // failure: a failed write to slot 0 cut the node off its primary.
    TEST_ASSERT_FALSE(ch::add_or_update(0, "Other", psk, 16, ch::RolePrimary));
    fail_writes(false);
    const ch::Slot after = slot_at(0);
    TEST_ASSERT_EQUAL_STRING(before.name, after.name);
    TEST_ASSERT_EQUAL_UINT8(before.mt_hash, after.mt_hash);
    TEST_ASSERT_EQUAL_UINT8(before.psk_raw_len, after.psk_raw_len);
    TEST_ASSERT_EQUAL_UINT32(epoch, ch::epoch());
}

void test_failed_follow_preset_keeps_primary() {
    TEST_ASSERT_TRUE(ch::init_from_nvs());
    landlink::modem_preset::set(landlink::proto::ModemPreset::MEDIUM_FAST);
    fail_writes(true);
    TEST_ASSERT_FALSE(ch::follow_preset());
    fail_writes(false);
    TEST_ASSERT_EQUAL_STRING("LongFast", slot_at(0).name);
}

void test_failed_remove_keeps_slot() {
    TEST_ASSERT_TRUE(ch::init_from_nvs());
    uint8_t psk[16] = { 1 };
    TEST_ASSERT_TRUE(ch::add_or_update(4, "keep", psk, 16, ch::RoleSecondary));
    fail_writes(true);
    TEST_ASSERT_FALSE(ch::remove(4));
    fail_writes(false);
    TEST_ASSERT_TRUE(ch::occupied(4));
}

void test_get_crypto_matches_slot() {
    TEST_ASSERT_TRUE(ch::init_from_nvs());
    uint8_t psk[32];
    for (int i = 0; i < 32; ++i) psk[i] = static_cast<uint8_t>(i * 7);
    TEST_ASSERT_TRUE(ch::add_or_update(5, "wide", psk, 32, ch::RoleSecondary));
    ch::Crypto c;
    TEST_ASSERT_TRUE(ch::get_crypto(5, c));
    const ch::Slot s = slot_at(5);
    TEST_ASSERT_EQUAL_UINT8(s.mt_hash, c.mt_hash);
    TEST_ASSERT_EQUAL_size_t(32, c.key.len);
    TEST_ASSERT_EQUAL_UINT8_ARRAY(s.key.bytes, c.key.bytes, 32);
    TEST_ASSERT_FALSE(ch::get_crypto(6, c));
    TEST_ASSERT_FALSE(ch::get_crypto(ch::kMaxSlots, c));
}

int main(int /*argc*/, char** /*argv*/) {
    UNITY_BEGIN();
    RUN_TEST(test_failed_persist_keeps_previous_slot);
    RUN_TEST(test_failed_follow_preset_keeps_primary);
    RUN_TEST(test_failed_remove_keeps_slot);
    RUN_TEST(test_get_crypto_matches_slot);
    RUN_TEST(test_init_seeds_slot_zero_with_longfast_when_no_legacy);
    RUN_TEST(test_init_migrates_legacy_network_key);
    RUN_TEST(test_add_and_remove_secondary_slot);
    RUN_TEST(test_remove_index_zero_refused);
    RUN_TEST(test_add_rejects_role_mismatch_on_slot_zero);
    RUN_TEST(test_add_rejects_bad_psk_length);
    RUN_TEST(test_init_seeds_slot_zero_with_active_preset_name);
    RUN_TEST(test_follow_preset_renames_default_primary);
    RUN_TEST(test_follow_preset_keeps_user_named_primary);
    RUN_TEST(test_follow_preset_rehashes_unnamed_slots);
    return UNITY_END();
}
