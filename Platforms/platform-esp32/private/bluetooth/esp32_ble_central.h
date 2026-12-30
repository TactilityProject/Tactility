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

/**
 * Starts the worker that discovers peers and adds and removes their devices unless it runs.
 * Called when the radio is on, and again by a connection when it failed then.
 * @return whether the worker runs
 */
bool ble_central_start_worker();

/** Lets connections start. Called when the radio is on. */
void ble_central_open_admission();

/**
 * Lets no connections start anymore, and waits for the calls that are starting one.
 * Called before the host stops or the bond set changes.
 * @return false when a call didn't finish in time
 */
bool ble_central_close_admission();

/**
 * Lets no connections start while the bond set changes, also when the radio comes up again.
 * @return false when a call that is starting a connection didn't finish in time
 */
bool ble_central_pause_admission();

/** Ends ble_central_pause_admission(). Pauses are counted. */
void ble_central_resume_admission();

/**
 * Disconnects every peripheral and waits for it, for a change that needs a radio without connections.
 * Pause admission first, so that none connects again. Not on the NimBLE host task.
 * @return false when a peripheral was still connected after the timeout
 */
bool ble_central_disconnect_all();

/** Removes the peer devices and stops the worker. Called when the NimBLE host has stopped. */
void ble_central_stop_worker();

/** Connects to a peripheral. Several peripherals can be connected, but only one connection is made at a time. */
error_t ble_central_connect(struct Device* device, const BtAddr addr);
error_t ble_central_disconnect(const BtAddr addr);

/**
 * Lists the peripherals that are connected and bound to a driver.
 * @param[in,out] count the capacity of out, then the number of addresses that were written
 */
error_t ble_central_get_connected_peers(BtAddr* out, size_t* count);

/**
 * Connects to the first of these peripherals that advertises, with the filter accept list
 * instead of a scan. Pending until one connects, or until a scan, ble_central_connect() or another
 * call cancels it.
 * @retval ERROR_NOT_FOUND no peer is left to wait for: each is connected or failed recently
 * @retval ERROR_RESOURCE too many peers or connections
 */
error_t ble_central_connect_any(struct Device* device, const BtAddr* addrs, size_t count);

/**
 * Cancels ble_central_connect_any() and waits until the cancel has completed. Not on the NimBLE host task.
 * @param notify publish a central IDLE state without an address, for a cancel that no other event reports
 */
void ble_central_cancel_connect_any(bool notify);

#endif // CONFIG_BT_NIMBLE_ENABLED
