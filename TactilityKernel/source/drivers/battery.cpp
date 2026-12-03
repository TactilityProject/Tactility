// SPDX-License-Identifier: Apache-2.0
#include <tactility/drivers/battery.h>

#include <tactility/device.h>
#include <tactility/driver.h>
#include <tactility/log.h>

#define TAG "Battery"
#define GET_CONFIG(device) (static_cast<const BatteryConfig*>((device)->config))

extern "C" {

static error_t start(Device* device) {
    const auto* config = GET_CONFIG(device);
    if (config->ocv_capacity_points_length > 0 && !battery_curve_is_valid(config->ocv_capacity_points, config->ocv_capacity_points_length)) {
        LOG_E(TAG, "Invalid ocv-capacity-points");
        return ERROR_INVALID_ARGUMENT;
    }
    if (config->ocv_capacity_points_length == 0 &&
        (config->ocv_capacity_curve == nullptr ||
         !battery_curve_is_valid(config->ocv_capacity_curve->points, config->ocv_capacity_curve->points_length))) {
        LOG_E(TAG, "Invalid ocv-capacity-curve");
        return ERROR_INVALID_ARGUMENT;
    }
    return ERROR_NONE;
}

static error_t stop(Device*) {
    return ERROR_NONE;
}

error_t battery_get_capacity(Device* battery, int millivolt, int* out_capacity) {
    if (battery == nullptr) {
        *out_capacity = battery_curve_get_capacity(BATTERY_CURVE_LIPO_1S, millivolt);
        return ERROR_NONE;
    }

    if (!device_is_ready(battery)) {
        return ERROR_INVALID_STATE;
    }

    const auto* config = GET_CONFIG(battery);
    if (config->ocv_capacity_points_length > 0) {
        const BatteryCurve custom_curve = { config->ocv_capacity_points, config->ocv_capacity_points_length };
        *out_capacity = battery_curve_get_capacity(&custom_curve, millivolt);
    } else {
        *out_capacity = battery_curve_get_capacity(config->ocv_capacity_curve, millivolt);
    }
    return ERROR_NONE;
}

Driver battery_driver = {
    .name = "battery",
    .compatible = (const char*[]) { "simple-battery", nullptr },
    .start_device = start,
    .stop_device = stop,
    .probe = nullptr,
    .api = nullptr,
    .device_type = nullptr,
    .internal = nullptr
};

}
