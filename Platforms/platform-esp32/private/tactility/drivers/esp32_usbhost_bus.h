#pragma once

#include <stdbool.h>
#include <stdint.h>

#include <tactility/drivers/usb_host.h>
#include <tactility/error.h>

struct Device;
struct Esp32UsbHostBus;

/**
 * The transport of the USB host bus (tactility/drivers/usb_host_device.h): one USB client that adds a
 * kernel device for every connected USB device and does the transfers of their drivers.
 * The devices are added and removed on the USB host worker task. A driver that is added while a device
 * is connected is bound to it shortly after.
 */

/**
 * Registers the client. Call it after the USB host library was installed and the worker queue exists.
 * @param[in] host the USB host device, the parent of the USB devices
 * @param[in] hid_enabled, midi_enabled see esp32_usbhost_bus_set_class_enabled()
 * @param[out] out_bus the bus, passed to the other functions
 */
error_t esp32_usbhost_bus_start(struct Device* host, bool hid_enabled, bool midi_enabled, struct Esp32UsbHostBus** out_bus);

/**
 * Removes the USB devices, then releases the bus.
 * @retval ERROR_NONE the bus was freed
 * @return any other error when a device is still in use: the bus was retained and calling this again retries
 */
error_t esp32_usbhost_bus_stop(struct Esp32UsbHostBus* bus);

/**
 * While a class is disabled, drivers can't claim its interfaces. Disabling it stops the drivers that
 * use one, and enabling it binds the drivers again, before this returns.
 * @param[in] usb_class USB_HOST_CLASS_HID or USB_HOST_CLASS_MIDI, the classes whose drivers are on the bus
 * @retval ERROR_RESOURCE_BUSY the class is disabled, but a driver that uses it couldn't be stopped yet,
 * e.g. while a reference to its device is held. It is stopped once that is possible.
 */
error_t esp32_usbhost_bus_set_class_enabled(struct Esp32UsbHostBus* bus, enum UsbClass usb_class, bool enabled);

/**
 * Tells whether a driver of the bus uses an interface, so a class backend leaves it alone.
 * Waits a while for the bus to bind the drivers of a device that just connected, so don't call it
 * on the worker task.
 * @param[in] address the address of the USB device
 * @return false when no driver uses the interface, or when the bus doesn't know the device
 */
bool esp32_usbhost_bus_owns_interface(struct Esp32UsbHostBus* bus, uint8_t address, uint8_t interface_number);

/** Like esp32_usbhost_bus_owns_interface(), for any interface of the device with the interface class. */
bool esp32_usbhost_bus_owns_class(struct Esp32UsbHostBus* bus, uint8_t address, uint8_t interface_class);
