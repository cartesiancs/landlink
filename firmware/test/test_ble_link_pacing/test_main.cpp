// Native unit tests for BLE link pacing (transport/ble/link_pacing.h): when
// the device asks the phone for a relaxed or a fast connection, and that both
// parameter sets stay inside Apple's accessory guidelines.

#include <unity.h>

#include <cstdint>

#include "transport/ble/link_pacing.h"

namespace lp = landlink::transport::ble::link_pacing;

namespace {

// Connected at t=1000, settled, no transfer traffic ever.
lp::Inputs idle_link(uint32_t now_ms) {
    lp::Inputs in{};
    in.connected    = true;
    in.now_ms       = now_ms;
    in.connected_ms = 1000;
    in.heavy_seen   = false;
    in.heavy_ms     = 0;
    in.in_ota       = false;
    in.mode         = lp::Mode::Central;
    return in;
}

// Apple Accessory Design Guidelines, connection parameters.
void check_apple_limits(const lp::Params& p) {
    const uint32_t min_ms_x100 = p.itvl_min * 125u;  // 1.25 ms units -> ms*100
    const uint32_t max_ms_x100 = p.itvl_max * 125u;
    const uint32_t timeout_ms  = p.timeout * 10u;
    TEST_ASSERT_TRUE(min_ms_x100 >= 1500u);
    TEST_ASSERT_TRUE(max_ms_x100 >= min_ms_x100 + 1500u);
    const uint32_t effective_ms_x100 = max_ms_x100 * (p.latency + 1u);
    TEST_ASSERT_TRUE(effective_ms_x100 <= 200000u);
    TEST_ASSERT_TRUE(timeout_ms >= 2000u && timeout_ms <= 6000u);
    TEST_ASSERT_TRUE(timeout_ms * 100u > effective_ms_x100 * 3u);
    TEST_ASSERT_TRUE(p.latency <= 30u);
}

} // namespace

void setUp() {}
void tearDown() {}

void test_nothing_when_disconnected() {
    lp::Inputs in = idle_link(60000);
    in.connected = false;
    TEST_ASSERT_EQUAL(lp::Action::None, lp::decide(in));
}

void test_waits_for_settle_after_connect() {
    // Discovery and the app's attach burst run on the phone's own link.
    TEST_ASSERT_EQUAL(lp::Action::None,
                      lp::decide(idle_link(1000 + lp::kSettleMs - 1)));
    TEST_ASSERT_EQUAL(lp::Action::RequestRelaxed,
                      lp::decide(idle_link(1000 + lp::kSettleMs)));
}

void test_relaxed_asked_once() {
    lp::Inputs in = idle_link(60000);
    in.mode = lp::Mode::Relaxed;
    TEST_ASSERT_EQUAL(lp::Action::None, lp::decide(in));
}

void test_transfer_on_relaxed_link_asks_fast() {
    lp::Inputs in = idle_link(60000);
    in.mode       = lp::Mode::Relaxed;
    in.heavy_seen = true;
    in.heavy_ms   = 59900;
    TEST_ASSERT_EQUAL(lp::Action::RequestFast, lp::decide(in));
}

void test_transfer_on_phone_link_leaves_it() {
    // Right after connect the phone's own link is fast already.
    lp::Inputs in = idle_link(3000);
    in.heavy_seen = true;
    in.heavy_ms   = 2900;
    TEST_ASSERT_EQUAL(lp::Action::None, lp::decide(in));
    // Still none once settled while the transfer runs.
    in.now_ms   = 60000;
    in.heavy_ms = 59900;
    TEST_ASSERT_EQUAL(lp::Action::None, lp::decide(in));
}

void test_ota_counts_as_transfer() {
    lp::Inputs in = idle_link(60000);
    in.mode   = lp::Mode::Relaxed;
    in.in_ota = true;
    TEST_ASSERT_EQUAL(lp::Action::RequestFast, lp::decide(in));
}

void test_relaxes_again_after_quiet() {
    lp::Inputs in = idle_link(60000);
    in.mode       = lp::Mode::Fast;
    in.heavy_seen = true;
    in.heavy_ms   = 60000 - lp::kQuietMs + 1;
    TEST_ASSERT_EQUAL(lp::Action::None, lp::decide(in));
    in.heavy_ms = 60000 - lp::kQuietMs;
    TEST_ASSERT_EQUAL(lp::Action::RequestRelaxed, lp::decide(in));
}

void test_millis_wrap() {
    // Connected just before the 49.7 day wrap, now just after it.
    lp::Inputs in = idle_link(5000);
    in.connected_ms = 0xFFFFFFFFu - 10000u;
    TEST_ASSERT_EQUAL(lp::Action::RequestRelaxed, lp::decide(in));
    in.connected_ms = 0xFFFFFFFFu - 1000u;
    TEST_ASSERT_EQUAL(lp::Action::None, lp::decide(in));
}

void test_params_within_apple_limits() {
    check_apple_limits(lp::kRelaxed);
    check_apple_limits(lp::kFast);
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_nothing_when_disconnected);
    RUN_TEST(test_waits_for_settle_after_connect);
    RUN_TEST(test_relaxed_asked_once);
    RUN_TEST(test_transfer_on_relaxed_link_asks_fast);
    RUN_TEST(test_transfer_on_phone_link_leaves_it);
    RUN_TEST(test_ota_counts_as_transfer);
    RUN_TEST(test_relaxes_again_after_quiet);
    RUN_TEST(test_millis_wrap);
    RUN_TEST(test_params_within_apple_limits);
    return UNITY_END();
}
