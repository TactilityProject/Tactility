#pragma once

#include <cstdint>

namespace tt::settings::terminal {

enum class CursorStyle : uint8_t {
    Block,
    Underline,
    Bar
};

struct TerminalSettings {
    /** Font size in pixels, 0 for the size of the system font */
    uint16_t fontSize = 0;
    /** Default text colour (RGB565) */
    uint16_t foreground = 0xAD55;
    /** Default background colour (RGB565) */
    uint16_t background = 0x0000;
    CursorStyle cursorStyle = CursorStyle::Block;
    bool cursorBlink = true;
    uint16_t scrollbackLines = 500;

    bool operator==(const TerminalSettings&) const = default;
};

TerminalSettings getDefault();

/**
 * Reads the settings from storage. Invalid or missing values get their default.
 * @return false when there are no stored settings
 */
bool load(TerminalSettings& settings);

/**
 * @return the settings, loaded from storage on the first call
 * @warning The first call does file operations
 */
TerminalSettings get();

/** @return a number that changes each time the settings are saved */
uint32_t getRevision();

/**
 * Stores the settings and makes them the ones that get() returns
 * @return false when they couldn't be stored, which leaves the settings of get() unchanged
 */
bool save(const TerminalSettings& settings);

}
