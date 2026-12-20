// SPDX-License-Identifier: Apache-2.0
#include "sticky_power.h"

#include <tactility/check.h>
#include <tactility/device.h>
#include <tactility/driver.h>
#include <tactility/drivers/gpio_controller.h>
#include <tactility/drivers/power_controller.h>
#include <tactility/drivers/power_supply.h>
#include <tactility/error.h>
#include <tactility/log.h>
#include <tactility/system_event.h>

#include <driver/gpio.h>
#include <esp_err.h>
#include <esp_sleep.h>
#include <esp_system.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include <new>

#define TAG "StickyPower"
#define GET_CONFIG(device) (static_cast<const StickyPowerConfig*>((device)->config))

extern "C" Driver sticky_power_controller_driver;

namespace {

// The power latch is not a devicetree device because it must be re-driven before the
// gpio-hogs start. These are the board's fixed pins (see the vendor pin_config.h).
constexpr gpio_num_t PIN_POWER_HOLD = GPIO_NUM_45;
constexpr gpio_num_t PIN_POWER_LOCK = GPIO_NUM_46;
constexpr gpio_num_t PIN_POWER_BUTTON = GPIO_NUM_4;
constexpr gpio_num_t PIN_EPD_ENABLE = GPIO_NUM_47;
constexpr gpio_num_t PIN_TOUCH_ENABLE = GPIO_NUM_42;
constexpr gpio_num_t PIN_TOUCH_RESET = GPIO_NUM_41;
constexpr gpio_num_t PIN_MIC_ENABLE = GPIO_NUM_38;
constexpr gpio_num_t PIN_SD_ENABLE = GPIO_NUM_10;
constexpr gpio_num_t PIN_BUZZER = GPIO_NUM_48;

constexpr gpio_num_t POSSIBLY_HELD_PINS[] = {
    PIN_POWER_HOLD,
    PIN_POWER_LOCK,
    PIN_POWER_BUTTON,
    PIN_EPD_ENABLE,
    PIN_TOUCH_ENABLE,
    PIN_TOUCH_RESET,
    PIN_MIC_ENABLE,
    PIN_SD_ENABLE,
    PIN_BUZZER,
};

struct StickyPowerInternal {
    GpioDescriptor* charge_status_descriptor = nullptr;
    GpioDescriptor* external_power_descriptor = nullptr;
    Device* power_controller_device = nullptr;
};

void drive_output(const GpioPinSpec& spec, int level) {
    const auto pin = static_cast<gpio_num_t>(spec.pin);
    gpio_hold_dis(pin);
    gpio_set_direction(pin, GPIO_MODE_OUTPUT);
    gpio_set_level(pin, level);
}

// gpio_get_level() returns 0 for an output pin unless input is enabled. Read the pad level with
// input temporarily enabled so a failed power-off can restore the actual rail state.
int read_output_level(const GpioPinSpec& spec) {
    const auto pin = static_cast<gpio_num_t>(spec.pin);
    gpio_hold_dis(pin);
    gpio_set_direction(pin, GPIO_MODE_INPUT_OUTPUT);
    const int level = gpio_get_level(pin);
    gpio_set_direction(pin, GPIO_MODE_OUTPUT);
    return level;
}

void hold_output(const GpioPinSpec& spec) {
    const auto pin = static_cast<gpio_num_t>(spec.pin);
    const esp_err_t error = gpio_hold_en(pin);
    if (error != ESP_OK) {
        LOG_E(TAG, "Failed to hold GPIO %d: %s", static_cast<int>(pin), esp_err_to_name(error));
    }
}

// Keeps a held POWER button from bridging the latch release and powering the board back on.
void wait_for_power_button_release() {
    if (gpio_get_level(PIN_POWER_BUTTON) != 0) {
        return;
    }

    const TickType_t start = xTaskGetTickCount();
    while (gpio_get_level(PIN_POWER_BUTTON) == 0) {
        if (xTaskGetTickCount() - start > pdMS_TO_TICKS(2000)) {
            return;
        }
        vTaskDelay(pdMS_TO_TICKS(20));
    }
    vTaskDelay(pdMS_TO_TICKS(60));
}

void prepare_deep_sleep(Device* device) {
    const auto* config = GET_CONFIG(device);

    // Keep the power latch alive and the e-paper rail powered so the image stays visible,
    // but remove power from everything that can be turned off.
    drive_output(config->pin_power_hold, 1);
    drive_output(config->pin_power_lock, 1);
    drive_output(config->pin_epd_enable, 1);
    drive_output(config->pin_touch_enable, 0);
    drive_output(config->pin_touch_reset, 0);
    drive_output(config->pin_mic_enable, 0);
    drive_output(config->pin_sd_enable, 0);
    drive_output(config->pin_buzzer, 0);

    hold_output(config->pin_power_hold);
    hold_output(config->pin_power_lock);
    hold_output(config->pin_epd_enable);
    hold_output(config->pin_touch_enable);
    hold_output(config->pin_touch_reset);
    hold_output(config->pin_mic_enable);
    hold_output(config->pin_sd_enable);
    hold_output(config->pin_buzzer);

    // Freeze the rest of the digital pads for the duration of the sleep.
    gpio_deep_sleep_hold_en();

    LOG_I(TAG, "Peripheral rails held for deep sleep");
}

void on_power_prepare(SystemEvent* event, void* context) {
    if (reinterpret_cast<const PowerEvent*>(event->data)->action != POWER_ACTION_DEEP_SLEEP) {
        return;
    }
    prepare_deep_sleep(static_cast<Device*>(context));
}

// region PowerSupplyApi

bool ps_supports_property(Device*, PowerSupplyProperty property) {
    return property == POWER_SUPPLY_PROP_IS_CHARGING;
}

error_t ps_get_property(Device* device, PowerSupplyProperty property, PowerSupplyPropertyValue* out_value) {
    if (property != POWER_SUPPLY_PROP_IS_CHARGING) {
        return ERROR_NOT_SUPPORTED;
    }

    // This driver's device is itself the POWER_SUPPLY device.
    bool charging = false;
    error_t error = sticky_power_is_charging(device, &charging);
    if (error != ERROR_NONE) {
        return error;
    }
    out_value->int_value = charging ? 1 : 0;
    return ERROR_NONE;
}

bool ps_supports_charge_control(Device*) { return false; }
bool ps_is_allowed_to_charge(Device*) { return false; }
error_t ps_set_allowed_to_charge(Device*, bool) { return ERROR_NOT_SUPPORTED; }
bool ps_supports_quick_charge(Device*) { return false; }
bool ps_is_quick_charge_enabled(Device*) { return false; }
error_t ps_set_quick_charge_enabled(Device*, bool) { return ERROR_NOT_SUPPORTED; }
bool ps_supports_power_off(Device*) { return false; }
error_t ps_power_off(Device*) { return ERROR_NOT_SUPPORTED; }

constexpr PowerSupplyApi STICKY_POWER_SUPPLY_API = {
    .supports_property = ps_supports_property,
    .get_property = ps_get_property,
    .supports_charge_control = ps_supports_charge_control,
    .is_allowed_to_charge = ps_is_allowed_to_charge,
    .set_allowed_to_charge = ps_set_allowed_to_charge,
    .supports_quick_charge = ps_supports_quick_charge,
    .is_quick_charge_enabled = ps_is_quick_charge_enabled,
    .set_quick_charge_enabled = ps_set_quick_charge_enabled,
    .supports_power_off = ps_supports_power_off,
    .power_off = ps_power_off,
};

// endregion

// region PowerControllerApi (power-controller child device)

bool pc_supports(Device*, PowerAction action) {
    return action == POWER_ACTION_POWER_OFF;
}

error_t pc_request(Device* device, PowerAction action, uint32_t) {
    if (action != POWER_ACTION_POWER_OFF) {
        return ERROR_NOT_SUPPORTED;
    }
    return sticky_power_power_off(device_get_parent(device));
}

constexpr PowerControllerApi STICKY_POWER_CONTROLLER_API = {
    .supports = pc_supports,
    .request = pc_request,
    .get_wake_sources = nullptr,
    .get_wake_cause = nullptr,
};

error_t create_power_controller_child(Device* parent, Device*& out_child) {
    auto* child = new(std::nothrow) Device { .address = 0, .name = "sticky-power-controller", .config = nullptr, .parent = nullptr, .flags = 0, .internal = nullptr };
    if (child == nullptr) {
        return ERROR_OUT_OF_MEMORY;
    }

    error_t error = device_construct(child);
    if (error != ERROR_NONE) {
        delete child;
        return error;
    }

    device_set_parent(child, parent);
    device_set_driver(child, &sticky_power_controller_driver);

    error = device_add(child);
    if (error != ERROR_NONE) {
        device_destruct(child);
        delete child;
        return error;
    }

    error = device_start(child);
    if (error != ERROR_NONE) {
        device_remove(child);
        device_destruct(child);
        delete child;
        return error;
    }

    out_child = child;
    return ERROR_NONE;
}

void destroy_power_controller_child(Device* child) {
    check(device_stop(child) == ERROR_NONE);
    check(device_remove(child) == ERROR_NONE);
    check(device_destruct(child) == ERROR_NONE);
    delete child;
}

// endregion

error_t acquire_input(const GpioPinSpec& pin, GpioDescriptor** out_descriptor) {
    *out_descriptor = gpio_descriptor_acquire(
        pin.gpio_controller,
        pin.pin,
        pin.flags | GPIO_FLAG_DIRECTION_INPUT,
        GPIO_OWNER_GPIO
    );
    return (*out_descriptor != nullptr) ? ERROR_NONE : ERROR_RESOURCE;
}

error_t start(Device* device) {
    const auto* config = GET_CONFIG(device);

    auto* internal = new(std::nothrow) StickyPowerInternal();
    if (internal == nullptr) {
        return ERROR_OUT_OF_MEMORY;
    }

    if (acquire_input(config->pin_charge_status, &internal->charge_status_descriptor) != ERROR_NONE) {
        LOG_E(TAG, "Failed to acquire charge-status pin");
        delete internal;
        return ERROR_RESOURCE;
    }

    if (acquire_input(config->pin_external_power, &internal->external_power_descriptor) != ERROR_NONE) {
        LOG_E(TAG, "Failed to acquire external-power pin");
        gpio_descriptor_release(internal->charge_status_descriptor);
        delete internal;
        return ERROR_RESOURCE;
    }

    if (system_event_callback_add(KERNEL_EVENT_POWER_PREPARE, on_power_prepare, device) != ERROR_NONE) {
        LOG_E(TAG, "Failed to subscribe to deep-sleep events");
        gpio_descriptor_release(internal->external_power_descriptor);
        gpio_descriptor_release(internal->charge_status_descriptor);
        delete internal;
        return ERROR_RESOURCE;
    }

    error_t error = create_power_controller_child(device, internal->power_controller_device);
    if (error != ERROR_NONE) {
        LOG_E(TAG, "Failed to create power-controller device");
        system_event_callback_remove(KERNEL_EVENT_POWER_PREPARE, on_power_prepare);
        gpio_descriptor_release(internal->external_power_descriptor);
        gpio_descriptor_release(internal->charge_status_descriptor);
        delete internal;
        return error;
    }

    device_set_driver_data(device, internal);

    bool external_power = false;
    bool charge_status = true;
    gpio_descriptor_get_level(internal->external_power_descriptor, &external_power);
    gpio_descriptor_get_level(internal->charge_status_descriptor, &charge_status);
    LOG_I(TAG, "Charger inputs: external-power=%d charge-status=%d", external_power, charge_status);

    return ERROR_NONE;
}

error_t stop(Device* device) {
    auto* internal = static_cast<StickyPowerInternal*>(device_get_driver_data(device));
    if (internal == nullptr) {
        return ERROR_NONE;
    }

    destroy_power_controller_child(internal->power_controller_device);
    system_event_callback_remove(KERNEL_EVENT_POWER_PREPARE, on_power_prepare);
    gpio_descriptor_release(internal->external_power_descriptor);
    gpio_descriptor_release(internal->charge_status_descriptor);
    device_set_driver_data(device, nullptr);
    delete internal;
    return ERROR_NONE;
}

} // namespace

