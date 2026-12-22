#include "doctest.h"

#include <initializer_list>
#include <vector>

#include <tactility/device.h>
#include <tactility/device_event.h>
#include <tactility/driver.h>
#include <tactility/drivers/i2c_controller.h>
#include <tactility/drivers/spi_controller.h>

namespace {

Device* child_to_start = nullptr;
error_t stop_result = ERROR_NONE;
error_t child_start_result = ERROR_NONE;

int start(Device*) { return ERROR_NONE; }

int stop(Device*) {
    if (child_to_start != nullptr) {
        child_start_result = device_start(child_to_start);
    }
    return stop_result;
}

error_t lock(Device*) { return ERROR_NONE; }
error_t try_lock_timeout(Device*, TickType_t) { return ERROR_TIMEOUT; }

const SpiControllerApi spi_api = { .lock = lock, .try_lock = try_lock_timeout, .unlock = lock };

Driver plain_driver = {
    .name = "stop_children_plain", .compatible = (const char*[]) { "stop_children,plain", nullptr },
    .start_device = start, .stop_device = stop, .api = nullptr, .device_type = nullptr, .internal = nullptr
};

Driver i2c_driver = {
    .name = "stop_children_i2c", .compatible = (const char*[]) { "stop_children,i2c", nullptr },
    .start_device = start, .stop_device = stop, .api = nullptr, .device_type = &I2C_CONTROLLER_TYPE, .internal = nullptr
};

Driver spi_driver = {
    .name = "stop_children_spi", .compatible = (const char*[]) { "stop_children,spi", nullptr },
    .start_device = start, .stop_device = stop, .api = &spi_api, .device_type = &SPI_CONTROLLER_TYPE, .internal = nullptr
};

struct Fixture {
    Driver* parent_driver;
    Device parent = { .name = "stop_children_parent" };
    Device child = { .name = "stop_children_child" };

    Fixture(Driver* driver, uint32_t child_flags) : parent_driver(driver) {
        child_to_start = nullptr;
        REQUIRE_EQ(driver_construct_add(&plain_driver), ERROR_NONE);
        if (parent_driver != &plain_driver) {
            REQUIRE_EQ(driver_construct_add(parent_driver), ERROR_NONE);
        }
        REQUIRE_EQ(device_construct_add_start(&parent, parent_driver->compatible[0]), ERROR_NONE);
        child.parent = &parent;
        child.flags = child_flags;
        REQUIRE_EQ(device_construct_add_start(&child, "stop_children,plain"), ERROR_NONE);
    }

    ~Fixture() {
        child_to_start = nullptr;
        for (Device* device : { &child, &parent }) {
            CHECK_EQ(device_stop(device), ERROR_NONE);
            CHECK_EQ(device_remove(device), ERROR_NONE);
            CHECK_EQ(device_destruct(device), ERROR_NONE);
        }
        if (parent_driver != &plain_driver) {
            CHECK_EQ(driver_remove_destruct(parent_driver), ERROR_NONE);
        }
        CHECK_EQ(driver_remove_destruct(&plain_driver), ERROR_NONE);
    }
};

/** Records the events of one device, and stops another device when that device is stopping */
struct Listener {
    Device* device;
    Device* stop_with = nullptr;
    std::vector<DeviceEvent> events;
    bool ready_after_failure = false;

    EventSubscription* subscription = nullptr;

    explicit Listener(Device* device) : device(device) { REQUIRE_EQ(event_subscribe_callback(device_event_channel(), device, on_event, this, &subscription), ERROR_NONE); }
    ~Listener() { event_unsubscribe(subscription); }

    static void on_event(const void*, const void* data, size_t, void* context) {
        auto* listener = static_cast<Listener*>(context);
        const auto& [device, event] = *static_cast<const DeviceEventInfo*>(data);
        listener->events.push_back(event);
        if (event == DEVICE_EVENT_STOPPING && listener->stop_with != nullptr) {
            CHECK_EQ(device_stop(listener->stop_with), ERROR_NONE);
        } else if (event == DEVICE_EVENT_STOP_FAILED) {
            listener->ready_after_failure = device_is_ready(device);
        }
    }
};

} // namespace

