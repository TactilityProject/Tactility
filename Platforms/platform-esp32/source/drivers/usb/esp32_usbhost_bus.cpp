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
constexpr auto IDLE_TIMEOUT_MS = 2000;
constexpr auto BIND_TIMEOUT_MS = 2000;
constexpr uint8_t INTERFACE_COUNT_MAX = 32;
constexpr uint8_t REQUEST_CLEAR_FEATURE = 0x01;
constexpr uint8_t REQUEST_SET_INTERFACE = 0x0B;
constexpr uint8_t RECIPIENT_INTERFACE = 0x01;
constexpr uint8_t RECIPIENT_ENDPOINT = 0x02;
constexpr uint16_t FEATURE_ENDPOINT_HALT = 0;
constexpr uint8_t SUBCLASS_MIDI_STREAMING = 0x03;

struct BusDevice;

/** Receives from an IN endpoint until it is disabled or the transfer fails */
struct Listener {
    BusDevice* device = nullptr;
    usb_transfer_t* transfer = nullptr;
    uint8_t endpoint = 0;
    std::atomic<bool> enabled { false };
    std::atomic<bool> inflight { false };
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
};

struct BusDevice {
    Esp32UsbHostBus* bus = nullptr;
    usb_device_handle_t handle = nullptr;
    uint8_t address = 0;
    uint8_t max_packet_size_0 = 0;
    Device device {};
    UsbHostDeviceConfig config {};
    char name[12] {};
    // Transfers that were submitted and whose callback didn't run yet
    std::atomic<int> inflight { 0 };
    std::atomic<bool> gone { false };
    // Guarded by Esp32UsbHostBus::delivery_mutex
    bool deliver = false;
    // The fields below are guarded by Esp32UsbHostBus::mutex
    DeviceState state = DeviceState::Pending;
    // Couldn't be removed, tried again when the bus stops
    bool failed = false;
    bool rescan = false;
    // Its drivers are bound again from scratch
    bool rebind = false;
    // Bit per interface that a driver of the bus uses
    uint32_t owned_interfaces = 0;
    uint32_t claimed_interfaces = 0;
    // Bit per interface that was claimed with another alternate setting than 0
    uint32_t alternate_interfaces = 0;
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
 * Finds an endpoint in the configuration descriptor.
 * @param[out] out_interface_number the interface with the endpoint
 * @return its maximum packet size, 0 when the device has no such endpoint
 */
uint16_t find_endpoint(const UsbHostDeviceConfig& config, uint8_t endpoint, uint8_t* out_interface_number) {
    uint8_t interface_number = 0;
    const uint8_t* descriptor = nullptr;
    while ((descriptor = usb_descriptor_next(config.configuration_descriptor, config.configuration_descriptor_length, descriptor)) != nullptr) {
        if (descriptor[1] == USB_DESCRIPTOR_TYPE_INTERFACE && descriptor[0] >= USB_INTF_DESC_SIZE) {
            interface_number = descriptor[2];
        } else if (descriptor[1] == USB_DESCRIPTOR_TYPE_ENDPOINT && descriptor[0] >= USB_EP_DESC_SIZE && descriptor[2] == endpoint) {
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

    if (completed && listener->enabled && transfer->actual_num_bytes > 0) {
        mutex_lock(&bus->delivery_mutex);
        if (device->deliver) {
            usb_host_device_receive(&device->device, listener->endpoint, transfer->data_buffer, static_cast<size_t>(transfer->actual_num_bytes));
        }
        mutex_unlock(&bus->delivery_mutex);
    }

    if (completed && listener->enabled && !device->gone) {
        if (usb_host_transfer_submit(transfer) == ESP_OK) {
            return;
        }
        LOG_W(TAG, "%s: failed to listen to 0x%02x again", device->name, listener->endpoint);
    } else if (!completed && transfer->status != USB_TRANSFER_STATUS_CANCELED && transfer->status != USB_TRANSFER_STATUS_NO_DEVICE) {
        LOG_W(TAG, "%s: listening to 0x%02x failed (%d)", device->name, listener->endpoint, transfer->status);
    }
    listener->enabled = false;
    listener->inflight = false;
    device->inflight--;
}

/** Stops and frees a listener that was taken out of the list of its device */
void destroy_listener(Listener* listener) {
    BusDevice* device = listener->device;
    listener->enabled = false;
    // Its callback can submit the transfer once more after a cancel, so cancel until it stopped
    for (int waited = 0; listener->inflight && waited < CANCEL_TIMEOUT_MS; waited += POLL_MS) {
        if (waited % CANCEL_INTERVAL_MS == 0) {
            cancel_endpoint(device, listener->endpoint);
        }
        vTaskDelay(pdMS_TO_TICKS(POLL_MS));
    }
    if (listener->inflight) {
        // Its callback still uses the listener
        LOG_E(TAG, "%s: transfer of 0x%02x didn't stop, keeping its memory", device->name, listener->endpoint);
        return;
    }
    usb_host_transfer_free(listener->transfer);
    tt::deleteObject(listener);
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
            || (find_endpoint(device->config, listener->endpoint, &endpoint_interface) != 0 && endpoint_interface == interface_number);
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
    const uint32_t bit = 1U << interface_number;
    mutex_lock(&bus->mutex);
    device->claimed_interfaces |= bit;
    const bool select_setting = alt_setting != 0 || (device->alternate_interfaces & bit) != 0;
    mutex_unlock(&bus->mutex);

    // The stack opens the endpoints of the setting, but doesn't tell the device
    if (select_setting) {
        const error_t error = request_without_data(device, RECIPIENT_INTERFACE, REQUEST_SET_INTERFACE, alt_setting, interface_number);
        if (error != ERROR_NONE) {
            LOG_E(TAG, "%s: failed to select setting %u of interface %u", device->name, alt_setting, interface_number);
            release_interface(device, interface_number);
            return error;
        }
        mutex_lock(&bus->mutex);
        if (alt_setting != 0) {
            device->alternate_interfaces |= bit;
        } else {
            device->alternate_interfaces &= ~bit;
        }
        mutex_unlock(&bus->mutex);
    }
    return ERROR_NONE;
}

error_t transfer(void* context, uint8_t endpoint, uint8_t* data, size_t length, size_t* out_length, TickType_t timeout) {
    auto* device = static_cast<BusDevice*>(context);
    const bool is_in = (endpoint & USB_DIRECTION_IN) != 0;
    uint8_t interface_number = 0;
    const uint16_t max_packet_size = find_endpoint(device->config, endpoint, &interface_number);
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
        if (listener != nullptr) {
            destroy_listener(listener);
        }
        return ERROR_NONE;
    }
    if (device->gone) {
        return ERROR_INVALID_STATE;
    }
    if (listener != nullptr && listener->inflight) {
        return listener->enabled ? ERROR_NONE : ERROR_RESOURCE_BUSY;
    }

    if (listener == nullptr) {
        uint8_t interface_number = 0;
        const uint16_t max_packet_size = find_endpoint(device->config, endpoint, &interface_number);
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
    // The stack only clears a pipe without transfers
    usb_host_endpoint_flush(device->handle, endpoint);
    const error_t error = request_without_data(device, RECIPIENT_ENDPOINT, REQUEST_CLEAR_FEATURE, FEATURE_ENDPOINT_HALT, endpoint);
    usb_host_endpoint_clear(device->handle, endpoint);
    return error;
}

const UsbHostTransportApi TRANSPORT_API = {
    .control_transfer = control_transfer,
    .claim_interface = claim_interface,
    .release_interface = release_interface,
    .transfer = transfer,
    .endpoint_listen = endpoint_listen,
    .clear_halt = clear_halt,
};

// endregion

// region Worker task

/** Stops what the drivers left behind. The kernel device doesn't exist anymore. */
void release_endpoints(BusDevice* device) {
    Esp32UsbHostBus* bus = device->bus;
    destroy_listeners(take_listeners(device, -1));
    mutex_lock(&bus->mutex);
    const uint32_t claimed = device->claimed_interfaces;
    device->claimed_interfaces = 0;
    device->alternate_interfaces = 0;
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
            if (usb_host_device_is_interface_bound(&device->device, i)) {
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
    device->device = Device {};
    device->device.name = device->name;
    device->device.config = &device->config;
    set_deliver(device, true);
    const error_t error = usb_host_device_add_start(&device->device, device->bus->host);
    if (error != ERROR_NONE) {
        set_deliver(device, false);
        release_endpoints(device);
    }
    update_owned_interfaces(device, error == ERROR_NONE ? DeviceState::Bound : DeviceState::Unbound);
}

/** @return false when the kernel device is still in use */
bool unbind_device(BusDevice* device) {
    set_deliver(device, false);
    error_t error = usb_host_device_stop_remove(&device->device);
    for (int i = 0; error != ERROR_NONE && i < REMOVE_RETRIES; i++) {
        vTaskDelay(pdMS_TO_TICKS(REMOVE_RETRY_MS));
        error = usb_host_device_stop_remove(&device->device);
    }
    if (error != ERROR_NONE) {
        LOG_E(TAG, "Failed to remove %s: %s", device->name, error_to_string(error));
        return false;
    }
    release_endpoints(device);
    update_owned_interfaces(device, DeviceState::Unbound);
    return true;
}

void set_failed(BusDevice* device) {
    mutex_lock(&device->bus->mutex);
    device->failed = true;
    mutex_unlock(&device->bus->mutex);
}

void remove_device(BusDevice* device) {
    Esp32UsbHostBus* bus = device->bus;
    if (device->state == DeviceState::Bound && !unbind_device(device)) {
        set_failed(device);
        return;
    }
    // The stack doesn't close a device with control transfers, and their callbacks use the device
    for (int waited = 0; device->inflight > 0 && waited < IDLE_TIMEOUT_MS; waited += POLL_MS) {
        vTaskDelay(pdMS_TO_TICKS(POLL_MS));
    }
    if (device->inflight > 0) {
        LOG_E(TAG, "%s still has transfers, keeping it open", device->name);
        set_failed(device);
        return;
    }
    const esp_err_t result = usb_host_device_close(bus->client, device->handle);
    if (result != ESP_OK) {
        LOG_E(TAG, "Failed to close %s: %s", device->name, esp_err_to_name(result));
        set_failed(device);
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
    tt::deleteObject(device);
}

void rebind_device(BusDevice* device) {
    if (unbind_device(device)) {
        bind_device(device);
    } else {
        set_failed(device);
    }
}

void rescan_device(BusDevice* device) {
    // True when a driver for the whole device was added
    if (usb_host_device_rescan(&device->device)) {
        rebind_device(device);
    } else {
        update_owned_interfaces(device, DeviceState::Bound);
    }
}

enum class Work { None, Bind, Remove, Rescan, Rebind };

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
        } else if (device->rescan || device->rebind) {
            // A device whose driver failed to start gets another chance too
            if (device->state != DeviceState::Bound) {
                work = Work::Bind;
            } else {
                work = device->rebind ? Work::Rebind : Work::Rescan;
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
        // Stays valid while the device is open
        .configuration_descriptor = reinterpret_cast<const uint8_t*>(config_descriptor),
        .configuration_descriptor_length = config_descriptor->wTotalLength,
        .transport = &TRANSPORT_API,
        .transport_context = device,
    };
    snprintf(device->name, sizeof(device->name), "usb%u", address);
    LOG_I(TAG, "%s connected (%04x:%04x)", device->name, device->config.info.vendor_id, device->config.info.product_id);

    mutex_lock(&bus->mutex);
    device->next = bus->devices;
    bus->devices = device;
    mutex_unlock(&bus->mutex);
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

// Stack may be in PSRAM: no flash access allowed from this task.
void client_task(void* context) {
    auto* bus = static_cast<Esp32UsbHostBus*>(context);
    while (bus->running) {
        usb_host_client_handle_events(bus->client, pdMS_TO_TICKS(CLIENT_EVENT_TIMEOUT_MS));
        rescan_for_new_drivers(bus);
        if (bus->work_pending) {
            post_work(bus);
        }
    }
    xSemaphoreGive(bus->task_done);
    vTaskDeleteWithCaps(nullptr);
}

// endregion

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
    bus->stopping = true;
    mutex_lock(&bus->mutex);
    for (BusDevice* device = bus->devices; device != nullptr; device = device->next) {
        device->failed = false;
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

void esp32_usbhost_bus_set_class_enabled(Esp32UsbHostBus* bus, UsbClass usb_class, bool enabled) {
    std::atomic<bool>& disabled = usb_class == USB_HOST_CLASS_HID ? bus->hid_disabled : bus->midi_disabled;
    if (disabled.exchange(!enabled) == !enabled) {
        return;
    }
    mutex_lock(&bus->mutex);
    for (BusDevice* device = bus->devices; device != nullptr; device = device->next) {
        if (enabled) {
            device->rescan = true;
        } else {
            // Stops the drivers that use an interface of the class
            for (uint8_t i = 0; i < INTERFACE_COUNT_MAX; i++) {
                if (is_interface_bit_set(device->owned_interfaces, i) && is_interface_disabled(bus, device->config, i)) {
                    device->rebind = true;
                }
            }
        }
    }
    mutex_unlock(&bus->mutex);
    bus->work_pending = true;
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
