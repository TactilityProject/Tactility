#include "doctest.h"

#include <tactility/device.h>
#include <tactility/driver.h>

#include <cstring>
#include <string>

namespace {

struct TestConfig {
    int value;
};

int start(Device*) { return ERROR_NONE; }
int stop(Device*) { return ERROR_NONE; }

Driver create_driver = {
    .name = "device_create", .compatible = (const char*[]) { "device_create,test", nullptr },
    .start_device = start, .stop_device = stop, .api = nullptr, .device_type = nullptr, .internal = nullptr
};

/** A parent that can only be destructed after its children from device_create() were freed, as they hold a reference to it */
struct Parent {
    Device device = { .name = "device_create_parent" };

    Parent() {
        REQUIRE_EQ(driver_construct_add(&create_driver), ERROR_NONE);
        REQUIRE_EQ(device_construct(&device), ERROR_NONE);
        REQUIRE_EQ(device_add(&device), ERROR_NONE);
    }

    ~Parent() {
        CHECK_EQ(device_remove(&device), ERROR_NONE);
        CHECK_EQ(device_destruct(&device), ERROR_NONE);
        CHECK_EQ(driver_remove_destruct(&create_driver), ERROR_NONE);
    }
};

Device* create_started(Device* parent, const char* name, const TestConfig& config) {
    Device* device = nullptr;
    REQUIRE_EQ(device_create(parent, name, &config, sizeof(config), &device), ERROR_NONE);
    device_set_driver(device, &create_driver);
    REQUIRE_EQ(device_add(device), ERROR_NONE);
    REQUIRE_EQ(device_start(device), ERROR_NONE);
    return device;
}

} // namespace

TEST_CASE("device_create copies the name and the configuration") {
    Parent parent;
    char name[] = "created_device";
    TestConfig config { 42 };
    Device* device = create_started(&parent.device, name, config);
    strcpy(name, "changed");
    config.value = 0;

    CHECK_EQ(std::string(device->name), "created_device");
    CHECK_EQ(static_cast<const TestConfig*>(device->config)->value, 42);
    CHECK_EQ(device->parent, &parent.device);
    CHECK((device->flags & DEVICE_FLAG_DYNAMIC) != 0);
    Device* found = nullptr;
    REQUIRE_EQ(device_get_by_name("created_device", &found), ERROR_NONE);
    CHECK_EQ(found, device);
    device_put(found);

    CHECK_EQ(device_destroy(device), ERROR_NONE);
}

TEST_CASE("device_destroy frees the device when no reference is held") {
    Parent parent;
    Device* device = create_started(&parent.device, "created_device", { 1 });
    CHECK_EQ(device_destroy(device), ERROR_NONE);
    Device* found = nullptr;
    CHECK_EQ(device_get_by_name("created_device", &found), ERROR_NOT_FOUND);
}

TEST_CASE("the last device_put() frees a destroyed device") {
    Parent parent;
    Device* device = create_started(&parent.device, "created_device", { 1 });
    REQUIRE_EQ(device_get(device), ERROR_NONE);

    CHECK_EQ(device_destroy(device), ERROR_NONE);
    // Removed, but still allocated for the holder of the reference
    CHECK_FALSE(device_is_added(device));
    CHECK_EQ(std::string(device->name), "created_device");
    CHECK_EQ(device_start(device), ERROR_INVALID_STATE);
    CHECK_EQ(device_remove(&parent.device), ERROR_NONE);
    CHECK_EQ(device_destruct(&parent.device), ERROR_RESOURCE_BUSY);
    CHECK_EQ(device_add(&parent.device), ERROR_NONE);

    device_put(device);
}

TEST_CASE("device_destruct refuses a device from device_create()") {
    Device* device = nullptr;
    REQUIRE_EQ(device_create(nullptr, "created_device", nullptr, 0, &device), ERROR_NONE);
    CHECK_EQ(device_destruct(device), ERROR_INVALID_STATE);
    CHECK_EQ(device_destroy(device), ERROR_NONE);
}

TEST_CASE("the release function runs when the last reference is released") {
    Parent parent;
    Device* device = create_started(&parent.device, "created_device", { 1 });
    int released = 0;
    device_set_release(device, [](void* context) { (*static_cast<int*>(context))++; }, &released);
    REQUIRE_EQ(device_get(device), ERROR_NONE);

    CHECK_EQ(device_destroy(device), ERROR_NONE);
    CHECK_EQ(released, 0);
    device_put(device);
    CHECK_EQ(released, 1);
}

TEST_CASE("the release function runs for a device that was never added") {
    Device* device = nullptr;
    REQUIRE_EQ(device_create(nullptr, "created_device", nullptr, 0, &device), ERROR_NONE);
    int released = 0;
    device_set_release(device, [](void* context) { (*static_cast<int*>(context))++; }, &released);
    CHECK_EQ(device_destroy(device), ERROR_NONE);
    CHECK_EQ(released, 1);
}

TEST_CASE("device_set_parent moves the parent reference of a device from device_create()") {
    Device first = { .name = "device_create_first_parent" };
    Device second = { .name = "device_create_second_parent" };
    REQUIRE_EQ(device_construct(&first), ERROR_NONE);
    REQUIRE_EQ(device_construct(&second), ERROR_NONE);
    Device* device = nullptr;
    REQUIRE_EQ(device_create(&first, "reparented_device", nullptr, 0, &device), ERROR_NONE);

    device_set_parent(device, &second);
    CHECK_EQ(device_destruct(&first), ERROR_NONE);
    CHECK_EQ(device_destruct(&second), ERROR_RESOURCE_BUSY);

    CHECK_EQ(device_destroy(device), ERROR_NONE);
    CHECK_EQ(device_destruct(&second), ERROR_NONE);
}
