#pragma once

// The device's wall clock for REPLY_TIME. The GPS clock wins when there is
// one; otherwise the last TIME_SET from a host, carried forward with
// millis() (lost on reboot: there is no RTC). The host also sends its UTC
// offset, which is kept in NVS (ll.auto/tz) because the device cannot know
// its time zone.

#include <cstdint>

#include "shared/protocol/opcodes.h"

namespace landlink::features::auto_reply::wall_clock {

void init();

// Unix ms from 2024 to 2100; anything else is refused as a wrong clock.
bool set_host_time(uint64_t epoch_ms);
// Minutes east of UTC (-720..840). Written to NVS only when it changes.
proto::ErrorCode set_tz_offset(int32_t minutes);
int32_t tz_offset();

// Where now() would read the time from.
proto::TimeSource source();
// Current Unix ms; false (TimeSource::NONE) when the device has no clock.
bool now(uint64_t& epoch_ms);

} // namespace landlink::features::auto_reply::wall_clock
