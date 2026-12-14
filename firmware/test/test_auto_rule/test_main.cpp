// Native unit tests for mention-command rules: validation and NVS blobs.

#include <unity.h>

#include <cstdint>
#include <cstring>

#include "features/auto_reply/auto_rule.h"

using namespace landlink::features::auto_reply;

namespace {
const uint8_t* u8(const char* s) { return reinterpret_cast<const uint8_t*>(s); }

Rule text_rule(const char* trigger, const char* reply) {
    Rule r;
    TEST_ASSERT_TRUE(set_trigger(r, u8(trigger), std::strlen(trigger)));
    TEST_ASSERT_TRUE(set_reply(r, u8(reply), std::strlen(reply)));
    return r;
}

void put_u32(uint8_t* p, uint32_t v) {
    p[0] = static_cast<uint8_t>(v);
    p[1] = static_cast<uint8_t>(v >> 8);
    p[2] = static_cast<uint8_t>(v >> 16);
    p[3] = static_cast<uint8_t>(v >> 24);
}
} // namespace

void setUp() {}
void tearDown() {}

void test_trigger_is_trimmed_and_collapsed() {
    Rule r;
    TEST_ASSERT_TRUE(set_trigger(r, u8("  where   are you  "), 19));
    TEST_ASSERT_EQUAL_UINT8(13, r.trigger_len);
    TEST_ASSERT_EQUAL_MEMORY("where are you", r.trigger, 13);
}

void test_trigger_keeps_case_and_utf8() {
    Rule r;
    const char* t = "Ping \xEC\x9C\x84\xEC\xB9\x98";  // "Ping 위치"
    TEST_ASSERT_TRUE(set_trigger(r, u8(t), std::strlen(t)));
    TEST_ASSERT_EQUAL_MEMORY(t, r.trigger, std::strlen(t));
}

void test_trigger_rejects_bad_input() {
    Rule r;
    TEST_ASSERT_FALSE(set_trigger(r, u8(""), 0));
    TEST_ASSERT_FALSE(set_trigger(r, u8("   "), 3));
    TEST_ASSERT_FALSE(set_trigger(r, u8("a\nb"), 3));           // control
    TEST_ASSERT_FALSE(set_trigger(r, u8("\xC3"), 1));           // cut UTF-8
    TEST_ASSERT_FALSE(set_trigger(r, u8("hi @!a1b2c3d4"), 13));  // mention token
    TEST_ASSERT_TRUE(set_trigger(r, u8("hi @!a1b2c3d4e"), 14));  // 9 hex: not a token
    const char* long33 = "abcdefghijabcdefghijabcdefghijabc";
    TEST_ASSERT_FALSE(set_trigger(r, u8(long33), 33));
    TEST_ASSERT_TRUE(set_trigger(r, u8(long33), 32));
    // 40 bytes that collapse to 32 fit.
    const char* spaced = "        abcdefghijabcdefghijabcdefghijab";
    TEST_ASSERT_TRUE(set_trigger(r, u8(spaced), std::strlen(spaced)));
    TEST_ASSERT_EQUAL_UINT8(32, r.trigger_len);
}

void test_reply_rules() {
    Rule r;
    TEST_ASSERT_TRUE(set_reply(r, u8("pong"), 4));
    TEST_ASSERT_TRUE(set_reply(r, u8("line one\nline two"), 17));
    TEST_ASSERT_FALSE(set_reply(r, u8(" \n "), 3));
    TEST_ASSERT_FALSE(set_reply(r, u8("tab\there"), 8));
    char buf[kMaxReplyBytes + 1];
    std::memset(buf, 'x', sizeof(buf));
    TEST_ASSERT_TRUE(set_reply(r, u8(buf), kMaxReplyBytes));
    TEST_ASSERT_FALSE(set_reply(r, u8(buf), kMaxReplyBytes + 1));
}

