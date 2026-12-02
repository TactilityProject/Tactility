#pragma once

#include <cstdint>

namespace linux_desktop {

/** The kinds of input devices that were found */
struct EvdevDevices {
    bool touch = false;
    bool mouse = false;
    bool keyboard = false;
};

/** Called on the input thread when a kind of input device appears or disappears */
typedef void (*EvdevChangedCallback)(EvdevDevices devices);

/**
 * @brief Starts reading /dev/input/event*. Devices that are plugged in later are added while it runs.
 * @param[in] width the width of the screen, which touch positions are scaled to
 * @param[in] height the height of the screen
 * @param[in] on_changed called when the kinds of input devices change after the start
 * @return the kinds of input devices that exist now
 */
EvdevDevices evdev_input_start(uint16_t width, uint16_t height, EvdevChangedCallback on_changed);

} // namespace linux_desktop
