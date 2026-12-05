// SPDX-License-Identifier: Apache-2.0
#include <drivers/lsm6ds3.h>
#include <tactility/device.h>
#include <tactility/drivers/i2c_controller.h>
#include <tactility/log.h>

#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include <cstdlib>

#define TAG "LSM6DS3"

// Register map
static constexpr uint8_t REG_WHO_AM_I  = 0x0F; // chip ID - expect 0x6A
static constexpr uint8_t REG_CTRL1_XL  = 0x10; // accelerometer ODR/range
static constexpr uint8_t REG_CTRL2_G   = 0x11; // gyroscope ODR/range
static constexpr uint8_t REG_CTRL3_C   = 0x12; // block data update / auto-increment / reset
static constexpr uint8_t REG_OUT_TEMP_L = 0x20;
static constexpr uint8_t REG_OUTX_L_G  = 0x22;
static constexpr uint8_t REG_OUTX_L_XL = 0x28;

static constexpr uint8_t WHO_AM_I_LSM6DS3 = 0x69;
static constexpr uint8_t WHO_AM_I_LSM6DS3TR_C = 0x6A;
static constexpr uint8_t WHO_AM_I_ATTEMPTS = 5;

// 104 Hz output data rate, ±8 g full scale (CTRL1_XL: ODR_XL = 0100, FS_XL = 11)
static constexpr uint8_t CTRL1_XL_VALUE = 0x4C;
// 104 Hz output data rate, ±2000 °/s full scale (CTRL2_G: ODR_G = 0100, FS_G = 11)
static constexpr uint8_t CTRL2_G_VALUE = 0x4C;
// Block data update + register auto-increment
static constexpr uint8_t CTRL3_C_VALUE = 0x44;

// Datasheet sensitivity for the configured ranges
static constexpr float ACCEL_SCALE = 0.000244f; // g per LSB (±8 g)
static constexpr float GYRO_SCALE = 0.070f;     // °/s per LSB (±2000 °/s)

static constexpr TickType_t I2C_TIMEOUT_TICKS = pdMS_TO_TICKS(10);

#define GET_CONFIG(device) (static_cast<const Lsm6ds3Config*>((device)->config))

struct Lsm6ds3Internal {
    bool is_tr_c;
};

// Applies the devicetree mount matrix (sensor frame -> device frame) to a 3-axis reading.
// Flat row-major [9]: x' = m0*x + m1*y + m2*z, y' = m3*x + m4*y + m5*z, z' = m6*x + m7*y + m8*z.
static void apply_mount_matrix(const Lsm6ds3Config& config, float& x, float& y, float& z) {
    const int32_t* m = config.mount_matrix;
    const float rx = m[0] * x + m[1] * y + m[2] * z;
    const float ry = m[3] * x + m[4] * y + m[5] * z;
    const float rz = m[6] * x + m[7] * y + m[8] * z;
    x = rx;
    y = ry;
    z = rz;
}

static int16_t to_i16_le(const uint8_t* data) {
    return static_cast<int16_t>(
        static_cast<uint16_t>(data[1]) << 8 | data[0]
    );
}

static error_t read_axis_data(Device* device, uint8_t start_register, float* x, float* y, float* z, float scale) {
    auto* i2c_controller = device_get_parent(device);
    const auto address = GET_CONFIG(device)->address;

    uint8_t buffer[6] = {};
    error_t error = i2c_controller_read_register(
        i2c_controller,
        address,
        start_register,
        buffer,
        sizeof(buffer),
        I2C_TIMEOUT_TICKS
    );
    if (error != ERROR_NONE) {
        return error;
    }

    *x = to_i16_le(buffer) * scale;
    *y = to_i16_le(buffer + 2) * scale;
    *z = to_i16_le(buffer + 4) * scale;
    return ERROR_NONE;
}

