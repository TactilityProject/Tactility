#ifdef ESP_PLATFORM
#include <sdkconfig.h>
#endif

#if defined(CONFIG_SOC_WIFI_SUPPORTED) || defined(CONFIG_ESP_HOSTED_ENABLED)

#include <esp_event.h>
#include <esp_mac.h>
#include <esp_netif.h>
#include <esp_wifi.h>
#include <esp_wifi_default.h>

#include <tactility/concurrent/mutex.h>
#include <tactility/concurrent/timer.h>
#include <tactility/device.h>
#include <tactility/driver.h>
#include <tactility/drivers/esp32_wifi.h>
#include <tactility/drivers/esp32_wifi_radio.h>
#include <tactility/drivers/wifi.h>
#include <tactility/error_esp32.h>
#include <tactility/file_ops.h>
#include <tactility/log.h>
#include <tactility/time.h>

#include <tactility/Allocator.hpp>

#if defined(CONFIG_ESP_HOSTED_ENABLED)
#include <tactility/drivers/esp32_esp_hosted_ota.h>
#endif

#include "tactility/system_event.h"


#include <algorithm>
#include <cstring>
#include <mutex>
#include <new>

#define TAG "esp32_wifi"

namespace {

constexpr uint16_t WIFI_SCAN_RECORD_LIMIT = 32;

// Below this signal level the station looks for a stronger access point with the same SSID
constexpr int32_t ROAM_RSSI_THRESHOLD = -70;
// A candidate must be this much stronger than the current access point, so the station doesn't switch back and forth
constexpr int32_t ROAM_RSSI_DIFFERENCE = 8;
// Time between roaming scans while the signal stays weak
constexpr uint32_t ROAM_RETRY_INTERVAL_MS = 60000;

struct Esp32WifiCtx {
    Device* device = nullptr;

    /** Held while the radio turns on or off. Lock it before the mutex. */
    Mutex radioTransitionMutex{};
    Mutex mutex{};
    WifiRadioState radioState = WIFI_RADIO_STATE_OFF;
    WifiStationState stationState = WIFI_STATION_STATE_DISCONNECTED;
    WifiAccessPointState accessPointState = WIFI_ACCESS_POINT_STATE_STOPPED;
    bool scanning = false;
    char targetSsid[33] = {};
    /** The access point that the station is associated with, or empty */
    char associatedSsid[33] = {};
    /** Set while the disconnect that api_station_connect() requested for the previous connection is expected */
    bool replacingConnection = false;
    esp_netif_ip_info_t ipInfo{};
    wifi_ap_record_t scanResults[WIFI_SCAN_RECORD_LIMIT] = {};
    uint16_t scanResultCount = 0;

    // Roaming: a scan for the target SSID after a low signal event, and a reconnect to a stronger access point
    Timer* roamRetryTimer = nullptr;
    bool roamScanning = false;
    bool roamReconnectPending = false;
    uint8_t roamBssid[6] = {};
    uint8_t roamChannel = 0;

    esp_event_handler_instance_t wifiEventHandler = nullptr;
    esp_event_handler_instance_t ipEventHandler = nullptr;

