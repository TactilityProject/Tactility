// SPDX-License-Identifier: Apache-2.0
#include <drivers/qmc6309.h>

#include <tactility/Memory.hpp>
#include <tactility/delay.h>
#include <tactility/device.h>
#include <tactility/driver.h>
#include <tactility/drivers/compass.h>
#include <tactility/drivers/i2c_controller.h>
#include <tactility/log.h>

#define TAG "QMC6309"
#define GET_CONFIG(device) (static_cast<const Qmc6309Config*>((device)->config))

namespace {

// Register map (QST QMC6309 datasheet, rev A)
constexpr uint8_t REG_CHIP_ID = 0x00;
constexpr uint8_t CHIP_ID_VALUE = 0x90;
constexpr uint8_t REG_DATA_X_LSB = 0x01; // 6 bytes: X/Y/Z LSB+MSB
constexpr uint8_t REG_STATUS = 0x09;     // Reading clears the data ready and overflow bits
constexpr uint8_t REG_CONTROL1 = 0x0A;   // OSR2 [7:5], OSR1 [4:3], mode [1:0]
constexpr uint8_t REG_CONTROL2 = 0x0B;   // Soft reset [7], ODR [6:4], range [3:2], set/reset [1:0]

constexpr uint8_t STATUS_OVERFLOW = 1u << 1;
// The chip reports an overflow for axes beyond this, and reading the status clears the report
constexpr int16_t OVERFLOW_LIMIT = 32000;
constexpr uint8_t STATUS_NVM_READY = (1u << 4) | (1u << 3);
constexpr uint8_t CONTROL2_SOFT_RESET = 0x80;
constexpr uint8_t CONTROL1_SUSPEND = 0x00;

// 100 Hz, ±8 G, set/reset on
constexpr uint8_t CONTROL2_CONFIG = (0b011 << 4) | (0b10 << 2) | 0b00;
// Low-pass filter depth 2, OSR1 8, normal mode
constexpr uint8_t CONTROL1_CONFIG = (0b001 << 5) | (0b00 << 3) | 0b01;

// ±8 G is 4000 LSB/G, and 1 G is 100 µT
constexpr float MICROTESLA_PER_LSB = 100.0f / 4000.0f;

constexpr TickType_t I2C_TIMEOUT_TICKS = pdMS_TO_TICKS(10);

struct Qmc6309Internal {
    Device* i2c_controller;
    uint8_t address;
};

bool reg_read(Device* controller, uint8_t address, uint8_t reg, uint8_t* data, size_t size) {
    return i2c_controller_read_register(controller, address, reg, data, size, I2C_TIMEOUT_TICKS) == ERROR_NONE;
}

bool reg_write(Device* controller, uint8_t address, uint8_t reg, uint8_t value) {
    return i2c_controller_register8_set(controller, address, reg, value, I2C_TIMEOUT_TICKS) == ERROR_NONE;
}

/** Soft reset, then wait until the chip loaded its calibration from NVM */
bool soft_reset(Device* controller, uint8_t address) {
    // The reset bit doesn't clear itself
    if (!reg_write(controller, address, REG_CONTROL2, CONTROL2_SOFT_RESET) ||
        !reg_write(controller, address, REG_CONTROL2, 0x00)) {
        return false;
    }
    delay_millis(5);
    for (int attempt = 0; attempt < 10; attempt++) {
        uint8_t status = 0;
        if (reg_read(controller, address, REG_STATUS, &status, 1) && (status & STATUS_NVM_READY) == STATUS_NVM_READY) {
            return true;
        }
        delay_millis(1);
    }
    return false;
}

error_t probe(Device* device) {
    Device* controller = device_get_parent(device);
    const auto address = GET_CONFIG(device)->address;
    uint8_t chip_id = 0;
    if (!reg_read(controller, address, REG_CHIP_ID, &chip_id, 1) || chip_id != CHIP_ID_VALUE) {
        return ERROR_NOT_FOUND;
    }
    return ERROR_NONE;
}

error_t start(Device* device) {
    Device* controller = device_get_parent(device);
    if (controller == nullptr || device_get_type(controller) != &I2C_CONTROLLER_TYPE) {
        LOG_E(TAG, "Parent is not an I2C controller");
        return ERROR_RESOURCE;
    }

    const auto address = GET_CONFIG(device)->address;
    if (!soft_reset(controller, address)) {
        LOG_E(TAG, "0x%02X: reset failed", address);
        return ERROR_RESOURCE;
    }

    // The chip starts suspended and leaves suspend with the mode in control register 1
    if (!reg_write(controller, address, REG_CONTROL2, CONTROL2_CONFIG) ||
        !reg_write(controller, address, REG_CONTROL1, CONTROL1_CONFIG)) {
        LOG_E(TAG, "0x%02X: failed to configure measurement", address);
        return ERROR_RESOURCE;
    }

    auto* internal = tt::newObject<Qmc6309Internal>(Qmc6309Internal { .i2c_controller = controller, .address = address });
    if (internal == nullptr) {
        reg_write(controller, address, REG_CONTROL1, CONTROL1_SUSPEND);
        return ERROR_OUT_OF_MEMORY;
    }
    device_set_driver_data(device, internal);
    return ERROR_NONE;
}

error_t stop(Device* device) {
    auto* internal = static_cast<Qmc6309Internal*>(device_get_driver_data(device));
    if (internal != nullptr) {
        reg_write(internal->i2c_controller, internal->address, REG_CONTROL1, CONTROL1_SUSPEND);
        tt::deleteObject(internal);
        device_set_driver_data(device, nullptr);
    }
    return ERROR_NONE;
}

error_t read_field(Device* device, CompassData* data) {
    auto* internal = static_cast<Qmc6309Internal*>(device_get_driver_data(device));
    if (internal == nullptr) {
        return ERROR_INVALID_STATE;
    }

    // The data registers keep the last measurement until a new one replaces it
    uint8_t status = 0;
    uint8_t raw[6] = {};
    if (!reg_read(internal->i2c_controller, internal->address, REG_STATUS, &status, 1) ||
        !reg_read(internal->i2c_controller, internal->address, REG_DATA_X_LSB, raw, sizeof(raw))) {
        return ERROR_RESOURCE;
    }
    if ((status & STATUS_OVERFLOW) != 0) {
        return ERROR_RESOURCE;
    }

    auto le16s = [](const uint8_t* p) { return static_cast<int16_t>(p[0] | (p[1] << 8)); };
    const int16_t raw_x = le16s(&raw[0]);
    const int16_t raw_y = le16s(&raw[2]);
    const int16_t raw_z = le16s(&raw[4]);
    const auto overflows = [](int16_t value) { return value > OVERFLOW_LIMIT || value < -OVERFLOW_LIMIT; };
    if (overflows(raw_x) || overflows(raw_y) || overflows(raw_z)) {
        return ERROR_RESOURCE;
    }
    const float x = static_cast<float>(raw_x) * MICROTESLA_PER_LSB;
    const float y = static_cast<float>(raw_y) * MICROTESLA_PER_LSB;
    const float z = static_cast<float>(raw_z) * MICROTESLA_PER_LSB;

    const int32_t* m = GET_CONFIG(device)->mount_matrix;
    data->x = m[0] * x + m[1] * y + m[2] * z;
    data->y = m[3] * x + m[4] * y + m[5] * z;
    data->z = m[6] * x + m[7] * y + m[8] * z;
    return ERROR_NONE;
}

const CompassApi qmc6309_compass_api = {
    .read_field = read_field,
    .read_heading = nullptr,
};

} // namespace

extern "C" error_t qmc6309_read_field(Device* device, CompassData* data) {
    return read_field(device, data);
}

extern "C" {

Driver qmc6309_driver = {
    .name = "qmc6309",
    .compatible = (const char*[]) { "qst,qmc6309", nullptr },
    .start_device = start,
    .stop_device = stop,
    .probe = probe,
    .api = &qmc6309_compass_api,
    .device_type = &COMPASS_TYPE,
    .internal = nullptr
};

}
