// SPDX-License-Identifier: Apache-2.0

#pragma once

#ifdef __cplusplus
extern "C" {
#endif

#include "error.h"
#include <stdbool.h>
#include <stdint.h>

struct Device;
struct DeviceType;
struct Module;
struct DriverInternal;

struct Driver {
    /** The driver name */
    const char* name;
    /** Array of const char*, terminated by NULL */
    const char**compatible;
    /** Function to initialize the driver for a device */
    error_t (*start_device)(struct Device* dev);
    /** Function to deinitialize the driver for a device */
    error_t (*stop_device)(struct Device* dev);
    /**
     * Optional: reports whether the hardware is physically present. Checked by driver_bind() and periodically by device_hotplug_poll_once(),
     * only for devices registered with device_hotplug_register() (devicetree status "okay"). Also called while the device is started.
     * NULL means always present.
     * @retval ERROR_NONE the hardware is present
     * @retval (other) not present (or the probe itself failed - treated the same)
     * @warning Must not call device_add()/device_remove() - may run while the ledger is locked.
     */
    error_t (*probe)(struct Device* device);
    /** Contains the driver's functions */
    const void* api;
    /** Which type of devices this driver creates (can be NULL) */
    const struct DeviceType* device_type;
    /**
     * Optional, for drivers with a probe: starts (@a watch true) or stops (@a watch false) reporting presence changes
     * of @a device with device_hotplug_notify(), also while the device is stopped.
     * Called by device_hotplug_register() and device_hotplug_unregister(). The kernel doesn't poll a watched device:
     * it calls probe() at boot (device_hotplug_poll_once()) and after each notification.
     * NULL, or an error when watching starts, means the device is polled.
     * Must not block, and must not call device_hotplug_register() or device_hotplug_unregister().
     */
    error_t (*watch)(struct Device* device, bool watch);
    /**
     * Internal state managed by the kernel.
     * Driver implementers should initialize this to NULL.
     * Do not access or modify directly; use driver_* functions.
     */
    struct DriverInternal* internal;
};

/**
 * @brief Construct a driver.
 *
 * This initializes the internal state of the driver.
 *
 * @param driver The driver to construct.
 * @return ERROR_NONE if successful, or an error code otherwise.
 */
error_t driver_construct(struct Driver* driver);

/**
 * @brief Destruct a driver.
 *
 * This cleans up the internal state of the driver.
 *
 * @param driver The driver to destruct.
 * @return ERROR_NONE if successful, or an error code otherwise.
 */
error_t driver_destruct(struct Driver* driver);

/**
 * @brief Add a driver to the system.
 *
 * This registers the driver so it can be used to bind to devices.
 *
 * @param driver The driver to add.
 * @return ERROR_NONE if successful, or an error code otherwise.
 */
error_t driver_add(struct Driver* driver);

/**
 * @brief Remove a driver from the system.
 *
 * This unregisters the driver.
 *
 * @param driver The driver to remove.
 * @return ERROR_NONE if successful, or an error code otherwise.
 */
error_t driver_remove(struct Driver* driver);

/**
 * @brief Construct and add a driver to the system.
 *
 * @param driver The driver to construct and add.
 * @return ERROR_NONE if successful, or an error code otherwise.
 */
error_t driver_construct_add(struct Driver* driver);

/**
 * @brief Remove and destruct a driver.
 *
 * @param driver The driver to remove and destruct.
 * @return ERROR_NONE if successful, or an error code otherwise.
 */
error_t driver_remove_destruct(struct Driver* driver);

/**
 * @brief Check if a driver is bound to any device.
 *
 * @param driver The constructed driver.
 * @return true when at least one device is bound to the driver.
 */
bool driver_is_in_use(const struct Driver* driver);

/**
 * @brief Get the module that owns a driver.
 *
 * A module sets itself as owner of the drivers it registers in module_start().
 *
 * @param driver The constructed driver.
 * @return The owning module, or NULL when the driver has no owner.
 */
const struct Module* driver_get_owner(const struct Driver* driver);

/**
 * @brief Bind a driver to a device.
 *
 * This calls the driver's start_device function and increments the driver's use count.
 *
 * @param driver The driver to bind.
 * @param device The device to bind to.
 * @retval ERROR_NOT_FOUND probe() reported that a device registered with device_hotplug_register() isn't present
 * @return ERROR_NONE if successful, or an error code otherwise.
 */
error_t driver_bind(struct Driver* driver, struct Device* device);

/**
 * @brief Unbind a driver from a device.
 *
 * This calls the driver's stop_device function and decrements the driver's use count.
 *
 * @param driver The driver to unbind.
 * @param device The device to unbind from.
 * @return ERROR_NONE if successful, or an error code otherwise.
 */
error_t driver_unbind(struct Driver* driver, struct Device* device);

/**
 * @brief Check if a driver is compatible with a given string.
 *
 * @param driver The driver to check.
 * @param compatible The compatibility string to check.
 * @return true if compatible, false otherwise.
 */
bool driver_is_compatible(struct Driver* driver, const char* compatible);

/**
 * @brief Find a driver compatible with a given string.
 *
 * @param compatible The compatibility string to find.
 * @return The compatible driver, or NULL if not found.
 */
struct Driver* driver_find_compatible(const char* compatible);

/**
 * @brief Counts the drivers that were added since boot.
 * A bus compares it with the value it saw before, to bind its devices to drivers that were added later.
 */
uint32_t driver_get_add_count(void);

/**
 * @brief Get the device type of a driver.
 *
 * @param driver The driver to get the device type from.
 * @return The device type of the driver.
 */
const struct DeviceType* driver_get_device_type(struct Driver* driver);

#ifdef __cplusplus
}
#endif
