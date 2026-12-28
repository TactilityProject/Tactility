#include <tactility/drivers/bluetooth.h>
#include <tactility/concurrent/mutex.h>
#include <tactility/device.h>
#include <tactility/device_internal.h>
#include <tactility/driver.h>
#include <tactility/event_internal.h>

#define BT_API(device) ((const struct BluetoothApi*)device_get_driver(device)->api)

static EventChannel event_channel = { .name = "bluetooth", .max_size = sizeof(BtEvent), .internal = nullptr };
static EventChannel peer_found_event_channel = { .name = "bluetooth_peer_found", .max_size = sizeof(BtPeerRecord), .internal = nullptr };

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

EventChannel* bluetooth_event_channel(void) {
    return &event_channel;
}

EventChannel* bluetooth_peer_found_event_channel(void) {
    return &peer_found_event_channel;
}

error_t bluetooth_event_emit(struct Device* device, const struct BtEvent* event) {
    if (event->type == BT_EVENT_PEER_FOUND) {
        return event_emit(&peer_found_event_channel, device, &event->peer, sizeof(event->peer));
    }
    return event_emit(&event_channel, device, event, sizeof(*event));
}

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"

// The events of both channels share a queue, which keeps their order
static void queue_legacy_event(BtEventSubscription* sub, const BtEvent& event) {
    auto& internal = sub->internal;
    mutex_lock(&internal.mutex);
    bool queued = internal.count < BT_EVENT_QUEUE_CAPACITY;
    if (!queued && event.type != BT_EVENT_PEER_FOUND) {
        // A scan result is repeated by the next scan, a state change is not: drop the oldest scan result
        for (uint8_t i = 0; i < internal.count && !queued; i++) {
            if (internal.queue[(internal.head + i) % BT_EVENT_QUEUE_CAPACITY].type != BT_EVENT_PEER_FOUND) continue;
            for (uint8_t j = i; j + 1 < internal.count; j++) {
                internal.queue[(internal.head + j) % BT_EVENT_QUEUE_CAPACITY] = internal.queue[(internal.head + j + 1) % BT_EVENT_QUEUE_CAPACITY];
            }
            internal.count--;
            queued = true;
        }
    }
    if (queued) {
        internal.queue[(internal.head + internal.count) % BT_EVENT_QUEUE_CAPACITY] = event;
        internal.count++;
    }
    mutex_unlock(&internal.mutex);
    if (queued) {
        task_event_group_signal(internal.event_group, sub->bit);
    }
}

static void on_legacy_event(const void*, const void* data, size_t, void* context) {
    queue_legacy_event(static_cast<BtEventSubscription*>(context), *static_cast<const BtEvent*>(data));
}

static void on_legacy_peer_found(const void*, const void* data, size_t, void* context) {
    BtEvent event {};
    event.type = BT_EVENT_PEER_FOUND;
    event.peer = *static_cast<const BtPeerRecord*>(data);
    queue_legacy_event(static_cast<BtEventSubscription*>(context), event);
}

error_t bluetooth_event_subscribe(struct Device* device, struct BtEventSubscription* sub, struct TaskEventGroup* event_group) {
    const DeviceCall call(device);
    if (call.error != ERROR_NONE) return call.error;
    auto& internal = sub->internal;
    if (event_is_subscribed(&event_channel, internal.subscription)) {
        return ERROR_INVALID_STATE;
    }
    error_t error = task_event_group_claim_bit(event_group, &sub->bit);
    if (error != ERROR_NONE) return error;
    internal.event_group = event_group;
    internal.head = 0;
    internal.count = 0;
    mutex_construct(&internal.mutex);

    error = event_subscribe_callback(&event_channel, device, on_legacy_event, sub, &internal.subscription);
    if (error == ERROR_NONE) {
        error = event_subscribe_callback(&peer_found_event_channel, device, on_legacy_peer_found, sub, &internal.peer_found_subscription);
        if (error == ERROR_NONE) return ERROR_NONE;
        event_unsubscribe(internal.subscription);
    }
    internal.subscription = nullptr;
    mutex_destruct(&internal.mutex);
    task_event_group_release_bit(event_group, sub->bit);
    return error;
}

error_t bluetooth_event_unsubscribe(struct Device* /*device*/, struct BtEventSubscription* sub) {
    auto& internal = sub->internal;
    if (!event_is_subscribed(&event_channel, internal.subscription)) {
        return ERROR_NOT_FOUND;
    }
    event_unsubscribe(internal.subscription);
    event_unsubscribe(internal.peer_found_subscription);
    internal.subscription = nullptr;
    mutex_destruct(&internal.mutex);
    task_event_group_release_bit(internal.event_group, sub->bit);
    return ERROR_NONE;
}

error_t bluetooth_event_poll(struct BtEventSubscription* sub, struct BtEvent* out_event) {
    auto& internal = sub->internal;
    if (internal.subscription == nullptr) {
        return ERROR_TIMEOUT;
    }
    mutex_lock(&internal.mutex);
    const bool has_event = internal.count > 0;
    if (has_event) {
        *out_event = internal.queue[internal.head];
        internal.head = (internal.head + 1) % BT_EVENT_QUEUE_CAPACITY;
        internal.count--;
    }
    mutex_unlock(&internal.mutex);
    return has_event ? ERROR_NONE : ERROR_TIMEOUT;
}

#pragma GCC diagnostic pop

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
