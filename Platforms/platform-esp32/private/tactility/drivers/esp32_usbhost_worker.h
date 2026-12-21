#pragma once

#include <tactility/error.h>

struct Device;
struct Driver;

/**
 * Runs a function on the USB host worker task and blocks until it returns.
 * Use it for device_start() and device_stop() of dynamic devices, so device listeners never run on a USB task.
 * The worker task is created on demand, so this can fail when memory is low.
 * @param[in] host the USB host device
 * @param[in] function the function to run
 * @param[in] context passed to the function
 * @retval ERROR_NONE when the function ran
 * @retval ERROR_INVALID_STATE when the host is not started
 * @retval ERROR_RESOURCE when the worker task could not be created
 */
error_t esp32_usbhost_run_on_worker(struct Device* host, void (*function)(void* context), void* context);

/**
 * Queues a function for the USB host worker task and returns without waiting for it.
 * Never blocks, so the task that handles the events of a USB client can call it.
 * @param[in] host the USB host device
 * @param[in] function the function to run
 * @param[in] context passed to the function
 * @retval ERROR_NONE when the function was queued
 * @retval ERROR_INVALID_STATE when the host is not started
 * @retval ERROR_RESOURCE_BUSY when the queue is full: try again later
 * @retval ERROR_RESOURCE when the worker task could not be created
 */
error_t esp32_usbhost_try_post_to_worker(struct Device* host, void (*function)(void* context), void* context);

/**
 * Creates, adds and starts a device with device_create() on the worker task.
 * The driver data is set before the device starts.
 * @param[in] host the USB host device
 * @param[out] out_device the device, set when it started
 * @param[in] parent the parent of the new device
 * @retval ERROR_NONE when the device started
 */
error_t esp32_usbhost_device_create(struct Device* host, struct Device** out_device, struct Device* parent, const char* name, struct Driver* driver, void* driver_data);

/**
 * device_destroy() on the worker task.
 * @param[in] host the USB host device
 * @param[in] device a device created with esp32_usbhost_device_create()
 * @retval ERROR_NONE when the device was removed. The last reference to it frees it.
 * @return otherwise the error of device_destroy(). Calling this again retries.
 */
error_t esp32_usbhost_device_destroy(struct Device* host, struct Device* device);
