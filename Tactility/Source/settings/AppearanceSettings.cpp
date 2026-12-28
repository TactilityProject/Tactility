#include <tactility/properties_file.h>
#include <Tactility/settings/AppearanceSettings.h>

#include <Tactility/file/File.h>
#include <Tactility/file/PropertiesFile.h>

#include <app/paths.h>

#include <charconv>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <map>

namespace tt::settings::appearance {

constexpr auto* SETTINGS_KEY_FONT_SIZE = "fontSize";
constexpr auto* SETTINGS_KEY_REGULAR_FONT_PATH = "regularFontPath";
constexpr auto* SETTINGS_KEY_MONO_FONT_PATH = "monoFontPath";
constexpr auto* SETTINGS_KEY_THEME_MODE = "themeMode";
constexpr auto* SETTINGS_KEY_MONO_THEME = "monoTheme";
constexpr auto* SETTINGS_KEY_DENSITY = "density";
constexpr auto* SETTINGS_KEY_SPACING = "spacing";
constexpr auto* SETTINGS_KEY_SIZE = "size";
constexpr auto* SETTINGS_KEY_ANIMATIONS = "animations";
constexpr auto* SETTINGS_KEY_PRIMARY_COLOR = "primaryColor";
constexpr auto* SETTINGS_KEY_SECONDARY_COLOR = "secondaryColor";
constexpr auto* SETTINGS_KEY_ERROR_COLOR = "errorColor";
constexpr auto* SETTINGS_KEY_SURFACE_TINT_LEVEL = "surfaceTint";

// The chroma of the surfaces per tint level, in thousandths of Oklch chroma
constexpr uint8_t SURFACE_TINT_CHROMAS[SURFACE_TINT_LEVEL_COUNT] = { 12, 24, 40 };

uint8_t getSurfaceTintChroma(uint8_t tintLevel) {
    const uint8_t level = tintLevel < SURFACE_TINT_LEVEL_COUNT ? tintLevel : SURFACE_TINT_LEVEL_COUNT - 1;
    return SURFACE_TINT_CHROMAS[level];
}

static std::optional<uint32_t> parseColor(const std::map<std::string, std::string>& map, const char* key) {
    const auto entry = map.find(key);
    if (entry == map.end() || entry->second.empty()) {
        return std::nullopt;
    }
    // An invalid value (e.g. from a hand-edited file) counts as unset, rather than as black
    const std::string& text = entry->second;
    uint32_t color = 0;
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), color, 16);
    if (error != std::errc {} || end != text.data() + text.size() || color > 0xFFFFFF) {
        return std::nullopt;
    }
    return color;
}

static std::optional<uint8_t> parsePercent(const std::map<std::string, std::string>& map, const char* key, uint8_t max) {
    const auto entry = map.find(key);
    if (entry == map.end() || entry->second.empty()) {
        return std::nullopt;
    }
    const std::string& text = entry->second;
    uint32_t percent = 0;
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), percent);
    if (error != std::errc {} || end != text.data() + text.size() || percent > max) {
        return std::nullopt;
    }
    return static_cast<uint8_t>(percent);
}

// Saving only updates the keys that are written, so an unset colour is written as an empty value
static void putColor(std::map<std::string, std::string>& map, const char* key, std::optional<uint32_t> color) {
    if (color.has_value()) {
        char text[8];
        std::snprintf(text, sizeof(text), "%06" PRIX32, *color);
        map[key] = text;
    } else {
        map[key] = "";
    }
}

static const char* toString(ThemeMode mode) {
    switch (mode) {
        case ThemeMode::Light:
            return "light";
        case ThemeMode::Dark:
            return "dark";
        default:
            return "default";
    }
}


static std::string getSettingsFilePath() {
    char path[256];
    if (app_paths_get_user_data_path("tactility.appearance", "appearance.properties", path, sizeof(path)) != ERROR_NONE) {
        return "";
    }
    return path;
}

