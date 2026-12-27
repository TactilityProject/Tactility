#include <tactility/properties_file.h>
#include <Tactility/settings/PowerSettings.h>

#include <Tactility/file/File.h>
#include <Tactility/file/PropertiesFile.h>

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

bool getSettingsFilePath(std::string& outPath) {
    char root[128];
    if (paths_get_data_path(root, sizeof(root)) != ERROR_NONE) {
        return false;
    }
    outPath = std::string(root) + "/settings/power.properties";
    return true;
}

bool loadProperties(std::map<std::string, std::string>& properties) {
    std::string settings_path;
    if (!getSettingsFilePath(settings_path) || !properties_file_exists(settings_path.c_str())) {
        return false;
    }
    return file::loadPropertiesFile(settings_path, properties);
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

} // namespace

bool saveDevice(Device* device) {
    if (device == nullptr) {
        return false;
    }

    std::map<std::string, std::string> properties;
    loadProperties(properties);

    bool any = false;
    if (power_supply_supports_charge_control(device)) {
        properties[deviceKey(device, SETTINGS_KEY_SUFFIX_CHARGE_ENABLED)] =
            power_supply_is_allowed_to_charge(device) ? "1" : "0";
        any = true;
    }
    if (power_supply_supports_quick_charge(device)) {
        properties[deviceKey(device, SETTINGS_KEY_SUFFIX_QUICK_CHARGE_ENABLED)] =
            power_supply_is_quick_charge_enabled(device) ? "1" : "0";
        any = true;
    }
    if (power_supply_supports_power_output(device)) {
        properties[deviceKey(device, SETTINGS_KEY_SUFFIX_POWER_OUTPUT_ENABLED)] =
            power_supply_is_power_output_enabled(device) ? "1" : "0";
        any = true;
    }
    if (!any) {
        return false;
    }

    std::string settings_path;
    if (!getSettingsFilePath(settings_path)) {
        return false;
    }
    if (!file::findOrCreateParentDirectory(settings_path, 0755)) {
        LOG_W(TAG, "Failed to create parent directory for %s", settings_path.c_str());
        return false;
    }
    return file::savePropertiesFile(settings_path, properties);
}

void applyAll() {
    std::map<std::string, std::string> properties;
    if (!loadProperties(properties)) {
        return;
    }

    device_for_each_of_type(&POWER_SUPPLY_TYPE, &properties, [](Device* device, void* context) -> bool {
        const auto& saved = *static_cast<const std::map<std::string, std::string>*>(context);

        bool enabled = false;
        if (power_supply_supports_charge_control(device) &&
            readBool(saved, deviceKey(device, SETTINGS_KEY_SUFFIX_CHARGE_ENABLED), enabled)) {
            if (power_supply_set_allowed_to_charge(device, enabled) != ERROR_NONE) {
                LOG_W(TAG, "Failed to restore charging state of %s", device->name);
            }
        }
        if (power_supply_supports_quick_charge(device) &&
            readBool(saved, deviceKey(device, SETTINGS_KEY_SUFFIX_QUICK_CHARGE_ENABLED), enabled)) {
            if (power_supply_set_quick_charge_enabled(device, enabled) != ERROR_NONE) {
                LOG_W(TAG, "Failed to restore quick charge state of %s", device->name);
            }
        }
        if (power_supply_supports_power_output(device) &&
            readBool(saved, deviceKey(device, SETTINGS_KEY_SUFFIX_POWER_OUTPUT_ENABLED), enabled)) {
            if (power_supply_set_power_output_enabled(device, enabled) != ERROR_NONE) {
                LOG_W(TAG, "Failed to restore power output state of %s", device->name);
            }
        }
        return true;
    });
}

} // namespace tt::settings::power
