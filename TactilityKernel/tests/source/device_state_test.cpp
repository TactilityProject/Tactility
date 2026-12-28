#include "doctest.h"

#include <tactility/device.h>
#include <tactility/device_event.h>
#include <tactility/driver.h>

// The table of the device lifecycle in device.h

namespace {

Device* g_device = nullptr;
bool g_checked_starting = false;
bool g_checked_stopping = false;
bool g_checked_removing = false;

int start(Device* device) {
    if (device == g_device) {
        CHECK_EQ(device_add(device), ERROR_INVALID_STATE);
        CHECK_EQ(device_start(device), ERROR_RESOURCE_BUSY);
        CHECK_EQ(device_stop(device), ERROR_NONE);
        CHECK_EQ(device_remove(device), ERROR_INVALID_STATE);
        CHECK_EQ(device_destruct(device), ERROR_INVALID_STATE);
        g_checked_starting = true;
    }
    return ERROR_NONE;
}

int stop(Device* device) {
    if (device == g_device) {
        CHECK_EQ(device_add(device), ERROR_INVALID_STATE);
        CHECK_EQ(device_start(device), ERROR_NONE);
        CHECK_EQ(device_stop(device), ERROR_RESOURCE_BUSY);
        CHECK_EQ(device_remove(device), ERROR_INVALID_STATE);
        CHECK_EQ(device_destruct(device), ERROR_INVALID_STATE);
        g_checked_stopping = true;
    }
    return ERROR_NONE;
}

void on_event(const void*, const void* data, size_t, void*) {
    const auto& [device, event] = *static_cast<const DeviceEventInfo*>(data);
    if (device == g_device && event == DEVICE_EVENT_REMOVED) {
        CHECK_EQ(device_add(device), ERROR_INVALID_STATE);
        CHECK_EQ(device_start(device), ERROR_INVALID_STATE);
        CHECK_EQ(device_stop(device), ERROR_INVALID_STATE);
        CHECK_EQ(device_remove(device), ERROR_INVALID_STATE);
        CHECK_EQ(device_destruct(device), ERROR_INVALID_STATE);
        g_checked_removing = true;
    }
}

Driver state_driver = {
    .name = "device_state", .compatible = (const char*[]) { "device_state,test", nullptr },
    .start_device = start, .stop_device = stop, .api = nullptr, .device_type = nullptr, .internal = nullptr
};

} // namespace

TEST_CASE("device calls return what the lifecycle table says in every state") {
    REQUIRE_EQ(driver_construct_add(&state_driver), ERROR_NONE);
    EventSubscription* subscription = nullptr;
    REQUIRE_EQ(event_subscribe_callback(device_event_channel(), nullptr, on_event, nullptr, &subscription), ERROR_NONE);
    Device device = { .name = "device_state" };
    g_device = &device;
    g_checked_starting = g_checked_stopping = g_checked_removing = false;

    // Constructed
    REQUIRE_EQ(device_construct(&device), ERROR_NONE);
    device_set_driver(&device, &state_driver);
    CHECK_EQ(device_start(&device), ERROR_INVALID_STATE);
    CHECK_EQ(device_stop(&device), ERROR_INVALID_STATE);
    CHECK_EQ(device_remove(&device), ERROR_INVALID_STATE);
    REQUIRE_EQ(device_add(&device), ERROR_NONE);

    // Added
    CHECK_EQ(device_add(&device), ERROR_INVALID_STATE);
    CHECK_EQ(device_stop(&device), ERROR_NONE);
    CHECK_EQ(device_destruct(&device), ERROR_INVALID_STATE);
    CHECK(device_is_added(&device));
    CHECK_FALSE(device_is_ready(&device));
    REQUIRE_EQ(device_start(&device), ERROR_NONE);
    CHECK(g_checked_starting);

    // Started
    CHECK_EQ(device_add(&device), ERROR_INVALID_STATE);
    CHECK_EQ(device_start(&device), ERROR_NONE);
    CHECK_EQ(device_remove(&device), ERROR_INVALID_STATE);
    CHECK_EQ(device_destruct(&device), ERROR_INVALID_STATE);
    CHECK(device_is_ready(&device));
    REQUIRE_EQ(device_stop(&device), ERROR_NONE);
    CHECK(g_checked_stopping);

    // Added again
    CHECK_FALSE(device_is_ready(&device));
    REQUIRE_EQ(device_remove(&device), ERROR_NONE);
    CHECK(g_checked_removing);

    // Constructed again
    CHECK_FALSE(device_is_added(&device));
    CHECK_EQ(device_start(&device), ERROR_INVALID_STATE);
    CHECK_EQ(device_destruct(&device), ERROR_NONE);

    g_device = nullptr;
    event_unsubscribe(subscription);
    CHECK_EQ(driver_remove_destruct(&state_driver), ERROR_NONE);
}
