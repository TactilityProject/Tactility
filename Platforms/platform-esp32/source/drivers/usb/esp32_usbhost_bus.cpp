#include <sdkconfig.h>
#ifdef CONFIG_SOC_USB_OTG_SUPPORTED

#include <tactility/Memory.hpp>
#include <tactility/concurrent/mutex.h>
#include <tactility/device.h>
#include <tactility/driver.h>
#include <tactility/drivers/esp32_usbhost_bus.h>
#include <tactility/drivers/esp32_usbhost_task.h>
#include <tactility/drivers/esp32_usbhost_worker.h>
#include <tactility/drivers/usb_host_device.h>
#include <tactility/log.h>
#include <tactility/std/vector.hpp>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>

#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>

#include <usb/usb_helpers.h>
#include <usb/usb_host.h>
#include <usb/usb_types_ch9.h>

#define TAG "esp32_usbhost_bus"

namespace {

constexpr auto CLIENT_TASK_STACK = 4096;
constexpr auto CLIENT_TASK_PRIORITY = 5;
constexpr auto CLIENT_EVENT_COUNT = 8;
constexpr auto CLIENT_EVENT_TIMEOUT_MS = 100;
constexpr auto CLIENT_STOP_TIMEOUT_MS = 2000;
constexpr auto CANCEL_TIMEOUT_MS = 1000;
constexpr auto CANCEL_INTERVAL_MS = 100;
constexpr auto REQUEST_TIMEOUT_MS = 1000;
constexpr auto POLL_MS = 10;
// A reference to a device is held for a short time, e.g. by an app that reads it
constexpr auto REMOVE_RETRIES = 50;
constexpr auto REMOVE_RETRY_MS = 100;
constexpr auto FAILED_RETRY_MS = 2000;
constexpr auto IDLE_TIMEOUT_MS = 2000;
constexpr auto BIND_TIMEOUT_MS = 2000;
// The wait before a failed listener receives again doubles after every failure in a row
constexpr auto RECOVERY_DELAY_MS = 10;
constexpr uint8_t RECOVERY_ATTEMPTS = 6;
constexpr auto RESTART_INTERVAL_MS = 60000;
constexpr uint8_t INTERFACE_COUNT_MAX = 32;
constexpr uint8_t REQUEST_CLEAR_FEATURE = 0x01;
constexpr uint8_t REQUEST_SET_INTERFACE = 0x0B;
constexpr uint8_t RECIPIENT_INTERFACE = 0x01;
constexpr uint8_t RECIPIENT_ENDPOINT = 0x02;
constexpr uint16_t FEATURE_ENDPOINT_HALT = 0;
constexpr uint8_t SUBCLASS_MIDI_STREAMING = 0x03;

struct BusDevice;

/** Receives from an IN endpoint until it is disabled */
struct Listener {
    BusDevice* device = nullptr;
    usb_transfer_t* transfer = nullptr;
    uint8_t endpoint = 0;
    std::atomic<bool> enabled { false };
    // Also set while the listener waits for its recovery, or is recovered
    std::atomic<bool> inflight { false };
    // Failed transfers since the last one that succeeded
    std::atomic<uint8_t> failures { 0 };
    // Its transfer failed, and the worker task recovers it. Guarded by Esp32UsbHostBus::mutex.
    bool failed = false;
    Listener* next = nullptr;
};

/** A transfer that a task waits for */
struct SyncTransfer {
    BusDevice* device = nullptr;
    SemaphoreHandle_t done = nullptr;
    // Guarded by Esp32UsbHostBus::mutex. An abandoned transfer is freed by its callback.
    bool completed = false;
    bool abandoned = false;
};

enum class DeviceState {
    // Waits for the worker task to add the kernel device
    Pending,
    // The kernel device exists
    Bound,
    // The kernel device doesn't exist
    Unbound,
    // The kernel device failed to start and couldn't be removed
    Unstarted,
};

struct BusDevice {
    Esp32UsbHostBus* bus = nullptr;
    usb_device_handle_t handle = nullptr;
    uint8_t address = 0;
    uint8_t max_packet_size_0 = 0;
    // From device_create() while it's bound. The bus holds a reference until it removed it.
    Device* kernel = nullptr;
    // The bus while the device is listed, and each kernel device until it's released. The last one frees it.
    std::atomic<int> owners { 1 };
    UsbHostDeviceConfig config {};
    // A copy, as holders of a kernel device can read it after the handle was closed
    tt::std::vector<uint8_t> configuration_descriptor;
    char name[12] {};
    // Transfers that were submitted and whose callback didn't run yet
    std::atomic<int> inflight { 0 };
    std::atomic<bool> gone { false };
    // Set before the handle is closed, so the transport functions refuse to use it
    std::atomic<bool> closing { false };
    // The alternate setting that the device uses per interface
    std::atomic<uint8_t> alternate_settings[INTERFACE_COUNT_MAX] {};
    // When its drivers were bound again as a listener didn't recover. Only used by the worker task.
    bool restarted = false;
    TickType_t restart_ticks = 0;
    // Guarded by Esp32UsbHostBus::delivery_mutex
    bool deliver = false;
    // The fields below are guarded by Esp32UsbHostBus::mutex
    DeviceState state = DeviceState::Pending;
    // Couldn't be removed or bound again, tried again later
    bool failed = false;
    // Failed before, so the next tries don't wait
    bool failed_before = false;
    bool rescan = false;
    // Its drivers are bound again from scratch
    bool rebind = false;
    // Has a listener that failed
    bool recover = false;
    // Bit per interface that a driver of the bus uses
    uint32_t owned_interfaces = 0;
    uint32_t claimed_interfaces = 0;
    Listener* listeners = nullptr;
    BusDevice* next = nullptr;
};

} // namespace

struct Esp32UsbHostBus {
    Device* host = nullptr;
    usb_host_client_handle_t client = nullptr;
    TaskHandle_t task = nullptr;
    SemaphoreHandle_t task_done = nullptr;
    std::atomic<bool> running { false };
    std::atomic<bool> stopping { false };
    // Devices have work for the worker task
    std::atomic<bool> work_pending { false };
    std::atomic<bool> job_posted { false };
    // Only used by the client task
    uint32_t driver_add_count = 0;
    TickType_t failed_retry_ticks = 0;
    // Classes whose interfaces drivers can't claim
    std::atomic<bool> hid_disabled { false };
    std::atomic<bool> midi_disabled { false };
    Mutex mutex {};
    // Held while data is passed to a driver, so removing a device can wait for that
    Mutex delivery_mutex {};
    BusDevice* devices = nullptr;
};