    // Dedup for WIFI_EVENT/IP_EVENT notifications: on the esp_hosted/Wi-Fi Remote transport
    // (e.g. Tab5's P4 host + C6 co-processor), the RPC layer has been observed delivering the
    // exact same event twice in a row (same base, same event_id, same millisecond - not two
    // genuinely separate occurrences). Native WiFi doesn't exhibit this, but the handler is
    // shared, so the guard applies unconditionally; it's a no-op for well-separated real events.
    esp_event_base_t lastEventBase = nullptr;
    int32_t lastEventId = -1;
    TickType_t lastEventTick = 0;
};

#define GET_CTX(device) (static_cast<Esp32WifiCtx*>(device_get_driver_data(device)))

// Shared radio ownership state for esp32_wifi_radio_acquire()/release() (see esp32_wifi_radio.h).
// Station mode and access point mode (this driver) and ESP-NOW acquire/release their own
// mode bit rather than calling esp_wifi_init()/deinit() directly, so neither tears down the radio
// out from under the other.
Mutex g_radioMutex{};
int g_radioOwnerCount = 0;
wifi_mode_t g_radioMode = WIFI_MODE_NULL;
// Owners per mode bit, as several owners can share one: a bit leaves the mode when its last owner released
int g_staOwnerCount = 0;
int g_apOwnerCount = 0;
// The netifs are created before the radio starts for the first time, so they always handle the start event.
// A netif that is created after the radio started doesn't get an IP address.
// They are never destroyed: received packets that wait in a socket point to the netif, also after the radio stopped.
esp_netif_t* g_staNetif = nullptr;
esp_netif_t* g_apNetif = nullptr;

// Netifs that were started and not stopped or destroyed since
std::mutex g_startedNetifMutex;
const void* g_startedNetifs[4] = {};

bool mark_netif_started(const void* netif) {
    std::lock_guard<std::mutex> lock(g_startedNetifMutex);
    const void** free_slot = nullptr;
    for (auto& slot : g_startedNetifs) {
        if (slot == netif) {
            return false;
        }
        if (slot == nullptr && free_slot == nullptr) {
            free_slot = &slot;
        }
    }
    if (free_slot != nullptr) {
        *free_slot = netif;
    }
    return true;
}

void mark_netif_stopped(const void* netif) {
    std::lock_guard<std::mutex> lock(g_startedNetifMutex);
    for (auto& slot : g_startedNetifs) {
        if (slot == netif) {
            slot = nullptr;
        }
    }
}

// Called before the radio stops, because lwip sends packets for as long as the netif is up
void stop_netif(esp_netif_t* netif) {
    esp_netif_action_stop(netif, nullptr, 0, nullptr);
}

int& modeOwnerCount(wifi_mode_t mode_bit) {
    return mode_bit == WIFI_MODE_AP ? g_apOwnerCount : g_staOwnerCount;
}

WifiAuthenticationType to_wifi_authentication_type(wifi_auth_mode_t mode) {
    switch (mode) {
        case WIFI_AUTH_OPEN: return WIFI_AUTHENTICATION_TYPE_OPEN;
        case WIFI_AUTH_WEP: return WIFI_AUTHENTICATION_TYPE_WEP;
        case WIFI_AUTH_WPA_PSK: return WIFI_AUTHENTICATION_TYPE_WPA_PSK;
        case WIFI_AUTH_WPA2_PSK: return WIFI_AUTHENTICATION_TYPE_WPA2_PSK;
        case WIFI_AUTH_WPA_WPA2_PSK: return WIFI_AUTHENTICATION_TYPE_WPA_WPA2_PSK;
        case WIFI_AUTH_WPA2_ENTERPRISE: return WIFI_AUTHENTICATION_TYPE_WPA2_ENTERPRISE;
        case WIFI_AUTH_WPA3_PSK: return WIFI_AUTHENTICATION_TYPE_WPA3_PSK;
        case WIFI_AUTH_WPA2_WPA3_PSK: return WIFI_AUTHENTICATION_TYPE_WPA2_WPA3_PSK;
        case WIFI_AUTH_WAPI_PSK: return WIFI_AUTHENTICATION_TYPE_WAPI_PSK;
        case WIFI_AUTH_OWE: return WIFI_AUTHENTICATION_TYPE_OWE;
        case WIFI_AUTH_WPA3_ENT_192: return WIFI_AUTHENTICATION_TYPE_WPA3_ENT_192;
        default: return WIFI_AUTHENTICATION_TYPE_OPEN;
    }
}

WifiStationConnectionError to_connection_error(uint8_t reason) {
    switch (reason) {
        case WIFI_REASON_MIC_FAILURE:
        case WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT:
        case WIFI_REASON_802_1X_AUTH_FAILED:
        case WIFI_REASON_AUTH_FAIL:
        case WIFI_REASON_HANDSHAKE_TIMEOUT:
        // The access point needs a password while none was given, or the other way around
        case WIFI_REASON_NO_AP_FOUND_W_COMPATIBLE_SECURITY:
        case WIFI_REASON_NO_AP_FOUND_IN_AUTHMODE_THRESHOLD:
            return WIFI_STATION_CONNECTION_ERROR_WRONG_CREDENTIALS;
        case WIFI_REASON_NO_AP_FOUND:
        case WIFI_REASON_NO_AP_FOUND_IN_RSSI_THRESHOLD:
            return WIFI_STATION_CONNECTION_ERROR_TARGET_NOT_FOUND;
        default:
            return WIFI_STATION_CONNECTION_ERROR_TIMEOUT;
    }
}

void fire_event(Esp32WifiCtx* ctx, const WifiEvent& event) {
    wifi_event_emit(ctx->device, &event);
}

void set_radio_state(Esp32WifiCtx* ctx, WifiRadioState state) {
    mutex_lock(&ctx->mutex);
    ctx->radioState = state;
    mutex_unlock(&ctx->mutex);

    WifiEvent event = {};
    event.type = WIFI_EVENT_TYPE_RADIO_STATE_CHANGED;
    event.radio_state = state;
    fire_event(ctx, event);
}

// ---- Roaming ----

void arm_roam_threshold() {
    esp_err_t err = esp_wifi_set_rssi_threshold(ROAM_RSSI_THRESHOLD);
    if (err != ESP_OK) {
        LOG_W(TAG, "Failed to set the roaming RSSI threshold: %s", esp_err_to_name(err));
    }
}

void on_roam_retry_timer(void* context) {
    auto* ctx = static_cast<Esp32WifiCtx*>(context);
    mutex_lock(&ctx->mutex);
    bool connected = ctx->stationState == WIFI_STATION_STATE_CONNECTED;
    mutex_unlock(&ctx->mutex);
    if (connected) {
        arm_roam_threshold();
    }
}

void schedule_roam_retry(Esp32WifiCtx* ctx) {
    if (ctx->roamRetryTimer != nullptr) {
        timer_start(ctx->roamRetryTimer);
    }
}

void start_roam_scan(Esp32WifiCtx* ctx) {
    mutex_lock(&ctx->mutex);
    bool can_scan = ctx->stationState == WIFI_STATION_STATE_CONNECTED && !ctx->scanning && !ctx->roamScanning;
    if (can_scan) {
        ctx->roamScanning = true;
    }
    mutex_unlock(&ctx->mutex);
    if (!can_scan) {
        return;
    }

    wifi_scan_config_t scan_config {};
    scan_config.ssid = reinterpret_cast<uint8_t*>(ctx->targetSsid);
    esp_err_t err = esp_wifi_scan_start(&scan_config, false);
    if (err != ESP_OK) {
        LOG_W(TAG, "Failed to start roaming scan: %s", esp_err_to_name(err));
        mutex_lock(&ctx->mutex);
        ctx->roamScanning = false;
        mutex_unlock(&ctx->mutex);
        schedule_roam_retry(ctx);
    }
}

void on_roam_scan_done(Esp32WifiCtx* ctx) {
    wifi_ap_record_t current {};
    bool has_current = esp_wifi_sta_get_ap_info(&current) == ESP_OK;

    // One record at a time, so no buffer is needed for the scan results
    wifi_ap_record_t best {};
    bool has_best = false;
    wifi_ap_record_t record;
    while (esp_wifi_scan_get_ap_record(&record) == ESP_OK) {
        bool is_current = has_current && memcmp(record.bssid, current.bssid, sizeof(record.bssid)) == 0;
        if (!is_current && (!has_best || record.rssi > best.rssi)) {
            best = record;
            has_best = true;
        }
    }
    esp_wifi_clear_ap_list();

    if (!has_current || !has_best || best.rssi < current.rssi + ROAM_RSSI_DIFFERENCE) {
        schedule_roam_retry(ctx);
        return;
    }

    LOG_I(TAG, "Roaming from " MACSTR " (%d dBm) to " MACSTR " (%d dBm) on channel %d",
        MAC2STR(current.bssid), current.rssi, MAC2STR(best.bssid), best.rssi, best.primary);
    mutex_lock(&ctx->mutex);
    memcpy(ctx->roamBssid, best.bssid, sizeof(ctx->roamBssid));
    ctx->roamChannel = best.primary;
    ctx->roamReconnectPending = true;
    mutex_unlock(&ctx->mutex);
    if (esp_wifi_disconnect() != ESP_OK) {
        mutex_lock(&ctx->mutex);
        ctx->roamReconnectPending = false;
        mutex_unlock(&ctx->mutex);
        schedule_roam_retry(ctx);
    }
}

// Connects to the access point that roaming selected. Returns false when the connection couldn't be started.
bool roam_reconnect(Esp32WifiCtx* ctx) {
    wifi_config_t config {};
    if (esp_wifi_get_config(WIFI_IF_STA, &config) != ESP_OK) {
        return false;
    }
    mutex_lock(&ctx->mutex);
    memcpy(config.sta.bssid, ctx->roamBssid, sizeof(config.sta.bssid));
    config.sta.channel = ctx->roamChannel;
    mutex_unlock(&ctx->mutex);
    config.sta.bssid_set = true;
    return esp_wifi_set_config(WIFI_IF_STA, &config) == ESP_OK && esp_wifi_connect() == ESP_OK;
}

// ---- ESP-IDF event handling (runs on the esp_event task) ----

/**
 * Whether a disconnect ended the connection that the pending one replaces, instead of the pending one.
 * Requires the mutex.
 */
bool is_replaced_connection(const Esp32WifiCtx* ctx, const wifi_event_sta_disconnected_t* disconnected) {
    if (ctx->stationState != WIFI_STATION_STATE_CONNECTION_PENDING || disconnected == nullptr) {
        return false;
    }
    const size_t length = strlen(ctx->targetSsid);
    const bool is_target = disconnected->ssid_len == length && memcmp(disconnected->ssid, ctx->targetSsid, length) == 0;
    // The station sends one of these reasons when it leaves, depending on how far the connection got
    const bool is_leaving = disconnected->reason == WIFI_REASON_ASSOC_LEAVE ||
        disconnected->reason == WIFI_REASON_AUTH_LEAVE ||
        disconnected->reason == WIFI_REASON_STA_LEAVING;
    return (disconnected->ssid_len > 0 && !is_target) || (ctx->replacingConnection && is_leaving);
}

void on_wifi_or_ip_event(void* arg, esp_event_base_t event_base, int32_t event_id, void* event_data) {
    auto* ctx = static_cast<Esp32WifiCtx*>(arg);

    // See Esp32WifiCtx::lastEventBase/lastEventId/lastEventTick - collapse an immediate duplicate
    // delivery of the same event (observed on the esp_hosted/Wi-Fi Remote transport) into one.
    constexpr uint32_t DEDUP_WINDOW_MS = 50; // well under any real re-occurrence of the same event
    TickType_t now = get_ticks();
    bool is_duplicate = event_base == ctx->lastEventBase && event_id == ctx->lastEventId &&
        (now - ctx->lastEventTick) <= millis_to_ticks(DEDUP_WINDOW_MS);
    ctx->lastEventBase = event_base;
    ctx->lastEventId = event_id;
    ctx->lastEventTick = now;
    if (is_duplicate) {
        LOG_D(TAG, "Ignoring duplicate WiFi event %d", (int)event_id);
        return;
    }

    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED) {
        if (event_data != nullptr) {
            const auto* disconnected = static_cast<wifi_event_sta_disconnected_t*>(event_data);
            LOG_W(TAG, "Disconnected from '%.*s', reason %d", static_cast<int>(disconnected->ssid_len), disconnected->ssid, static_cast<int>(disconnected->reason));
        }

        mutex_lock(&ctx->mutex);
        bool roam_reconnect_pending = ctx->roamReconnectPending;
        ctx->roamReconnectPending = false;
        mutex_unlock(&ctx->mutex);
        // A disconnect for roaming is reported as a pending connection, so subscribers don't see the station drop
        if (roam_reconnect_pending && roam_reconnect(ctx)) {
            mutex_lock(&ctx->mutex);
            ctx->stationState = WIFI_STATION_STATE_CONNECTION_PENDING;
            mutex_unlock(&ctx->mutex);
            WifiEvent state_event = {};
            state_event.type = WIFI_EVENT_TYPE_STATION_STATE_CHANGED;
            state_event.station_state = WIFI_STATION_STATE_CONNECTION_PENDING;
            fire_event(ctx, state_event);
            return;
        }

        mutex_lock(&ctx->mutex);
        const bool is_replaced = is_replaced_connection(ctx, static_cast<wifi_event_sta_disconnected_t*>(event_data));
        const bool was_pending = ctx->stationState == WIFI_STATION_STATE_CONNECTION_PENDING;
        if (!is_replaced) {
            ctx->stationState = WIFI_STATION_STATE_DISCONNECTED;
        }
        ctx->replacingConnection = false;
        ctx->associatedSsid[0] = '\0';
        memset(&ctx->ipInfo, 0, sizeof(ctx->ipInfo));
        mutex_unlock(&ctx->mutex);

        WifiEvent state_event = {};
        state_event.type = WIFI_EVENT_TYPE_STATION_STATE_CHANGED;
        state_event.station_state = WIFI_STATION_STATE_DISCONNECTED;
        fire_event(ctx, state_event);

        if (is_replaced) {
            state_event.station_state = WIFI_STATION_STATE_CONNECTION_PENDING;
            fire_event(ctx, state_event);
        } else if (was_pending) {
            WifiEvent result_event = {};
            result_event.type = WIFI_EVENT_TYPE_STATION_CONNECTION_RESULT;
            const auto* disconnected = static_cast<wifi_event_sta_disconnected_t*>(event_data);
            result_event.connection_error = disconnected != nullptr ? to_connection_error(disconnected->reason) : WIFI_STATION_CONNECTION_ERROR_TIMEOUT;
            fire_event(ctx, result_event);
            NetworkDisconnectedEvent disconnected_event = {
                .device = ctx->device
            };
            system_event_emit(KERNEL_EVENT_NETWORK_DISCONNECTED, &disconnected_event, sizeof(disconnected_event));
        }
    } else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_CONNECTED) {
        if (event_data != nullptr) {
            const auto* connected = static_cast<wifi_event_sta_connected_t*>(event_data);
            LOG_I(TAG, "Associated with '%.*s' on channel %d, auth mode %d", static_cast<int>(connected->ssid_len), connected->ssid, static_cast<int>(connected->channel), static_cast<int>(connected->authmode));
            mutex_lock(&ctx->mutex);
            const size_t length = std::min<size_t>(connected->ssid_len, sizeof(ctx->associatedSsid) - 1);
            memcpy(ctx->associatedSsid, connected->ssid, length);
            ctx->associatedSsid[length] = '\0';
            mutex_unlock(&ctx->mutex);
        }
    } else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_BSS_RSSI_LOW) {
        start_roam_scan(ctx);
    } else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        auto* got_ip = static_cast<ip_event_got_ip_t*>(event_data);

        mutex_lock(&ctx->mutex);
        if (ctx->associatedSsid[0] != '\0' && strcmp(ctx->associatedSsid, ctx->targetSsid) != 0) {
            // The address is for a connection that is being replaced
            mutex_unlock(&ctx->mutex);
            return;
        }
        ctx->ipInfo = got_ip->ip_info;
        ctx->stationState = WIFI_STATION_STATE_CONNECTED;
        ctx->replacingConnection = false;
        mutex_unlock(&ctx->mutex);

        WifiEvent state_event = {};
        state_event.type = WIFI_EVENT_TYPE_STATION_STATE_CHANGED;
        state_event.station_state = WIFI_STATION_STATE_CONNECTED;
        fire_event(ctx, state_event);

        WifiEvent result_event = {};
        result_event.type = WIFI_EVENT_TYPE_STATION_CONNECTION_RESULT;
        result_event.connection_error = WIFI_STATION_CONNECTION_ERROR_NONE;
        fire_event(ctx, result_event);

        NetworkConnectedEvent connected_event = {
            .device = ctx->device,
            .ipv4_addr = ctx->ipInfo.ip.addr,
            .gateway = ctx->ipInfo.gw.addr,
        };
        system_event_emit(KERNEL_EVENT_NETWORK_CONNECTED, &connected_event, sizeof(connected_event));

        arm_roam_threshold();
    } else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_SCAN_DONE) {
        mutex_lock(&ctx->mutex);
        bool roam_scan = ctx->roamScanning;
        ctx->roamScanning = false;
        mutex_unlock(&ctx->mutex);
        if (roam_scan) {
            on_roam_scan_done(ctx);
            return;
        }

        mutex_lock(&ctx->mutex);
        ctx->scanning = false;
        uint16_t count = WIFI_SCAN_RECORD_LIMIT;
        esp_err_t err = esp_wifi_scan_get_ap_records(&count, ctx->scanResults);
        ctx->scanResultCount = (err == ESP_OK) ? count : 0;
        mutex_unlock(&ctx->mutex);

        WifiEvent event = {};
        event.type = WIFI_EVENT_TYPE_SCAN_FINISHED;
        fire_event(ctx, event);
    }
}

