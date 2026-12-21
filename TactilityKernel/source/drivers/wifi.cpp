// SPDX-License-Identifier: Apache-2.0
#include <tactility/drivers/wifi.h>
#include <tactility/device.h>
#include <tactility/device_internal.h>
#include <tactility/driver.h>

#define WIFI_API(device) ((const struct WifiApi*)device_get_driver(device)->api)

extern "C" {

error_t wifi_set_radio_on(struct Device* device) {
    const DeviceCall call(device);
    if (call.error != ERROR_NONE) return call.error;
    return WIFI_API(device)->set_radio_on(device);
}

error_t wifi_set_radio_off(struct Device* device) {
    const DeviceCall call(device);
    if (call.error != ERROR_NONE) return call.error;
    return WIFI_API(device)->set_radio_off(device);
}

error_t wifi_get_radio_state(struct Device* device, enum WifiRadioState* state) {
    const DeviceCall call(device);
    if (call.error != ERROR_NONE) return call.error;
    return WIFI_API(device)->get_radio_state(device, state);
}

error_t wifi_get_station_state(struct Device* device, enum WifiStationState* state) {
    const DeviceCall call(device);
    if (call.error != ERROR_NONE) return call.error;
    return WIFI_API(device)->get_station_state(device, state);
}

error_t wifi_get_access_point_state(struct Device* device, enum WifiAccessPointState* state) {
    const DeviceCall call(device);
    if (call.error != ERROR_NONE) return call.error;
    return WIFI_API(device)->get_access_point_state(device, state);
}

bool wifi_is_scanning(struct Device* device) {
    const DeviceCall call(device);
    if (call.error != ERROR_NONE) return false;
    return WIFI_API(device)->is_scanning(device);
}

error_t wifi_scan(struct Device* device) {
    const DeviceCall call(device);
    if (call.error != ERROR_NONE) return call.error;
    return WIFI_API(device)->scan(device);
}

error_t wifi_get_scan_results(struct Device* device, struct WifiApRecord* results, size_t* num_results) {
    const DeviceCall call(device);
    if (call.error != ERROR_NONE) return call.error;
    return WIFI_API(device)->get_scan_results(device, results, num_results);
}

error_t wifi_station_get_ipv4_address(struct Device* device, char* ipv4) {
    const DeviceCall call(device);
    if (call.error != ERROR_NONE) return call.error;
    return WIFI_API(device)->station_get_ipv4_address(device, ipv4);
}

error_t wifi_station_get_target_ssid(struct Device* device, char* ssid) {
    const DeviceCall call(device);
    if (call.error != ERROR_NONE) return call.error;
    return WIFI_API(device)->station_get_target_ssid(device, ssid);
}

error_t wifi_station_connect(struct Device* device, const char* ssid, const char* password, int32_t channel) {
    const DeviceCall call(device);
    if (call.error != ERROR_NONE) return call.error;
    return WIFI_API(device)->station_connect(device, ssid, password, channel);
}

error_t wifi_station_disconnect(struct Device* device) {
    const DeviceCall call(device);
    if (call.error != ERROR_NONE) return call.error;
    return WIFI_API(device)->station_disconnect(device);
}

error_t wifi_station_get_rssi(struct Device* device, int32_t* rssi) {
    const DeviceCall call(device);
    if (call.error != ERROR_NONE) return call.error;
    return WIFI_API(device)->station_get_rssi(device, rssi);
}

error_t wifi_access_point_start(struct Device* device, const struct WifiAccessPointConfig* config) {
    const DeviceCall call(device);
    if (call.error != ERROR_NONE) return call.error;
    auto* api = WIFI_API(device);
    if (api->access_point_start == nullptr) {
        return ERROR_NOT_SUPPORTED;
    }
    return api->access_point_start(device, config);
}

error_t wifi_access_point_stop(struct Device* device) {
    const DeviceCall call(device);
    if (call.error != ERROR_NONE) return call.error;
    auto* api = WIFI_API(device);
    if (api->access_point_stop == nullptr) {
        return ERROR_NOT_SUPPORTED;
    }
    return api->access_point_stop(device);
}

error_t wifi_access_point_get_ipv4_address(struct Device* device, char* ipv4) {
    const DeviceCall call(device);
    if (call.error != ERROR_NONE) return call.error;
    auto* api = WIFI_API(device);
    if (api->access_point_get_ipv4_address == nullptr) {
        return ERROR_NOT_SUPPORTED;
    }
    return api->access_point_get_ipv4_address(device, ipv4);
}

error_t wifi_event_subscribe(struct Device* device, struct WifiEventSubscription* sub, struct TaskEventGroup* event_group) {
    mutex_construct(&sub->internal.ring_mutex);
    sub->internal.head = 0;
    sub->internal.count = 0;
    sub->internal.closed = false;
    sub->internal.constructed = true;

    const DeviceCall call(device);
    error_t result = call.error;
    if (result == ERROR_NONE) {
        result = WIFI_API(device)->event_subscribe(device, sub, event_group);
    }
    if (result != ERROR_NONE) {
        sub->internal.constructed = false;
        mutex_destruct(&sub->internal.ring_mutex);
    }
    return result;
}

error_t wifi_event_unsubscribe(struct Device* device, struct WifiEventSubscription* sub) {
    // Afterwards, a stopped driver has closed the subscription and doesn't use it anymore
    error_t result = device_call_begin_wait(device);
    if (result == ERROR_NONE) {
        result = WIFI_API(device)->event_unsubscribe(device, sub);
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

error_t wifi_event_poll(struct WifiEventSubscription* sub, struct WifiEvent* out_event) {
    mutex_lock(&sub->internal.ring_mutex);
    if (sub->internal.closed) {
        mutex_unlock(&sub->internal.ring_mutex);
        return ERROR_TIMEOUT;
    }
    bool has_event = sub->internal.count > 0;
    if (has_event) {
        *out_event = sub->internal.queue[sub->internal.head];
        sub->internal.head = (sub->internal.head + 1) % WIFI_EVENT_QUEUE_CAPACITY;
        sub->internal.count--;
    }
    mutex_unlock(&sub->internal.ring_mutex);
    return has_event ? ERROR_NONE : ERROR_TIMEOUT;
}

error_t wifi_get_firmware_ops(struct Device* device, const struct FirmwareOps** ops, void** ctx) {
    const DeviceCall call(device);
    if (call.error != ERROR_NONE) return call.error;
    auto* api = WIFI_API(device);
    if (api->get_firmware_ops == nullptr) {
        return ERROR_NOT_SUPPORTED;
    }
    return api->get_firmware_ops(device, ops, ctx);
}

const struct DeviceType WIFI_TYPE = {
    .name = "wifi"
};

} // extern "C"
