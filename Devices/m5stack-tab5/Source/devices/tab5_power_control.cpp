// SPDX-License-Identifier: Apache-2.0
#include "tab5_power_control.h"

#include <tactility/device.h>
#include <tactility/driver.h>
#include <tactility/drivers/gpio.h>
#include <tactility/drivers/gpio_controller.h>
#include <tactility/drivers/power_controller.h>
#include <tactility/drivers/power_supply.h>
#include <tactility/log.h>
#include <tactility/module.h>

#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include <cstdlib>

#define TAG "Tab5PowerControl"

// GPIO expander 1 (0x44) pins - see the pinout table in Configuration.cpp. Only these four are
// this driver's concern; the rest (WLAN enable, nCHG_QC_EN's boot default, charge state LED)
// stay owned by Configuration.cpp's initExpander1().
static constexpr int GPIO_EXP1_PIN_USB_A_5V_ENABLE = 3;      // HIGH = USB-A 5V boost enabled
static constexpr int GPIO_EXP1_PIN_DEVICE_POWER = 4;         // PWROFF_PULSE
static constexpr int GPIO_EXP1_PIN_IP2326_NCHG_QC_EN = 5;    // active-low: LOW = quick charge enabled
static constexpr int GPIO_EXP1_PIN_IP2326_CHG_EN = 7;        // HIGH = charging enabled

struct Tab5PowerControlInternal {
    bool charging_allowed;
    bool quick_charge_enabled;
    bool power_output_enabled;
    GpioDescriptor* usb_a_5v_pin;
    Device* power_controller_device;
};

// region PowerSupplyApi

// No battery metrics here - see ina226-module's power-supply device for voltage/capacity.
static bool ps_supports_property(Device*, PowerSupplyProperty) {
    return false;
}

static error_t ps_get_property(Device*, PowerSupplyProperty, PowerSupplyPropertyValue*) {
    return ERROR_NOT_SUPPORTED;
}

static bool ps_supports_charge_control(Device*) {
    return true;
}

static bool ps_is_allowed_to_charge(Device* device) {
    auto* internal = static_cast<Tab5PowerControlInternal*>(device_get_driver_data(device));
    return internal->charging_allowed;
}

static error_t ps_set_allowed_to_charge(Device* device, bool allowed) {
    auto* internal = static_cast<Tab5PowerControlInternal*>(device_get_driver_data(device));
    auto* io_expander1 = device_get_parent(device);

    auto* pin = gpio_descriptor_acquire(io_expander1, GPIO_EXP1_PIN_IP2326_CHG_EN, GPIO_FLAG_DIRECTION_OUTPUT, GPIO_OWNER_GPIO);
    if (pin == nullptr) {
        LOG_W(TAG, "Failed to acquire CHG_EN pin");
        return ERROR_RESOURCE;
    }
    auto error = gpio_descriptor_set_level(pin, allowed);
    gpio_descriptor_release(pin);
    if (error != ERROR_NONE) {
        LOG_W(TAG, "Failed to set CHG_EN pin");
        return error;
    }

    internal->charging_allowed = allowed;
    return ERROR_NONE;
}

static bool ps_supports_quick_charge(Device*) {
    return true;
}

static bool ps_is_quick_charge_enabled(Device* device) {
    auto* internal = static_cast<Tab5PowerControlInternal*>(device_get_driver_data(device));
    return internal->quick_charge_enabled;
}

static error_t ps_set_quick_charge_enabled(Device* device, bool enabled) {
    auto* internal = static_cast<Tab5PowerControlInternal*>(device_get_driver_data(device));
    auto* io_expander1 = device_get_parent(device);

    auto* pin = gpio_descriptor_acquire(io_expander1, GPIO_EXP1_PIN_IP2326_NCHG_QC_EN, GPIO_FLAG_DIRECTION_OUTPUT, GPIO_OWNER_GPIO);
    if (pin == nullptr) {
        LOG_W(TAG, "Failed to acquire nCHG_QC_EN pin");
        return ERROR_RESOURCE;
    }
    auto error = gpio_descriptor_set_level(pin, !enabled); // active-low
    gpio_descriptor_release(pin);
    if (error != ERROR_NONE) {
        LOG_W(TAG, "Failed to set nCHG_QC_EN pin");
        return error;
    }

    internal->quick_charge_enabled = enabled;
    return ERROR_NONE;
}

