#include <sdkconfig.h>
#ifdef CONFIG_SOC_USB_OTG_SUPPORTED

#include <tactility/Memory.hpp>
#include <tactility/concurrent/mutex.h>
#include <tactility/device.h>
#include <tactility/drivers/esp32_usbhost_backend.h>
#include <tactility/drivers/esp32_usbhost_task.h>
#include <tactility/drivers/esp32_usbhost_worker.h>
#include <tactility/drivers/hid.h>
#include <tactility/log.h>

#include <atomic>
#include <cstdio>
#include <cstring>

#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/task.h>
#include <freertos/semphr.h>

#include <usb/hid_host.h>

#define TAG "esp32_usbhost_hid"

constexpr auto HID_EVENT_QUEUE_SIZE   = 8;
constexpr auto HID_PROC_TASK_STACK    = 4096;
constexpr auto HID_PROC_TASK_PRIORITY = 5;
constexpr auto HID_STOP_TIMEOUT_MS    = 2000;
constexpr auto OUTPUT_POLL_MS         = 100;
constexpr size_t MAX_INTERFACES       = 4;
constexpr size_t MAX_REPORT_SIZE      = 64;
constexpr size_t NAME_SIZE            = 12;
// A reference to a HID device is held for a short time, e.g. by an app that reads it
constexpr auto REMOVE_RETRY_COUNT     = 50;
constexpr auto REMOVE_RETRY_MS        = 100;

// The boot protocol report of a mouse: 3 buttons, X and Y
constexpr uint8_t BOOT_MOUSE_DESCRIPTOR[] = {
    0x05, 0x01, 0x09, 0x02, 0xA1, 0x01, 0x09, 0x01, 0xA1, 0x00, 0x05, 0x09, 0x19, 0x01, 0x29, 0x03,
    0x15, 0x00, 0x25, 0x01, 0x95, 0x03, 0x75, 0x01, 0x81, 0x02, 0x95, 0x01, 0x75, 0x05, 0x81, 0x01,
    0x05, 0x01, 0x09, 0x30, 0x09, 0x31, 0x15, 0x81, 0x25, 0x7F, 0x75, 0x08, 0x95, 0x02, 0x81, 0x06,
    0xC0, 0xC0,
};

typedef struct {
    hid_host_device_handle_t handle;
    hid_host_driver_event_t event;
    void* arg;
} hid_dev_event_t;

struct UsbHidContext;

/** A HID interface of a USB device, exposed as a HID_DEVICE_TYPE device */
struct UsbHidInterface {
    UsbHidContext* ctx = nullptr;
    hid_host_device_handle_t handle = nullptr;
    Device device = {};
    HidDeviceConfig config = {};
    char name[NAME_SIZE] = {};
    bool usesReportIds = false;
    // Set while the device is started, guarded by UsbHidContext::interfaceMutex
    bool active = false;
    error_t removeError = ERROR_NONE;

    // An output report waiting for the proc task, because a control transfer must not be sent from the event callback
    Mutex outputMutex = {};
    bool outputPending = false;
    HidReportType outputType = HID_REPORT_OUTPUT;
    uint8_t output[MAX_REPORT_SIZE + 1] = {};
    size_t outputLength = 0;
};

struct UsbHidContext {
    QueueHandle_t        hid_event_queue    = nullptr;
    TaskHandle_t         hid_proc_task      = nullptr;
    SemaphoreHandle_t    hid_proc_task_done = nullptr;
    std::atomic<bool>    hid_proc_running{false};

    Device* host = nullptr;
    // Guards the slots and UsbHidInterface::active, so no report is passed while a device stops
    Mutex interfaceMutex = {};
    UsbHidInterface* interfaces[MAX_INTERFACES] = {};
};

// region HID transport

static uint8_t to_esp_report_type(HidReportType type) {
    return type == HID_REPORT_FEATURE ? HID_REPORT_TYPE_FEATURE : HID_REPORT_TYPE_OUTPUT;
}

static error_t send_report(void* context, HidReportType type, uint8_t report_id, const uint8_t* data, size_t length) {
    auto* iface = static_cast<UsbHidInterface*>(context);
    if (length > MAX_REPORT_SIZE || type == HID_REPORT_INPUT) {
        return ERROR_INVALID_ARGUMENT;
    }
    mutex_lock(&iface->outputMutex);
    // The data of a device with report ids starts with the id
    size_t offset = 0;
    if (report_id != 0) {
        iface->output[0] = report_id;
        offset = 1;
    }
    memcpy(iface->output + offset, data, length);
    iface->outputLength = offset + length;
    iface->outputType = type;
    iface->outputPending = true;
    mutex_unlock(&iface->outputMutex);
    return ERROR_NONE;
}

