// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <tactility/device.h>
#include <tactility/error.h>

#include <utility>

namespace tt {

/**
 * Holds a reference to a device, so the pointer stays valid for as long as this object holds it.
 * It always takes a reference of its own: a caller that got the device from a lookup function such as device_get_by_name() still calls device_put().
 * ESP32 apps can't have static objects with a destructor, so don't use it in one there.
 */
class DeviceRef final {

public:

    DeviceRef() = default;

    /** Holds nothing when the device is null or destructed. */
    DeviceRef(::Device* device) : device(device != nullptr && device_get(device) == ERROR_NONE ? device : nullptr) {}
    DeviceRef(const DeviceRef& other) : DeviceRef(other.device) {}
    DeviceRef(DeviceRef&& other) noexcept : device(::std::exchange(other.device, nullptr)) {}

    ~DeviceRef() {
        if (device != nullptr) {
            device_put(device);
        }
    }

    DeviceRef& operator=(DeviceRef other) noexcept {
        ::std::swap(device, other.device);
        return *this;
    }

    operator ::Device*() const { return device; }

private:

    ::Device* device = nullptr;
};

} // namespace tt
