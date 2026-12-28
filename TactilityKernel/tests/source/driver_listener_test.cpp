// SPDX-License-Identifier: Apache-2.0
#include "doctest.h"

#include <tactility/driver.h>
#include <tactility/driver_listener.h>

namespace {

int added_calls = 0;
Driver* added_driver = nullptr;

void on_driver_event(Driver* driver, DriverEvent event, void* context) {
    if (event == DRIVER_EVENT_ADDED && context == &added_calls) {
        added_calls++;
        added_driver = driver;
    }
}

const char* listener_test_compatible[] = { "test,driver-listener", nullptr };

Driver listener_test_driver = {
    .name = "driver_listener_test",
    .compatible = listener_test_compatible,
    .start_device = nullptr,
    .stop_device = nullptr,
    .probe = nullptr,
    .api = nullptr,
    .device_type = nullptr,
    .internal = nullptr,
};

} // namespace

TEST_CASE("driver_listener is told when a driver is added, until it is removed") {
    added_calls = 0;
    driver_listener_add(on_driver_event, &added_calls);
    REQUIRE_EQ(driver_construct_add(&listener_test_driver), ERROR_NONE);
    CHECK_EQ(added_calls, 1);
    CHECK_EQ(added_driver, &listener_test_driver);
    CHECK_EQ(driver_remove_destruct(&listener_test_driver), ERROR_NONE);

    driver_listener_remove(on_driver_event, &added_calls);
    REQUIRE_EQ(driver_construct_add(&listener_test_driver), ERROR_NONE);
    CHECK_EQ(added_calls, 1);
    CHECK_EQ(driver_remove_destruct(&listener_test_driver), ERROR_NONE);
}
