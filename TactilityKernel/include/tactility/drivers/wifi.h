#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <tactility/concurrent/task_event_group.h>
#include <tactility/error.h>
#include <tactility/event.h>
#include <tactility/firmware/firmware.h>

#ifdef __cplusplus
extern "C" {
#endif

struct Device;

enum WifiAuthenticationType {
    WIFI_AUTHENTICATION_TYPE_OPEN = 0,
    WIFI_AUTHENTICATION_TYPE_WEP,
    WIFI_AUTHENTICATION_TYPE_WPA_PSK,
    WIFI_AUTHENTICATION_TYPE_WPA2_PSK,
    WIFI_AUTHENTICATION_TYPE_WPA_WPA2_PSK,
    WIFI_AUTHENTICATION_TYPE_WPA2_ENTERPRISE,
    WIFI_AUTHENTICATION_TYPE_WPA3_PSK,
    WIFI_AUTHENTICATION_TYPE_WPA2_WPA3_PSK,
    WIFI_AUTHENTICATION_TYPE_WAPI_PSK,
    WIFI_AUTHENTICATION_TYPE_OWE,
    WIFI_AUTHENTICATION_TYPE_WPA3_ENT_192,
    WIFI_AUTHENTICATION_TYPE_WPA3_EXT_PSK,
    WIFI_AUTHENTICATION_TYPE_WPA3_EXT_PSK_MIXED_MODE,
    WIFI_AUTHENTICATION_TYPE_MAX
};

struct WifiApRecord {
    char ssid[33]; // 32 bytes + null terminator
    int8_t rssi;
    int32_t channel;
    enum WifiAuthenticationType authentication_type;
};

enum WifiRadioState {
    WIFI_RADIO_STATE_OFF,
    WIFI_RADIO_STATE_ON_PENDING,
    WIFI_RADIO_STATE_ON,
    WIFI_RADIO_STATE_OFF_PENDING,
};

enum WifiStationState {
    WIFI_STATION_STATE_DISCONNECTED,
    WIFI_STATION_STATE_CONNECTION_PENDING,
    WIFI_STATION_STATE_CONNECTED
};

enum WifiAccessPointState {
    WIFI_ACCESS_POINT_STATE_STARTED,
    WIFI_ACCESS_POINT_STATE_STOPPED,
};

enum WifiEventType {
    /** Radio state changed */
    WIFI_EVENT_TYPE_RADIO_STATE_CHANGED,
    /** WifiStationState changed */
    WIFI_EVENT_TYPE_STATION_STATE_CHANGED,
    /** The result of a connection attempt of the station changed (see WifiStationConnectionError) */
    WIFI_EVENT_TYPE_STATION_CONNECTION_RESULT,
    /** WifiAccessPointState changed */
    WIFI_EVENT_TYPE_ACCESS_POINT_STATE_CHANGED,
    /** Started scanning for access points */
    WIFI_EVENT_TYPE_SCAN_STARTED,
    /** Finished scanning for access points */
    WIFI_EVENT_TYPE_SCAN_FINISHED,
};

/** The settings of the access point of the device. */
struct WifiAccessPointConfig {
    /** Required. 1 to 32 bytes, null-terminated. */
    char ssid[33];
    /** An empty password makes an open network. Otherwise it needs 8 to 63 characters (WPA2-PSK). */
    char password[64];
    /** The Wi-Fi channel from 1 to 13. 0 means the default (1). */
    uint8_t channel;
    /** The number of devices that can connect. 0 means the default (4). The limit depends on the platform: 15 on the ESP32 family, 4 on the ESP32-C2. */
    uint8_t max_connections;
};

enum WifiStationConnectionError {
    WIFI_STATION_CONNECTION_ERROR_NONE,
    /** Wrong password */
    WIFI_STATION_CONNECTION_ERROR_WRONG_CREDENTIALS,
    /** Failed to connect in a timely manner */
    WIFI_STATION_CONNECTION_ERROR_TIMEOUT,
    /** SSID not found */
    WIFI_STATION_CONNECTION_ERROR_TARGET_NOT_FOUND,
};

struct WifiEvent {
    enum WifiEventType type;
    union {
        enum WifiRadioState radio_state;
        enum WifiStationState station_state;
        enum WifiAccessPointState access_point_state;
        enum WifiStationConnectionError connection_error;
    };
};

/** A queue depth that suits most subscribers of wifi_event_channel() */
#define WIFI_EVENT_QUEUE_CAPACITY 4

struct WifiApi {
    /**
     * Turn the radio on. Unlike start_device()/stop_device() (which only allocate/free the
     * driver's bookkeeping, so event subscribers can stay subscribed across radio toggles),
     * this is what actually brings the hardware up.
     * Don't call it from a callback of wifi_event_channel(): events are sent while the radio changes.
     * @param[in] device the wifi device
     * @return ERROR_NONE on success, or if the radio is already on
     */
    error_t (*set_radio_on)(struct Device* device);

    /**
     * Turn the radio off. See set_radio_on().
     * @param[in] device the wifi device
     * @return ERROR_NONE on success, or if the radio is already off
     */
    error_t (*set_radio_off)(struct Device* device);

    /**
     * Get the radio state of the device.
     * @param[in] device the wifi device
     * @param[out] state the radio state
     * @return ERROR_NONE on success
     */
    error_t (*get_radio_state)(struct Device* device, enum WifiRadioState* state);

    /**
     * Get the station state of the device.
     * @param[in] device the wifi device
     * @param[out] state the station state
     * @return ERROR_NONE on success
     */
    error_t (*get_station_state)(struct Device* device, enum WifiStationState* state);

    /**
     * Get the access point state of the device.
     * @param[in] device the wifi device
     * @param[out] state the access point state
     * @return ERROR_NONE on success
     */
    error_t (*get_access_point_state)(struct Device* device, enum WifiAccessPointState* state);

    /**
     * Check if the device is currently scanning for access points.
     * @param[in] device the wifi device
     * @return true when scanning
     */
    bool (*is_scanning)(struct Device* device);

    /**
     * Start a scan for access points.
     * @param[in] device the wifi device
     * @return ERROR_NONE on success
     */
    error_t (*scan)(struct Device* device);

    /**
     * Get the scan results of the device.
     * @param[in] device the wifi device
     * @param[out] results the buffer to store the scan results
     * @param[in, out] num_results the number of scan results: it's first used as input to determine the size of the buffer, and then as output to get the actual number of results
     * @return ERROR_NONE on success
     */
    error_t (*get_scan_results)(struct Device* device, struct WifiApRecord* results, size_t* num_results);

    /**
     * Get the IPv4 address of the device.
     * @param[in] device the device
     * @param[out] ipv4 the buffer to store the IPv4 address (must be at least 16 bytes, will be null-terminated)
     * @return ERROR_NONE on success
     */
    error_t (*station_get_ipv4_address)(struct Device* device, char* ipv4);

    /**
     * Get the SSID of the access point the device is currently connected to.
     * @param[in] device the wifi device
     * @param[out] ssid the buffer to store the SSID (must be at least 33 bytes, will be null-terminated)
     * @return ERROR_NONE on success
     */
    error_t (*station_get_target_ssid)(struct Device* device, char* ssid);

    /**
     * Connect to an access point.
     * @param[in] device the wifi device
     * @param[in] ssid the SSID of the access point
     * @param[in] password the password of the access point
     * @param[in] channel the Wi-Fi channel to connect to (0 means "any" / no preference)
     * @return ERROR_NONE on success
     */
    error_t (*station_connect)(struct Device* device, const char* ssid, const char* password, int32_t channel);

    /**
     * Disconnect from the current access point.
     * @param[in] device the wifi device
     * @return ERROR_NONE on success
     */
    error_t (*station_disconnect)(struct Device* device);

    /**
     * Get the RSSI of the current access point.
     * @param[in] device the wifi device
     * @param[out] rssi the buffer to store the RSSI
     * @return ERROR_NONE on success
     */
    error_t (*station_get_rssi)(struct Device* device, int32_t* rssi);

    /**
     * Get this device's co-processor firmware update interface, if it has one.
     * @param[in] device the wifi device
     * @param[out] ops filled in with the FirmwareOps vtable and its ctx, if supported
     * @return ERROR_NONE on success, ERROR_NOT_SUPPORTED if this device has no updatable
     * co-processor (ops is left untouched in that case)
     */
    error_t (*get_firmware_ops)(struct Device* device, const struct FirmwareOps** ops, void** ctx);

    /**
     * Start the access point. It works independently of the radio and the station: the station may be on or off.
     * Optional: NULL when the device has no access point mode.
     * Fires WIFI_EVENT_TYPE_ACCESS_POINT_STATE_CHANGED.
     * @param[in] device the wifi device
     * @param[in] config the access point settings
     * @retval ERROR_NONE on success
     * @retval ERROR_INVALID_ARGUMENT the SSID is empty or too long, the password is not empty and not 8 to 63 characters, the channel is above 13, or max_connections is above the limit of the platform
     * @retval ERROR_INVALID_STATE the access point is started already. Stop it first
     * @retval ERROR_RESOURCE the access point could not be started
     */
    error_t (*access_point_start)(struct Device* device, const struct WifiAccessPointConfig* config);

    /**
     * Stop the access point.
     * Optional: NULL when the device has no access point mode.
     * Fires WIFI_EVENT_TYPE_ACCESS_POINT_STATE_CHANGED.
     * @param[in] device the wifi device
     * @return ERROR_NONE on success, or if the access point is stopped already
     */
    error_t (*access_point_stop)(struct Device* device);

    /**
     * Get the IPv4 address of the device on its access point network.
     * Optional: NULL when the device has no access point mode.
     * @param[in] device the wifi device
     * @param[out] ipv4 the buffer to store the IPv4 address (must be at least 16 bytes, will be null-terminated)
     * @retval ERROR_NONE on success
     * @retval ERROR_INVALID_STATE the access point is stopped
     */
    error_t (*access_point_get_ipv4_address)(struct Device* device, char* ipv4);
};

extern const struct DeviceType WIFI_TYPE;

/** Turn the radio on. See WifiApi::set_radio_on(). Requires the device to be started (device_start()). */
error_t wifi_set_radio_on(struct Device* device);
/** Turn the radio off. See WifiApi::set_radio_off(). Requires the device to be started (device_start()). */
error_t wifi_set_radio_off(struct Device* device);

error_t wifi_get_radio_state(struct Device* device, enum WifiRadioState* state);
error_t wifi_get_station_state(struct Device* device, enum WifiStationState* state);
error_t wifi_get_access_point_state(struct Device* device, enum WifiAccessPointState* state);
bool wifi_is_scanning(struct Device* device);
error_t wifi_scan(struct Device* device);
error_t wifi_get_scan_results(struct Device* device, struct WifiApRecord* results, size_t* num_results);
error_t wifi_station_get_ipv4_address(struct Device* device, char* ipv4);
error_t wifi_station_get_target_ssid(struct Device* device, char* ssid);
error_t wifi_station_connect(struct Device* device, const char* ssid, const char* password, int32_t channel);
error_t wifi_station_disconnect(struct Device* device);
error_t wifi_station_get_rssi(struct Device* device, int32_t* rssi);

/**
 * Start the access point, with or without the station. See WifiApi::access_point_start().
 * @retval ERROR_NOT_SUPPORTED the device has no access point mode
 */
error_t wifi_access_point_start(struct Device* device, const struct WifiAccessPointConfig* config);

/**
 * Stop the access point. See WifiApi::access_point_stop().
 * @retval ERROR_NOT_SUPPORTED the device has no access point mode
 */
error_t wifi_access_point_stop(struct Device* device);

/**
 * Get the IPv4 address on the access point network. See WifiApi::access_point_get_ipv4_address().
 * @retval ERROR_NOT_SUPPORTED the device has no access point mode
 */
error_t wifi_access_point_get_ipv4_address(struct Device* device, char* ipv4);

/**
 * The channel of the events of all Wi-Fi devices, with the device as source and a WifiEvent as data.
 * A subscription stays while the device or its radio stops and starts.
 * Callbacks run on the task of the driver, so they must not block or call the device.
 */
struct EventChannel* wifi_event_channel(void);

/**
 * For drivers: emits an event.
 * @param[in] device the wifi device
 * @param[in] event the event
 */
error_t wifi_event_emit(struct Device* device, const struct WifiEvent* event);

/** @deprecated Use event_subscribe_queue() with wifi_event_channel(). Fields other than `bit` are for internal use only. */
struct WifiEventSubscription {
    /** The bit of the event group that an event signals */
    uint32_t bit;

    struct {
        struct EventSubscription* subscription;
    } internal;
};

/** @deprecated Use event_subscribe_queue() with wifi_event_channel() */
__attribute__((deprecated("Use event_subscribe_queue() with wifi_event_channel()")))
error_t wifi_event_subscribe(struct Device* device, struct WifiEventSubscription* sub, struct TaskEventGroup* event_group);

/** @deprecated Use event_unsubscribe() */
__attribute__((deprecated("Use event_unsubscribe()")))
error_t wifi_event_unsubscribe(struct Device* device, struct WifiEventSubscription* sub);

/** @deprecated Use event_poll() */
__attribute__((deprecated("Use event_poll()")))
error_t wifi_event_poll(struct WifiEventSubscription* sub, struct WifiEvent* out_event);

error_t wifi_get_firmware_ops(struct Device* device, const struct FirmwareOps** ops, void** ctx);

#ifdef __cplusplus
}
#endif
