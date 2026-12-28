// SPDX-License-Identifier: Apache-2.0
#include <tactility/drivers/spi_controller.h>
#include <tactility/error.h>
#include <tactility/device.h>
#include <tactility/device_internal.h>

#define SPI_DRIVER_API(driver) ((struct SpiControllerApi*)driver->api)

extern "C" {

// The bus counts as in use until it's unlocked, so it can't stop while it's locked
error_t spi_controller_lock(Device* device) {
    error_t error = device_call_begin(device);
    if (error != ERROR_NONE) return error;
    const auto* driver = device_get_driver(device);
    error = SPI_DRIVER_API(driver)->lock(device);
    if (error != ERROR_NONE) device_call_end(device);
    return error;
}

error_t spi_controller_try_lock(Device* device, TickType_t timeout) {
    error_t error = device_call_begin(device);
    if (error != ERROR_NONE) return error;
    const auto* driver = device_get_driver(device);
    error = SPI_DRIVER_API(driver)->try_lock(device, timeout);
    if (error != ERROR_NONE) device_call_end(device);
    return error;
}

error_t spi_controller_unlock(Device* device) {
    const auto* driver = device_get_driver(device);
    const error_t error = SPI_DRIVER_API(driver)->unlock(device);
    if (error == ERROR_NONE) device_call_end(device);
    return error;
}

error_t spi_controller_add_device(Device* device, const SpiDeviceConfig* config, SpiDevice** spi_device) {
    const DeviceCall call(device);
    if (call.error != ERROR_NONE) return call.error;
    const auto* driver = device_get_driver(device);
    return SPI_DRIVER_API(driver)->add_device(device, config, spi_device);
}

error_t spi_controller_remove_device(Device* device, SpiDevice* spi_device) {
    const DeviceCall call(device);
    if (call.error != ERROR_NONE) return call.error;
    const auto* driver = device_get_driver(device);
    return SPI_DRIVER_API(driver)->remove_device(device, spi_device);
}

error_t spi_controller_transmit(Device* device, SpiDevice* spi_device, const void* tx_data, void* rx_data, size_t length) {
    const DeviceCall call(device);
    if (call.error != ERROR_NONE) return call.error;
    const auto* driver = device_get_driver(device);
    return SPI_DRIVER_API(driver)->transmit(device, spi_device, tx_data, rx_data, length);
}

error_t spi_controller_acquire_bus(Device* device, SpiDevice* spi_device) {
    const DeviceCall call(device);
    if (call.error != ERROR_NONE) return call.error;
    const auto* driver = device_get_driver(device);
    return SPI_DRIVER_API(driver)->acquire_bus(device, spi_device);
}

error_t spi_controller_release_bus(Device* device, SpiDevice* spi_device) {
    const DeviceCall call(device);
    if (call.error != ERROR_NONE) return call.error;
    const auto* driver = device_get_driver(device);
    return SPI_DRIVER_API(driver)->release_bus(device, spi_device);
}

error_t spi_controller_lock_bus_of(Device* device) {
    Device* parent = device_get_parent(device);
    if (parent == nullptr || device_get_type(parent) != &SPI_CONTROLLER_TYPE) {
        return ERROR_NONE;
    }
    return spi_controller_lock(parent);
}

void spi_controller_unlock_bus_of(Device* device) {
    Device* parent = device_get_parent(device);
    if (parent == nullptr || device_get_type(parent) != &SPI_CONTROLLER_TYPE) {
        return;
    }
    spi_controller_unlock(parent);
}

const DeviceType SPI_CONTROLLER_TYPE {
    .name = "spi-controller"
};

}
