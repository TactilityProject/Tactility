// SPDX-License-Identifier: Apache-2.0
#include <drivers/thinknode_m9_gps_power.h>

#include <tactility/device.h>
#include <tactility/driver.h>
#include <tactility/drivers/gpio_controller.h>
#include <tactility/drivers/i2c_controller.h>

#define GET_CONFIG(device) (static_cast<const ThinknodeM9GpsPowerConfig*>((device)->config))

static constexpr TickType_t I2C_TIMEOUT = pdMS_TO_TICKS(50);

static error_t probe(Device* device) {
    return i2c_controller_has_device_at_address(device_get_parent(device), GET_CONFIG(device)->address, I2C_TIMEOUT);
}

static error_t start(Device* device) {
    const GpioPinSpec& pin = GET_CONFIG(device)->pin_enable;
    auto* descriptor = gpio_descriptor_acquire(pin.gpio_controller, pin.pin, pin.flags | GPIO_FLAG_DIRECTION_OUTPUT, GPIO_OWNER_GPIO);
    if (descriptor == nullptr) {
        return ERROR_RESOURCE;
    }
    if (gpio_descriptor_set_level(descriptor, true) != ERROR_NONE) {
        gpio_descriptor_release(descriptor);
        return ERROR_RESOURCE;
    }
    device_set_driver_data(device, descriptor);
    return ERROR_NONE;
}

static error_t stop(Device* device) {
    auto* descriptor = static_cast<GpioDescriptor*>(device_get_driver_data(device));
    gpio_descriptor_set_level(descriptor, false);
    gpio_descriptor_release(descriptor);
    return ERROR_NONE;
}

extern "C" {

Driver thinknode_m9_gps_power_driver = {
    .name = "thinknode_m9_gps_power",
    .compatible = (const char*[]) { "elecrow,thinknode-m9-gps-power", nullptr },
    .start_device = start,
    .stop_device = stop,
    .probe = probe,
    .api = nullptr,
    .device_type = nullptr,
    .internal = nullptr
};

}
