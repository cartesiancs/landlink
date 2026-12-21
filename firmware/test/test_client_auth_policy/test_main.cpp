// Native unit tests for the client authentication rules
// (features/client_auth/auth_policy.h): HOTP truncation against RFC 4226
// Appendix D, TOTP counters against RFC 6238 Appendix B, the acceptance
// window and floor, the lockout schedule, and the exact bytes every client
// signs. The golden message hex is shared with the app's test
// (src/entities/landlink-device/api/auth-message.test.ts).

#include <unity.h>

#include <cstring>

#include "features/client_auth/auth_policy.h"

namespace policy = landlink::features::client_auth::policy;

void setUp() {}
void tearDown() {}

namespace {

void hex_to_bytes(const char* hex, uint8_t* out, size_t n) {
    auto nib = [](char c) -> uint8_t {
        if (c >= '0' && c <= '9') return static_cast<uint8_t>(c - '0');
        return static_cast<uint8_t>(c - 'a' + 10);
    };
    for (size_t i = 0; i < n; ++i) {
        out[i] = static_cast<uint8_t>((nib(hex[2 * i]) << 4) | nib(hex[2 * i + 1]));
    }
}

// RFC 4226 Appendix D: HMAC-SHA1("12345678901234567890", count) and the
// 6-digit HOTP for count 0..9.
const char* const kRfcHmac[10] = {
    "cc93cf18508d94934c64b65d8ba7667fb7cde4b0",
    "75a48a19d4cbe100644e8ac1397eea747a2d33ab",
    "0bacb7fa082fef30782211938bc1c5e70416ff44",
    "66c28227d03a2d5529262ff016a1e6ef76557ece",
    "a904c900a64b35909874b33e61c5938a8e15ed1c",
    "a37e783d7b7233c083d4f62926c7a25f238d0316",
    "bc9cd28561042c83f219324d3c607256c03272ae",
    "a4fb960c0bc06e1eabb804e5b397cdc4b45596fa",
    "1b3c89f65e6c9e883012052823443f048b4332db",
    "1637409809a679dc698207310c8c7fc07290d9e5",
};
const uint32_t kRfcCodes[10] = {
    755224, 287082, 359152, 969429, 338314, 254676, 287922, 162583, 399871, 520489,
};

// purpose OTP, node 0x11223344, nonce 00..1f, client key 04 01..40,
// code 123456, client time 1767225600000 ms, name "iPhone".
const char kGoldenOtpMessage[] =
    "6c616e646c696e6b2d617574682d76310344332211000102030405060708090a0b0c0d"
    "0e0f101112131415161718191a1b1c1d1e1f040102030405060708090a0b0c0d0e0f10"
    "1112131415161718191a1b1c1d1e1f202122232425262728292a2b2c2d2e2f30313233"
    "3435363738393a3b3c3d3e3f4040e2010000a8da769b010000066950686f6e65";

void golden_inputs(uint8_t nonce[policy::kNonceLen], uint8_t pub[policy::kPubKeyLen]) {
    for (size_t i = 0; i < policy::kNonceLen; ++i) nonce[i] = static_cast<uint8_t>(i);
    pub[0] = 0x04;
    for (size_t i = 1; i < policy::kPubKeyLen; ++i) pub[i] = static_cast<uint8_t>(i);
}

} // namespace

void test_hotp_truncation_matches_rfc4226() {
    for (int c = 0; c < 10; ++c) {
        uint8_t mac[policy::kHmacLen];
        hex_to_bytes(kRfcHmac[c], mac, sizeof(mac));
        TEST_ASSERT_EQUAL_UINT32(kRfcCodes[c], policy::hotp_truncate(mac));
    }
}

void test_counter_is_big_endian() {
    uint8_t b[8];
    policy::counter_bytes(0x01020304u, b);
    const uint8_t expected[8] = { 0, 0, 0, 0, 1, 2, 3, 4 };
    TEST_ASSERT_EQUAL_UINT8_ARRAY(expected, b, 8);
}

void test_totp_counter_matches_rfc6238() {
    // RFC 6238 Appendix B, T column (time / 30 s).
    TEST_ASSERT_EQUAL_UINT32(1u, policy::totp_counter(59ULL * 1000));
    TEST_ASSERT_EQUAL_UINT32(0x023523ECu, policy::totp_counter(1111111109ULL * 1000));
    TEST_ASSERT_EQUAL_UINT32(0x023523EDu, policy::totp_counter(1111111111ULL * 1000));
    TEST_ASSERT_EQUAL_UINT32(0x0273EF07u, policy::totp_counter(1234567890ULL * 1000));
    TEST_ASSERT_EQUAL_UINT32(0x03F940AAu, policy::totp_counter(2000000000ULL * 1000));
    TEST_ASSERT_EQUAL_UINT32(0x27BC86AAu, policy::totp_counter(20000000000ULL * 1000));
}

void test_codes_equal() {
    TEST_ASSERT_TRUE(policy::codes_equal(0, 0));
    TEST_ASSERT_TRUE(policy::codes_equal(999999, 999999));
    TEST_ASSERT_FALSE(policy::codes_equal(123456, 123457));
    TEST_ASSERT_FALSE(policy::codes_equal(0x80000000u, 0));
}

