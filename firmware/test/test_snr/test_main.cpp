// Native unit tests for SNR handling (shared/util/snr.h) and the MAC's
// SNR-weighted contention window fed by it (transport/lora/mac_math.h).

#include <unity.h>

#include <cmath>

#include "shared/util/snr.h"
#include "transport/lora/mac_math.h"

namespace snr = landlink::util::snr;
namespace mm  = landlink::transport::lora::mac_math;

void setUp() {}
void tearDown() {}

void test_to_x10_keeps_weak_and_strong_links() {
    // -15 dB used to wrap to +10.6 dB through an int8_t.
    TEST_ASSERT_EQUAL_INT16(-150, snr::to_x10(-15.0f));
    TEST_ASSERT_EQUAL_INT16(-175, snr::to_x10(-17.5f));
    TEST_ASSERT_EQUAL_INT16(130, snr::to_x10(13.0f));
    TEST_ASSERT_EQUAL_INT16(-320, snr::to_x10(-32.0f));
    TEST_ASSERT_EQUAL_INT16(318, snr::to_x10(31.75f));  // rounds 317.5 away from zero
    TEST_ASSERT_EQUAL_INT16(0, snr::to_x10(0.0f));
}

void test_to_x10_saturates_and_handles_nan() {
    TEST_ASSERT_EQUAL_INT16(INT16_MAX, snr::to_x10(1e9f));
    TEST_ASSERT_EQUAL_INT16(INT16_MIN, snr::to_x10(-1e9f));
    TEST_ASSERT_EQUAL_INT16(0, snr::to_x10(std::nanf("")));
}

void test_wire_byte_saturates_instead_of_wrapping() {
    TEST_ASSERT_EQUAL_INT8(-128, snr::to_wire_i8(-150));
    TEST_ASSERT_EQUAL_INT8(127, snr::to_wire_i8(130));
    TEST_ASSERT_EQUAL_INT8(-128, snr::to_wire_i8(INT16_MIN));
    TEST_ASSERT_EQUAL_INT8(127, snr::to_wire_i8(INT16_MAX));
    TEST_ASSERT_EQUAL_INT8(-55, snr::to_wire_i8(-55));
    TEST_ASSERT_EQUAL_INT8(0, snr::to_wire_i8(0));
}

void test_weaker_link_never_gets_a_larger_window() {
    // The relay-order invariant across the whole SX1262 range: a weaker
    // reception gets a contention window no larger than a stronger one, so
    // edge-of-range nodes relay first. The int8_t path broke this below
    // -12.8 dB and above +12.7 dB.
    uint8_t prev = 0;
    for (int x10 = -320; x10 <= 318; x10 += 5) {
        const int16_t v = snr::to_x10(static_cast<float>(x10) / 10.0f);
        const uint8_t cw = mm::cw_size_from_snr(static_cast<float>(v) / 10.0f);
        TEST_ASSERT_TRUE_MESSAGE(cw >= prev, "CW must not shrink as SNR rises");
        prev = cw;
    }
    // The two readings the int8_t path swapped: -15 dB (wrapped to +10.6)
    // must now wait less than +13 dB (wrapped to -12.6).
    const auto cw_of = [](float db) {
        return mm::cw_size_from_snr(static_cast<float>(snr::to_x10(db)) / 10.0f);
    };
    TEST_ASSERT_TRUE(cw_of(-15.0f) < cw_of(13.0f));
    TEST_ASSERT_EQUAL_UINT8(mm::kCWmin, cw_of(-20.0f));
    TEST_ASSERT_EQUAL_UINT8(mm::kCWmax, cw_of(13.0f));
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_to_x10_keeps_weak_and_strong_links);
    RUN_TEST(test_to_x10_saturates_and_handles_nan);
    RUN_TEST(test_wire_byte_saturates_instead_of_wrapping);
    RUN_TEST(test_weaker_link_never_gets_a_larger_window);
    return UNITY_END();
}