// ---- Work, always run inline on the caller (see note at the top) ----

error_t bring_up_wifi(Esp32WifiCtx* ctx) {
    // Warning: this is the memory-intensive operation. It uses over 100kB of
    // RAM with default settings. It also creates the station netif.
    if (!esp32_wifi_radio_acquire(WIFI_MODE_STA)) {
        LOG_E(TAG, "Failed to acquire WiFi radio for station mode");
        return ERROR_RESOURCE;
    }

    esp_wifi_set_storage(WIFI_STORAGE_RAM);

    esp_err_t err = esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID, &on_wifi_or_ip_event, ctx, &ctx->wifiEventHandler);
    if (err != ESP_OK) {
        LOG_E(TAG, "Failed to register WIFI_EVENT handler: %s", esp_err_to_name(err));
        esp32_wifi_radio_release(WIFI_MODE_STA);
        return esp_err_to_error(err);
    }

    err = esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP, &on_wifi_or_ip_event, ctx, &ctx->ipEventHandler);
    if (err != ESP_OK) {
        LOG_E(TAG, "Failed to register IP_EVENT handler: %s", esp_err_to_name(err));
        esp_event_handler_instance_unregister(WIFI_EVENT, ESP_EVENT_ANY_ID, ctx->wifiEventHandler);
        ctx->wifiEventHandler = nullptr;
        esp32_wifi_radio_release(WIFI_MODE_STA);
        return esp_err_to_error(err);
    }

    ctx->roamRetryTimer = timer_alloc(TIMER_TYPE_ONCE, millis_to_ticks(ROAM_RETRY_INTERVAL_MS), on_roam_retry_timer, ctx);
    if (ctx->roamRetryTimer == nullptr) {
        LOG_W(TAG, "Failed to allocate the roaming timer");
    }

    return ERROR_NONE;
}

