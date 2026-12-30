// SPDX-License-Identifier: Apache-2.0
#include <wifi/wifi_autoconnect.h>
#include <wifi/wifi_settings.h>
#include <wifi/private/connection_failures.h>
#include <wifi/private/wifi_service.h>

#include <service/manifest.h>

#include <tactility/concurrent/task_event_group.h>
#include <tactility/concurrent/thread.h>
#include <tactility/device.h>
#include <tactility/drivers/wifi.h>
#include <tactility/log.h>
#include <tactility/memory.h>
#include <tactility/safe_mode.h>
#include <tactility/event.h>
#include <tactility/system_event.h>
#include <tactility/time.h>
#include <tactility/wifi_auto_scan.h>

#include <atomic>
#include <cstring>
#include <new>

constexpr auto* TAG = "wifi_autoconnect";
constexpr size_t SCAN_RECORD_LIMIT = 32;
constexpr size_t THREAD_STACK_SIZE = 5120;
constexpr TickType_t AUTO_SCAN_INTERVAL = pdMS_TO_TICKS(10000);
// Scan more often than AUTO_SCAN_INTERVAL in case of startup or scan lock failure
constexpr TickType_t AUTO_SCAN_POLL_INTERVAL = pdMS_TO_TICKS(2000);

// Set by wifi_autoconnect_pause_until_connected(), cleared by a connection result or the radio turning on.
// Distinct from external_scan_pause: the two must not clobber each other, otherwise a caller's explicit
// pause (e.g. AutoScanPauseGuard during a co-processor OTA) can be silently cleared by an unrelated
// connection attempt finishing.
static std::atomic<bool> pause_until_connected {false};
// Only set/cleared through wifi_auto_scan_set_paused()
static std::atomic<bool> external_scan_pause {false};

struct WifiAutoConnect {
    Device* device = nullptr;
    // All work (wifi events, periodic scans, boot) runs on this thread, so the ESP-IDF esp_event
    // task never runs any of it. Its stack is in external RAM, so file and flash access runs on the file operations task.
    Thread* thread = nullptr;
    std::atomic<bool> running {false};
    TaskEventGroup event_group {};
    EventSubscription* wifi_subscription = nullptr;
    uint32_t stop_bit = 0;
    uint32_t boot_completed_bit = 0;
    EventSubscription* boot_completed_subscription = nullptr;
    bool has_scanned = false;
    TickType_t last_scan_time = 0;
    ConnectionFailures failures;
    /** The access point of the attempt that auto-connect started, or empty when it ended */
    char attempted_ssid[33] = {};
    /** The driver reported the start of that attempt. When it reports another one, someone else replaced it. */
    bool attempt_reported = false;
    /** The settings that the failures apply to, see wifi_settings_get_access_points_revision() */
    uint32_t settings_revision = 0;
};

static bool is_radio_on(WifiAutoConnect* data) {
    WifiRadioState radio = WIFI_RADIO_STATE_OFF;
    return wifi_get_radio_state(data->device, &radio) == ERROR_NONE && radio == WIFI_RADIO_STATE_ON;
}

static bool is_station_active(WifiAutoConnect* data) {
    WifiStationState station = WIFI_STATION_STATE_DISCONNECTED;
    return wifi_get_station_state(data->device, &station) == ERROR_NONE && station != WIFI_STATION_STATE_DISCONNECTED;
}

static bool is_paused() {
    return pause_until_connected.load() || external_scan_pause.load();
}

/** Finds the access point with the least recent failures, and the strongest one of those */
static bool find_auto_connect_ap(WifiAutoConnect* data, WifiApSettings* out) {
    constexpr MemoryPolicy policy = { .required = 0, .desired = MEMORY_CAPABILITY_EXTERNAL, .alignment = alignof(WifiApRecord) };
    auto* records = static_cast<WifiApRecord*>(memory_alloc_with_policy(SCAN_RECORD_LIMIT * sizeof(WifiApRecord), &policy));
    if (records == nullptr) {
        LOG_E(TAG, "Out of memory");
        return false;
    }
    size_t count = SCAN_RECORD_LIMIT;
    if (wifi_get_scan_results(data->device, records, &count) != ERROR_NONE) {
        memory_free(records);
        return false;
    }

    const uint32_t settings_revision = wifi_settings_get_access_points_revision();
    if (settings_revision != data->settings_revision) {
        data->settings_revision = settings_revision;
        data->failures.clear();
    }

    // One file operation for all records, instead of one for every settings call
    bool found = false;
    size_t found_failure_count = 0;
    wifi_run_on_file_task([&] {
        const TickType_t now = get_ticks();
        for (size_t i = 0; i < count; i++) {
            const char* ssid = records[i].ssid;
            const size_t failure_count = data->failures.getCount(ssid, now);
            if ((found && failure_count >= found_failure_count) || !data->failures.canConnect(ssid, now) || !wifi_settings_contains(ssid)) {
                continue;
            }
            WifiApSettings settings;
            if (wifi_settings_load(ssid, &settings) != ERROR_NONE) {
                LOG_E(TAG, "Failed to load credentials for ssid %s", ssid);
            } else if (settings.auto_connect) {
                *out = settings;
                found = true;
                found_failure_count = failure_count;
            }
        }
    });
    memory_free(records);
    return found;
}