namespace {

// region Helpers

bool is_client_task(const Esp32UsbHostBus* bus) {
    return xTaskGetCurrentTaskHandle() == bus->task;
}

error_t to_error(esp_err_t result) {
    switch (result) {
        case ESP_OK: return ERROR_NONE;
        case ESP_ERR_NO_MEM: return ERROR_OUT_OF_MEMORY;
        case ESP_ERR_INVALID_ARG: return ERROR_INVALID_ARGUMENT;
        case ESP_ERR_NOT_FOUND: return ERROR_NOT_FOUND;
        case ESP_ERR_INVALID_STATE: return ERROR_INVALID_STATE;
        default: return ERROR_RESOURCE;
    }
}

error_t to_error(usb_transfer_status_t status) {
    switch (status) {
        case USB_TRANSFER_STATUS_COMPLETED: return ERROR_NONE;
        case USB_TRANSFER_STATUS_CANCELED:
        case USB_TRANSFER_STATUS_TIMED_OUT: return ERROR_TIMEOUT;
        case USB_TRANSFER_STATUS_NO_DEVICE: return ERROR_INVALID_STATE;
        default: return ERROR_RESOURCE;
    }
}

UsbSpeed to_speed(usb_speed_t speed) {
    switch (speed) {
        case USB_SPEED_LOW: return USB_HOST_SPEED_LOW;
        case USB_SPEED_HIGH: return USB_HOST_SPEED_HIGH;
        default: return USB_HOST_SPEED_FULL;
    }
}

bool is_interface_bit_set(uint32_t bits, uint8_t interface_number) {
    return interface_number < INTERFACE_COUNT_MAX && (bits & (1U << interface_number)) != 0;
}

/**
 * Finds an endpoint in the alternate settings that the device uses.
 * @param[out] out_interface_number the interface with the endpoint
 * @return its maximum packet size, 0 when the device has no such endpoint
 */
uint16_t find_endpoint(const BusDevice& device, uint8_t endpoint, uint8_t* out_interface_number) {
    const UsbHostDeviceConfig& config = device.config;
    uint8_t interface_number = 0;
    bool is_selected = false;
    const uint8_t* descriptor = nullptr;
    while ((descriptor = usb_descriptor_next(config.configuration_descriptor, config.configuration_descriptor_length, descriptor)) != nullptr) {
        if (descriptor[1] == USB_DESCRIPTOR_TYPE_INTERFACE && descriptor[0] >= USB_INTF_DESC_SIZE) {
            interface_number = descriptor[2];
            const uint8_t selected = interface_number < INTERFACE_COUNT_MAX ? device.alternate_settings[interface_number].load() : 0;
            is_selected = descriptor[3] == selected;
        } else if (is_selected && descriptor[1] == USB_DESCRIPTOR_TYPE_ENDPOINT && descriptor[0] >= USB_EP_DESC_SIZE && descriptor[2] == endpoint) {
            *out_interface_number = interface_number;
            return static_cast<uint16_t>((descriptor[4] | (descriptor[5] << 8)) & USB_W_MAX_PACKET_SIZE_MPS_MASK);
        }
    }
    return 0;
}

/** @return true when the interface has a class that was disabled */
bool is_interface_disabled(const Esp32UsbHostBus* bus, const UsbHostDeviceConfig& config, uint8_t interface_number) {
    const uint8_t* descriptor = nullptr;
    while ((descriptor = usb_descriptor_next(config.configuration_descriptor, config.configuration_descriptor_length, descriptor)) != nullptr) {
        if (descriptor[1] == USB_DESCRIPTOR_TYPE_INTERFACE && descriptor[0] >= USB_INTF_DESC_SIZE && descriptor[2] == interface_number) {
            const bool is_hid = descriptor[5] == USB_CLASS_CODE_HID;
            const bool is_midi = descriptor[5] == USB_CLASS_CODE_AUDIO && descriptor[6] == SUBCLASS_MIDI_STREAMING;
            return (is_hid && bus->hid_disabled) || (is_midi && bus->midi_disabled);
        }
    }
    return false;
}

void set_deliver(BusDevice* device, bool deliver) {
    mutex_lock(&device->bus->delivery_mutex);
    device->deliver = deliver;
    mutex_unlock(&device->bus->delivery_mutex);
}

/** Cancels the transfers of an endpoint. Their callbacks run on the client task afterwards. */
void cancel_endpoint(BusDevice* device, uint8_t endpoint) {
    if (device->gone) {
        return;
    }
    usb_host_endpoint_halt(device->handle, endpoint);
    usb_host_endpoint_flush(device->handle, endpoint);
    usb_host_endpoint_clear(device->handle, endpoint);
}

// endregion

// region Transfers that a task waits for

void sync_transfer_callback(usb_transfer_t* transfer) {
    auto* sync = static_cast<SyncTransfer*>(transfer->context);
    BusDevice* device = sync->device;
    mutex_lock(&device->bus->mutex);
    const bool abandoned = sync->abandoned;
    sync->completed = true;
    if (!abandoned) {
        // Given under the mutex, so a task that sees it completed can free it.
        // The waiting task owns the transfer from here on.
        xSemaphoreGive(sync->done);
    }
    mutex_unlock(&device->bus->mutex);
    if (abandoned) {
        usb_host_transfer_free(transfer);
        vSemaphoreDelete(sync->done);
        tt::deleteObject(sync);
    }
    device->inflight--;
}

/**
 * Submits a transfer and waits for it.
 * @param[in,out] transfer set to nullptr when it timed out and couldn't be cancelled: its callback frees it then
 */
error_t run_transfer(BusDevice* device, usb_transfer_t*& transfer, bool is_control, TickType_t timeout) {
    Esp32UsbHostBus* bus = device->bus;
    // The callback of the transfer runs on the client task, so that task can't wait for it
    if (is_client_task(bus)) {
        return ERROR_INVALID_STATE;
    }
    if (device->gone) {
        return ERROR_INVALID_STATE;
    }
    auto* sync = tt::newObject<SyncTransfer>();
    if (sync == nullptr) {
        return ERROR_OUT_OF_MEMORY;
    }
    sync->device = device;
    sync->done = xSemaphoreCreateBinary();
    if (sync->done == nullptr) {
        tt::deleteObject(sync);
        return ERROR_OUT_OF_MEMORY;
    }
    transfer->device_handle = device->handle;
    transfer->callback = sync_transfer_callback;
    transfer->context = sync;

    device->inflight++;
    const esp_err_t result = is_control ? usb_host_transfer_submit_control(bus->client, transfer) : usb_host_transfer_submit(transfer);
    if (result != ESP_OK) {
        device->inflight--;
        vSemaphoreDelete(sync->done);
        tt::deleteObject(sync);
        return to_error(result);
    }

    if (xSemaphoreTake(sync->done, timeout) != pdTRUE) {
        // A control transfer can't be cancelled
        if (!is_control) {
            cancel_endpoint(device, transfer->bEndpointAddress);
            xSemaphoreTake(sync->done, pdMS_TO_TICKS(CANCEL_TIMEOUT_MS));
        }
        mutex_lock(&bus->mutex);
        const bool completed = sync->completed;
        sync->abandoned = !completed;
        mutex_unlock(&bus->mutex);
        if (!completed) {
            transfer = nullptr;
            return ERROR_TIMEOUT;
        }
    }

    const usb_transfer_status_t status = transfer->status;
    vSemaphoreDelete(sync->done);
    tt::deleteObject(sync);
    return to_error(status);
}

void queued_transfer_callback(usb_transfer_t* transfer) {
    auto* device = static_cast<BusDevice*>(transfer->context);
    if (transfer->status != USB_TRANSFER_STATUS_COMPLETED) {
        LOG_W(TAG, "%s: queued transfer to 0x%02x failed (%d)", device->name, transfer->bEndpointAddress, transfer->status);
    }
    usb_host_transfer_free(transfer);
    device->inflight--;
}

/** Submits a transfer that nobody waits for. Frees it when that fails. */
error_t submit_queued_transfer(BusDevice* device, usb_transfer_t* transfer, bool is_control) {
    transfer->device_handle = device->handle;
    transfer->callback = queued_transfer_callback;
    transfer->context = device;
    device->inflight++;
    const esp_err_t result = is_control ? usb_host_transfer_submit_control(device->bus->client, transfer) : usb_host_transfer_submit(transfer);
    if (result != ESP_OK) {
        device->inflight--;
        usb_host_transfer_free(transfer);
    }
    return to_error(result);
}

// endregion

// region Listeners

void listener_callback(usb_transfer_t* transfer) {
    auto* listener = static_cast<Listener*>(transfer->context);
    BusDevice* device = listener->device;
    Esp32UsbHostBus* bus = device->bus;
    const bool completed = transfer->status == USB_TRANSFER_STATUS_COMPLETED;

    if (completed) {
        listener->failures = 0;
    }
    if (completed && listener->enabled && transfer->actual_num_bytes > 0) {
        mutex_lock(&bus->delivery_mutex);
        if (device->deliver) {
            usb_host_device_receive(device->kernel, listener->endpoint, transfer->data_buffer, static_cast<size_t>(transfer->actual_num_bytes));
        }
        mutex_unlock(&bus->delivery_mutex);
    }

    if (completed && listener->enabled && !device->gone) {
        if (usb_host_transfer_submit(transfer) == ESP_OK) {
            return;
        }
    }
    if (listener->enabled && !device->gone && transfer->status != USB_TRANSFER_STATUS_NO_DEVICE) {
        if (listener->failures == 0) {
            LOG_W(TAG, "%s: listening to 0x%02x failed (%d)", device->name, listener->endpoint, transfer->status);
        }
        mutex_lock(&bus->delivery_mutex);
        if (device->deliver) {
            usb_host_device_data_lost(device->kernel, listener->endpoint);
        }
        mutex_unlock(&bus->delivery_mutex);
        mutex_lock(&bus->mutex);
        listener->failed = true;
        device->recover = true;
        mutex_unlock(&bus->mutex);
        bus->work_pending = true;
        return;
    }
    listener->enabled = false;
    listener->inflight = false;
    device->inflight--;
}

/**
 * Stops and frees a listener that was taken out of the list of its device.
 * @return false when its transfer didn't stop: the listener is in the list again
 */
bool destroy_listener(Listener* listener) {
    BusDevice* device = listener->device;
    listener->enabled = false;
    // Its callback can submit the transfer once more after a cancel, so cancel until it stopped
    for (int waited = 0; listener->inflight && waited < CANCEL_TIMEOUT_MS; waited += POLL_MS) {
        // The recovery didn't start, and has no transfer to wait for
        mutex_lock(&device->bus->mutex);
        const bool failed = listener->failed;
        listener->failed = false;
        mutex_unlock(&device->bus->mutex);
        if (failed) {
            listener->inflight = false;
            device->inflight--;
            break;
        }
        if (waited % CANCEL_INTERVAL_MS == 0) {
            cancel_endpoint(device, listener->endpoint);
        }
        vTaskDelay(pdMS_TO_TICKS(POLL_MS));
    }
    if (listener->inflight) {
        // Its callback still uses the listener
        LOG_E(TAG, "%s: transfer of 0x%02x didn't stop", device->name, listener->endpoint);
        mutex_lock(&device->bus->mutex);
        listener->next = device->listeners;
        device->listeners = listener;
        mutex_unlock(&device->bus->mutex);
        return false;
    }
    usb_host_transfer_free(listener->transfer);
    tt::deleteObject(listener);
    return true;
}

/** Takes the listeners out of the list that match, or all of them when interface_number is negative */
Listener* take_listeners(BusDevice* device, int interface_number) {
    Listener* taken = nullptr;
    mutex_lock(&device->bus->mutex);
    Listener** link = &device->listeners;
    while (*link != nullptr) {
        Listener* listener = *link;
        uint8_t endpoint_interface = 0;
        const bool match = interface_number < 0
            || (find_endpoint(*device, listener->endpoint, &endpoint_interface) != 0 && endpoint_interface == interface_number);
        if (match) {
            *link = listener->next;
            listener->next = taken;
            taken = listener;
        } else {
            link = &listener->next;
        }
    }
    mutex_unlock(&device->bus->mutex);
    return taken;
}

void destroy_listeners(Listener* listeners) {
    while (listeners != nullptr) {
        Listener* next = listeners->next;
        destroy_listener(listeners);
        listeners = next;
    }
}

// endregion

// region Transport operations

error_t control_transfer(void* context, const UsbSetupPacket* setup, uint8_t* data, size_t* out_length, TickType_t timeout) {
    auto* device = static_cast<BusDevice*>(context);
    const bool is_in = (setup->request_type & USB_DIRECTION_IN) != 0;
    // The stack wants room for whole packets when it receives
    const size_t data_size = is_in ? static_cast<size_t>(usb_round_up_to_mps(setup->length, device->max_packet_size_0)) : setup->length;

    usb_transfer_t* transfer = nullptr;
    if (usb_host_transfer_alloc(sizeof(usb_setup_packet_t) + data_size, 0, &transfer) != ESP_OK) {
        return ERROR_OUT_OF_MEMORY;
    }
    auto* packet = reinterpret_cast<usb_setup_packet_t*>(transfer->data_buffer);
    packet->bmRequestType = setup->request_type;
    packet->bRequest = setup->request;
    packet->wValue = setup->value;
    packet->wIndex = setup->index;
    packet->wLength = setup->length;
    if (!is_in && setup->length > 0) {
        memcpy(transfer->data_buffer + sizeof(usb_setup_packet_t), data, setup->length);
    }
    transfer->bEndpointAddress = 0;
    transfer->num_bytes = static_cast<int>(sizeof(usb_setup_packet_t) + data_size);

    if (!is_in && timeout == 0) {
        if (device->gone) {
            usb_host_transfer_free(transfer);
            return ERROR_INVALID_STATE;
        }
        const error_t error = submit_queued_transfer(device, transfer, true);
        if (error == ERROR_NONE && out_length != nullptr) {
            *out_length = setup->length;
        }
        return error;
    }

    const error_t error = run_transfer(device, transfer, true, timeout);
    if (transfer == nullptr) {
        return error;
    }
    size_t length = 0;
    if (error == ERROR_NONE && transfer->actual_num_bytes > static_cast<int>(sizeof(usb_setup_packet_t))) {
        length = std::min<size_t>(transfer->actual_num_bytes - sizeof(usb_setup_packet_t), setup->length);
        if (is_in) {
            memcpy(data, transfer->data_buffer + sizeof(usb_setup_packet_t), length);
        }
    }
    if (out_length != nullptr) {
        *out_length = length;
    }
    usb_host_transfer_free(transfer);
    return error;
}

error_t request_without_data(BusDevice* device, uint8_t request_type, uint8_t request, uint16_t value, uint16_t index) {
    const UsbSetupPacket setup = { .request_type = request_type, .request = request, .value = value, .index = index, .length = 0 };
    return control_transfer(device, &setup, nullptr, nullptr, pdMS_TO_TICKS(REQUEST_TIMEOUT_MS));
}

error_t release_interface(void* context, uint8_t interface_number) {
    auto* device = static_cast<BusDevice*>(context);
    Esp32UsbHostBus* bus = device->bus;
    if (is_client_task(bus)) {
        return ERROR_INVALID_STATE;
    }
    // The stack only releases an interface without transfers
    destroy_listeners(take_listeners(device, interface_number));
    const esp_err_t result = usb_host_interface_release(bus->client, device->handle, interface_number);
    if (result != ESP_OK) {
        return to_error(result);
    }
    mutex_lock(&bus->mutex);
    device->claimed_interfaces &= ~(1U << interface_number);
    mutex_unlock(&bus->mutex);
    return ERROR_NONE;
}

error_t claim_interface(void* context, uint8_t interface_number, uint8_t alt_setting) {
    auto* device = static_cast<BusDevice*>(context);
    Esp32UsbHostBus* bus = device->bus;
    if (interface_number >= INTERFACE_COUNT_MAX) {
        return ERROR_NOT_SUPPORTED;
    }
    if (is_client_task(bus) || device->gone) {
        return ERROR_INVALID_STATE;
    }
    if (is_interface_disabled(bus, device->config, interface_number)) {
        return ERROR_NOT_SUPPORTED;
    }
    const esp_err_t result = usb_host_interface_claim(bus->client, device->handle, interface_number, alt_setting);
    if (result != ESP_OK) {
        // The stack reports an interface that another client has as an invalid state
        return result == ESP_ERR_INVALID_STATE ? ERROR_RESOURCE_BUSY : to_error(result);
    }
    mutex_lock(&bus->mutex);
    device->claimed_interfaces |= 1U << interface_number;
    mutex_unlock(&bus->mutex);
    // Disabling a class looks for claimed interfaces, so one that was disabled meanwhile is seen here or there
    if (is_interface_disabled(bus, device->config, interface_number)) {
        release_interface(device, interface_number);
        return ERROR_NOT_SUPPORTED;
    }

    // The stack opens the endpoints of the setting, but doesn't tell the device
    if (alt_setting != 0 || device->alternate_settings[interface_number] != 0) {
        const error_t error = request_without_data(device, RECIPIENT_INTERFACE, REQUEST_SET_INTERFACE, alt_setting, interface_number);
        if (error != ERROR_NONE) {
            LOG_E(TAG, "%s: failed to select setting %u of interface %u", device->name, alt_setting, interface_number);
            release_interface(device, interface_number);
            return error;
        }
        device->alternate_settings[interface_number] = alt_setting;
    }
    return ERROR_NONE;
}

error_t transfer(void* context, uint8_t endpoint, uint8_t* data, size_t length, size_t* out_length, TickType_t timeout) {
    auto* device = static_cast<BusDevice*>(context);
    const bool is_in = (endpoint & USB_DIRECTION_IN) != 0;
    uint8_t interface_number = 0;
    const uint16_t max_packet_size = find_endpoint(*device, endpoint, &interface_number);
    if (max_packet_size == 0) {
        return ERROR_NOT_FOUND;
    }
    if (device->gone) {
        return ERROR_INVALID_STATE;
    }
    // The stack wants room for whole packets when it receives
    const size_t size = is_in ? static_cast<size_t>(usb_round_up_to_mps(static_cast<int>(std::max<size_t>(length, 1)), max_packet_size)) : length;

    usb_transfer_t* transfer = nullptr;
    if (usb_host_transfer_alloc(std::max<size_t>(size, 1), 0, &transfer) != ESP_OK) {
        return ERROR_OUT_OF_MEMORY;
    }
    transfer->bEndpointAddress = endpoint;
    transfer->num_bytes = static_cast<int>(size);
    if (!is_in) {
        memcpy(transfer->data_buffer, data, length);
    }

    if (!is_in && timeout == 0) {
        const error_t error = submit_queued_transfer(device, transfer, false);
        if (error == ERROR_NONE && out_length != nullptr) {
            *out_length = length;
        }
        return error;
    }

    const error_t error = run_transfer(device, transfer, false, timeout);
    if (transfer == nullptr) {
        return error;
    }
    size_t transferred = 0;
    if (transfer->actual_num_bytes > 0) {
        transferred = std::min<size_t>(transfer->actual_num_bytes, length);
        if (is_in) {
            memcpy(data, transfer->data_buffer, transferred);
        }
    }
    if (out_length != nullptr) {
        *out_length = transferred;
    }
    usb_host_transfer_free(transfer);
    return error;
}

error_t endpoint_listen(void* context, uint8_t endpoint, bool enabled) {
    auto* device = static_cast<BusDevice*>(context);
    Esp32UsbHostBus* bus = device->bus;
    if ((endpoint & USB_DIRECTION_IN) == 0) {
        return ERROR_INVALID_ARGUMENT;
    }
    if (is_client_task(bus)) {
        return ERROR_INVALID_STATE;
    }

    mutex_lock(&bus->mutex);
    Listener* listener = device->listeners;
    Listener** link = &device->listeners;
    while (listener != nullptr && listener->endpoint != endpoint) {
        link = &listener->next;
        listener = listener->next;
    }
    if (!enabled && listener != nullptr) {
        *link = listener->next;
    }
    mutex_unlock(&bus->mutex);

    if (!enabled) {
        return listener == nullptr || destroy_listener(listener) ? ERROR_NONE : ERROR_TIMEOUT;
    }
    if (device->gone) {
        return ERROR_INVALID_STATE;
    }
    if (listener != nullptr && listener->inflight) {
        return listener->enabled ? ERROR_NONE : ERROR_RESOURCE_BUSY;
    }

    if (listener == nullptr) {
        uint8_t interface_number = 0;
        const uint16_t max_packet_size = find_endpoint(*device, endpoint, &interface_number);
        if (max_packet_size == 0) {
            return ERROR_NOT_FOUND;
        }
        listener = tt::newObject<Listener>();
        if (listener == nullptr) {
            return ERROR_OUT_OF_MEMORY;
        }
        if (usb_host_transfer_alloc(max_packet_size, 0, &listener->transfer) != ESP_OK) {
            tt::deleteObject(listener);
            return ERROR_OUT_OF_MEMORY;
        }
        listener->device = device;
        listener->endpoint = endpoint;
        listener->transfer->device_handle = device->handle;
        listener->transfer->bEndpointAddress = endpoint;
        listener->transfer->num_bytes = max_packet_size;
        listener->transfer->callback = listener_callback;
        listener->transfer->context = listener;
        mutex_lock(&bus->mutex);
        listener->next = device->listeners;
        device->listeners = listener;
        mutex_unlock(&bus->mutex);
    }

    listener->failures = 0;
    listener->enabled = true;
    listener->inflight = true;
    device->inflight++;
    const esp_err_t result = usb_host_transfer_submit(listener->transfer);
    if (result != ESP_OK) {
        listener->enabled = false;
        listener->inflight = false;
        device->inflight--;
        return to_error(result);
    }
    return ERROR_NONE;
}

error_t clear_halt(void* context, uint8_t endpoint) {
    auto* device = static_cast<BusDevice*>(context);
    if (device->gone) {
        return ERROR_INVALID_STATE;
    }
    // The stack only clears a halted pipe without transfers
    esp_err_t result = usb_host_endpoint_halt(device->handle, endpoint);
    if (result == ESP_OK) {
        result = usb_host_endpoint_flush(device->handle, endpoint);
    }
    const error_t error = request_without_data(device, RECIPIENT_ENDPOINT, REQUEST_CLEAR_FEATURE, FEATURE_ENDPOINT_HALT, endpoint);
    // The pipe is used again, also when the device refused
    const esp_err_t clear_result = usb_host_endpoint_clear(device->handle, endpoint);
    if (result != ESP_OK) {
        return to_error(result);
    }
    return error != ERROR_NONE ? error : to_error(clear_result);
}

// The functions of the transport are counted in inflight, so remove_device() closes the handle after they returned
struct OpenUse {
    BusDevice* device;
    bool open;
    explicit OpenUse(BusDevice* device) : device(device) {
        device->inflight++;
        open = !device->closing;
    }
    ~OpenUse() { device->inflight--; }
};

error_t open_control_transfer(void* context, const UsbSetupPacket* setup, uint8_t* data, size_t* out_length, TickType_t timeout) {
    const OpenUse use(static_cast<BusDevice*>(context));
    return use.open ? control_transfer(context, setup, data, out_length, timeout) : ERROR_INVALID_STATE;
}

error_t open_claim_interface(void* context, uint8_t interface_number, uint8_t alt_setting) {
    const OpenUse use(static_cast<BusDevice*>(context));
    return use.open ? claim_interface(context, interface_number, alt_setting) : ERROR_INVALID_STATE;
}

error_t open_release_interface(void* context, uint8_t interface_number) {
    const OpenUse use(static_cast<BusDevice*>(context));
    return use.open ? release_interface(context, interface_number) : ERROR_INVALID_STATE;
}

error_t open_transfer(void* context, uint8_t endpoint, uint8_t* data, size_t length, size_t* out_length, TickType_t timeout) {
    const OpenUse use(static_cast<BusDevice*>(context));
    return use.open ? transfer(context, endpoint, data, length, out_length, timeout) : ERROR_INVALID_STATE;
}

error_t open_endpoint_listen(void* context, uint8_t endpoint, bool enabled) {
    const OpenUse use(static_cast<BusDevice*>(context));
    return use.open ? endpoint_listen(context, endpoint, enabled) : ERROR_INVALID_STATE;
}

error_t open_clear_halt(void* context, uint8_t endpoint) {
    const OpenUse use(static_cast<BusDevice*>(context));
    return use.open ? clear_halt(context, endpoint) : ERROR_INVALID_STATE;
}

const UsbHostTransportApi TRANSPORT_API = {
    .control_transfer = open_control_transfer,
    .claim_interface = open_claim_interface,
    .release_interface = open_release_interface,
    .transfer = open_transfer,
    .endpoint_listen = open_endpoint_listen,
    .clear_halt = open_clear_halt,
};

void put_bus_device(BusDevice* device) {
    if (device->owners.fetch_sub(1) == 1) {
        tt::deleteObject(device);
    }
}

void release_kernel_device(void* context) {
    put_bus_device(static_cast<BusDevice*>(context));
}

// endregion

// region Worker task

/** Stops what the drivers left behind. The kernel device doesn't exist anymore. */
void release_endpoints(BusDevice* device) {
    Esp32UsbHostBus* bus = device->bus;
    destroy_listeners(take_listeners(device, -1));
    mutex_lock(&bus->mutex);
    const uint32_t claimed = device->claimed_interfaces;
    device->claimed_interfaces = 0;
    mutex_unlock(&bus->mutex);
    for (uint8_t i = 0; i < INTERFACE_COUNT_MAX; i++) {
        if ((claimed & (1U << i)) != 0 && usb_host_interface_release(bus->client, device->handle, i) != ESP_OK) {
            LOG_W(TAG, "%s: failed to release interface %u", device->name, i);
        }
    }
}

void update_owned_interfaces(BusDevice* device, DeviceState state) {
    uint32_t owned = 0;
    if (state == DeviceState::Bound) {
        for (uint8_t i = 0; i < INTERFACE_COUNT_MAX; i++) {
            if (usb_host_device_is_interface_bound(device->kernel, i)) {
                owned |= 1U << i;
            }
        }
    }
    mutex_lock(&device->bus->mutex);
    device->state = state;
    device->owned_interfaces = owned;
    mutex_unlock(&device->bus->mutex);
}

void bind_device(BusDevice* device) {
    if (device_create(device->bus->host, device->name, &device->config, sizeof(device->config), &device->kernel) != ERROR_NONE) {
        LOG_E(TAG, "Out of memory for %s", device->name);
        update_owned_interfaces(device, DeviceState::Unbound);
        return;
    }
    device->owners++;
    device_set_release(device->kernel, release_kernel_device, device);
    set_deliver(device, true);
    DeviceState state = DeviceState::Bound;
    if (usb_host_device_add_start(device->kernel) != ERROR_NONE) {
        set_deliver(device, false);
        release_endpoints(device);
        if (device_destroy(device->kernel) == ERROR_NONE) {
            device->kernel = nullptr;
            state = DeviceState::Unbound;
        } else {
            state = DeviceState::Unstarted;
        }
    }
    update_owned_interfaces(device, state);
}

/** @return false when a driver of the kernel device can't stop yet */
bool unbind_device(BusDevice* device) {
    set_deliver(device, false);
    // A device that failed before is tried once, so the other devices don't wait for it
    const int retries = device->failed_before ? 0 : REMOVE_RETRIES;
    error_t error = device_destroy(device->kernel);
    for (int i = 0; error != ERROR_NONE && i < retries; i++) {
        vTaskDelay(pdMS_TO_TICKS(REMOVE_RETRY_MS));
        error = device_destroy(device->kernel);
    }
    if (error != ERROR_NONE) {
        if (!device->failed_before) {
            LOG_E(TAG, "Failed to remove %s: %s", device->name, error_to_string(error));
        }
        return false;
    }
    device->kernel = nullptr;
    release_endpoints(device);
    update_owned_interfaces(device, DeviceState::Unbound);
    mutex_lock(&device->bus->mutex);
    device->failed_before = false;
    mutex_unlock(&device->bus->mutex);
    return true;
}

/** The client task makes the worker task try again later */
void set_failed(BusDevice* device, bool rebind) {
    mutex_lock(&device->bus->mutex);
    device->failed = true;
    device->failed_before = true;
    device->rebind = device->rebind || rebind;
    mutex_unlock(&device->bus->mutex);
}

void remove_device(BusDevice* device) {
    Esp32UsbHostBus* bus = device->bus;
    const bool has_kernel_device = device->state == DeviceState::Bound || device->state == DeviceState::Unstarted;
    if (has_kernel_device && !unbind_device(device)) {
        set_failed(device, false);
        return;
    }
    device->closing = true;
    // The stack doesn't close a device with control transfers, and their callbacks use the device
    const int idle_timeout = device->failed_before ? 0 : IDLE_TIMEOUT_MS;
    for (int waited = 0; device->inflight > 0 && waited < idle_timeout; waited += POLL_MS) {
        vTaskDelay(pdMS_TO_TICKS(POLL_MS));
    }
    if (device->inflight > 0) {
        if (!device->failed_before) {
            LOG_E(TAG, "%s still has transfers, keeping it open", device->name);
        }
        set_failed(device, false);
        return;
    }
    // Listeners whose transfer didn't stop in time
    destroy_listeners(take_listeners(device, -1));
    const esp_err_t result = usb_host_device_close(bus->client, device->handle);
    if (result != ESP_OK) {
        if (!device->failed_before) {
            LOG_E(TAG, "Failed to close %s: %s", device->name, esp_err_to_name(result));
        }
        set_failed(device, false);
        return;
    }
    mutex_lock(&bus->mutex);
    BusDevice** link = &bus->devices;
    while (*link != device) {
        link = &(*link)->next;
    }
    *link = device->next;
    mutex_unlock(&bus->mutex);
    LOG_I(TAG, "%s removed", device->name);
    put_bus_device(device);
}

void rebind_device(BusDevice* device) {
    if (unbind_device(device)) {
        bind_device(device);
    } else {
        set_failed(device, true);
    }
}

/**
 * Makes a listener receive again after its transfer failed.
 * @return false when it failed too often
 */
bool recover_listener(Listener* listener) {
    BusDevice* device = listener->device;
    bool recoverable = true;
    while (listener->enabled && !device->gone) {
        const uint8_t failures = listener->failures++;
        if (failures >= RECOVERY_ATTEMPTS) {
            recoverable = false;
            listener->enabled = false;
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(RECOVERY_DELAY_MS << failures));
        clear_halt(device, listener->endpoint);
        // The callback of the transfer takes over
        if (listener->enabled && !device->gone && usb_host_transfer_submit(listener->transfer) == ESP_OK) {
            return true;
        }
    }
    // The listener can be freed once it isn't in flight
    listener->inflight = false;
    device->inflight--;
    return recoverable;
}

/**
 * Recovers the listeners that failed. When that doesn't help, the drivers of the device are restarted, which also
 * releases what was pressed. An endpoint that fails again soon after that stays silent, so the other ones keep working.
 */
void recover_device(BusDevice* device) {
    Esp32UsbHostBus* bus = device->bus;
    bool recovered = true;
    while (true) {
        mutex_lock(&bus->mutex);
        Listener* listener = device->listeners;
        while (listener != nullptr && !listener->failed) {
            listener = listener->next;
        }
        if (listener != nullptr) {
            listener->failed = false;
        }
        mutex_unlock(&bus->mutex);
        if (listener == nullptr) {
            break;
        }
        recovered = recover_listener(listener) && recovered;
    }
    if (recovered || device->gone) {
        return;
    }
    const TickType_t now = xTaskGetTickCount();
    if (device->restarted && now - device->restart_ticks < pdMS_TO_TICKS(RESTART_INTERVAL_MS)) {
        LOG_E(TAG, "%s keeps failing, stopped listening", device->name);
        return;
    }
    LOG_W(TAG, "%s doesn't recover, restarting its drivers", device->name);
    device->restarted = true;
    device->restart_ticks = now;
    rebind_device(device);
}

void rescan_device(BusDevice* device) {
    // True when a driver for the whole device was added
    if (usb_host_device_rescan(device->kernel)) {
        rebind_device(device);
    } else {
        update_owned_interfaces(device, DeviceState::Bound);
    }
}

enum class Work { None, Bind, Remove, Recover, Rescan, Rebind };

Work take_work(Esp32UsbHostBus* bus, BusDevice** out_device) {
    Work work = Work::None;
    mutex_lock(&bus->mutex);
    for (BusDevice* device = bus->devices; device != nullptr && work == Work::None; device = device->next) {
        if (device->failed) {
            continue;
        }
        if (device->gone || bus->stopping) {
            work = Work::Remove;
        } else if (device->state == DeviceState::Pending) {
            work = Work::Bind;
        } else if (device->recover && device->state == DeviceState::Bound) {
            work = Work::Recover;
            device->recover = false;
        } else if (device->rescan || device->rebind) {
            // A device whose driver failed to start gets another chance too
            if (device->state == DeviceState::Unbound) {
                work = Work::Bind;
            } else if (device->rebind || device->state == DeviceState::Unstarted) {
                work = Work::Rebind;
            } else {
                work = Work::Rescan;
            }
            device->rescan = false;
            device->rebind = false;
        }
        *out_device = device;
    }
    mutex_unlock(&bus->mutex);
    return work;
}

void process_on_worker(void* context) {
    auto* bus = static_cast<Esp32UsbHostBus*>(context);
    BusDevice* device = nullptr;
    Work work;
    while ((work = take_work(bus, &device)) != Work::None) {
        switch (work) {
            case Work::Bind: bind_device(device); break;
            case Work::Remove: remove_device(device); break;
            case Work::Recover: recover_device(device); break;
            case Work::Rescan: rescan_device(device); break;
            case Work::Rebind: rebind_device(device); break;
            case Work::None: break;
        }
    }
}

void posted_process_on_worker(void* context) {
    auto* bus = static_cast<Esp32UsbHostBus*>(context);
    process_on_worker(bus);
    // Work that arrived meanwhile set work_pending again, so the client task posts another job
    bus->job_posted = false;
}

// endregion

// region Client task

void add_device(Esp32UsbHostBus* bus, uint8_t address) {
    usb_device_handle_t handle = nullptr;
    if (usb_host_device_open(bus->client, address, &handle) != ESP_OK) {
        LOG_W(TAG, "Failed to open device %u", address);
        return;
    }
    usb_device_info_t info;
    const usb_device_desc_t* device_descriptor = nullptr;
    const usb_config_desc_t* config_descriptor = nullptr;
    BusDevice* device = nullptr;
    const bool has_descriptors = usb_host_device_info(handle, &info) == ESP_OK
        && usb_host_get_device_descriptor(handle, &device_descriptor) == ESP_OK
        && usb_host_get_active_config_descriptor(handle, &config_descriptor) == ESP_OK;
    // The stack handles hubs itself
    if (has_descriptors && device_descriptor->bDeviceClass != USB_CLASS_HUB) {
        device = tt::newObject<BusDevice>();
    }
    if (device == nullptr) {
        usb_host_device_close(bus->client, handle);
        return;
    }

    device->bus = bus;
    device->handle = handle;
    device->address = address;
    device->max_packet_size_0 = info.bMaxPacketSize0;
    device->config = {
        .info = {
            .vendor_id = device_descriptor->idVendor,
            .product_id = device_descriptor->idProduct,
            .version = device_descriptor->bcdDevice,
            .device_class = device_descriptor->bDeviceClass,
            .device_subclass = device_descriptor->bDeviceSubClass,
            .device_protocol = device_descriptor->bDeviceProtocol,
            .speed = to_speed(info.speed),
            .address = address,
        },
        .configuration_descriptor = nullptr,
        .configuration_descriptor_length = config_descriptor->wTotalLength,
        .transport = &TRANSPORT_API,
        .transport_context = device,
    };
    const auto* descriptor_bytes = reinterpret_cast<const uint8_t*>(config_descriptor);
    device->configuration_descriptor.assign(descriptor_bytes, descriptor_bytes + config_descriptor->wTotalLength);
    device->config.configuration_descriptor = device->configuration_descriptor.data();
    snprintf(device->name, sizeof(device->name), "usb%u", address);
    LOG_I(TAG, "%s connected (%04x:%04x)", device->name, device->config.info.vendor_id, device->config.info.product_id);

    // Checked with the mutex held, so stopping the bus sees every device that was added
    mutex_lock(&bus->mutex);
    const bool stopping = bus->stopping;
    if (!stopping) {
        device->next = bus->devices;
        bus->devices = device;
    }
    mutex_unlock(&bus->mutex);
    if (stopping) {
        usb_host_device_close(bus->client, handle);
        tt::deleteObject(device);
        return;
    }
    bus->work_pending = true;
}

void client_event_callback(const usb_host_client_event_msg_t* message, void* context) {
    auto* bus = static_cast<Esp32UsbHostBus*>(context);
    if (message->event == USB_HOST_CLIENT_EVENT_NEW_DEV) {
        if (!bus->stopping) {
            add_device(bus, message->new_dev.address);
        }
    } else if (message->event == USB_HOST_CLIENT_EVENT_DEV_GONE) {
        mutex_lock(&bus->mutex);
        for (BusDevice* device = bus->devices; device != nullptr; device = device->next) {
            if (device->handle == message->dev_gone.dev_hdl) {
                device->gone = true;
            }
        }
        mutex_unlock(&bus->mutex);
        bus->work_pending = true;
    }
}

/** Posts the job for the worker task, unless one is waiting or running */
void post_work(Esp32UsbHostBus* bus) {
    if (bus->job_posted.exchange(true)) {
        return;
    }
    bus->work_pending = false;
    if (esp32_usbhost_try_post_to_worker(bus->host, posted_process_on_worker, bus) != ERROR_NONE) {
        bus->work_pending = true;
        bus->job_posted = false;
    }
}

/** Gives the connected devices to the drivers that were added since the last call */
void rescan_for_new_drivers(Esp32UsbHostBus* bus) {
    const uint32_t count = driver_get_add_count();
    if (count == bus->driver_add_count) {
        return;
    }
    bus->driver_add_count = count;
    mutex_lock(&bus->mutex);
    for (BusDevice* device = bus->devices; device != nullptr; device = device->next) {
        device->rescan = true;
        bus->work_pending = true;
    }
    mutex_unlock(&bus->mutex);
}

/** Gives the devices that couldn't be removed or bound again another chance, e.g. after a reference was released */
void retry_failed_devices(Esp32UsbHostBus* bus) {
    const TickType_t now = xTaskGetTickCount();
    if (now - bus->failed_retry_ticks < pdMS_TO_TICKS(FAILED_RETRY_MS)) {
        return;
    }
    bus->failed_retry_ticks = now;
    mutex_lock(&bus->mutex);
    for (BusDevice* device = bus->devices; device != nullptr; device = device->next) {
        if (device->failed) {
            device->failed = false;
            bus->work_pending = true;
        }
    }
    mutex_unlock(&bus->mutex);
}

// Stack may be in PSRAM: no flash access allowed from this task.
void client_task(void* context) {
    auto* bus = static_cast<Esp32UsbHostBus*>(context);
    while (bus->running) {
        usb_host_client_handle_events(bus->client, pdMS_TO_TICKS(CLIENT_EVENT_TIMEOUT_MS));
        rescan_for_new_drivers(bus);
        retry_failed_devices(bus);
        if (bus->work_pending) {
            post_work(bus);
        }
    }
    xSemaphoreGive(bus->task_done);
    vTaskDeleteWithCaps(nullptr);
}

// endregion

/** @return true when a driver uses an interface of a class that was disabled */
bool has_disabled_claim_locked(const Esp32UsbHostBus* bus, const BusDevice& device) {
    for (uint8_t i = 0; i < INTERFACE_COUNT_MAX; i++) {
        if (is_interface_bit_set(device.claimed_interfaces, i) && is_interface_disabled(bus, device.config, i)) {
            return true;
        }
    }
    return false;
}

/** @return the connected device with the address, once the worker task has bound its drivers */
BusDevice* find_handled_device_locked(Esp32UsbHostBus* bus, uint8_t address) {
    for (BusDevice* device = bus->devices; device != nullptr; device = device->next) {
        if (device->address == address && !device->gone && device->state != DeviceState::Pending) {
            return device;
        }
    }
    return nullptr;
}

} // namespace

