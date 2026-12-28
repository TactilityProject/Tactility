# Architecture: Device/Driver/Module System (kernel layer, C API)

The kernel uses a Linux-inspired device model (ADR 0004):

- **Module** (`struct Module`): loadable unit that registers drivers, hardware and symbols. Lifecycle: `module_construct` → `module_add` → `module_start`. Each device board and platform is a module.
- **Driver** (`struct Driver`): binds to devices via `compatible` strings (like devicetree). Has `start_device`/`stop_device` callbacks and an `api` pointer for type-specific operations.
- **Device** (`struct Device`): represents hardware. Lifecycle: `device_construct` → `device_add` → `device_start`. Has a parent-child tree, driver binding, and locking.
- **DeviceType** (`struct DeviceType`): enables discovering devices by category (e.g. `DISPLAY_TYPE`, `TOUCH_TYPE`, `UART_CONTROLLER_TYPE`).

Devices are defined via **devicetree** `.dts` files in each `Devices/<id>/` folder. A board includes the `.dtsi` file of its MCU from `Platforms/platform-esp32/dts/` with `/include/ "dts/<mcu>.dtsi"` and changes included nodes with `&<label> { ... };`, e.g. `&ble0 { status = "disabled"; };` (ADR 0028). A board whose USB port is wired to the USB pins of the MCU also includes `dts/esp32-usbdevice.dtsi`, which has `usbdevice0` with the HID, MIDI and mass storage device classes, and sets `hardware.usbDeviceModeEnabled=true` in `device.properties`. Both are needed. Only the serial console is added per board: `&usbdevice0 { usbdevicecdc0 { ... }; };` with `hardware.tinyUsbCdc=true`. Don't put nodes that depend on the wiring of a board in the `.dtsi` file of an MCU (ADR 0028). A custom devicetree compiler (`Buildscripts/DevicetreeCompiler/compile.py`) generates C code from these files. Each device folder also has a `module.yaml` specifying dependencies and the `.dts` file.
