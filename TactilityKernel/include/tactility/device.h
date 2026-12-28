// SPDX-License-Identifier: Apache-2.0

#pragma once

#include "driver.h"
#include "error.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <tactility/concurrent/mutex.h>
#include <tactility/freertos/freertos.h>

#ifdef __cplusplus
extern "C" {
#endif

struct Driver;
struct DeviceInternal;

/** Enables discovering devices of the same type */
struct DeviceType {
    const char* name;
};

typedef uint8_t device_flags_t;

#ifndef BIT
#define BIT(nr) (1u << (nr))
#endif

#define DEVICE_FLAG_DTS             BIT(0)  /* Instantiated from a dts file */
#define DEVICE_FLAG_DYNAMIC         BIT(1)  /* 1 means dynamically allocated */

#define DEVICE_FLAG_VIRTUAL         BIT(2)  /* No physical hardware */
#define DEVICE_FLAG_REMOVABLE       BIT(3)  /* May disappear (USB, SDIO, etc.) */
#define DEVICE_FLAG_HOTPLUG         BIT(4)  /* Automatically set by device_hotplug_register() when the driver has a probe */

/** Represents a piece of hardware */
struct Device {
    /** Device address. Can represent an index, a memory address, or some kind of offset */
    int32_t address;

    /** The name of the device. Valid characters: a-z a-Z 0-9 - _ . */
    const char* name;

    /** The configuration data for the device's driver */
    const void* config;

    /** The parent device that this device belongs to. Can be NULL, but only the root device should have a NULL parent. */
    struct Device* parent;

    device_flags_t flags;

    /**
     * Internal state managed by the kernel.
     * Device implementers should initialize this to NULL.
     * Do not access or modify directly; use device_* functions.
     */
    struct DeviceInternal* internal;
};

/*
 * Device lifecycle
 *
 * A constructed device is in one of these states:
 *
 *   Constructed --device_add()--> Added --device_start()--> Starting --> Started
 *   Started --device_stop()--> Stopping --> Added
 *   Added --device_remove()--> Removing --> Constructed
 *   Constructed --device_destruct()--> not constructed
 *
 * Starting, Stopping and Removing are transient: the call that entered them runs the driver or the listeners without
 * the device's lock. When it fails, the device goes back to the state before it (Added, Started or Added).
 * device_is_added() is true in Added, Starting, Started and Stopping. device_is_ready() is true in Started and Stopping.
 *
 * What each call returns in each state:
 *
 *   State         device_add()   device_start()  device_stop()   device_remove()   device_destruct()
 *   Constructed   ERROR_NONE     INVALID_STATE   INVALID_STATE   INVALID_STATE     ERROR_NONE (1)
 *   Added         INVALID_STATE  ERROR_NONE (2)  ERROR_NONE      ERROR_NONE        INVALID_STATE
 *   Starting      INVALID_STATE  RESOURCE_BUSY   ERROR_NONE      INVALID_STATE     INVALID_STATE
 *   Started       INVALID_STATE  ERROR_NONE      ERROR_NONE (3)  INVALID_STATE     INVALID_STATE
 *   Stopping      INVALID_STATE  ERROR_NONE      RESOURCE_BUSY   INVALID_STATE     INVALID_STATE
 *   Removing      INVALID_STATE  INVALID_STATE   INVALID_STATE   INVALID_STATE     INVALID_STATE
 *
 * (1) ERROR_RESOURCE_BUSY with device_get() references, ERROR_INVALID_STATE with children.
 * (2) ERROR_INVALID_STATE without a driver, ERROR_RESOURCE_BUSY while the parent stops, and the errors of a failed start.
 * (3) The errors of a failed stop, see device_stop().
 */

/**
 * Initialize the properties of a device.
 *
 * @param[in,out] device a device with all non-internal properties set
 * @retval ERROR_OUT_OF_MEMORY if internal data allocation failed
 * @retval ERROR_NONE on success
 */
error_t device_construct(struct Device* device);

/**
 * Deinitialize the properties of a device.
 * This fails when a device is busy or has children.
 * Only free the memory of the device when this succeeds. While it fails with ERROR_RESOURCE_BUSY, a caller still uses
 * the device: keep it and try again later.
 *
 * @param[in,out] device non-null device pointer
 * @retval ERROR_INVALID_STATE if the device is started, added, being removed, has children, or was made by device_create()
 * @retval ERROR_RESOURCE_BUSY if the device has outstanding device_get() references
 * @retval ERROR_NONE on success
 */
error_t device_destruct(struct Device* device);

/**
 * Allocates and constructs a device, for devices that appear while the system runs, such as those of USB and
 * Bluetooth. The device has a copy of @a name and @a config, so the caller can free them, and DEVICE_FLAG_DYNAMIC.
 * It holds a reference to @a parent until it is freed.
 * The caller gets the first reference to the device. Set the driver and other properties, then add and start it.
 * device_destroy() stops and removes it and releases that reference. The last device_put() frees it.
 *
 * @param[in] parent nullable parent device
 * @param[in] name non-null name of the device
 * @param[in] config nullable configuration of the driver, copied when @a config_size isn't 0
 * @param[in] config_size the size of @a config in bytes, or 0 to keep the pointer
 * @param[out] out_device the device
 * @retval ERROR_OUT_OF_MEMORY the device couldn't be allocated
 * @retval ERROR_INVALID_STATE @a parent isn't constructed
 * @retval ERROR_NONE on success
 */
error_t device_create(struct Device* parent, const char* name, const void* config, size_t config_size, struct Device** out_device);

/** Frees what a device from device_create() uses, see device_set_release() */
typedef void (*DeviceReleaseFunction)(void* context);

/**
 * Set a function that runs when the last device_put() frees a device from device_create(), after it was removed.
 * A transport whose memory the configuration of the device points to frees that memory there, so the memory stays
 * valid while references to the device are held. The transport keeps its own reference while it uses the memory,
 * and releases it last.
 * The function runs on the task of the last device_put(): it must not block or do file operations.
 *
 * @param[in] device non-null device from device_create()
 * @param[in] release nullable function
 * @param[in] context passed to @a release
 */
void device_set_release(struct Device* device, DeviceReleaseFunction release, void* context);

/**
 * Stop and remove a device from device_create(), and release the reference that device_create() returned.
 * When it fails, call it again later: it continues with the steps that are left. After it succeeded, the device can
 * be freed at any time, so don't use it anymore.
 *
 * @param[in,out] device non-null device from device_create()
 * @retval ERROR_NONE on success
 * @return otherwise the error of device_stop() or device_remove()
 */
error_t device_destroy(struct Device* device);

/**
 * Register a device to all relevant systems:
 * - the global ledger
 * - its parent (if any)
 *
 * @param[in,out] device non-null device pointer
 * @retval ERROR_INVALID_STATE if the device is already added or being removed
 * @retval ERROR_NONE on success
 */
error_t device_add(struct Device* device);

/**
 * Deregister a device. Remove it from all relevant systems:
 * - the global ledger
 * - its parent (if any)
 * Afterwards, device_start() fails for this device, also when called with a reference that was taken before.
 * Notifies the device listeners with DEVICE_EVENT_REMOVED on success.
 *
 * @param[in,out] device non-null device pointer
 * @retval ERROR_INVALID_STATE if the device is started, being started, or not added
 * @retval ERROR_NOT_FOUND if the device was not found in the system
 * @retval ERROR_NONE on success
 */
error_t device_remove(struct Device* device);

/**
 * Attach the driver.
 *
 * @warning must call device_construct() and device_add() first
 * Runs on the caller's task, also on the kernel worker (<tactility/kernel_worker.h>).
 * The driver's start_device callback runs without the device's lock, so it can add and start child devices.
 * Calling device_start() on this same device from that callback fails with ERROR_RESOURCE_BUSY.
 *
 * @param[in,out] device non-null device pointer
 * @retval ERROR_INVALID_STATE if the device is not added or has no driver
 * @retval ERROR_RESOURCE_BUSY if the device is already being started, or its parent is being stopped
 * @retval ERROR_NOT_FOUND probe() reported the device isn't present
 * @retval ERROR_NONE on success, or if the device was already started
 * @return otherwise the error of the driver's start_device callback, which can also be one of the errors above
 */
error_t device_start(struct Device* device);

/**
 * Detach the driver.
 *
 * Runs on the caller's task, also on the kernel worker (<tactility/kernel_worker.h>).
 * The driver's stop_device callback runs without the device's lock, so it can stop and remove child devices.
 * Calling device_stop() on this same device from that callback fails with ERROR_RESOURCE_BUSY.
 * It first waits up to a second for calls into the driver that are in progress. New calls fail with ERROR_INVALID_STATE.
 * This covers the functions of the kernel's device types, except GPIO controllers and USB CDC devices.
 *
 * Child devices that the driver didn't create itself must be stopped first: the ones from the devicetree, and all
 * children of I2C, I2S, I8080, SPI and UART controllers. A listener can do that on DEVICE_EVENT_STOPPING.
 *
 * When it fails after DEVICE_EVENT_STOPPING, the listeners get DEVICE_EVENT_STOP_FAILED.
 *
 * @param[in,out] device non-null device pointer
 * @retval ERROR_INVALID_STATE if the device is not added
 * @retval ERROR_RESOURCE_BUSY if the device is already being stopped, a child device is still running, or a call into the driver didn't return in time
 * @retval ERROR_NONE on success, or if the device wasn't started
 * @return otherwise the error of the driver's stop_device callback, which can also be one of the errors above
 */
error_t device_stop(struct Device* device);

/**
 * Stop and remove a device when it's added, and keep it constructed.
 * A transport uses it for a device from device_create() that it still needs after the removal, and releases its
 * reference with device_put() when it's done.
 * When it fails, call it again later: it continues with the steps that are left.
 *
 * @param[in] device non-null device
 * @retval ERROR_NONE on success, also when the device wasn't added
 * @return otherwise the error of device_stop() or device_remove()
 */
error_t device_stop_remove(struct Device* device);

/**
 * Stop, remove and destruct a device.
 * When it fails, call it again later: it continues with the steps that are left.
 * Only free the memory of the device when this succeeds.
 *
 * @param[in,out] device non-null pointer to a constructed device
 * @retval ERROR_RESOURCE_BUSY if the device can't stop yet, or has outstanding device_get() references
 * @retval ERROR_NONE on success
 * @return otherwise the error of device_stop(), device_remove() or device_destruct()
 */
error_t device_stop_remove_destruct(struct Device* device);

/**
 * Construct, add and start a device with a parent.
 * When it fails, the steps that succeeded are undone. A caller that found the device meanwhile can still hold a
 * reference to it: only free the memory of the device when device_is_constructed() returns false.
 *
 * @param[in,out] device non-null pointer to a device that isn't constructed, with all non-internal properties set
 * @param[in] parent nullable parent device
 * @param[in] driver non-null driver
 * @param[in] driver_data nullable driver data, which is set before the device starts
 * @retval ERROR_NONE on success
 * @return otherwise the error of device_construct(), device_add() or device_start()
 */
error_t device_construct_add_start_child(struct Device* device, struct Device* parent, struct Driver* driver, void* driver_data);

/**
 * Create, add and start a child device with device_create(), e.g. from the start function of the parent's driver.
 *
 * @param[in] parent non-null parent device
 * @param[in] name non-null name, which is copied
 * @param[in] driver non-null driver
 * @param[out] out_child receives the child on success, untouched on failure
 * @retval ERROR_OUT_OF_MEMORY if the allocation failed
 * @retval ERROR_NONE on success, then release the child with device_destroy_child()
 * @return otherwise the error of device_add() or device_start()
 */
error_t device_create_child(struct Device* parent, const char* name, struct Driver* driver, struct Device** out_child);

/**
 * device_destroy() for a device that was created with device_create_child(). The last device_put() frees it.
 * When it fails, the child is kept. Call it again later: it continues with the steps that are left.
 *
 * @param[in,out] child non-null pointer to the child. Set to NULL on success. Does nothing when it points to NULL.
 * @retval ERROR_NONE on success
 * @return otherwise the error of device_destroy()
 */
error_t device_destroy_child(struct Device** child);

/**
 * Construct and add a device with the given compatible string.
 *
 * @param[in,out] device non-NULL device
 * @param[in] compatible compatible string
 * @retval ERROR_NONE on success
 * @retval error_t error code on failure
 */
error_t device_construct_add_start(struct Device* device, const char* compatible);

/**
 * Construct and add a device with the given compatible string.
 *
 * @param[in,out] device non-NULL device
 * @param[in] compatible compatible string
 * @retval ERROR_NONE on success
 * @retval error_t error code on failure
 */
error_t device_construct_add(struct Device* device, const char* compatible);

/**
 * Set or unset a parent.
 *
 * @warning must call before device_add()
 * @param[in,out] device non-NULL device
 * @param[in] parent nullable parent device
 */
void device_set_parent(struct Device* device, struct Device* parent);

/**
 * Set the driver for a device.
 *
 * @warning must call before device_add()
 * @param[in,out] device non-NULL device
 * @param[in] driver nullable driver
 */
void device_set_driver(struct Device* device, struct Driver* driver);

/**
 * Get the driver for a device.
 *
 * @param[in] device non-null device pointer
 * @return the driver, or NULL if the device has no driver
 */
struct Driver* device_get_driver(struct Device* device);

/**
 * Get the parent device of a device.
 *
 * @param[in] device non-null device pointer
 * @return the parent device, or NULL if the device has no parent
 */
struct Device* device_get_parent(struct Device* device);

/**
 * Indicates whether the device is in a state where its API is available
 *
 * @param[in] device non-null device pointer
 * @return true if the device is ready for use
 */
bool device_is_ready(const struct Device* device);

/**
 * The result of the last start of the device's driver.
 * @param[in] device non-null device pointer
 * @retval ERROR_NONE the last start succeeded, or the device was never started
 * @retval ERROR_PROBE_DEFER the device waits for another device to start
 * @retval ERROR_NOT_FOUND probe() reported that the hardware is absent, also when that was after the last start
 * @return otherwise the error of start_device
 */
error_t device_get_start_error(const struct Device* device);

/**
 * Indicates whether device_stop() is running for the device. It's set before the DEVICE_EVENT_STOPPING
 * listeners are notified, and cleared after the driver stopped.
 *
 * @param[in] device non-null device pointer
 * @return true if the device is stopping
 */
bool device_is_stopping(const struct Device* device);

/**
 * Indicates whether the device is compatible with the given compatible string.
 * @param[in] device non-null device pointer
 * @param[in] compatible compatible string
 * @return true if the device is compatible
 */
bool device_is_compatible(const struct Device* device, const char* compatible);

/**
 * Set the driver data for a device.
 *
 * @param[in,out] device non-null device pointer
 * @param[in] driver_data the driver data
 */
void device_set_driver_data(struct Device* device, void* driver_data);

/**
 * Get the driver data for a device.
 *
 * @param[in] device non-null device pointer
 * @return the driver data
 */
void* device_get_driver_data(struct Device* device);

/**
 * Indicates whether the device has been added to the system.
 *
 * @param[in] device non-null device pointer
 * @return true if the device has been added
 */
bool device_is_added(const struct Device* device);

/**
 * Lock the device for exclusive access.
 * The lock isn't recursive, and the kernel takes it too: while holding it, don't call device functions on the same
 * device (e.g. device_get(), device_put(), device_start() or device_stop()) and don't add or remove its children.
 *
 * @param[in,out] device non-null device pointer
 */
void device_lock(struct Device* device);

/**
 * Try to lock the device for exclusive access.
 *
 * @param[in,out] device non-null device pointer
 * @param[in] timeout how long to wait for the lock
 * @return true if the device was locked successfully
 */
bool device_try_lock(struct Device* device, TickType_t timeout);

/**
 * Unlock the device.
 *
 * @param[in,out] device non-null device pointer
 */
void device_unlock(struct Device* device);

/**
 * Indicates whether device_construct() has been called and device_destruct() has not
 * subsequently been called (or has been followed by another device_construct()).
 *
 * @param[in] device non-null device pointer
 * @return true if the device is currently constructed
 */
bool device_is_constructed(const struct Device* device);

/**
 * Take a reference on a device, guaranteeing that the device stays constructed until a matching
 * device_put(). Named after the Linux kernel's get_device()/put_device(). The reference doesn't depend
 * on the device's state: the device can be started, stopped and removed while it's held, and only
 * device_destruct() fails with ERROR_RESOURCE_BUSY while a reference is outstanding.
 *
 * Callers are responsible for this: hold a reference for as long as you use a device or keep a pointer to it, unless
 * you own the device. Without one, the memory of a device that is unplugged can be freed while you use it.
 * Release a reference that you keep when the device stops, e.g. on DEVICE_EVENT_STOPPING or DEVICE_EVENT_STOPPED,
 * because the device can't be destructed before that. Keep the name of the device instead when you only need to find
 * it again.
 *
 * @param[in,out] device non-null device pointer, already known to be valid (e.g. a static
 *                devicetree pointer, or one captured earlier under a lock) - device_get() does
 *                not itself protect against a dangling/freed Device*. For a fresh lookup that
 *                might race a concurrent teardown of a dynamically-allocated Device, use one of
 *                the device_get_*() lookup functions below instead.
 * @retval ERROR_INVALID_STATE if the device has been destructed
 * @retval ERROR_NONE on success; caller must call device_put(device) exactly once
 */
error_t device_get(struct Device* device);

/**
 * Release a reference previously taken with a successful device_get() (or a successful
 * device_get_by_name()/device_get_first_by_type()/device_get_first_active_by_type()/
 * device_get_first_by_compatible()).
 *
 * Frees a device from device_create() when it releases the last reference after the device was removed.
 *
 * @param[in,out] device non-null device pointer previously passed to a successful device_get() call
 */
void device_put(struct Device* device);

/**
 * Get the type of a device.
 *
 * @param[in] device non-null device pointer
 * @return the device type
 */
const struct DeviceType* device_get_type(struct Device* device);

/**
 * Iterate through all the known devices
 * The iteration goes over a snapshot that holds a reference to each device, and the callbacks run without locks:
 * they can add, remove, look up and start or stop devices. A device that was removed after the snapshot is skipped.
 * The devices are only valid during the callback. Call device_get() in the callback to use a device afterwards.
 * This also applies to the other device_for_each functions.
 *
 * @param[in] callback_context the parameter to pass to the callback. NULL is valid.
 * @param[in] on_device the function to call for each filtered device. return true to continue iterating or false to stop.
 */
void device_for_each(void* callback_context, bool(*on_device)(struct Device* device, void* context));

/**
 * Iterate through all the child devices of the specified device
 *
 * @param[in] device non-null device pointer
 * @param[in] callback_context the parameter to pass to the callback. NULL is valid.
 * @param[in] on_device the function to call for each filtered device. return true to continue iterating or false to stop.
 */
void device_for_each_child(struct Device* device, void* callback_context, bool(*on_device)(struct Device* device, void* context));

/**
 * @brief Get the number of child devices.
 * @param[in] device non-null device pointer
 * @return the number of children
 */
size_t device_get_child_count(struct Device* device);

/**
 * Iterate through all the known devices of a specific type
 *
 * @param[in] type the type to filter
 * @param[in] callback_context the parameter to pass to the callback. NULL is valid.
 * @param[in] on_device the function to call for each filtered device. return true to continue iterating or false to stop.
 */
void device_for_each_of_type(const struct DeviceType* type, void* callback_context, bool(*on_device)(struct Device* device, void* context));

/**
 * Check if a device of the specified type exists.
 *
 * @param[in] type the type to check
 * @return true if a device of the specified type exists
 */
bool device_exists_of_type(const struct DeviceType* type) ;

/**
 * Find a device by name and atomically take a reference on it.
 * The lookup and the reference are taken under the same lock, so a device that gets torn down
 * concurrently either isn't found or is safely referenced.
 *
 * @param[in] name non-null device name to look up
 * @param[out] out_device receives the found device on success; untouched on failure
 * @retval ERROR_NOT_FOUND if no device with that name exists
 * @retval ERROR_NONE on success; caller must call device_put(*out_device) exactly once
 */
error_t device_get_by_name(const char* name, struct Device** out_device);

/**
 * Find the first device of the given type, started or not, and atomically take a reference on it.
 *
 * @param[in] type non-null device type pointer
 * @param[out] out_device receives the found device on success; untouched on failure
 * @retval ERROR_NOT_FOUND if no device of that type exists
 * @retval ERROR_NONE on success; caller must call device_put(*out_device) exactly once
 */
error_t device_get_first_by_type(const struct DeviceType* type, struct Device** out_device);

/**
 * Find the first started device of the given type and atomically take a reference on it.
 *
 * @param[in] type non-null device type pointer
 * @param[out] out_device receives the found device on success; untouched on failure
 * @retval ERROR_NOT_FOUND if no started device of that type exists
 * @retval ERROR_NONE if a started device of that type exists; must call device_put() exactly once afterwards.
 */
error_t device_get_first_active_by_type(const struct DeviceType* type, struct Device** out_device);

/**
 * Check if there is an active device of the provided type.
 *
 * @param[in] type non-null device type pointer
 * @retval ERROR_NOT_FOUND if no started device of that type exists
 * @retval ERROR_NONE if a started device of that type exists
 */
bool device_has_active_by_type(const struct DeviceType* type);

/**
 * Find the first device whose driver matches the given compatible string and atomically take a reference on it.
 *
 * @param[in] compatible non-null compatible string to match
 * @param[out] out_device receives the found device on success; untouched on failure
 * @retval ERROR_NOT_FOUND if no matching device exists
 * @retval ERROR_NONE on success; caller must call device_put(*out_device) exactly once
 */
error_t device_get_first_by_compatible(const char* compatible, struct Device** out_device);

/** Consecutive device_hotplug_poll_once() calls a probe() result must hold before it takes effect. */
#define DEVICE_HOTPLUG_DEBOUNCE_COUNT 2

/**
 * Registers @a device with the hotplug poller (see device_hotplug_poll_once()): started once
 * probe() (or immediately if NULL) reports present, stopped when it reports absent. A device without probe() that
 * fails to start is logged, stays not ready and isn't tried again until it is registered again. Sets
 * DEVICE_FLAG_HOTPLUG on @a device if its driver has a `probe`. A device never registered here
 * is never touched by the poller. No-op if already registered. Safe to call concurrently with
 * device_hotplug_poll_once() and with device_hotplug_unregister().
 * Only devices that were added (device_add()) are polled.
 */
void device_hotplug_register(struct Device* device);

/**
 * Reverses device_hotplug_register(), clearing DEVICE_FLAG_HOTPLUG. No-op if not registered.
 * Safe to call concurrently with device_hotplug_poll_once(); call this before
 * device_remove()/device_destruct() if a registered device is being permanently torn down.
 */
void device_hotplug_unregister(struct Device* device);

/**
 * Requests a probe of @a device on the kernel worker, for a driver that watches its devices (Driver::watch). The
 * result takes effect without debouncing. Requests that arrive before the probe ran are combined.
 * Call it from a task, not from an interrupt handler. Doesn't block.
 * @param[in] device a device that the driver watches
 */
void device_hotplug_notify(struct Device* device);

/**
 * Starts/stops every device_hotplug_register()'d device per its driver's probe() (or
 * unconditionally, once, if probe is NULL), debounced across DEVICE_HOTPLUG_DEBOUNCE_COUNT
 * calls. Never removes/destructs a device.
 * @retval ERROR_NONE on success
 * @retval (other) the error of the first device without probe() that failed to start
 */
error_t device_hotplug_poll_once(void);

/**
 * Starts a timer that runs device_hotplug_poll_once() on the kernel worker every 100 ms for the first 2 seconds, then
 * every second. A tick is skipped while the previous poll is still queued or runs.
 */
void device_hotplug_start_polling(void);

#ifdef __cplusplus
}
#endif
