// Native unit tests for the packet dedup cache (mesh/router/dedup.*). The
// Meshtastic router checks it before decrypting anything, and the Wi-Fi mesh
// uses one too, so a wrong answer either drops new packets or decrypts and
// relays repeats.

#include <unity.h>

#include "../../src/mesh/router/dedup.cpp"

using landlink::mesh::DedupCache;

namespace {
DedupCache s_cache;
}

void setUp() { s_cache.clear(); }
void tearDown() {}

void test_first_sighting_is_new_then_duplicate() {
    TEST_ASSERT_FALSE(s_cache.seen_or_insert(0x11, 1));
    TEST_ASSERT_TRUE(s_cache.seen_or_insert(0x11, 1));
    TEST_ASSERT_TRUE(s_cache.seen_or_insert(0x11, 1));
}

void test_source_and_id_are_both_part_of_the_key() {
    TEST_ASSERT_FALSE(s_cache.seen_or_insert(0x11, 1));
    TEST_ASSERT_FALSE(s_cache.seen_or_insert(0x22, 1));
    TEST_ASSERT_FALSE(s_cache.seen_or_insert(0x11, 2));
    TEST_ASSERT_TRUE(s_cache.seen_or_insert(0x22, 1));
}

void test_oldest_entry_is_evicted_at_capacity() {
    for (uint32_t i = 0; i < DedupCache::kCapacity; ++i) {
        TEST_ASSERT_FALSE(s_cache.seen_or_insert(0x33, i));
    }
    // Full: one more evicts the least recently used, id 0.
    TEST_ASSERT_FALSE(s_cache.seen_or_insert(0x33, 1000));
    TEST_ASSERT_FALSE(s_cache.seen_or_insert(0x33, 0));
    // id 0 just re-entered and evicted id 1; id 2 is still remembered.
    TEST_ASSERT_TRUE(s_cache.seen_or_insert(0x33, 2));
}

void test_a_hit_refreshes_recency() {
    for (uint32_t i = 0; i < DedupCache::kCapacity; ++i) {
        TEST_ASSERT_FALSE(s_cache.seen_or_insert(0x44, i));
    }
    // Touch the oldest so the next eviction takes id 1 instead.
    TEST_ASSERT_TRUE(s_cache.seen_or_insert(0x44, 0));
    TEST_ASSERT_FALSE(s_cache.seen_or_insert(0x44, 5000));
    TEST_ASSERT_TRUE(s_cache.seen_or_insert(0x44, 0));
    TEST_ASSERT_FALSE(s_cache.seen_or_insert(0x44, 1));
}

void test_clear_forgets_everything() {
    TEST_ASSERT_FALSE(s_cache.seen_or_insert(0x55, 7));
    s_cache.clear();
    TEST_ASSERT_FALSE(s_cache.seen_or_insert(0x55, 7));
}

void test_many_rounds_keep_the_list_consistent() {
    // Churn well past capacity; every fresh id must read as new once and as
    // a duplicate right after.
    for (uint32_t i = 0; i < DedupCache::kCapacity * 4; ++i) {
        TEST_ASSERT_FALSE(s_cache.seen_or_insert(0x66, 100000 + i));
        TEST_ASSERT_TRUE(s_cache.seen_or_insert(0x66, 100000 + i));
    }
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_first_sighting_is_new_then_duplicate);
    RUN_TEST(test_source_and_id_are_both_part_of_the_key);
    RUN_TEST(test_oldest_entry_is_evicted_at_capacity);
    RUN_TEST(test_a_hit_refreshes_recency);
    RUN_TEST(test_clear_forgets_everything);
    RUN_TEST(test_many_rounds_keep_the_list_consistent);
    return UNITY_END();
}
