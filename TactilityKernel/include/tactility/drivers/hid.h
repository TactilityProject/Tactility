// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <tactility/error.h>

#ifdef __cplusplus
extern "C" {
#endif

struct Device;
struct DeviceType;

/**
 * @file hid.h
 * @brief HID bus: devices that speak HID reports, independent of the transport (USB, Bluetooth LE).
 *
 * A transport creates one HID_DEVICE_TYPE device per HID interface or peer with device_create() and starts it with
 * hid_device_add_start().
 * The device is bound to the most specific HID driver that matches its compatible string:
 * "hid,vvvv:pppp" (vendor and product id, lower case hex), then "hid,vvvv", then "hid,generic".
 * The kernel's generic driver handles keyboards, mice and consumer controls. A module adds drivers
 * for other devices (e.g. gamepads) with those compatible strings.
 *
 * A HID driver sets `device_type` to &HID_DEVICE_TYPE and `api` to a HidDriverApi.
 * It reads the report descriptor with hid_get_report_descriptor(), receives input reports through
 * HidDriverApi::on_input_report() and sends output reports with hid_send_report().
 * It creates its own child devices (keyboard, mouse, ...) in start_device and removes them in stop_device.
 */

enum HidBus {
    HID_BUS_UNKNOWN,
    HID_BUS_USB,
    HID_BUS_BLUETOOTH,
};

enum HidReportType {
    HID_REPORT_INPUT = 1,
    HID_REPORT_OUTPUT = 2,
    HID_REPORT_FEATURE = 3,
};

struct HidInfo {
    enum HidBus bus;
    /** 0 when the transport doesn't know it */
    uint16_t vendor_id;
    /** 0 when the transport doesn't know it */
    uint16_t product_id;
    uint16_t version;
};

/**
 * @brief Operations of a transport, called by the kernel on behalf of the HID driver.
 */
struct HidTransportApi {
    /**
     * @brief Sends an output or feature report.
     * May queue the report and return before it is sent. Must not block on the transport's own
     * event task, because HID drivers call it from HidDriverApi::on_input_report().
     * @param[in] context HidDeviceConfig::transport_context
     * @param[in] data the report without the report id
     */
    error_t (*send_report)(void* context, enum HidReportType type, uint8_t report_id, const uint8_t* data, size_t length);
};

/**
 * @brief The `config` of a HID_DEVICE_TYPE device, set by the transport. The memory it points to stays valid until the device is released.
 */
struct HidDeviceConfig {
    struct HidInfo info;
    /** NULL with length 0 when the transport couldn't read it */
    const uint8_t* report_descriptor;
    size_t report_descriptor_length;
    const struct HidTransportApi* transport;
    void* transport_context;
};

/**
 * @brief The `api` of a HID driver.
 */
struct HidDriverApi {
    /**
     * @brief Handles an input report.
     * Runs on the transport's event task: copy the data and don't block.
     * @param[in] device the HID device
     * @param[in] report_id the report id, 0 when the device doesn't use report ids
     * @param[in] data the report without the report id
     */
    void (*on_input_report)(struct Device* device, uint8_t report_id, const uint8_t* data, size_t length);
};

extern const struct DeviceType HID_DEVICE_TYPE;

/** Compatible string of the generic driver, the fallback for every HID device. */
#define HID_COMPATIBLE_GENERIC "hid,generic"

// region Transport functions

/**
 * @brief Binds @a device to the best matching HID driver, then adds and starts it.
 * @a device comes from device_create() with a HidDeviceConfig as config. The transport frees the memory that the
 * config points to in the release function of the device (device_set_release()), and removes the device with
 * device_destroy(), also when this fails.
 * Starting it starts the driver, which may add child devices: call it from a task that may do that,
 * not from an event callback of a radio or USB stack.
 * @param[in,out] device the device to add
 * @retval ERROR_NONE on success
 * @retval ERROR_NOT_FOUND no driver matches (not even the generic one)
 */
error_t hid_device_add_start(struct Device* device);

/**
 * @brief Passes an input report to the driver of @a device.
 * The transport must not call it while the device is being stopped: stop delivering reports first.
 * @param[in] data the report without the report id
 */
void hid_report_input(struct Device* device, uint8_t report_id, const uint8_t* data, size_t length);

// endregion

// region Driver functions

error_t hid_get_info(struct Device* device, struct HidInfo* out_info);

/**
 * @retval ERROR_NOT_SUPPORTED the transport has no report descriptor for this device
 */
error_t hid_get_report_descriptor(struct Device* device, const uint8_t** out_descriptor, size_t* out_length);

/**
 * @brief Sends an output or feature report, e.g. the LEDs of a keyboard or the rumble of a gamepad.
 * @param[in] data the report without the report id
 */
error_t hid_send_report(struct Device* device, enum HidReportType type, uint8_t report_id, const uint8_t* data, size_t length);

// endregion

// region Consumer keys

/**
 * @brief Called when a media key (HID Consumer page) is pressed or released.
 * Runs on the task of the transport: don't block, and don't add or remove callbacks.
 * @param[in] device the HID device
 * @param[in] usage Consumer page usage, e.g. HID_CONSUMER_USAGE_PLAY_PAUSE
 */
typedef void (*HidConsumerKeyCallback)(struct Device* device, uint16_t usage, bool pressed, void* context);

/**
 * @retval ERROR_NONE on success
 * @retval ERROR_RESOURCE no room for another callback
 */
error_t hid_consumer_key_callback_add(HidConsumerKeyCallback callback, void* context);

/**
 * @brief Removes a callback, also when it was added more than once. It isn't called anymore once this returns.
 * @retval ERROR_NOT_FOUND the callback wasn't added with this context
 */
error_t hid_consumer_key_callback_remove(HidConsumerKeyCallback callback, void* context);

/**
 * @brief Passes a media key press or release of @a device to every callback. For HID drivers.
 */
void hid_emit_consumer_key(struct Device* device, uint16_t usage, bool pressed);

// endregion

// region Report descriptor parsing

/** HidField::flags: the field holds one value per usage (as opposed to an array of usage indices) */
#define HID_FIELD_FLAG_VARIABLE (1U << 0)
/** HidField::flags: the values are relative to the previous report (e.g. mouse movement) */
#define HID_FIELD_FLAG_RELATIVE (1U << 1)
/** HidField::flags: logical_min is negative, so values are signed */
#define HID_FIELD_FLAG_SIGNED   (1U << 2)

#define HID_PAGE_GENERIC_DESKTOP 0x01
#define HID_PAGE_SIMULATION      0x02
#define HID_PAGE_KEYBOARD        0x07
#define HID_PAGE_LED             0x08
#define HID_PAGE_BUTTON          0x09
#define HID_PAGE_CONSUMER        0x0C

#define HID_USAGE_GENERIC_DESKTOP_POINTER  0x01
#define HID_USAGE_GENERIC_DESKTOP_MOUSE    0x02
#define HID_USAGE_GENERIC_DESKTOP_JOYSTICK 0x04
#define HID_USAGE_GENERIC_DESKTOP_GAMEPAD  0x05
#define HID_USAGE_GENERIC_DESKTOP_KEYBOARD 0x06
#define HID_USAGE_GENERIC_DESKTOP_KEYPAD   0x07
#define HID_USAGE_GENERIC_DESKTOP_MULTI_AXIS_CONTROLLER 0x08
#define HID_USAGE_GENERIC_DESKTOP_X        0x30
#define HID_USAGE_GENERIC_DESKTOP_Y        0x31
#define HID_USAGE_GENERIC_DESKTOP_Z        0x32
#define HID_USAGE_GENERIC_DESKTOP_RX       0x33
#define HID_USAGE_GENERIC_DESKTOP_RY       0x34
#define HID_USAGE_GENERIC_DESKTOP_RZ       0x35
#define HID_USAGE_GENERIC_DESKTOP_SLIDER   0x36
#define HID_USAGE_GENERIC_DESKTOP_DIAL     0x37
#define HID_USAGE_GENERIC_DESKTOP_WHEEL    0x38
#define HID_USAGE_GENERIC_DESKTOP_HAT_SWITCH  0x39
#define HID_USAGE_GENERIC_DESKTOP_DPAD_UP     0x90
#define HID_USAGE_GENERIC_DESKTOP_DPAD_DOWN   0x91
#define HID_USAGE_GENERIC_DESKTOP_DPAD_RIGHT  0x92
#define HID_USAGE_GENERIC_DESKTOP_DPAD_LEFT   0x93

#define HID_USAGE_SIMULATION_ACCELERATOR 0xC4
#define HID_USAGE_SIMULATION_BRAKE       0xC5

/** Combines a usage page and a usage into one value, as in HidField::application */
#define HID_USAGE_ID(page, usage) (((uint32_t)(page) << 16) | (uint32_t)(usage))

/**
 * @brief A field of a report, from a Main item of the report descriptor.
 * A Variable item with a list of usages is split into one field per usage (e.g. X, Y and Wheel).
 * A Variable item with a usage range stays one field: value i has usage usage_min + i (e.g. buttons).
 * An Array item stays one field: each value selects a usage of usage_min..usage_max (e.g. keys).
 * An Array item with a list of usages stays one field too: usage_min and usage_max are the lowest and highest usage of
 * the list, and hid_field_get_usage() finds the usage of a value.
 * Fields that start at a bit offset beyond 65535 are left out.
 */
struct HidField {
    enum HidReportType type;
    uint8_t report_id;
    /** Usage of the top level (application) collection, see HID_USAGE_ID() */
    uint32_t application;
    uint16_t usage_page;
    uint16_t usage_min;
    uint16_t usage_max;
    /** Offset of the first value in the report, after the report id */
    uint16_t bit_offset;
    uint16_t count;
    uint8_t bit_size;
    /** HID_FIELD_FLAG_* bits */
    uint8_t flags;
    int32_t logical_min;
    int32_t logical_max;
    /** The usage list of an Array item in the report descriptor, or NULL. For hid_field_get_usage(). */
    const uint8_t* usage_items;
    uint16_t usage_item_count;
    /** The usage page that applies at usage_items */
    uint16_t usage_items_page;
};

/**
 * @brief Parses the input, output and feature fields of a report descriptor. Constant (padding) items are skipped.
 * @param[in] descriptor the report descriptor, which must exist as long as the fields are used
 * @param[out] out_fields receives at most @a max_fields fields
 * @return the number of fields in the descriptor, which can be more than @a max_fields
 */
size_t hid_descriptor_parse(const uint8_t* descriptor, size_t length, struct HidField* out_fields, size_t max_fields);

/**
 * @return the length in bytes of a report, padding included and without its report id, or 0 when the descriptor has no such report
 */
size_t hid_descriptor_get_report_length(const uint8_t* descriptor, size_t length, enum HidReportType type, uint8_t report_id);

/**
 * @return true when the descriptor declares report ids, so every report starts with its id
 */
bool hid_descriptor_uses_report_ids(const uint8_t* descriptor, size_t length);

/**
 * @brief Reads value @a index of @a field from a report (without its report id).
 * Signed fields are sign extended.
 * @return the value, or 0 when the report is too short
 */
int32_t hid_field_get_value(const struct HidField* field, const uint8_t* report, size_t length, uint16_t index);

/**
 * @brief The usage of value @a index of a field.
 * @param[in] value the value, which selects the usage of an Array field
 * @return the usage, or 0 when an Array value is out of the logical range (nothing pressed)
 */
uint16_t hid_field_get_usage(const struct HidField* field, uint16_t index, int32_t value);

// endregion

#ifdef __cplusplus
}
#endif
