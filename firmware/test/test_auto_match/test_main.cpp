// Native unit tests for mention-command matching: mention tokens, command
// normalisation, addressing and permissions. The normalisation vectors are
// shared with the app (src/features/manage-automations/lib/rule-draft.test.ts).

#include <unity.h>

#include <cstdint>
#include <cstring>

#include "features/auto_reply/command_match.h"

using namespace landlink::features::auto_reply;

namespace {
const uint8_t* u8(const char* s) { return reinterpret_cast<const uint8_t*>(s); }

constexpr uint32_t kSelf  = 0xa1b2c3d4;
constexpr uint32_t kOther = 0x0badcafe;

// The normalised command of `text`, or "<too long>".
const char* norm(const char* text) {
    static char buf[kNormCap + 1];
    size_t n = 0;
    if (!normalize(u8(text), std::strlen(text), buf, n)) return "<too long>";
    buf[n] = '\0';
    return buf;
}
} // namespace

void setUp() {}
void tearDown() {}

void test_token_detection() {
    uint32_t node = 0;
    TEST_ASSERT_TRUE(token_at(u8("@!a1b2c3d4"), 10, 0, node));
    TEST_ASSERT_EQUAL_HEX32(0xa1b2c3d4, node);
    TEST_ASSERT_TRUE(token_at(u8("@!A1B2C3D4 hi"), 13, 0, node));  // case-insensitive
    TEST_ASSERT_EQUAL_HEX32(0xa1b2c3d4, node);
    TEST_ASSERT_FALSE(token_at(u8("@!a1b2c3d4e"), 11, 0, node));   // 9th hex digit
    TEST_ASSERT_TRUE(token_at(u8("@!a1b2c3d4g"), 11, 0, node));    // g ends it
    TEST_ASSERT_FALSE(token_at(u8("@!a1b2c3d"), 9, 0, node));      // too short
    TEST_ASSERT_FALSE(token_at(u8("@a1b2c3d4x"), 10, 0, node));    // no '!'
    TEST_ASSERT_FALSE(token_at(u8("@!a1b2c3dz"), 10, 0, node));
}

void test_mentions_node_anywhere() {
    TEST_ASSERT_TRUE(mentions_node(u8("@!a1b2c3d4 ping"), 15, kSelf));
    TEST_ASSERT_TRUE(mentions_node(u8("hey@!A1B2C3D4"), 13, kSelf));
    TEST_ASSERT_TRUE(mentions_node(u8("@!0badcafe @!a1b2c3d4 ping"), 26, kSelf));
    TEST_ASSERT_FALSE(mentions_node(u8("@!0badcafe ping"), 15, kSelf));
    TEST_ASSERT_FALSE(mentions_node(u8("@!a1b2c3d4f ping"), 16, kSelf));
    TEST_ASSERT_FALSE(mentions_node(u8("ping"), 4, kSelf));
}

void test_normalize_vectors() {
    TEST_ASSERT_EQUAL_STRING("ping", norm("@!a1b2c3d4 ping"));
    TEST_ASSERT_EQUAL_STRING("ping", norm("  @!A1B2C3D4   PING  "));
    TEST_ASSERT_EQUAL_STRING("ping", norm("ping @!a1b2c3d4"));
    TEST_ASSERT_EQUAL_STRING("ping", norm("@!a1b2c3d4 @!0badcafe ping"));
    TEST_ASSERT_EQUAL_STRING("where are you", norm("@!a1b2c3d4 Where\tare\n you"));
    TEST_ASSERT_EQUAL_STRING("ping pong", norm("ping@!a1b2c3d4pong"));
    TEST_ASSERT_EQUAL_STRING("@!a1b2c3d4e ping", norm("@!a1b2c3d4e ping"));
    TEST_ASSERT_EQUAL_STRING("", norm("@!a1b2c3d4"));
    TEST_ASSERT_EQUAL_STRING("", norm("   "));
    // Non-ASCII bytes pass through unchanged (no Unicode case folding).
    TEST_ASSERT_EQUAL_STRING("\xEC\x9C\x84\xEC\xB9\x98", norm("@!a1b2c3d4 \xEC\x9C\x84\xEC\xB9\x98"));
    TEST_ASSERT_EQUAL_STRING("\xC3\x89t\xC3\xa9", norm("\xC3\x89T\xC3\xa9"));
}