TEST_CASE("device_stop should refuse to stop a bus with a running child") {
    Fixture fixture(&i2c_driver, 0);
    CHECK_EQ(device_stop(&fixture.parent), ERROR_RESOURCE_BUSY);
    CHECK(device_is_ready(&fixture.parent));
    CHECK_EQ(device_stop(&fixture.child), ERROR_NONE);
    CHECK_EQ(device_stop(&fixture.parent), ERROR_NONE);
}

TEST_CASE("device_stop should refuse to stop a device with a running child from the devicetree") {
    Fixture fixture(&plain_driver, DEVICE_FLAG_DTS);
    CHECK_EQ(device_stop(&fixture.parent), ERROR_RESOURCE_BUSY);
    CHECK_EQ(device_stop(&fixture.child), ERROR_NONE);
    CHECK_EQ(device_stop(&fixture.parent), ERROR_NONE);
}

TEST_CASE("device_stop should leave the children that a driver created to the driver") {
    Fixture fixture(&plain_driver, 0);
    CHECK_EQ(device_stop(&fixture.parent), ERROR_NONE);
}

TEST_CASE("device_start should fail while the parent is being stopped") {
    Fixture fixture(&i2c_driver, 0);
    REQUIRE_EQ(device_stop(&fixture.child), ERROR_NONE);
    child_to_start = &fixture.child;
    CHECK_EQ(device_stop(&fixture.parent), ERROR_NONE);
    CHECK_EQ(child_start_result, ERROR_RESOURCE_BUSY);
    CHECK_FALSE(device_is_ready(&fixture.child));
}

TEST_CASE("device_stop should fail while an SPI bus is locked") {
    Fixture fixture(&spi_driver, 0);
    REQUIRE_EQ(device_stop(&fixture.child), ERROR_NONE);
    // A lock that wasn't taken doesn't keep the bus in use
    CHECK_EQ(spi_controller_try_lock(&fixture.parent, 0), ERROR_TIMEOUT);
    REQUIRE_EQ(spi_controller_lock(&fixture.parent), ERROR_NONE);
    CHECK_EQ(device_stop(&fixture.parent), ERROR_RESOURCE_BUSY);
    CHECK_EQ(spi_controller_unlock(&fixture.parent), ERROR_NONE);
    CHECK_EQ(device_stop(&fixture.parent), ERROR_NONE);
    CHECK_EQ(spi_controller_lock(&fixture.parent), ERROR_INVALID_STATE);
}

TEST_CASE("device_stop should succeed when a listener stops the running child") {
    Fixture fixture(&i2c_driver, 0);
    Listener listener(&fixture.parent);
    listener.stop_with = &fixture.child;
    CHECK_EQ(device_stop(&fixture.parent), ERROR_NONE);
    CHECK_EQ(listener.events, std::vector { DEVICE_EVENT_STOPPING, DEVICE_EVENT_STOPPED });
}

TEST_CASE("device_stop should tell the listeners that it failed because of a running child") {
    Fixture fixture(&i2c_driver, 0);
    Listener listener(&fixture.parent);
    CHECK_EQ(device_stop(&fixture.parent), ERROR_RESOURCE_BUSY);
    CHECK_EQ(listener.events, std::vector { DEVICE_EVENT_STOPPING, DEVICE_EVENT_STOP_FAILED });
    CHECK(listener.ready_after_failure);
    CHECK_FALSE(device_is_stopping(&fixture.parent));
}

TEST_CASE("device_stop should tell the listeners that the driver failed to stop") {
    Fixture fixture(&plain_driver, 0);
    Listener listener(&fixture.parent);
    stop_result = ERROR_RESOURCE;
    CHECK_EQ(device_stop(&fixture.parent), ERROR_RESOURCE);
    stop_result = ERROR_NONE;
    CHECK_EQ(listener.events, std::vector { DEVICE_EVENT_STOPPING, DEVICE_EVENT_STOP_FAILED });
    CHECK(listener.ready_after_failure);
    CHECK_FALSE(device_is_stopping(&fixture.parent));
}
