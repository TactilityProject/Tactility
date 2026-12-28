// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <tactility/device.h>
#include <tactility/error.h>

#include <stddef.h>
#include <stdint.h>

struct BleBattery;

/**
 * @brief Reads the Battery Level of a peer and adds a power supply device as its child.
 * Must run on a task that may block on GATT operations.
 * @param[in] peer the BLE peer device
 * @param[out] out_battery the battery, to pass to the other functions
 * @retval ERROR_NOT_SUPPORTED when the peer has no Battery Level characteristic
 * @retval ERROR_NONE when the operation was successful
 */
error_t ble_battery_add_start(struct Device* peer, struct BleBattery** out_battery);

/** @return true when the notification was of the Battery Level */
bool ble_battery_on_notify(struct BleBattery* battery, uint16_t handle, const uint8_t* data, size_t length);

/**
 * @brief Removes the power supply device. The battery is freed when the last reference to that device is released.
 * @retval ERROR_NONE when the operation was successful. Don't use the battery anymore.
 * @return otherwise the error of device_stop_remove(). The battery stays valid and a later call finishes the removal.
 */
error_t ble_battery_stop_remove(struct BleBattery* battery);