void bring_down_wifi(Esp32WifiCtx* ctx) {
    mutex_lock(&ctx->mutex);
    bool was_connected = ctx->stationState != WIFI_STATION_STATE_DISCONNECTED;
    bool was_scanning = ctx->scanning || ctx->roamScanning;
    ctx->scanning = false;
    ctx->roamScanning = false;
    ctx->roamReconnectPending = false;
    mutex_unlock(&ctx->mutex);

    if (was_scanning) {
        esp_wifi_scan_stop();
    }
    if (was_connected) {
        esp_wifi_disconnect();
    }

    if (ctx->wifiEventHandler != nullptr) {
        esp_event_handler_instance_unregister(WIFI_EVENT, ESP_EVENT_ANY_ID, ctx->wifiEventHandler);
        ctx->wifiEventHandler = nullptr;
    }
    if (ctx->ipEventHandler != nullptr) {
        esp_event_handler_instance_unregister(IP_EVENT, IP_EVENT_STA_GOT_IP, ctx->ipEventHandler);
        ctx->ipEventHandler = nullptr;
    }

    if (ctx->roamRetryTimer != nullptr) {
        timer_stop(ctx->roamRetryTimer);
        timer_free(ctx->roamRetryTimer);
        ctx->roamRetryTimer = nullptr;
    }

    // The station netif is destroyed with the last station owner of the radio
    esp32_wifi_radio_release(WIFI_MODE_STA);

    // The event handler has reported the disconnect already when its event came before the handler was removed
    mutex_lock(&ctx->mutex);
    const WifiStationState station_state = ctx->stationState;
    ctx->stationState = WIFI_STATION_STATE_DISCONNECTED;
    ctx->replacingConnection = false;
    ctx->associatedSsid[0] = '\0';
    memset(&ctx->ipInfo, 0, sizeof(ctx->ipInfo));
    mutex_unlock(&ctx->mutex);

    if (station_state != WIFI_STATION_STATE_DISCONNECTED) {
        WifiEvent state_event = {};
        state_event.type = WIFI_EVENT_TYPE_STATION_STATE_CHANGED;
        state_event.station_state = WIFI_STATION_STATE_DISCONNECTED;
        fire_event(ctx, state_event);
    }
    if (station_state == WIFI_STATION_STATE_CONNECTION_PENDING) {
        WifiEvent result_event = {};
        result_event.type = WIFI_EVENT_TYPE_STATION_CONNECTION_RESULT;
        result_event.connection_error = WIFI_STATION_CONNECTION_ERROR_TIMEOUT;
        fire_event(ctx, result_event);
    }
}