void test_nodes_validation() {
    uint32_t out[kMaxNodes] = {};
    uint8_t count = 0;
    uint8_t bytes[4 * (kMaxNodes + 1)];
    for (size_t i = 0; i < kMaxNodes + 1; ++i) put_u32(bytes + 4 * i, 0x10000000u + static_cast<uint32_t>(i));
    TEST_ASSERT_TRUE(set_nodes(out, count, kMaxNodes, bytes, 4 * kMaxNodes));
    TEST_ASSERT_EQUAL_UINT8(kMaxNodes, count);
    TEST_ASSERT_EQUAL_HEX32(0x10000007u, out[7]);
    TEST_ASSERT_FALSE(set_nodes(out, count, kMaxNodes, bytes, 4 * (kMaxNodes + 1)));
    TEST_ASSERT_FALSE(set_nodes(out, count, kMaxNodes, bytes, 5));
    put_u32(bytes + 4, 0x10000000u);  // duplicate of the first
    TEST_ASSERT_FALSE(set_nodes(out, count, kMaxNodes, bytes, 8));
    put_u32(bytes + 4, 0xFFFFFFFFu);
    TEST_ASSERT_FALSE(set_nodes(out, count, kMaxNodes, bytes, 8));
    put_u32(bytes + 4, 0);
    TEST_ASSERT_FALSE(set_nodes(out, count, kMaxNodes, bytes, 8));
    TEST_ASSERT_TRUE(set_nodes(out, count, kMaxNodes, nullptr, 0));
    TEST_ASSERT_EQUAL_UINT8(0, count);
}

void test_consistency() {
    Rule r = text_rule("ping", "pong");
    TEST_ASSERT_TRUE(is_consistent(r));
    r.action = Action::ReplyTime;
    TEST_ASSERT_FALSE(is_consistent(r));  // reply text only for REPLY_TEXT
    r.reply_len = 0;
    TEST_ASSERT_TRUE(is_consistent(r));
    r.permission = Permission::Selected;
    TEST_ASSERT_FALSE(is_consistent(r));  // SELECTED needs nodes
    r.nodes[0] = 0x12345678;
    r.node_count = 1;
    TEST_ASSERT_TRUE(is_consistent(r));
    r.permission = Permission::MyDevices;
    TEST_ASSERT_FALSE(is_consistent(r));  // nodes only for SELECTED
}

void test_pack_unpack_roundtrip() {
    Rule r = text_rule("where", "On my way");
    r.enabled = false;
    r.permission = Permission::Selected;
    r.nodes[0] = 0xa1b2c3d4;
    r.nodes[1] = 0x01020304;
    r.node_count = 2;
    uint8_t blob[kMaxBlobLen];
    const size_t n = pack(r, blob, sizeof(blob));
    TEST_ASSERT_EQUAL_size_t(4 + 1 + 5 + 1 + 9 + 1 + 8, n);
    Rule back;
    TEST_ASSERT_TRUE(unpack(blob, n, back));
    TEST_ASSERT_FALSE(back.enabled);
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(Action::ReplyText), static_cast<uint8_t>(back.action));
    TEST_ASSERT_EQUAL_UINT8(static_cast<uint8_t>(Permission::Selected), static_cast<uint8_t>(back.permission));
    TEST_ASSERT_EQUAL_MEMORY("where", back.trigger, 5);
    TEST_ASSERT_EQUAL_MEMORY("On my way", back.reply, 9);
    TEST_ASSERT_EQUAL_UINT8(2, back.node_count);
    TEST_ASSERT_EQUAL_HEX32(0xa1b2c3d4, back.nodes[0]);
    TEST_ASSERT_EQUAL_HEX32(0x01020304, back.nodes[1]);
}

