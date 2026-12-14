#pragma once

// Decides whether a received chat runs a mention command. Pure and
// allocation-free: it runs on the LoRa RX task with a small stack
// (test/test_auto_match).
//
//   1. Addressed: a DM to this node, or a channel broadcast carrying this
//      node's mention token.
//   2. Command: the text with every mention token removed, trimmed, runs of
//      whitespace collapsed to one space, ASCII letters lowercased. It must
//      equal a rule's trigger normalised the same way.
//   3. Permitted: EVERYONE answers anyone; MY_DEVICES and SELECTED answer
//      only a PKI DM from a listed node.

#include <cstddef>
#include <cstdint>
#include <cstring>

#include "features/auto_reply/auto_rule.h"
#include "features/auto_reply/mention_token.h"

namespace landlink::features::auto_reply {

inline constexpr uint32_t kBroadcast = 0xFFFFFFFFu;

// A normalised command or trigger fits kMaxTriggerBytes; one byte more tells
// "too long" apart from "exactly 32".
inline constexpr size_t kNormCap = kMaxTriggerBytes + 1;

inline bool is_ascii_whitespace(uint8_t c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\v' || c == '\f';
}

inline uint8_t ascii_lower(uint8_t c) {
    return (c >= 'A' && c <= 'Z') ? static_cast<uint8_t>(c + ('a' - 'A')) : c;
}

// Writes the normalised form of `text` to `out` (no NUL). Returns false when
// it would be longer than kMaxTriggerBytes, which no rule can match. A
// removed mention token separates words like a space does.
inline bool normalize(const uint8_t* text, size_t len, char* out, size_t& out_len) {
    out_len = 0;
    if (text == nullptr) return true;
    bool pending_space = false;
    size_t i = 0;
    while (i < len) {
        uint32_t node = 0;
        if (token_at(text, len, i, node)) {
            pending_space = out_len > 0;
            i += kMentionTokenLen;
            continue;
        }
        const uint8_t c = text[i];
        if (is_ascii_whitespace(c)) {
            pending_space = out_len > 0;
            ++i;
            continue;
        }
        if (pending_space) {
            if (out_len >= kMaxTriggerBytes) return false;
            out[out_len++] = ' ';
            pending_space = false;
        }
        if (out_len >= kMaxTriggerBytes) return false;
        out[out_len++] = static_cast<char>(ascii_lower(c));
        ++i;
    }
    return true;
}

// The trigger side of the comparison, precomputed when a rule is stored.
struct NormTrigger {
    uint8_t len = 0;
    char    text[kMaxTriggerBytes] = {};
};

inline bool normalize_trigger(const Rule& r, NormTrigger& out) {
    size_t n = 0;
    if (!normalize(reinterpret_cast<const uint8_t*>(r.trigger), r.trigger_len, out.text, n)) {
        return false;
    }
    if (n == 0) return false;
    out.len = static_cast<uint8_t>(n);
    return true;
}

inline bool same_trigger(const NormTrigger& a, const char* b, size_t b_len) {
    return a.len == b_len && std::memcmp(a.text, b, b_len) == 0;
}

struct Inbound {
    uint32_t self_id   = 0;
    uint32_t src       = 0;
    uint32_t dst       = kBroadcast;
    // The frame decrypted with the sender's X25519 key (Meshtastic PKI), so
    // `src` is proven. Only possible on a DM.
    bool     pki_proven = false;
};

enum class Addressed : uint8_t { No, Channel, Direct };

inline Addressed addressed(const Inbound& in, const uint8_t* text, size_t len) {
    if (in.src == in.self_id) return Addressed::No;
    if (in.dst == in.self_id) return Addressed::Direct;
    if (in.dst == kBroadcast && mentions_node(text, len, in.self_id)) return Addressed::Channel;
    return Addressed::No;
}

inline bool in_list(uint32_t id, const uint32_t* ids, size_t count) {
    for (size_t i = 0; i < count; ++i) {
        if (ids[i] == id) return true;
    }
    return false;
}

inline bool permitted(Permission p, Addressed how, const Inbound& in,
                      const uint32_t* trusted, size_t trusted_count,
                      const uint32_t* nodes, size_t node_count) {
    if (how == Addressed::No) return false;
    switch (p) {
    case Permission::Everyone:
        return true;
    case Permission::MyDevices:
        return how == Addressed::Direct && in.pki_proven &&
               in_list(in.src, trusted, trusted_count);
    case Permission::Selected:
        return how == Addressed::Direct && in.pki_proven &&
               in_list(in.src, nodes, node_count);
    }
    return false;
}

} // namespace landlink::features::auto_reply
