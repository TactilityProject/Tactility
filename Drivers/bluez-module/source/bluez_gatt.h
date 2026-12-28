// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <tactility/drivers/bluetooth.h>

#include <dbus/dbus.h>

#include <cstddef>

struct Device;
struct BluezGatt;

/** A peer that is connected and whose services BlueZ has resolved */
struct BluezConnectedPeer {
    const char* path;
    BtAddr addr;
    const char* name;
};

/** Called when a peer device was added (bound true) or removed */
using BluezPeerBoundCallback = void (*)(void* context, const BtAddr addr, bool bound);

/**
 * Creates the GATT client, which adds a BLE_PEER_TYPE device for every connected peer with a driver.
 * Call with the D-Bus lock held.
 */
BluezGatt* bluez_gatt_create(Device* bluetooth, DBusConnection* connection, BluezPeerBoundCallback on_bound, void* context);

/** Removes the peer devices. Call without the D-Bus lock, after the worker stopped. */
void bluez_gatt_destroy(BluezGatt* gatt);

/**
 * Adds the devices of newly connected peers and removes the ones of disconnected peers.
 * Call from the worker without the D-Bus lock: the drivers use it when they start.
 */
void bluez_gatt_sync(BluezGatt* gatt, const BluezConnectedPeer* peers, size_t count);

/** Lets the next bluez_gatt_sync() try again the peers that had no driver. Call from the worker. */
void bluez_gatt_retry_unsupported(BluezGatt* gatt);