extern "C" {

void sticky_power_board_init() {
    // After a deep sleep the latch pins are still held high by the pads. Re-drive their
    // outputs before releasing the holds so the board never drops its own power.
    gpio_set_direction(PIN_POWER_HOLD, GPIO_MODE_OUTPUT);
    gpio_set_level(PIN_POWER_HOLD, 1);
    gpio_set_direction(PIN_POWER_LOCK, GPIO_MODE_OUTPUT);
    gpio_set_level(PIN_POWER_LOCK, 1);

    gpio_deep_sleep_hold_dis();
    for (gpio_num_t pin : POSSIBLY_HELD_PINS) {
        gpio_hold_dis(pin);
    }

    // Keep the board powered while the devicetree gpio-hogs take over.
    gpio_set_direction(PIN_POWER_HOLD, GPIO_MODE_OUTPUT);
    gpio_set_level(PIN_POWER_HOLD, 1);
    gpio_set_direction(PIN_POWER_LOCK, GPIO_MODE_OUTPUT);
    gpio_set_level(PIN_POWER_LOCK, 1);
}

error_t sticky_power_is_charging(Device* device, bool* charging) {
    auto* internal = static_cast<StickyPowerInternal*>(device_get_driver_data(device));

    bool external_power = false;
    bool charge_status = true;
    if (gpio_descriptor_get_level(internal->external_power_descriptor, &external_power) != ERROR_NONE) {
        return ERROR_RESOURCE;
    }
    if (gpio_descriptor_get_level(internal->charge_status_descriptor, &charge_status) != ERROR_NONE) {
        return ERROR_RESOURCE;
    }

    // BQ25616 STAT is open-drain and pulled up: low while charging, high when the charge
    // cycle has finished or the charger is disabled. USB can still be present in that case.
    *charging = external_power && !charge_status;
    return ERROR_NONE;
}

error_t sticky_power_power_off(Device* device) {
    const auto* config = GET_CONFIG(device);
    auto* internal = static_cast<StickyPowerInternal*>(device_get_driver_data(device));
    // The power controller child starts before the driver data of this device is set
    if (internal == nullptr) {
        return ERROR_RESOURCE;
    }
    LOG_W(TAG, "Power-off requested");

    // Remember the rail levels so a failed power-off can put the board back exactly as it was.
    const int touch_enable_level = read_output_level(config->pin_touch_enable);
    const int touch_reset_level = read_output_level(config->pin_touch_reset);
    const int mic_enable_level = read_output_level(config->pin_mic_enable);
    const int sd_enable_level = read_output_level(config->pin_sd_enable);
    const int epd_enable_level = read_output_level(config->pin_epd_enable);

    // The shutdown app has already refreshed the e-paper and shown its message.
    drive_output(config->pin_touch_enable, 0);
    drive_output(config->pin_touch_reset, 0);
    drive_output(config->pin_mic_enable, 0);
    drive_output(config->pin_sd_enable, 0);
    drive_output(config->pin_epd_enable, 0);
    drive_output(config->pin_buzzer, 0);

    wait_for_power_button_release();

    // Release the latch. The extra LOCK pulse matches the vendor power-off sequence.
    gpio_hold_dis(PIN_POWER_HOLD);
    gpio_hold_dis(PIN_POWER_LOCK);
    gpio_set_level(PIN_POWER_HOLD, 0);
    gpio_set_level(PIN_POWER_LOCK, 0);
    vTaskDelay(pdMS_TO_TICKS(10));
    gpio_set_level(PIN_POWER_LOCK, 1);
    vTaskDelay(pdMS_TO_TICKS(10));
    gpio_set_level(PIN_POWER_LOCK, 0);

    vTaskDelay(pdMS_TO_TICKS(250));

    bool external_power = false;
    gpio_descriptor_get_level(internal->external_power_descriptor, &external_power);
    if (external_power) {
        // USB keeps the board alive even with the battery latch open, so reboot cleanly.
        LOG_W(TAG, "External power is present; restarting instead of powering off");
        esp_restart();
    }

    // Main power should have dropped here. If it did, this line is never reached.
    LOG_E(TAG, "Main power did not turn off; restoring the latch and rails");
    gpio_set_level(PIN_POWER_HOLD, 1);
    gpio_set_level(PIN_POWER_LOCK, 1);
    drive_output(config->pin_touch_enable, touch_enable_level);
    drive_output(config->pin_touch_reset, touch_reset_level);
    drive_output(config->pin_mic_enable, mic_enable_level);
    drive_output(config->pin_sd_enable, sd_enable_level);
    drive_output(config->pin_epd_enable, epd_enable_level);
    drive_output(config->pin_buzzer, 0);
    return ERROR_RESOURCE;
}

Driver sticky_power_driver = {
    .name = "reterminal_sticky_power",
    .compatible = (const char*[]) { "seeed,reterminal-sticky-power", nullptr },
    .start_device = start,
    .stop_device = stop,
    .probe = nullptr,
    .api = &STICKY_POWER_SUPPLY_API,
    .device_type = &POWER_SUPPLY_TYPE,
    .internal = nullptr
};

// Registered in the board module's driver list so driver_bind() has a valid ->internal, but never
// matched against a devicetree node: sticky_power_driver wires it up directly by pointer.
Driver sticky_power_controller_driver = {
    .name = "reterminal_sticky_power_controller",
    .compatible = (const char*[]) { "seeed,reterminal-sticky-power-controller", nullptr },
    .start_device = nullptr,
    .stop_device = nullptr,
    .probe = nullptr,
    .api = &STICKY_POWER_CONTROLLER_API,
    .device_type = &POWER_CONTROLLER_TYPE,
    .internal = nullptr
};

} // extern "C"
