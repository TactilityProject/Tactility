#include <sdkconfig.h>
#if CONFIG_SOC_USB_OTG_SUPPORTED && CONFIG_TINYUSB_MIDI_COUNT

#include <tactility/concurrent/mutex.h>
#include <tactility/device.h>
#include <tactility/driver.h>
#include <tactility/drivers/esp32_usbdevice.h>
#include <tactility/drivers/midi.h>
#include <tactility/drivers/midi_port.h>
#include <tactility/drivers/usb_device_controller.h>
#include <tactility/drivers/usb_midi_device.h>
#include <tactility/drivers/usb_midi_packet.h>
#include <tactility/log.h>
#include <tactility/Memory.hpp>

#include <tinyusb.h>
#include <tusb.h>

#include <atomic>
#include <cstring>

#define TAG "esp32_usb_midi_device"
#define GET_CONFIG(device) ((const Esp32UsbDeviceChildConfig*)(device)->config)

// ---- MIDI device descriptor set ----
// TUD_MIDI_DESCRIPTOR consumes 2 interfaces internally (Audio Control + MIDI Streaming,
// itfnum and itfnum+1 - see TUD_MIDI_DESC_HEAD in usbd.h), unlike HID/MSC/CDC which use 1
// each - allocate_interfaces(2, 1, 1, ...) in midi_device_start() reflects that.

static const tusb_desc_device_t midi_device_descriptor = {
    .bLength            = sizeof(tusb_desc_device_t),
    .bDescriptorType    = TUSB_DESC_DEVICE,
    .bcdUSB             = 0x0200,
    .bDeviceClass       = TUSB_CLASS_MISC,
    .bDeviceSubClass    = MISC_SUBCLASS_COMMON,
    .bDeviceProtocol    = MISC_PROTOCOL_IAD,
    .bMaxPacketSize0    = CFG_TUD_ENDPOINT0_SIZE,
    .idVendor           = 0x303A, // Espressif VID
    .idProduct          = 0x4005,
    .bcdDevice          = 0x0100,
    .iManufacturer      = 0x01,
    .iProduct           = 0x02,
    .iSerialNumber      = 0x03,
    .bNumConfigurations = 0x01,
};

static const char midi_langid_descriptor[] = { 0x09, 0x04 };
// index 2 (iProduct) is overwritten by set_name() before start(), see
// midi_device_set_name()/midi_device_start(). Index 4 is the jack name (see
// midi_device_start()).
//
// The interface string index is literal 0 ("no string" - a real, well-defined USB concept: the
// host skips string lookup entirely, distinct from an empty string AT a valid index), not an
// index into this table at all. An earlier attempt used an empty "" entry at a real index
// instead of literal 0 - that crashed the device outright on Windows (Code 10,
// STATUS_DEVICE_DATA_ERROR): empty-string-at-a-valid-index and "no string" (index 0) are not
// the same thing, only the latter is safe. Both Windows' newer MIDI naming and MIDIBerry were
// confirmed (live test) to concatenate interface-string + jack-string into one displayed name,
// so leaving the interface string as "no string" (0) means only the jack string shows, instead
// of duplicating/prefixing the product name.
static char midi_product_string[32] = "Tactility MIDI Device";
static const char* const midi_string_descriptor[] = {
    midi_langid_descriptor, "Tactility", midi_product_string, "123456", midi_product_string,
};
static constexpr uint8_t MIDI_STRIDX_JACK = 4;

// ---- Connection ----

constexpr TickType_t SEND_TIMEOUT = pdMS_TO_TICKS(500);

struct UsbMidiDeviceCtx {
    MidiPort* port = nullptr;
    Mutex send_mutex {};
    /** Makes messages that are being sent end */
    std::atomic<bool> stopping { false };
    /** Only used on the TinyUSB task */
    MidiParser parsers[USB_MIDI_CABLE_COUNT] {};

    UsbMidiDeviceCtx() { mutex_construct(&send_mutex); }
    ~UsbMidiDeviceCtx() { mutex_destruct(&send_mutex); }
};

// The receive callback of TinyUSB has no context. It only runs while the USB device slot is claimed.
static UsbMidiDeviceCtx* receive_ctx = nullptr;

static void on_connection_changed(void* context, bool connected) {
    auto* ctx = static_cast<UsbMidiDeviceCtx*>(context);
    if (connected) {
        for (auto& parser : ctx->parsers) {
            parser = {};
        }
    }
    midi_port_set_connected(ctx->port, connected);
}

struct Sender {
    UsbMidiDeviceCtx* ctx;
    TickType_t timeout;
};

static error_t write_packet(void* context, const uint8_t packet[USB_MIDI_PACKET_SIZE]) {
    const auto* sender = static_cast<Sender*>(context);
    const TickType_t start = xTaskGetTickCount();
    while (true) {
        if (sender->ctx->stopping || !tud_mounted()) {
            return ERROR_INVALID_STATE;
        }
        if (tud_midi_packet_write(packet)) {
            return ERROR_NONE;
        }
        // The buffer is full until the host reads from it
        if (xTaskGetTickCount() - start >= sender->timeout) {
            return ERROR_TIMEOUT;
        }
        vTaskDelay(1);
    }
}

