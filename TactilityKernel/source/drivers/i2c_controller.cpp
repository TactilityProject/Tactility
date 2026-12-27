// SPDX-License-Identifier: Apache-2.0
#include <tactility/drivers/i2c_controller.h>

#include <tactility/device_internal.h>
#include <tactility/error.h>
#include <tactility/OwnedMutex.hpp>
#include <tactility/time.h>

#define I2C_DRIVER_API(driver) ((struct I2cControllerApi*)driver->api)

// Held while a register is read, changed and written, so concurrent updates of its bits aren't lost.
// Shared by all controllers.
static tt::OwnedMutex register_update_mutex;

static TickType_t get_remaining_ticks(TickType_t timeout, TickType_t start_time) {
    return timeout == portMAX_DELAY ? portMAX_DELAY : get_timeout_remaining_ticks(timeout, start_time);
}

static error_t update_register8(Device* device, uint8_t address, uint8_t reg, uint8_t bits_to_reset, uint8_t bits_to_set, TickType_t timeout) {
    const DeviceCall call(device);
    if (call.error != ERROR_NONE) return call.error;
    const auto* api = I2C_DRIVER_API(device_get_driver(device));
    const TickType_t start_time = get_ticks();
    if (!mutex_try_lock(&register_update_mutex.handle, timeout)) return ERROR_TIMEOUT;
    uint8_t data = 0;
    TickType_t remaining = get_remaining_ticks(timeout, start_time);
    error_t error = remaining > 0 ? api->read_register(device, address, reg, &data, 1, remaining) : ERROR_TIMEOUT;
    if (error == ERROR_NONE) {
        data = (data & ~bits_to_reset) | bits_to_set;
        remaining = get_remaining_ticks(timeout, start_time);
        error = remaining > 0 ? api->write_register(device, address, reg, &data, 1, remaining) : ERROR_TIMEOUT;
    }
    mutex_unlock(&register_update_mutex.handle);
    return error;
}

