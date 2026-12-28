// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stdbool.h>

#include <tactility/drivers/bluetooth.h>
#include <tactility/error.h>

#ifdef __cplusplus
extern "C" {
#endif

struct BluetoothPeer {
    BtAddr addr;
    char name[BT_NAME_MAX + 1];
    int8_t rssi;
    bool paired;
    bool connected;
    /** Profile used to pair (BtProfileId value). Only meaningful for paired peers. */
    int profile;
    /** A driver supports a service that the peer advertises, so it can be connected as central */
    bool supported;
    /** The advertised GAP appearance, 0 when unknown */
    uint16_t appearance;
};

/**
 * Calls on_peer for every peer found during the last scan.
 * @warning The service is locked during the call: on_peer must not call other bluetooth_service functions.
 * @param[in] on_peer return false to stop iterating
 */
void bluetooth_service_for_each_scan_result(void* context, bool (*on_peer)(const struct BluetoothPeer* peer, void* context));

/**
 * Calls on_peer for every paired peer.
 * @param[in] on_peer return false to stop iterating
 */
void bluetooth_service_for_each_paired_peer(void* context, bool (*on_peer)(const struct BluetoothPeer* peer, void* context));

/**
 * Turns the radio on or off. Unlike calling the driver directly, a radio that is turned on this way is managed by the service:
 * it scans periodically and starts the profiles that are configured to start automatically.
 * The radio that is turned on at boot is managed too.
 */
error_t bluetooth_service_set_radio_enabled(bool enabled);

/**
 * Connects to a peer. For the central profile the result is delivered as BT_EVENT_PROFILE_STATE_CHANGED.
 * @return the result of the request: an error means that no event follows
 */
error_t bluetooth_service_connect(const BtAddr addr, enum BtProfileId profile);

/**
 * Disconnects a peer. For the central profile the result is delivered as BT_EVENT_PROFILE_STATE_CHANGED, and the peer isn't
 * connected automatically until bluetooth_service_connect() is called for it, automatic connections are turned on for it,
 * or the radio restarts.
 * @return the result of the request: an error means that no event follows
 */
error_t bluetooth_service_disconnect(const BtAddr addr, enum BtProfileId profile);

/** Saves whether a saved peer is connected automatically, and stops waiting for it when not. */
void bluetooth_service_set_auto_connect(const BtAddr addr, bool enabled);

/**
 * Removes the bond with the peer and forgets the saved device.
 * The saved device is removed on the file operations task after this returns.
 * @retval ERROR_NONE the bond was removed and removing the saved device was queued
 */
error_t bluetooth_service_unpair(const BtAddr addr);

#ifdef __cplusplus
}
#endif
