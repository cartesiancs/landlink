// Native unit tests for the GPS power schedule (hal/gps/gps_schedule.h).

#include <unity.h>

#include <cstdint>

#include "hal/gps/gps_schedule.h"

namespace gs = landlink::hal::gps::schedule;

namespace {

// Switched on at t=1000, still searching.
gs::Inputs searching(uint32_t now_ms, bool ever_fixed) {
    gs::Inputs in{};
    in.on               = true;
    in.now_ms           = now_ms;
    in.phase_start_ms   = 1000;
    in.fixed_this_phase = false;
    in.fix_ms           = 0;
    in.ever_fixed       = ever_fixed;
    in.misses           = 0;
    return in;
}

// Switched off at t=1000.
gs::Inputs sleeping(uint32_t now_ms, uint8_t misses) {
    gs::Inputs in{};
    in.on             = false;
    in.now_ms         = now_ms;
    in.phase_start_ms = 1000;
    in.ever_fixed     = true;
    in.misses         = misses;
    return in;
}

} // namespace

void setUp() {}
void tearDown() {}

void test_tracks_until_fix_settles() {
    gs::Inputs in = searching(5000, true);
    in.fixed_this_phase = true;
    in.fix_ms           = 4000;
    TEST_ASSERT_EQUAL(gs::Action::None, gs::decide(in));
    in.now_ms = 4000 + gs::kSettleMs - 1;
    TEST_ASSERT_EQUAL(gs::Action::None, gs::decide(in));
    in.now_ms = 4000 + gs::kSettleMs;
    TEST_ASSERT_EQUAL(gs::Action::PowerOff, gs::decide(in));
}

void test_first_fix_gets_cold_start_time() {
    // Never fixed since boot: allow a cold start.
    TEST_ASSERT_EQUAL(gs::Action::None,
                      gs::decide(searching(1000 + gs::kFixTimeoutMs, false)));
    TEST_ASSERT_EQUAL(gs::Action::None,
                      gs::decide(searching(1000 + gs::kFirstFixTimeoutMs - 1, false)));
    TEST_ASSERT_EQUAL(gs::Action::PowerOff,
                      gs::decide(searching(1000 + gs::kFirstFixTimeoutMs, false)));
}

void test_retry_after_failed_first_attempt_is_short() {
    // Indoors since boot: the first attempt timed out, so the next one gets
    // the short timeout even though there was never a fix.
    gs::Inputs in = searching(1000 + gs::kFixTimeoutMs - 1, false);
    in.misses = 1;
    TEST_ASSERT_EQUAL(gs::Action::None, gs::decide(in));
    in.now_ms = 1000 + gs::kFixTimeoutMs;
    TEST_ASSERT_EQUAL(gs::Action::PowerOff, gs::decide(in));
}

void test_later_attempts_give_up_sooner() {
    TEST_ASSERT_EQUAL(gs::Action::None,
                      gs::decide(searching(1000 + gs::kFixTimeoutMs - 1, true)));
    TEST_ASSERT_EQUAL(gs::Action::PowerOff,
                      gs::decide(searching(1000 + gs::kFixTimeoutMs, true)));
}

void test_wakes_after_off_period() {
    TEST_ASSERT_EQUAL(gs::Action::None,
                      gs::decide(sleeping(1000 + gs::kOffMs - 1, 0)));
    TEST_ASSERT_EQUAL(gs::Action::PowerOn,
                      gs::decide(sleeping(1000 + gs::kOffMs, 0)));
}

void test_backs_off_after_misses() {
    const uint8_t n = gs::kMissesBeforeBackoff;
    TEST_ASSERT_EQUAL(gs::Action::PowerOn,
                      gs::decide(sleeping(1000 + gs::kOffMs, n - 1)));
    TEST_ASSERT_EQUAL(gs::Action::None,
                      gs::decide(sleeping(1000 + gs::kOffMs, n)));
    TEST_ASSERT_EQUAL(gs::Action::PowerOn,
                      gs::decide(sleeping(1000 + gs::kOffLongMs, n)));
}

void test_fix_fresh_enough_for_beacons() {
    // A Position beacon goes out every 15 min; a refresh cycle (off time
    // plus a worst-case attempt) must stay well inside that.
    TEST_ASSERT_TRUE(gs::kOffMs + gs::kFixTimeoutMs < 15UL * 60UL * 1000UL);
}

void test_millis_wrap() {
    gs::Inputs in = sleeping(500, 0);
    in.phase_start_ms = 0xFFFFFFFFu - gs::kOffMs + 100u;
    TEST_ASSERT_EQUAL(gs::Action::PowerOn, gs::decide(in));
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_tracks_until_fix_settles);
    RUN_TEST(test_first_fix_gets_cold_start_time);
    RUN_TEST(test_retry_after_failed_first_attempt_is_short);
    RUN_TEST(test_later_attempts_give_up_sooner);
    RUN_TEST(test_wakes_after_off_period);
    RUN_TEST(test_backs_off_after_misses);
    RUN_TEST(test_fix_fresh_enough_for_beacons);
    RUN_TEST(test_millis_wrap);
    return UNITY_END();
}
