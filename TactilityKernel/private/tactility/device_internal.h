// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <tactility/error.h>

#ifdef __cplusplus
extern "C" {
#endif

struct Device;

/** How long device_stop() waits for the calls that are in progress */
#define DEVICE_STOP_TIMEOUT_MS 1000

/**
 * Marks the start of a call into the driver of a device. The driver isn't stopped until device_call_end().
 * Does not block, and can be nested.
 * @retval ERROR_INVALID_STATE the device isn't started, or its driver is being stopped. Don't call device_call_end().
 * @retval ERROR_NONE on success
 */
error_t device_call_begin(struct Device* device);

/**
 * Like device_call_begin(), but when the device is being stopped, it waits until that succeeded or failed.
 * @warning don't call it from the driver's stop_device callback
 */
error_t device_call_begin_wait(struct Device* device);

/** Marks the end of a call for which device_call_begin() or device_call_begin_wait() succeeded */
void device_call_end(struct Device* device);

#ifdef __cplusplus
}

/** Keeps the driver of a device running while in scope, when error is ERROR_NONE */
class DeviceCall {
    Device* device;

public:
    const error_t error;

    explicit DeviceCall(Device* device) : device(device), error(device_call_begin(device)) {}
    ~DeviceCall() {
        if (error == ERROR_NONE) {
            device_call_end(device);
        }
    }
    DeviceCall(const DeviceCall&) = delete;
    DeviceCall& operator=(const DeviceCall&) = delete;
};
#endif
