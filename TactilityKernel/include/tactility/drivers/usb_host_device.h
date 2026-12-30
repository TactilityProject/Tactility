// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <tactility/error.h>
#include <tactility/freertos/freertos.h>

#ifdef __cplusplus
extern "C" {
#endif

struct Device;
struct DeviceType;

/**
 * @file usb_host_device.h
 * @brief USB host bus: the USB devices that are connected to a USB host, independent of the host controller.
 *
 * A transport (the driver of a USB host) creates one USB_HOST_DEVICE_TYPE device per connected USB device
 * with device_create() and starts it with usb_host_device_add_start(). The device is bound to the driver with the compatible string
 * "usb,vvvv:pppp" (vendor and product id, lower case hex), which then owns every interface.
 *
 * Without such a driver, the kernel's composite driver adds one USB_HOST_INTERFACE_TYPE child per function:
 * the interfaces of an interface association, or a single interface. A child is bound to the most specific
 * driver of "usb,class:cc.ss.pp", "usb,class:cc.ss" and "usb,class:cc" (class, subclass and protocol of the
 * function, lower case hex). A function without a driver gets no child. The interfaces of an association
 * without a driver are functions of their own.
 *
 * A driver sets `device_type` to &USB_HOST_DEVICE_TYPE or &USB_HOST_INTERFACE_TYPE and `api` to a
 * UsbHostDriverApi. It claims its interfaces in start_device and releases them in stop_device.
 * The driver functions below accept both kinds of devices.
 */

// region Descriptors

#define USB_DESCRIPTOR_TYPE_DEVICE 0x01
#define USB_DESCRIPTOR_TYPE_CONFIGURATION 0x02
#define USB_DESCRIPTOR_TYPE_STRING 0x03
#define USB_DESCRIPTOR_TYPE_INTERFACE 0x04
#define USB_DESCRIPTOR_TYPE_ENDPOINT 0x05
#define USB_DESCRIPTOR_TYPE_INTERFACE_ASSOCIATION 0x0B

#define USB_CLASS_CODE_AUDIO 0x01
#define USB_CLASS_CODE_CDC 0x02
#define USB_CLASS_CODE_HID 0x03
#define USB_CLASS_CODE_PRINTER 0x07
#define USB_CLASS_CODE_MASS_STORAGE 0x08
#define USB_CLASS_CODE_HUB 0x09
#define USB_CLASS_CODE_CDC_DATA 0x0A
#define USB_CLASS_CODE_VENDOR_SPECIFIC 0xFF

/** The direction bit of an endpoint address and of UsbSetupPacket::request_type */
#define USB_DIRECTION_IN 0x80

enum UsbSpeed {
    USB_HOST_SPEED_LOW,
    USB_HOST_SPEED_FULL,
    USB_HOST_SPEED_HIGH,
};

enum UsbTransferType {
    USB_TRANSFER_CONTROL = 0,
    USB_TRANSFER_ISOCHRONOUS = 1,
    USB_TRANSFER_BULK = 2,
    USB_TRANSFER_INTERRUPT = 3,
};

/** One alternate setting of an interface */
struct UsbInterfaceInfo {
    uint8_t number;
    uint8_t alt_setting;
    uint8_t endpoint_count;
    uint8_t interface_class;
    uint8_t interface_subclass;
    uint8_t interface_protocol;
    /** The index of the string descriptor with its name, 0 when it has none */
    uint8_t string_index;
    /**
     * The interface descriptor inside the configuration descriptor. The descriptors that follow it,
     * up to the next interface descriptor, belong to this alternate setting: see usb_descriptor_next().
     */
    const uint8_t* descriptor;
};

struct UsbEndpointInfo {
    /** The endpoint number, with USB_DIRECTION_IN for an IN endpoint */
    uint8_t address;
    enum UsbTransferType type;
    uint16_t max_packet_size;
    uint8_t interval;
};

/**
 * @brief Iterates over the descriptors of a configuration descriptor.
 * @param[in] descriptors the configuration descriptor with all the descriptors that follow it
 * @param[in] length the length of @a descriptors
 * @param[in] current the previous result, or NULL for the first descriptor
 * @return the next descriptor, which lies completely inside @a descriptors: byte 0 is its length and
 * byte 1 its type. NULL at the end, or when a descriptor has an invalid length.
 */
const uint8_t* usb_descriptor_next(const uint8_t* descriptors, size_t length, const uint8_t* current);

// endregion

// region Devices

struct UsbHostDeviceInfo {
    uint16_t vendor_id;
    uint16_t product_id;
    /** The release number of the device (bcdDevice) */
    uint16_t version;
    uint8_t device_class;
    uint8_t device_subclass;
    uint8_t device_protocol;
    enum UsbSpeed speed;
    /** The address of the device on the bus */
    uint8_t address;
};

/** The setup stage of a control transfer, with the values in the byte order of the CPU */
struct UsbSetupPacket {
    /** bmRequestType: USB_DIRECTION_IN, the type and the recipient */
    uint8_t request_type;
    uint8_t request;
    uint16_t value;
    uint16_t index;
    /** The length of the data stage */
    uint16_t length;
};

/**
 * @brief Operations of the transport that created the USB device.
 * The blocking operations run on the task of the caller, never on the task of the transport.
 */
struct UsbHostTransportApi {
    /**
     * With a timeout of 0 a transfer that receives no data is copied and queued, and must then work on the task of the transport.
     * @param[in,out] data UsbSetupPacket::length bytes, sent or received depending on the direction. NULL when the length is 0.
     * @param[out] out_length the number of bytes that were transferred in the data stage, can be NULL
     */
    error_t (*control_transfer)(void* context, const struct UsbSetupPacket* setup, uint8_t* data, size_t* out_length, TickType_t timeout);
    /** Claims the interface, selects the alternate setting and opens its endpoints */
    error_t (*claim_interface)(void* context, uint8_t interface_number, uint8_t alt_setting);
    error_t (*release_interface)(void* context, uint8_t interface_number);
    /**
     * A transfer on a bulk or interrupt endpoint of a claimed interface.
     * With a timeout of 0 an OUT transfer is copied and queued, and must then work on the task of the transport.
     * @param[out] out_length the number of bytes that were transferred, can be NULL
     */
    error_t (*transfer)(void* context, uint8_t endpoint_address, uint8_t* data, size_t length, size_t* out_length, TickType_t timeout);
    /** Starts or stops receiving from an IN endpoint of a claimed interface. The data goes to usb_host_device_receive(). */
    error_t (*endpoint_listen)(void* context, uint8_t endpoint_address, bool enabled);
    /** Clears the halt (stall) of an endpoint on the device and the host */
    error_t (*clear_halt)(void* context, uint8_t endpoint_address);
};

/** The `config` of a USB_HOST_DEVICE_TYPE device, set by the transport. It doesn't change while the device exists. */
struct UsbHostDeviceConfig {
    struct UsbHostDeviceInfo info;
    /** The active configuration descriptor with the interface, endpoint and class descriptors that follow it */
    const uint8_t* configuration_descriptor;
    size_t configuration_descriptor_length;
    const struct UsbHostTransportApi* transport;
    void* transport_context;
};

/** The function of a USB_HOST_INTERFACE_TYPE device */
struct UsbHostInterface {
    /** The first interface of the function */
    uint8_t interface_number;
    /** More than 1 for the interfaces of an interface association, which are numbered consecutively */
    uint8_t interface_count;
    uint8_t function_class;
    uint8_t function_subclass;
    uint8_t function_protocol;
};

/** The `api` of a driver for USB devices or their interfaces */
struct UsbHostDriverApi {
    /**
     * @brief Data from an IN endpoint that the driver listens to with usb_host_endpoint_listen().
     * Runs on the task of the transport: copy the data, don't block and don't do file operations.
     * Of the blocking functions, only usb_host_transfer() and usb_host_control_transfer() with a timeout of 0 are allowed.
     * Only runs while the device is started. Data that arrives before start_device returned is dropped:
     * use usb_host_transfer() to receive during start_device.
     */
    void (*on_data)(struct Device* device, uint8_t endpoint_address, const uint8_t* data, size_t length);
    /**
     * @brief Receiving from an IN endpoint that the driver listens to failed, so data can be missing before the next on_data().
     * The transport receives again by itself. Drivers that combine packets drop an incomplete message here.
     * Has the same restrictions as on_data(). Optional.
     */
    void (*on_data_lost)(struct Device* device, uint8_t endpoint_address);
};

/** A USB device that is connected to a USB host */
extern const struct DeviceType USB_HOST_DEVICE_TYPE;

/** A function (one or more interfaces) of a USB device. Its parent is the USB_HOST_DEVICE_TYPE device. */
extern const struct DeviceType USB_HOST_INTERFACE_TYPE;

/** Compatible string of the composite driver, the fallback for every USB device */
#define USB_HOST_COMPATIBLE_COMPOSITE "usb,composite"

// endregion

// region Transport functions

/**
 * @brief Binds @a device to the driver for its vendor and product id, or else to the composite driver,
 * then adds and starts it.
 * @a device comes from device_create() with a UsbHostDeviceConfig as config. The transport frees the memory
 * that the config points to in the release function of the device (device_set_release()).
 * Starting it starts drivers, which do transfers and may add child devices: call it from a task that may
 * do that, not from the task that handles the events of the USB stack.
 * The transport removes the device with device_stop_remove() or device_destroy(), also when this fails. It stops
 * delivering data first and makes pending transfers fail. The removal fails when a driver can't stop yet: call it
 * again later.
 * @param[in,out] device the device to add
 * @retval ERROR_NONE on success, also when no driver was found for any function
 * @return any other error when the device wasn't started
 */
error_t usb_host_device_add_start(struct Device* device);

/**
 * @brief Passes the data of an IN endpoint to the driver that listens to it.
 * The transport must not call it while the device is being stopped.
 * @param[in] device the USB_HOST_DEVICE_TYPE device
 */
void usb_host_device_receive(struct Device* device, uint8_t endpoint_address, const uint8_t* data, size_t length);

/**
 * @brief Tells the driver that listens to an IN endpoint that data can be missing, after a transfer failed.
 * The transport must not call it while the device is being stopped.
 * @param[in] device the USB_HOST_DEVICE_TYPE device
 */
void usb_host_device_data_lost(struct Device* device, uint8_t endpoint_address);

/**
 * @brief Tells whether a driver is bound that uses an interface: the driver of the device itself, or the
 * driver of the function with the interface.
 * Must not run while the device is being stopped.
 * @param[in] device the USB_HOST_DEVICE_TYPE device
 */
bool usb_host_device_is_interface_bound(struct Device* device, uint8_t interface_number);

/**
 * @brief Binds the drivers that were added after the device was: the functions without a driver get
 * another chance.
 * Call it from the task that adds and removes the device. It starts drivers, like usb_host_device_add_start().
 * @param[in] device the USB_HOST_DEVICE_TYPE device
 * @return true when a driver for the vendor and product id exists that the device isn't bound to. The
 * transport then removes the device and adds it again.
 */
bool usb_host_device_rescan(struct Device* device);

// endregion

// region Driver functions

error_t usb_host_get_info(struct Device* device, struct UsbHostDeviceInfo* out_info);

/**
 * @retval ERROR_INVALID_ARGUMENT @a device is not a USB_HOST_INTERFACE_TYPE device
 */
error_t usb_host_get_interface(struct Device* device, struct UsbHostInterface* out_interface);

/** @return the active configuration descriptor with the descriptors that follow it, valid while the device exists */
const uint8_t* usb_host_get_configuration_descriptor(struct Device* device, size_t* out_length);

/**
 * @brief Finds an alternate setting of an interface in the configuration descriptor.
 * @retval ERROR_NOT_FOUND the device has no such interface or alternate setting
 */
error_t usb_host_find_interface(struct Device* device, uint8_t interface_number, uint8_t alt_setting, struct UsbInterfaceInfo* out_interface);

/**
 * @brief Finds the first endpoint of an interface with a transfer type and direction.
 * @param[in] interface_info an interface from usb_host_find_interface()
 * @param[in] in true for an IN endpoint (device to host)
 * @retval ERROR_NOT_FOUND the interface has no such endpoint
 */
error_t usb_host_find_endpoint(struct Device* device, const struct UsbInterfaceInfo* interface_info, enum UsbTransferType type, bool in, struct UsbEndpointInfo* out_endpoint);

/**
 * @brief A control transfer on the default endpoint. Blocks: don't call it from on_data().
 * With a timeout of 0 a transfer that receives no data is copied and queued, and this returns before
 * it is sent: on_data() can call it then.
 * @param[in,out] data UsbSetupPacket::length bytes, sent or received depending on the direction. NULL when the length is 0.
 * @param[out] out_length the number of bytes that were transferred in the data stage, can be NULL
 * @retval ERROR_TIMEOUT the device didn't answer in time
 */
error_t usb_host_control_transfer(struct Device* device, const struct UsbSetupPacket* setup, uint8_t* data, size_t* out_length, TickType_t timeout);

/**
 * @brief Reads a string descriptor in US English as UTF-8. Blocks: don't call it from on_data().
 * @param[in] index the index of the string descriptor, e.g. UsbInterfaceInfo::string_index
 * @param[out] out the string, cut to fit and always terminated
 * @retval ERROR_NOT_FOUND @a index is 0, which means the device has no such string
 */
error_t usb_host_get_string(struct Device* device, uint8_t index, char* out, size_t out_size, TickType_t timeout);

/**
 * @brief Claims an interface, selects an alternate setting and opens its endpoints.
 * Claim it again with another alternate setting after usb_host_release_interface() to change the setting.
 * @retval ERROR_RESOURCE_BUSY the interface is claimed already
 */
error_t usb_host_claim_interface(struct Device* device, uint8_t interface_number, uint8_t alt_setting);

/** Stops listening to the endpoints of the interface and releases it */
error_t usb_host_release_interface(struct Device* device, uint8_t interface_number);

/**
 * @brief Sends to an OUT endpoint or receives from an IN endpoint (bulk or interrupt) of a claimed interface.
 * Blocks until the transfer is done. With a timeout of 0 an OUT transfer is copied and queued, and this
 * returns before it is sent: on_data() can call it then.
 * @param[in,out] data the data to send, or the buffer for the received data
 * @param[out] out_length the number of bytes that were transferred, can be NULL
 * @retval ERROR_TIMEOUT the transfer didn't finish in time and was cancelled, together with the other
 * transfers of the endpoint: use an endpoint from one task at a time
 */
error_t usb_host_transfer(struct Device* device, uint8_t endpoint_address, uint8_t* data, size_t length, size_t* out_length, TickType_t timeout);

/**
 * @brief Starts or stops receiving from an IN endpoint (bulk or interrupt) of a claimed interface.
 * The data arrives in UsbHostDriverApi::on_data(). Don't use usb_host_transfer() on the endpoint meanwhile.
 * @retval ERROR_TIMEOUT receiving didn't stop in time: on_data() isn't called anymore, call again to finish
 */
error_t usb_host_endpoint_listen(struct Device* device, uint8_t endpoint_address, bool enabled);

/** Clears the halt (stall) of an endpoint. Blocks: don't call it from on_data(). */
error_t usb_host_clear_halt(struct Device* device, uint8_t endpoint_address);

// endregion

#ifdef __cplusplus
}
#endif
