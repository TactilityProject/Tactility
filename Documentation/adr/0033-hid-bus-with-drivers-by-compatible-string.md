# 0033. HID bus with drivers by compatible string

- Status: Proposed
- Date: 2026-12-18

## Context

The BLE HID host and the USB HID host each decoded reports themselves. The BLE host guessed boot keyboard and mouse layouts from the report map and created `KEYBOARD_TYPE` and `MOUSE_TYPE` devices. The USB host switched keyboards and mice to the boot protocol, decoded consumer controls with `hid_consumer`, and sent its own `UsbHidEvent` queue to `UsbHidInput` in Tactility, which created LVGL input devices next to the ones of `lvgl-module`.

Code outside the firmware couldn't see a connected HID device or its reports, so support for other devices (gamepads, vendor specific devices) needed changes in both transports.

Alternatives considered:

- A device type per kind of HID device (gamepad, keyboard) created by the transports. Every new kind would still need changes in every transport.
- A report subscription on the transport device. A driver for a specific device couldn't replace the generic handling, so both would act on the same reports.

## Decision

The kernel has a HID bus (`tactility/drivers/hid.h`). A transport creates one `HID_DEVICE_TYPE` device per USB interface or BLE peer with `hid_device_add_start()`. Its `config` is a `HidDeviceConfig` with the bus, vendor and product id, the report descriptor and the operations of the transport. The transport passes input reports to `hid_report_input()`.

The device is bound to the most specific driver of `hid,vvvv:pppp`, `hid,vvvv` and `hid,generic`. A HID driver has a `HidDriverApi` as its `api`. It parses the descriptor with `hid_descriptor_parse()`, sends output reports with `hid_send_report()` and creates its own child devices.

The kernel's generic driver (`hid,generic`) creates a keyboard and a mouse child from the report descriptor, sets the lock LEDs of keyboards, and passes media keys to the callbacks of `hid_consumer_key_callback_add()`. USB interfaces use the report protocol.

## Consequences

- A module adds support for a device with a driver for its compatible string, without changes to the transports.
- The keyboards and mice of both transports go through `lvgl-module`. `UsbHidInput`, `USB_HOST_HID_TYPE` and `usb_host_hid.h` are gone.
- The mouse wheel is part of `MouseApi` (`read_wheel`). `lvgl-module` sends it as arrow keys and the secondary button as Escape, also for BLE mice.
- When a more specific driver is added, devices on the generic driver are bound to it. A device whose children are in use at that moment keeps the generic driver and its children. It is bound when it connects again, or when another matching driver is added.
- BLE devices that send several report characteristics without report ids are decoded as one report.
