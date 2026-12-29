#include <tactility/properties_file.h>
#include <Tactility/settings/PowerSettings.h>

#include <Tactility/file/File.h>
#include <Tactility/file/PropertiesFile.h>

#include <tactility/OwnedMutex.hpp>
#include <tactility/concurrent/mutex.h>
#include <tactility/drivers/power_supply.h>
#include <tactility/log.h>
#include <tactility/paths.h>

#include <map>
#include <string>

namespace tt::settings::power {

namespace {

constexpr auto* TAG = "PowerSettings";
constexpr auto* SETTINGS_KEY_SUFFIX_CHARGE_ENABLED = ".chargeEnabled";
constexpr auto* SETTINGS_KEY_SUFFIX_QUICK_CHARGE_ENABLED = ".quickChargeEnabled";
constexpr auto* SETTINGS_KEY_SUFFIX_POWER_OUTPUT_ENABLED = ".powerOutputEnabled";

// Saves read, change and write the whole file, so concurrent saves could overwrite each other's keys
static tt::OwnedMutex file_mutex;

enum class LoadResult {
    Loaded,
    Missing,
    Error,
};

bool getSettingsFilePath(std::string& outPath) {
    char root[128];
    if (paths_get_data_path(root, sizeof(root)) != ERROR_NONE) {
        return false;
    }
    outPath = std::string(root) + "/settings/power.properties";
    return true;
}

/** Loads the properties. Missing is distinct from a read error so a save never replaces an unreadable file. */
LoadResult loadProperties(std::string& path, std::map<std::string, std::string>& properties) {
    if (!getSettingsFilePath(path)) {
        return LoadResult::Error;
    }
    if (!properties_file_exists(path.c_str())) {
        return LoadResult::Missing;
    }
    if (!file::loadPropertiesFile(path, properties)) {
        LOG_W(TAG, "Failed to read %s", path.c_str());
        return LoadResult::Error;
    }
    return LoadResult::Loaded;
}

bool readBool(const std::map<std::string, std::string>& properties, const std::string& key, bool& value) {
    const auto entry = properties.find(key);
    if (entry == properties.end()) {
        return false;
    }
    if (entry->second == "1" || entry->second == "true" || entry->second == "True") {
        value = true;
        return true;
    }
    if (entry->second == "0" || entry->second == "false" || entry->second == "False") {
        value = false;
        return true;
    }
    return false;
}

std::string deviceKey(const Device* device, const char* suffix) {
    return std::string(device->name) + suffix;
}

bool saveProperty(Device* device, const char* suffix, bool enabled) {
    if (device == nullptr) {
        return false;
    }

    std::string path;
    std::map<std::string, std::string> properties;
    mutex_lock(&file_mutex.handle);
    const LoadResult result = loadProperties(path, properties);
    if (result == LoadResult::Error) {
        mutex_unlock(&file_mutex.handle);
        return false;
    }
    properties[deviceKey(device, suffix)] = enabled ? "1" : "0";
    const bool saved = file::findOrCreateParentDirectory(path, 0755) &&
                       file::savePropertiesFile(path, properties);
    mutex_unlock(&file_mutex.handle);
    if (!saved) {
        LOG_W(TAG, "Failed to save %s", path.c_str());
    }
    return saved;
}

} // namespace

bool saveChargeEnabled(Device* device, bool enabled) {
    if (device == nullptr || !power_supply_supports_charge_control(device)) {
        return false;
    }
    return saveProperty(device, SETTINGS_KEY_SUFFIX_CHARGE_ENABLED, enabled);
}

bool saveQuickChargeEnabled(Device* device, bool enabled) {
    if (device == nullptr || !power_supply_supports_quick_charge(device)) {
        return false;
    }
    return saveProperty(device, SETTINGS_KEY_SUFFIX_QUICK_CHARGE_ENABLED, enabled);
}

bool savePowerOutputEnabled(Device* device, bool enabled) {
    if (device == nullptr || !power_supply_supports_power_output(device)) {
        return false;
    }
    return saveProperty(device, SETTINGS_KEY_SUFFIX_POWER_OUTPUT_ENABLED, enabled);
}

void applyCharging() {
    std::string path;
    std::map<std::string, std::string> saved;
    mutex_lock(&file_mutex.handle);
    const LoadResult result = loadProperties(path, saved);
    mutex_unlock(&file_mutex.handle);
    if (result != LoadResult::Loaded) {
        return;
    }

    device_for_each_of_type(&POWER_SUPPLY_TYPE, &saved, [](Device* device, void* context) -> bool {
        const auto& properties = *static_cast<const std::map<std::string, std::string>*>(context);

        bool enabled = false;
        if (power_supply_supports_charge_control(device) &&
            readBool(properties, deviceKey(device, SETTINGS_KEY_SUFFIX_CHARGE_ENABLED), enabled)) {
            if (power_supply_set_allowed_to_charge(device, enabled) != ERROR_NONE) {
                LOG_W(TAG, "Failed to restore charging state of %s", device->name);
            }
        }
        if (power_supply_supports_quick_charge(device) &&
            readBool(properties, deviceKey(device, SETTINGS_KEY_SUFFIX_QUICK_CHARGE_ENABLED), enabled)) {
            if (power_supply_set_quick_charge_enabled(device, enabled) != ERROR_NONE) {
                LOG_W(TAG, "Failed to restore quick charge state of %s", device->name);
            }
        }
        return true;
    });
}

bool hasPowerOutputChange() {
    std::string path;
    std::map<std::string, std::string> saved;
    mutex_lock(&file_mutex.handle);
    const LoadResult result = loadProperties(path, saved);
    mutex_unlock(&file_mutex.handle);
    if (result != LoadResult::Loaded) {
        return false;
    }

    struct Context {
        const std::map<std::string, std::string>* properties;
        bool changed;
    } context { &saved, false };

    device_for_each_of_type(&POWER_SUPPLY_TYPE, &context, [](Device* device, void* opaque) -> bool {
        auto* context = static_cast<Context*>(opaque);
        bool enabled = false;
        if (power_supply_supports_power_output(device) &&
            readBool(*context->properties, deviceKey(device, SETTINGS_KEY_SUFFIX_POWER_OUTPUT_ENABLED), enabled)) {
            if (power_supply_is_power_output_enabled(device) != enabled) {
                context->changed = true;
            }
        }
        return true;
    });
    return context.changed;
}

void applyPowerOutput() {
    std::string path;
    std::map<std::string, std::string> saved;
    mutex_lock(&file_mutex.handle);
    const LoadResult result = loadProperties(path, saved);
    mutex_unlock(&file_mutex.handle);
    if (result != LoadResult::Loaded) {
        return;
    }

    device_for_each_of_type(&POWER_SUPPLY_TYPE, &saved, [](Device* device, void* context) -> bool {
        const auto& properties = *static_cast<const std::map<std::string, std::string>*>(context);
        bool enabled = false;
        if (power_supply_supports_power_output(device) &&
            readBool(properties, deviceKey(device, SETTINGS_KEY_SUFFIX_POWER_OUTPUT_ENABLED), enabled)) {
            if (power_supply_is_power_output_enabled(device) != enabled &&
                power_supply_set_power_output_enabled(device, enabled) != ERROR_NONE) {
                LOG_W(TAG, "Failed to restore power output state of %s", device->name);
            }
        }
        return true;
    });
}

} // namespace tt::settings::power