static void auto_connect(WifiAutoConnect* data) {
    // This runs on every SCAN_FINISHED, not just this service's own scans (e.g. WifiManage re-scans
    // on show), so it must honor the pauses. The radio-off check matters because a scan that was
    // already in flight can finish after the user turns the radio off.
    if (is_paused() || !is_radio_on(data)) {
        return;
    }
    // Already connected or connecting (including a manual attempt by an app): reconnecting would
    // override that attempt, or force a pointless disconnect/reconnect blip.
    if (is_station_active(data)) {
        return;
    }

    WifiApSettings target;
    if (find_auto_connect_ap(data, &target)) {
        LOG_I(TAG, "Auto-connecting to %s", target.ssid);
        strcpy(data->attempted_ssid, target.ssid);
        data->attempt_reported = false;
        error_t result = wifi_station_connect(data->device, target.ssid, target.password, target.channel);
        if (result != ERROR_NONE) {
            LOG_E(TAG, "Failed to auto-connect (%s)", error_to_string(result));
            data->attempted_ssid[0] = '\0';
            data->failures.add(target.ssid, WIFI_STATION_CONNECTION_ERROR_TIMEOUT, get_ticks());
        }
    }
}

static void scan_if_needed(WifiAutoConnect* data) {
    if (is_paused() || !is_radio_on(data) || is_station_active(data) || wifi_is_scanning(data->device)) {
        return;
    }

    TickType_t now = get_ticks();
    if (data->has_scanned && (now - data->last_scan_time) < AUTO_SCAN_INTERVAL) {
        return;
    }

    data->has_scanned = true;
    data->last_scan_time = now;
    error_t result = wifi_scan(data->device);
    if (result != ERROR_NONE) {
        LOG_I(TAG, "Can't start scan (%s)", error_to_string(result));
    }
}

static void on_connection_result(WifiAutoConnect* data, WifiStationConnectionError error) {
    char ssid[33] = {};
    if (wifi_station_get_target_ssid(data->device, ssid) != ERROR_NONE) {
        return;
    }
    if (error == WIFI_STATION_CONNECTION_ERROR_NONE) {
        data->failures.remove(ssid);
    } else if (strcmp(ssid, data->attempted_ssid) == 0) {
        // Manual attempts don't count, as they can have other credentials than the saved ones
        data->failures.add(ssid, error, get_ticks());
    }
    data->attempted_ssid[0] = '\0';
}

static void on_wifi_event(WifiAutoConnect* data, const WifiEvent& event) {
    switch (event.type) {
        case WIFI_EVENT_TYPE_RADIO_STATE_CHANGED:
            if (event.radio_state == WIFI_RADIO_STATE_ON) {
                // Resume auto-connect and scan right away
                pause_until_connected = false;
                data->has_scanned = false;
                data->failures.clear();
            }
            break;

        case WIFI_EVENT_TYPE_SCAN_FINISHED:
            auto_connect(data);
            break;

        case WIFI_EVENT_TYPE_STATION_STATE_CHANGED:
            if (event.station_state == WIFI_STATION_STATE_DISCONNECTED) {
                // Don't touch pause_until_connected here: a deliberate disconnect sets it and relies
                // on it staying set until a new connection is established.
                NetworkDisconnectedEvent disconnected_event = { .device = data->device };
                system_event_emit(KERNEL_EVENT_NETWORK_DISCONNECTED, &disconnected_event, sizeof(disconnected_event));
            } else if (event.station_state == WIFI_STATION_STATE_CONNECTION_PENDING) {
                if (data->attempt_reported) {
                    data->attempted_ssid[0] = '\0';
                }
                data->attempt_reported = true;
            }
            break;

        case WIFI_EVENT_TYPE_STATION_CONNECTION_RESULT:
            // A finished attempt (manual or automatic) ends the pause, so a failed manual attempt
            // lets auto-connect try other saved access points.
            pause_until_connected = false;
            on_connection_result(data, event.connection_error);
            break;

        default:
            break;
    }
}

static void on_boot_completed(WifiAutoConnect* data) {
    if (safe_mode_is_active()) {
        LOG_I(TAG, "Safe mode: skipping provisioning and auto-enable");
        return;
    }

    wifi_provisioning_import();

    if (wifi_settings_get_enable()) {
        LOG_I(TAG, "Auto-enabling WiFi");
        // Starting the radio reads and writes NVS, which is in flash
        error_t result = ERROR_RESOURCE;
        wifi_run_on_file_task([&] { result = wifi_set_radio_on(data->device); });
        if (result != ERROR_NONE) {
            LOG_E(TAG, "Failed to enable WiFi radio");
        }
    }
}

