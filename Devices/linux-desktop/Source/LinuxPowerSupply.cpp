// The battery of the host, from /sys/class/power_supply. Powering off shuts down the host in kiosk mode, and exits Tactility otherwise.

#include "LinuxDesktop.h"

#include <tactility/device.h>
#include <tactility/driver.h>
#include <tactility/drivers/power_supply.h>
#include <tactility/log.h>
#include <tactility/Memory.hpp>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <unistd.h>

namespace {

constexpr auto* TAG = "LinuxPowerSupply";
constexpr auto* POWER_SUPPLY_PATH = "/sys/class/power_supply";
constexpr size_t PATH_LENGTH = 256;

struct LinuxPowerSupplyInternal {
    /** The sysfs folder of the battery, empty when the host has none */
    char battery_path[PATH_LENGTH] = {};
};

#define GET_INTERNAL(device) (static_cast<LinuxPowerSupplyInternal*>(device_get_driver_data(device)))

bool read_line(const char* path, char* out, size_t out_size) {
    FILE* file = fopen(path, "r");
    if (file == nullptr) {
        return false;
    }
    const bool read = fgets(out, static_cast<int>(out_size), file) != nullptr;
    fclose(file);
    if (read) {
        out[strcspn(out, "\n")] = '\0';
    }
    return read;
}

bool read_attribute(Device* device, const char* name, char* out, size_t out_size) {
    const auto* internal = GET_INTERNAL(device);
    if (internal == nullptr || internal->battery_path[0] == '\0') {
        return false;
    }
    char path[PATH_LENGTH + 32];
    snprintf(path, sizeof(path), "%s/%s", internal->battery_path, name);
    return read_line(path, out, out_size);
}

bool read_number(Device* device, const char* name, long* out) {
    char text[32];
    if (!read_attribute(device, name, text, sizeof(text))) {
        return false;
    }
    *out = strtol(text, nullptr, 10);
    return true;
}

bool is_charging(Device* device) {
    char status[32];
    return read_attribute(device, "status", status, sizeof(status)) && strcmp(status, "Charging") == 0;
}

/** Finds the battery of the system. Batteries of peripherals (e.g. a mouse) have the scope "Device". */
void find_battery(char* battery_path) {
    battery_path[0] = '\0';
    DIR* directory = opendir(POWER_SUPPLY_PATH);
    if (directory == nullptr) {
        return;
    }
    while (const dirent* entry = readdir(directory)) {
        if (entry->d_name[0] == '.') {
            continue;
        }
        char path[PATH_LENGTH];
        char attribute_path[PATH_LENGTH + 32];
        char value[32];
        snprintf(path, sizeof(path), "%s/%s", POWER_SUPPLY_PATH, entry->d_name);
        snprintf(attribute_path, sizeof(attribute_path), "%s/type", path);
        if (!read_line(attribute_path, value, sizeof(value)) || strcmp(value, "Battery") != 0) {
            continue;
        }
        snprintf(attribute_path, sizeof(attribute_path), "%s/scope", path);
        if (read_line(attribute_path, value, sizeof(value)) && strcmp(value, "Device") == 0) {
            continue;
        }
        strcpy(battery_path, path);
        break;
    }
    closedir(directory);
}

/** Some fuel gauges have no capacity attribute, only the charge or energy that is left and the maximum */
bool read_capacity(Device* device, long* out) {
    if (read_number(device, "capacity", out)) {
        return true;
    }
    long now, full;
    if ((read_number(device, "charge_now", &now) && read_number(device, "charge_full", &full)) ||
        (read_number(device, "energy_now", &now) && read_number(device, "energy_full", &full))) {
        if (full > 0) {
            *out = std::clamp(now * 100 / full, 0L, 100L);
            return true;
        }
    }
    return false;
}

const char* attribute_of(PowerSupplyProperty property) {
    switch (property) {
        case POWER_SUPPLY_PROP_IS_CHARGING:
            return "status";
        case POWER_SUPPLY_PROP_CURRENT:
            return "current_now";
        case POWER_SUPPLY_PROP_VOLTAGE:
            return "voltage_now";
        default:
            return nullptr;
    }
}

bool supports_property(Device* device, PowerSupplyProperty property) {
    if (property == POWER_SUPPLY_PROP_CAPACITY) {
        long capacity;
        return read_capacity(device, &capacity);
    }
    const char* attribute = attribute_of(property);
    char value[32];
    return attribute != nullptr && read_attribute(device, attribute, value, sizeof(value));
}

error_t get_property(Device* device, PowerSupplyProperty property, PowerSupplyPropertyValue* out_value) {
    long value;
    switch (property) {
        case POWER_SUPPLY_PROP_IS_CHARGING:
            if (!supports_property(device, property)) {
                return ERROR_NOT_SUPPORTED;
            }
            out_value->int_value = is_charging(device) ? 1 : 0;
            return ERROR_NONE;
        case POWER_SUPPLY_PROP_CURRENT:
            // The sign of current_now differs between drivers
            if (!read_number(device, "current_now", &value)) {
                return ERROR_NOT_SUPPORTED;
            }
            value = labs(value) / 1000;
            out_value->int_value = static_cast<int>(is_charging(device) ? value : -value);
            return ERROR_NONE;
        case POWER_SUPPLY_PROP_VOLTAGE:
            if (!read_number(device, "voltage_now", &value)) {
                return ERROR_NOT_SUPPORTED;
            }
            out_value->int_value = static_cast<int>(value / 1000);
            return ERROR_NONE;
        case POWER_SUPPLY_PROP_CAPACITY:
            if (!read_capacity(device, &value)) {
                return ERROR_NOT_SUPPORTED;
            }
            out_value->int_value = static_cast<int>(value);
            return ERROR_NONE;
        default:
            return ERROR_NOT_SUPPORTED;
    }
}

bool supports_charge_control(Device*) { return false; }
bool is_allowed_to_charge(Device*) { return true; }
error_t set_allowed_to_charge(Device*, bool) { return ERROR_NOT_SUPPORTED; }
bool supports_quick_charge(Device*) { return false; }
bool is_quick_charge_enabled(Device*) { return false; }
error_t set_quick_charge_enabled(Device*, bool) { return ERROR_NOT_SUPPORTED; }
bool supports_power_off(Device*) { return true; }

error_t power_off(Device*) {
    return linux_desktop::requestPowerOff() ? ERROR_NONE : ERROR_RESOURCE;
}

error_t start(Device* device) {
    auto* internal = tt::newObject<LinuxPowerSupplyInternal>();
    if (internal == nullptr) {
        return ERROR_OUT_OF_MEMORY;
    }
    find_battery(internal->battery_path);
    if (internal->battery_path[0] != '\0') {
        LOG_I(TAG, "Battery: %s", internal->battery_path);
    }
    device_set_driver_data(device, internal);
    return ERROR_NONE;
}

error_t stop(Device* device) {
    auto* internal = GET_INTERNAL(device);
    device_set_driver_data(device, nullptr);
    tt::deleteObject(internal);
    return ERROR_NONE;
}

const PowerSupplyApi linux_power_supply_api = {
    .supports_property = supports_property,
    .get_property = get_property,
    .supports_charge_control = supports_charge_control,
    .is_allowed_to_charge = is_allowed_to_charge,
    .set_allowed_to_charge = set_allowed_to_charge,
    .supports_quick_charge = supports_quick_charge,
    .is_quick_charge_enabled = is_quick_charge_enabled,
    .set_quick_charge_enabled = set_quick_charge_enabled,
    .supports_power_off = supports_power_off,
    .power_off = power_off,
};

} // namespace

extern "C" {

Driver linux_power_supply_driver = {
    .name = "linux-power-supply",
    .compatible = (const char*[]) { "tactility,linux-power-supply", nullptr },
    .start_device = start,
    .stop_device = stop,
    .probe = nullptr,
    .api = &linux_power_supply_api,
    .device_type = &POWER_SUPPLY_TYPE,
    .internal = nullptr,
};

}
