#include "doctest.h"

#include <tactility/DeviceRef.hpp>

#include <utility>

using tt::DeviceRef;

TEST_CASE("DeviceRef should hold a reference until it's destroyed") {
    Device device = { 0 };
    REQUIRE_EQ(device_construct(&device), ERROR_NONE);
    {
        DeviceRef ref(&device);
        CHECK_EQ(static_cast<Device*>(ref), &device);
        CHECK_EQ(device_destruct(&device), ERROR_RESOURCE_BUSY);
    }
    CHECK_EQ(device_destruct(&device), ERROR_NONE);
}

TEST_CASE("DeviceRef copies should hold their own reference and moves should transfer it") {
    Device device = { 0 };
    REQUIRE_EQ(device_construct(&device), ERROR_NONE);

    DeviceRef first(&device);
    DeviceRef copy = first;
    first = nullptr;
    CHECK(first == nullptr);
    CHECK_EQ(device_destruct(&device), ERROR_RESOURCE_BUSY);

    DeviceRef moved = std::move(copy);
    CHECK(copy == nullptr);
    CHECK_EQ(static_cast<Device*>(moved), &device);
    CHECK_EQ(device_destruct(&device), ERROR_RESOURCE_BUSY);

    moved = nullptr;
    CHECK_EQ(device_destruct(&device), ERROR_NONE);
}

TEST_CASE("DeviceRef assignment should release the previous device") {
    Device device_a = { 0 };
    Device device_b = { 0 };
    REQUIRE_EQ(device_construct(&device_a), ERROR_NONE);
    REQUIRE_EQ(device_construct(&device_b), ERROR_NONE);

    DeviceRef ref(&device_a);
    ref = &device_b;
    CHECK_EQ(device_destruct(&device_a), ERROR_NONE);
    CHECK_EQ(device_destruct(&device_b), ERROR_RESOURCE_BUSY);

    ref = nullptr;
    CHECK_EQ(device_destruct(&device_b), ERROR_NONE);
}

TEST_CASE("DeviceRef should hold nothing for a null or destructed device") {
    Device device = { 0 };
    CHECK(DeviceRef() == nullptr);
    CHECK(DeviceRef(nullptr) == nullptr);
    CHECK(DeviceRef(&device) == nullptr);
}
