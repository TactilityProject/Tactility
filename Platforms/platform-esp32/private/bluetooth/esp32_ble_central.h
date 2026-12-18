#pragma once

#ifdef ESP_PLATFORM
#include <sdkconfig.h>
#endif

#if defined(CONFIG_BT_NIMBLE_ENABLED)

#include <tactility/drivers/bluetooth.h>
#include <tactility/error.h>

struct Device;

// The central role: every connected peripheral becomes a BLE_PEER_TYPE device (see tactility/drivers/ble_peer.h).
// device must be the root BLE device.
error_t ble_central_init(struct Device* device);
void ble_central_deinit();

/** Starts the worker that discovers peers and adds and removes their devices. Called when the radio is on. */
void ble_central_start_worker();

/** Removes the peer devices and stops the worker. Called when the NimBLE host has stopped. */
void ble_central_stop_worker();

/** Connects to a peripheral. Several peripherals can be connected, but only one connection is made at a time. */
error_t ble_central_connect(struct Device* device, const BtAddr addr);
error_t ble_central_disconnect(const BtAddr addr);

/**
 * Connects to the first of these bonded peripherals that advertises, with the filter accept list
 * instead of a scan. Pending until one connects, or until a scan or ble_central_connect() cancels it.
 */
error_t ble_central_connect_any(struct Device* device, const BtAddr* addrs, size_t count);

/** Cancels ble_central_connect_any() and waits until the cancel has completed. Not on the NimBLE host task. */
void ble_central_cancel_connect_any();

#endif // CONFIG_BT_NIMBLE_ENABLED
