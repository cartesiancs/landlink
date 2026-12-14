// Native unit tests for the mention-command flood guards.

#include <unity.h>

#include <cstdint>

#include "features/auto_reply/reply_guard.h"

using namespace landlink::features::auto_reply;

void setUp() {}
void tearDown() {}

void test_replies_reactions_and_mqtt_never_trigger() {
    TEST_ASSERT_TRUE(may_trigger(false, false, false));
    TEST_ASSERT_FALSE(may_trigger(true, false, false));
    TEST_ASSERT_FALSE(may_trigger(false, true, false));
    TEST_ASSERT_FALSE(may_trigger(false, false, true));
}

void test_cooldown_per_rule_and_sender() {
    CooldownTable<4> t;
    TEST_ASSERT_TRUE(t.allow(0, 0xAAAA, 1000, kCooldownMs));
    TEST_ASSERT_FALSE(t.allow(0, 0xAAAA, 1000 + kCooldownMs - 1, kCooldownMs));
    // Another sender or another rule is independent.
    TEST_ASSERT_TRUE(t.allow(0, 0xBBBB, 2000, kCooldownMs));
    TEST_ASSERT_TRUE(t.allow(1, 0xAAAA, 2000, kCooldownMs));
    TEST_ASSERT_TRUE(t.allow(0, 0xAAAA, 1000 + kCooldownMs, kCooldownMs));
    // The refusal did not restart the cooldown, the allowed one did.
    TEST_ASSERT_FALSE(t.allow(0, 0xAAAA, 1000 + 2 * kCooldownMs - 1, kCooldownMs));
    TEST_ASSERT_TRUE(t.allow(0, 0xAAAA, 1000 + 2 * kCooldownMs, kCooldownMs));
}

void test_cooldown_survives_millis_wrap() {
    CooldownTable<2> t;
    const uint32_t start = 0xFFFFFFFFu - 5000;
    TEST_ASSERT_TRUE(t.allow(0, 1, start, kCooldownMs));
    TEST_ASSERT_FALSE(t.allow(0, 1, start + 10000, kCooldownMs));  // wrapped
    TEST_ASSERT_TRUE(t.allow(0, 1, start + kCooldownMs, kCooldownMs));
}

void test_full_table_evicts_the_oldest() {
    CooldownTable<2> t;
    TEST_ASSERT_TRUE(t.allow(0, 1, 1000, kCooldownMs));
    TEST_ASSERT_TRUE(t.allow(0, 2, 2000, kCooldownMs));
    TEST_ASSERT_TRUE(t.allow(0, 3, 3000, kCooldownMs));  // evicts sender 1
    TEST_ASSERT_FALSE(t.allow(0, 2, 4000, kCooldownMs));  // still remembered
    TEST_ASSERT_FALSE(t.allow(0, 3, 4000, kCooldownMs));
    TEST_ASSERT_TRUE(t.allow(0, 1, 4000, kCooldownMs));   // forgotten, allowed
}

void test_sliding_limit_never_exceeds_n_in_any_window() {
    SlidingLimiter<6> l;
    // Three early answers, then a burst near the end of their minute.
    TEST_ASSERT_TRUE(l.allow(0, kBudgetWindowMs));
    TEST_ASSERT_TRUE(l.allow(1000, kBudgetWindowMs));
    TEST_ASSERT_TRUE(l.allow(2000, kBudgetWindowMs));
    TEST_ASSERT_TRUE(l.allow(55000, kBudgetWindowMs));
    TEST_ASSERT_TRUE(l.allow(56000, kBudgetWindowMs));
    TEST_ASSERT_TRUE(l.allow(57000, kBudgetWindowMs));
    TEST_ASSERT_FALSE(l.allow(58000, kBudgetWindowMs));   // 6 within 60 s
    TEST_ASSERT_FALSE(l.allow(59999, kBudgetWindowMs));
    TEST_ASSERT_TRUE(l.allow(60000, kBudgetWindowMs));    // the one at 0 left
    TEST_ASSERT_FALSE(l.allow(60500, kBudgetWindowMs));   // 1000 is still in
    TEST_ASSERT_TRUE(l.allow(61000, kBudgetWindowMs));
    // A fixed window would have allowed a full 6 more here.
    TEST_ASSERT_FALSE(l.allow(61500, kBudgetWindowMs));
}

void test_sliding_limit_wraps() {
    SlidingLimiter<2> l;
    const uint32_t start = 0xFFFFFFFFu - 1000;
    TEST_ASSERT_TRUE(l.allow(start, kBudgetWindowMs));
    TEST_ASSERT_TRUE(l.allow(start + 500, kBudgetWindowMs));
    TEST_ASSERT_FALSE(l.allow(start + 30000, kBudgetWindowMs));  // wrapped
    TEST_ASSERT_TRUE(l.allow(start + 60000, kBudgetWindowMs));
}

void test_forget_slot() {
    CooldownTable<4> t;
    TEST_ASSERT_TRUE(t.allow(2, 1, 1000, kCooldownMs));
    TEST_ASSERT_TRUE(t.allow(3, 1, 1000, kCooldownMs));
    t.forget_slot(2);
    TEST_ASSERT_TRUE(t.allow(2, 1, 1001, kCooldownMs));
    TEST_ASSERT_FALSE(t.allow(3, 1, 1001, kCooldownMs));
}

int main(int /*argc*/, char** /*argv*/) {
    UNITY_BEGIN();
    RUN_TEST(test_replies_reactions_and_mqtt_never_trigger);
    RUN_TEST(test_cooldown_per_rule_and_sender);
    RUN_TEST(test_cooldown_survives_millis_wrap);
    RUN_TEST(test_full_table_evicts_the_oldest);
    RUN_TEST(test_sliding_limit_never_exceeds_n_in_any_window);
    RUN_TEST(test_sliding_limit_wraps);
    RUN_TEST(test_forget_slot);
    return UNITY_END();
}
