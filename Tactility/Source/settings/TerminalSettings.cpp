#include <Tactility/settings/TerminalSettings.h>

#include <Tactility/DeprecatedPaths.h>
#include <Tactility/file/File.h>
#include <Tactility/file/PropertiesFile.h>

#include <tactility/concurrent/mutex.h>
#include <tactility/properties_file.h>

#include <cstdio>
#include <cstdlib>
#include <map>
#include <string>

namespace tt::settings::terminal {

constexpr auto* KEY_FONT_SIZE = "fontSize";
constexpr auto* KEY_FOREGROUND = "foreground";
constexpr auto* KEY_BACKGROUND = "background";
constexpr auto* KEY_CURSOR_STYLE = "cursorStyle";
constexpr auto* KEY_CURSOR_BLINK = "cursorBlink";
constexpr auto* KEY_SCROLLBACK_LINES = "scrollbackLines";

constexpr long MAX_FONT_SIZE = 64;
constexpr long MAX_SCROLLBACK_LINES = 5000;

struct State {
    Mutex mutex;
    /** Orders the saves, so the file and the settings that get() returns end with the same values */
    Mutex saveMutex;
    bool loaded = false;
    TerminalSettings settings;
    uint32_t revision = 0;
};

static State& state() {
    static State instance = [] {
        State result;
        mutex_construct(&result.mutex);
        mutex_construct(&result.saveMutex);
        return result;
    }();
    return instance;
}

static std::string getSettingsFilePath() {
    return getDataPath() + "/settings/terminal.properties";
}

static bool parseNumber(const std::map<std::string, std::string>& map, const char* key, long min, long max, long& out) {
    const auto entry = map.find(key);
    if (entry == map.end()) {
        return false;
    }
    char* end = nullptr;
    const long value = std::strtol(entry->second.c_str(), &end, 0);
    if (end == entry->second.c_str() || *end != '\0' || value < min || value > max) {
        return false;
    }
    out = value;
    return true;
}

bool load(TerminalSettings& settings) {
    settings = getDefault();
    const auto path = getSettingsFilePath();
    std::map<std::string, std::string> map;
    if (!properties_file_exists(path.c_str()) || !file::loadPropertiesFile(path, map)) {
        return false;
    }

    long value = 0;
    if (parseNumber(map, KEY_FONT_SIZE, 0, MAX_FONT_SIZE, value)) {
        settings.fontSize = static_cast<uint16_t>(value);
    }
    if (parseNumber(map, KEY_FOREGROUND, 0, 0xFFFF, value)) {
        settings.foreground = static_cast<uint16_t>(value);
    }
    if (parseNumber(map, KEY_BACKGROUND, 0, 0xFFFF, value)) {
        settings.background = static_cast<uint16_t>(value);
    }
    if (parseNumber(map, KEY_CURSOR_STYLE, 0, static_cast<long>(CursorStyle::Bar), value)) {
        settings.cursorStyle = static_cast<CursorStyle>(value);
    }
    if (parseNumber(map, KEY_CURSOR_BLINK, 0, 1, value)) {
        settings.cursorBlink = value == 1;
    }
    if (parseNumber(map, KEY_SCROLLBACK_LINES, 0, MAX_SCROLLBACK_LINES, value)) {
        settings.scrollbackLines = static_cast<uint16_t>(value);
    }
    return true;
}

static std::string toHex(uint16_t value) {
    char buffer[8];
    snprintf(buffer, sizeof(buffer), "0x%04X", value);
    return buffer;
}

TerminalSettings getDefault() {
    return TerminalSettings {};
}

TerminalSettings get() {
    auto& s = state();
    mutex_lock(&s.mutex);
    if (!s.loaded) {
        load(s.settings);
        s.loaded = true;
    }
    const TerminalSettings settings = s.settings;
    mutex_unlock(&s.mutex);
    return settings;
}

uint32_t getRevision() {
    auto& s = state();
    mutex_lock(&s.mutex);
    const uint32_t revision = s.revision;
    mutex_unlock(&s.mutex);
    return revision;
}

bool save(const TerminalSettings& settings) {
    auto& s = state();
    mutex_lock(&s.saveMutex);

    std::map<std::string, std::string> map;
    map[KEY_FONT_SIZE] = std::to_string(settings.fontSize);
    map[KEY_FOREGROUND] = toHex(settings.foreground);
    map[KEY_BACKGROUND] = toHex(settings.background);
    map[KEY_CURSOR_STYLE] = std::to_string(static_cast<int>(settings.cursorStyle));
    map[KEY_CURSOR_BLINK] = settings.cursorBlink ? "1" : "0";
    map[KEY_SCROLLBACK_LINES] = std::to_string(settings.scrollbackLines);

    const auto path = getSettingsFilePath();
    const bool saved = file::findOrCreateParentDirectory(path, 0755) && file::savePropertiesFile(path, map);
    if (saved) {
        mutex_lock(&s.mutex);
        s.settings = settings;
        s.loaded = true;
        s.revision++;
        mutex_unlock(&s.mutex);
    }

    mutex_unlock(&s.saveMutex);
    return saved;
}

}
