#pragma once

#include <tactility/freertos/freertos.h>
#include <tactility/freertos/queue.h>

#include <cstdint>

struct Device;
class TerminalRenderer;

/** A key of an on-screen keyboard, sent to runTerminal() through its key queue */
struct TerminalKey {
    uint32_t key;
    bool ctrl;
    bool alt;
};

/**
 * Runs the terminal until the user exits. Unless the renderer is a TerminalRendererLvgl, must be
 * called after module_stop(&lvgl_module), since it then drives the display directly. Tracks
 * keyboards itself.
 * @param[in] renderer not yet begun, begun and ended by this call
 * @param[in] touchToExit whether touching the screen exits a keyboard-less terminal
 * @param[in] scriptPath a script that the shell runs before its session starts, or nullptr
 * @param[in] onSettingsRequested called from the I/O task when Ctrl+, is pressed, or nullptr
 * @param[in] keys a queue of TerminalKey that must outlive this call, or nullptr
 */
void runTerminal(struct Device* display, TerminalRenderer& renderer, bool touchToExit, const char* scriptPath, void (*onSettingsRequested)() = nullptr, QueueHandle_t keys = nullptr);
