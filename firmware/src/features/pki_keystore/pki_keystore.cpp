#include "features/pki_keystore/pki_keystore.h"

#include <freertos/FreeRTOS.h>

#include <cstring>

#include "hal/storage/storage.h"
#include "shared/util/log.h"

namespace landlink::features::pki_keystore {

namespace {

constexpr const char* kTag       = "pki_ks";
constexpr const char* kNvsNs     = "ll.pki_ks";
constexpr const char* kNvsKey    = "blob";
constexpr uint8_t     kBlobVer   = 1;
constexpr size_t      kEntryWire = 4 + kKeyLen;          // node_id + pubkey
constexpr size_t      kBlobMax   = 2 + kCapacity * kEntryWire;
constexpr uint32_t    kFlushIntervalMs = 1000;            // min ms between writes

struct Entry {
    uint32_t node_id = 0;
    uint8_t  pub[kKeyLen] = { 0 };
    uint32_t last_seen_seq = 0;  // monotonic, drives LRU eviction
    // The key is a remote-admin key (s_pin_pred). Pinned entries are evicted
    // last: once an admin has authenticated, its key stays cached under its
    // node id, so its next frames open with the cached key instead of the
    // rate-limited admin-key trial a flood of NodeInfos could starve.
    bool     pinned = false;
};

Entry    s_entries[kCapacity];
size_t   s_count   = 0;
uint32_t s_seq     = 0;
bool     s_dirty   = false;
uint32_t s_last_flush_ms = 0;
bool     s_loaded  = false;
PinPredicate s_pin_pred = nullptr;
// Guards the entry table. Writers: lora_rx (NodeInfo, PKI fallback), the
// BLE / serial command task (ADMIN_SEND). Readers: every task that
// originates PKI frames. Critical sections only cover RAM copies.
portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;

Entry* find(uint32_t node_id) {
    for (size_t i = 0; i < s_count; ++i) {
        if (s_entries[i].node_id == node_id) return &s_entries[i];
    }
    return nullptr;
}

// Oldest unpinned entry; the oldest overall only when every entry is pinned.
size_t lru_index() {
    size_t lru = s_count;
    for (size_t i = 0; i < s_count; ++i) {
        if (s_entries[i].pinned) continue;
        if (lru == s_count || s_entries[i].last_seen_seq < s_entries[lru].last_seen_seq) {
            lru = i;
        }
    }
    if (lru != s_count) return lru;
    lru = 0;
    for (size_t i = 1; i < s_count; ++i) {
        if (s_entries[i].last_seen_seq < s_entries[lru].last_seen_seq) lru = i;
    }
    return lru;
}

size_t serialize(uint8_t* out, size_t cap) {
    if (cap < 2) return 0;
    out[0] = kBlobVer;
    out[1] = static_cast<uint8_t>(s_count);
    size_t off = 2;
    for (size_t i = 0; i < s_count; ++i) {
        if (off + kEntryWire > cap) return 0;
        const uint32_t id = s_entries[i].node_id;
        out[off++] = static_cast<uint8_t>(id        & 0xff);
        out[off++] = static_cast<uint8_t>((id >> 8) & 0xff);
        out[off++] = static_cast<uint8_t>((id >> 16) & 0xff);
        out[off++] = static_cast<uint8_t>((id >> 24) & 0xff);
        std::memcpy(&out[off], s_entries[i].pub, kKeyLen);
        off += kKeyLen;
    }
    return off;
}

bool deserialize(const uint8_t* buf, size_t len) {
    if (len < 2) return false;
    if (buf[0] != kBlobVer) return false;
    const size_t count = buf[1];
    if (count > kCapacity) return false;
    if (len < 2 + count * kEntryWire) return false;
    size_t off = 2;
    s_count = 0;
    for (size_t i = 0; i < count; ++i) {
        const uint32_t id =
              static_cast<uint32_t>(buf[off])
            | (static_cast<uint32_t>(buf[off + 1]) << 8)
            | (static_cast<uint32_t>(buf[off + 2]) << 16)
            | (static_cast<uint32_t>(buf[off + 3]) << 24);
        off += 4;
        if (id == 0) {
            off += kKeyLen;
            continue;
        }
        s_entries[s_count].node_id       = id;
        std::memcpy(s_entries[s_count].pub, &buf[off], kKeyLen);
        // Persisted entries get monotonically older seqs than fresh records
        // so any new RX wins LRU eviction. Order in the blob matches their
        // last_seen_seq order at save time, so reuse that order.
        s_entries[s_count].last_seen_seq = static_cast<uint32_t>(i + 1);
        ++s_count;
        off += kKeyLen;
    }
    s_seq = static_cast<uint32_t>(s_count);
    return true;
}

bool flush_now() {
    uint8_t buf[kBlobMax];
    portENTER_CRITICAL(&s_mux);
    const size_t n = serialize(buf, sizeof(buf));
    // Cleared optimistically; a record() landing during the NVS write sets
    // it again, and a failed write sets it back below.
    if (n > 0) s_dirty = false;
    portEXIT_CRITICAL(&s_mux);
    if (n == 0) return false;
    const bool ok = hal::storage::set_blob(kNvsNs, kNvsKey, buf, n);
    if (ok) {
        LL_LOG_I(kTag, "flush bytes=%u", static_cast<unsigned>(n));
    } else {
        portENTER_CRITICAL(&s_mux);
        s_dirty = true;
        portEXIT_CRITICAL(&s_mux);
        LL_LOG_W(kTag, "flush failed bytes=%u", static_cast<unsigned>(n));
    }
    return ok;
}

} // namespace

void init() {
    if (s_loaded) return;
    s_loaded = true;
    uint8_t buf[kBlobMax];
    size_t  len = sizeof(buf);
    if (!hal::storage::get_blob(kNvsNs, kNvsKey, buf, len) || len == 0) {
        LL_LOG_I(kTag, "init: no persisted blob");
        return;
    }
    if (!deserialize(buf, len)) {
        LL_LOG_W(kTag, "init: deserialize failed len=%u",
                 static_cast<unsigned>(len));
        s_count = 0;
        s_seq   = 0;
        return;
    }
    LL_LOG_I(kTag, "init: loaded %u peers", static_cast<unsigned>(s_count));
}

void set_pin_predicate(PinPredicate pred) { s_pin_pred = pred; }

bool record(uint32_t node_id, const uint8_t pub[kKeyLen], KeySource source) {
    if (node_id == 0 || pub == nullptr) return false;
    // The predicate takes its own lock, so it runs outside ours.
    const bool pub_pinned = s_pin_pred != nullptr && s_pin_pred(pub);
    uint8_t old[kKeyLen];
    bool    exists = false;
    portENTER_CRITICAL(&s_mux);
    Entry* slot = find(node_id);
    if (slot != nullptr) {
        exists = true;
        // Skip work + NVS churn when the same key arrives again.
        slot->last_seen_seq = ++s_seq;
        if (std::memcmp(slot->pub, pub, kKeyLen) == 0) {
            slot->pinned = pub_pinned;
            portEXIT_CRITICAL(&s_mux);
            return true;
        }
        std::memcpy(old, slot->pub, kKeyLen);
    }
    portEXIT_CRITICAL(&s_mux);

    // A pinned key (a remote-admin key) is never replaced by a different one:
    // a forged NodeInfo claiming the admin's node id must not lock the admin
    // out. The predicate takes its own lock, so it runs outside ours.
    const bool pinned = exists && s_pin_pred != nullptr && s_pin_pred(old);
    if (policy::decide(exists, /*same=*/false, pinned, source) == policy::Decision::Keep) {
        LL_LOG_W(kTag, "record: keeping %s key for %08x",
                 pinned ? "pinned" : "first-seen",
                 static_cast<unsigned>(node_id));
        return false;
    }

    portENTER_CRITICAL(&s_mux);
    slot = find(node_id);
    if (slot != nullptr && source == KeySource::Broadcast &&
        std::memcmp(slot->pub, pub, kKeyLen) != 0) {
        // Another task cached a different key between the two critical
        // sections; a broadcast still may not replace it.
        portEXIT_CRITICAL(&s_mux);
        return false;
    }
    if (slot == nullptr) {
        slot = s_count < kCapacity ? &s_entries[s_count++] : &s_entries[lru_index()];
        slot->node_id = node_id;
    }
    std::memcpy(slot->pub, pub, kKeyLen);
    slot->last_seen_seq = ++s_seq;
    slot->pinned = pub_pinned;
    s_dirty = true;
    portEXIT_CRITICAL(&s_mux);
    return true;
}

void refresh_pins() {
    if (s_pin_pred == nullptr) return;
    for (size_t i = 0; i < kCapacity; ++i) {
        uint32_t id = 0;
        uint8_t  pub[kKeyLen];
        portENTER_CRITICAL(&s_mux);
        if (i < s_count) {
            id = s_entries[i].node_id;
            std::memcpy(pub, s_entries[i].pub, kKeyLen);
        }
        portEXIT_CRITICAL(&s_mux);
        if (id == 0) break;
        const bool pinned = s_pin_pred(pub);
        portENTER_CRITICAL(&s_mux);
        Entry* e = find(id);
        // Skip an entry another task replaced in between.
        if (e != nullptr && std::memcmp(e->pub, pub, kKeyLen) == 0) e->pinned = pinned;
        portEXIT_CRITICAL(&s_mux);
    }
}

bool lookup(uint32_t node_id, uint8_t out[kKeyLen]) {
    if (node_id == 0) return false;
    portENTER_CRITICAL(&s_mux);
    Entry* slot = find(node_id);
    if (slot != nullptr) {
        std::memcpy(out, slot->pub, kKeyLen);
        slot->last_seen_seq = ++s_seq;  // refresh LRU on read too
    }
    portEXIT_CRITICAL(&s_mux);
    return slot != nullptr;
}

size_t size() { return s_count; }

bool flush_pending(uint32_t now_ms) {
    portENTER_CRITICAL(&s_mux);
    const bool dirty = s_dirty;
    portEXIT_CRITICAL(&s_mux);
    if (!dirty) return false;
    if (s_last_flush_ms != 0 &&
        static_cast<uint32_t>(now_ms - s_last_flush_ms) < kFlushIntervalMs) {
        return false;
    }
    s_last_flush_ms = now_ms;
    return flush_now();
}

} // namespace landlink::features::pki_keystore
