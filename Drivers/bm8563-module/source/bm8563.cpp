// SPDX-License-Identifier: Apache-2.0
#include <drivers/bm8563.h>
#include <tactility/device.h>
#include <tactility/drivers/i2c_controller.h>
#include <tactility/log.h>

#define TAG "BM8563"

static constexpr uint8_t REG_CTRL1   = 0x00; // Control status 1
static constexpr uint8_t REG_SECONDS = 0x02; // Seconds BCD, bit 7 = VL (clock integrity)
// Registers 0x02–0x08: seconds, minutes, hours, days, weekdays, months, years

static constexpr TickType_t I2C_TIMEOUT_TICKS = pdMS_TO_TICKS(50);

#define GET_CONFIG(device) (static_cast<const Bm8563Config*>((device)->config))

// region Helpers

static uint8_t bcd_to_dec(uint8_t bcd) { return static_cast<uint8_t>((bcd >> 4) * 10 + (bcd & 0x0F)); }
static uint8_t dec_to_bcd(uint8_t dec) { return static_cast<uint8_t>(((dec / 10) << 4) | (dec % 10)); }

// endregion

// region Driver lifecycle

static error_t start(Device* device) {
    auto* i2c_controller = device_get_parent(device);
    if (device_get_type(i2c_controller) != &I2C_CONTROLLER_TYPE) {
        LOG_E(TAG, "Parent is not an I2C controller");
        return ERROR_RESOURCE;
    }

    auto address = GET_CONFIG(device)->address;

    // Clear STOP bit — chip may have been stopped after a power cycle
    if (i2c_controller_register8_set(i2c_controller, address, REG_CTRL1, 0x00, I2C_TIMEOUT_TICKS) != ERROR_NONE) {
        LOG_E(TAG, "Failed to clear STOP bit at 0x%02X", address);
        return ERROR_RESOURCE;
    }

    return ERROR_NONE;
}

static error_t stop(Device* device) {
    // RTC oscillator should continue running on battery backup
    // No action needed on driver stop
    return ERROR_NONE;
}

// endregion

extern "C" {

error_t bm8563_get_datetime(Device* device, RtcDateTime* dt) {
    auto* i2c_controller = device_get_parent(device);
    auto address = GET_CONFIG(device)->address;

    // Burst-read 7 registers starting at 0x02:
    // [0]=seconds [1]=minutes [2]=hours [3]=days [4]=weekdays [5]=months [6]=years
    uint8_t buf[7] = {};
    error_t error = i2c_controller_read_register(i2c_controller, address, REG_SECONDS, buf, sizeof(buf), I2C_TIMEOUT_TICKS);
    if (error != ERROR_NONE) return error;

    if (buf[0] & 0x80u) {
        LOG_E(TAG, "Clock integrity compromised (VL flag set) — data unreliable");
        return ERROR_INVALID_STATE;
    }
    dt->second = bcd_to_dec(buf[0] & 0x7Fu); // mask VL flag
    dt->minute = bcd_to_dec(buf[1] & 0x7Fu);
    dt->hour   = bcd_to_dec(buf[2] & 0x3Fu);
    dt->day    = bcd_to_dec(buf[3] & 0x3Fu);
    // buf[4] = weekday — ignored
    dt->month  = bcd_to_dec(buf[5] & 0x1Fu);
    bool century = (buf[5] & 0x80u) != 0;
    dt->year   = static_cast<uint16_t>(2000 + bcd_to_dec(buf[6]) + (century ? 100 : 0));

    // The PCF8563 treats every year ending in 00 as a leap year, but 2100 is not one.
    // Present the invalid 2100-02-29 as 2100-03-01 instead.
    if (dt->year == 2100 && dt->month == 2 && dt->day == 29) {
        dt->month = 3;
        dt->day = 1;
    }

    return ERROR_NONE;
}

error_t bm8563_set_datetime(Device* device, const RtcDateTime* dt) {
    if (!rtc_datetime_is_valid(dt, 2000, 2199)) {
        return ERROR_INVALID_ARGUMENT;
    }

    auto* i2c_controller = device_get_parent(device);
    auto address = GET_CONFIG(device)->address;

    bool century = (dt->year >= 2100);
    uint8_t y = static_cast<uint8_t>(century ? dt->year - 2100 : dt->year - 2000);

    uint8_t buf[7] = {};
    buf[0] = dec_to_bcd(dt->second);
    buf[1] = dec_to_bcd(dt->minute);
    buf[2] = dec_to_bcd(dt->hour);
    buf[3] = dec_to_bcd(dt->day);
    buf[4] = 0; // weekday — leave as Sunday (unused)
    buf[5] = static_cast<uint8_t>(dec_to_bcd(dt->month) | (century ? 0x80u : 0x00u));
    buf[6] = dec_to_bcd(y);

    return i2c_controller_write_register(i2c_controller, address, REG_SECONDS, buf, sizeof(buf), I2C_TIMEOUT_TICKS);
}

RtcApi bm8563_rtc_api = {
    .get_time = bm8563_get_datetime,
    .set_time = bm8563_set_datetime
};

Driver bm8563_driver = {
    .name = "bm8563",
    .compatible = (const char*[]) { "belling,bm8563", "nxp,pcf8563", nullptr },
    .start_device = start,
    .stop_device = stop,
    .probe = nullptr,
    .api = &bm8563_rtc_api,
    .device_type = &RTC_TYPE,
    .internal = nullptr
};

} // extern "C"
