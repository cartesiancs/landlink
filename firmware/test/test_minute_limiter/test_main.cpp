// Native unit tests for the shared one-minute rate limiter.

#include <unity.h>

#include <cstdint>

#include "shared/util/minute_limiter.h"

using landlink::util::MinuteLimiter;

void setUp() {}
void tearDown() {}

void test_allows_up_to_limit_then_refuses() {
    MinuteLimiter l;
    for (int i = 0; i < 6; ++i) TEST_ASSERT_TRUE(l.allow(1000, 6));
    TEST_ASSERT_FALSE(l.allow(1000, 6));
    TEST_ASSERT_FALSE(l.allow(60999, 6));
}

void test_new_window_after_a_minute() {
    MinuteLimiter l;
    for (int i = 0; i < 3; ++i) TEST_ASSERT_TRUE(l.allow(5000, 3));
    TEST_ASSERT_FALSE(l.allow(64999, 3));
    TEST_ASSERT_TRUE(l.allow(65000, 3));
    TEST_ASSERT_TRUE(l.allow(65001, 3));
    TEST_ASSERT_TRUE(l.allow(65002, 3));
    TEST_ASSERT_FALSE(l.allow(65003, 3));
}

void test_window_survives_millis_wrap() {
    MinuteLimiter l;
    const uint32_t start = 0xFFFFFFFFu - 1000;  // 1 s before the wrap
    TEST_ASSERT_TRUE(l.allow(start, 1));
    TEST_ASSERT_FALSE(l.allow(start + 30000, 1));  // wrapped, 30 s later
    TEST_ASSERT_TRUE(l.allow(start + 60000, 1));
}

void test_zero_limit_refuses_everything() {
    MinuteLimiter l;
    TEST_ASSERT_FALSE(l.allow(0, 0));
    TEST_ASSERT_FALSE(l.allow(120000, 0));
}

int main(int /*argc*/, char** /*argv*/) {
    UNITY_BEGIN();
    RUN_TEST(test_allows_up_to_limit_then_refuses);
    RUN_TEST(test_new_window_after_a_minute);
    RUN_TEST(test_window_survives_millis_wrap);
    RUN_TEST(test_zero_limit_refuses_everything);
    return UNITY_END();
}
