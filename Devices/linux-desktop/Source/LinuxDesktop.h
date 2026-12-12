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

/** @return the absolute path of the executable, empty when unknown */
const char* getExecutablePath();

/** Runs main_function in FreeRTOS and waits on the main thread until Tactility exits. Never returns. */
[[noreturn]] void runKiosk(void (*main_function)());

/** Ends Tactility */
void requestExit();

/** Ends Tactility and starts the executable again with the same arguments, e.g. to run an update */
void requestRestart();

/** Shuts down the computer in kiosk mode, and ends Tactility otherwise */
bool requestPowerOff();

/** @return true when the kernel can suspend to RAM. Reads a file. */
bool canSuspend();

/** Suspends the computer in kiosk mode and returns after it resumed. Blocks for up to 10 seconds when the computer doesn't suspend, and returns false then. */
bool requestSuspend();

/** Reboots the computer in kiosk mode, and restarts Tactility otherwise or when the reboot isn't allowed */
void requestReboot();

} // namespace linux_desktop
