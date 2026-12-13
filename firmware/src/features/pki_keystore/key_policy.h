#pragma once

// When a peer's cached X25519 public key may be replaced. Pure, so it is
// native-testable (test/test_pki_key_policy); pki_keystore.cpp applies it.
//
// A NodeInfo is unauthenticated: anyone on a channel (the default one uses a
// public key) can broadcast one for any node id. Letting it overwrite a
// cached key would let an attacker swap in their own key for a victim, read
// the DMs sent to the victim and send PKI DMs the app shows as authenticated
// from the victim. So, as upstream NodeDB::updateUser does, a broadcast key
// only fills an empty slot (trust on first use). A key replaces a cached one
// only when the peer proved it holds it (a PKI frame opened with it) or the
// local app supplied it.

#include <cstdint>

namespace landlink::features::pki_keystore::policy {

enum class KeySource : uint8_t {
    Broadcast,  // NodeInfo heard over the air
    Proven,     // a PKI frame from the node opened with this key
    Host,       // supplied by the local app (ADMIN_SEND)
};

enum class Decision : uint8_t {
    Insert,   // no entry for the node yet: store it
    Refresh,  // the same key again: only refresh recency
    Replace,  // overwrite the cached key
    Keep,     // leave the cached key alone, report the update as refused
};

// `exists`: an entry for the node id is cached. `same`: it holds this exact
// key. `pinned`: the cached key is pinned (a remote-admin key), which no
// source may replace.
constexpr Decision decide(bool exists, bool same, bool pinned, KeySource src) {
    if (!exists) return Decision::Insert;
    if (same) return Decision::Refresh;
    if (pinned) return Decision::Keep;
    return src == KeySource::Broadcast ? Decision::Keep : Decision::Replace;
}

} // namespace landlink::features::pki_keystore::policy
