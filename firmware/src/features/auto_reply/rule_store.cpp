#include "rule_store.h"

#include <freertos/FreeRTOS.h>
#include <esp_heap_caps.h>

#include <cstring>
#include <new>

#include "hal/storage/storage.h"
#include "shared/util/log.h"

namespace landlink::features::auto_reply::store {

namespace {
constexpr const char* kTag = "auto";
constexpr const char* kTrustedKey = "trusted";

using proto::ErrorCode;

struct Slot {
    bool        used = false;
    uint16_t    gen  = 0;
    Rule        rule;
    NormTrigger norm;
};

struct Table {
    Slot     slots[kMaxRules];
    uint32_t trusted[kMaxTrusted] = {};
    uint8_t  trusted_count = 0;
};

// WHY: the table is ~2.2 KB and classic ESP32 boards (T-Beam) run with only
// ~3-4 KB of internal RAM free. It lives in PSRAM when there is some, like
// the peer_seen table. Read on the LoRa RX and app tasks, written on the
// command tasks; s_mux is held only for copies.
Table*       s_table = nullptr;
portMUX_TYPE s_mux   = portMUX_INITIALIZER_UNLOCKED;

// "r0".."r7". Slots are below kMaxRules (8), so one digit.
void slot_key(uint8_t slot, char out[4]) {
    out[0] = 'r';
    out[1] = static_cast<char>('0' + (slot % 10));
    out[2] = '\0';
    out[3] = '\0';
}
} // namespace

void init() {
    if (s_table != nullptr) return;
    constexpr size_t kBytes = sizeof(Table);
    void* p = heap_caps_malloc(kBytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    const bool psram = p != nullptr;
    if (p == nullptr) p = heap_caps_malloc(kBytes, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (p == nullptr) {
        LL_LOG_W(kTag, "no memory for the rule table; mention commands off");
        return;
    }
    auto* table = new (p) Table();

    size_t loaded = 0;
    for (uint8_t i = 0; i < kMaxRules; ++i) {
        char key[4];
        slot_key(i, key);
        uint8_t blob[kMaxBlobLen];
        size_t len = sizeof(blob);
        if (!hal::storage::get_blob(kNamespace, key, blob, len) || len == 0) continue;
        Slot& s = table->slots[i];
        if (!unpack(blob, len, s.rule) || !normalize_trigger(s.rule, s.norm)) {
            LL_LOG_W(kTag, "rule %s corrupt (%u B), ignored", key, static_cast<unsigned>(len));
            continue;
        }
        s.used = true;
        ++loaded;
    }
    uint8_t blob[kMaxTrustedBlobLen];
    size_t len = sizeof(blob);
    if (hal::storage::get_blob(kNamespace, kTrustedKey, blob, len) && len != 0 &&
        !unpack_trusted(blob, len, table->trusted, table->trusted_count)) {
        LL_LOG_W(kTag, "trusted list corrupt, ignored");
    }

    portENTER_CRITICAL(&s_mux);
    s_table = table;
    portEXIT_CRITICAL(&s_mux);
    LL_LOG_I(kTag, "%u rules, %u trusted; table %u B in %s",
             static_cast<unsigned>(loaded),
             static_cast<unsigned>(table->trusted_count),
             static_cast<unsigned>(kBytes), psram ? "PSRAM" : "internal RAM");
}

bool get(uint8_t slot, Rule& out, uint16_t* gen) {
    if (s_table == nullptr || slot >= kMaxRules) return false;
    bool used = false;
    portENTER_CRITICAL(&s_mux);
    const Slot& s = s_table->slots[slot];
    used = s.used;
    if (used) {
        out = s.rule;
        if (gen != nullptr) *gen = s.gen;
    }
    portEXIT_CRITICAL(&s_mux);
    return used;
}

size_t count() {
    if (s_table == nullptr) return 0;
    size_t n = 0;
    portENTER_CRITICAL(&s_mux);
    for (const Slot& s : s_table->slots) {
        if (s.used) ++n;
    }
    portEXIT_CRITICAL(&s_mux);
    return n;
}

ErrorCode put(uint8_t slot, const Rule& rule, uint8_t& out_slot) {
    if (s_table == nullptr) return ErrorCode::INTERNAL;
    if (!is_consistent(rule)) return ErrorCode::BAD_ARG;
    if (slot != kNewSlot && slot >= kMaxRules) return ErrorCode::BAD_ARG;
    NormTrigger norm;
    if (!normalize_trigger(rule, norm)) return ErrorCode::BAD_ARG;

    // Commands are serialised (cmd_dispatch holds one mutex), so the slot
    // picked here is still the right one when the table is updated below.
    uint8_t target = kNewSlot;
    bool duplicate = false;
    portENTER_CRITICAL(&s_mux);
    for (uint8_t i = 0; i < kMaxRules; ++i) {
        const Slot& s = s_table->slots[i];
        if (s.used && i != slot && same_trigger(s.norm, norm.text, norm.len)) duplicate = true;
        if (slot == kNewSlot && !s.used && target == kNewSlot) target = i;
    }
    const bool exists = slot != kNewSlot && s_table->slots[slot].used;
    portEXIT_CRITICAL(&s_mux);

    if (duplicate) return ErrorCode::BAD_ARG;
    if (slot == kNewSlot) {
        if (target == kNewSlot) return ErrorCode::NO_SPACE;
    } else {
        if (!exists) return ErrorCode::NOT_FOUND;
        target = slot;
    }

    uint8_t blob[kMaxBlobLen];
    const size_t len = pack(rule, blob, sizeof(blob));
    if (len == 0) return ErrorCode::BAD_ARG;
    char key[4];
    slot_key(target, key);
    if (!hal::storage::set_blob(kNamespace, key, blob, len)) {
        LL_LOG_W(kTag, "rule %s: NVS write failed", key);
        return ErrorCode::STORAGE_FAIL;
    }

    portENTER_CRITICAL(&s_mux);
    Slot& s = s_table->slots[target];
    s.used = true;
    s.rule = rule;
    s.norm = norm;
    ++s.gen;
    portEXIT_CRITICAL(&s_mux);
    out_slot = target;
    return ErrorCode::OK;
}

ErrorCode remove(uint8_t slot) {
    if (s_table == nullptr) return ErrorCode::INTERNAL;
    if (slot >= kMaxRules) return ErrorCode::BAD_ARG;
    portENTER_CRITICAL(&s_mux);
    const bool exists = s_table->slots[slot].used;
    portEXIT_CRITICAL(&s_mux);
    if (!exists) return ErrorCode::NOT_FOUND;

    char key[4];
    slot_key(slot, key);
    if (!hal::storage::erase_key(kNamespace, key)) {
        LL_LOG_W(kTag, "rule %s: NVS erase failed", key);
        return ErrorCode::STORAGE_FAIL;
    }
    portENTER_CRITICAL(&s_mux);
    Slot& s = s_table->slots[slot];
    s.used = false;
    s.rule = Rule{};
    s.norm = NormTrigger{};
    ++s.gen;
    portEXIT_CRITICAL(&s_mux);
    return ErrorCode::OK;
}

size_t trusted(uint32_t* out, size_t cap) {
    if (s_table == nullptr || out == nullptr) return 0;
    portENTER_CRITICAL(&s_mux);
    const size_t n = s_table->trusted_count < cap ? s_table->trusted_count : cap;
    std::memcpy(out, s_table->trusted, n * sizeof(uint32_t));
    portEXIT_CRITICAL(&s_mux);
    return n;
}

ErrorCode set_trusted(const uint32_t* ids, size_t count) {
    if (s_table == nullptr) return ErrorCode::INTERNAL;
    if (count > kMaxTrusted || (count != 0 && ids == nullptr)) return ErrorCode::BAD_ARG;

    portENTER_CRITICAL(&s_mux);
    const bool same = s_table->trusted_count == count &&
                      std::memcmp(s_table->trusted, ids, count * sizeof(uint32_t)) == 0;
    portEXIT_CRITICAL(&s_mux);
    if (same) return ErrorCode::OK;

    uint8_t blob[kMaxTrustedBlobLen];
    const size_t len = pack_trusted(ids, count, blob, sizeof(blob));
    if (len == 0) return ErrorCode::BAD_ARG;
    if (!hal::storage::set_blob(kNamespace, kTrustedKey, blob, len)) {
        LL_LOG_W(kTag, "trusted: NVS write failed");
        return ErrorCode::STORAGE_FAIL;
    }
    portENTER_CRITICAL(&s_mux);
    std::memcpy(s_table->trusted, ids, count * sizeof(uint32_t));
    s_table->trusted_count = static_cast<uint8_t>(count);
    portEXIT_CRITICAL(&s_mux);
    return ErrorCode::OK;
}

Find find(const char* norm, size_t norm_len, Addressed how, const Inbound& in, Hit& out) {
    if (s_table == nullptr || norm_len == 0) return Find::None;
    Find result = Find::None;
    portENTER_CRITICAL(&s_mux);
    for (uint8_t i = 0; i < kMaxRules; ++i) {
        const Slot& s = s_table->slots[i];
        if (!s.used || !s.rule.enabled || !same_trigger(s.norm, norm, norm_len)) continue;
        // Triggers are unique, so this is the only candidate.
        if (permitted(s.rule.permission, how, in,
                      s_table->trusted, s_table->trusted_count,
                      s.rule.nodes, s.rule.node_count)) {
            out.slot       = i;
            out.gen        = s.gen;
            out.action     = s.rule.action;
            out.permission = s.rule.permission;
            result = Find::Hit;
        } else {
            result = Find::Denied;
        }
        break;
    }
    portEXIT_CRITICAL(&s_mux);
    return result;
}

} // namespace landlink::features::auto_reply::store
