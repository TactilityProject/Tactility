#pragma once

#include <new>

#include <tactility/check.h>
#include <tactility/device.h>

/**
 * Common driver-data wrapper attached to every LVGL display/indev created by this module: bundles
 * the kernel Device* with an optional device-type-specific context blob (LvglDisplayCtx,
 * LvglPointerCtx, ...), so each device type doesn't have to store its own Device*
 * redundantly. Owns context: any resources referenced through it (buffers, cursor objects, etc.)
 * must be released by the caller before the wrapper is deleted, since context is trivially
 * destructible and only its own memory is freed here.
 */
struct LvglDeviceContext {
    struct Device* device = nullptr;
    void* context;

    explicit LvglDeviceContext(void* context) : context(context) {}

    /** Sets the device and holds a reference to it for as long as this context exists */
    void bind(struct Device* newDevice) {
        check(device_get(newDevice) == ERROR_NONE);
        device = newDevice;
    }

    ~LvglDeviceContext() {
        if (device != nullptr) {
            device_put(device);
        }
        if (context != nullptr) {
            ::operator delete(context);
        }
    }
};
