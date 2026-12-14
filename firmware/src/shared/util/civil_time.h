#pragma once

// Unix time to a civil (proleptic Gregorian) date and a local-time string,
// for the mention-command REPLY_TIME answer. Header-only and pure so the
// native tests cover the calendar math (test/test_civil_time).

#include <cstddef>
#include <cstdint>
#include <cstdio>

namespace landlink::util::civil_time {

// Minutes east of UTC. UTC-12:00 to UTC+14:00 covers every zone in use.
inline constexpr int32_t kMinTzOffsetMin = -720;
inline constexpr int32_t kMaxTzOffsetMin = 840;

inline bool is_valid_tz_offset(int32_t minutes) {
    return minutes >= kMinTzOffsetMin && minutes <= kMaxTzOffsetMin;
}

struct Civil {
    int32_t year   = 1970;
    uint8_t month  = 1;   // 1..12
    uint8_t day    = 1;   // 1..31
    uint8_t hour   = 0;
    uint8_t minute = 0;
    uint8_t second = 0;
};

// Days since 1970-01-01 to a date (Howard Hinnant's civil_from_days).
inline void civil_from_days(int64_t z, int32_t& y, uint8_t& m, uint8_t& d) {
    z += 719468;
    const int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    const int64_t doe = z - era * 146097;
    const int64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    const int64_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const int64_t mp  = (5 * doy + 2) / 153;
    const int64_t dd  = doy - (153 * mp + 2) / 5 + 1;
    const int64_t mm  = mp < 10 ? mp + 3 : mp - 9;
    y = static_cast<int32_t>(yoe + era * 400 + (mm <= 2 ? 1 : 0));
    m = static_cast<uint8_t>(mm);
    d = static_cast<uint8_t>(dd);
}

inline Civil from_unix_seconds(int64_t s) {
    int64_t days = s / 86400;
    int64_t rem  = s % 86400;
    if (rem < 0) {
        rem += 86400;
        --days;
    }
    Civil c;
    civil_from_days(days, c.year, c.month, c.day);
    c.hour   = static_cast<uint8_t>(rem / 3600);
    c.minute = static_cast<uint8_t>((rem % 3600) / 60);
    c.second = static_cast<uint8_t>(rem % 60);
    return c;
}

// "2026-12-14 15:30:12 UTC+09:00": the local time `tz_offset_min` east of
// UTC, with the offset spelled out because the device cannot know the zone
// name. Returns the length written (without the NUL), 0 if `cap` is too
// small or the offset is out of range.
inline size_t format_local(uint64_t epoch_ms, int32_t tz_offset_min,
                           char* out, size_t cap) {
    if (out == nullptr || cap == 0 || !is_valid_tz_offset(tz_offset_min)) return 0;
    const int64_t local_s = static_cast<int64_t>(epoch_ms / 1000ULL) +
                            static_cast<int64_t>(tz_offset_min) * 60;
    const Civil c = from_unix_seconds(local_s);
    const char sign = tz_offset_min < 0 ? '-' : '+';
    const int32_t abs_min = tz_offset_min < 0 ? -tz_offset_min : tz_offset_min;
    const int n = std::snprintf(out, cap, "%04ld-%02u-%02u %02u:%02u:%02u UTC%c%02ld:%02ld",
                                static_cast<long>(c.year),
                                static_cast<unsigned>(c.month),
                                static_cast<unsigned>(c.day),
                                static_cast<unsigned>(c.hour),
                                static_cast<unsigned>(c.minute),
                                static_cast<unsigned>(c.second),
                                sign,
                                static_cast<long>(abs_min / 60),
                                static_cast<long>(abs_min % 60));
    if (n <= 0 || static_cast<size_t>(n) >= cap) {
        out[0] = '\0';
        return 0;
    }
    return static_cast<size_t>(n);
}

} // namespace landlink::util::civil_time
