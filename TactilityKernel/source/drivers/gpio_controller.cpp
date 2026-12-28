// SPDX-License-Identifier: Apache-2.0

#include <tactility/concurrent/mutex.h>
#include <tactility/driver.h>
#include <tactility/drivers/gpio.h>
#include <tactility/drivers/gpio_controller.h>
#include <tactility/drivers/gpio_descriptor.h>
#include <tactility/memory.h>
#include <tactility/Memory.hpp>


constexpr auto* TAG = "gpio";
#define GPIO_INTERNAL_API(driver) ((struct GpioControllerApi*)(driver)->api)

extern "C" {

struct GpioControllerData {
    Mutex mutex {};
    uint32_t pin_count;
    GpioDescriptor* descriptors = nullptr;
    void* controller_context;

    explicit GpioControllerData(
        uint32_t pin_count, void* controller_context
    ) : pin_count(pin_count), controller_context(controller_context) {
        mutex_construct(&mutex);
    }

    error_t init_descriptors(Device* device) {
        constexpr MemoryPolicy policy = { .required = 0, .desired = MEMORY_CAPABILITY_EXTERNAL, .alignment = 0 };
        descriptors = static_cast<GpioDescriptor*>(memory_calloc_with_policy(pin_count, sizeof(GpioDescriptor), &policy));
        if (!descriptors) return ERROR_OUT_OF_MEMORY;
        for (uint32_t i = 0; i < pin_count; ++i) {
            descriptors[i].controller = device;
            descriptors[i].pin = static_cast<gpio_pin_t>(i);
            descriptors[i].flags = 0;
            descriptors[i].owner_type = GPIO_OWNER_NONE;
            descriptors[i].controller_context = this->controller_context;
        }
        return ERROR_NONE;
    }

    ~GpioControllerData() {
        if (descriptors != nullptr) {
            memory_free(descriptors);
        }
        mutex_destruct(&mutex);
    }
};

GpioDescriptor* gpio_descriptor_acquire(
    Device* controller,
    gpio_pin_t pin_number,
    gpio_flags_t flags,
    GpioOwnerType owner
) {
    check(owner != GPIO_OWNER_NONE);

    auto* data = static_cast<struct GpioControllerData*>(device_get_driver_data(controller));
    if (data == nullptr) {
        LOG_E(TAG, "%s: not started", controller->name);
        return nullptr;
    }

    mutex_lock(&data->mutex);
    if (pin_number >= data->pin_count) {
        LOG_E(TAG, "%s: pin %lu is out of range (> %lu)", controller->name, pin_number, data->pin_count);
        mutex_unlock(&data->mutex);
        return nullptr;
    }

    GpioDescriptor* desc = &data->descriptors[pin_number];
    if (desc->owner_type != GPIO_OWNER_NONE) {
        LOG_E(TAG, "%s: pin %lu is in use", controller->name, pin_number);
        mutex_unlock(&data->mutex);
        return nullptr;
    }

    desc->owner_type = owner;
    desc->flags = flags;
    mutex_unlock(&data->mutex);

    // Peripheral bus owns pin configuration itself; skip ours to avoid conflicting with its
    // own reservation.
    if (owner == GPIO_OWNER_PERIPHERAL) {
        return desc;
    }

    // Init flags by implementation
    auto init_result = gpio_descriptor_set_flags(desc, flags);
    if (init_result != ERROR_NONE) {
        LOG_E(TAG, "%s: pin %d failed to set flags to %08lx", controller->name, pin_number, flags);
        mutex_lock(&data->mutex);
        desc->owner_type = GPIO_OWNER_NONE;
        desc->flags = 0;
        mutex_unlock(&data->mutex);
        return nullptr;
    }

    return desc;
}

GpioDescriptor* gpio_descriptor_acquire_pin_spec(
    GpioPinSpec const* pin_spec,
    GpioOwnerType owner
) {
    return gpio_descriptor_acquire(
        pin_spec->gpio_controller,
        pin_spec->pin,
        pin_spec->flags,
        owner
    );
}

error_t gpio_descriptor_release(GpioDescriptor* descriptor) {
    auto* data = static_cast<struct GpioControllerData*>(device_get_driver_data(descriptor->controller));
    mutex_lock(&data->mutex);
    descriptor->owner_type = GPIO_OWNER_NONE;
    mutex_unlock(&data->mutex);
    return ERROR_NONE;
}

error_t gpio_controller_get_pin_count(Device* device, uint32_t* count) {
    auto* data = static_cast<struct GpioControllerData*>(device_get_driver_data(device));
    if (data == nullptr) return ERROR_INVALID_STATE;
    mutex_lock(&data->mutex);
    *count = data->pin_count;
    mutex_unlock(&data->mutex);
    return ERROR_NONE;
}

error_t gpio_controller_get_level(Device* device, gpio_pin_t pin, bool* high) {
    auto* data = static_cast<struct GpioControllerData*>(device_get_driver_data(device));
    if (data == nullptr) return ERROR_INVALID_STATE;

    mutex_lock(&data->mutex);
    if (pin >= data->pin_count) {
        mutex_unlock(&data->mutex);
        return ERROR_OUT_OF_RANGE;
    }
    GpioDescriptor* desc = &data->descriptors[pin];
    mutex_unlock(&data->mutex);

    const auto* driver = device_get_driver(device);
    return GPIO_INTERNAL_API(driver)->get_level(desc, high);
}

error_t gpio_controller_get_flags(Device* device, gpio_pin_t pin, gpio_flags_t* flags) {
    auto* data = static_cast<struct GpioControllerData*>(device_get_driver_data(device));
    if (data == nullptr) return ERROR_INVALID_STATE;

    mutex_lock(&data->mutex);
    if (pin >= data->pin_count) {
        mutex_unlock(&data->mutex);
        return ERROR_OUT_OF_RANGE;
    }
    const GpioDescriptor* desc = &data->descriptors[pin];
    *flags = desc->owner_type == GPIO_OWNER_NONE ? 0 : desc->flags;
    mutex_unlock(&data->mutex);
    return ERROR_NONE;
}

error_t gpio_controller_init_descriptors(Device* device, uint32_t pin_count, void* controller_context) {
    auto* data = tt::newObject<GpioControllerData>(pin_count, controller_context);
    if (!data) return ERROR_OUT_OF_MEMORY;

    if (data->init_descriptors(device) != ERROR_NONE) {
        tt::deleteObject(data);
        return ERROR_OUT_OF_MEMORY;
    }

    device_set_driver_data(device, data);
    return ERROR_NONE;
}

error_t gpio_controller_deinit_descriptors(Device* device) {
    auto* data = static_cast<struct GpioControllerData*>(device_get_driver_data(device));
    device_set_driver_data(device, nullptr);
    tt::deleteObject(data);
    return ERROR_NONE;
}

void* gpio_controller_get_controller_context(Device* device) {
    auto* data = static_cast<struct GpioControllerData*>(device_get_driver_data(device));
    return data->controller_context;
}

error_t gpio_descriptor_set_level(GpioDescriptor* descriptor, bool high) {
    const auto* driver = device_get_driver(descriptor->controller);
    return GPIO_INTERNAL_API(driver)->set_level(descriptor, high);
}

error_t gpio_descriptor_get_level(GpioDescriptor* descriptor, bool* high) {
    const auto* driver = device_get_driver(descriptor->controller);
    return GPIO_INTERNAL_API(driver)->get_level(descriptor, high);
}

error_t gpio_descriptor_set_flags(GpioDescriptor* descriptor, gpio_flags_t flags) {
    const auto* driver = device_get_driver(descriptor->controller);
    const error_t error = GPIO_INTERNAL_API(driver)->set_flags(descriptor, flags);
    if (error == ERROR_NONE) {
        // Keeps the interrupt type for gpio_controller_get_flags(). Drivers own the other bits of the descriptor's flags.
        auto* data = static_cast<struct GpioControllerData*>(device_get_driver_data(descriptor->controller));
        mutex_lock(&data->mutex);
        descriptor->flags = (descriptor->flags & ~GPIO_FLAG_INTERRUPT_BITMASK) | (flags & GPIO_FLAG_INTERRUPT_BITMASK);
        mutex_unlock(&data->mutex);
    }
    return error;
}

error_t gpio_descriptor_get_flags(GpioDescriptor* descriptor, gpio_flags_t* flags) {
    const auto* driver = device_get_driver(descriptor->controller);
    return GPIO_INTERNAL_API(driver)->get_flags(descriptor, flags);
}

error_t gpio_descriptor_has_flags(GpioDescriptor* descriptor, gpio_flags_t flags, bool* has_flags) {
    const auto* driver = device_get_driver(descriptor->controller);
    gpio_flags_t available_flags = 0;
    error_t result = GPIO_INTERNAL_API(driver)->get_flags(descriptor, &available_flags);
    if (result != ERROR_NONE) {
        return result;
    }
    *has_flags = (available_flags & flags) == flags;
    return ERROR_NONE;
}

error_t gpio_descriptor_get_pin_number(GpioDescriptor* descriptor, gpio_pin_t* pin) {
    *pin = descriptor->pin;
    return ERROR_NONE;
}

error_t gpio_descriptor_get_native_pin_number(GpioDescriptor* descriptor, void* pin_number) {
    const auto* driver = device_get_driver(descriptor->controller);
    return GPIO_INTERNAL_API(driver)->get_native_pin_number(descriptor, pin_number);
}

error_t gpio_descriptor_add_callback(GpioDescriptor* descriptor, void (*callback)(void*), void* arg) {
    const auto* driver = device_get_driver(descriptor->controller);
    auto* api = GPIO_INTERNAL_API(driver);
    if (!api->add_callback) return ERROR_NOT_SUPPORTED;
    return api->add_callback(descriptor, callback, arg);
}

error_t gpio_descriptor_remove_callback(GpioDescriptor* descriptor) {
    const auto* driver = device_get_driver(descriptor->controller);
    auto* api = GPIO_INTERNAL_API(driver);
    if (!api->remove_callback) return ERROR_NOT_SUPPORTED;
    return api->remove_callback(descriptor);
}

error_t gpio_descriptor_enable_interrupt(GpioDescriptor* descriptor) {
    const auto* driver = device_get_driver(descriptor->controller);
    auto* api = GPIO_INTERNAL_API(driver);
    if (!api->enable_interrupt) return ERROR_NOT_SUPPORTED;
    return api->enable_interrupt(descriptor);
}

error_t gpio_descriptor_disable_interrupt(GpioDescriptor* descriptor) {
    const auto* driver = device_get_driver(descriptor->controller);
    auto* api = GPIO_INTERNAL_API(driver);
    if (!api->disable_interrupt) return ERROR_NOT_SUPPORTED;
    return api->disable_interrupt(descriptor);
}

error_t gpio_descriptor_get_owner_type(GpioDescriptor* descriptor, GpioOwnerType* owner_type) {
    *owner_type = descriptor->owner_type;
    return ERROR_NONE;
}

const DeviceType GPIO_CONTROLLER_TYPE {
    .name = "gpio-controller"
};

}
