// SPDX-License-Identifier: Apache-2.0
#include "cl32_detect.h"

#include "cl32_v2_keyboard.h"
#include "cl32_v3_fuel_gauge.h"
#include "cl32_v3_keyboard.h"
#include "cl32_v3.h"

#include <tactility/device.h>
#include <tactility/device_event.h>
#include <tactility/drivers/i2c_controller.h>
#include <tactility/log.h>

#include <cstring>

#include <initializer_list>

constexpr auto* TAG = "cl32-detect";

// Revision 2 and 3 boards are both plain tca8418 keyboards with different physical key layouts.
// Revision 3 boards also have a fuel gauge.
static Cl32HardwareRevision cl32_revision = Cl32HardwareRevision::Unknown;

// The probe-once latch for on_i2c0_started(). File-scope (not function-local) so
// cl32_teardown_devices() can reset it for a later start/probe cycle.
static bool did_probe = false;

static Cl32HardwareRevision cl32_detect(Device* i2c0) {
    if (i2c_controller_has_device_at_address(i2c0, CL32_V3_FUEL_GAUGE_I2C_ADDRESS, CL32_V3_TIMEOUT) == ERROR_NONE) {
        LOG_I(TAG, "Detected V3 hardware by MAX17048G fuel gauge presence");
        return Cl32HardwareRevision::Revision3;
    }

    LOG_I(TAG, "No fuel gauge detected, assuming revision 2 hardware");
    return Cl32HardwareRevision::Revision2;
}

// Fires for every device's start/stop in the system.
static void on_i2c0_started(const void*, const void* data, size_t, void*) {
    const auto& [device, event] = *static_cast<const DeviceEventInfo*>(data);
    if (did_probe || event != DEVICE_EVENT_STARTED || strcmp(device->name, "i2c0") != 0) {
        return;
    }
    did_probe = true;

    cl32_revision = cl32_detect(device);

    switch (cl32_revision) {
        case Cl32HardwareRevision::Revision2:
            cl32_create_keyboard(device);
            break;
        case Cl32HardwareRevision::Revision3:
            cl32_v3_create_keyboard(device);
            // Only revision 3 boards have the chip, which is also how the revision is detected
            cl32_v3_create_fuel_gauge(device);
            break;
        default:
            LOG_W(TAG, "Unknown/unsupported hardware revision");
            break;
    }
}

Cl32HardwareRevision cl32_hardware_revision() {
    return cl32_revision;
}

error_t cl32_teardown_devices() {
    // The keyboards bind the shared ti,tca8418 driver (owned by tca8418-module), so they don't block
    // this module's driver destruction. They are torn down so a later start can recreate them.
    for (const error_t error : { cl32_destroy_keyboard(), cl32_v3_destroy_keyboard(), cl32_v3_destroy_fuel_gauge() }) {
        if (error != ERROR_NONE) {
            return error;
        }
    }

    did_probe = false;
    return ERROR_NONE;
}

static EventSubscription* device_subscription = nullptr;

error_t cl32_power_detect_start() {
    return event_subscribe_callback(device_event_channel(), nullptr, on_i2c0_started, nullptr, &device_subscription);
}

void cl32_power_detect_stop() {
    // The module stops again when a teardown failed
    if (device_subscription != nullptr) {
        event_unsubscribe(device_subscription);
        device_subscription = nullptr;
    }
}
