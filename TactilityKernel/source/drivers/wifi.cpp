// SPDX-License-Identifier: Apache-2.0
#include <tactility/drivers/wifi.h>
#include <tactility/device.h>
#include <tactility/device_internal.h>
#include <tactility/driver.h>
#include <tactility/legacy_event_subscription.hpp>

#define WIFI_API(device) ((const struct WifiApi*)device_get_driver(device)->api)

static EventChannel event_channel = { .name = "wifi", .max_size = sizeof(WifiEvent), .internal = nullptr };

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

EventChannel* wifi_event_channel(void) {
    return &event_channel;
}

error_t wifi_event_emit(struct Device* device, const struct WifiEvent* event) {
    return event_emit(&event_channel, device, event, sizeof(*event));
}

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"

error_t wifi_event_subscribe(struct Device* device, struct WifiEventSubscription* sub, struct TaskEventGroup* event_group) {
    const DeviceCall call(device);
    if (call.error != ERROR_NONE) return call.error;
    return legacy_event_subscribe(sub, &event_channel, device, event_group, WIFI_EVENT_QUEUE_CAPACITY);
}

error_t wifi_event_unsubscribe(struct Device* /*device*/, struct WifiEventSubscription* sub) {
    return legacy_event_unsubscribe(sub, &event_channel);
}

error_t wifi_event_poll(struct WifiEventSubscription* sub, struct WifiEvent* out_event) {
    return legacy_event_poll(sub, out_event);
}

#pragma GCC diagnostic pop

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