error_t esp32_usbhost_bus_start(Device* host, bool hid_enabled, bool midi_enabled, Esp32UsbHostBus** out_bus) {
    auto* bus = tt::newObject<Esp32UsbHostBus>();
    if (bus == nullptr) {
        return ERROR_OUT_OF_MEMORY;
    }
    bus->host = host;
    bus->driver_add_count = driver_get_add_count();
    bus->hid_disabled = !hid_enabled;
    bus->midi_disabled = !midi_enabled;
    bus->task_done = xSemaphoreCreateBinary();
    if (bus->task_done == nullptr) {
        tt::deleteObject(bus);
        return ERROR_OUT_OF_MEMORY;
    }
    mutex_construct(&bus->mutex);
    mutex_construct(&bus->delivery_mutex);

    const usb_host_client_config_t client_config = {
        .is_synchronous = false,
        .max_num_event_msg = CLIENT_EVENT_COUNT,
        .flags = { .notify_dev_removed = 0, .reserved31 = 0 },
        .async = {
            .client_event_callback = client_event_callback,
            .callback_arg = bus,
        },
    };
    bus->running = true;
    if (usb_host_client_register(&client_config, &bus->client) == ESP_OK) {
        if (esp32_usbhost_task_create_psram(client_task, "usb_bus", CLIENT_TASK_STACK, bus, CLIENT_TASK_PRIORITY, &bus->task) == pdPASS) {
            *out_bus = bus;
            return ERROR_NONE;
        }
        usb_host_client_deregister(bus->client);
    }
    LOG_E(TAG, "Failed to start");
    mutex_destruct(&bus->delivery_mutex);
    mutex_destruct(&bus->mutex);
    vSemaphoreDelete(bus->task_done);
    tt::deleteObject(bus);
    return ERROR_RESOURCE;
}