/** Returns when the radio is in the requested state, also when another task is changing it already */
error_t set_radio_on(Esp32WifiCtx* ctx, bool on) {
    mutex_lock(&ctx->radioTransitionMutex);
    // Only changes while the transition mutex is held
    const bool is_on = ctx->radioState == WIFI_RADIO_STATE_ON;
    error_t error = ERROR_NONE;
    if (on && !is_on) {
        set_radio_state(ctx, WIFI_RADIO_STATE_ON_PENDING);
        error = bring_up_wifi(ctx);
        set_radio_state(ctx, error == ERROR_NONE ? WIFI_RADIO_STATE_ON : WIFI_RADIO_STATE_OFF);
        if (error == ERROR_NONE) {
            LOG_I(TAG, "WiFi radio on");
        }
    } else if (!on && is_on) {
        set_radio_state(ctx, WIFI_RADIO_STATE_OFF_PENDING);
        bring_down_wifi(ctx);
        set_radio_state(ctx, WIFI_RADIO_STATE_OFF);
        LOG_I(TAG, "WiFi radio off");
    }
    mutex_unlock(&ctx->radioTransitionMutex);
    return error;
}

// ---- WifiApi ----

error_t api_get_radio_state(Device* device, WifiRadioState* state) {
    auto* ctx = GET_CTX(device);
    if (ctx == nullptr || state == nullptr) return ERROR_INVALID_ARGUMENT;
    mutex_lock(&ctx->mutex);
    *state = ctx->radioState;
    mutex_unlock(&ctx->mutex);
    return ERROR_NONE;
}

error_t api_get_station_state(Device* device, WifiStationState* state) {
    auto* ctx = GET_CTX(device);
    if (ctx == nullptr || state == nullptr) return ERROR_INVALID_ARGUMENT;
    mutex_lock(&ctx->mutex);
    *state = ctx->stationState;
    mutex_unlock(&ctx->mutex);
    return ERROR_NONE;
}

error_t api_get_access_point_state(Device* device, WifiAccessPointState* state) {
    auto* ctx = GET_CTX(device);
    if (ctx == nullptr || state == nullptr) return ERROR_INVALID_ARGUMENT;
    mutex_lock(&ctx->mutex);
    *state = ctx->accessPointState;
    mutex_unlock(&ctx->mutex);
    return ERROR_NONE;
}

bool api_is_scanning(Device* device) {
    auto* ctx = GET_CTX(device);
    if (ctx == nullptr) return false;
    mutex_lock(&ctx->mutex);
    bool scanning = ctx->scanning;
    mutex_unlock(&ctx->mutex);
    return scanning;
}

error_t api_scan(Device* device) {
    auto* ctx = GET_CTX(device);
    if (ctx == nullptr) return ERROR_INVALID_STATE;

    mutex_lock(&ctx->mutex);
    if (ctx->radioState != WIFI_RADIO_STATE_ON || ctx->scanning || ctx->roamScanning) {
        mutex_unlock(&ctx->mutex);
        return ERROR_INVALID_STATE;
    }
    mutex_unlock(&ctx->mutex);

    esp_err_t err = esp_wifi_scan_start(nullptr, false);
    if (err != ESP_OK) {
        return esp_err_to_error(err);
    }

    mutex_lock(&ctx->mutex);
    ctx->scanning = true;
    mutex_unlock(&ctx->mutex);

    WifiEvent event = {};
    event.type = WIFI_EVENT_TYPE_SCAN_STARTED;
    fire_event(ctx, event);
    return ERROR_NONE;
}

error_t api_get_scan_results(Device* device, WifiApRecord* results, size_t* num_results) {
    auto* ctx = GET_CTX(device);
    if (ctx == nullptr || results == nullptr || num_results == nullptr) return ERROR_INVALID_ARGUMENT;

    mutex_lock(&ctx->mutex);
    size_t count = std::min<size_t>(*num_results, ctx->scanResultCount);
    for (size_t i = 0; i < count; i++) {
        const wifi_ap_record_t& src = ctx->scanResults[i];
        WifiApRecord& dst = results[i];
        memset(dst.ssid, 0, sizeof(dst.ssid));
        memcpy(dst.ssid, src.ssid, std::min(sizeof(dst.ssid) - 1, sizeof(src.ssid)));
        dst.rssi = src.rssi;
        dst.channel = src.primary;
        dst.authentication_type = to_wifi_authentication_type(src.authmode);
    }
    *num_results = count;
    mutex_unlock(&ctx->mutex);
    return ERROR_NONE;
}

error_t api_station_get_ipv4_address(Device* device, char* ipv4) {
    auto* ctx = GET_CTX(device);
    if (ctx == nullptr || ipv4 == nullptr) return ERROR_INVALID_ARGUMENT;
    mutex_lock(&ctx->mutex);
    esp_ip4addr_ntoa(&ctx->ipInfo.ip, ipv4, 16);
    mutex_unlock(&ctx->mutex);
    return ERROR_NONE;
}

error_t api_station_get_target_ssid(Device* device, char* ssid) {
    auto* ctx = GET_CTX(device);
    if (ctx == nullptr || ssid == nullptr) return ERROR_INVALID_ARGUMENT;
    mutex_lock(&ctx->mutex);
    constexpr size_t ssid_buffer_size = sizeof(ctx->targetSsid);
    strncpy(ssid, ctx->targetSsid, ssid_buffer_size);
    mutex_unlock(&ctx->mutex);
    return ERROR_NONE;
}

