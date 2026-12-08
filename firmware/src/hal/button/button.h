#pragma once

#include <cstdint>

namespace landlink::hal::button {

enum class Event : uint8_t {
    None,
    ShortPress,   // < 1 s
    LongPress,    // 5 s (enter PAIRING)
    VeryLongPress // 10 s (factory reset)
};

// ignore_held_press: the button just woke the board from a power off, so
// the press still held is not a gesture (no pairing or factory reset when it
// is held long); events start again after it is released.
void  init(bool ignore_held_press = false);
Event poll();  // call from a 20 ms task

} // namespace landlink::hal::button
