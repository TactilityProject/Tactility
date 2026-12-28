// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <tactility/device.h>
#include <tactility/driver.h>
#include <tactility/drivers/gpio_controller.h>
#include <tactility/drivers/gpio_descriptor.h>

/** Pin 0 is an input that a test sets and the other pins are outputs that it reads */
inline bool fake_gpio_levels[4] = {};

inline const GpioControllerApi fake_gpio_api = {
    .set_level = [](GpioDescriptor* descriptor, bool high) -> error_t {
        fake_gpio_levels[descriptor->pin] = high;
        return ERROR_NONE;
    },
    .get_level = [](GpioDescriptor* descriptor, bool* high) -> error_t {
        *high = fake_gpio_levels[descriptor->pin];
        return ERROR_NONE;
    },
    .set_flags = [](GpioDescriptor*, gpio_flags_t) -> error_t { return ERROR_NONE; },
    .get_flags = [](GpioDescriptor* descriptor, gpio_flags_t* flags) -> error_t {
        *flags = descriptor->flags;
        return ERROR_NONE;
    },
    .get_native_pin_number = [](GpioDescriptor*, void*) -> error_t { return ERROR_NOT_SUPPORTED; },
};

inline Driver fake_gpio_driver = {
    .name = "fake_gpio",
    .compatible = (const char*[]) {"test,gpio", nullptr},
    .start_device = [](Device* device) -> error_t { return gpio_controller_init_descriptors(device, 4, nullptr); },
    .stop_device = [](Device* device) -> error_t { return gpio_controller_deinit_descriptors(device); },
    .probe = nullptr,
    .api = &fake_gpio_api,
    .device_type = &GPIO_CONTROLLER_TYPE,
    .internal = nullptr
};
