#include "doctest.h"

#include <tactility/device.h>
#include <tactility/driver.h>
#include <tactility/drivers/gpio_controller.h>
#include <tactility/drivers/gpio_descriptor.h>

namespace {

error_t fake_set_level(GpioDescriptor*, bool) { return ERROR_NONE; }

error_t fake_get_level(GpioDescriptor*, bool* high) {
    *high = false;
    return ERROR_NONE;
}

error_t fake_set_flags(GpioDescriptor*, gpio_flags_t) { return ERROR_NONE; }

error_t fake_get_flags(GpioDescriptor* descriptor, gpio_flags_t* flags) {
    *flags = descriptor->flags;
    return ERROR_NONE;
}

error_t fake_get_native_pin_number(GpioDescriptor*, void*) { return ERROR_NOT_SUPPORTED; }

const GpioControllerApi fake_api = {
    .set_level = fake_set_level,
    .get_level = fake_get_level,
    .set_flags = fake_set_flags,
    .get_flags = fake_get_flags,
    .get_native_pin_number = fake_get_native_pin_number,
};

error_t fake_start(Device* device) {
    return gpio_controller_init_descriptors(device, 2, nullptr);
}

error_t fake_stop(Device* device) {
    return gpio_controller_deinit_descriptors(device);
}

Driver fake_driver = {
    .name = "gpio_controller_test_gpio",
    .compatible = (const char*[]) { "gpio_controller_test,gpio", nullptr },
    .start_device = fake_start,
    .stop_device = fake_stop,
    .probe = nullptr,
    .api = &fake_api,
    .device_type = &GPIO_CONTROLLER_TYPE,
    .internal = nullptr
};

} // namespace

TEST_CASE("gpio_controller_get_flags returns the flags of the owner and the interrupt type it set later") {
    CHECK_EQ(driver_construct_add(&fake_driver), ERROR_NONE);
    Device device { .name = "gpio_controller_test_gpio", .config = nullptr, .parent = nullptr };
    CHECK_EQ(device_construct_add(&device, "gpio_controller_test,gpio"), ERROR_NONE);
    CHECK_EQ(device_start(&device), ERROR_NONE);

    gpio_flags_t flags = 123;
    CHECK_EQ(gpio_controller_get_flags(&device, 0, &flags), ERROR_NONE);
    CHECK_EQ(flags, 0);
    CHECK_EQ(gpio_controller_get_flags(&device, 2, &flags), ERROR_OUT_OF_RANGE);

    const gpio_flags_t input = GPIO_FLAG_DIRECTION_INPUT | GPIO_FLAG_ACTIVE_LOW;
    auto* descriptor = gpio_descriptor_acquire(&device, 0, input, GPIO_OWNER_GPIO);
    REQUIRE(descriptor != nullptr);
    CHECK_EQ(gpio_controller_get_flags(&device, 0, &flags), ERROR_NONE);
    CHECK_EQ(flags, input);

    CHECK_EQ(gpio_descriptor_set_flags(descriptor, GPIO_FLAG_INTERRUPT_TO_OPTIONS(GPIO_FLAG_DIRECTION_INPUT, GPIO_INTERRUPT_ANY_EDGE)), ERROR_NONE);
    CHECK_EQ(gpio_controller_get_flags(&device, 0, &flags), ERROR_NONE);
    CHECK_EQ(flags & GPIO_FLAG_INTERRUPT_BITMASK, GPIO_FLAG_INTERRUPT_TO_OPTIONS(0, GPIO_INTERRUPT_ANY_EDGE));
    CHECK_EQ(flags & GPIO_FLAG_ACTIVE_LOW, GPIO_FLAG_ACTIVE_LOW);

    CHECK_EQ(gpio_descriptor_release(descriptor), ERROR_NONE);
    CHECK_EQ(gpio_controller_get_flags(&device, 0, &flags), ERROR_NONE);
    CHECK_EQ(flags, 0);

    CHECK_EQ(device_stop(&device), ERROR_NONE);
    CHECK_EQ(device_remove(&device), ERROR_NONE);
    CHECK_EQ(device_destruct(&device), ERROR_NONE);
    CHECK_EQ(driver_remove_destruct(&fake_driver), ERROR_NONE);
}

TEST_CASE("A GPIO controller that hasn't started has no pins") {
    CHECK_EQ(driver_construct_add(&fake_driver), ERROR_NONE);
    Device device { .name = "gpio_controller_test_gpio", .config = nullptr, .parent = nullptr };
    CHECK_EQ(device_construct_add(&device, "gpio_controller_test,gpio"), ERROR_NONE);

    CHECK_EQ(gpio_descriptor_acquire(&device, 0, GPIO_FLAG_DIRECTION_INPUT, GPIO_OWNER_GPIO), nullptr);
    uint32_t count = 0;
    CHECK_EQ(gpio_controller_get_pin_count(&device, &count), ERROR_INVALID_STATE);
    bool high = false;
    CHECK_EQ(gpio_controller_get_level(&device, 0, &high), ERROR_INVALID_STATE);
    gpio_flags_t flags = 0;
    CHECK_EQ(gpio_controller_get_flags(&device, 0, &flags), ERROR_INVALID_STATE);

    CHECK_EQ(device_remove(&device), ERROR_NONE);
    CHECK_EQ(device_destruct(&device), ERROR_NONE);
    CHECK_EQ(driver_remove_destruct(&fake_driver), ERROR_NONE);
}
