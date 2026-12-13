#pragma once

// SNR readings in tenths of a dB. Pure, native-tested (test/test_snr).
//
// The SX1262 reports SNR from about -32 to +31.75 dB. LongFast (SF11) still
// decodes near -17.5 dB and nearby links easily read above +12.7 dB, so dB*10
// does not fit an int8_t: a narrowing cast wrapped -15 dB to +10.6 dB and
// inverted the MAC's SNR-weighted relay order. On the device the value is an
// int16_t; only the 1-byte SNR_DB_E1 field the app reads is narrowed, and
// that narrowing saturates instead of wrapping.

#include <cmath>
#include <cstdint>

namespace landlink::util::snr {

// dB -> dB*10, rounded and saturated to int16_t (NaN reads as 0).
inline int16_t to_x10(float snr_db) {
    if (std::isnan(snr_db)) return 0;
    const float x10 = snr_db * 10.0f;
    if (x10 >= 32767.0f) return INT16_MAX;
    if (x10 <= -32768.0f) return INT16_MIN;
    return static_cast<int16_t>(std::lround(x10));
}

// dB*10 -> the 1-byte wire field, saturated to -12.8 .. +12.7 dB.
constexpr int8_t to_wire_i8(int16_t snr_x10) {
    return snr_x10 > 127    ? int8_t{127}
         : snr_x10 < -128   ? int8_t{-128}
                            : static_cast<int8_t>(snr_x10);
}

} // namespace landlink::util::snr