error_t api_station_connect(Device* device, const char* ssid, const char* password, int32_t channel) {
    auto* ctx = GET_CTX(device);
    if (ctx == nullptr || ssid == nullptr) return ERROR_INVALID_ARGUMENT;

    mutex_lock(&ctx->mutex);
    if (ctx->radioState != WIFI_RADIO_STATE_ON) {
        mutex_unlock(&ctx->mutex);
        return ERROR_INVALID_STATE;
    }
    const bool was_active = ctx->stationState != WIFI_STATION_STATE_DISCONNECTED;
    ctx->roamReconnectPending = false;
    // Set before disconnecting, so the event handler can tell the disconnect of the previous connection apart
    strncpy(ctx->targetSsid, ssid, sizeof(ctx->targetSsid) - 1);
    ctx->targetSsid[sizeof(ctx->targetSsid) - 1] = '\0';
    ctx->stationState = WIFI_STATION_STATE_CONNECTION_PENDING;
    ctx->replacingConnection = was_active;
    mutex_unlock(&ctx->mutex);

    if (was_active) {
        esp_wifi_disconnect();
    }

    wifi_config_t config {};
    config.sta.channel = static_cast<uint8_t>(channel);
    config.sta.scan_method = WIFI_ALL_CHANNEL_SCAN;
    config.sta.sort_method = WIFI_CONNECT_AP_BY_SIGNAL;
    config.sta.threshold.rssi = -127;
    config.sta.pmf_cfg.capable = true;
    // The fields have no terminator when the name has 32 bytes or the key 64
    memcpy(config.sta.ssid, ssid, strnlen(ssid, sizeof(config.sta.ssid)));
    if (password != nullptr && password[0] != '\0') {
        memcpy(config.sta.password, password, strnlen(password, sizeof(config.sta.password)));
        config.sta.threshold.authmode = WIFI_AUTH_WPA2_PSK;
    }

    esp_err_t err = esp_wifi_set_config(WIFI_IF_STA, &config);
    if (err == ESP_OK) {
        err = esp_wifi_connect();
    }
    WifiEvent event = {};
    event.type = WIFI_EVENT_TYPE_STATION_STATE_CHANGED;
    if (err != ESP_OK) {
        mutex_lock(&ctx->mutex);
        ctx->stationState = WIFI_STATION_STATE_DISCONNECTED;
        ctx->replacingConnection = false;
        mutex_unlock(&ctx->mutex);
        if (was_active) {
            event.station_state = WIFI_STATION_STATE_DISCONNECTED;
            fire_event(ctx, event);
        }
        return esp_err_to_error(err);
    }

    event.station_state = WIFI_STATION_STATE_CONNECTION_PENDING;
    fire_event(ctx, event);
    return ERROR_NONE;
}

error_t api_station_disconnect(Device* device) {
    auto* ctx = GET_CTX(device);
    if (ctx == nullptr) return ERROR_INVALID_STATE;

    mutex_lock(&ctx->mutex);
    bool was_connected = ctx->stationState != WIFI_STATION_STATE_DISCONNECTED;
    ctx->roamReconnectPending = false;
    ctx->replacingConnection = false;
    mutex_unlock(&ctx->mutex);

    if (!was_connected) {
        return ERROR_NONE;
    }

    // The DISCONNECTED state change is published by the WIFI_EVENT handler
    // once ESP-IDF confirms the disconnect, so we don't fire it here.
    esp_err_t err = esp_wifi_disconnect();
    return err == ESP_OK ? ERROR_NONE : esp_err_to_error(err);
}

error_t api_station_get_rssi(Device* device, int32_t* rssi) {
    auto* ctx = GET_CTX(device);
    if (ctx == nullptr || rssi == nullptr) return ERROR_INVALID_ARGUMENT;

    int native_rssi = 0;
    esp_err_t err = esp_wifi_sta_get_rssi(&native_rssi);
    if (err != ESP_OK) {
        return esp_err_to_error(err);
    }
    *rssi = native_rssi;
    return ERROR_NONE;
}

constexpr auto* ACCESS_POINT_ADDRESS = "192.168.4.1";
constexpr uint8_t ACCESS_POINT_DEFAULT_CHANNEL = 1;
constexpr uint8_t ACCESS_POINT_MAX_CHANNEL = 13;
constexpr uint8_t ACCESS_POINT_DEFAULT_MAX_CONNECTIONS = 4;

void release_access_point() {
    stop_netif(g_apNetif);
    esp32_wifi_radio_release(WIFI_MODE_AP);
}

void fire_access_point_event(Esp32WifiCtx* ctx, WifiAccessPointState state) {
    WifiEvent event = {};
    event.type = WIFI_EVENT_TYPE_ACCESS_POINT_STATE_CHANGED;
    event.access_point_state = state;
    fire_event(ctx, event);
}

error_t api_access_point_start(Device* device, const WifiAccessPointConfig* config) {
    auto* ctx = GET_CTX(device);
    if (ctx == nullptr) return ERROR_INVALID_STATE;
    if (config == nullptr) return ERROR_INVALID_ARGUMENT;

    const size_t ssid_length = strnlen(config->ssid, sizeof(config->ssid));
    const size_t password_length = strnlen(config->password, sizeof(config->password));
    const bool ssid_valid = ssid_length > 0 && ssid_length < sizeof(config->ssid);
    const bool password_valid = password_length == 0 || (password_length >= 8 && password_length < sizeof(config->password));
    if (!ssid_valid || !password_valid || config->channel > ACCESS_POINT_MAX_CHANNEL || config->max_connections > ESP_WIFI_MAX_CONN_NUM) {
        return ERROR_INVALID_ARGUMENT;
    }

    mutex_lock(&ctx->mutex);
    const bool started = ctx->accessPointState == WIFI_ACCESS_POINT_STATE_STARTED;
    mutex_unlock(&ctx->mutex);
    if (started) return ERROR_INVALID_STATE;

    // The netif and its address exist before the radio starts, so that the netif handles the start event of the access point
    if (g_apNetif == nullptr) {
        g_apNetif = esp_netif_create_default_wifi_ap();
    }
    if (g_apNetif == nullptr) {
        LOG_E(TAG, "esp_netif_create_default_wifi_ap() failed");
        return ERROR_RESOURCE;
    }

    // A static address, so clients always find the access point at the same place
    esp_netif_ip_info_t ip_info {};
    ip_info.ip.addr = ESP_IP4TOADDR(192, 168, 4, 1);
    ip_info.gw.addr = ESP_IP4TOADDR(192, 168, 4, 1);
    ip_info.netmask.addr = ESP_IP4TOADDR(255, 255, 255, 0);

    const esp_err_t stop_dhcp_result = esp_netif_dhcps_stop(g_apNetif);
    const esp_err_t set_ip_result = esp_netif_set_ip_info(g_apNetif, &ip_info);
    const esp_err_t start_dhcp_result = esp_netif_dhcps_start(g_apNetif);
    if ((stop_dhcp_result != ESP_OK && stop_dhcp_result != ESP_ERR_ESP_NETIF_DHCP_ALREADY_STOPPED) ||
        set_ip_result != ESP_OK ||
        (start_dhcp_result != ESP_OK && start_dhcp_result != ESP_ERR_ESP_NETIF_DHCP_ALREADY_STARTED)) {
        LOG_E(TAG, "Failed to set up the access point network");
        return ERROR_RESOURCE;
    }

    // Acquires the shared radio, which merges into WIFI_MODE_APSTA when the station owns the radio already
    if (!esp32_wifi_radio_acquire(WIFI_MODE_AP)) {
        LOG_E(TAG, "Failed to acquire the radio for the access point");
        return ERROR_RESOURCE;
    }

    wifi_config_t wifi_config {};
    // The SSID field has no terminator for a name of 32 bytes: ssid_len gives the length
    memcpy(wifi_config.ap.ssid, config->ssid, ssid_length);
    wifi_config.ap.ssid_len = static_cast<uint8_t>(ssid_length);
    if (password_length > 0) {
        wifi_config.ap.authmode = WIFI_AUTH_WPA2_PSK;
        strncpy(reinterpret_cast<char*>(wifi_config.ap.password), config->password, sizeof(wifi_config.ap.password) - 1);
    } else {
        wifi_config.ap.authmode = WIFI_AUTH_OPEN;
    }
    wifi_config.ap.max_connection = config->max_connections != 0 ? config->max_connections : ACCESS_POINT_DEFAULT_MAX_CONNECTIONS;
    wifi_config.ap.channel = config->channel != 0 ? config->channel : ACCESS_POINT_DEFAULT_CHANNEL;

    esp_err_t err = esp_wifi_set_config(WIFI_IF_AP, &wifi_config);
    if (err != ESP_OK) {
        LOG_E(TAG, "esp_wifi_set_config(AP) failed: %s", esp_err_to_name(err));
        release_access_point();
        return ERROR_RESOURCE;
    }

    mutex_lock(&ctx->mutex);
    ctx->accessPointState = WIFI_ACCESS_POINT_STATE_STARTED;
    mutex_unlock(&ctx->mutex);
    fire_access_point_event(ctx, WIFI_ACCESS_POINT_STATE_STARTED);

    LOG_I(TAG, "Access point started: SSID '%s', channel %u, %s", config->ssid, static_cast<unsigned>(wifi_config.ap.channel), ACCESS_POINT_ADDRESS);
    return ERROR_NONE;
}

