#include "wall_clock.h"

#include <Arduino.h>
#include <freertos/FreeRTOS.h>

#include "features/auto_reply/rule_store.h"
#include "hal/gps/gps.h"
#include "hal/storage/storage.h"
#include "shared/util/civil_time.h"
#include "shared/util/log.h"

namespace landlink::features::auto_reply::wall_clock {

namespace {
constexpr const char* kTag    = "clock";
constexpr const char* kTzKey  = "tz";
// 2024-01-01 and 2100-01-01 UTC: a host clock outside this is broken.
constexpr uint64_t kMinEpochMs = 1704067200000ULL;
constexpr uint64_t kMaxEpochMs = 4102444800000ULL;

using proto::ErrorCode;
using proto::TimeSource;

// Written on the command tasks, read on the app task. 64-bit values are not
// atomic on the ESP32, so both sides copy under s_mux.
portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
bool     s_has_host  = false;
uint64_t s_host_ms   = 0;   // Unix ms the host sent
uint32_t s_host_at   = 0;   // millis() when it arrived
int32_t  s_tz_offset = 0;
} // namespace

void init() {
    uint32_t raw = 0;
    hal::storage::get_u32(store::kNamespace, kTzKey, raw, 0);
    const auto minutes = static_cast<int32_t>(raw);
    portENTER_CRITICAL(&s_mux);
    s_tz_offset = util::civil_time::is_valid_tz_offset(minutes) ? minutes : 0;
    portEXIT_CRITICAL(&s_mux);
}

bool set_host_time(uint64_t epoch_ms) {
    if (epoch_ms < kMinEpochMs || epoch_ms >= kMaxEpochMs) return false;
    const uint32_t at = millis();
    portENTER_CRITICAL(&s_mux);
    s_has_host = true;
    s_host_ms  = epoch_ms;
    s_host_at  = at;
    portEXIT_CRITICAL(&s_mux);
    return true;
}

ErrorCode set_tz_offset(int32_t minutes) {
    if (!util::civil_time::is_valid_tz_offset(minutes)) return ErrorCode::BAD_ARG;
    portENTER_CRITICAL(&s_mux);
    const bool same = s_tz_offset == minutes;
    portEXIT_CRITICAL(&s_mux);
    if (same) return ErrorCode::OK;
    if (!hal::storage::set_u32(store::kNamespace, kTzKey, static_cast<uint32_t>(minutes))) {
        LL_LOG_W(kTag, "tz: NVS write failed");
        return ErrorCode::STORAGE_FAIL;
    }
    portENTER_CRITICAL(&s_mux);
    s_tz_offset = minutes;
    portEXIT_CRITICAL(&s_mux);
    LL_LOG_I(kTag, "tz offset %ld min", static_cast<long>(minutes));
    return ErrorCode::OK;
}

int32_t tz_offset() {
    portENTER_CRITICAL(&s_mux);
    const int32_t v = s_tz_offset;
    portEXIT_CRITICAL(&s_mux);
    return v;
}

TimeSource source() {
    if (hal::gps::latest().epoch_ms != 0) return TimeSource::GPS;
    portENTER_CRITICAL(&s_mux);
    const bool host = s_has_host;
    portEXIT_CRITICAL(&s_mux);
    return host ? TimeSource::HOST : TimeSource::NONE;
}

bool now(uint64_t& epoch_ms) {
    const uint64_t gps = hal::gps::latest().epoch_ms;
    if (gps != 0) {
        epoch_ms = gps;
        return true;
    }
    const uint32_t at = millis();
    portENTER_CRITICAL(&s_mux);
    const bool     has  = s_has_host;
    const uint64_t base = s_host_ms;
    const uint32_t from = s_host_at;
    portEXIT_CRITICAL(&s_mux);
    if (!has) return false;
    epoch_ms = base + static_cast<uint32_t>(at - from);
    return true;
}

} // namespace landlink::features::auto_reply::wall_clock
