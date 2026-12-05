// SPDX-License-Identifier: Apache-2.0
#include <gps_uart/gps_uart.h>
#include <gps_uart/module.h>

#include <tactility/device.h>
#include <tactility/device_listener.h>
#include <tactility/driver.h>
#include <tactility/module.h>

extern "C" {

extern Driver gps_uart_driver;

void gps_uart_free_device_data(Device* device);

// The driver data outlives stopping the device, so it's freed when the device is removed
static void on_device_event(Device* device, DeviceEvent event, void*) {
    if (event == DEVICE_EVENT_REMOVED && device_get_driver(device) == &gps_uart_driver) {
        gps_uart_free_device_data(device);
    }
}

static error_t start() {
    device_listener_add(on_device_event, nullptr);
    return ERROR_NONE;
}

static error_t stop() {
    device_listener_remove(on_device_event, nullptr);
    return ERROR_NONE;
}

static Driver* const gps_uart_drivers[] = {
    &gps_uart_driver,
    nullptr
};

static const ModuleSymbol gps_uart_symbols[] = {
    DEFINE_MODULE_SYMBOL(gps_uart_mark_unconfigured),
    MODULE_SYMBOL_TERMINATOR
};

Module gps_uart_module = {
    .name = "gps-uart",
    .start = start,
    .stop = stop,
    .drivers = gps_uart_drivers,
    .symbols = gps_uart_symbols,
    .internal = nullptr
};

}
