// Native unit tests for the Li-ion state of charge curve
// (shared/util/battery_curve.h).

#include <unity.h>

#include <cstdint>

#include "shared/util/battery_curve.h"

using landlink::battery::kOcvMv;
using landlink::battery::kOcvPoints;
using landlink::battery::percent_from_mv;

void setUp() {}
void tearDown() {}

void test_ends_clamp() {
    TEST_ASSERT_EQUAL_UINT8(100, percent_from_mv(4190));
    TEST_ASSERT_EQUAL_UINT8(100, percent_from_mv(4200));
    TEST_ASSERT_EQUAL_UINT8(100, percent_from_mv(4500));
    TEST_ASSERT_EQUAL_UINT8(0, percent_from_mv(3100));
    TEST_ASSERT_EQUAL_UINT8(0, percent_from_mv(2900));
    TEST_ASSERT_EQUAL_UINT8(0, percent_from_mv(0));
}

void test_table_points_are_exact_tens() {
    for (size_t i = 0; i < kOcvPoints; ++i) {
        const uint8_t want = static_cast<uint8_t>(100 - i * 10);
        TEST_ASSERT_EQUAL_UINT8(want, percent_from_mv(kOcvMv[i]));
    }
}

void test_between_points() {
    // 4050 mV is 90%, 4190 mV is 100%: halfway is 95%.
    TEST_ASSERT_EQUAL_UINT8(95, percent_from_mv(4120));
    // Fresh off the charger (4.10 V) the straight line said 88%.
    TEST_ASSERT_EQUAL_UINT8(93, percent_from_mv(4100));
    // Mid discharge (3.75 V): 50% on the line, 53% on the curve.
    TEST_ASSERT_EQUAL_UINT8(53, percent_from_mv(3750));
}

void test_monotonic() {
    uint8_t prev = 0;
    for (uint16_t mv = 3000; mv <= 4300; ++mv) {
        const uint8_t pct = percent_from_mv(mv);
        TEST_ASSERT_TRUE(pct >= prev);
        TEST_ASSERT_TRUE(pct <= 100);
        prev = pct;
    }
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_ends_clamp);
    RUN_TEST(test_table_points_are_exact_tens);
    RUN_TEST(test_between_points);
    RUN_TEST(test_monotonic);
    return UNITY_END();
}
