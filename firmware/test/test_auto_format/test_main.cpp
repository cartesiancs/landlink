// Native unit tests for the text of mention-command answers.

#include <unity.h>

#include <cstdint>
#include <cstring>

#include "features/auto_reply/reply_format.h"

using namespace landlink::features::auto_reply;

void setUp() {}
void tearDown() {}

void test_channel_reply_mentions_sender() {
    char out[kMaxMessageBytes];
    const size_t n = compose(out, true, 0x0badcafe, "pong", 4);
    TEST_ASSERT_EQUAL_size_t(15, n);
    TEST_ASSERT_EQUAL_MEMORY("@!0badcafe pong", out, n);
}

void test_dm_reply_is_the_body() {
    char out[kMaxMessageBytes];
    const size_t n = compose(out, false, 0x0badcafe, "pong", 4);
    TEST_ASSERT_EQUAL_size_t(4, n);
    TEST_ASSERT_EQUAL_MEMORY("pong", out, n);
}

void test_long_body_is_cut_on_a_utf8_boundary() {
    // 70 x "가" (3 bytes each) = 210 bytes. With the 11 byte prefix only 189
    // bytes of body fit, which is 63 whole characters (189 bytes).
    char body[210];
    for (size_t i = 0; i < 70; ++i) std::memcpy(body + 3 * i, "\xEA\xB0\x80", 3);
    char out[kMaxMessageBytes];
    size_t n = compose(out, true, 1, body, sizeof(body));
    TEST_ASSERT_EQUAL_size_t(11 + 189, n);
    // Without the prefix: 200 bytes would split the 67th character; 66 fit.
    n = compose(out, false, 1, body, sizeof(body));
    TEST_ASSERT_EQUAL_size_t(198, n);
    TEST_ASSERT_EQUAL_HEX8(0xEA, static_cast<uint8_t>(out[195]));
}

void test_utf8_prefix() {
    TEST_ASSERT_EQUAL_size_t(3, utf8_prefix("abc", 3));
    TEST_ASSERT_EQUAL_size_t(3, utf8_prefix("\xEA\xB0\x80", 3));
    TEST_ASSERT_EQUAL_size_t(0, utf8_prefix("\xEA\xB0", 2));
    TEST_ASSERT_EQUAL_size_t(1, utf8_prefix("a\xEA", 2));
    TEST_ASSERT_EQUAL_size_t(0, utf8_prefix("", 0));
}

void test_time_body() {
    char out[48];
    size_t n = format_time(out, sizeof(out), true, 1797229812000ULL, 540);
    TEST_ASSERT_EQUAL_STRING("2026-12-14 15:30:12 UTC+09:00", out);
    TEST_ASSERT_EQUAL_size_t(std::strlen(out), n);
    n = format_time(out, sizeof(out), false, 0, 540);
    TEST_ASSERT_EQUAL_STRING("Time unavailable", out);
    TEST_ASSERT_EQUAL_size_t(16, n);
    // A bad stored offset falls back to unavailable rather than lying.
    format_time(out, sizeof(out), true, 1797229812000ULL, 9999);
    TEST_ASSERT_EQUAL_STRING("Time unavailable", out);
}

void test_position_body() {
    char out[64];
    PositionInput p;
    p.has_loc = true;
    p.lat_e7  = 375665000;
    p.lon_e7  = 1269780000;
    p.has_age = true;
    p.age_s   = 125;
    format_position(out, sizeof(out), p);
    TEST_ASSERT_EQUAL_STRING("37.56650, 126.97800 (GPS, 2 min ago)", out);
    p.age_s = 12;
    format_position(out, sizeof(out), p);
    TEST_ASSERT_EQUAL_STRING("37.56650, 126.97800 (GPS, 12 s ago)", out);
    p.age_s = 7300;
    format_position(out, sizeof(out), p);
    TEST_ASSERT_EQUAL_STRING("37.56650, 126.97800 (GPS, 2 h ago)", out);
    p.age_s = 200000;
    format_position(out, sizeof(out), p);
    TEST_ASSERT_EQUAL_STRING("37.56650, 126.97800 (GPS, 2 d ago)", out);
    p.has_age = false;
    format_position(out, sizeof(out), p);
    TEST_ASSERT_EQUAL_STRING("37.56650, 126.97800 (GPS)", out);
    p.fixed  = true;
    p.lat_e7 = -338688000;   // Sydney
    p.lon_e7 = 1512093000;
    format_position(out, sizeof(out), p);
    TEST_ASSERT_EQUAL_STRING("-33.86880, 151.20930 (fixed)", out);
    p.has_loc = false;
    format_position(out, sizeof(out), p);
    TEST_ASSERT_EQUAL_STRING("Position unavailable", out);
}

void test_degrees_rounding_and_extremes() {
    char out[16];
    format_degrees(out, sizeof(out), 375665049);  // rounds down
    TEST_ASSERT_EQUAL_STRING("37.56650", out);
    format_degrees(out, sizeof(out), 375665050);  // rounds up
    TEST_ASSERT_EQUAL_STRING("37.56651", out);
    format_degrees(out, sizeof(out), -1);
    TEST_ASSERT_EQUAL_STRING("0.00000", out);
    format_degrees(out, sizeof(out), -50);
    TEST_ASSERT_EQUAL_STRING("-0.00001", out);
    format_degrees(out, sizeof(out), -1800000000);
    TEST_ASSERT_EQUAL_STRING("-180.00000", out);
    format_degrees(out, sizeof(out), 900000000);
    TEST_ASSERT_EQUAL_STRING("90.00000", out);
}

int main(int /*argc*/, char** /*argv*/) {
    UNITY_BEGIN();
    RUN_TEST(test_channel_reply_mentions_sender);
    RUN_TEST(test_dm_reply_is_the_body);
    RUN_TEST(test_long_body_is_cut_on_a_utf8_boundary);
    RUN_TEST(test_utf8_prefix);
    RUN_TEST(test_time_body);
    RUN_TEST(test_position_body);
    RUN_TEST(test_degrees_rounding_and_extremes);
    return UNITY_END();
}