error_t api_access_point_stop(Device* device) {
    auto* ctx = GET_CTX(device);
    if (ctx == nullptr) return ERROR_INVALID_STATE;

    mutex_lock(&ctx->mutex);
    const bool started = ctx->accessPointState == WIFI_ACCESS_POINT_STATE_STARTED;
    ctx->accessPointState = WIFI_ACCESS_POINT_STATE_STOPPED;
    mutex_unlock(&ctx->mutex);
    if (!started) return ERROR_NONE;

    release_access_point();
    fire_access_point_event(ctx, WIFI_ACCESS_POINT_STATE_STOPPED);
    LOG_I(TAG, "Access point stopped");
    return ERROR_NONE;
}

error_t api_access_point_get_ipv4_address(Device* device, char* ipv4) {
    auto* ctx = GET_CTX(device);
    if (ctx == nullptr || ipv4 == nullptr) return ERROR_INVALID_ARGUMENT;

    mutex_lock(&ctx->mutex);
    const bool started = ctx->accessPointState == WIFI_ACCESS_POINT_STATE_STARTED;
    mutex_unlock(&ctx->mutex);
    if (!started) return ERROR_INVALID_STATE;

    strcpy(ipv4, ACCESS_POINT_ADDRESS);
    return ERROR_NONE;
}

error_t api_set_radio_on(Device* device) {
    auto* ctx = GET_CTX(device);
    if (ctx == nullptr) return ERROR_INVALID_STATE;
    return set_radio_on(ctx, true);
}

error_t api_set_radio_off(Device* device) {
    auto* ctx = GET_CTX(device);
    if (ctx == nullptr) return ERROR_INVALID_STATE;
    return set_radio_on(ctx, false);
}

error_t api_get_firmware_ops(Device* /*device*/, const FirmwareOps** ops, void** ctx) {
    // ops/ctx are caller-supplied output pointers, reachable from external (ELF) apps via
    // wifi_get_firmware_ops() - validate at this API boundary rather than trusting the caller.
    if (ops == nullptr || ctx == nullptr) {
        return ERROR_INVALID_ARGUMENT;
    }
#if defined(CONFIG_ESP_HOSTED_ENABLED)
    // Only meaningful on a hosted board (P4+C6/C5 etc.) - this wifi device is backed by a real
    // co-processor with its own updatable firmware there. On a native (non-hosted) chip, this
    // device's "radio" is the chip's own built-in WiFi, nothing to update via this interface.
    *ops = esp32_esp_hosted_ota_get_ops();
    *ctx = nullptr; // esp32_esp_hosted_ota's FirmwareOps functions are all singleton/global, no per-call ctx needed
    return ERROR_NONE;
#else
    return ERROR_NOT_SUPPORTED;
#endif
}

const WifiApi esp32_wifi_api = {
    .set_radio_on = api_set_radio_on,
    .set_radio_off = api_set_radio_off,
    .get_radio_state = api_get_radio_state,
    .get_station_state = api_get_station_state,
    .get_access_point_state = api_get_access_point_state,
    .is_scanning = api_is_scanning,
    .scan = api_scan,
    .get_scan_results = api_get_scan_results,
    .station_get_ipv4_address = api_station_get_ipv4_address,
    .station_get_target_ssid = api_station_get_target_ssid,
    .station_connect = api_station_connect,
    .station_disconnect = api_station_disconnect,
    .station_get_rssi = api_station_get_rssi,
    .get_firmware_ops = api_get_firmware_ops,
    .access_point_start = api_access_point_start,
    .access_point_stop = api_access_point_stop,
    .access_point_get_ipv4_address = api_access_point_get_ipv4_address
};

error_t start_device(Device* device) {
    // Prefers PSRAM/SPIRAM, falling back to internal RAM when unavailable - aborts on true OOM
    // (see OptExternalAllocator's own doc), so no null check here.
    tt::OptExternalAllocator<Esp32WifiCtx> allocator;
    auto* ctx = allocator.allocate(1);
    new (ctx) Esp32WifiCtx();

    ctx->device = device;
    mutex_construct(&ctx->radioTransitionMutex);
    mutex_construct(&ctx->mutex);
    mutex_construct(&g_radioMutex);
    device_set_driver_data(device, ctx);

    return ERROR_NONE;
}

