// Native unit tests for Unix time to civil date and the local-time string.

#include <unity.h>

#include <cstdint>
#include <cstring>

#include "shared/util/civil_time.h"

using namespace landlink::util::civil_time;

void setUp() {}
void tearDown() {}

void test_epoch_zero() {
    const Civil c = from_unix_seconds(0);
    TEST_ASSERT_EQUAL_INT32(1970, c.year);
    TEST_ASSERT_EQUAL_UINT8(1, c.month);
    TEST_ASSERT_EQUAL_UINT8(1, c.day);
    TEST_ASSERT_EQUAL_UINT8(0, c.hour);
}

void test_known_dates() {
    // 2026-12-14 06:30:12 UTC
    Civil c = from_unix_seconds(1797229812);
    TEST_ASSERT_EQUAL_INT32(2026, c.year);
    TEST_ASSERT_EQUAL_UINT8(12, c.month);
    TEST_ASSERT_EQUAL_UINT8(14, c.day);
    TEST_ASSERT_EQUAL_UINT8(6, c.hour);
    TEST_ASSERT_EQUAL_UINT8(30, c.minute);
    TEST_ASSERT_EQUAL_UINT8(12, c.second);
    // Leap day 2024-02-29 23:59:59 UTC
    c = from_unix_seconds(1709251199);
    TEST_ASSERT_EQUAL_INT32(2024, c.year);
    TEST_ASSERT_EQUAL_UINT8(2, c.month);
    TEST_ASSERT_EQUAL_UINT8(29, c.day);
    TEST_ASSERT_EQUAL_UINT8(23, c.hour);
    TEST_ASSERT_EQUAL_UINT8(59, c.minute);
    TEST_ASSERT_EQUAL_UINT8(59, c.second);
    // 2100 is not a leap year: 2100-02-28 + 1 day = 2100-03-01
    c = from_unix_seconds(4107542400);
    TEST_ASSERT_EQUAL_INT32(2100, c.year);
    TEST_ASSERT_EQUAL_UINT8(3, c.month);
    TEST_ASSERT_EQUAL_UINT8(1, c.day);
}

void test_negative_seconds_before_epoch() {
    const Civil c = from_unix_seconds(-1);
    TEST_ASSERT_EQUAL_INT32(1969, c.year);
    TEST_ASSERT_EQUAL_UINT8(12, c.month);
    TEST_ASSERT_EQUAL_UINT8(31, c.day);
    TEST_ASSERT_EQUAL_UINT8(23, c.hour);
    TEST_ASSERT_EQUAL_UINT8(59, c.minute);
    TEST_ASSERT_EQUAL_UINT8(59, c.second);
}

void test_format_korea_offset_crosses_midnight() {
    char buf[40];
    // 2026-12-14 18:30:12 UTC is 2026-12-15 03:30:12 in UTC+09:00.
    const size_t n = format_local(1797273012000ULL, 540, buf, sizeof(buf));
    TEST_ASSERT_EQUAL_size_t(std::strlen("2026-12-15 03:30:12 UTC+09:00"), n);
    TEST_ASSERT_EQUAL_STRING("2026-12-15 03:30:12 UTC+09:00", buf);
}

void test_format_negative_half_hour_offset() {
    char buf[40];
    // 2026-01-01 01:00:00 UTC in Newfoundland (UTC-03:30) is the day before.
    format_local(1767229200000ULL, -210, buf, sizeof(buf));
    TEST_ASSERT_EQUAL_STRING("2025-12-31 21:30:00 UTC-03:30", buf);
}

void test_format_utc() {
    char buf[40];
    format_local(0, 0, buf, sizeof(buf));
    TEST_ASSERT_EQUAL_STRING("1970-01-01 00:00:00 UTC+00:00", buf);
}

void test_format_rejects_bad_offset_and_small_buffer() {
    char buf[40];
    TEST_ASSERT_EQUAL_size_t(0, format_local(0, 841, buf, sizeof(buf)));
    TEST_ASSERT_EQUAL_size_t(0, format_local(0, -721, buf, sizeof(buf)));
    char tiny[10];
    TEST_ASSERT_EQUAL_size_t(0, format_local(0, 0, tiny, sizeof(tiny)));
    TEST_ASSERT_EQUAL_CHAR('\0', tiny[0]);
}

void test_tz_offset_range() {
    TEST_ASSERT_TRUE(is_valid_tz_offset(-720));
    TEST_ASSERT_TRUE(is_valid_tz_offset(840));
    TEST_ASSERT_TRUE(is_valid_tz_offset(345));  // Nepal UTC+05:45
    TEST_ASSERT_FALSE(is_valid_tz_offset(-721));
    TEST_ASSERT_FALSE(is_valid_tz_offset(841));
}

int main(int /*argc*/, char** /*argv*/) {
    UNITY_BEGIN();
    RUN_TEST(test_epoch_zero);
    RUN_TEST(test_known_dates);
    RUN_TEST(test_negative_seconds_before_epoch);
    RUN_TEST(test_format_korea_offset_crosses_midnight);
    RUN_TEST(test_format_negative_half_hour_offset);
    RUN_TEST(test_format_utc);
    RUN_TEST(test_format_rejects_bad_offset_and_small_buffer);
    RUN_TEST(test_tz_offset_range);
    return UNITY_END();
}
