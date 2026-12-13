// Native unit tests for the peer key replacement rule
// (features/pki_keystore/key_policy.h).

#include <unity.h>

#include "features/pki_keystore/key_policy.h"

using namespace landlink::features::pki_keystore::policy;

void setUp() {}
void tearDown() {}

void test_any_source_fills_an_empty_slot() {
    TEST_ASSERT_TRUE(decide(false, false, false, KeySource::Broadcast) == Decision::Insert);
    TEST_ASSERT_TRUE(decide(false, false, false, KeySource::Proven) == Decision::Insert);
    TEST_ASSERT_TRUE(decide(false, false, false, KeySource::Host) == Decision::Insert);
}

void test_same_key_only_refreshes() {
    TEST_ASSERT_TRUE(decide(true, true, false, KeySource::Broadcast) == Decision::Refresh);
    TEST_ASSERT_TRUE(decide(true, true, true, KeySource::Broadcast) == Decision::Refresh);
}

void test_broadcast_never_replaces_a_cached_key() {
    // A forged NodeInfo {src = victim, public_key = attacker} must not swap
    // the victim's key.
    TEST_ASSERT_TRUE(decide(true, false, false, KeySource::Broadcast) == Decision::Keep);
}

void test_proven_and_host_keys_replace() {
    TEST_ASSERT_TRUE(decide(true, false, false, KeySource::Proven) == Decision::Replace);
    TEST_ASSERT_TRUE(decide(true, false, false, KeySource::Host) == Decision::Replace);
}

void test_pinned_key_is_never_replaced() {
    TEST_ASSERT_TRUE(decide(true, false, true, KeySource::Broadcast) == Decision::Keep);
    TEST_ASSERT_TRUE(decide(true, false, true, KeySource::Proven) == Decision::Keep);
    TEST_ASSERT_TRUE(decide(true, false, true, KeySource::Host) == Decision::Keep);
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_any_source_fills_an_empty_slot);
    RUN_TEST(test_same_key_only_refreshes);
    RUN_TEST(test_broadcast_never_replaces_a_cached_key);
    RUN_TEST(test_proven_and_host_keys_replace);
    RUN_TEST(test_pinned_key_is_never_replaced);
    return UNITY_END();
}