static error_t start(Device* device) {
    auto* i2c_controller = device_get_parent(device);
    if (device_get_type(i2c_controller) != &I2C_CONTROLLER_TYPE) {
        LOG_E(TAG, "Parent is not an I2C controller");
        return ERROR_RESOURCE;
    }

    auto* internal = static_cast<Lsm6ds3Internal*>(malloc(sizeof(Lsm6ds3Internal)));
    if (internal == nullptr) {
        return ERROR_OUT_OF_MEMORY;
    }

    const auto address = GET_CONFIG(device)->address;

    // The sensor can take a moment to answer after power-up.
    uint8_t who_am_i = 0;
    for (int i = 0; i < WHO_AM_I_ATTEMPTS; i++) {
        if (i2c_controller_register8_get(i2c_controller, address, REG_WHO_AM_I, &who_am_i, I2C_TIMEOUT_TICKS) == ERROR_NONE) {
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }

    if (who_am_i != WHO_AM_I_LSM6DS3 && who_am_i != WHO_AM_I_LSM6DS3TR_C) {
        LOG_E(TAG, "WHO_AM_I mismatch: got 0x%02X, expected 0x%02X (LSM6DS3) or 0x%02X (LSM6DS3TR-C)",
            who_am_i, WHO_AM_I_LSM6DS3, WHO_AM_I_LSM6DS3TR_C);
        free(internal);
        return ERROR_RESOURCE;
    }

    // Software reset, then wait for the sensor to reboot.
    if (i2c_controller_register8_set(i2c_controller, address, REG_CTRL3_C, 0x01, I2C_TIMEOUT_TICKS) != ERROR_NONE) {
        free(internal);
        return ERROR_RESOURCE;
    }
    vTaskDelay(pdMS_TO_TICKS(20));

    if (i2c_controller_register8_set(i2c_controller, address, REG_CTRL3_C, CTRL3_C_VALUE, I2C_TIMEOUT_TICKS) != ERROR_NONE) {
        free(internal);
        return ERROR_RESOURCE;
    }
    if (i2c_controller_register8_set(i2c_controller, address, REG_CTRL1_XL, CTRL1_XL_VALUE, I2C_TIMEOUT_TICKS) != ERROR_NONE) {
        free(internal);
        return ERROR_RESOURCE;
    }
    if (i2c_controller_register8_set(i2c_controller, address, REG_CTRL2_G, CTRL2_G_VALUE, I2C_TIMEOUT_TICKS) != ERROR_NONE) {
        // The accelerometer was already enabled; put it back to sleep before reporting failure.
        (void)i2c_controller_register8_set(i2c_controller, address, REG_CTRL1_XL, 0x00, I2C_TIMEOUT_TICKS);
        free(internal);
        return ERROR_RESOURCE;
    }

    internal->is_tr_c = who_am_i == WHO_AM_I_LSM6DS3TR_C;
    device_set_driver_data(device, internal);

    vTaskDelay(pdMS_TO_TICKS(10));
    return ERROR_NONE;
}

static error_t stop(Device* device) {
    auto* i2c_controller = device_get_parent(device);
    if (device_get_type(i2c_controller) != &I2C_CONTROLLER_TYPE) {
        LOG_E(TAG, "Parent is not an I2C controller");
        return ERROR_RESOURCE;
    }

    auto* internal = static_cast<Lsm6ds3Internal*>(device_get_driver_data(device));
    const auto address = GET_CONFIG(device)->address;
    // Attempt both writes; a partial stop must fail so the framework can retry it.
    const error_t accel_error = i2c_controller_register8_set(i2c_controller, address, REG_CTRL1_XL, 0x00, I2C_TIMEOUT_TICKS);
    const error_t gyro_error = i2c_controller_register8_set(i2c_controller, address, REG_CTRL2_G, 0x00, I2C_TIMEOUT_TICKS);

    if (accel_error != ERROR_NONE || gyro_error != ERROR_NONE) {
        // Keep the variant state: the framework retries stop(), and a temperature read must
        // still use the correct sensitivity in the meantime.
        return accel_error != ERROR_NONE ? accel_error : gyro_error;
    }

    device_set_driver_data(device, nullptr);
    free(internal);
    return ERROR_NONE;
}

extern "C" {

error_t lsm6ds3_read_accel(Device* device, ImuAccelData* data) {
    float x, y, z;
    error_t error = read_axis_data(device, REG_OUTX_L_XL, &x, &y, &z, ACCEL_SCALE);
    if (error != ERROR_NONE) {
        return error;
    }

    apply_mount_matrix(*GET_CONFIG(device), x, y, z);
    data->ax = x;
    data->ay = y;
    data->az = z;
    return ERROR_NONE;
}

error_t lsm6ds3_read_gyro(Device* device, ImuGyroData* data) {
    float x, y, z;
    error_t error = read_axis_data(device, REG_OUTX_L_G, &x, &y, &z, GYRO_SCALE);
    if (error != ERROR_NONE) {
        return error;
    }

    apply_mount_matrix(*GET_CONFIG(device), x, y, z);
    data->gx = x;
    data->gy = y;
    data->gz = z;
    return ERROR_NONE;
}

error_t lsm6ds3_read_temperature(Device* device, float* temperature_c) {
    auto* i2c_controller = device_get_parent(device);
    const auto address = GET_CONFIG(device)->address;

    uint8_t buffer[2] = {};
    error_t error = i2c_controller_read_register(
        i2c_controller,
        address,
        REG_OUT_TEMP_L,
        buffer,
        sizeof(buffer),
        I2C_TIMEOUT_TICKS
    );
    if (error != ERROR_NONE) {
        return error;
    }

    const int16_t raw = to_i16_le(buffer);
    // LSM6DS3 uses 16 LSB/°C; LSM6DS3TR-C uses 256 LSB/°C. Both have a 25 °C offset.
    auto* internal = static_cast<Lsm6ds3Internal*>(device_get_driver_data(device));
    const float counts_per_degree = (internal != nullptr && !internal->is_tr_c) ? 16.0f : 256.0f;
    *temperature_c = static_cast<float>(raw) / counts_per_degree + 25.0f;
    return ERROR_NONE;
}

ImuApi lsm6ds3_imu_api = {
    .read_accel = lsm6ds3_read_accel,
    .read_gyro = lsm6ds3_read_gyro,
    .read_temperature = lsm6ds3_read_temperature
};

Driver lsm6ds3_driver = {
    .name = "lsm6ds3",
    .compatible = (const char*[]) { "st,lsm6ds3tr-c", "st,lsm6ds3", nullptr },
    .start_device = start,
    .stop_device = stop,
    .probe = nullptr,
    .api = &lsm6ds3_imu_api,
    .device_type = &IMU_TYPE,
    .internal = nullptr
};

} // extern "C"