static const HidTransportApi hid_transport_api = {
    .send_report = send_report,
};

struct PendingOutput {
    hid_host_device_handle_t handle;
    HidReportType type;
    uint8_t reportId;
    uint8_t data[MAX_REPORT_SIZE + 1];
    size_t length;
};

/** @return true when the interface had an output report waiting */
static bool take_output(UsbHidInterface* iface, PendingOutput& out) {
    mutex_lock(&iface->outputMutex);
    const bool pending = iface->outputPending;
    if (pending) {
        iface->outputPending = false;
        out.handle = iface->handle;
        out.type = iface->outputType;
        out.length = iface->outputLength;
        memcpy(out.data, iface->output, out.length);
        out.reportId = iface->usesReportIds ? out.data[0] : 0;
    }
    mutex_unlock(&iface->outputMutex);
    return pending;
}

// endregion

// region Interfaces

static void add_on_worker(void* context) {
    auto* iface = static_cast<UsbHidInterface*>(context);
    if (hid_device_add_start(&iface->device, iface->ctx->host) == ERROR_NONE) {
        mutex_lock(&iface->ctx->interfaceMutex);
        iface->active = true;
        mutex_unlock(&iface->ctx->interfaceMutex);
    }
}

static void remove_on_worker(void* context) {
    auto* iface = static_cast<UsbHidInterface*>(context);
    error_t error = hid_device_stop_remove(&iface->device);
    for (int i = 0; error != ERROR_NONE && i < REMOVE_RETRY_COUNT; i++) {
        vTaskDelay(pdMS_TO_TICKS(REMOVE_RETRY_MS));
        error = hid_device_stop_remove(&iface->device);
    }
    iface->removeError = error;
}

static void free_interface(UsbHidInterface* iface) {
    mutex_destruct(&iface->outputMutex);
    tt::deleteObject(iface);
}

/**
 * Stops passing reports and removes the device. The slot is freed by the caller.
 * @return false when the device couldn't be removed, so the interface that holds it must stay allocated
 */
static bool deactivate_interface(UsbHidInterface* iface) {
    mutex_lock(&iface->ctx->interfaceMutex);
    const bool was_active = iface->active;
    iface->active = false;
    mutex_unlock(&iface->ctx->interfaceMutex);
    if (!was_active) {
        return true;
    }
    iface->removeError = ERROR_RESOURCE;
    if (esp32_usbhost_run_on_worker(iface->ctx->host, remove_on_worker, iface) != ERROR_NONE || iface->removeError != ERROR_NONE) {
        LOG_E(TAG, "Failed to remove %s, keeping its memory", iface->name);
        return false;
    }
    return true;
}

static void release_slot(UsbHidContext* ctx, UsbHidInterface* iface) {
    mutex_lock(&ctx->interfaceMutex);
    for (auto& slot : ctx->interfaces) {
        if (slot == iface) {
            slot = nullptr;
        }
    }
    mutex_unlock(&ctx->interfaceMutex);
}

static void hid_interface_callback(hid_host_device_handle_t handle, const hid_host_interface_event_t event, void* arg) {
    auto* iface = static_cast<UsbHidInterface*>(arg);
    auto* ctx = iface->ctx;

    switch (event) {
        case HID_HOST_INTERFACE_EVENT_INPUT_REPORT: {
            uint8_t data[MAX_REPORT_SIZE] = {};
            size_t length = 0;
            if (hid_host_device_get_raw_input_report_data(handle, data, sizeof(data), &length) != ESP_OK || length == 0) {
                break;
            }
            uint8_t report_id = 0;
            const uint8_t* report = data;
            if (iface->usesReportIds) {
                report_id = data[0];
                report++;
                length--;
            }
            mutex_lock(&ctx->interfaceMutex);
            if (iface->active) {
                hid_report_input(&iface->device, report_id, report, length);
            }
            mutex_unlock(&ctx->interfaceMutex);
            break;
        }

        case HID_HOST_INTERFACE_EVENT_DISCONNECTED: {
            // Also called by the first hid_host_device_close() of backend_stop(), so this owns the interface
            LOG_I(TAG, "%s disconnected", iface->name);
            const bool removed = deactivate_interface(iface);
            release_slot(ctx, iface);
            hid_host_device_close(handle);
            if (removed) {
                free_interface(iface);
            }
            break;
        }

        case HID_HOST_INTERFACE_EVENT_TRANSFER_ERROR:
            LOG_W(TAG, "%s transfer error", iface->name);
            break;

        default:
            break;
    }
}