error_t esp32_usbhost_bus_stop(Esp32UsbHostBus* bus) {
    // Devices that couldn't be removed before get another chance
    mutex_lock(&bus->mutex);
    bus->stopping = true;
    for (BusDevice* device = bus->devices; device != nullptr; device = device->next) {
        device->failed = false;
        device->failed_before = false;
    }
    mutex_unlock(&bus->mutex);
    const error_t error = esp32_usbhost_run_on_worker(bus->host, process_on_worker, bus);
    if (error != ERROR_NONE) {
        return error;
    }
    mutex_lock(&bus->mutex);
    const bool has_devices = bus->devices != nullptr;
    mutex_unlock(&bus->mutex);
    if (has_devices) {
        return ERROR_RESOURCE_BUSY;
    }

    bus->running = false;
    usb_host_client_unblock(bus->client);
    if (xSemaphoreTake(bus->task_done, pdMS_TO_TICKS(CLIENT_STOP_TIMEOUT_MS)) != pdTRUE) {
        LOG_E(TAG, "Client task didn't stop");
        bus->running = true;
        return ERROR_TIMEOUT;
    }
    // A job that was posted before still uses the bus
    while (bus->job_posted) {
        vTaskDelay(pdMS_TO_TICKS(POLL_MS));
    }
    const esp_err_t result = usb_host_client_deregister(bus->client);
    if (result != ESP_OK) {
        LOG_W(TAG, "usb_host_client_deregister: %s", esp_err_to_name(result));
    }
    mutex_destruct(&bus->delivery_mutex);
    mutex_destruct(&bus->mutex);
    vSemaphoreDelete(bus->task_done);
    tt::deleteObject(bus);
    return ERROR_NONE;
}

