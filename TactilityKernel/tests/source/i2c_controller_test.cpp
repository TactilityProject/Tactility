#include "doctest.h"

#include <atomic>

#include <tactility/concurrent/thread.h>
#include <tactility/delay.h>
#include <tactility/device.h>
#include <tactility/driver.h>
#include <tactility/drivers/i2c_controller.h>

namespace {

std::atomic<uint8_t> reg_value { 0 };
std::atomic<TickType_t> write_timeout { 0 };

error_t read_register(Device*, uint8_t, uint8_t, uint8_t* data, size_t, TickType_t) {
    *data = reg_value;
    // Lets another task run between the read and the write
    delay_ticks(1);
    return ERROR_NONE;
}

error_t write_register(Device*, uint8_t, uint8_t, const uint8_t* data, uint16_t, TickType_t timeout) {
    reg_value = *data;
    write_timeout = timeout;
    return ERROR_NONE;
}

const I2cControllerApi i2c_api = {
    .read_register = read_register,
    .write_register = write_register,
};

Driver i2c_driver = {
    .name = "i2c_test_driver",
    .compatible = (const char*[]) { "i2c_controller_test", nullptr },
    .start_device = [](Device*) -> error_t { return ERROR_NONE; },
    .stop_device = [](Device*) -> error_t { return ERROR_NONE; },
    .probe = nullptr,
    .api = &i2c_api,
    .device_type = &I2C_CONTROLLER_TYPE,
    .internal = nullptr,
};

struct Updater {
    Device* device;
    uint8_t bits;
    int lost = 0;
};

int32_t toggle_bits(void* context) {
    auto* updater = static_cast<Updater*>(context);
    for (int i = 0; i < 20; i++) {
        i2c_controller_register8_set_bits(updater->device, 0x20, 0, updater->bits, portMAX_DELAY);
        updater->lost += (reg_value & updater->bits) != updater->bits;
        i2c_controller_register8_reset_bits(updater->device, 0x20, 0, updater->bits, portMAX_DELAY);
        updater->lost += (reg_value & updater->bits) != 0;
    }
    return 0;
}

}

TEST_CASE("bit updates of one register from several tasks don't undo each other") {
    REQUIRE_EQ(driver_construct_add(&i2c_driver), ERROR_NONE);
    Device device = { .name = "i2c_test", .config = nullptr, .parent = nullptr };
    REQUIRE_EQ(device_construct_add_start(&device, "i2c_controller_test"), ERROR_NONE);
    reg_value = 0x80;

    Updater updaters[] = { { &device, 0x01 }, { &device, 0x06 } };
    Thread* threads[2];
    for (int i = 0; i < 2; i++) {
        threads[i] = thread_alloc_full("updater", 4096, toggle_bits, &updaters[i], tskNO_AFFINITY);
        REQUIRE_EQ(thread_start(threads[i]), ERROR_NONE);
    }
    for (auto* thread : threads) {
        REQUIRE_EQ(thread_join(thread, portMAX_DELAY, 1), ERROR_NONE);
        thread_free(thread);
    }

    CHECK_EQ(updaters[0].lost, 0);
    CHECK_EQ(updaters[1].lost, 0);
    CHECK_EQ(reg_value.load(), 0x80);
    CHECK_EQ(write_timeout.load(), portMAX_DELAY);

    // The read takes a tick of the timeout
    CHECK_EQ(i2c_controller_register8_set_bits(&device, 0x20, 0, 0x01, 1), ERROR_TIMEOUT);
    CHECK_EQ(reg_value.load(), 0x80);
    CHECK_EQ(i2c_controller_register8_set_bits(&device, 0x20, 0, 0x01, 1000), ERROR_NONE);
    CHECK_EQ(reg_value.load(), 0x81);
    CHECK_LT(write_timeout.load(), 1000);

    CHECK_EQ(device_stop(&device), ERROR_NONE);
    CHECK_EQ(device_remove(&device), ERROR_NONE);
    CHECK_EQ(device_destruct(&device), ERROR_NONE);
    CHECK_EQ(driver_remove_destruct(&i2c_driver), ERROR_NONE);
}
