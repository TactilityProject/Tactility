#pragma once

#include <tactility/freertos/task.h>

#include <atomic>

extern "C" {
#include <Tactility/app/terminal/vterm/vterm.h>
}

/** Both dimensions of the grid in one atomic value. 0 means that the size didn't change. */
constexpr uint32_t packTerminalSize(int columns, int rows) {
    return static_cast<uint32_t>(columns) << 16 | static_cast<uint32_t>(rows);
}

/**
 * Launches the shell app and relays its stdio to/from vterm until it exits on its own or
 * `*stopRequested` asks it to (touch-to-exit); this is the same relationship a real terminal
 * emulator has to the shell it runs over a pty. Sets `*stopRequested` before returning either way,
 * so the caller's own I/O task loop (still running independently) winds down too.
 * `renderTask` is notified (xTaskNotifyGive) whenever shell output reaches vterm, so it can draw it right away.
 * `newSize` is set with packTerminalSize() when the grid was resized. The shell and vterm then get the new size.
 * `scriptPath` is a script that the shell runs before its session starts, or nullptr.
 */
void runShell(vterm_session_t* session, int columns, int rows, std::atomic<uint32_t>* newSize, volatile bool* stopRequested, TaskHandle_t renderTask, const char* scriptPath);