void test_max_rule_fits_blob() {
    Rule r;
    char trig[kMaxTriggerBytes];
    std::memset(trig, 't', sizeof(trig));
    char reply[kMaxReplyBytes];
    std::memset(reply, 'r', sizeof(reply));
    TEST_ASSERT_TRUE(set_trigger(r, u8(trig), sizeof(trig)));
    TEST_ASSERT_TRUE(set_reply(r, u8(reply), sizeof(reply)));
    r.permission = Permission::Selected;
    for (size_t i = 0; i < kMaxNodes; ++i) r.nodes[i] = 0x100 + static_cast<uint32_t>(i);
    r.node_count = kMaxNodes;
    uint8_t blob[kMaxBlobLen];
    TEST_ASSERT_EQUAL_size_t(kMaxBlobLen, pack(r, blob, sizeof(blob)));
    Rule back;
    TEST_ASSERT_TRUE(unpack(blob, kMaxBlobLen, back));
    TEST_ASSERT_EQUAL_size_t(0, pack(r, blob, kMaxBlobLen - 1));  // too small a buffer
}

void test_unpack_rejects_corruption() {
    Rule r = text_rule("ping", "pong");
    uint8_t blob[kMaxBlobLen];
    const size_t n = pack(r, blob, sizeof(blob));
    Rule out = text_rule("keep", "me");
    uint8_t bad[kMaxBlobLen];

    std::memcpy(bad, blob, n);
    bad[0] = 2;  // version
    TEST_ASSERT_FALSE(unpack(bad, n, out));
    std::memcpy(bad, blob, n);
    bad[2] = 3;  // action
    TEST_ASSERT_FALSE(unpack(bad, n, out));
    std::memcpy(bad, blob, n);
    bad[3] = 9;  // permission
    TEST_ASSERT_FALSE(unpack(bad, n, out));
    std::memcpy(bad, blob, n);
    bad[4] = 40;  // trigger length past the end
    TEST_ASSERT_FALSE(unpack(bad, n, out));
    TEST_ASSERT_FALSE(unpack(blob, n - 1, out));  // truncated
    TEST_ASSERT_FALSE(unpack(blob, 3, out));
    // A non-normalised trigger is corrupt.
    std::memcpy(bad, blob, n);
    bad[5] = ' ';
    TEST_ASSERT_FALSE(unpack(bad, n, out));
    // Untouched on failure.
    TEST_ASSERT_EQUAL_MEMORY("keep", out.trigger, 4);
}

void test_trusted_blob() {
    const uint32_t ids[] = {0xa1b2c3d4, 0x00000001};
    uint8_t blob[kMaxTrustedBlobLen];
    const size_t n = pack_trusted(ids, 2, blob, sizeof(blob));
    TEST_ASSERT_EQUAL_size_t(10, n);
    uint32_t out[kMaxTrusted] = {};
    uint8_t count = 0;
    TEST_ASSERT_TRUE(unpack_trusted(blob, n, out, count));
    TEST_ASSERT_EQUAL_UINT8(2, count);
    TEST_ASSERT_EQUAL_HEX32(0xa1b2c3d4, out[0]);
    TEST_ASSERT_EQUAL_HEX32(0x00000001, out[1]);
    // Empty list round trip.
    TEST_ASSERT_EQUAL_size_t(2, pack_trusted(ids, 0, blob, sizeof(blob)));
    TEST_ASSERT_TRUE(unpack_trusted(blob, 2, out, count));
    TEST_ASSERT_EQUAL_UINT8(0, count);
    TEST_ASSERT_EQUAL_size_t(0, pack_trusted(ids, kMaxTrusted + 1, blob, sizeof(blob)));
    blob[1] = 3;  // count does not match the length
    TEST_ASSERT_FALSE(unpack_trusted(blob, 2, out, count));
}

int main(int /*argc*/, char** /*argv*/) {
    UNITY_BEGIN();
    RUN_TEST(test_trigger_is_trimmed_and_collapsed);
    RUN_TEST(test_trigger_keeps_case_and_utf8);
    RUN_TEST(test_trigger_rejects_bad_input);
    RUN_TEST(test_reply_rules);
    RUN_TEST(test_nodes_validation);
    RUN_TEST(test_consistency);
    RUN_TEST(test_pack_unpack_roundtrip);
    RUN_TEST(test_max_rule_fits_blob);
    RUN_TEST(test_unpack_rejects_corruption);
    RUN_TEST(test_trusted_blob);
    return UNITY_END();
}