static void open_interface(UsbHidContext* ctx, hid_host_device_handle_t handle) {
    hid_host_dev_params_t params;
    if (hid_host_device_get_params(handle, &params) != ESP_OK) {
        return;
    }

    auto* iface = tt::newObject<UsbHidInterface>();
    if (iface == nullptr) {
        LOG_E(TAG, "out of memory");
        return;
    }
    iface->ctx = ctx;
    iface->handle = handle;
    mutex_construct(&iface->outputMutex);

    size_t slot_index = MAX_INTERFACES;
    mutex_lock(&ctx->interfaceMutex);
    for (size_t i = 0; i < MAX_INTERFACES; i++) {
        if (ctx->interfaces[i] == nullptr) {
            ctx->interfaces[i] = iface;
            slot_index = i;
            break;
        }
    }
    mutex_unlock(&ctx->interfaceMutex);
    if (slot_index == MAX_INTERFACES) {
        LOG_W(TAG, "too many HID interfaces, ignoring one");
        free_interface(iface);
        return;
    }

    const hid_host_device_config_t dev_cfg = {
        .callback = hid_interface_callback,
        .callback_arg = iface,
    };
    if (hid_host_device_open(handle, &dev_cfg) != ESP_OK) {
        LOG_W(TAG, "hid_host_device_open failed");
        release_slot(ctx, iface);
        free_interface(iface);
        return;
    }

    size_t descriptor_length = 0;
    const uint8_t* descriptor = hid_host_get_report_descriptor(handle, &descriptor_length);
    if (descriptor == nullptr && params.proto == HID_PROTOCOL_MOUSE) {
        descriptor = BOOT_MOUSE_DESCRIPTOR;
        descriptor_length = sizeof(BOOT_MOUSE_DESCRIPTOR);
    }

    // Boot interfaces may still be in boot protocol. The report descriptor describes report protocol.
    // Without one, the boot protocol layout of the keyboard or mouse is used.
    if (params.sub_class == HID_SUBCLASS_BOOT_INTERFACE) {
        const bool has_report_descriptor = descriptor != nullptr && descriptor != BOOT_MOUSE_DESCRIPTOR;
        hid_class_request_set_protocol(handle, has_report_descriptor ? HID_REPORT_PROTOCOL_REPORT : HID_REPORT_PROTOCOL_BOOT);
    }
    hid_class_request_set_idle(handle, 0, 0);

    hid_host_dev_info_t info = {};
    hid_host_get_device_info(handle, &info);

    snprintf(iface->name, sizeof(iface->name), "usb_hid%u", (unsigned)slot_index);
    iface->usesReportIds = descriptor != nullptr && hid_descriptor_uses_report_ids(descriptor, descriptor_length);
    iface->config = {
        .info = { HID_BUS_USB, info.VID, info.PID, 0 },
        .report_descriptor = descriptor,
        .report_descriptor_length = descriptor != nullptr ? descriptor_length : 0,
        .transport = &hid_transport_api,
        .transport_context = iface,
    };
    iface->device.name = iface->name;
    iface->device.config = &iface->config;
    LOG_I(TAG, "%s connected (%04x:%04x, protocol %d)", iface->name, info.VID, info.PID, params.proto);

    esp32_usbhost_run_on_worker(ctx->host, add_on_worker, iface);
    hid_host_device_start(handle);
}

// endregion

static void hid_driver_callback(hid_host_device_handle_t handle, const hid_host_driver_event_t event, void* arg) {
    auto* ctx = static_cast<UsbHidContext*>(arg);
    hid_dev_event_t evt = { handle, event, arg };
    if (ctx->hid_event_queue) {
        xQueueSend(ctx->hid_event_queue, &evt, 0);
    }
}

// Stack may be in PSRAM: no flash access allowed from this task.
static void hid_proc_task(void* arg) {
    auto* ctx = static_cast<UsbHidContext*>(arg);
    LOG_I(TAG, "HID proc task started");

    while (ctx->hid_proc_running) {
        hid_dev_event_t dev_evt;
        if (xQueueReceive(ctx->hid_event_queue, &dev_evt, pdMS_TO_TICKS(OUTPUT_POLL_MS)) == pdTRUE) {
            if (dev_evt.event == HID_HOST_DRIVER_EVENT_CONNECTED) {
                open_interface(ctx, dev_evt.handle);
            }
        }
        // Sent without the interface lock: the transfer needs the USB event task, which takes that lock for input reports
        PendingOutput outputs[MAX_INTERFACES];
        size_t output_count = 0;
        mutex_lock(&ctx->interfaceMutex);
        for (auto* iface : ctx->interfaces) {
            if (iface != nullptr && iface->active && take_output(iface, outputs[output_count])) {
                output_count++;
            }
        }
        mutex_unlock(&ctx->interfaceMutex);
        for (size_t i = 0; i < output_count; i++) {
            auto& output = outputs[i];
            hid_class_request_set_report(output.handle, to_esp_report_type(output.type), output.reportId, output.data, output.length);
        }
    }

    LOG_I(TAG, "HID proc task stopped");
    xSemaphoreGive(ctx->hid_proc_task_done);
    vTaskDeleteWithCaps(nullptr);
}

