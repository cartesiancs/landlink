#pragma once

// Text of a mention command's answer. Pure (test/test_auto_format).
//
//   channel  "@!<sender id> <body>", so the sender's client shows a mention
//   DM       "<body>"
//
// Bodies: the rule's reply text, the local time ("2026-12-14 15:30:12
// UTC+09:00") or the node's position ("37.56650, 126.97800 (GPS, 2 min
// ago)"). The whole message is cut to kMaxMessageBytes on a UTF-8 boundary.

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>

#include "shared/util/civil_time.h"

namespace landlink::features::auto_reply {

// send_chat's limit for one Meshtastic text.
inline constexpr size_t kMaxMessageBytes = 200;

inline constexpr const char* kTimeUnavailable     = "Time unavailable";
inline constexpr const char* kPositionUnavailable = "Position unavailable";

// Largest prefix of s[0..len) that does not end inside a UTF-8 sequence.
inline size_t utf8_prefix(const char* s, size_t len) {
    if (s == nullptr || len == 0) return 0;
    size_t i = len;
    size_t cont = 0;
    while (i > 0 && cont < 3) {
        const auto b = static_cast<uint8_t>(s[i - 1]);
        if ((b & 0xC0) != 0x80) break;
        --i;
        ++cont;
    }
    if (i == 0) return 0;
    const auto lead = static_cast<uint8_t>(s[i - 1]);
    size_t need = 0;
    if (lead < 0x80) need = 0;
    else if ((lead & 0xE0) == 0xC0) need = 1;
    else if ((lead & 0xF0) == 0xE0) need = 2;
    else if ((lead & 0xF8) == 0xF0) need = 3;
    else return i - 1;  // stray byte: drop it
    return cont == need ? len : i - 1;
}

inline size_t append(char* out, size_t cap, size_t n, const char* s, size_t len) {
    if (n >= cap) return n;
    const size_t room = cap - n;
    const size_t take = len < room ? len : utf8_prefix(s, room);
    std::memcpy(out + n, s, take);
    return n + take;
}

// The full message: optional mention prefix, then the body, cut to
// kMaxMessageBytes. `out` must hold kMaxMessageBytes. Returns its length.
inline size_t compose(char* out, bool channel, uint32_t sender,
                      const char* body, size_t body_len) {
    size_t n = 0;
    if (channel) {
        char prefix[12];
        const int p = std::snprintf(prefix, sizeof(prefix), "@!%08lx ",
                                    static_cast<unsigned long>(sender));
        if (p > 0) n = append(out, kMaxMessageBytes, n, prefix, static_cast<size_t>(p));
    }
    return append(out, kMaxMessageBytes, n, body, body_len);
}

inline size_t copy_str(char* out, size_t cap, const char* s) {
    const size_t len = std::strlen(s);
    if (out == nullptr || cap <= len) return 0;
    std::memcpy(out, s, len + 1);
    return len;
}

// REPLY_TIME body.
inline size_t format_time(char* out, size_t cap, bool has_time,
                          uint64_t epoch_ms, int32_t tz_offset_min) {
    if (has_time) {
        const size_t n = util::civil_time::format_local(epoch_ms, tz_offset_min, out, cap);
        if (n > 0) return n;
    }
    return copy_str(out, cap, kTimeUnavailable);
}

struct PositionInput {
    bool     has_loc = false;
    int32_t  lat_e7  = 0;
    int32_t  lon_e7  = 0;
    bool     fixed   = false;   // a user-set position, not the GPS
    bool     has_age = false;   // GPS fix age known
    uint32_t age_s   = 0;
};

// Degrees with five decimals (~1 m), from the e7 integer without floats.
inline int format_degrees(char* out, size_t cap, int32_t e7) {
    const bool neg = e7 < 0;
    const uint64_t mag = neg ? static_cast<uint64_t>(-static_cast<int64_t>(e7))
                             : static_cast<uint64_t>(e7);
    const uint64_t e5 = (mag + 50) / 100;
    // A value that rounds to zero is "0.00000", not "-0.00000".
    return std::snprintf(out, cap, "%s%lu.%05lu", neg && e5 != 0 ? "-" : "",
                         static_cast<unsigned long>(e5 / 100000),
                         static_cast<unsigned long>(e5 % 100000));
}

inline int format_age(char* out, size_t cap, uint32_t age_s) {
    if (age_s < 60) return std::snprintf(out, cap, "%lu s ago", static_cast<unsigned long>(age_s));
    if (age_s < 3600) return std::snprintf(out, cap, "%lu min ago", static_cast<unsigned long>(age_s / 60));
    if (age_s < 86400) return std::snprintf(out, cap, "%lu h ago", static_cast<unsigned long>(age_s / 3600));
    return std::snprintf(out, cap, "%lu d ago", static_cast<unsigned long>(age_s / 86400));
}

// REPLY_POSITION body.
inline size_t format_position(char* out, size_t cap, const PositionInput& in) {
    if (!in.has_loc) return copy_str(out, cap, kPositionUnavailable);
    char lat[16];
    char lon[16];
    char source[24];
    if (format_degrees(lat, sizeof(lat), in.lat_e7) <= 0 ||
        format_degrees(lon, sizeof(lon), in.lon_e7) <= 0) {
        return copy_str(out, cap, kPositionUnavailable);
    }
    if (in.fixed) {
        std::snprintf(source, sizeof(source), "fixed");
    } else if (in.has_age) {
        char age[16];
        format_age(age, sizeof(age), in.age_s);
        std::snprintf(source, sizeof(source), "GPS, %s", age);
    } else {
        std::snprintf(source, sizeof(source), "GPS");
    }
    const int n = std::snprintf(out, cap, "%s, %s (%s)", lat, lon, source);
    if (n <= 0 || static_cast<size_t>(n) >= cap) return copy_str(out, cap, kPositionUnavailable);
    return static_cast<size_t>(n);
}

} // namespace landlink::features::auto_reply
