# Architecture: Hardware Abstraction Layer

## Driver

A driver generally consists of:
- Registration of driver in parent module (optional, but desirable)
- YAML bindings in the `bindings/` folder
- An `#include` that is used in the `.dts` file. The include is in `[projectname]/bindings/[drivername].h`
- The driver implementation: a `.cpp` and `.h` file. The implementation is C++, but the header exposes pure C functions. C implementations are allowed, but C++ is preferred.

Drivers are part of a kernel module.

`start_device()`, `stop_device()` and `probe()` can run on a task with its stack in external RAM, such as the kernel worker (`<tactility/kernel_worker.h>`). Such a task must not access the internal flash: NVS, preferences, and partitions or file systems on it (ADR 0040).
Run that work with `file_ops_run()` (`<tactility/file_ops.h>`), as `esp32_flash_fatfs` does for its mount. SD cards, USB storage and SPI NAND aren't the internal flash.

A driver whose device sits on a shared SPI controller (parent device type `SPI_CONTROLLER_TYPE`)
must bracket its own bus access with `spi_controller_lock()`/`spi_controller_unlock()`
(`spi_controller_lock_bus_of()`/`spi_controller_unlock_bus_of()` for the common case of a direct
child), at the logical-operation level rather than per primitive. This is needed because drivers use
ESP-IDF's own SPI drivers (e.g. `esp_lcd` SPI panel IO, `sdspi`), whose transfers bypass the Tactility
SPI controller. The kernel's generic device-type wrappers (`display.cpp`, `pointer.cpp`, etc.) don't
lock either (ADR 0016).

Power actions (restart, power off, suspend, light sleep, deep sleep) go through `power_request()` and `power_is_supported()` (`<tactility/power.h>`).
Check `power_is_supported_with_wake_time()` before a sleep with a wake time: `power_is_supported()` only covers sleeps without one.
`power_get_wake_cause()` tells what ended the last sleep, also after a deep sleep booted the system. Don't call `esp_sleep_get_wakeup_cause()`.
Every ESP32 board has a `sleep0` node (`espressif,esp32-sleep`) from its MCU `.dtsi` that sleeps on a timer. Boards add wake pins with `&sleep0 { wakeup-gpios = <...>; };`.
Hardware that can perform one provides a `POWER_CONTROLLER_TYPE` device, e.g. a child device of a PMIC next to its power supply, and drivers prepare for an action with `KERNEL_EVENT_POWER_PREPARE`.

Displays that show only black and white report `DISPLAY_COLOR_FORMAT_MONOCHROME` (1 = white, MSB = leftmost pixel), not `GRAYSCALE8`, and their devices set `font.bitsPerPixel=1`.
Their `draw_bitmap()` accepts partial areas aligned to 8 pixels in both directions, or the driver reports `DISPLAY_CAPABILITY_REQUIRES_FULL_FRAME` (ADR 0029).
Drivers whose panels only accept some areas report `DISPLAY_CAPABILITY_REQUIRES_FULL_WIDTH` or `DISPLAY_CAPABILITY_REQUIRES_EVEN_AREA`, and the LVGL bridge rounds the areas. Don't round areas in board code. Code that calls `draw_bitmap()` directly respects these capabilities (ADR 0036).
Drivers of `DISPLAY_CAPABILITY_SLOW_REFRESH` displays never DMA from the buffer that `draw_bitmap()` gets. On devices with PSRAM, these displays get a full height LVGL draw buffer in external RAM, so a redraw reaches the driver in one `draw_bitmap()` call. Their boards don't set `lvgl.drawBufferLines` or `lvgl.preferExternalRam` (ADR 0035).

Drivers for USB devices that are connected to a USB host bind by compatible string on the USB host bus (`<tactility/drivers/usb_host_device.h>`): `usb,vvvv:pppp` for a whole device (`USB_HOST_DEVICE_TYPE`), or `usb,class:cc`, `usb,class:cc.ss` or `usb,class:cc.ss.pp` for a function (`USB_HOST_INTERFACE_TYPE`).
They use the `usb_host_*` functions for transfers, never the USB functions of the platform. `on_data()` runs on the task of the transport: it doesn't block and does no file operations.
A driver that is added while its device is connected is bound to it automatically, unless the function has a driver already (then after the device connects again): a transport calls `usb_host_device_rescan()` for its devices when `driver_get_add_count()` changed.
Class backends of `esp32_usbhost` call `esp32_usbhost_owns_interface()` or `esp32_usbhost_owns_class()` before they open a device or claim an interface, and skip it when the bus has a driver for it (ADR 0037).

Game controllers are `GAMEPAD_TYPE` devices (`<tactility/drivers/gamepad.h>`) with a standard layout: buttons by position (`GAMEPAD_BUTTON_SOUTH` is A on Xbox), the main D-pad as buttons, sticks -32768 to 32767 and triggers 0 to 32767, scaled by the driver. Other controls are extra buttons, extra axes and hats.
Drivers call `gamepad_publish()` with the previous and the new state after every change, and publish a released state before they remove the device. Apps read `gamepad_get_state()` or subscribe to `gamepad_event_channel()` (buttons and hats) and `gamepad_axes_event_channel()`.
A driver for a HID controller binds by `hid,vvvv:pppp` and creates its own gamepad device. The generic HID driver maps standard HID gamepads (ADR 0038).

MIDI ports are `MIDI_TYPE` devices (`<tactility/drivers/midi.h>`) that exist while connected. Apps send complete messages with `midi_send()` and subscribe to `midi_event_channel()` and `midi_sysex_event_channel()` (SysEx in chunks).
Drivers of byte streams pass received bytes to `midi_parser_receive()`, with a `MidiParser` per cable. The driver starts and stops its transport outside of `MIDI_TYPE`.
Drivers that learn about connections on the task of a stack create the port with `MidiPort` (`<tactility/drivers/midi_port.h>`). Packet formats are in `usb_midi_packet.h` and `ble_midi_packet.h` (ADR 0043).

Modules with drivers can be stored in:
- TactilityKernel
- A subproject in `Platforms` folder
- A subproject in `Devices` folder
- A subproject in `Drivers` folder

## Kernel Modules

Kernel module names are lower case and postfixed with `-module`.

Projects that are kernel modules:

1. Declare a `struct Module`
2. Contain a `module.yaml` file that declares a list of dependencies (for parsing the devicetree) and specifies the bindings folder that contains the drivers' YAML definitions. For example:
```yaml
dependencies:
  - TactilityKernel
bindings: bindings
```
