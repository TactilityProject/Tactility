#include <tactility/drivers/bluetooth.h>
#include <tactility/concurrent/mutex.h>
#include <tactility/device.h>
#include <tactility/device_internal.h>
#include <tactility/driver.h>

#define BT_API(device) ((const struct BluetoothApi*)device_get_driver(device)->api)

constexpr size_t MAX_RADIO_REQUEST_CALLBACKS = 4;

struct RadioRequestCallback {
    BtRadioRequestCallback callback;
    void* context;
};

struct RadioRequestCallbacks {
    // Held while callbacks run, so a removed callback is never called afterwards
    Mutex mutex {};
    RadioRequestCallback entries[MAX_RADIO_REQUEST_CALLBACKS] {};
    RadioRequestCallbacks() { mutex_construct(&mutex); }
    ~RadioRequestCallbacks() { mutex_destruct(&mutex); }
};

static RadioRequestCallbacks radio_request_callbacks;

extern "C" {

// ---- Core radio / scan ----

error_t bluetooth_get_radio_state(struct Device* device, enum BtRadioState* state) {
    const DeviceCall call(device);
    if (call.error != ERROR_NONE) return call.error;
    return BT_API(device)->get_radio_state(device, state);
}

error_t bluetooth_set_radio_enabled(struct Device* device, bool enabled) {
    const DeviceCall call(device);
    if (call.error != ERROR_NONE) return call.error;
    const error_t error = BT_API(device)->set_radio_enabled(device, enabled);
    if (error == ERROR_NONE) {
        mutex_lock(&radio_request_callbacks.mutex);
        for (const auto& entry : radio_request_callbacks.entries) {
            if (entry.callback != nullptr) {
                entry.callback(device, enabled, entry.context);
            }
        }
        mutex_unlock(&radio_request_callbacks.mutex);
    }
    return error;
}

error_t bluetooth_radio_request_callback_add(BtRadioRequestCallback callback, void* context) {
    error_t result = ERROR_RESOURCE;
    mutex_lock(&radio_request_callbacks.mutex);
    for (auto& entry : radio_request_callbacks.entries) {
        if (entry.callback == nullptr) {
            entry = { callback, context };
            result = ERROR_NONE;
            break;
        }
    }
    mutex_unlock(&radio_request_callbacks.mutex);
    return result;
}

error_t bluetooth_radio_request_callback_remove(BtRadioRequestCallback callback, void* context) {
    error_t result = ERROR_NOT_FOUND;
    mutex_lock(&radio_request_callbacks.mutex);
    for (auto& entry : radio_request_callbacks.entries) {
        if (entry.callback == callback && entry.context == context) {
            entry = {};
            result = ERROR_NONE;
        }
    }
    mutex_unlock(&radio_request_callbacks.mutex);
    return result;
}

bool bluetooth_is_radio_on_or_pending(struct Device* device) {
    const DeviceCall call(device);
    if (call.error != ERROR_NONE) return false;
    enum BtRadioState state;
    if (BT_API(device)->get_radio_state(device, &state) != ERROR_NONE) {
        return false;
    }
    return state == BT_RADIO_STATE_ON || state == BT_RADIO_STATE_ON_PENDING;
}

error_t bluetooth_scan_start(struct Device* device) {
    const DeviceCall call(device);
    if (call.error != ERROR_NONE) return call.error;
    return BT_API(device)->scan_start(device);
}

error_t bluetooth_scan_stop(struct Device* device) {
    const DeviceCall call(device);
    if (call.error != ERROR_NONE) return call.error;
    return BT_API(device)->scan_stop(device);
}

bool bluetooth_is_scanning(struct Device* device) {
    const DeviceCall call(device);
    if (call.error != ERROR_NONE) return false;
    return BT_API(device)->is_scanning(device);
}

bool bluetooth_is_peripheral_active(struct Device* device) {
    const DeviceCall call(device);
    if (call.error != ERROR_NONE) return false;
    return BT_API(device)->is_peripheral_active(device);
}

// ---- Pairing ----

error_t bluetooth_pair(struct Device* device, const BtAddr addr) {
    const DeviceCall call(device);
    if (call.error != ERROR_NONE) return call.error;
    return BT_API(device)->pair(device, addr);
}

error_t bluetooth_unpair(struct Device* device, const BtAddr addr) {
    const DeviceCall call(device);
    if (call.error != ERROR_NONE) return call.error;
    return BT_API(device)->unpair(device, addr);
}

error_t bluetooth_get_paired_peers(struct Device* device, struct BtPeerRecord* out, size_t* count) {
    const DeviceCall call(device);
    if (call.error != ERROR_NONE) return call.error;
    return BT_API(device)->get_paired_peers(device, out, count);
}

// ---- Connect / disconnect ----

error_t bluetooth_host_connect(struct Device* device, const BtAddr addr) {
    const DeviceCall call(device);
    if (call.error != ERROR_NONE) return call.error;
    return BT_API(device)->host_connect(device, addr);
}

error_t bluetooth_host_disconnect(struct Device* device, const BtAddr addr) {
    const DeviceCall call(device);
    if (call.error != ERROR_NONE) return call.error;
    return BT_API(device)->host_disconnect(device, addr);
}

error_t bluetooth_host_connect_any(struct Device* device, const BtAddr* addrs, size_t count) {
    const DeviceCall call(device);
    if (call.error != ERROR_NONE) return call.error;
    if (BT_API(device)->host_connect_any == nullptr) return ERROR_NOT_SUPPORTED;
    return BT_API(device)->host_connect_any(device, addrs, count);
}

error_t bluetooth_pair_respond(struct Device* device, const BtAddr addr, bool accept, uint32_t passkey) {
    const DeviceCall call(device);
    if (call.error != ERROR_NONE) return call.error;
    if (BT_API(device)->pair_respond == nullptr) return ERROR_NOT_SUPPORTED;
    return BT_API(device)->pair_respond(device, addr, accept, passkey);
}

// ---- Event subscription ----

error_t bluetooth_event_subscribe(struct Device* device, struct BtEventSubscription* sub, struct TaskEventGroup* event_group) {
    mutex_construct(&sub->internal.ring_mutex);
    sub->internal.head = 0;
    sub->internal.count = 0;
    sub->internal.closed = false;
    sub->internal.constructed = true;

    const DeviceCall call(device);
    error_t result = call.error;
    if (result == ERROR_NONE) {
        result = BT_API(device)->event_subscribe(device, sub, event_group);
    }
    if (result != ERROR_NONE) {
        sub->internal.constructed = false;
        mutex_destruct(&sub->internal.ring_mutex);
    }
    return result;
}

error_t bluetooth_event_unsubscribe(struct Device* device, struct BtEventSubscription* sub) {
    // Afterwards, a stopped driver has closed the subscription and doesn't use it anymore
    error_t result = device_call_begin_wait(device);
    if (result == ERROR_NONE) {
        result = BT_API(device)->event_unsubscribe(device, sub);
        device_call_end(device);
    }
    // sub was never subscribed, or was already unsubscribed. ring_mutex was never constructed,
    // unsafe to lock or destruct.
    if (!sub->internal.constructed) {
        return result;
    }
    mutex_lock(&sub->internal.ring_mutex);
    bool was_closed = sub->internal.closed;
    mutex_unlock(&sub->internal.ring_mutex);
    // Destruct on success or force-close.
    if (result == ERROR_NONE || was_closed) {
        sub->internal.constructed = false;
        mutex_destruct(&sub->internal.ring_mutex);
    }
    return result;
}

error_t bluetooth_event_poll(struct BtEventSubscription* sub, struct BtEvent* out_event) {
    mutex_lock(&sub->internal.ring_mutex);
    if (sub->internal.closed) {
        mutex_unlock(&sub->internal.ring_mutex);
        return ERROR_TIMEOUT;
    }
    bool has_event = sub->internal.count > 0;
    if (has_event) {
        *out_event = sub->internal.queue[sub->internal.head];
        sub->internal.head = (sub->internal.head + 1) % BT_EVENT_QUEUE_CAPACITY;
        sub->internal.count--;
    }
    mutex_unlock(&sub->internal.ring_mutex);
    return has_event ? ERROR_NONE : ERROR_TIMEOUT;
}

error_t bluetooth_set_pair_agent(struct Device* device, bool registered) {
    const DeviceCall call(device);
    if (call.error != ERROR_NONE) return call.error;
    if (BT_API(device)->set_pair_agent == nullptr) return ERROR_NOT_SUPPORTED;
    return BT_API(device)->set_pair_agent(device, registered);
}

error_t bluetooth_get_connected_peers(struct Device* device, BtAddr* out, size_t* count) {
    const DeviceCall call(device);
    if (call.error != ERROR_NONE) return call.error;
    if (BT_API(device)->get_connected_peers == nullptr) return ERROR_NOT_SUPPORTED;
    return BT_API(device)->get_connected_peers(device, out, count);
}

void bluetooth_event_queue(struct BtEventSubscription* sub, const struct BtEvent* event) {
    mutex_lock(&sub->internal.ring_mutex);
    if (sub->internal.closed) {
        mutex_unlock(&sub->internal.ring_mutex);
        return;
    }
    bool queued = false;
    if (sub->internal.count < BT_EVENT_QUEUE_CAPACITY) {
        uint8_t tail = (sub->internal.head + sub->internal.count) % BT_EVENT_QUEUE_CAPACITY;
        sub->internal.queue[tail] = *event;
        sub->internal.count++;
        queued = true;
    } else if (event->type != BT_EVENT_PEER_FOUND) {
        // A scan result is repeated by the next scan, a state change is not: drop the oldest scan result
        for (uint8_t i = 0; i < sub->internal.count; i++) {
            uint8_t index = (sub->internal.head + i) % BT_EVENT_QUEUE_CAPACITY;
            if (sub->internal.queue[index].type != BT_EVENT_PEER_FOUND) continue;
            for (uint8_t j = i; j + 1 < sub->internal.count; j++) {
                uint8_t to = (sub->internal.head + j) % BT_EVENT_QUEUE_CAPACITY;
                uint8_t from = (sub->internal.head + j + 1) % BT_EVENT_QUEUE_CAPACITY;
                sub->internal.queue[to] = sub->internal.queue[from];
            }
            uint8_t tail = (sub->internal.head + sub->internal.count - 1) % BT_EVENT_QUEUE_CAPACITY;
            sub->internal.queue[tail] = *event;
            queued = true;
            break;
        }
    }
    mutex_unlock(&sub->internal.ring_mutex);
    if (queued) {
        task_event_group_signal(sub->internal.event_group, sub->bit);
    }
}

error_t bluetooth_set_device_name(struct Device* device, const char* name) {
    const DeviceCall call(device);
    if (call.error != ERROR_NONE) return call.error;
    return BT_API(device)->set_device_name(device, name);
}

error_t bluetooth_get_device_name(struct Device* device, char* buf, size_t buf_len) {
    const DeviceCall call(device);
    if (call.error != ERROR_NONE) return call.error;
    return BT_API(device)->get_device_name(device, buf, buf_len);
}

error_t bluetooth_set_identity(struct Device* device, const char* identity) {
    const DeviceCall call(device);
    if (call.error != ERROR_NONE) return call.error;
    return BT_API(device)->set_identity(device, identity);
}

error_t bluetooth_get_identity(struct Device* device, char* buf, size_t buf_len) {
    const DeviceCall call(device);
    if (call.error != ERROR_NONE) return call.error;
    return BT_API(device)->get_identity(device, buf, buf_len);
}

// ---- Device type ----

const struct DeviceType BLUETOOTH_TYPE = {
    .name = "bluetooth",
};

} // extern "C"