extern "C" {

error_t i2c_controller_read(Device* device, uint8_t address, uint8_t* data, size_t dataSize, TickType_t timeout) {
    const DeviceCall call(device);
    if (call.error != ERROR_NONE) return call.error;
    const auto* driver = device_get_driver(device);
    return I2C_DRIVER_API(driver)->read(device, address, data, dataSize, timeout);
}

error_t i2c_controller_write(Device* device, uint8_t address, const uint8_t* data, uint16_t dataSize, TickType_t timeout) {
    const DeviceCall call(device);
    if (call.error != ERROR_NONE) return call.error;
    const auto* driver = device_get_driver(device);
    return I2C_DRIVER_API(driver)->write(device, address, data, dataSize, timeout);
}

error_t i2c_controller_write_read(Device* device, uint8_t address, const uint8_t* writeData, size_t writeDataSize, uint8_t* readData, size_t readDataSize, TickType_t timeout) {
    const DeviceCall call(device);
    if (call.error != ERROR_NONE) return call.error;
    const auto* driver = device_get_driver(device);
    return I2C_DRIVER_API(driver)->write_read(device, address, writeData, writeDataSize, readData, readDataSize, timeout);
}

error_t i2c_controller_read_register(Device* device, uint8_t address, uint8_t reg, uint8_t* data, size_t dataSize, TickType_t timeout) {
    const DeviceCall call(device);
    if (call.error != ERROR_NONE) return call.error;
    const auto* driver = device_get_driver(device);
    return I2C_DRIVER_API(driver)->read_register(device, address, reg, data, dataSize, timeout);
}

error_t i2c_controller_write_register(Device* device, uint8_t address, uint8_t reg, const uint8_t* data, uint16_t dataSize, TickType_t timeout) {
    const DeviceCall call(device);
    if (call.error != ERROR_NONE) return call.error;
    const auto* driver = device_get_driver(device);
    return I2C_DRIVER_API(driver)->write_register(device, address, reg, data, dataSize, timeout);
}

error_t i2c_controller_register8_set(Device* device, uint8_t address, uint8_t reg, uint8_t value, TickType_t timeout) {
    const DeviceCall call(device);
    if (call.error != ERROR_NONE) return call.error;
    const auto* driver = device_get_driver(device);
    return I2C_DRIVER_API(driver)->write_register(device, address, reg, &value, 1, timeout);
}

error_t i2c_controller_register8_get(Device* device, uint8_t address, uint8_t reg, uint8_t* value, TickType_t timeout) {
    const DeviceCall call(device);
    if (call.error != ERROR_NONE) return call.error;
    const auto* driver = device_get_driver(device);
    return I2C_DRIVER_API(driver)->read_register(device, address, reg, value, 1, timeout);
}

error_t i2c_controller_register8_set_bits(Device* device, uint8_t address, uint8_t reg, uint8_t bits_to_set, TickType_t timeout) {
    return update_register8(device, address, reg, 0, bits_to_set, timeout);
}

error_t i2c_controller_register8_reset_bits(Device* device, uint8_t address, uint8_t reg, uint8_t bits_to_reset, TickType_t timeout) {
    return update_register8(device, address, reg, bits_to_reset, 0, timeout);
}

error_t i2c_controller_write_register_array(Device* device, uint8_t address, const uint8_t* data, uint16_t dataSize, TickType_t timeout) {
    const DeviceCall call(device);
    if (call.error != ERROR_NONE) return call.error;
    const auto* driver = device_get_driver(device);
    if (dataSize % 2 != 0) {
        return ERROR_INVALID_ARGUMENT;
    }
    for (int i = 0; i < dataSize; i += 2) {
        error_t error = I2C_DRIVER_API(driver)->write_register(device, address, data[i], &data[i + 1], 1, timeout);
        if (error != ERROR_NONE) return error;
    }
    return ERROR_NONE;
}

error_t i2c_controller_has_device_at_address(Device* device, uint8_t address, TickType_t timeout) {
    const DeviceCall call(device);
    if (call.error != ERROR_NONE) return call.error;
    const auto* driver = device_get_driver(device);
    auto* api = I2C_DRIVER_API(driver);
    if (api->probe != nullptr) {
        return api->probe(device, address, timeout);
    }
    uint8_t message[2] = { 0, 0 };
    return api->write(device, address, message, 2, timeout);
}

error_t i2c_controller_register16le_get(Device* device, uint8_t address, uint8_t reg, uint16_t* value, TickType_t timeout) {
    uint8_t buf[2] = {};
    error_t err = i2c_controller_read_register(device, address, reg, buf, 2, timeout);
    if (err != ERROR_NONE) return err;
    *value = static_cast<uint16_t>(buf[0] | (buf[1] << 8));
    return ERROR_NONE;
}

error_t i2c_controller_register16le_set(Device* device, uint8_t address, uint8_t reg, uint16_t value, TickType_t timeout) {
    uint8_t buf[2] = { static_cast<uint8_t>(value & 0xFF), static_cast<uint8_t>(value >> 8) };
    return i2c_controller_write_register(device, address, reg, buf, 2, timeout);
}

error_t i2c_controller_register16be_get(Device* device, uint8_t address, uint8_t reg, uint16_t* value, TickType_t timeout) {
    uint8_t buf[2] = {};
    error_t err = i2c_controller_read_register(device, address, reg, buf, 2, timeout);
    if (err != ERROR_NONE) return err;
    *value = static_cast<uint16_t>((buf[0] << 8) | buf[1]);
    return ERROR_NONE;
}

error_t i2c_controller_register16be_set(Device* device, uint8_t address, uint8_t reg, uint16_t value, TickType_t timeout) {
    uint8_t buf[2] = { static_cast<uint8_t>(value >> 8), static_cast<uint8_t>(value & 0xFF) };
    return i2c_controller_write_register(device, address, reg, buf, 2, timeout);
}

const struct DeviceType I2C_CONTROLLER_TYPE {
    .name = "i2c-controller"
};

}
