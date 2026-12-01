#pragma once

#include <cstdint>

namespace linux_desktop {

struct DrmDisplay;

enum class Mode {
    /** A window on a desktop, through SDL */
    Desktop,
    /** Tactility is the whole UI: it drives the screen and the input devices itself, without a desktop (--kiosk) */
    Kiosk
};

/**
 * @brief Prepares the process before the kernel starts: the data folder next to the executable,
 *     the mode, and the screen size. Call it on the main thread.
 */
void prepare(int argc, char** argv);

Mode getMode();
uint16_t getWidth();
uint16_t getHeight();
bool isFullscreen();
/** The DPI that the UI is laid out for */
uint16_t getDpi();
/** The default font size in pixels */
uint16_t getFontSize();

/** @return the screen in kiosk mode, or nullptr */
DrmDisplay* getDrmDisplay();

/** Runs main_function in FreeRTOS and waits on the main thread until Tactility exits. Never returns. */
[[noreturn]] void runKiosk(void (*main_function)());

/** Ends Tactility */
void requestExit();

/** Shuts down the computer in kiosk mode, and ends Tactility otherwise */
bool requestPowerOff();

} // namespace linux_desktop