void test_window_is_t_then_neighbours() {
    uint32_t w[3];
    TEST_ASSERT_EQUAL_size_t(3, policy::window(100, 0, w));
    TEST_ASSERT_EQUAL_UINT32(100, w[0]);
    TEST_ASSERT_EQUAL_UINT32(99, w[1]);
    TEST_ASSERT_EQUAL_UINT32(101, w[2]);
}

void test_window_skips_spent_counters() {
    uint32_t w[3];
    // T-1 already accepted: a code is good once.
    TEST_ASSERT_EQUAL_size_t(2, policy::window(100, 99, w));
    TEST_ASSERT_EQUAL_UINT32(100, w[0]);
    TEST_ASSERT_EQUAL_UINT32(101, w[1]);
    // T itself accepted: only the next step remains.
    TEST_ASSERT_EQUAL_size_t(1, policy::window(100, 100, w));
    TEST_ASSERT_EQUAL_UINT32(101, w[0]);
    // A client claiming an old time gets nothing.
    TEST_ASSERT_EQUAL_size_t(0, policy::window(50, 100, w));
}

void test_window_at_zero() {
    uint32_t w[3];
    // T = 0 is not above floor 0 and T-1 does not exist: T+1 only.
    TEST_ASSERT_EQUAL_size_t(1, policy::window(0, 0, w));
    TEST_ASSERT_EQUAL_UINT32(1, w[0]);
}

void test_owner_time_floor() {
    TEST_ASSERT_EQUAL_UINT32(98, policy::floor_after_owner_time(0, 100));
    // Never moves back.
    TEST_ASSERT_EQUAL_UINT32(150, policy::floor_after_owner_time(150, 100));
    TEST_ASSERT_EQUAL_UINT32(0, policy::floor_after_owner_time(0, 1));
    // The codes on the owner's screen (T-1, T, T+1) all stay valid.
    uint32_t w[3];
    TEST_ASSERT_EQUAL_size_t(3, policy::window(100, policy::floor_after_owner_time(0, 100), w));
}

void test_lockout_schedule() {
    for (uint32_t f = 0; f < policy::kFreeFailures; ++f) {
        TEST_ASSERT_EQUAL_UINT32(0, policy::lock_seconds(f));
    }
    TEST_ASSERT_EQUAL_UINT32(60, policy::lock_seconds(5));
    TEST_ASSERT_EQUAL_UINT32(120, policy::lock_seconds(6));
    TEST_ASSERT_EQUAL_UINT32(240, policy::lock_seconds(7));
    TEST_ASSERT_EQUAL_UINT32(1920, policy::lock_seconds(10));
    TEST_ASSERT_EQUAL_UINT32(3600, policy::lock_seconds(11));
    TEST_ASSERT_EQUAL_UINT32(3600, policy::lock_seconds(1000));
    TEST_ASSERT_EQUAL_UINT32(3600, policy::lock_seconds(0xFFFFFFFFu));
}

void test_lock_remaining() {
    TEST_ASSERT_EQUAL_UINT32(0, policy::lock_remaining_s(4, 0, 1000));
    TEST_ASSERT_EQUAL_UINT32(60, policy::lock_remaining_s(5, 1000, 1000));
    TEST_ASSERT_EQUAL_UINT32(1, policy::lock_remaining_s(5, 1000, 60500));
    TEST_ASSERT_EQUAL_UINT32(0, policy::lock_remaining_s(5, 1000, 61000));
    // millis() wrap.
    TEST_ASSERT_EQUAL_UINT32(30, policy::lock_remaining_s(5, 0xFFFFFFFFu - 29999u, 0));
}

void test_nonce_lifetime() {
    TEST_ASSERT_FALSE(policy::nonce_fresh(false, 0, 0));
    TEST_ASSERT_TRUE(policy::nonce_fresh(true, 1000, 1000 + policy::kNonceTtlMs - 1));
    TEST_ASSERT_FALSE(policy::nonce_fresh(true, 1000, 1000 + policy::kNonceTtlMs));
}

void test_golden_otp_message() {
    uint8_t nonce[policy::kNonceLen];
    uint8_t pub[policy::kPubKeyLen];
    golden_inputs(nonce, pub);
    const uint8_t name[] = { 'i', 'P', 'h', 'o', 'n', 'e' };
    uint8_t extra[policy::kMaxExtra];
    const size_t extra_len = policy::otp_extra(123456, 1767225600000ULL, name, sizeof(name),
                                               extra, sizeof(extra));
    TEST_ASSERT_EQUAL_size_t(19, extra_len);
    uint8_t msg[policy::kMaxMsgLen];
    const size_t n = policy::build_message(policy::Purpose::Otp, 0x11223344u, nonce, pub,
                                           extra, extra_len, msg, sizeof(msg));
    const size_t expected_len = (sizeof(kGoldenOtpMessage) - 1) / 2;
    TEST_ASSERT_EQUAL_size_t(expected_len, n);
    uint8_t expected[policy::kMaxMsgLen];
    hex_to_bytes(kGoldenOtpMessage, expected, expected_len);
    TEST_ASSERT_EQUAL_UINT8_ARRAY(expected, msg, n);
}

