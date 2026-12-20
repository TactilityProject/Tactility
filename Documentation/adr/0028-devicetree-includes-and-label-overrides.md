# 0028. Devicetree includes and label overrides

- Status: Proposed
- Date: 2026-12-12

## Context

Every device's `.dts` file repeated the nodes of its MCU, such as `gpio0` with the GPIO count of the chip, `wifi0` and `ble0`. A fix to one of them had to be repeated in 40+ files.

Standard devicetree shares such nodes with `.dtsi` files that a board includes and then changes. Linux and Zephyr run the C preprocessor for this, but our `.dts` files pass their `#include <...>` lines through to the generated C code, so the preprocessor can't be used. Alternatives considered:

- Listing several `.dts` files in `module.yaml` and joining them. A board can't change a shared node.
- Including files without overrides. Same limitation.
- Full devicetree semantics with `/delete-node/` and `/delete-property/`. More work than needed now.

## Decision

The devicetree compiler supports `/include/ "<path>"` and `&<label> { ... };`, after the parsing step and before code generation (`Buildscripts/DevicetreeCompiler/source/merge.py`):

- `/include/` lines sit next to the `#include` lines. The path is relative to the including file, or to the folder of a module from the `dependencies` of `module.yaml`. Included files start with `/dts-v1/;` too.
- Nodes with the same name and unit address are merged: a property replaces the property with the same name, and child nodes are merged recursively. The nodes of an included file come before the nodes of the including file.
- `&<label> { ... };` merges its content into the node with that label, in file order. Without such a label it uses the node with that node name, which must be the only node with that name. An unknown label, an ambiguous node name, a missing include and an include cycle are errors.
- Duplicate `#include` and `#define` lines are removed.

Each MCU has a `.dtsi` file in `Platforms/platform-esp32/dts/` (`esp32.dtsi`, `esp32s3.dtsi`, `esp32s31.dtsi`, `esp32p4.dtsi`) with the nodes the chip has: `gpio0` with its GPIO count, and `wifi0` and `ble0` on chips with a radio. A board without Bluetooth disables `ble0` with `&ble0 { status = "disabled"; };`.

Nodes that depend on how a board is wired are not in the `.dtsi` file of the MCU, also not as disabled nodes: the children of a disabled node are still started. Such nodes get a `.dtsi` file of their own that a board includes when it has that wiring. `esp32-usbdevice.dtsi` has `usbdevice0` with the USB device classes HID, MIDI and mass storage (`usbdevicehid0`, `usbdevicemidi0` and `usbdevicemsc0`), for boards whose USB port is wired to the USB pins of the MCU. These boards set `hardware.usbDeviceModeEnabled` in `device.properties`, so `device.py` enables the same classes in the `sdkconfig`. The serial console (`usbdevicecdc0` with `hardware.tinyUsbCdc`) stays a choice of the board, which adds it with `&usbdevice0 { ... };`.

## Consequences

- MCU properties live in one place, and a board only describes its own hardware.
- Converting a device moves the chip nodes in front of its other nodes, which changes the order in which those devices start.
- A board can't remove an included node. It can only disable it. `/delete-node/` can be added when that's needed.
- All ESP32 devices include the `.dtsi` file of their MCU. Chips with a radio of their own use the `espressif,esp32-wifi-pinned` driver. ESP32-P4 boards define `wifi0` themselves, as their radio is a companion chip.
