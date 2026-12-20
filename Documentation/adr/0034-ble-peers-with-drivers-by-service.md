# 0034. BLE peers with drivers by service

- Status: Proposed
- Date: 2026-12-18

## Context

The central role of the BLE driver was a HID host. It connected to one peripheral, discovered only the HID service and created a device on the HID bus (ADR 0033). Code outside the firmware couldn't use a connected peripheral, so sensors, controllers with their own services and other peripherals needed changes in the platform drivers. On Linux, BlueZ handled HID devices itself, and other peripherals weren't usable at all.

Alternatives considered:

- A GATT client API on the Bluetooth device that apps call with a connection handle. Every app would discover, subscribe and handle disconnects itself, and nothing would bind a peripheral to the code that supports it.
- One device per GATT service. A driver for a peripheral often needs several services, such as HID with Device Information, and a peripheral would get one driver per service.
- Asynchronous GATT operations with callbacks, like NimBLE. Drivers would become state machines.

## Decision

The kernel has BLE peer devices (`tactility/drivers/ble_peer.h`). The Bluetooth driver discovers the primary services of every connected peripheral with their characteristics and descriptors, and adds a `BLE_PEER_TYPE` device with `ble_peer_add_start()`. Its `config` is a `BlePeerConfig` with the address, the name, the GATT database and the operations of the transport.

The device is bound to the driver of its first service with one, by the compatible string `ble,svc:<uuid>`, such as `ble,svc:180d` or `ble,svc:6e400001-b5a3-f393-e0a9-e50e24dcca9e`. The 128-bit services come first, as they belong to a vendor. Services that peripherals have next to their main one (Battery) come last. A driver has a `BlePeerDriverApi` as its `api`.

Drivers read, write and enable notifications with blocking calls on their own task, such as `start_device`. Notifications arrive in `on_notify()` on the task of the transport. A write with a timeout of 0 doesn't wait, so `on_notify()` can write. The NimBLE transport pairs or encrypts the link when the peripheral requires it and repeats the request. A write that doesn't wait is sent once, without that retry. `ble_peer_is_connected()` and `ble_peer_get_rssi()` read the state of the link, and `ble_peer_set_connection_params()`, `ble_peer_set_phy()` and `ble_peer_set_data_length()` change it. Transports that can't return `ERROR_NOT_SUPPORTED`.

The GATT logic of the NimBLE transport (discovery, timeouts, the security retry) is behind `GattClientApi` (`platform-esp32/private/bluetooth/ble_gatt_client.h`), so it is tested on the host with a fake stack.

The kernel's `hid_over_gatt` driver (`ble,svc:1812`) puts peripherals with the HID service on the HID bus. NimBLE connects to several peripherals, up to `CONFIG_BT_NIMBLE_MAX_CONNECTIONS`, and makes one connection at a time. BlueZ adds peer devices for every connected peripheral with resolved services. The central profile is `BT_PROFILE_CENTRAL`, and the Bluetooth service connects the saved peripherals that have auto-connect enabled. On NimBLE it does so without a scan: `bluetooth_host_connect_any()` puts the bonded peripherals on the filter accept list and connects to the first that advertises.

The kernel's `ble_battery` driver (`ble,svc:180f`) adds a power supply child with the battery level. `hid_over_gatt` adds the same child when the peripheral has the Battery service. The supply reports `POWER_SUPPLY_SCOPE_DEVICE`, so it isn't shown as the battery of the system.

Scan results carry the advertised services, the appearance and the manufacturer, and `ble_peer_is_supported()` tells whether a driver exists for one of the services. An app that can ask the user registers a pairing agent with `bluetooth_set_pair_agent()`. Pairings then use passkeys or numeric comparison: the driver publishes `BT_EVENT_PAIR_REQUEST` and the app answers with `bluetooth_pair_respond()`.

## Consequences

- A module adds support for a peripheral with a driver for one of its services, on ESP32 and on Linux.
- On NimBLE the central role works next to a peripheral profile (HID device, serial, MIDI). The bonds with peripherals have a copy in the NVS namespace `btid_central`, which is left out of the bond sets of the identities and written to the active set after every switch. One connection is kept free for the host of an active profile.
- Starting the HID device profile changes the GATT services, which NimBLE refuses with a connection. Connected peripherals are disconnected for it and connect again afterwards.
- NimBLE keeps a peripheral without a driver connected for 30 seconds, then disconnects it. BlueZ keeps the connection, as BlueZ itself can use it, for example for HID.
- When a driver with a `ble,svc:` compatible is added, both transports try the connected peripherals without a driver again (`tactility/driver_listener.h`).
- NimBLE caches the GATT database of bonded peripherals per identity address and reuses it while the Database Hash (0x2B2A) is unchanged. For a peripheral without a readable hash the cache is reused as long as the bond exists. A Service Changed indication drops the cache, and the peer device is removed and added again.
- Device names come from advertisements and scan responses. A peripheral that sends neither has no name.
- BlueZ has no filter accept list over D-Bus, so there the service connects saved peripherals after a scan.
- The handles of the BlueZ transport are the ones in the paths of the D-Bus objects. For a characteristic that's the handle of its declaration, not of its value.