error_t stop_device(Device* device) {
    auto* ctx = GET_CTX(device);
    if (ctx == nullptr) return ERROR_NONE;

    api_access_point_stop(device);

    if (ctx->radioState != WIFI_RADIO_STATE_OFF) {
        // Stopping the radio accesses NVS in the internal flash, which the caller's task can't do when its stack is in external RAM
        const error_t error = file_ops_run([](void* context) { set_radio_on(static_cast<Esp32WifiCtx*>(context), false); }, ctx);
        if (error != ERROR_NONE) {
            LOG_E(TAG, "Can't stop the radio on the file operations task: %s", error_to_string(error));
            return error;
        }
    }

    device_set_driver_data(device, nullptr);
    mutex_destruct(&ctx->mutex);
    mutex_destruct(&ctx->radioTransitionMutex);
    mutex_destruct(&g_radioMutex);
    ctx->~Esp32WifiCtx();
    tt::OptExternalAllocator<Esp32WifiCtx>().deallocate(ctx, 1);

    return ERROR_NONE;
}

} // namespace

extern "C" {

bool esp32_wifi_radio_acquire(wifi_mode_t mode_bit) {
    bool was_started;
    return esp32_wifi_radio_acquire_ex(mode_bit, &was_started);
}

bool esp32_wifi_radio_acquire_ex(wifi_mode_t mode_bit, bool* was_started) {
    mutex_lock(&g_radioMutex);

    bool first_owner = g_radioOwnerCount == 0;
    *was_started = !first_owner;

    // Before the radio starts, so that the netif handles the station's start event
    if (mode_bit == WIFI_MODE_STA && g_staNetif == nullptr) {
        g_staNetif = esp_netif_create_default_wifi_sta();
        if (g_staNetif == nullptr) {
            LOG_E(TAG, "esp32_wifi_radio_acquire: failed to create the station netif");
            mutex_unlock(&g_radioMutex);
            return false;
        }
    }

    if (first_owner) {
        wifi_init_config_t init_config = WIFI_INIT_CONFIG_DEFAULT();
        esp_err_t err = esp_wifi_init(&init_config);
        if (err != ESP_OK) {
            LOG_E(TAG, "esp32_wifi_radio_acquire: esp_wifi_init failed: %s", esp_err_to_name(err));
            mutex_unlock(&g_radioMutex);
            return false;
        }
    }

    auto new_mode = static_cast<wifi_mode_t>(g_radioMode | mode_bit);
    // Setting the same mode again can make the station restart, which sends another WIFI_EVENT_STA_START
    esp_err_t err = (new_mode == g_radioMode && !first_owner) ? ESP_OK : esp_wifi_set_mode(new_mode);
    if (err != ESP_OK) {
        LOG_E(TAG, "esp32_wifi_radio_acquire: esp_wifi_set_mode failed: %s", esp_err_to_name(err));
        if (first_owner) {
            esp_wifi_deinit();
        }
        mutex_unlock(&g_radioMutex);
        return false;
    }

    if (first_owner) {
        err = esp_wifi_start();
        if (err != ESP_OK) {
            LOG_E(TAG, "esp32_wifi_radio_acquire: esp_wifi_start failed: %s", esp_err_to_name(err));
            esp_wifi_set_mode(WIFI_MODE_NULL);
            esp_wifi_deinit();
            mutex_unlock(&g_radioMutex);
            return false;
        }
    }

    g_radioMode = new_mode;
    g_radioOwnerCount++;
    modeOwnerCount(mode_bit)++;
    mutex_unlock(&g_radioMutex);
    return true;
}

bool esp32_wifi_radio_is_started(void) {
    mutex_lock(&g_radioMutex);
    const bool started = g_radioOwnerCount > 0;
    mutex_unlock(&g_radioMutex);
    return started;
}

void esp32_wifi_radio_release(wifi_mode_t mode_bit) {
    mutex_lock(&g_radioMutex);

    if (g_radioOwnerCount <= 0) {
        mutex_unlock(&g_radioMutex);
        return; // Guards against a mismatched acquire/release pair.
    }

    const wifi_mode_t previous_mode = g_radioMode;
    if (--modeOwnerCount(mode_bit) <= 0) {
        modeOwnerCount(mode_bit) = 0;
        g_radioMode = static_cast<wifi_mode_t>(g_radioMode & ~mode_bit);
    }
    g_radioOwnerCount--;

    if (mode_bit == WIFI_MODE_STA && g_staOwnerCount <= 0) {
        stop_netif(g_staNetif);
    }

    if (g_radioOwnerCount <= 0) {
        esp_wifi_stop();
        esp_wifi_set_mode(WIFI_MODE_NULL);
        esp_wifi_deinit();
        g_radioOwnerCount = 0;
        g_staOwnerCount = 0;
        g_apOwnerCount = 0;
        g_radioMode = WIFI_MODE_NULL;
    } else if (g_radioMode != previous_mode) {
        esp_wifi_set_mode(g_radioMode);
    }

    mutex_unlock(&g_radioMutex);
}

// Starting a netif twice asserts in lwip, and the co-processor can send WIFI_EVENT_STA_START more than once
// (e.g. when ESP-NOW and WiFi both start the radio). These wrappers make starting a netif idempotent.
// They are linked in with -Wl,--wrap in the top-level CMakeLists.txt.
extern void __real_esp_netif_action_start(void* esp_netif, esp_event_base_t base, int32_t event_id, void* data);
extern void __real_esp_netif_action_stop(void* esp_netif, esp_event_base_t base, int32_t event_id, void* data);
extern void __real_esp_netif_destroy(esp_netif_t* esp_netif);

void __wrap_esp_netif_action_start(void* esp_netif, esp_event_base_t base, int32_t event_id, void* data) {
    if (!mark_netif_started(esp_netif)) {
        LOG_W(TAG, "Ignoring a duplicate start of a netif");
        return;
    }
    __real_esp_netif_action_start(esp_netif, base, event_id, data);
}

void __wrap_esp_netif_action_stop(void* esp_netif, esp_event_base_t base, int32_t event_id, void* data) {
    mark_netif_stopped(esp_netif);
    __real_esp_netif_action_stop(esp_netif, base, event_id, data);
}

void __wrap_esp_netif_destroy(esp_netif_t* esp_netif) {
    mark_netif_stopped(esp_netif);
    __real_esp_netif_destroy(esp_netif);
}

Driver esp32_wifi_driver = {
    .name = "esp32_wifi",
    .compatible = (const char*[]) { "espressif,esp32-wifi", nullptr },
    .start_device = start_device,
    .stop_device = stop_device,
    .probe = nullptr,
    .api = static_cast<const void*>(&esp32_wifi_api),
    .device_type = &WIFI_TYPE,
    .internal = nullptr,
};

} // extern "C"

#endif // CONFIG_SOC_WIFI_SUPPORTED or CONFIG_ESP_HOSTED_ENABLED
