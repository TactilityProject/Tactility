#include <tactility/properties_file.h>
#include <Tactility/settings/KeyboardSettings.h>
#include <Tactility/file/File.h>
#include <Tactility/file/PropertiesFile.h>
#include <Tactility/DeprecatedPaths.h>

#include <charconv>
#include <cstdint>
#include <map>
#include <string>

namespace tt::settings::keyboard {

static std::string getSettingsFilePath() {
    return getDataPath() + "/settings/keyboard.properties";
}

constexpr auto* KEY_BACKLIGHT_ENABLED = "backlightEnabled";
constexpr auto* KEY_BACKLIGHT_BRIGHTNESS = "backlightBrightness";
constexpr auto* KEY_BACKLIGHT_TIMEOUT_ENABLED = "backlightTimeoutEnabled";
constexpr auto* KEY_BACKLIGHT_TIMEOUT_MS = "backlightTimeoutMs";
constexpr auto* KEY_MOBILE_KEYBOARD = "mobileKeyboardEnabled";
constexpr auto* KEY_MOBILE_KEYBOARD_SLIDE = "mobileKeyboardSlide";

/** @return the default when the key is missing or isn't a number up to @a maximum */
static uint32_t getNumber(const std::map<std::string, std::string>& map, const char* key, uint32_t maximum, uint32_t defaultValue) {
    const auto entry = map.find(key);
    if (entry == map.end()) {
        return defaultValue;
    }
    const char* begin = entry->second.data();
    const char* end = begin + entry->second.size();
    uint32_t value = 0;
    const auto [parsed, error] = std::from_chars(begin, end, value);
    return (error == std::errc() && parsed == end && value <= maximum) ? value : defaultValue;
}

bool load(KeyboardSettings& settings) {
    auto settings_path = getSettingsFilePath();
    if (!properties_file_exists(settings_path.c_str())) {
        return false;
    }

    std::map<std::string, std::string> map;
    if (!file::loadPropertiesFile(settings_path, map)) {
        return false;
    }

    auto bl_enabled = map.find(KEY_BACKLIGHT_ENABLED);
    auto bl_timeout_enabled = map.find(KEY_BACKLIGHT_TIMEOUT_ENABLED);
    auto mobile_kb = map.find(KEY_MOBILE_KEYBOARD);
    auto mobile_slide = map.find(KEY_MOBILE_KEYBOARD_SLIDE);

    settings.backlightEnabled = (bl_enabled != map.end()) ? (bl_enabled->second == "1" || bl_enabled->second == "true" || bl_enabled->second == "True") : true;
    settings.backlightBrightness = static_cast<uint8_t>(getNumber(map, KEY_BACKLIGHT_BRIGHTNESS, UINT8_MAX, 127));
    settings.backlightTimeoutEnabled = (bl_timeout_enabled != map.end()) ? (bl_timeout_enabled->second == "1" || bl_timeout_enabled->second == "true" || bl_timeout_enabled->second == "True") : true;
    settings.backlightTimeoutMs = getNumber(map, KEY_BACKLIGHT_TIMEOUT_MS, UINT32_MAX, 60000); // Default 60 seconds
    settings.mobileKeyboardEnabled = (mobile_kb != map.end()) ? (mobile_kb->second == "1" || mobile_kb->second == "true" || mobile_kb->second == "True") : false;
    settings.mobileKeyboardSlide = (mobile_slide != map.end()) ? (mobile_slide->second == "1" || mobile_slide->second == "true" || mobile_slide->second == "True") : false;

    return true;
}

KeyboardSettings getDefault() {
    return KeyboardSettings{
        .backlightEnabled = true,
        .backlightBrightness = 127,
        .backlightTimeoutEnabled = true,
        .backlightTimeoutMs = 60000, // 60 seconds default
        .mobileKeyboardEnabled = false,
        .mobileKeyboardSlide = false
    };
}

KeyboardSettings loadOrGetDefault() {
    KeyboardSettings s;
    if (!load(s)) {
        s = getDefault();
    }
    return s;
}

bool save(const KeyboardSettings& settings) {
    std::map<std::string, std::string> map;
    map[KEY_BACKLIGHT_ENABLED] = settings.backlightEnabled ? "1" : "0";
    map[KEY_BACKLIGHT_BRIGHTNESS] = std::to_string(settings.backlightBrightness);
    map[KEY_BACKLIGHT_TIMEOUT_ENABLED] = settings.backlightTimeoutEnabled ? "1" : "0";
    map[KEY_BACKLIGHT_TIMEOUT_MS] = std::to_string(settings.backlightTimeoutMs);
    map[KEY_MOBILE_KEYBOARD] = settings.mobileKeyboardEnabled ? "1" : "0";
    map[KEY_MOBILE_KEYBOARD_SLIDE] = settings.mobileKeyboardSlide ? "1" : "0";
    auto settings_path = getSettingsFilePath();
    if (!file::findOrCreateParentDirectory(settings_path, 0755)) {
        return false;
    }
    return file::savePropertiesFile(settings_path, map);
}

}
