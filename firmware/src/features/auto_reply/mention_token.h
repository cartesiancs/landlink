#pragma once

// The Meshtastic @mention token: the literal text "@!" followed by exactly
// eight hex digits that are not followed by another hex digit, naming a node
// by its id ("@!a1b2c3d4"). Every Meshtastic client (Android, iOS, web)
// writes it in lowercase and compares it case-insensitively; there is no
// protocol field for mentions. Pure, no Arduino deps (test/test_auto_match).

#include <cstddef>
#include <cstdint>

namespace landlink::features::auto_reply {

inline constexpr size_t kMentionTokenLen = 10;  // "@!" + 8 hex digits

inline bool is_hex_digit(uint8_t c) {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

inline uint32_t hex_value(uint8_t c) {
    if (c >= '0' && c <= '9') return static_cast<uint32_t>(c - '0');
    if (c >= 'a' && c <= 'f') return static_cast<uint32_t>(c - 'a' + 10);
    return static_cast<uint32_t>(c - 'A' + 10);
}

// True when a token starts at text[i]; its node id goes to `node`.
inline bool token_at(const uint8_t* text, size_t len, size_t i, uint32_t& node) {
    if (text == nullptr || i + kMentionTokenLen > len) return false;
    if (text[i] != '@' || text[i + 1] != '!') return false;
    uint32_t v = 0;
    for (size_t k = 0; k < 8; ++k) {
        const uint8_t c = text[i + 2 + k];
        if (!is_hex_digit(c)) return false;
        v = (v << 4) | hex_value(c);
    }
    // A ninth hex digit makes it a different, longer id: not a mention.
    if (i + kMentionTokenLen < len && is_hex_digit(text[i + kMentionTokenLen])) return false;
    node = v;
    return true;
}

inline bool contains_token(const uint8_t* text, size_t len) {
    uint32_t node = 0;
    for (size_t i = 0; i < len; ++i) {
        if (token_at(text, len, i, node)) return true;
    }
    return false;
}

inline bool mentions_node(const uint8_t* text, size_t len, uint32_t node_id) {
    uint32_t node = 0;
    for (size_t i = 0; i < len; ++i) {
        if (token_at(text, len, i, node) && node == node_id) return true;
    }
    return false;
}

} // namespace landlink::features::auto_reply
