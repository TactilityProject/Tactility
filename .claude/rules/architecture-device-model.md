# Architecture: Device/Driver/Module System (kernel layer, C API)

The kernel uses a Linux-inspired device model (ADR 0004):

- **Module** (`struct Module`): loadable unit that registers drivers, hardware and symbols. Lifecycle: `module_construct` → `module_add` → `module_start`. Each device board and platform is a module.
- **Driver** (`struct Driver`): binds to devices via `compatible` strings (like devicetree). Has `start_device`/`stop_device` callbacks and an `api` pointer for type-specific operations.
- **Device** (`struct Device`): represents hardware. Lifecycle: `device_construct` → `device_add` → `device_start`. Has a parent-child tree, driver binding, and locking.
- **DeviceType** (`struct DeviceType`): enables discovering devices by category (e.g. `DISPLAY_TYPE`, `TOUCH_TYPE`, `UART_CONTROLLER_TYPE`).

Using devices (ADR 0040):

- Hold a reference while you use or keep a `Device*`: `device_get()` and `device_put()`, or `tt::DeviceRef` (`<tactility/DeviceRef.hpp>`) in C++. The `device_get_by_*()` and `device_get_first_*()` functions return one that you release. A device that `device_for_each*()` passes is only valid during the callback.
- `device_stop()`, `device_destroy()` and related functions can fail, e.g. with `ERROR_RESOURCE_BUSY`. Keep the device and call them again later, and only free its memory after they succeed.
- `device_lock()` isn't recursive, and the kernel takes the same lock. Don't call device functions on a device while you hold its lock.
- Create devices that appear while the system runs with `device_create()` or `device_create_child()`, and free memory that their config points to in the function set with `device_set_release()`.
- Functions of a device type in the kernel call the driver within a `DeviceCall` (`private/tactility/device_internal.h`).

Starting devices (ADR 0041):

- A device that fails to start doesn't stop the boot. Check `device_is_ready()` before you use a device, and handle its absence.
- Return `ERROR_PROBE_DEFER` from `start_device` when a device that the driver needs hasn't started yet.
- A driver with a `probe` that can detect changes itself implements `watch` and calls `device_hotplug_notify()`, so its devices aren't polled.

Devices are defined via **devicetree** `.dts` files in each `Devices/<id>/` folder. A board includes the `.dtsi` file of its MCU from `Platforms/platform-esp32/dts/` with `/include/ "dts/<mcu>.dtsi"` and changes included nodes with `&<label> { ... };`, e.g. `&ble0 { status = "disabled"; };` (ADR 0028). A board whose USB port is wired to the USB pins of the MCU also includes `dts/esp32-usbdevice.dtsi`, which has `usbdevice0` with the HID, MIDI and mass storage device classes, and sets `hardware.usbDeviceModeEnabled=true` in `device.properties`. Both are needed. Only the serial console is added per board: `&usbdevice0 { usbdevicecdc0 { ... }; };` with `hardware.tinyUsbCdc=true`. The USB host drivers are only in the firmware of boards with an `espressif,esp32-usbhost` node in their `.dts` file, also when it's disabled: `device.py` sets `CONFIG_TT_USB_HOST` for them. Only add the node when the port is wired to the USB pins of the MCU. Don't put nodes that depend on the wiring of a board in the `.dtsi` file of an MCU (ADR 0028). A custom devicetree compiler (`Buildscripts/DevicetreeCompiler/compile.py`) generates C code from these files. Each device folder also has a `module.yaml` specifying dependencies and the `.dts` file.