static bool ps_supports_power_output(Device* device) {
    auto* internal = static_cast<Tab5PowerControlInternal*>(device_get_driver_data(device));
    return internal->usb_a_5v_pin != nullptr;
}

static bool ps_is_power_output_enabled(Device* device) {
    auto* internal = static_cast<Tab5PowerControlInternal*>(device_get_driver_data(device));
    return internal->power_output_enabled;
}

static error_t ps_set_power_output_enabled(Device* device, bool enabled) {
    auto* internal = static_cast<Tab5PowerControlInternal*>(device_get_driver_data(device));
    if (internal->usb_a_5v_pin == nullptr) {
        return ERROR_NOT_SUPPORTED;
    }
    const error_t error = gpio_descriptor_set_level(internal->usb_a_5v_pin, enabled);
    if (error == ERROR_NONE) {
        internal->power_output_enabled = enabled;
    }
    return error;
}

static constexpr PowerSupplyApi TAB5_POWER_CONTROL_API = {
    .supports_property = ps_supports_property,
    .get_property = ps_get_property,
    .supports_charge_control = ps_supports_charge_control,
    .is_allowed_to_charge = ps_is_allowed_to_charge,
    .set_allowed_to_charge = ps_set_allowed_to_charge,
    .supports_quick_charge = ps_supports_quick_charge,
    .is_quick_charge_enabled = ps_is_quick_charge_enabled,
    .set_quick_charge_enabled = ps_set_quick_charge_enabled,
    .supports_power_output = ps_supports_power_output,
    .is_power_output_enabled = ps_is_power_output_enabled,
    .set_power_output_enabled = ps_set_power_output_enabled,
};

// endregion

// region PowerControllerApi (power-controller child device)

static bool pc_supports(Device*, PowerAction action) {
    return action == POWER_ACTION_POWER_OFF;
}