static error_t send(struct Device* device, const uint8_t* data, size_t length, TickType_t timeout) {
    auto* controller = device_get_parent(device);
    if (usb_device_controller_get_active_class(controller) != USB_DEVICE_CLASS_MIDI) {
        return ERROR_INVALID_STATE;
    }
    auto* ctx = static_cast<UsbMidiDeviceCtx*>(device_get_driver_data(device));
    if (!mutex_try_lock(&ctx->send_mutex, timeout)) {
        return ERROR_TIMEOUT;
    }
    Sender sender { .ctx = ctx, .timeout = timeout };
    const error_t error = usb_midi_encode(0, data, length, write_packet, &sender);
    mutex_unlock(&ctx->send_mutex);
    return error;
}

// ---- MIDI device API ----

static error_t midi_device_start(struct Device* device) {
    auto* controller = device_get_parent(device);
    auto* ctx = static_cast<UsbMidiDeviceCtx*>(device_get_driver_data(device));

    error_t begin_result = usb_device_controller_begin_claim(controller);
    if (begin_result != ERROR_NONE) {
        return begin_result;
    }

    struct UsbInterfaceAllocation alloc;
    error_t alloc_result = usb_device_controller_allocate_interfaces(controller, /*interface_count=*/2,
                                                                       /*in_endpoint_count=*/1, /*out_endpoint_count=*/1, &alloc);
    if (alloc_result != ERROR_NONE) {
        return alloc_result;
    }

    // TUD_MIDI_DESCRIPTOR (the usbd.h convenience macro) hardcodes its jack descriptors' string
    // index to 0 (no string) - it isn't a parameter the macro exposes. Built by hand here with a
    // real string index for the jack (instead of the macro's hardcoded 0), while keeping the
    // interface string index at literal 0 (see comment above on midi_string_descriptor for why 0,
    // not an empty table entry). Interface/endpoint numbers come from allocate_interfaces() at claim
    // time rather than compile-time constants, since CDC may now be composited in after MIDI.
    const uint8_t itf_ac = alloc.first_interface_number;
    const uint8_t midi_bytes[] = {
        TUD_MIDI_DESC_HEAD(itf_ac, 0, 1),
        TUD_MIDI_DESC_JACK_DESC(1, MIDI_STRIDX_JACK),
        TUD_MIDI_DESC_EP(alloc.first_out_endpoint, 64, 1),
        TUD_MIDI_JACKID_IN_EMB(1),
        TUD_MIDI_DESC_EP(alloc.first_in_endpoint, 64, 1),
        TUD_MIDI_JACKID_OUT_EMB(1),
    };
#if (TUD_OPT_HIGH_SPEED)
    // TinyUSB only accepts bulk endpoints of 512 bytes on a high-speed port
    const uint8_t midi_hs_bytes[] = {
        TUD_MIDI_DESC_HEAD(itf_ac, 0, 1),
        TUD_MIDI_DESC_JACK_DESC(1, MIDI_STRIDX_JACK),
        TUD_MIDI_DESC_EP(alloc.first_out_endpoint, 512, 1),
        TUD_MIDI_JACKID_IN_EMB(1),
        TUD_MIDI_DESC_EP(alloc.first_in_endpoint, 512, 1),
        TUD_MIDI_JACKID_OUT_EMB(1),
    };
#endif

    struct UsbDeviceClaimConfig claim_config = {};
    claim_config.device_descriptor = &midi_device_descriptor;
    claim_config.string_descriptor = midi_string_descriptor;
    claim_config.string_descriptor_count = sizeof(midi_string_descriptor) / sizeof(midi_string_descriptor[0]);
    claim_config.primary.descriptor_bytes = midi_bytes;
    claim_config.primary.descriptor_bytes_len = sizeof(midi_bytes);
#if (TUD_OPT_HIGH_SPEED)
    claim_config.primary.hs_descriptor_bytes = midi_hs_bytes;
    claim_config.primary.hs_descriptor_bytes_len = sizeof(midi_hs_bytes);
#endif
    claim_config.primary.interface_count = 2;
    claim_config.primary.in_endpoint_count = 1;
    claim_config.primary.out_endpoint_count = 1;
    claim_config.on_connection_changed = on_connection_changed;
    claim_config.connection_context = ctx;

    ctx->stopping = false;
    receive_ctx = ctx;
    return usb_device_controller_claim(controller, USB_DEVICE_CLASS_MIDI, &claim_config);
}

static error_t midi_device_stop(struct Device* device) {
    auto* controller = device_get_parent(device);
    if (usb_device_controller_get_active_class(controller) != USB_DEVICE_CLASS_MIDI) {
        return ERROR_INVALID_STATE;
    }
    auto* ctx = static_cast<UsbMidiDeviceCtx*>(device_get_driver_data(device));
    ctx->stopping = true;
    midi_port_disconnect(ctx->port);
    const error_t error = usb_device_controller_release(controller, USB_DEVICE_CLASS_MIDI);
    // The host can have connected until TinyUSB stopped
    midi_port_set_connected(ctx->port, false);
    return error;
}

