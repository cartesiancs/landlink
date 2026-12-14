#pragma once

// One mention command: when this node is mentioned (or DMed) with the
// rule's trigger, it answers with the rule's action, if the sender is
// allowed. Limits, validation and the NVS blob layout (NVS ll.auto, one blob
// per slot r0..r7). Header-only and pure (test/test_auto_rule).

#include <cstddef>
#include <cstdint>
#include <cstring>

#include "features/auto_reply/mention_token.h"

namespace landlink::features::auto_reply {

inline constexpr size_t kMaxRules        = 8;
inline constexpr size_t kMaxTriggerBytes = 32;
// The rule must fit one AUTO_RULE_RESULT EVT (240 B) with every TLV, and a
// channel reply adds an 11 B "@!xxxxxxxx " prefix.
inline constexpr size_t kMaxReplyBytes   = 150;
inline constexpr size_t kMaxNodes        = 8;
inline constexpr size_t kMaxTrusted      = 16;

// Values match the protocol.yaml auto_actions / auto_permissions enums.
enum class Action : uint8_t {
    ReplyText     = 0,
    ReplyTime     = 1,
    ReplyPosition = 2,
};

enum class Permission : uint8_t {
    Everyone  = 0,
    MyDevices = 1,
    Selected  = 2,
};

inline bool is_valid_action(uint8_t raw) {
    return raw <= static_cast<uint8_t>(Action::ReplyPosition);
}
inline bool is_valid_permission(uint8_t raw) {
    return raw <= static_cast<uint8_t>(Permission::Selected);
}

// MY_DEVICES and SELECTED name who may run the rule, which only a PKI DM
// proves (a channel message's sender field can be forged by anyone holding
// the channel key).
inline bool is_restricted(Permission p) { return p != Permission::Everyone; }

struct Rule {
    bool       enabled    = true;
    Action     action     = Action::ReplyText;
    Permission permission = Permission::Everyone;
    uint8_t    trigger_len = 0;
    char       trigger[kMaxTriggerBytes] = {};
    uint8_t    reply_len   = 0;
    char       reply[kMaxReplyBytes] = {};
    uint8_t    node_count  = 0;
    uint32_t   nodes[kMaxNodes] = {};
};

inline bool is_space(uint8_t c) { return c == ' '; }

// Well-formed UTF-8 (no overlongs, surrogates or code points past U+10FFFF)
// without C0 controls or DEL; `allow_newline` lets '\n' through for reply
// text. These strings go out verbatim in other people's chats.
inline bool is_clean_text(const uint8_t* s, size_t n, bool allow_newline) {
    size_t i = 0;
    while (i < n) {
        const uint8_t b = s[i];
        if (b < 0x80) {
            if (b == '\n' && allow_newline) {
                i += 1;
                continue;
            }
            if (b < 0x20 || b == 0x7F) return false;
            i += 1;
            continue;
        }
        size_t   extra = 0;
        uint32_t cp    = 0;
        uint32_t min   = 0;
        if ((b & 0xE0) == 0xC0) {
            extra = 1; cp = b & 0x1F; min = 0x80;
        } else if ((b & 0xF0) == 0xE0) {
            extra = 2; cp = b & 0x0F; min = 0x800;
        } else if ((b & 0xF8) == 0xF0) {
            extra = 3; cp = b & 0x07; min = 0x10000;
        } else {
            return false;
        }
        if (i + extra >= n) return false;
        for (size_t k = 1; k <= extra; ++k) {
            const uint8_t c = s[i + k];
            if ((c & 0xC0) != 0x80) return false;
            cp = (cp << 6) | (c & 0x3F);
        }
        if (cp < min || cp > 0x10FFFF) return false;
        if (cp >= 0xD800 && cp <= 0xDFFF) return false;
        i += 1 + extra;
    }
    return true;
}

// Trims spaces and collapses runs of them into one, in place. Returns the
// new length. The trigger is stored this way so what the app shows is what
// the matcher compares (case aside).
inline size_t collapse_spaces(char* s, size_t n) {
    size_t w = 0;
    bool pending_space = false;
    for (size_t r = 0; r < n; ++r) {
        const auto c = static_cast<uint8_t>(s[r]);
        if (is_space(c)) {
            pending_space = w > 0;
            continue;
        }
        if (pending_space) {
            s[w++] = ' ';
            pending_space = false;
        }
        s[w++] = s[r];
    }
    return w;
}

// Copies a trigger in (trimmed, spaces collapsed) and validates it: 1..32
// bytes of clean single-line UTF-8 without a mention token (a trigger that
// names a node could never be typed as a command, the token is stripped).
inline bool set_trigger(Rule& r, const uint8_t* s, size_t n) {
    if (s == nullptr || n == 0 || n > 255) return false;
    if (!is_clean_text(s, n, false)) return false;
    char tmp[256];
    std::memcpy(tmp, s, n);
    const size_t len = collapse_spaces(tmp, n);
    if (len == 0 || len > kMaxTriggerBytes) return false;
    if (contains_token(reinterpret_cast<const uint8_t*>(tmp), len)) return false;
    std::memcpy(r.trigger, tmp, len);
    r.trigger_len = static_cast<uint8_t>(len);
    return true;
}

// Reply text: 1..150 bytes of clean UTF-8 (newlines allowed), not blank.
inline bool set_reply(Rule& r, const uint8_t* s, size_t n) {
    if (s == nullptr || n == 0 || n > kMaxReplyBytes) return false;
    if (!is_clean_text(s, n, true)) return false;
    bool blank = true;
    for (size_t i = 0; i < n; ++i) {
        if (s[i] != ' ' && s[i] != '\n') {
            blank = false;
            break;
        }
    }
    if (blank) return false;
    std::memcpy(r.reply, s, n);
    r.reply_len = static_cast<uint8_t>(n);
    return true;
}

inline bool is_valid_node_id(uint32_t id) {
    return id != 0 && id != 0xFFFFFFFFu;
}

// Node ids: `count` u32 LE values, each a real node id, no duplicates.
inline bool set_nodes(uint32_t* out, uint8_t& out_count, size_t max,
                      const uint8_t* bytes, size_t len) {
    if (bytes == nullptr && len != 0) return false;
    if (len % 4 != 0 || len / 4 > max) return false;
    const size_t count = len / 4;
    for (size_t i = 0; i < count; ++i) {
        const uint8_t* p = bytes + i * 4;
        const uint32_t id = static_cast<uint32_t>(p[0]) |
                            (static_cast<uint32_t>(p[1]) << 8) |
                            (static_cast<uint32_t>(p[2]) << 16) |
                            (static_cast<uint32_t>(p[3]) << 24);
        if (!is_valid_node_id(id)) return false;
        for (size_t k = 0; k < i; ++k) {
            if (out[k] == id) return false;
        }
        out[i] = id;
    }
    out_count = static_cast<uint8_t>(count);
    return true;
}

// The whole rule is consistent: a trigger, reply text exactly when the
// action needs it, nodes exactly when the permission needs them.
inline bool is_consistent(const Rule& r) {
    if (r.trigger_len == 0 || r.trigger_len > kMaxTriggerBytes) return false;
    if (r.action == Action::ReplyText) {
        if (r.reply_len == 0 || r.reply_len > kMaxReplyBytes) return false;
    } else if (r.reply_len != 0) {
        return false;
    }
    if (r.permission == Permission::Selected) {
        if (r.node_count == 0 || r.node_count > kMaxNodes) return false;
    } else if (r.node_count != 0) {
        return false;
    }
    return true;
}

// NVS blob, version 1:
//   [ver=1][flags: bit0 enabled][action][permission]
//   [trigger_len][trigger][reply_len][reply][node_count][node u32 LE]*
inline constexpr uint8_t kBlobVersion = 1;
inline constexpr size_t  kMaxBlobLen  =
    4 + 1 + kMaxTriggerBytes + 1 + kMaxReplyBytes + 1 + 4 * kMaxNodes;

inline size_t pack(const Rule& r, uint8_t* out, size_t cap) {
    if (out == nullptr || cap < kMaxBlobLen || !is_consistent(r)) return 0;
    size_t n = 0;
    out[n++] = kBlobVersion;
    out[n++] = r.enabled ? 1 : 0;
    out[n++] = static_cast<uint8_t>(r.action);
    out[n++] = static_cast<uint8_t>(r.permission);
    out[n++] = r.trigger_len;
    std::memcpy(out + n, r.trigger, r.trigger_len);
    n += r.trigger_len;
    out[n++] = r.reply_len;
    std::memcpy(out + n, r.reply, r.reply_len);
    n += r.reply_len;
    out[n++] = r.node_count;
    for (size_t i = 0; i < r.node_count; ++i) {
        const uint32_t v = r.nodes[i];
        out[n++] = static_cast<uint8_t>(v & 0xFF);
        out[n++] = static_cast<uint8_t>((v >> 8) & 0xFF);
        out[n++] = static_cast<uint8_t>((v >> 16) & 0xFF);
        out[n++] = static_cast<uint8_t>((v >> 24) & 0xFF);
    }
    return n;
}

// Rejects (leaving `out` untouched) anything that is not a valid version 1
// rule, so a corrupt blob drops that one rule instead of answering garbage.
inline bool unpack(const uint8_t* buf, size_t len, Rule& out) {
    if (buf == nullptr || len < 7 || buf[0] != kBlobVersion) return false;
    if (buf[1] > 1 || !is_valid_action(buf[2]) || !is_valid_permission(buf[3])) return false;
    Rule r;
    r.enabled    = buf[1] == 1;
    r.action     = static_cast<Action>(buf[2]);
    r.permission = static_cast<Permission>(buf[3]);
    size_t n = 4;
    const size_t tlen = buf[n++];
    if (n + tlen > len) return false;
    if (!set_trigger(r, buf + n, tlen)) return false;
    // The stored trigger is already normalised; a blob that is not is corrupt.
    if (r.trigger_len != tlen) return false;
    n += tlen;
    if (n + 1 > len) return false;
    const size_t rlen = buf[n++];
    if (n + rlen > len) return false;
    if (rlen != 0 && !set_reply(r, buf + n, rlen)) return false;
    n += rlen;
    if (n + 1 > len) return false;
    const size_t count = buf[n++];
    if (n + count * 4 != len) return false;
    if (!set_nodes(r.nodes, r.node_count, kMaxNodes, buf + n, count * 4)) return false;
    if (!is_consistent(r)) return false;
    out = r;
    return true;
}

// Trusted list (MY_DEVICES) blob: [ver=1][count][node u32 LE]*.
inline constexpr size_t kMaxTrustedBlobLen = 2 + 4 * kMaxTrusted;

inline size_t pack_trusted(const uint32_t* ids, size_t count, uint8_t* out, size_t cap) {
    if (out == nullptr || count > kMaxTrusted || cap < 2 + 4 * count) return 0;
    size_t n = 0;
    out[n++] = kBlobVersion;
    out[n++] = static_cast<uint8_t>(count);
    for (size_t i = 0; i < count; ++i) {
        const uint32_t v = ids[i];
        out[n++] = static_cast<uint8_t>(v & 0xFF);
        out[n++] = static_cast<uint8_t>((v >> 8) & 0xFF);
        out[n++] = static_cast<uint8_t>((v >> 16) & 0xFF);
        out[n++] = static_cast<uint8_t>((v >> 24) & 0xFF);
    }
    return n;
}

inline bool unpack_trusted(const uint8_t* buf, size_t len, uint32_t* out, uint8_t& out_count) {
    if (buf == nullptr || len < 2 || buf[0] != kBlobVersion) return false;
    const size_t count = buf[1];
    if (len != 2 + count * 4) return false;
    uint32_t tmp[kMaxTrusted] = {};
    uint8_t  n = 0;
    if (!set_nodes(tmp, n, kMaxTrusted, buf + 2, count * 4)) return false;
    std::memcpy(out, tmp, sizeof(uint32_t) * n);
    out_count = n;
    return true;
}

} // namespace landlink::features::auto_reply
