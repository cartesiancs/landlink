#include "registry.h"

#include <atomic>
#include <cstring>

#ifndef LL_NATIVE_TEST
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#endif

#include "hal/storage/storage.h"
#include "shared/config/modem_preset.h"
#include "shared/util/log.h"

namespace landlink::mesh::channel {

namespace {
constexpr const char* kTag        = "ch_reg";
constexpr const char* kNvsNs      = "ll.ch";
constexpr const char* kLegacyNs   = "ll.net";
constexpr const char* kLegacyKey  = "key";

Slot                  s_slots[kMaxSlots];
std::atomic<uint32_t> s_epoch{ 0 };

#ifndef LL_NATIVE_TEST
// Guards s_slots for copies in and out (memcpy-sized, never across NVS or a
// log call). A spinlock so the per-frame readers on lora_rx never block.
portMUX_TYPE      s_slots_mux = portMUX_INITIALIZER_UNLOCKED;
// Serializes writers (BLE / serial commands, remote admin on app_fsm,
// follow_preset after a preset change), which hold it across NVS writes.
SemaphoreHandle_t s_write_mtx = nullptr;

class SlotGuard {
public:
    SlotGuard() { portENTER_CRITICAL(&s_slots_mux); }
    ~SlotGuard() { portEXIT_CRITICAL(&s_slots_mux); }
    SlotGuard(const SlotGuard&) = delete;
    SlotGuard& operator=(const SlotGuard&) = delete;
};

class WriterLock {
public:
    WriterLock() : held_(s_write_mtx != nullptr &&
                         xSemaphoreTake(s_write_mtx, portMAX_DELAY) == pdTRUE) {}
    ~WriterLock() { if (held_) xSemaphoreGive(s_write_mtx); }
    WriterLock(const WriterLock&) = delete;
    WriterLock& operator=(const WriterLock&) = delete;
private:
    bool held_;
};

void init_locks() {
    if (s_write_mtx == nullptr) s_write_mtx = xSemaphoreCreateMutex();
}
#else
// Native tests are single-threaded. User-provided ctor/dtor, like the real
// guards, so a scoped guard is not an "unused variable".
struct SlotGuard {
    SlotGuard() {}
    ~SlotGuard() {}
};
struct WriterLock {
    WriterLock() {}
    ~WriterLock() {}
};
void init_locks() {}
#endif

bool valid_psk_len(size_t n) {
    return n == 1 || n == 16 || n == 32;
}

bool valid_role(uint8_t r) {
    return r == RolePrimary || r == RoleSecondary || r == RoleDisabled;
}

void key_for(const char* stem, uint8_t index, char* out, size_t cap) {
    // Keys like "n0", "p3": short enough to fit NVS's 15-char limit easily.
    if (cap < 3) return;
    out[0] = stem[0];
    out[1] = static_cast<char>('0' + (index % 10));
    out[2] = '\0';
}

bool recompute_derived(Slot& s) {
    if (!meshtastic::expand_psk(s.psk_raw, s.psk_raw_len, s.key)) {
        return false;
    }
    s.mt_hash = meshtastic::channel_hash(s.name, s.key,
                                         modem_preset::get().name);
    return true;
}

bool persist(const Slot& s) {
    char k[8] = { 0 };
    // name
    key_for("n", s.index, k, sizeof(k));
    const size_t name_len = std::strlen(s.name);
    if (!hal::storage::set_blob(kNvsNs, k,
                                reinterpret_cast<const uint8_t*>(s.name),
                                name_len)) {
        return false;
    }
    // psk (wrapped)
    key_for("p", s.index, k, sizeof(k));
    if (!hal::storage::set_wrapped(kNvsNs, k, s.psk_raw, s.psk_raw_len)) {
        return false;
    }
    // role
    key_for("r", s.index, k, sizeof(k));
    if (!hal::storage::set_u8(kNvsNs, k, s.role)) return false;
    // psk len
    key_for("l", s.index, k, sizeof(k));
    if (!hal::storage::set_u8(kNvsNs, k, s.psk_raw_len)) return false;
    return true;
}

bool clear_persisted(uint8_t index) {
    // load_one() rejects a slot unless rN is a valid role byte AND lN is a
    // valid PSK length (1/16/32). Writing sentinels into those two scalars
    // is enough to mark the slot absent; the name/wrapped-PSK blobs are
    // left orphaned in NVS until the slot is rewritten. Safer than calling
    // set_blob with nullptr through the Arduino Preferences API.
    char k[8] = { 0 };
    key_for("r", index, k, sizeof(k));
    const bool role_ok = hal::storage::set_u8(kNvsNs, k, 0xFF);
    key_for("l", index, k, sizeof(k));
    const bool len_ok = hal::storage::set_u8(kNvsNs, k, 0);
    // Either sentinel alone makes load_one() skip the slot.
    return role_ok || len_ok;
}

bool load_one(uint8_t index, Slot& out) {
    char k[8] = { 0 };
    key_for("l", index, k, sizeof(k));
    uint8_t psk_len = 0;
    if (!hal::storage::get_u8(kNvsNs, k, psk_len, 0) || !valid_psk_len(psk_len)) {
        return false;
    }
    key_for("r", index, k, sizeof(k));
    uint8_t role = 0xFF;
    if (!hal::storage::get_u8(kNvsNs, k, role, 0xFF) || !valid_role(role)) {
        return false;
    }
    // PSK (wrapped)
    key_for("p", index, k, sizeof(k));
    uint8_t psk_buf[32] = { 0 };
    size_t  psk_buf_len = sizeof(psk_buf);
    if (!hal::storage::get_wrapped(kNvsNs, k, psk_buf, psk_buf_len) ||
        psk_buf_len != psk_len) {
        return false;
    }
    // Name
    key_for("n", index, k, sizeof(k));
    uint8_t name_buf[kMaxNameBytes] = { 0 };
    size_t  name_buf_len = sizeof(name_buf);
    if (!hal::storage::get_blob(kNvsNs, k, name_buf, name_buf_len)) {
        name_buf_len = 0;
    }
    if (name_buf_len > kMaxNameBytes) name_buf_len = kMaxNameBytes;

    out = Slot{};
    out.index       = index;
    out.role        = role;
    out.psk_raw_len = psk_len;
    std::memcpy(out.psk_raw, psk_buf, psk_len);
    std::memcpy(out.name, name_buf, name_buf_len);
    out.name[name_buf_len] = '\0';

    if (!recompute_derived(out)) return false;
    out.occupied = true;
    return true;
}

void bump_epoch() { s_epoch.fetch_add(1); }

void store_slot(uint8_t index, const Slot& s) {
    SlotGuard g;
    s_slots[index] = s;
}

Slot copy_slot(uint8_t index) {
    SlotGuard g;
    return s_slots[index];
}

// Builds slot 0 from the legacy network key or the Meshtastic default and
// persists it. Caller holds the writer lock (or runs before any task).
bool seed_slot_zero_from_legacy_or_default() {
    // Try legacy ll.net/key (32-byte wrapped Landlink network key) first.
    uint8_t key32[32] = { 0 };
    size_t  key32_len = sizeof(key32);
    const bool have_legacy =
        hal::storage::get_wrapped(kLegacyNs, kLegacyKey, key32, key32_len) &&
        key32_len == 32;

    Slot slot0{};
    slot0.index = 0;
    slot0.role  = RolePrimary;

    if (have_legacy) {
        slot0.psk_raw_len = 32;
        std::memcpy(slot0.psk_raw, key32, 32);
        std::strcpy(slot0.name, "Primary");
    } else {
        // Canonical Meshtastic default: named after the active preset
        // ("LongFast" by default), PSK = index 1 (single byte 0x01 expands to
        // the well-known AQ== key).
        slot0.psk_raw_len = 1;
        slot0.psk_raw[0]  = 0x01;
        std::strncpy(slot0.name, modem_preset::get().name, kMaxNameBytes);
        slot0.name[kMaxNameBytes] = '\0';
    }
    if (!recompute_derived(slot0)) return false;
    slot0.occupied = true;
    // Keep the seeded primary in RAM even if NVS refuses it: the node must
    // always have a channel to talk on. The next boot seeds it again.
    store_slot(0, slot0);
    return persist(slot0);
}

// add_or_update() without taking the writer lock.
bool write_slot(uint8_t index,
                const char* name,
                const uint8_t* psk_raw, size_t psk_raw_len,
                uint8_t role) {
    if (index >= kMaxSlots)    return false;
    if (!valid_psk_len(psk_raw_len)) return false;
    if (psk_raw == nullptr)    return false;
    if (!valid_role(role))     return false;
    // Index 0 must always be primary; index > 0 must not be primary.
    if (index == 0 && role != RolePrimary)  return false;
    if (index >  0 && role == RolePrimary)  return false;

    Slot next{};
    next.index = index;
    next.role  = role;
    next.psk_raw_len = static_cast<uint8_t>(psk_raw_len);
    std::memcpy(next.psk_raw, psk_raw, psk_raw_len);

    size_t name_len = (name != nullptr) ? std::strlen(name) : 0;
    if (name_len > kMaxNameBytes) name_len = kMaxNameBytes;
    if (name_len > 0) std::memcpy(next.name, name, name_len);
    next.name[name_len] = '\0';

    if (!recompute_derived(next)) return false;
    if (!persist(next)) {
        // NVS may now hold part of the new slot; RAM keeps the old one so
        // the radio stays on the channel it was on.
        LL_LOG_W(kTag, "persist slot %u failed; keeping previous",
                 static_cast<unsigned>(index));
        return false;
    }
    next.occupied = true;
    store_slot(index, next);
    bump_epoch();
    LL_LOG_I(kTag, "set slot %u name=%s role=%u",
             static_cast<unsigned>(index),
             next.name,
             static_cast<unsigned>(role));
    return true;
}

} // namespace

bool init_from_nvs() {
    init_locks();
    WriterLock w;
    for (uint8_t i = 0; i < kMaxSlots; ++i) {
        Slot tmp{};
        if (!load_one(i, tmp)) {
            tmp = Slot{};
            tmp.index = i;
        }
        store_slot(i, tmp);
    }
    if (!occupied(0)) {
        if (!seed_slot_zero_from_legacy_or_default()) {
            LL_LOG_E(kTag, "seed slot 0 failed");
            return false;
        }
    }
    bump_epoch();
    const Slot s0 = copy_slot(0);
    LL_LOG_I(kTag, "channels loaded, slot0=%s", s0.name);
    return true;
}

bool get(uint8_t index, Slot& out) {
    if (index >= kMaxSlots) return false;
    SlotGuard g;
    if (!s_slots[index].occupied) return false;
    out = s_slots[index];
    return true;
}

bool get_crypto(uint8_t index, Crypto& out) {
    if (index >= kMaxSlots) return false;
    SlotGuard g;
    const Slot& s = s_slots[index];
    if (!s.occupied) return false;
    out.key     = s.key;
    out.mt_hash = s.mt_hash;
    return true;
}

bool occupied(uint8_t index) {
    if (index >= kMaxSlots) return false;
    SlotGuard g;
    return s_slots[index].occupied;
}

size_t list(Slot* out, size_t cap) {
    size_t n = 0;
    for (uint8_t i = 0; i < kMaxSlots && n < cap; ++i) {
        if (get(i, out[n])) ++n;
    }
    return n;
}

bool add_or_update(uint8_t index,
                   const char* name,
                   const uint8_t* psk_raw, size_t psk_raw_len,
                   uint8_t role) {
    WriterLock w;
    return write_slot(index, name, psk_raw, psk_raw_len, role);
}

bool follow_preset() {
    WriterLock w;
    const char* preset_name = modem_preset::get().name;

    // Unnamed slots hash with the preset's name: rehash them in place.
    bool rehashed = false;
    for (uint8_t i = 0; i < kMaxSlots; ++i) {
        Slot s = copy_slot(i);
        if (!s.occupied || s.name[0] != '\0') continue;
        const uint8_t before = s.mt_hash;
        if (recompute_derived(s) && s.mt_hash != before) {
            store_slot(i, s);
            rehashed = true;
        }
    }

    const Slot s0 = copy_slot(0);
    if (s0.occupied && modem_preset::is_preset_name(s0.name) &&
        std::strcmp(s0.name, preset_name) != 0) {
        // write_slot() keeps the previous slot 0 when it fails, so the
        // primary survives a failed rename.
        if (write_slot(0, preset_name, s0.psk_raw, s0.psk_raw_len, RolePrimary)) {
            return true;  // write_slot() moved the epoch.
        }
        LL_LOG_W(kTag, "rename slot 0 to %s failed", preset_name);
    }
    if (rehashed) bump_epoch();
    return false;
}

bool remove(uint8_t index) {
    if (index == 0)         return false;  // Primary cannot be removed.
    if (index >= kMaxSlots) return false;
    WriterLock w;
    if (!occupied(index)) return false;
    if (!clear_persisted(index)) {
        LL_LOG_W(kTag, "clear slot %u in nvs failed; keeping it",
                 static_cast<unsigned>(index));
        return false;
    }
    Slot empty{};
    empty.index = index;
    store_slot(index, empty);
    bump_epoch();
    LL_LOG_I(kTag, "removed slot %u", static_cast<unsigned>(index));
    return true;
}

uint32_t epoch() { return s_epoch.load(); }

} // namespace landlink::mesh::channel
