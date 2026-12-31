#include <tactility/properties_file.h>
#include <Tactility/settings/LauncherSettings.h>

#include <Tactility/file/File.h>
#include <Tactility/file/PropertiesFile.h>

#include <tactility/device.h>
#include <tactility/drivers/display.h>
#include <tactility/memory.h>
#include <tactility/paths.h>

#ifdef ESP_PLATFORM
#include <sdkconfig.h>
#endif

#include <algorithm>
#include <map>
#include <string>

namespace tt::settings::launcher {

constexpr auto* SETTINGS_KEY_SYSTEM_BARS = "systemBars";
constexpr auto* SYSTEM_BARS_AUTO = "auto";
constexpr auto* SYSTEM_BARS_CUSTOM = "custom";
constexpr auto* SETTINGS_KEY_PORTRAIT_LAYOUT = "portraitLayout";
constexpr auto* SETTINGS_KEY_LANDSCAPE_LAYOUT = "landscapeLayout";
constexpr auto* SETTINGS_KEY_ALIGNMENT = "alignment";
constexpr auto* ALIGNMENT_LEFT = "left";
constexpr auto* ALIGNMENT_RIGHT = "right";
constexpr auto* SETTINGS_KEY_WINDOWS = "windows";
constexpr auto* WINDOWS_SINGLE = "single";
constexpr auto* WINDOWS_STACKED = "stacked";
constexpr auto* SETTINGS_KEY_OPEN_WINDOWS = "openWindows";
constexpr auto* OPEN_WINDOWS_MAXIMIZED = "maximized";
constexpr auto* OPEN_WINDOWS_FLOATING = "floating";
constexpr auto* LAYOUT_SPLIT = "split";
constexpr auto* LAYOUT_SIDE = "side";

#ifdef CONFIG_TT_DISPLAY_SIZE
constexpr int32_t DISPLAY_SIZE = CONFIG_TT_DISPLAY_SIZE;
#else
constexpr int32_t DISPLAY_SIZE = 0;
#endif
/** In hundredths of an inch */
constexpr int32_t MIN_STACKED_DISPLAY_SIZE = 400;
/** Windows are maximized by default up to this size, in hundredths of an inch */
constexpr int32_t MAX_MAXIMIZED_DISPLAY_SIZE = 550;
/** In pixels */
constexpr int32_t MIN_STACKED_SHORTEST_SIDE = 480;

constexpr auto* SETTINGS_KEY_BACKGROUND = "background";
// In the order of Background
constexpr const char* BACKGROUND_NAMES[BACKGROUND_COUNT] = { "none", "swell", "dunes", "ripples", "tideLines", "current" };

static const char* toString(SystemBarsLayout layout) {
    return layout == SystemBarsLayout::Side ? LAYOUT_SIDE : LAYOUT_SPLIT;
}

static SystemBarsLayout toLayout(const std::map<std::string, std::string>& map, const char* key, SystemBarsLayout defaultValue) {
    auto entry = map.find(key);
    if (entry == map.end()) {
        return defaultValue;
    }
    if (entry->second == LAYOUT_SIDE) {
        return SystemBarsLayout::Side;
    }
    if (entry->second == LAYOUT_SPLIT) {
        return SystemBarsLayout::Split;
    }
    return defaultValue;
}

static bool getSettingsFilePath(std::string& outPath) {
    char root[128];
    if (paths_get_data_path(root, sizeof(root)) != ERROR_NONE) {
        return false;
    }
    outPath = std::string(root) + "/settings/launcher.properties";
    return true;
}

bool load(LauncherSettings& settings) {
    std::string settings_path;
    if (!getSettingsFilePath(settings_path) || !properties_file_exists(settings_path.c_str())) {
        return false;
    }

    std::map<std::string, std::string> map;
    if (!file::loadPropertiesFile(settings_path, map)) {
        return false;
    }

    settings = getDefault();
    auto system_bars = map.find(SETTINGS_KEY_SYSTEM_BARS);
    if (system_bars != map.end() && system_bars->second == SYSTEM_BARS_CUSTOM) {
        settings.systemBarsMode = SystemBarsMode::Custom;
    }
    settings.portraitLayout = toLayout(map, SETTINGS_KEY_PORTRAIT_LAYOUT, settings.portraitLayout);
    settings.landscapeLayout = toLayout(map, SETTINGS_KEY_LANDSCAPE_LAYOUT, settings.landscapeLayout);
    auto alignment = map.find(SETTINGS_KEY_ALIGNMENT);
    if (alignment != map.end() && alignment->second == ALIGNMENT_RIGHT) {
        settings.alignment = SystemBarsAlignment::Right;
    }
    if (const auto windows = map.find(SETTINGS_KEY_WINDOWS); windows != map.end()) {
        settings.stackedWindows = windows->second == WINDOWS_STACKED;
    }
    if (const auto open_windows = map.find(SETTINGS_KEY_OPEN_WINDOWS); open_windows != map.end()) {
        settings.openMaximized = open_windows->second == OPEN_WINDOWS_MAXIMIZED;
    }
    if (const auto background = map.find(SETTINGS_KEY_BACKGROUND); background != map.end()) {
        for (uint8_t i = 0; i < BACKGROUND_COUNT; i++) {
            if (background->second == BACKGROUND_NAMES[i]) {
                settings.background = static_cast<Background>(i);
            }
        }
    }
    return true;
}

LauncherSettings getDefault() {
    const auto windows = getWindowDefaults();
    return LauncherSettings {
        .systemBarsMode = SystemBarsMode::Auto,
        .portraitLayout = SystemBarsLayout::Split,
        .landscapeLayout = SystemBarsLayout::Side,
        .alignment = SystemBarsAlignment::Left,
        .stackedWindows = windows.stacked,
        .openMaximized = windows.openMaximized,
        .background = Background::Swell
    };
}

LauncherSettings loadOrGetDefault() {
    LauncherSettings settings;
    if (!load(settings)) {
        settings = getDefault();
    }
    return settings;
}

bool save(const LauncherSettings& settings) {
    std::map<std::string, std::string> map;
    map[SETTINGS_KEY_SYSTEM_BARS] = settings.systemBarsMode == SystemBarsMode::Custom ? SYSTEM_BARS_CUSTOM : SYSTEM_BARS_AUTO;
    map[SETTINGS_KEY_PORTRAIT_LAYOUT] = toString(settings.portraitLayout);
    map[SETTINGS_KEY_LANDSCAPE_LAYOUT] = toString(settings.landscapeLayout);
    map[SETTINGS_KEY_ALIGNMENT] = settings.alignment == SystemBarsAlignment::Right ? ALIGNMENT_RIGHT : ALIGNMENT_LEFT;
    map[SETTINGS_KEY_WINDOWS] = settings.stackedWindows ? WINDOWS_STACKED : WINDOWS_SINGLE;
    map[SETTINGS_KEY_OPEN_WINDOWS] = settings.openMaximized ? OPEN_WINDOWS_MAXIMIZED : OPEN_WINDOWS_FLOATING;
    map[SETTINGS_KEY_BACKGROUND] = BACKGROUND_NAMES[static_cast<uint8_t>(settings.background)];

    std::string settings_path;
    if (!getSettingsFilePath(settings_path)) {
        return false;
    }

    if (!file::findOrCreateParentDirectory(settings_path, 0755)) {
        return false;
    }

    return file::savePropertiesFile(settings_path, map);
}

WindowDefaults resolveWindowDefaults(WindowModeConfig mode, StackedWindowsConfig stackedWindows, const DisplayTraits& display) {
    WindowDefaults defaults = {
        .choosable = false,
        .stacked = false,
        .openMaximized = display.size > 0 && display.size <= MAX_MAXIMIZED_DISPLAY_SIZE
    };
    if (mode == WindowModeConfig::Stacked) {
        defaults.choosable = true;
        defaults.stacked = true;
        if (stackedWindows != StackedWindowsConfig::Default) {
            defaults.openMaximized = stackedWindows == StackedWindowsConfig::Maximized;
        }
    } else if (mode == WindowModeConfig::Auto) {
        const bool size_known = display.size > 0;
        defaults.choosable = display.hasExternalRam && !display.slowRefresh && display.shortestSide >= MIN_STACKED_SHORTEST_SIDE &&
            (!size_known || display.size >= MIN_STACKED_DISPLAY_SIZE);
        defaults.stacked = defaults.choosable && size_known;
    }
    return defaults;
}

static DisplayTraits getDisplayTraits() {
    DisplayTraits traits = { .size = DISPLAY_SIZE, .shortestSide = 0, .slowRefresh = false, .hasExternalRam = true };
#ifdef ESP_PLATFORM
    traits.hasExternalRam = memory_external_total() > 0;
#endif
    Device* display = nullptr;
    if (device_get_first_active_by_type(&DISPLAY_TYPE, &display) == ERROR_NONE) {
        traits.shortestSide = std::min(display_get_resolution_x(display), display_get_resolution_y(display));
        traits.slowRefresh = display_has_capability(display, DISPLAY_CAPABILITY_SLOW_REFRESH);
        device_put(display);
    }
    return traits;
}

WindowDefaults getWindowDefaults() {
    auto mode = WindowModeConfig::Auto;
    auto stacked_windows = StackedWindowsConfig::Default;
#if defined(CONFIG_TT_WINDOW_MODE_BASIC)
    mode = WindowModeConfig::Basic;
#elif defined(CONFIG_TT_WINDOW_MODE_STACKED)
    mode = WindowModeConfig::Stacked;
#endif
#if defined(CONFIG_TT_STACKED_WINDOWS_MAXIMIZED)
    stacked_windows = StackedWindowsConfig::Maximized;
#elif defined(CONFIG_TT_STACKED_WINDOWS_FLOATING)
    stacked_windows = StackedWindowsConfig::Floating;
#endif
    return resolveWindowDefaults(mode, stacked_windows, getDisplayTraits());
}

SystemBarsCapabilities getSystemBarsCapabilities() {
    SystemBarsCapabilities capabilities = { SystemBarsCapability::Any, SystemBarsCapability::Any };
#if defined(CONFIG_TT_SYSTEM_BARS_PORTRAIT_SPLIT)
    capabilities.portrait = SystemBarsCapability::Split;
#elif defined(CONFIG_TT_SYSTEM_BARS_PORTRAIT_SIDE)
    capabilities.portrait = SystemBarsCapability::Side;
#endif
#if defined(CONFIG_TT_SYSTEM_BARS_LANDSCAPE_SPLIT)
    capabilities.landscape = SystemBarsCapability::Split;
#elif defined(CONFIG_TT_SYSTEM_BARS_LANDSCAPE_SIDE)
    capabilities.landscape = SystemBarsCapability::Side;
#endif
    return capabilities;
}

SystemBarsLayout resolveSystemBarsLayout(const LauncherSettings& settings, const SystemBarsCapabilities& capabilities, int32_t width, int32_t height) {
    const bool landscape = width > height;
    const auto capability = landscape ? capabilities.landscape : capabilities.portrait;
    if (capability == SystemBarsCapability::Split) {
        return SystemBarsLayout::Split;
    }
    if (capability == SystemBarsCapability::Side) {
        return SystemBarsLayout::Side;
    }
    if (settings.systemBarsMode == SystemBarsMode::Custom) {
        return landscape ? settings.landscapeLayout : settings.portraitLayout;
    }
    return landscape ? SystemBarsLayout::Side : SystemBarsLayout::Split;
}

} // namespace tt::settings::launcher