static error_t backend_start(Device* host, void** out_context) {
    auto* ctx = new UsbHidContext();
    ctx->host = host;
    mutex_construct(&ctx->interfaceMutex);

    ctx->hid_event_queue = xQueueCreate(HID_EVENT_QUEUE_SIZE, sizeof(hid_dev_event_t));
    if (!ctx->hid_event_queue) {
        LOG_E(TAG, "failed to create HID event queue");
        mutex_destruct(&ctx->interfaceMutex);
        delete ctx;
        return ERROR_RESOURCE;
    }

    ctx->hid_proc_task_done = xSemaphoreCreateBinary();
    if (!ctx->hid_proc_task_done) {
        LOG_E(TAG, "failed to create task done semaphore");
        vQueueDelete(ctx->hid_event_queue);
        mutex_destruct(&ctx->interfaceMutex);
        delete ctx;
        return ERROR_RESOURCE;
    }

    const hid_host_driver_config_t hid_cfg = {
        .create_background_task = true,
        .task_priority          = HID_PROC_TASK_PRIORITY,
        .stack_size             = HID_PROC_TASK_STACK,
        .core_id                = tskNO_AFFINITY,
        .callback               = hid_driver_callback,
        .callback_arg           = ctx,
    };
    if (hid_host_install(&hid_cfg) != ESP_OK) {
        LOG_E(TAG, "hid_host_install failed");
        vQueueDelete(ctx->hid_event_queue);
        vSemaphoreDelete(ctx->hid_proc_task_done);
        mutex_destruct(&ctx->interfaceMutex);
        delete ctx;
        return ERROR_RESOURCE;
    }

    ctx->hid_proc_running = true;
    BaseType_t result = esp32_usbhost_task_create_psram(hid_proc_task, "hid_proc", HID_PROC_TASK_STACK,
                                                        ctx, HID_PROC_TASK_PRIORITY, &ctx->hid_proc_task);
    if (result != pdPASS) {
        LOG_E(TAG, "failed to create hid_proc task");
        ctx->hid_proc_running = false;
        hid_host_uninstall();
        vQueueDelete(ctx->hid_event_queue);
        vSemaphoreDelete(ctx->hid_proc_task_done);
        mutex_destruct(&ctx->interfaceMutex);
        delete ctx;
        return ERROR_RESOURCE;
    }

    *out_context = ctx;
    LOG_I(TAG, "started");
    return ERROR_NONE;
}

static error_t backend_stop(void* context) {
    auto* ctx = static_cast<UsbHidContext*>(context);

    if (ctx->hid_proc_task != nullptr) {
        ctx->hid_proc_running = false;
        if (xSemaphoreTake(ctx->hid_proc_task_done, pdMS_TO_TICKS(HID_STOP_TIMEOUT_MS)) != pdTRUE) {
            LOG_W(TAG, "HID proc task stop timed out, force terminating");
            vTaskDeleteWithCaps(ctx->hid_proc_task);
        }
        ctx->hid_proc_task = nullptr;
        vSemaphoreDelete(ctx->hid_proc_task_done);
        ctx->hid_proc_task_done = nullptr;
    }

    // The first hid_host_device_close() calls hid_interface_callback() with
    // HID_HOST_INTERFACE_EVENT_DISCONNECTED, which removes the device, closes the interface again and frees it
    for (size_t i = 0; i < MAX_INTERFACES; i++) {
        mutex_lock(&ctx->interfaceMutex);
        auto* iface = ctx->interfaces[i];
        mutex_unlock(&ctx->interfaceMutex);
        if (iface == nullptr) {
            continue;
        }
        hid_host_device_close(iface->handle);
    }

    hid_host_uninstall();

    if (ctx->hid_event_queue) { vQueueDelete(ctx->hid_event_queue); ctx->hid_event_queue = nullptr; }
    mutex_destruct(&ctx->interfaceMutex);

    delete ctx;
    LOG_I(TAG, "stopped");
    return ERROR_NONE;
}

const Esp32UsbHostBackend esp32_usbhost_hid_backend = {
    .start = backend_start,
    .stop  = backend_stop,
};

#endif // CONFIG_SOC_USB_OTG_SUPPORTED
