// SPDX-License-Identifier: Apache-2.0
#include <gps_uart/gps_uart.h>
#include <gps_uart/private/nmea.h>
#include <gps_uart/private/receiver.h>

#include <gps/gps.h>
#include <tactility/concurrent/mutex.h>
#include <tactility/concurrent/thread.h>
#include <tactility/device.h>
#include <tactility/driver.h>
#include <tactility/drivers/uart_controller.h>
#include <tactility/log.h>
#include <tactility/time.h>

#include <tactility/Memory.hpp>

#include <atomic>
#include <cstdio>

using namespace gps_uart;

constexpr auto* TAG = "gps_uart";

constexpr size_t THREAD_STACK_SIZE = 4096;
constexpr uint32_t STOP_TIMEOUT_MS = 5000;
constexpr uint32_t READ_TIMEOUT_MS = 100;
constexpr uint32_t WRITE_TIMEOUT_MS = 200;
// A receiver that is silent this long was disconnected or lost power, so it's checked again on the next start
constexpr uint32_t SILENCE_TIMEOUT_MS = 5000;
// Index 0 is used by FreeRTOS and ESP-IDF APIs
constexpr UBaseType_t NOTIFY_INDEX = 1;

extern "C" Driver gps_uart_driver;

namespace {

struct Runtime;

/** Kept from the first start until the device is removed. Guarded by data_mutex. */
struct DeviceData {
    GpsModel model = GPS_MODEL_UNKNOWN;
    bool configured = false;
    /** Changes when the configured flag is cleared, so a preparation that started earlier doesn't set it again */
    uint32_t generation = 0;
    GpsState state = GPS_STATE_OFF;
    /** Set while the device is started */
    Runtime* runtime = nullptr;
};

/** Exists while the device is started */
struct Runtime final : SerialPort {
    Device* device;
    Device* uart;
    DeviceData* data;
    Thread* thread = nullptr;
    std::atomic<bool> stopping { false };
    /** Guarded by data_mutex */
    GpsSubscription* subscriptions = nullptr;
    UbxParser parser;
    NmeaLineReader lines;
    uint8_t read_buffer[64] {};
    size_t read_size = 0;
    size_t read_position = 0;

    Runtime(Device* device, Device* uart, DeviceData* data) : device(device), uart(uart), data(data) {}

    bool write(const uint8_t* bytes, size_t size) override {
        return uart_controller_write_bytes(uart, bytes, size, millis_to_ticks(WRITE_TIMEOUT_MS)) == ERROR_NONE;
    }

    bool read_byte(uint8_t& out, uint32_t timeout_ms) override {
        if (read_position < read_size) {
            out = read_buffer[read_position++];
            return true;
        }
        size_t available = 0;
        if (uart_controller_get_available(uart, &available) == ERROR_NONE && available > 0) {
            read_size = available < sizeof(read_buffer) ? available : sizeof(read_buffer);
            read_position = 0;
            if (uart_controller_read_bytes(uart, read_buffer, read_size, millis_to_ticks(timeout_ms)) != ERROR_NONE) {
                read_size = 0;
                return false;
            }
            out = read_buffer[read_position++];
            return true;
        }
        return uart_controller_read_byte(uart, &out, millis_to_ticks(timeout_ms)) == ERROR_NONE;
    }

    uint32_t millis() override {
        return static_cast<uint32_t>(get_millis());
    }