static error_t pc_request(Device* device, PowerAction action, uint32_t) {
    if (action != POWER_ACTION_POWER_OFF) {
        return ERROR_NOT_SUPPORTED;
    }
    // The parent of this child is the tab5-power-control device, whose parent is io_expander1
    auto* io_expander1 = device_get_parent(device_get_parent(device));
    auto* pin = gpio_descriptor_acquire(io_expander1, GPIO_EXP1_PIN_DEVICE_POWER, GPIO_FLAG_DIRECTION_OUTPUT, GPIO_OWNER_GPIO);
    if (pin == nullptr) {
        LOG_E(TAG, "Failed to acquire DEVICE_POWER pin");
        return ERROR_RESOURCE;
    }
    for (int i = 0; i < 3; i++) {
        gpio_descriptor_set_level(pin, true);
        vTaskDelay(pdMS_TO_TICKS(100));
        gpio_descriptor_set_level(pin, false);
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    gpio_descriptor_release(pin);
    return ERROR_NONE;
}

static constexpr PowerControllerApi TAB5_POWER_CONTROLLER_API = {
    .supports = pc_supports,
    .request = pc_request,
    .get_wake_sources = nullptr,
    .get_wake_cause = nullptr,
};

// Registered in module.cpp so driver_bind() has a valid ->internal, but never matched against a
// devicetree node: tab5_power_control_driver wires it up directly by pointer.
Driver tab5_power_controller_driver = {
    .name = "tab5-power-controller",
    .compatible = (const char*[]) { "tab5-power-controller", nullptr },
    .start_device = nullptr,
    .stop_device = nullptr,
    .probe = nullptr,
    .api = &TAB5_POWER_CONTROLLER_API,
    .device_type = &POWER_CONTROLLER_TYPE,
    .internal = nullptr
};

// endregion

// region Driver lifecycle

static error_t start(Device* device) {
    auto* internal = static_cast<Tab5PowerControlInternal*>(malloc(sizeof(Tab5PowerControlInternal)));
    if (internal == nullptr) {
        return ERROR_OUT_OF_MEMORY;
    }
    internal->charging_allowed = false;
    internal->quick_charge_enabled = false;
    internal->power_output_enabled = false;
    internal->usb_a_5v_pin = nullptr;
    internal->power_controller_device = nullptr;
    device_set_driver_data(device, internal);

    auto* io_expander1 = device_get_parent(device);

    // The USB-A 5V boost defaults to on (host power) but can be switched off through the power
    // supply API while the port acts as a USB device, so it can't stay a gpio-hog.
    internal->usb_a_5v_pin = gpio_descriptor_acquire(io_expander1, GPIO_EXP1_PIN_USB_A_5V_ENABLE, GPIO_FLAG_DIRECTION_OUTPUT, GPIO_OWNER_GPIO);
    if (internal->usb_a_5v_pin != nullptr) {
        if (gpio_descriptor_set_level(internal->usb_a_5v_pin, true) == ERROR_NONE) {
            internal->power_output_enabled = true;
        } else {
            LOG_W(TAG, "Failed to enable USB-A 5V by default");
        }
    } else {
        LOG_W(TAG, "Failed to acquire USB-A 5V pin");
    }

    // DEVICE_POWER (PWROFF_PULSE) is only ever pulsed on demand (see pc_request) - configure it
    // as an idle-low output up front so it's in a known state (previously done by Configuration.cpp's
    // initExpander1(), now owned here - see that function's comment for why it no longer touches it).
    auto* device_power_pin = gpio_descriptor_acquire(io_expander1, GPIO_EXP1_PIN_DEVICE_POWER, GPIO_FLAG_DIRECTION_OUTPUT, GPIO_OWNER_GPIO);
    if (device_power_pin != nullptr) {
        gpio_descriptor_set_level(device_power_pin, false);
        gpio_descriptor_release(device_power_pin);
    } else {
        LOG_W(TAG, "Failed to acquire DEVICE_POWER pin at start");
    }

    // Quick charge off by default, matching the deprecated HAL's boot-time default (set via
    // initExpander1(), now owned here for the same reason as above).
    if (ps_set_quick_charge_enabled(device, false) != ERROR_NONE) {
        LOG_W(TAG, "Failed to set default quick-charge state");
    }

    // Enable charging by default, matching the deprecated HAL's Tab5Power constructor.
    if (ps_set_allowed_to_charge(device, true) != ERROR_NONE) {
        LOG_W(TAG, "Failed to enable charging by default");
    }

    error_t error = device_create_child(device, "tab5-power-controller", &tab5_power_controller_driver, &internal->power_controller_device);
    if (error != ERROR_NONE) {
        if (internal->usb_a_5v_pin != nullptr) {
            gpio_descriptor_release(internal->usb_a_5v_pin);
        }
        device_set_driver_data(device, nullptr);
        free(internal);
        return error;
    }

    return ERROR_NONE;
}

static error_t stop(Device* device) {
    auto* internal = static_cast<Tab5PowerControlInternal*>(device_get_driver_data(device));
    const error_t error = device_destroy_child(&internal->power_controller_device);
    if (error != ERROR_NONE) {
        return error;
    }
    if (internal->usb_a_5v_pin != nullptr) {
        gpio_descriptor_release(internal->usb_a_5v_pin);
        internal->usb_a_5v_pin = nullptr;
    }
    free(internal);
    device_set_driver_data(device, nullptr);
    return ERROR_NONE;
}

// endregion

// Defined in module.cpp - this driver is registered directly by m5stack-tab5's own module,
// not a separate Drivers/ module (same pattern as Tab5KeyboardDriver).
extern Module m5stack_tab5_module;

Driver tab5_power_control_driver = {
    .name = "tab5-power-control",
    .compatible = (const char*[]) { "m5stack,tab5-power-control", nullptr },
    .start_device = start,
    .stop_device = stop,
    .probe = nullptr,
    .api = &TAB5_POWER_CONTROL_API,
    .device_type = &POWER_SUPPLY_TYPE,
    .internal = nullptr
};
