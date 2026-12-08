// Native unit tests for the power off rules
// (features/power_off/power_off_plan.h).

#include <unity.h>

#include "features/power_off/power_off_plan.h"

namespace po = landlink::features::power_off;
using landlink::proto::ErrorCode;

void setUp() {}
void tearDown() {}

namespace {
constexpr uint32_t kOwnId = 0xA1B2C3D4u;

po::Request valid_request() {
    po::Request req;
    req.node_id_present = true;
    req.node_id         = kOwnId;
    req.own_node_id     = kOwnId;
    req.local_transport = true;
    req.usb_powered     = false;
    req.ota_active      = false;
    req.busy            = false;
    return req;
}

uint8_t verdict(const po::Request& req) {
    return static_cast<uint8_t>(po::check_request(req));
}

uint8_t code(ErrorCode c) {
    return static_cast<uint8_t>(c);
}
} // namespace

void test_valid_request_is_ok() {
    TEST_ASSERT_EQUAL_UINT8(code(ErrorCode::OK), verdict(valid_request()));
}

void test_usb_power_is_refused() {
    po::Request req = valid_request();
    req.usb_powered = true;
    TEST_ASSERT_EQUAL_UINT8(code(ErrorCode::USB_POWERED), verdict(req));
}

void test_missing_or_wrong_node_id_is_bad_arg() {
    po::Request req = valid_request();
    req.node_id_present = false;
    TEST_ASSERT_EQUAL_UINT8(code(ErrorCode::BAD_ARG), verdict(req));

    req = valid_request();
    req.node_id = kOwnId ^ 1u;
    TEST_ASSERT_EQUAL_UINT8(code(ErrorCode::BAD_ARG), verdict(req));
}

void test_relay_is_bad_state() {
    po::Request req = valid_request();
    req.local_transport = false;
    TEST_ASSERT_EQUAL_UINT8(code(ErrorCode::BAD_STATE), verdict(req));
}

void test_ota_or_pending_is_busy() {
    po::Request req = valid_request();
    req.ota_active = true;
    TEST_ASSERT_EQUAL_UINT8(code(ErrorCode::BUSY), verdict(req));

    req = valid_request();
    req.busy = true;
    TEST_ASSERT_EQUAL_UINT8(code(ErrorCode::BUSY), verdict(req));
}

// BUSY, then BAD_STATE, then BAD_ARG, then USB_POWERED: a token check never
// leaks to a relay caller, and USB_POWERED only reaches a caller that could
// have powered the device off otherwise.
void test_error_order() {
    po::Request req;  // relay, no NODE_ID
    req.busy        = true;
    req.usb_powered = true;
    TEST_ASSERT_EQUAL_UINT8(code(ErrorCode::BUSY), verdict(req));

    req.busy = false;
    TEST_ASSERT_EQUAL_UINT8(code(ErrorCode::BAD_STATE), verdict(req));

    req.local_transport = true;
    TEST_ASSERT_EQUAL_UINT8(code(ErrorCode::BAD_ARG), verdict(req));

    req.node_id_present = true;
    req.node_id         = kOwnId;
    req.own_node_id     = kOwnId;
    TEST_ASSERT_EQUAL_UINT8(code(ErrorCode::USB_POWERED), verdict(req));
}

void test_read_node_id_is_shared() {
    const uint8_t le[4] = { 0xD4, 0xC3, 0xB2, 0xA1 };
    uint32_t id = 0;
    TEST_ASSERT_TRUE(po::read_node_id(le, sizeof(le), id));
    TEST_ASSERT_EQUAL_HEX32(kOwnId, id);
    TEST_ASSERT_FALSE(po::read_node_id(le, 3, id));
}

int main(int /*argc*/, char** /*argv*/) {
    UNITY_BEGIN();
    RUN_TEST(test_valid_request_is_ok);
    RUN_TEST(test_usb_power_is_refused);
    RUN_TEST(test_missing_or_wrong_node_id_is_bad_arg);
    RUN_TEST(test_relay_is_bad_state);
    RUN_TEST(test_ota_or_pending_is_busy);
    RUN_TEST(test_error_order);
    RUN_TEST(test_read_node_id_is_shared);
    return UNITY_END();
}
