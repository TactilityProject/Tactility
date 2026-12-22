# Migrating from 0.10 to 0.11

The breaking changes since 0.10.0, for apps, drivers, kernel modules and boards outside this repository.

## Everything built with the SDK

Rebuild all apps and kernel modules with the 0.11.0 SDK and set `target.sdk` to `0.11.0`. Public structs such as `struct Driver` changed, so kernel modules that were built for 0.10 don't load.

The SDK and simulator aren't published for macOS anymore. Use Linux, or WSL on Windows.

## Apps

### Removed functions

| Removed | Use |
|---|---|
| `system_restart()` | `power_request(POWER_ACTION_RESTART, 0)` (`<tactility/power.h>`) |
| `system_restart_is_supported()` | `power_is_supported(POWER_ACTION_RESTART)` |
| `power_supply_power_off()` | `power_request(POWER_ACTION_POWER_OFF, 0)` |
| `power_supply_supports_power_off()` | `power_is_supported(POWER_ACTION_POWER_OFF)` |
| `sleep_controller_deep_sleep()` | `power_request(POWER_ACTION_DEEP_SLEEP, 0)` |
| `bluetooth_find_first_ready_device()` | `device_get_first_active_by_type(&BLUETOOTH_TYPE, &device)`, then `device_put()` when you're done |
| `bluetooth_serial_get_device()`, `bluetooth_midi_get_device()`, `bluetooth_hid_device_get_device()` | `bluetooth_serial_get()`, `bluetooth_midi_get()`, `bluetooth_hid_device_get()` |
| `paths_get_data_root_path()` | `paths_get_root_path()` (`<tactility/paths.h>`) |
| `paths_is_data_root_mounted()` | `paths_is_root_mounted()` |
| `pointer_*()` and `POINTER_TYPE` (`<tactility/drivers/pointer.h>`) | `touch_*()` and `TOUCH_TYPE` (`<tactility/drivers/touch.h>`) |

`<tactility/system_restart.h>`, `<tactility/drivers/sleep_controller.h>` and `<tactility/drivers/pointer.h>` don't exist anymore.

### Changed structs and events

- `KeyboardKeyData` has no `ctrl` and `alt` fields anymore. Use `modifiers` with `KEYBOARD_MODIFIER_CTRL` and `KEYBOARD_MODIFIER_ALT`. Keyboard drivers set `modifiers` too.
- `KERNEL_EVENT_DEEP_SLEEP_PREPARE` is removed. Use `KERNEL_EVENT_POWER_PREPARE` and check that the `action` of its `PowerEvent` is `POWER_ACTION_DEEP_SLEEP`. The values of `KERNEL_EVENT_LOCATION_TIME` and the events after it changed.

### Changed functions

- `bluetooth_service_connect()`, `bluetooth_service_disconnect()` and `bluetooth_service_unpair()` return an `error_t` instead of `void`. After an error, no event follows.
- The codec from `audio_stream_get_codec()` holds a reference: call `device_put()` on it when you're done.
- The devices that `device_for_each()`, `device_for_each_child()` and `device_for_each_of_type()` pass are only valid during the callback. Call `device_get()` in the callback to use a device afterwards.

## Drivers and kernel modules

### Struct Driver

`struct Driver` has a new optional field `watch`, between `device_type` and `internal`. Initializers without field names must add it (`NULL` when unused).

### Devices

- `device_start()` and `device_stop()` return the error of the driver's `start_device` or `stop_device`. They returned `ERROR_RESOURCE` for almost every error, so don't compare with that.
- `device_stop()` fails with `ERROR_RESOURCE_BUSY` while a child device is still running, or when a call into the driver doesn't return within a second. Child devices that the driver didn't create itself must be stopped first.
- `DEVICE_EVENT_STOP_FAILED` is a new event. It follows `DEVICE_EVENT_STOPPING` when the stop failed.
- `device_lock()` isn't recursive anymore, and the kernel takes the same lock. While you hold it, don't call device functions on the same device, such as `device_get()` or `device_start()`, and don't add or remove its children.
- A device that fails to start doesn't stop the boot anymore. The error is logged. Check `device_is_ready()` before you use a device.
- Hotplug starts and stops devices on the kernel worker instead of the timer task. Its stack can be in external RAM, so `start_device`, `stop_device` and `probe` must not access the internal flash directly. Use `file_ops_run()` (`<tactility/file_ops.h>`).
- `device_listener_remove()` and `driver_listener_remove()` wait for a callback that is running on another task. Don't hold a lock that the callback takes.

### Drivers that power off, restart, sleep or read touch input

| Removed | Use |
|---|---|
| `system_restart_set_function()` | A `POWER_CONTROLLER_TYPE` device that supports `POWER_ACTION_RESTART` (`<tactility/drivers/power_controller.h>`) |
| `supports_power_off` and `power_off` of `PowerSupplyApi` | A `POWER_CONTROLLER_TYPE` device that supports `POWER_ACTION_POWER_OFF`, e.g. as a child device next to the power supply |
| `SleepControllerApi`, `SLEEP_CONTROLLER_TYPE` | A `POWER_CONTROLLER_TYPE` device that supports `POWER_ACTION_DEEP_SLEEP` and reports its wake sources |
| `PointerApi`, `POINTER_TYPE` | `TouchApi` and `TOUCH_TYPE` |

`power_request()` only uses power controllers. `lvgl_pointer_*` functions only accept `TOUCH_TYPE` devices.

### Wi-Fi and Bluetooth drivers

- `event_subscribe` and `event_unsubscribe` are removed from `WifiApi` and `BluetoothApi`. The kernel manages the subscriptions.
- Emit events with `wifi_event_emit()` and `bluetooth_event_emit()`. The latter replaces `bluetooth_event_queue()`.

### Transports for HID, BLE and USB devices

A transport creates its devices with `device_create()`, which copies the name and the config, and sets the parent there:

| 0.10 | 0.11 |
|---|---|
| `hid_device_add_start(device, parent)` | `device_create(parent, ...)`, then `hid_device_add_start(device)` |
| `ble_peer_add_start(device, parent)` | `device_create(parent, ...)`, then `ble_peer_add_start(device)` |
| `usb_host_device_add_start(device, parent)` | `device_create(parent, ...)`, then `usb_host_device_add_start(device)` |
| `hid_device_stop_remove()`, `ble_peer_stop_remove()`, `usb_host_device_stop_remove()` | `device_destroy()`, or `device_stop_remove()` and a later `device_put()` |

Free the memory that the config points to in the function set with `device_set_release()`. Call `device_destroy()` also when adding or starting the device failed. When it fails, call it again later.

### LVGL devices

Set the device of an `LvglDeviceContext` with `bind()`, not through the `device` field: the destructor releases a reference to it.

## Boards

- `hardware.usbHostEnabled` is removed from `device.properties`, and `device.py` refuses it. Add an `espressif,esp32-usbhost` node to the `.dts` file of the board instead. Without that node the firmware has no USB host drivers, also on the ESP32-S3, where they were always included.
