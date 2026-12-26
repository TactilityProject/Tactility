#pragma once

#include <cstdint>

namespace tt::settings::keyboard {

struct KeyboardSettings {
    bool backlightEnabled = true;
    uint8_t backlightBrightness = 127; // 0-255
    bool backlightTimeoutEnabled = true;
    uint32_t backlightTimeoutMs = 60000; // Timeout in milliseconds
    // Long-pressing a key shows a pop-over with alternate characters (digits->symbols, letters->accents),
    // like a mobile keyboard, so you don't have to switch layouts to reach them.
    bool mobileKeyboardEnabled = false;
};

bool load(KeyboardSettings& settings);

KeyboardSettings loadOrGetDefault();

KeyboardSettings getDefault();

bool save(const KeyboardSettings& settings);

}