    bool is_cancelled() override {
        return stopping.load();
    }
};

struct GlobalMutex {
    Mutex handle {};
    GlobalMutex() { mutex_construct(&handle); }
    ~GlobalMutex() { mutex_destruct(&handle); }
};

// Guards the DeviceData and the subscriptions of all devices.
// A subscription outlives its device's runtime, and the DeviceData is freed when its device is removed.
GlobalMutex data_mutex;

DeviceData* get_data(Device* device) {
    return static_cast<DeviceData*>(device_get_driver_data(device));
}

/** Must be called with data_mutex held */
void invalidate_configuration(DeviceData& data) {
    data.configured = false;
    data.generation++;
}

void set_state(DeviceData& data, GpsState state) {
    mutex_lock(&data_mutex.handle);
    data.state = state;
    mutex_unlock(&data_mutex.handle);
}

const GpsUartConfig* get_config(Device* device) {
    return static_cast<const GpsUartConfig*>(device->config);
}

/** Must be called with data_mutex held */
void queue_event(GpsSubscription* sub, const GpsEvent& event) {
    if (sub->sequence - sub->consumed_sequence < GPS_SUBSCRIPTION_QUEUE_LENGTH) {
        sub->queue[sub->sequence % GPS_SUBSCRIPTION_QUEUE_LENGTH] = event;
        sub->sequence++;
    } else if (event.type == GPS_EVENT_UNSUBSCRIBED) {
        // The last event must arrive, so it replaces the newest one
        sub->queue[(sub->sequence - 1) % GPS_SUBSCRIPTION_QUEUE_LENGTH] = event;
    }
    xTaskNotifyGiveIndexed(sub->task, NOTIFY_INDEX);
}

void publish(Runtime& runtime, const GpsEvent& event) {
    mutex_lock(&data_mutex.handle);
    for (auto* sub = runtime.subscriptions; sub != nullptr; sub = sub->next) {
        queue_event(sub, event);
    }
    mutex_unlock(&data_mutex.handle);
}

void stream(Runtime& runtime) {
    uint32_t last_sentence = runtime.millis();
    bool silent = false;
    while (!runtime.is_cancelled()) {
        uint8_t byte;
        if (runtime.read_byte(byte, READ_TIMEOUT_MS) && runtime.lines.feed(byte)) {
            last_sentence = runtime.millis();
            silent = false;
            GpsEvent event;
            if (nmea_parse_event(runtime.lines.line(), event)) {
                publish(runtime, event);
            }
        } else if (!silent && runtime.millis() - last_sentence > SILENCE_TIMEOUT_MS) {
            LOG_W(TAG, "%s: receiver is silent", runtime.device->name);
            silent = true;
            mutex_lock(&data_mutex.handle);
            invalidate_configuration(*runtime.data);
            mutex_unlock(&data_mutex.handle);
        }
    }
}

int32_t thread_main(void* context) {
    auto& runtime = *static_cast<Runtime*>(context);
    auto& data = *runtime.data;

    mutex_lock(&data_mutex.handle);
    ReceiverState state { data.model, data.configured };
    const uint32_t generation = data.generation;
    mutex_unlock(&data_mutex.handle);

    if (receiver_prepare(runtime, runtime.parser, get_config(runtime.device)->model, state) == PrepareResult::Cancelled) {
        return 0;
    }

    mutex_lock(&data_mutex.handle);
    data.model = state.model;
    // Skipped when the configuration was invalidated while preparing, e.g. because the receiver lost power
    if (data.generation == generation) {
        data.configured = state.configured;
    }
    data.state = GPS_STATE_ON;
    mutex_unlock(&data_mutex.handle);

    stream(runtime);
    return 0;
}

error_t start_device(Device* device) {
    auto* uart = device_get_parent(device);
    if (uart == nullptr || device_get_type(uart) != &UART_CONTROLLER_TYPE) {
        LOG_E(TAG, "%s: parent is not a UART controller", device->name);
        return ERROR_RESOURCE;
    }

    mutex_lock(&data_mutex.handle);
    auto* data = get_data(device);
    if (data == nullptr) {
        data = tt::newObject<DeviceData>();
        if (data != nullptr) {
            device_set_driver_data(device, data);
        }
    }
    mutex_unlock(&data_mutex.handle);
    if (data == nullptr) {
        return ERROR_OUT_OF_MEMORY;
    }

    auto* runtime = tt::newObject<Runtime>(device, uart, data);
    if (runtime == nullptr) {
        return ERROR_OUT_OF_MEMORY;
    }

    const UartConfig uart_config = {
        .baud_rate = get_config(device)->baud_rate,
        .data_bits = UART_CONTROLLER_DATA_8_BITS,
        .parity = UART_CONTROLLER_PARITY_DISABLE,
        .stop_bits = UART_CONTROLLER_STOP_BITS_1,
    };
    if (uart_controller_set_config(uart, &uart_config) != ERROR_NONE || uart_controller_open(uart) != ERROR_NONE) {
        LOG_E(TAG, "%s: failed to open %s", device->name, uart->name);
        tt::deleteObject(runtime);
        set_state(*data, GPS_STATE_ERROR);
        return ERROR_RESOURCE;
    }

    runtime->thread = thread_alloc_full("gps_uart", THREAD_STACK_SIZE, thread_main, runtime, tskNO_AFFINITY);
    if (runtime->thread == nullptr) {
        uart_controller_close(uart);
        tt::deleteObject(runtime);
        return ERROR_OUT_OF_MEMORY;
    }
    // The thread only does UART work
    thread_set_stack_external(runtime->thread, true);

    mutex_lock(&data_mutex.handle);
    data->runtime = runtime;
    data->state = GPS_STATE_PENDING_ON;
    mutex_unlock(&data_mutex.handle);

    if (thread_start(runtime->thread) != ERROR_NONE) {
        mutex_lock(&data_mutex.handle);
        data->runtime = nullptr;
        data->state = GPS_STATE_ERROR;
        mutex_unlock(&data_mutex.handle);
        thread_free(runtime->thread);
        uart_controller_close(uart);
        tt::deleteObject(runtime);
        return ERROR_RESOURCE;
    }
    return ERROR_NONE;
}

error_t stop_device(Device* device) {
    mutex_lock(&data_mutex.handle);
    auto* data = get_data(device);
    auto* runtime = data->runtime;
    data->state = GPS_STATE_PENDING_OFF;
    mutex_unlock(&data_mutex.handle);

    runtime->stopping = true;
    if (thread_join(runtime->thread, millis_to_ticks(STOP_TIMEOUT_MS), millis_to_ticks(10)) != ERROR_NONE) {
        LOG_E(TAG, "%s: thread didn't stop", device->name);
        return ERROR_TIMEOUT;
    }
    thread_free(runtime->thread);

    GpsEvent unsubscribed {};
    unsubscribed.type = GPS_EVENT_UNSUBSCRIBED;
    mutex_lock(&data_mutex.handle);
    for (auto* sub = runtime->subscriptions; sub != nullptr; sub = sub->next) {
        queue_event(sub, unsubscribed);
    }
    data->runtime = nullptr;
    data->state = GPS_STATE_OFF;
    mutex_unlock(&data_mutex.handle);

    uart_controller_close(runtime->uart);
    tt::deleteObject(runtime);
    return ERROR_NONE;
}

error_t event_subscribe(Device* device, GpsSubscription* sub) {
    error_t result = ERROR_INVALID_STATE;
    mutex_lock(&data_mutex.handle);
    auto* data = get_data(device);
    if (data != nullptr && data->runtime != nullptr && !device_is_stopping(device)) {
        auto& subscriptions = data->runtime->subscriptions;
        bool registered = false;
        for (auto* item = subscriptions; item != nullptr; item = item->next) {
            registered |= item == sub;
        }
        if (!registered) {
            sub->task = xTaskGetCurrentTaskHandle();
            sub->sequence = 0;
            sub->consumed_sequence = 0;
            sub->next = subscriptions;
            subscriptions = sub;
            result = ERROR_NONE;
        }
    }
    mutex_unlock(&data_mutex.handle);
    return result;
}

error_t event_unsubscribe(Device* device, GpsSubscription* sub) {
    mutex_lock(&data_mutex.handle);
    auto* data = get_data(device);
    if (data != nullptr && data->runtime != nullptr) {
        for (auto** link = &data->runtime->subscriptions; *link != nullptr; link = &(*link)->next) {
            if (*link == sub) {
                *link = sub->next;
                break;
            }
        }
    }
    mutex_unlock(&data_mutex.handle);
    return ERROR_NONE;
}

error_t event_await(Device*, GpsSubscription* sub, TickType_t timeout) {
    const TickType_t start = xTaskGetTickCount();
    while (true) {
        mutex_lock(&data_mutex.handle);
        if (sub->sequence != sub->consumed_sequence) {
            sub->event = sub->queue[sub->consumed_sequence % GPS_SUBSCRIPTION_QUEUE_LENGTH];
            sub->consumed_sequence++;
            mutex_unlock(&data_mutex.handle);
            return ERROR_NONE;
        }
        mutex_unlock(&data_mutex.handle);

        const TickType_t elapsed = xTaskGetTickCount() - start;
        if (elapsed >= timeout) {
            return ERROR_TIMEOUT;
        }
        ulTaskNotifyTakeIndexed(NOTIFY_INDEX, pdTRUE, timeout - elapsed);
    }
}

GpsState get_state(Device* device) {
    mutex_lock(&data_mutex.handle);
    auto* data = get_data(device);
    const GpsState state = data != nullptr ? data->state : GPS_STATE_OFF;
    mutex_unlock(&data_mutex.handle);
    return state;
}

error_t get_model_name(Device* device, char* model_name, size_t buffer_size) {
    if (buffer_size == 0) {
        return ERROR_INVALID_ARGUMENT;
    }
    mutex_lock(&data_mutex.handle);
    auto* data = get_data(device);
    const GpsModel detected = data != nullptr ? data->model : GPS_MODEL_UNKNOWN;
    const bool configured = data != nullptr && data->configured;
    mutex_unlock(&data_mutex.handle);

    const char* name;
    if (detected != GPS_MODEL_UNKNOWN) {
        name = gps_model_to_string(detected);
    } else if (configured) {
        // A receiver that streams NMEA, but isn't one of the known models
        name = "NMEA";
    } else {
        name = gps_model_to_string(get_config(device)->model);
    }
    snprintf(model_name, buffer_size, "%s", name);
    return ERROR_NONE;
}

const GpsApi gps_uart_api = {
    .event_subscribe = event_subscribe,
    .event_unsubscribe = event_unsubscribe,
    .event_await = event_await,
    .get_state = get_state,
    .get_model_name = get_model_name,
};

} // namespace

extern "C" {

void gps_uart_free_device_data(Device* device) {
    // Readers only use the DeviceData while they hold data_mutex
    mutex_lock(&data_mutex.handle);
    auto* data = get_data(device);
    device_set_driver_data(device, nullptr);
    mutex_unlock(&data_mutex.handle);
    if (data != nullptr) {
        tt::deleteObject(data);
    }
}

void gps_uart_mark_unconfigured(Device* device) {
    if (device_get_driver(device) != &gps_uart_driver) {
        return;
    }
    mutex_lock(&data_mutex.handle);
    auto* data = get_data(device);
    if (data != nullptr) {
        invalidate_configuration(*data);
    }
    mutex_unlock(&data_mutex.handle);
}

Driver gps_uart_driver = {
    .name = "gps-uart",
    .compatible = (const char*[]) { "tactility,gps-generic", nullptr },
    .start_device = start_device,
    .stop_device = stop_device,
    .probe = nullptr,
    .api = &gps_uart_api,
    .device_type = &GPS_TYPE,
    .internal = nullptr,
};

}
