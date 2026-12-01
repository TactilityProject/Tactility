#include <tactility/filesystem/fs.h>
#include <Tactility/settings/DisplaySettings.h>

#include <Tactility/file/File.h>
#include <Tactility/file/PropertiesFile.h>

#include <app/paths.h>

#include <tactility/concurrent/mutex.h>
#include <tactility/device.h>
#include <tactility/drivers/backlight.h>
#include <tactility/drivers/display.h>
#include <tactility/file_ops.h>
#include <tactility/log.h>

#include <algorithm>
#include <map>
#include <string>
#include <utility>

namespace tt::settings::display {

struct FileMutex {
    Mutex mutex {};
    FileMutex() { mutex_construct(&mutex); }
    ~FileMutex() { mutex_destruct(&mutex); }
};

// The settings app and the auto-rotate service both save, and a save must not overlap a load or another save
static FileMutex file_mutex;

struct BacklightSaveState {
    Mutex mutex {};
    uint8_t duty = 0;
    bool queued = false;

    BacklightSaveState() { mutex_construct(&mutex); }
    ~BacklightSaveState() { mutex_destruct(&mutex); }
};

static BacklightSaveState backlight_save_state;

static std::string getSettingsFilePath() {
    char path[256];
    if (app_paths_get_user_data_path("tactility.display", "display.properties", path, sizeof(path)) != ERROR_NONE) {
        return "";
    }
    return path;
}

constexpr auto* SETTINGS_KEY_ORIENTATION = "orientation";
constexpr auto* SETTINGS_KEY_GAMMA_CURVE = "gammaCurve";
constexpr auto* SETTINGS_KEY_BACKLIGHT_DUTY = "backlightDuty";
constexpr auto* SETTINGS_KEY_AUTO_ROTATE_ENABLED = "autoRotateEnabled";

// Uses the kernel display, so it also works while LVGL isn't running
static bool isOriginallyLandscape() {
    Device* display = nullptr;
    if (device_get_first_by_type(&DISPLAY_TYPE, &display) != ERROR_NONE) {
        return true;
    }
    const bool landscape = display_get_resolution_x(display) > display_get_resolution_y(display);
    device_put(display);
    return landscape;
}

static Orientation getDefaultOrientation() {
    return isOriginallyLandscape() ? Orientation::Landscape : Orientation::Portrait;
}

static std::string toString(Orientation orientation) {
    switch (orientation) {
        using enum Orientation;
        case Portrait:
            return "Portrait";
        case Landscape:
            return "Landscape";
        case PortraitFlipped:
            return "PortraitFlipped";
        case LandscapeFlipped:
            return "LandscapeFlipped";
        default:
            std::unreachable();
    }
}

static bool fromString(const std::string& str, Orientation& orientation) {
    if (str == "Portrait") {
        orientation = Orientation::Portrait;
        return true;
    } else if (str == "Landscape") {
        orientation = Orientation::Landscape;
        return true;
    } else if (str == "PortraitFlipped") {
        orientation = Orientation::PortraitFlipped;
        return true;
    } else if (str == "LandscapeFlipped") {
        orientation = Orientation::LandscapeFlipped;
        return true;
    } else {
        return false;
    }
}

enum class LoadResult {
    Loaded,
    /** There is no settings file */
    Missing,
    /** The settings file exists, but couldn't be read */
    Failed
};

/** Must be called with file_mutex held */
static LoadResult loadUnlocked(DisplaySettings& settings) {
    auto settings_path = getSettingsFilePath();
    if (!file_exists(settings_path.c_str())) {
        return LoadResult::Missing;
    }

    std::map<std::string, std::string> map;
    if (!file::loadPropertiesFile(settings_path, map)) {
        return LoadResult::Failed;
    }

    auto orientation_entry = map.find(SETTINGS_KEY_ORIENTATION);
    Orientation orientation;
    if (orientation_entry == map.end() || !fromString(orientation_entry->second, orientation)) {
        orientation = getDefaultOrientation();
    }

    auto gamma_entry = map.find(SETTINGS_KEY_GAMMA_CURVE);
    int gamma_curve = 0;
    if (gamma_entry != map.end()) {
        gamma_curve = atoi(gamma_entry->second.c_str());
    }

    auto backlight_duty_entry = map.find(SETTINGS_KEY_BACKLIGHT_DUTY);
    int backlight_duty = 200; // default
    if (backlight_duty_entry != map.end()) {
        backlight_duty = atoi(backlight_duty_entry->second.c_str());
        if (backlight_duty_entry->second != "0" && backlight_duty == 0) {
            backlight_duty = 200;
        }
    }

    bool auto_rotate_enabled = false;
    auto auto_rotate_enabled_entry = map.find(SETTINGS_KEY_AUTO_ROTATE_ENABLED);
    if (auto_rotate_enabled_entry != map.end()) {
        auto_rotate_enabled = (auto_rotate_enabled_entry->second == "1" || auto_rotate_enabled_entry->second == "true" || auto_rotate_enabled_entry->second == "True");
    }

    settings.orientation = orientation;
    settings.gammaCurve = gamma_curve;
    settings.backlightDuty = backlight_duty;
    settings.autoRotateEnabled = auto_rotate_enabled;

    return LoadResult::Loaded;
}

#ifdef ESP_PLATFORM
constexpr uint8_t DEFAULT_BACKLIGHT_DUTY = 200;
#else
// The screen of a computer has its own brightness setting
constexpr uint8_t DEFAULT_BACKLIGHT_DUTY = 255;
#endif

DisplaySettings getDefault() {
    return DisplaySettings {
        .orientation = getDefaultOrientation(),
        .gammaCurve = 1,
        .backlightDuty = DEFAULT_BACKLIGHT_DUTY,
        .autoRotateEnabled = false
    };
}

bool load(DisplaySettings& settings) {
    mutex_lock(&file_mutex.mutex);
    const bool loaded = loadUnlocked(settings) == LoadResult::Loaded;
    mutex_unlock(&file_mutex.mutex);
    return loaded;
}

DisplaySettings loadOrGetDefault() {
    DisplaySettings settings;
    if (!load(settings)) {
        settings = getDefault();
    }
    return settings;
}

/** Must be called with file_mutex held */
static bool saveUnlocked(const DisplaySettings& settings) {
    std::map<std::string, std::string> map;
    map[SETTINGS_KEY_BACKLIGHT_DUTY] = std::to_string(settings.backlightDuty);
    map[SETTINGS_KEY_GAMMA_CURVE] = std::to_string(settings.gammaCurve);
    map[SETTINGS_KEY_ORIENTATION] = toString(settings.orientation);
    map[SETTINGS_KEY_AUTO_ROTATE_ENABLED] = settings.autoRotateEnabled ? "1" : "0";
    auto settings_path = getSettingsFilePath();
    if (!file::findOrCreateParentDirectory(settings_path, 0755)) {
        return false;
    }
    return file::savePropertiesFile(settings_path, map);
}

bool save(const DisplaySettings& settings) {
    mutex_lock(&file_mutex.mutex);
    const bool saved = saveUnlocked(settings);
    mutex_unlock(&file_mutex.mutex);
    return saved;
}

/** Must be called with file_mutex held */
static bool loadForPartialSaveUnlocked(DisplaySettings& settings) {
    switch (loadUnlocked(settings)) {
        case LoadResult::Loaded:
            return true;
        case LoadResult::Missing:
            settings = getDefault();
            return true;
        case LoadResult::Failed:
            // Saving defaults would replace the other settings of a file that is only temporarily unreadable
            return false;
    }
    return false;
}

bool saveOrientation(Orientation orientation) {
    mutex_lock(&file_mutex.mutex);
    DisplaySettings settings;
    if (!loadForPartialSaveUnlocked(settings)) {
        mutex_unlock(&file_mutex.mutex);
        return false;
    }
    settings.orientation = orientation;
    const bool saved = saveUnlocked(settings);
    mutex_unlock(&file_mutex.mutex);
    return saved;
}

bool saveOrientationAndAutoRotate(Orientation orientation, bool autoRotateEnabled) {
    mutex_lock(&file_mutex.mutex);
    DisplaySettings settings;
    if (!loadForPartialSaveUnlocked(settings)) {
        mutex_unlock(&file_mutex.mutex);
        return false;
    }
    settings.orientation = orientation;
    settings.autoRotateEnabled = autoRotateEnabled;
    const bool saved = saveUnlocked(settings);
    mutex_unlock(&file_mutex.mutex);
    return saved;
}

bool saveBacklightDuty(uint8_t duty) {
    mutex_lock(&file_mutex.mutex);
    DisplaySettings settings;
    if (!loadForPartialSaveUnlocked(settings)) {
        mutex_unlock(&file_mutex.mutex);
        return false;
    }
    settings.backlightDuty = duty;
    const bool saved = saveUnlocked(settings);
    mutex_unlock(&file_mutex.mutex);
    return saved;
}

static void saveLatestBacklightDuty(void*) {
    for (;;) {
        mutex_lock(&backlight_save_state.mutex);
        const uint8_t duty = backlight_save_state.duty;
        mutex_unlock(&backlight_save_state.mutex);

        if (!saveBacklightDuty(duty)) {
            LOG_E("DisplaySettings", "Failed to save brightness");
        }

        mutex_lock(&backlight_save_state.mutex);
        if (backlight_save_state.duty == duty) {
            backlight_save_state.queued = false;
            mutex_unlock(&backlight_save_state.mutex);
            return;
        }
        mutex_unlock(&backlight_save_state.mutex);
    }
}

bool queueSaveBacklightDuty(uint8_t duty) {
    mutex_lock(&backlight_save_state.mutex);
    backlight_save_state.duty = duty;
    if (backlight_save_state.queued) {
        mutex_unlock(&backlight_save_state.mutex);
        return true;
    }

    backlight_save_state.queued = true;
    const error_t result = file_ops_queue(saveLatestBacklightDuty, nullptr, nullptr);
    if (result != ERROR_NONE) {
        backlight_save_state.queued = false;
    }
    mutex_unlock(&backlight_save_state.mutex);
    return result == ERROR_NONE;
}

Device* getBacklight() {
    Device* display = nullptr;
    if (device_get_first_by_type(&DISPLAY_TYPE, &display) != ERROR_NONE) {
        return nullptr;
    }
    // Boards not yet migrated to the kernel display driver register a placeholder device (so the
    // devicetree node resolves) with a NULL api - nothing for display_get_backlight() to act on.
    if (device_get_driver(display)->api == nullptr) {
        device_put(display);
        return nullptr;
    }
    Device* backlight = nullptr;
    display_get_backlight(display, &backlight);
    device_put(display);
    return backlight;
}

bool backlightSupportsBrightness(Device* backlight) {
    return !(backlight_get_min_brightness(backlight) == 0 && backlight_get_max_brightness(backlight) == 1);
}

int32_t backlightPercentToBrightness(Device* backlight, int32_t percent) {
    const int32_t min = backlight_get_min_brightness(backlight);
    const int32_t range = backlight_get_max_brightness(backlight) - min;
    const int32_t brightness = min + (std::clamp<int32_t>(percent, BACKLIGHT_MIN_PERCENT, 100) * range + 50) / 100;
    // A brightness of 0 turns the backlight off
    return brightness < 1 ? 1 : brightness;
}

int32_t backlightBrightnessToPercent(Device* backlight, int32_t brightness) {
    // A backlight with few levels can't map a level back to the exact percentage, so the slider step of the level is used
    for (int32_t percent = BACKLIGHT_MIN_PERCENT; percent <= 100; percent += BACKLIGHT_STEP_PERCENT) {
        if (backlightPercentToBrightness(backlight, percent) == brightness) {
            return percent;
        }
    }
    const int32_t min = backlight_get_min_brightness(backlight);
    const int32_t range = backlight_get_max_brightness(backlight) - min;
    // A saved brightness can be out of range, e.g. when it was saved for another backlight driver
    const int32_t clamped = std::clamp(brightness, min, min + range);
    return range > 0 ? std::max(((clamped - min) * 100 + range / 2) / range, BACKLIGHT_MIN_PERCENT) : 100;
}

lv_display_rotation_t toLvglDisplayRotation(Orientation orientation) {
    if (isOriginallyLandscape()) {
        // Landscape display
        switch (orientation) {
            case Orientation::Landscape:
                return LV_DISPLAY_ROTATION_0;
            case Orientation::Portrait:
                return LV_DISPLAY_ROTATION_90;
            case Orientation::LandscapeFlipped:
                return LV_DISPLAY_ROTATION_180;
            case Orientation::PortraitFlipped:
                return LV_DISPLAY_ROTATION_270;
            default:
                return LV_DISPLAY_ROTATION_0;
        }
    } else {
        // Portrait display
        switch (orientation) {
            case Orientation::Landscape:
                return LV_DISPLAY_ROTATION_90;
            case Orientation::Portrait:
                return LV_DISPLAY_ROTATION_0;
            case Orientation::LandscapeFlipped:
                return LV_DISPLAY_ROTATION_270;
            case Orientation::PortraitFlipped:
                return LV_DISPLAY_ROTATION_180;
            default:
                return LV_DISPLAY_ROTATION_0;
        }
    }
}

Orientation fromLvglDisplayRotation(lv_display_rotation_t rotation) {
    if (isOriginallyLandscape()) {
        switch (rotation) {
            case LV_DISPLAY_ROTATION_0:
                return Orientation::Landscape;
            case LV_DISPLAY_ROTATION_90:
                return Orientation::Portrait;
            case LV_DISPLAY_ROTATION_180:
                return Orientation::LandscapeFlipped;
            case LV_DISPLAY_ROTATION_270:
                return Orientation::PortraitFlipped;
            default:
                return Orientation::Landscape;
        }
    } else {
        switch (rotation) {
            case LV_DISPLAY_ROTATION_0:
                return Orientation::Portrait;
            case LV_DISPLAY_ROTATION_90:
                return Orientation::Landscape;
            case LV_DISPLAY_ROTATION_180:
                return Orientation::PortraitFlipped;
            case LV_DISPLAY_ROTATION_270:
                return Orientation::LandscapeFlipped;
            default:
                return Orientation::Landscape;
        }
    }
}

} // namespace
