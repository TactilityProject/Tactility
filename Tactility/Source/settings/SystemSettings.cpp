#include <tactility/filesystem/file.h>
#include <Tactility/Mutex.h>
#include <Tactility/file/File.h>
#include <Tactility/file/PropertiesFile.h>
#include <Tactility/settings/Language.h>
#include <Tactility/settings/SystemSettings.h>

#include "Tactility/DeprecatedPaths.h"

#include <tactility/Memory.hpp>
#include <tactility/check.h>
#include <tactility/concurrent/mutex.h>
#include <tactility/log.h>

#include <tactility/string/Format.hpp>

namespace tt::settings {

constexpr auto* TAG = "SystemSettings";

constexpr auto* FILE_PATH_FORMAT = "%s/settings/system.properties";

struct CachedSettings {
    /** Guards the cache, and makes a load and save of updateSystemSettings() one step */
    ::Mutex mutex {};
    bool loaded = false;
    SystemSettings settings;

    CachedSettings() { mutex_construct(&mutex); }
    ~CachedSettings() { mutex_destruct(&mutex); }
};

static CachedSettings& cache() {
    static CachedSettings* instance = tt::newObject<CachedSettings>();
    check(instance != nullptr);
    return *instance;
}

/** @retval ERROR_NOT_FOUND there is no file. Any other error means that it can't be read. */
static error_t findSystemSettingsFile() {
    auto file_path = tt::string::format(FILE_PATH_FORMAT, getDataPath().c_str());
    return file_replace_recover(file_path.c_str());
}

static bool loadSystemSettingsFromFile(SystemSettings& properties) {
    auto file_path = tt::string::format(FILE_PATH_FORMAT, getDataPath().c_str());
    LOG_I(TAG, "System settings loading from %s", file_path.c_str());
    std::map<std::string, std::string> map;
    if (!file::loadPropertiesFile(file_path, map)) {
        return false;
    }

    auto language_entry = map.find("language");
    if (language_entry != map.end()) {
        if (!fromString(language_entry->second, properties.language)) {
            LOG_W(TAG, "Unknown language \"%s\" in %s", language_entry->second.c_str(), file_path.c_str());
            properties.language = Language::en_US;
        }
    } else {
        properties.language = Language::en_US;
    }

    auto time_format_entry = map.find("timeFormat24h");
    bool time_format_24h = time_format_entry == map.end() ? true : (time_format_entry->second == "true");
    properties.timeFormat24h = time_format_24h;

    // Load date format
    // Default to MM/DD/YYYY if missing (backward compat with older system.properties)
    auto date_format_entry = map.find("dateFormat");
    if (date_format_entry != map.end() && !date_format_entry->second.empty()) {
        properties.dateFormat = date_format_entry->second;
    } else {
        LOG_I(TAG, "dateFormat missing or empty, using default MM/DD/YYYY (likely from older system.properties)");
        properties.dateFormat = "MM/DD/YYYY";
    }

    LOG_I(TAG, "System settings loaded");
    return true;
}

static bool loadLocked(SystemSettings& properties) {
    auto& cached = cache();
    bool success = true;
    if (!cached.loaded) {
        const error_t error = findSystemSettingsFile();
        cached.loaded = error == ERROR_NONE && loadSystemSettingsFromFile(cached.settings);
        success = cached.loaded || error == ERROR_NOT_FOUND;
        if (!success) {
            LOG_E(TAG, "Failed to load");
        }
    }

    properties = cached.settings;
    return success;
}

static bool saveLocked(const SystemSettings& properties) {
    auto file_path = tt::string::format(FILE_PATH_FORMAT, getDataPath().c_str());
    std::map<std::string, std::string> map;
    map["language"] = toString(properties.language);
    map["timeFormat24h"] = properties.timeFormat24h ? "true" : "false";
    map["dateFormat"] = properties.dateFormat;

    if (!file::findOrCreateParentDirectory(file_path, 0755)) {
        LOG_E(TAG, "Failed to create parent dir for %s", file_path.c_str());
        return false;
    }

    if (!file::savePropertiesFile(file_path, map)) {
        LOG_E(TAG, "Failed to save %s", file_path.c_str());
        return false;
    }

    // Update local cache
    cache().settings = properties;
    cache().loaded = true;
    return true;
}

bool loadSystemSettings(SystemSettings& properties) {
    mutex_lock(&cache().mutex);
    const bool loaded = loadLocked(properties);
    mutex_unlock(&cache().mutex);
    return loaded;
}

bool saveSystemSettings(const SystemSettings& properties) {
    mutex_lock(&cache().mutex);
    const bool saved = saveLocked(properties);
    mutex_unlock(&cache().mutex);
    return saved;
}

bool updateSystemSettings(const std::function<bool(SystemSettings& properties)>& update) {
    mutex_lock(&cache().mutex);
    SystemSettings properties;
    const bool saved = loadLocked(properties) && update(properties) && saveLocked(properties);
    mutex_unlock(&cache().mutex);
    return saved;
}

}