bool load(AppearanceSettings& settings) {
    const auto settings_path = getSettingsFilePath();
    if (settings_path.empty() || !properties_file_exists(settings_path.c_str())) {
        return false;
    }

    std::map<std::string, std::string> map;
    if (!file::loadPropertiesFile(settings_path, map)) {
        return false;
    }

    settings = AppearanceSettings();
    if (const auto entry = map.find(SETTINGS_KEY_FONT_SIZE); entry != map.end()) {
        settings.fontSize = static_cast<uint16_t>(std::strtoul(entry->second.c_str(), nullptr, 10));
    }
    if (const auto entry = map.find(SETTINGS_KEY_REGULAR_FONT_PATH); entry != map.end()) {
        settings.regularFontPath = entry->second;
    }
    if (const auto entry = map.find(SETTINGS_KEY_MONO_FONT_PATH); entry != map.end()) {
        settings.monoFontPath = entry->second;
    }
    if (const auto entry = map.find(SETTINGS_KEY_THEME_MODE); entry != map.end()) {
        if (entry->second == "light") {
            settings.themeMode = ThemeMode::Light;
        } else if (entry->second == "dark") {
            settings.themeMode = ThemeMode::Dark;
        }
    }
    if (const auto entry = map.find(SETTINGS_KEY_MONO_THEME); entry != map.end()) {
        settings.monoTheme = entry->second == "true";
    }
    // Before spacing and size were separate, the density was either regular or compact
    if (const auto entry = map.find(SETTINGS_KEY_DENSITY); entry != map.end()) {
        if (entry->second == "regular") {
            settings.spacing = 100;
            settings.size = 100;
        } else if (entry->second == "compact") {
            settings.spacing = 0;
            settings.size = 0;
        }
    }
    // Present keys win over the old density, also when empty or invalid, which means the device default
    if (map.contains(SETTINGS_KEY_SPACING)) {
        settings.spacing = parsePercent(map, SETTINGS_KEY_SPACING, MAX_SPACING);
    }
    if (map.contains(SETTINGS_KEY_SIZE)) {
        settings.size = parsePercent(map, SETTINGS_KEY_SIZE, MAX_SIZE);
    }
    if (const auto entry = map.find(SETTINGS_KEY_ANIMATIONS); entry != map.end()) {
        settings.animationsEnabled = entry->second != "false";
    }
    settings.primaryColor = parseColor(map, SETTINGS_KEY_PRIMARY_COLOR);
    settings.secondaryColor = parseColor(map, SETTINGS_KEY_SECONDARY_COLOR);
    settings.errorColor = parseColor(map, SETTINGS_KEY_ERROR_COLOR);
    if (const auto entry = map.find(SETTINGS_KEY_SURFACE_TINT_LEVEL); entry != map.end()) {
        const std::string& text = entry->second;
        uint32_t level = 0;
        const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), level);
        if (error == std::errc {} && end == text.data() + text.size() && level < SURFACE_TINT_LEVEL_COUNT) {
            settings.surfaceTintLevel = static_cast<uint8_t>(level);
        }
    }
    return true;
}

AppearanceSettings loadOrGetDefault() {
    AppearanceSettings settings;
    if (!load(settings)) {
        settings = AppearanceSettings();
    }
    return settings;
}

bool loadOrGetDefaultIfMissing(AppearanceSettings& settings) {
    const auto settings_path = getSettingsFilePath();
    if (!settings_path.empty() && properties_file_exists(settings_path.c_str())) {
        return load(settings);
    }
    settings = AppearanceSettings();
    return true;
}

bool save(const AppearanceSettings& settings) {
    const auto settings_path = getSettingsFilePath();
    if (settings_path.empty() || !file::findOrCreateParentDirectory(settings_path, 0755)) {
        return false;
    }
    std::map<std::string, std::string> map;
    map[SETTINGS_KEY_FONT_SIZE] = std::to_string(settings.fontSize);
    map[SETTINGS_KEY_REGULAR_FONT_PATH] = settings.regularFontPath;
    map[SETTINGS_KEY_MONO_FONT_PATH] = settings.monoFontPath;
    map[SETTINGS_KEY_THEME_MODE] = toString(settings.themeMode);
    map[SETTINGS_KEY_MONO_THEME] = settings.monoTheme ? "true" : "false";
    // Unset values are written as empty, as with the colours. This also replaces the old density key.
    map[SETTINGS_KEY_DENSITY] = "";
    map[SETTINGS_KEY_SPACING] = settings.spacing.has_value() ? std::to_string(*settings.spacing) : "";
    map[SETTINGS_KEY_SIZE] = settings.size.has_value() ? std::to_string(*settings.size) : "";
    map[SETTINGS_KEY_ANIMATIONS] = settings.animationsEnabled ? "true" : "false";
    putColor(map, SETTINGS_KEY_PRIMARY_COLOR, settings.primaryColor);
    putColor(map, SETTINGS_KEY_SECONDARY_COLOR, settings.secondaryColor);
    putColor(map, SETTINGS_KEY_ERROR_COLOR, settings.errorColor);
    map[SETTINGS_KEY_SURFACE_TINT_LEVEL] = std::to_string(settings.surfaceTintLevel);
    return file::savePropertiesFile(settings_path, map);
}

}
