#pragma once

#ifdef ESP_PLATFORM
#include <sdkconfig.h>
#endif

#if defined(CONFIG_BT_NIMBLE_ENABLED)

#include <tactility/drivers/bluetooth.h>
#include <tactility/error.h>

struct Device;

// Starts the worker that creates and destroys the keyboard and mouse devices of a connected peer.
// device must be the root BLE device.
error_t ble_hid_host_init(struct Device* device);
void ble_hid_host_deinit();

/** Starts the worker that adds and removes the keyboard and mouse devices. Called when the radio is on. */
void ble_hid_host_start_worker();

/** Removes the keyboard and mouse devices and stops the worker. Called when the NimBLE host has stopped. */
void ble_hid_host_stop_worker();

// Connects to a BLE HID peripheral as central and exposes it as KEYBOARD_TYPE and MOUSE_TYPE devices.
error_t ble_hid_host_connect(struct Device* device, const BtAddr addr);
error_t ble_hid_host_disconnect();

#endif // CONFIG_BT_NIMBLE_ENABLED