void test_normalize_length_limit() {
    // Exactly 32 after normalising fits; 33 does not.
    TEST_ASSERT_EQUAL_STRING("abcdefghijabcdefghijabcdefghijab",
                             norm("@!a1b2c3d4   ABCDEFGHIJabcdefghijabcdefghijab   "));
    TEST_ASSERT_EQUAL_STRING("<too long>", norm("abcdefghijabcdefghijabcdefghijabc"));
    TEST_ASSERT_EQUAL_STRING("<too long>", norm("abcdefghijabcdefghijabcdefghijab c"));
}

void test_trigger_normalisation_and_compare() {
    Rule r;
    TEST_ASSERT_TRUE(set_trigger(r, u8("Where  are you"), 14));
    NormTrigger t;
    TEST_ASSERT_TRUE(normalize_trigger(r, t));
    TEST_ASSERT_EQUAL_UINT8(13, t.len);
    const char* cmd = "where are you";
    TEST_ASSERT_TRUE(same_trigger(t, cmd, 13));
    TEST_ASSERT_FALSE(same_trigger(t, "where are yo", 12));
    TEST_ASSERT_FALSE(same_trigger(t, "where are you?", 14));
}

void test_addressing() {
    Inbound in;
    in.self_id = kSelf;
    in.src = kOther;
    in.dst = kSelf;
    TEST_ASSERT_EQUAL(Addressed::Direct, addressed(in, u8("ping"), 4));
    in.dst = kBroadcast;
    TEST_ASSERT_EQUAL(Addressed::No, addressed(in, u8("ping"), 4));
    TEST_ASSERT_EQUAL(Addressed::Channel, addressed(in, u8("@!a1b2c3d4 ping"), 15));
    TEST_ASSERT_EQUAL(Addressed::No, addressed(in, u8("@!0badcafe ping"), 15));
    in.dst = 0x12345678;  // unicast to someone else
    TEST_ASSERT_EQUAL(Addressed::No, addressed(in, u8("@!a1b2c3d4 ping"), 15));
    in.dst = kSelf;
    in.src = kSelf;  // our own frame
    TEST_ASSERT_EQUAL(Addressed::No, addressed(in, u8("ping"), 4));
}

void test_permissions() {
    const uint32_t trusted[] = {0x11111111, kOther};
    const uint32_t nodes[] = {kOther};
    Inbound in;
    in.self_id = kSelf;
    in.src = kOther;

    // Everyone: channel and DM, proven or not.
    TEST_ASSERT_TRUE(permitted(Permission::Everyone, Addressed::Channel, in, trusted, 2, nullptr, 0));
    TEST_ASSERT_TRUE(permitted(Permission::Everyone, Addressed::Direct, in, trusted, 2, nullptr, 0));
    TEST_ASSERT_FALSE(permitted(Permission::Everyone, Addressed::No, in, trusted, 2, nullptr, 0));

    // Restricted: only a PKI-proven DM from a listed node.
    TEST_ASSERT_FALSE(permitted(Permission::MyDevices, Addressed::Direct, in, trusted, 2, nullptr, 0));
    in.pki_proven = true;
    TEST_ASSERT_TRUE(permitted(Permission::MyDevices, Addressed::Direct, in, trusted, 2, nullptr, 0));
    TEST_ASSERT_FALSE(permitted(Permission::MyDevices, Addressed::Channel, in, trusted, 2, nullptr, 0));
    TEST_ASSERT_FALSE(permitted(Permission::MyDevices, Addressed::Direct, in, trusted, 1, nullptr, 0));
    TEST_ASSERT_TRUE(permitted(Permission::Selected, Addressed::Direct, in, trusted, 0, nodes, 1));
    TEST_ASSERT_FALSE(permitted(Permission::Selected, Addressed::Channel, in, trusted, 0, nodes, 1));
    in.src = 0x22222222;
    TEST_ASSERT_FALSE(permitted(Permission::Selected, Addressed::Direct, in, trusted, 2, nodes, 1));
}

int main(int /*argc*/, char** /*argv*/) {
    UNITY_BEGIN();
    RUN_TEST(test_token_detection);
    RUN_TEST(test_mentions_node_anywhere);
    RUN_TEST(test_normalize_vectors);
    RUN_TEST(test_normalize_length_limit);
    RUN_TEST(test_trigger_normalisation_and_compare);
    RUN_TEST(test_addressing);
    RUN_TEST(test_permissions);
    return UNITY_END();
}
