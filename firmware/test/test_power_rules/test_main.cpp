// Native unit tests for the CPU clock rule (app/services/power_rules.h).

#include <unity.h>

#include "app/services/power_rules.h"

namespace pw = landlink::app::services::power;

void setUp() {}
void tearDown() {}

void test_slow_when_idle() {
    TEST_ASSERT_FALSE(pw::want_fast_cpu(pw::ClockInputs{}));
}

void test_fast_while_wifi_radio_runs() {
    pw::ClockInputs in;
    in.wifi_radio_on = true;
    TEST_ASSERT_TRUE(pw::want_fast_cpu(in));
}

void test_fast_during_ota() {
    pw::ClockInputs in;
    in.ota_active = true;
    TEST_ASSERT_TRUE(pw::want_fast_cpu(in));
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_slow_when_idle);
    RUN_TEST(test_fast_while_wifi_radio_runs);
    RUN_TEST(test_fast_during_ota);
    return UNITY_END();
}
