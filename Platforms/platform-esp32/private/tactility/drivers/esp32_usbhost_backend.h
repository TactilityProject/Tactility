#pragma once

#include <stdint.h>

#include <tactility/error.h>

struct Device;

/**
 * Detects connections for one USB class while the USB host runs.
 * Creates a child device of the host for each connection and destroys it on disconnect.
 */
struct Esp32UsbHostBackend {
    /**
     * @param[in] host the USB host device
     * @param[out] out_context the backend state, passed to stop()
     */
    error_t (*start)(struct Device* host, void** out_context);
    /**
     * Destroys the connected devices, then releases the backend.
     * @retval ERROR_NONE the context was freed
     * @return any other error when the context is still in use and was retained
     */
    error_t (*stop)(void* context);
};

/**
 * Tells whether a driver of the USB host bus (tactility/drivers/usb_host_device.h) uses an interface.
 * A backend checks this before it opens a device or claims an interface, and leaves it alone when true.
 * Waits a while for the drivers of a device that just connected, so call it from the task of the backend.
 * @param[in] host the USB host device
 * @param[in] address the address of the USB device
 */
bool esp32_usbhost_owns_interface(struct Device* host, uint8_t address, uint8_t interface_number);

/** Like esp32_usbhost_owns_interface(), for any interface of the device with the interface class. */
bool esp32_usbhost_owns_class(struct Device* host, uint8_t address, uint8_t interface_class);

extern const struct Esp32UsbHostBackend esp32_usbhost_msc_backend;
extern const struct Esp32UsbHostBackend esp32_usbhost_uac_backend;
