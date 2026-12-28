// SPDX-License-Identifier: Apache-2.0
#include <tactility/module.h>

error_t platform_posix_start_partitions();
void platform_posix_start_network();
void platform_posix_stop_network();

static error_t platform_posix_start() {
    const error_t error = platform_posix_start_partitions();
    if (error != ERROR_NONE) {
        return error;
    }
    platform_posix_start_network();
    return ERROR_NONE;
}

static error_t platform_posix_stop() {
    platform_posix_stop_network();
    return ERROR_NONE;
}

extern "C" {

extern Driver posix_uart_driver;
extern Driver posix_i2c_driver;
#ifdef __linux__
extern Driver linux_gpio_driver;
#endif

static Driver* const platform_posix_drivers[] = {
    &posix_uart_driver,
    &posix_i2c_driver,
#ifdef __linux__
    &linux_gpio_driver,
#endif
    nullptr
};

Module platform_posix_module = {
    .name = "platform-posix",
    .start = platform_posix_start,
    .stop = platform_posix_stop,
    .drivers = platform_posix_drivers,
    .symbols = nullptr,
    .internal = nullptr,
};

}