void test_claim_extra_layout() {
    uint8_t ecdh[policy::kPubKeyLen];
    ecdh[0] = 0x04;
    for (size_t i = 1; i < sizeof(ecdh); ++i) ecdh[i] = static_cast<uint8_t>(99 + i);
    const uint8_t name[] = { 'i', 'P', 'h', 'o', 'n', 'e' };
    uint8_t extra[policy::kMaxExtra];
    const size_t n = policy::claim_extra(ecdh, name, sizeof(name), extra, sizeof(extra));
    TEST_ASSERT_EQUAL_size_t(policy::kPubKeyLen + 1 + sizeof(name), n);
    TEST_ASSERT_EQUAL_UINT8_ARRAY(ecdh, extra, policy::kPubKeyLen);
    TEST_ASSERT_EQUAL_UINT8(sizeof(name), extra[policy::kPubKeyLen]);
    TEST_ASSERT_EQUAL_UINT8_ARRAY(name, extra + policy::kPubKeyLen + 1, sizeof(name));
}

void test_message_rejects_oversize() {
    uint8_t nonce[policy::kNonceLen];
    uint8_t pub[policy::kPubKeyLen];
    golden_inputs(nonce, pub);
    uint8_t extra[policy::kMaxExtra + 1] = {};
    uint8_t msg[policy::kMaxMsgLen + 1];
    TEST_ASSERT_EQUAL_size_t(0, policy::build_message(policy::Purpose::Prove, 1, nonce, pub,
                                                      extra, sizeof(extra), msg, sizeof(msg)));
    TEST_ASSERT_EQUAL_size_t(0, policy::build_message(policy::Purpose::Prove, 1, nonce, pub,
                                                      nullptr, 0, msg, policy::kMsgHeadLen - 1));
    uint8_t name[policy::kNameMax + 1] = {};
    TEST_ASSERT_EQUAL_size_t(0, policy::otp_extra(1, 1, name, sizeof(name), extra, sizeof(extra)));
}

void test_record_round_trip() {
    uint8_t nonce[policy::kNonceLen];
    uint8_t pub[policy::kPubKeyLen];
    golden_inputs(nonce, pub);
    const uint8_t name[] = { 'M', 'a', 'c' };
    uint8_t buf[policy::kRecordMax];
    const size_t n = policy::pack_record(1, pub, name, sizeof(name), buf, sizeof(buf));
    TEST_ASSERT_EQUAL_size_t(2 + policy::kPubKeyLen + sizeof(name), n);
    policy::Record rec;
    TEST_ASSERT_TRUE(policy::unpack_record(buf, n, rec));
    TEST_ASSERT_EQUAL_UINT8(1, rec.role);
    TEST_ASSERT_EQUAL_UINT8_ARRAY(pub, rec.pub, policy::kPubKeyLen);
    TEST_ASSERT_EQUAL_STRING("Mac", rec.name);
    // Truncated or padded blobs, and keys that are not uncompressed points.
    TEST_ASSERT_FALSE(policy::unpack_record(buf, n - 1, rec));
    TEST_ASSERT_FALSE(policy::unpack_record(buf, policy::kPubKeyLen, rec));
    buf[1] = 0x02;
    TEST_ASSERT_FALSE(policy::unpack_record(buf, n, rec));
}

void test_member_slots() {
    bool used[policy::kMaxClients] = { true };
    TEST_ASSERT_EQUAL_INT(1, policy::first_free_member_slot(used));
    for (size_t i = 0; i < policy::kMaxClients; ++i) used[i] = true;
    TEST_ASSERT_EQUAL_INT(-1, policy::first_free_member_slot(used));
    used[5] = false;
    TEST_ASSERT_EQUAL_INT(5, policy::first_free_member_slot(used));
    // The owner slot is never handed to a member.
    for (size_t i = 0; i < policy::kMaxClients; ++i) used[i] = i != 0;
    TEST_ASSERT_EQUAL_INT(-1, policy::first_free_member_slot(used));
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_hotp_truncation_matches_rfc4226);
    RUN_TEST(test_counter_is_big_endian);
    RUN_TEST(test_totp_counter_matches_rfc6238);
    RUN_TEST(test_codes_equal);
    RUN_TEST(test_window_is_t_then_neighbours);
    RUN_TEST(test_window_skips_spent_counters);
    RUN_TEST(test_window_at_zero);
    RUN_TEST(test_owner_time_floor);
    RUN_TEST(test_lockout_schedule);
    RUN_TEST(test_lock_remaining);
    RUN_TEST(test_nonce_lifetime);
    RUN_TEST(test_golden_otp_message);
    RUN_TEST(test_claim_extra_layout);
    RUN_TEST(test_message_rejects_oversize);
    RUN_TEST(test_record_round_trip);
    RUN_TEST(test_member_slots);
    return UNITY_END();
}