static int32_t thread_main(void* context) {
    auto* data = static_cast<WifiAutoConnect*>(context);
    while (data->running.load()) {
        uint32_t flags = 0;
        task_event_group_wait_any(&data->event_group, &flags, AUTO_SCAN_POLL_INTERVAL);
        if (!data->running.load()) {
            break;
        }

        if ((flags & data->boot_completed_bit) != 0) {
            on_boot_completed(data);
        }

        WifiEvent event {};
        while (data->wifi_subscription != nullptr && event_poll(data->wifi_subscription, nullptr, &event, sizeof(event), nullptr) == ERROR_NONE) {
            on_wifi_event(data, event);
        }

        scan_if_needed(data);
    }
    return 0;
}

static void on_boot_completed_event(const void*, const void*, size_t, void* context) {
    auto* data = static_cast<WifiAutoConnect*>(context);
    task_event_group_signal(&data->event_group, data->boot_completed_bit);
}

static void set_external_scan_paused(bool paused) {
    LOG_I(TAG, "set_external_scan_paused(%d)", (int)paused);
    external_scan_pause = paused;
}

static void* create_service(const ServiceManifest* /*manifest*/) {
    return new (std::nothrow) WifiAutoConnect();
}

static void destroy_service(const ServiceManifest* /*manifest*/, void* data) {
    delete static_cast<WifiAutoConnect*>(data);
}

static void release_resources(WifiAutoConnect* data) {
    if (data->boot_completed_subscription != nullptr) {
        event_unsubscribe(data->boot_completed_subscription);
        data->boot_completed_subscription = nullptr;
    }
    if (data->wifi_subscription != nullptr) {
        event_unsubscribe(data->wifi_subscription);
        data->wifi_subscription = nullptr;
    }
    task_event_group_destruct(&data->event_group);
    device_stop(data->device);
    device_put(data->device);
    data->device = nullptr;
}

static error_t on_start(ServiceInstance* /*instance*/, void* context) {
    auto* data = static_cast<WifiAutoConnect*>(context);

    wifi_auto_scan_set_paused_function(set_external_scan_paused);

    Device* device = nullptr;
    if (device_get_first_by_type(&WIFI_TYPE, &device) != ERROR_NONE) {
        LOG_W(TAG, "No WiFi device found");
        return ERROR_NONE;
    }
    if (device_start(device) != ERROR_NONE) {
        LOG_E(TAG, "Failed to start WiFi device");
        device_put(device);
        return ERROR_NONE;
    }
    data->device = device;

    task_event_group_construct(&data->event_group);
    if (task_event_group_claim_bit(&data->event_group, &data->stop_bit) != ERROR_NONE ||
        task_event_group_claim_bit(&data->event_group, &data->boot_completed_bit) != ERROR_NONE) {
        release_resources(data);
        return ERROR_RESOURCE;
    }

    if (event_subscribe_queue(wifi_event_channel(), device, &data->event_group, WIFI_EVENT_QUEUE_CAPACITY, &data->wifi_subscription) != ERROR_NONE) {
        LOG_E(TAG, "Failed to subscribe to WiFi events");
    }

    const error_t error = event_subscribe_callback(system_event_channel(KERNEL_EVENT_BOOT_COMPLETED), nullptr, on_boot_completed_event, data, &data->boot_completed_subscription);
    if (error != ERROR_NONE) {
        release_resources(data);
        return error;
    }

    data->running = true;
    data->thread = thread_alloc_full("wifi-autoconnect", THREAD_STACK_SIZE, thread_main, data, -1);
    if (data->thread != nullptr) {
        thread_set_stack_external(data->thread, true);
    }
    if (data->thread == nullptr || thread_start(data->thread) != ERROR_NONE) {
        data->running = false;
        if (data->thread != nullptr) {
            thread_free(data->thread);
            data->thread = nullptr;
        }
        release_resources(data);
        return ERROR_RESOURCE;
    }

    return ERROR_NONE;
}

static void on_stop(ServiceInstance* /*instance*/, void* context) {
    auto* data = static_cast<WifiAutoConnect*>(context);

    if (data->device != nullptr) {
        data->running = false;
        task_event_group_signal(&data->event_group, data->stop_bit);
        thread_join(data->thread, portMAX_DELAY, pdMS_TO_TICKS(10));
        thread_free(data->thread);
        data->thread = nullptr;

        if (is_radio_on(data)) {
            wifi_set_radio_off(data->device);
        }
        release_resources(data);
    }

    pause_until_connected = false;
    wifi_auto_scan_set_paused_function(nullptr);
}

extern "C" {

void wifi_autoconnect_pause_until_connected(void) {
    LOG_I(TAG, "wifi_autoconnect_pause_until_connected()");
    pause_until_connected = true;
}

const ServiceManifest wifi_service_manifest = {
    .id = WIFI_SERVICE_ID,
    .create_service = create_service,
    .destroy_service = destroy_service,
    .on_start = on_start,
    .on_stop = on_stop,
};

}