error_t esp32_usbhost_bus_set_class_enabled(Esp32UsbHostBus* bus, UsbClass usb_class, bool enabled) {
    std::atomic<bool>& disabled = usb_class == USB_HOST_CLASS_HID ? bus->hid_disabled : bus->midi_disabled;
    disabled = !enabled;
    mutex_lock(&bus->mutex);
    for (BusDevice* device = bus->devices; device != nullptr; device = device->next) {
        if (enabled) {
            device->rescan = true;
        } else if (has_disabled_claim_locked(bus, *device)) {
            // Stops the drivers that use an interface of the class
            device->rebind = true;
        }
    }
    mutex_unlock(&bus->mutex);
    // The client task posts the work when it can't run now
    bus->work_pending = true;
    const error_t error = esp32_usbhost_run_on_worker(bus->host, process_on_worker, bus);
    if (error != ERROR_NONE || enabled) {
        return error;
    }

    bool busy = false;
    mutex_lock(&bus->mutex);
    for (BusDevice* device = bus->devices; device != nullptr; device = device->next) {
        busy = busy || has_disabled_claim_locked(bus, *device);
    }
    mutex_unlock(&bus->mutex);
    return busy ? ERROR_RESOURCE_BUSY : ERROR_NONE;
}

bool esp32_usbhost_bus_owns_interface(Esp32UsbHostBus* bus, uint8_t address, uint8_t interface_number) {
    for (int waited = 0; waited <= BIND_TIMEOUT_MS; waited += POLL_MS) {
        mutex_lock(&bus->mutex);
        const BusDevice* device = find_handled_device_locked(bus, address);
        const bool owned = device != nullptr && is_interface_bit_set(device->owned_interfaces, interface_number);
        mutex_unlock(&bus->mutex);
        if (device != nullptr) {
            return owned;
        }
        vTaskDelay(pdMS_TO_TICKS(POLL_MS));
    }
    return false;
}

bool esp32_usbhost_bus_owns_class(Esp32UsbHostBus* bus, uint8_t address, uint8_t interface_class) {
    for (int waited = 0; waited <= BIND_TIMEOUT_MS; waited += POLL_MS) {
        mutex_lock(&bus->mutex);
        const BusDevice* device = find_handled_device_locked(bus, address);
        bool owned = false;
        if (device != nullptr) {
            const uint8_t* descriptor = nullptr;
            while ((descriptor = usb_descriptor_next(device->config.configuration_descriptor, device->config.configuration_descriptor_length, descriptor)) != nullptr) {
                if (descriptor[1] == USB_DESCRIPTOR_TYPE_INTERFACE && descriptor[0] >= USB_INTF_DESC_SIZE && descriptor[5] == interface_class
                    && is_interface_bit_set(device->owned_interfaces, descriptor[2])) {
                    owned = true;
                }
            }
        }
        mutex_unlock(&bus->mutex);
        if (device != nullptr) {
            return owned;
        }
        vTaskDelay(pdMS_TO_TICKS(POLL_MS));
    }
    return false;
}

#endif // CONFIG_SOC_USB_OTG_SUPPORTED
