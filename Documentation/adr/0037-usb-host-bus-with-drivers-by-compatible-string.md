# 0037. USB host bus with drivers by compatible string

- Status: Proposed
- Date: 2026-12-18

## Context

The USB host driver of ESP32 had one backend per class (HID, MIDI, mass storage, audio), compiled into `platform-esp32`. Each backend had its own client of the USB stack, found its devices and claimed interfaces itself. `UsbHostApi` only switched these classes on and off.

A connected USB device had no kernel device, and transfers needed the functions of the USB stack of ESP-IDF, which modules don't get. Support for another device (a serial adapter, a gamepad with a vendor specific protocol, a printer) needed changes in the platform, and a driver for one product couldn't take a device before a class backend did.

Alternatives considered:

- Exporting the ESP-IDF USB host functions to modules. Drivers would only work on ESP32, each would need its own client and task, and nothing would bind a device to the code that supports it.
- One kernel device per interface, without a device for the USB device. Drivers for one product often need every interface, and the control endpoint and the descriptors belong to the device.
- Asynchronous transfers with callbacks, like the USB stack. Drivers would become state machines.

## Decision

The kernel has a USB host bus (`tactility/drivers/usb_host_device.h`). A transport, the driver of a USB host, adds one `USB_HOST_DEVICE_TYPE` device per connected USB device with `usb_host_device_add_start()`. Its `config` is a `UsbHostDeviceConfig` with the vendor and product id, the active configuration descriptor and the operations of the transport.

The device is bound to the driver with the compatible string `usb,vvvv:pppp`, which owns every interface. Without one, the kernel's composite driver (`usb,composite`) adds one `USB_HOST_INTERFACE_TYPE` child per function: the interfaces of an interface association, or a single interface. A child is bound to the most specific driver of `usb,class:cc.ss.pp`, `usb,class:cc.ss` and `usb,class:cc`. A function without a driver gets no child. The interfaces of an association without a driver are functions of their own, so a driver for one of them can still bind (e.g. MIDI Streaming next to the audio interfaces of a sound card).

A driver has a `UsbHostDriverApi` as its `api`. It claims its interfaces, and does control, bulk and interrupt transfers with blocking calls on its own task, such as `start_device`. To receive continuously it listens to an IN endpoint with `usb_host_endpoint_listen()`, and the data arrives in `on_data()` on the task of the transport. A transfer with a timeout of 0 that sends (to an OUT endpoint, or a control transfer that receives no data) is queued and doesn't wait, so `on_data()` can send. The same functions work on a USB device and on its interface devices.

The USB host driver of ESP32 is the first transport (`esp32_usbhost_bus.cpp`). One client of the USB stack opens every connected device and adds and removes the kernel devices on the worker task of the host. Its class backends ask the bus with `esp32_usbhost_owns_interface()` or `esp32_usbhost_owns_class()` before they open a device or claim an interface, and leave it alone when a bus driver uses it.

HID is a driver on this bus (`usb_host_hid.cpp`, `usb,class:03`): it reads the report descriptor, listens to the interrupt endpoint and adds the interface to the HID bus (ADR 0033). It replaces the HID backend of ESP32 and the `usb_host_hid` component of Espressif. MIDI is a driver on this bus too (`usb_host_midi.cpp`, `usb,class:01.03`): it adds a `USB_HOST_MIDI_TYPE` device per MIDI Streaming interface and replaces the MIDI backend. The HID and MIDI class switches of `UsbHostApi` stay: while a class is disabled, the transport refuses to claim its interfaces.

A driver that is added later, such as the driver of a module that is loaded while its device is connected, is bound without a call of the module: the transport sees that drivers were added (`driver_get_add_count()`) and calls `usb_host_device_rescan()` for its devices. A driver for the product takes the device, and a driver for a class gets the functions that have no driver. A function that has a driver keeps it, also when the new driver is more specific.

The names `usb_host_device_*` and `usb_host_*` are for devices connected to the host. `usb_*_device` (`usb_hid_device.h`, `usb_msc_device.h`) remains the device role.

## Consequences

- A module adds support for a USB device with a driver for its ids or its class, without changes to the platform.
- A bus driver wins from a class backend of the host, so a module can replace the handling of a keyboard or a drive.
- A class backend waits for the bus to bind the drivers of a device before it opens it, at most 2 seconds.
- USB HID and MIDI work on every transport of the bus, and several MIDI devices work at the same time. Mass storage and audio stay backends.
- A module that handles one kind of HID device uses the HID bus (`hid,vvvv:pppp`), or a more specific string than `usb,class:03` on this bus.
- With the HID or MIDI class disabled, no driver can use an interface of that class, also not the driver of a module.
- No isochronous transfers, so audio and video drivers can't use the bus.
- A driver for a product takes the whole device, also the interfaces that a class driver could handle.
- A driver that is added after a device connected is bound to it shortly after. A function that has a driver already, and an interface that a class backend uses already, stay there until the device connects again.
- A module can't be unloaded while one of its drivers is bound to a connected device.
- A control transfer that times out can't be cancelled. The transport keeps the device open until the transfer ends.
- `on_data()` only runs while the device is started. A driver that needs an answer during `start_device` receives it with a blocking transfer.
