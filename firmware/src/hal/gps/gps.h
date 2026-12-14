#pragma once

#include <cstdint>

namespace landlink::hal::gps {

struct Fix {
    bool    valid    = false;
    int32_t lat_e7   = 0;
    int32_t lon_e7   = 0;
    int16_t alt_m    = 0;
    uint8_t hdop_x10 = 0;
    uint16_t speed_kmh_x10 = 0;
    uint64_t epoch_ms = 0;
};

bool init();
// Drain UART into the parser and run the power schedule
// (hal/gps/gps_schedule.h). Call frequently from one task.
void pump();
// The last fix. It survives while the receiver sleeps between fixes, and
// epoch_ms keeps counting from the GPS clock (advanced by millis()).
Fix  latest();
// ms since the receiver last reported a valid location; UINT32_MAX when it
// never has (or the board has no GPS). latest().valid stays true once a fix
// was seen, so this is how stale that location is.
uint32_t fix_age_ms();

// Receiver power, for the power status line. AlwaysOn: the board has a GPS
// but no way to switch it off on its own (Heltec Wireless Tracker: the GNSS
// shares Vext with the LED).
enum class Power : uint8_t { None, On, Off, AlwaysOn };
Power power();

} // namespace landlink::hal::gps
