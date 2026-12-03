// SPDX-License-Identifier: Apache-2.0
#include <drivers/sht4x.h>
#include <tactility/device.h>
#include <tactility/drivers/i2c_controller.h>
#include <tactility/log.h>

#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#define TAG "SHT4x"

// High-precision measurement: 10 ms maximum conversion time
static constexpr uint8_t CMD_MEASURE_HIGH_PRECISION = 0xFD;

static constexpr TickType_t I2C_TIMEOUT_TICKS = pdMS_TO_TICKS(50);
static constexpr TickType_t MEASURE_TICKS = pdMS_TO_TICKS(10);

#define GET_CONFIG(device) (static_cast<const Sht4xConfig*>((device)->config))

static uint8_t crc8(const uint8_t* data, size_t length) {
    uint8_t crc = 0xFF;
    for (size_t i = 0; i < length; i++) {
        crc ^= data[i];
        for (int bit = 0; bit < 8; bit++) {
            crc = (crc & 0x80) ? static_cast<uint8_t>((crc << 1) ^ 0x31) : static_cast<uint8_t>(crc << 1);
        }
    }
    return crc;
}

static error_t start(Device* device) {
    auto* i2c_controller = device_get_parent(device);
    if (device_get_type(i2c_controller) != &I2C_CONTROLLER_TYPE) {
        LOG_E(TAG, "Parent is not an I2C controller");
        return ERROR_RESOURCE;
    }

    // A measurement is also a cheap presence probe: a missing sensor NACKs here.
    const uint8_t command = CMD_MEASURE_HIGH_PRECISION;
    error_t error = i2c_controller_write(
        i2c_controller,
        GET_CONFIG(device)->address,
        &command,
        sizeof(command),
        I2C_TIMEOUT_TICKS
    );
    if (error != ERROR_NONE) {
        LOG_E(TAG, "No sensor at 0x%02X", GET_CONFIG(device)->address);
        return ERROR_RESOURCE;
    }

    // Leave the sensor idle; it returns to sleep after the measurement.
    vTaskDelay(MEASURE_TICKS);
    uint8_t discard[6];
    i2c_controller_read(
        i2c_controller,
        GET_CONFIG(device)->address,
        discard,
        sizeof(discard),
        I2C_TIMEOUT_TICKS
    );
    return ERROR_NONE;
}

static error_t stop(Device*) {
    return ERROR_NONE;
}

extern "C" {

error_t sht4x_read(Device* device, float* celsius, float* humidity_percent) {
    auto* i2c_controller = device_get_parent(device);
    const auto address = GET_CONFIG(device)->address;

    device_lock(device);

    const uint8_t command = CMD_MEASURE_HIGH_PRECISION;
    error_t error = i2c_controller_write(i2c_controller, address, &command, sizeof(command), I2C_TIMEOUT_TICKS);

    uint8_t data[6] = {};
    if (error == ERROR_NONE) {
        vTaskDelay(MEASURE_TICKS);
        error = i2c_controller_read(i2c_controller, address, data, sizeof(data), I2C_TIMEOUT_TICKS);
    }

    device_unlock(device);

    if (error != ERROR_NONE) {
        return error;
    }

    if (crc8(data, 2) != data[2] || crc8(data + 3, 2) != data[5]) {
        return ERROR_INVALID_STATE;
    }

    const uint16_t raw_temperature = static_cast<uint16_t>(data[0] << 8) | data[1];
    const uint16_t raw_humidity = static_cast<uint16_t>(data[3] << 8) | data[4];

    *celsius = -45.0f + 175.0f * static_cast<float>(raw_temperature) / 65535.0f;
    float humidity = -6.0f + 125.0f * static_cast<float>(raw_humidity) / 65535.0f;
    if (humidity < 0.0f) {
        humidity = 0.0f;
    } else if (humidity > 100.0f) {
        humidity = 100.0f;
    }
    *humidity_percent = humidity;

    return ERROR_NONE;
}

Driver sht4x_driver = {
    .name = "sht4x",
    .compatible = (const char*[]) { "sensirion,sht40", "sensirion,sht41", "sensirion,sht45", nullptr },
    .start_device = start,
    .stop_device = stop,
    .probe = nullptr,
    .api = nullptr,
    .device_type = nullptr,
    .internal = nullptr
};

} // extern "C"