static error_t midi_device_set_name(struct Device* device, const char* name) {
    (void)device;
    if (name == nullptr) {
        strncpy(midi_product_string, "Tactility MIDI Device", sizeof(midi_product_string) - 1);
        midi_product_string[sizeof(midi_product_string) - 1] = '\0';
        return ERROR_NONE;
    }
    strncpy(midi_product_string, name, sizeof(midi_product_string) - 1);
    midi_product_string[sizeof(midi_product_string) - 1] = '\0';
    return ERROR_NONE;
}

static error_t midi_device_send(struct Device* device, const uint8_t* msg, size_t len) {
    return send(device, msg, len, 0);
}

static bool midi_device_is_connected(struct Device* device) {
    auto* controller = device_get_parent(device);
    if (controller == nullptr || usb_device_controller_get_active_class(controller) != USB_DEVICE_CLASS_MIDI) {
        return false;
    }
    return tud_mounted();
}

extern const UsbMidiDeviceApi esp32_usb_midi_device_api = {
    .start        = midi_device_start,
    .stop         = midi_device_stop,
    .set_name     = midi_device_set_name,
    .send         = midi_device_send,
    .is_connected = midi_device_is_connected,
};

// ---- Driver lifecycle ----
// Defined in each board's .dts as a child of usbdevice0 (e.g. usbdevicemidi0) - the devicetree
// compiler wires device_get_parent() to the controller automatically.

extern "C" {

// Runs on the TinyUSB task
void tud_midi_rx_cb(uint8_t itf) {
    Device* port = midi_port_get_device(receive_ctx->port);
    uint8_t packets[64];
    uint32_t count;
    // Data without a port is dropped, so the host can keep sending
    while ((count = tud_midi_n_packet_read_n(itf, packets, sizeof(packets) / USB_MIDI_PACKET_SIZE)) > 0) {
        if (port != nullptr) {
            usb_midi_receive(receive_ctx->parsers, port, packets, count * USB_MIDI_PACKET_SIZE);
        }
    }
    if (port != nullptr) {
        device_put(port);
    }
}

static error_t port_get_info(struct Device* device, struct MidiInfo* out_info) {
    (void)device;
    *out_info = {
        .capabilities = MIDI_CAPABILITY_INPUT | MIDI_CAPABILITY_OUTPUT,
        .input_cable_count = 1,
        .output_cable_count = 1,
    };
    return ERROR_NONE;
}

static error_t port_send(struct Device* device, uint8_t cable, const uint8_t* data, size_t length) {
    (void)cable;
    return send(device_get_parent(device), data, length, SEND_TIMEOUT);
}

static const MidiApi port_api = {
    .get_info = port_get_info,
    .send = port_send,
};

/** The MIDI port, which exists while a USB host is connected */
Driver esp32_usb_midi_port_driver = {
    .name         = "esp32_usb_midi_port",
    .compatible   = nullptr,
    .start_device = nullptr,
    .stop_device  = nullptr,
    .probe = nullptr,
    .api          = &port_api,
    .device_type  = &MIDI_TYPE,
    .watch        = nullptr,
    .internal     = nullptr,
};

static error_t start_device(struct Device* device) {
    (void)GET_CONFIG(device); // no configuration - placeholder only
    auto* ctx = tt::newObject<UsbMidiDeviceCtx>();
    if (ctx == nullptr) {
        return ERROR_OUT_OF_MEMORY;
    }
    const error_t error = midi_port_create(device, "usb_midi_port", &esp32_usb_midi_port_driver, &ctx->port);
    if (error != ERROR_NONE) {
        tt::deleteObject(ctx);
        return error;
    }
    device_set_driver_data(device, ctx);
    return ERROR_NONE;
}

static error_t stop_device(struct Device* device) {
    // Safety cleanup: release the slot if it's still held (e.g. this device is stopped while
    // MIDI is still active).
    midi_device_stop(device);
    auto* ctx = static_cast<UsbMidiDeviceCtx*>(device_get_driver_data(device));
    const error_t error = midi_port_free(ctx->port);
    if (error != ERROR_NONE) {
        return error;
    }
    receive_ctx = nullptr;
    device_set_driver_data(device, nullptr);
    tt::deleteObject(ctx);
    return ERROR_NONE;
}

Driver esp32_usb_midi_device_driver = {
    .name         = "esp32_usb_midi_device",
    .compatible   = (const char*[]) { "espressif,esp32-usbdevice-midi", nullptr },
    .start_device = start_device,
    .stop_device  = stop_device,
    .probe = nullptr,
    .api          = &esp32_usb_midi_device_api,
    .device_type  = &USB_MIDI_DEVICE_TYPE,
    .internal     = nullptr,
};

} // extern "C"

#endif // CONFIG_SOC_USB_OTG_SUPPORTED && CONFIG_TINYUSB_MIDI_COUNT
