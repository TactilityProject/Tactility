// SPDX-License-Identifier: Apache-2.0
#include <drivers/rx8025t.h>
#include <tactility/device.h>
#include <tactility/drivers/i2c_controller.h>
#include <tactility/log.h>

#define TAG "RX8025T"

// Seconds, minutes, hours, weekday, day, month and year in 0x00 to 0x06
static constexpr uint8_t REG_SECONDS = 0x00;
static constexpr uint8_t REG_EXTENSION = 0x0D;
static constexpr uint8_t REG_FLAG = 0x0E;
static constexpr uint8_t REG_CONTROL = 0x0F;

// The supply voltage was too low for the temperature compensation
static constexpr uint8_t FLAG_VDET = 1U << 0;
// The supply voltage was too low to keep the time
static constexpr uint8_t FLAG_VLF = 1U << 1;
// Temperature compensation every 2 seconds, interrupts disabled
static constexpr uint8_t CONTROL_DEFAULT = 1U << 6;
// The weekday register has one bit per day, and exactly one must be set
static constexpr uint8_t WEEKDAY_UNUSED = 1U << 0;

static constexpr TickType_t I2C_TIMEOUT_TICKS = pdMS_TO_TICKS(50);

#define GET_CONFIG(device) (static_cast<const Rx8025tConfig*>((device)->config))

static uint8_t bcd_to_dec(uint8_t bcd) { return static_cast<uint8_t>((bcd >> 4) * 10 + (bcd & 0x0F)); }
static uint8_t dec_to_bcd(uint8_t dec) { return static_cast<uint8_t>(((dec / 10) << 4) | (dec % 10)); }

static error_t start(Device* device) {
    auto* i2c_controller = device_get_parent(device);
    if (device_get_type(i2c_controller) != &I2C_CONTROLLER_TYPE) {
        LOG_E(TAG, "Parent is not an I2C controller");
        return ERROR_RESOURCE;
    }

    auto address = GET_CONFIG(device)->address;

    uint8_t flags = 0;
    if (i2c_controller_register8_get(i2c_controller, address, REG_FLAG, &flags, I2C_TIMEOUT_TICKS) != ERROR_NONE) {
        LOG_E(TAG, "Failed to read flags at 0x%02X", address);
        return ERROR_RESOURCE;
    }

    // The registers are undefined after a power loss. VLF stays set until the time is set.
    if (flags & FLAG_VLF) {
        if (i2c_controller_register8_set(i2c_controller, address, REG_EXTENSION, 0x00, I2C_TIMEOUT_TICKS) != ERROR_NONE ||
            i2c_controller_register8_set(i2c_controller, address, REG_CONTROL, CONTROL_DEFAULT, I2C_TIMEOUT_TICKS) != ERROR_NONE) {
            LOG_E(TAG, "Failed to initialize registers");
            return ERROR_RESOURCE;
        }
    }

    return ERROR_NONE;
}

static error_t stop(Device*) {
    // The clock keeps running on the backup supply
    return ERROR_NONE;
}

extern "C" {

error_t rx8025t_get_datetime(Device* device, RtcDateTime* dt) {
    auto* i2c_controller = device_get_parent(device);
    auto address = GET_CONFIG(device)->address;

    uint8_t flags = 0;
    error_t error = i2c_controller_register8_get(i2c_controller, address, REG_FLAG, &flags, I2C_TIMEOUT_TICKS);
    if (error != ERROR_NONE) return error;

    if (flags & FLAG_VLF) {
        LOG_W(TAG, "Power was lost since the time was set");
        return ERROR_INVALID_STATE;
    }

    uint8_t buf[7] = {};
    error = i2c_controller_read_register(i2c_controller, address, REG_SECONDS, buf, sizeof(buf), I2C_TIMEOUT_TICKS);
    if (error != ERROR_NONE) return error;

    dt->second = bcd_to_dec(buf[0] & 0x7Fu);
    dt->minute = bcd_to_dec(buf[1] & 0x7Fu);
    dt->hour = bcd_to_dec(buf[2] & 0x3Fu);
    dt->day = bcd_to_dec(buf[4] & 0x3Fu);
    dt->month = bcd_to_dec(buf[5] & 0x1Fu);
    dt->year = static_cast<uint16_t>(2000 + bcd_to_dec(buf[6]));

    return ERROR_NONE;
}

error_t rx8025t_set_datetime(Device* device, const RtcDateTime* dt) {
    if (!rtc_datetime_is_valid(dt, 2000, 2099)) {
        return ERROR_INVALID_ARGUMENT;
    }

    auto* i2c_controller = device_get_parent(device);
    auto address = GET_CONFIG(device)->address;

    uint8_t buf[7] = {};
    buf[0] = dec_to_bcd(dt->second);
    buf[1] = dec_to_bcd(dt->minute);
    buf[2] = dec_to_bcd(dt->hour);
    buf[3] = WEEKDAY_UNUSED;
    buf[4] = dec_to_bcd(dt->day);
    buf[5] = dec_to_bcd(dt->month);
    buf[6] = dec_to_bcd(static_cast<uint8_t>(dt->year - 2000));

    error_t error = i2c_controller_write_register(i2c_controller, address, REG_SECONDS, buf, sizeof(buf), I2C_TIMEOUT_TICKS);
    if (error != ERROR_NONE) return error;

    return i2c_controller_register8_reset_bits(i2c_controller, address, REG_FLAG, FLAG_VLF | FLAG_VDET, I2C_TIMEOUT_TICKS);
}

RtcApi rx8025t_rtc_api = {
    .get_time = rx8025t_get_datetime,
    .set_time = rx8025t_set_datetime
};

Driver rx8025t_driver = {
    .name = "rx8025t",
    .compatible = (const char*[]) { "epson,rx8025t", nullptr },
    .start_device = start,
    .stop_device = stop,
    .probe = nullptr,
    .api = &rx8025t_rtc_api,
    .device_type = &RTC_TYPE,
    .internal = nullptr
};

} // extern "C"
