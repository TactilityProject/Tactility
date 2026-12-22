#define L10N_APP "wifiapsettings"
#include <Tactility/i18n/AppDomain.h>
#include <Tactility/app/dialog/Dialog.h>
#include <Tactility/lvgl/Style.h>

#include <app/event.h>
#include <app/manager.h>
#include <app/manifest.h>
#include <app/scheduler.h>
#include <app/start.h>

#include <lvgl_window_manager/window_manager.h>

#include <wifi/wifi_autoconnect.h>
#include <wifi/wifi_settings.h>

#include <lvgl/lvgl.h>

#include <atomic>
#include <lvgl/widgets/card.h>
#include <lvgl/widgets/toolbar.h>

#include <tactility/check.h>
#include <tactility/concurrent/task_event_group.h>
#include <tactility/device.h>
#include <tactility/drivers/wifi.h>
#include <tactility/file_ops.h>
#include <tactility/log.h>
#include <localisation/tr.h>

namespace tt::app::wifiapsettings {

constexpr auto* TAG = "WifiApSettings";

extern const ::AppManifest manifest;

namespace {

struct Context {
    uint32_t appInstanceId;
    std::string ssid;

    lv_obj_t* busySpinner = nullptr;
    lv_obj_t* connectButton = nullptr;
    lv_obj_t* disconnectButton = nullptr;
    lv_obj_t* autoConnectSwitch = nullptr;
    lv_obj_t* forgetButton = nullptr;
    lv_obj_t* autoConnectWrapper = nullptr;

    /** Set by the result of the forget dialog, which is followed by a signal of requestBit */
    std::atomic<bool> forgetConfirmed = false;
    // Set once in appMain() before subscribing, left null if this device has no WiFi driver
    Device* wifiDevice = nullptr;
    EventSubscription* wifiSubscription = nullptr;

    // Written by the app task under the LVGL lock, read by the widgets
    WifiApSettings settings {};
    bool hasSettings = false;

    // Requests from LVGL callbacks, handled on the app task
    TaskEventGroup* eventGroup = nullptr;
    uint32_t requestBit = 0;
    std::atomic<bool> connectRequested = false;
    std::atomic<bool> disconnectRequested = false;
    std::atomic<int> autoConnectRequest = -1;
};


void updateViews(Context* ctx);
void requestViewUpdate(Context* ctx);

/** File operation: it runs on the file operations task */
void saveEnabledInBackground(void* /*context*/) {
    if (wifi_settings_set_enable(true) != ERROR_NONE) {
        LOG_E(TAG, "Failed to save the Wi-Fi state");
    }
}

/** Turns the radio on when needed and connects. Blocks while the radio turns on, so it runs on the app task. */
void connectToAp(const WifiApSettings& ap) {
    Device* wifi_device = nullptr;
    if (device_get_first_by_type(&WIFI_TYPE, &wifi_device) != ERROR_NONE) {
        LOG_W(TAG, "No WiFi device found");
        return;
    }
    error_t result = wifi_set_radio_on(wifi_device);
    if (result == ERROR_NONE) {
        if (file_ops_queue(saveEnabledInBackground, nullptr, nullptr) != ERROR_NONE) {
            LOG_E(TAG, "Failed to queue saving the Wi-Fi state");
        }
        result = wifi_station_connect(wifi_device, ap.ssid, ap.password, ap.channel);
    }
    if (result != ERROR_NONE) {
        LOG_E(TAG, "Failed to connect (%s)", error_to_string(result));
    }
    device_put(wifi_device);
}

/** Runs on the app task */
void disconnectFromAp() {
    // Keeps auto-connect from immediately reconnecting
    wifi_autoconnect_pause_until_connected();
    Device* wifi_device = nullptr;
    if (device_get_first_by_type(&WIFI_TYPE, &wifi_device) != ERROR_NONE) {
        LOG_W(TAG, "No WiFi device found");
        return;
    }
    error_t result = wifi_station_disconnect(wifi_device);
    if (result != ERROR_NONE) {
        LOG_E(TAG, "Failed to disconnect (%s)", error_to_string(result));
    }
    device_put(wifi_device);
}

/** @return true when the station is connected to this app's SSID */
bool isConnectedToSsid(Context* ctx) {
    if (ctx->wifiDevice == nullptr) return false;
    WifiStationState station_state = WIFI_STATION_STATE_DISCONNECTED;
    char ssid[33] = {};
    return wifi_get_station_state(ctx->wifiDevice, &station_state) == ERROR_NONE &&
        station_state == WIFI_STATION_STATE_CONNECTED &&
        wifi_station_get_target_ssid(ctx->wifiDevice, ssid) == ERROR_NONE &&
        ctx->ssid == ssid;
}

void onBackPressed(lv_event_t* event) {
    auto* ctx = static_cast<Context*>(lv_event_get_user_data(event));
    app_event_emit_close(ctx->appInstanceId);
}

void onPressForget(lv_event_t* event) {
    auto* ctx = static_cast<Context*>(lv_event_get_user_data(event));
    dialog::alert(ctx->appInstanceId, tr("Confirmation"), tr("Forget the Wi-Fi access point?"), { tr("Yes"), tr("No") }, [](int32_t button, void* userData) {
        auto* ctx = static_cast<Context*>(userData);
        if (button == 0) { // 0 = Yes
            ctx->forgetConfirmed = true;
            task_event_group_signal(ctx->eventGroup, ctx->requestBit);
        }
    }, ctx);
}

void onToggleAutoConnect(lv_event_t* event) {
    auto* ctx = static_cast<Context*>(lv_event_get_user_data(event));
    auto* enable_switch = static_cast<lv_obj_t*>(lv_event_get_target(event));
    ctx->autoConnectRequest = lv_obj_has_state(enable_switch, LV_STATE_CHECKED) ? 1 : 0;
    task_event_group_signal(ctx->eventGroup, ctx->requestBit);
}

void onPressConnect(lv_event_t* event) {
    auto* ctx = static_cast<Context*>(lv_event_get_user_data(event));
    if (ctx->hasSettings) {
        auto* button = lv_event_get_target_obj(event);
        lv_obj_add_state(button, LV_STATE_DISABLED);
        ctx->connectRequested = true;
        task_event_group_signal(ctx->eventGroup, ctx->requestBit);
    }
}

void onPressDisconnect(lv_event_t* event) {
    auto* ctx = static_cast<Context*>(lv_event_get_user_data(event));
    if (isConnectedToSsid(ctx)) {
        ctx->disconnectRequested = true;
        task_event_group_signal(ctx->eventGroup, ctx->requestBit);
    }
}

void updateConnectButton(Context* ctx) {
    if (isConnectedToSsid(ctx)) {
        lv_obj_set_hidden(ctx->disconnectButton, false);
        lv_obj_set_hidden(ctx->connectButton, true);
        lv_obj_remove_state(ctx->disconnectButton, LV_STATE_DISABLED);
    } else {
        lv_obj_set_hidden(ctx->disconnectButton, true);
        lv_obj_set_hidden(ctx->connectButton, false);
        lv_obj_remove_state(ctx->connectButton, LV_STATE_DISABLED);
    }
}

void updateBusySpinner(Context* ctx) {
    WifiStationState station_state = WIFI_STATION_STATE_DISCONNECTED;
    if (ctx->wifiDevice != nullptr) {
        wifi_get_station_state(ctx->wifiDevice, &station_state);
    }
    if (station_state == WIFI_STATION_STATE_CONNECTION_PENDING) {
        lv_obj_set_hidden(ctx->busySpinner, false);
    } else {
        lv_obj_set_hidden(ctx->busySpinner, true);
    }
}

void updateAutoConnectSection(Context* ctx) {
    if (ctx->hasSettings) {
        if (ctx->settings.auto_connect) {
            lv_obj_add_state(ctx->autoConnectSwitch, LV_STATE_CHECKED);
        } else {
            lv_obj_remove_state(ctx->autoConnectSwitch, LV_STATE_CHECKED);
        }
        lv_obj_set_hidden(ctx->forgetButton, false);
        lv_obj_set_hidden(ctx->autoConnectWrapper, false);
    } else {
        LOG_W(TAG, "No settings found");
        lv_obj_set_hidden(ctx->forgetButton, true);
        lv_obj_set_hidden(ctx->autoConnectWrapper, true);
    }
}

// Runs on whichever thread calls it, not necessarily the LVGL task
void updateViews(Context* ctx) {
    if (ctx->connectButton == nullptr) {
        // Buried
        return;
    }
    updateConnectButton(ctx);
    updateBusySpinner(ctx);
    updateAutoConnectSection(ctx);
}

void handleRequests(Context* ctx) {
    if (ctx->disconnectRequested.exchange(false)) {
        disconnectFromAp();
    }
    // Kept until settings are loaded
    if (ctx->hasSettings) {
        int auto_connect = ctx->autoConnectRequest.exchange(-1);
        if (auto_connect != -1) {
            ctx->settings.auto_connect = auto_connect == 1;
            if (wifi_settings_set_auto_connect(ctx->ssid.c_str(), ctx->settings.auto_connect) != ERROR_NONE) {
                LOG_E(TAG, "Failed to save settings");
            }
        }
    }
    if (ctx->connectRequested.exchange(false) && ctx->hasSettings) {
        // Other flows can save newer credentials while this view is open
        WifiApSettings settings {};
        if (wifi_settings_load(ctx->ssid.c_str(), &settings) == ERROR_NONE) {
            connectToAp(settings);
        } else {
            LOG_E(TAG, "Failed to load settings");
            requestViewUpdate(ctx);
        }
    }
}

void requestViewUpdate(Context* ctx) {
    WifiApSettings settings {};
    bool has_settings = wifi_settings_load(ctx->ssid.c_str(), &settings) == ERROR_NONE;
    lvgl_lock();
    // A toggle during the load isn't saved yet, so the switch keeps showing it
    int pending_auto_connect = ctx->autoConnectRequest.load();
    if (pending_auto_connect != -1) {
        settings.auto_connect = pending_auto_connect == 1;
    }
    ctx->settings = settings;
    ctx->hasSettings = has_settings;
    updateViews(ctx);
    lvgl_unlock();
    if (has_settings && ctx->autoConnectRequest.load() != -1) {
        task_event_group_signal(ctx->eventGroup, ctx->requestBit);
    }
}

void destroyWidgets(void* userData) {
    auto* ctx = static_cast<Context*>(userData);
    ctx->busySpinner = nullptr;
    ctx->connectButton = nullptr;
    ctx->disconnectButton = nullptr;
    ctx->autoConnectSwitch = nullptr;
    ctx->forgetButton = nullptr;
    ctx->autoConnectWrapper = nullptr;
}

void createWidgets(lv_obj_t* parent, void* userData) {
    auto* ctx = static_cast<Context*>(userData);

    lv_obj_set_flex_flow(parent, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(parent, 0, LV_STATE_DEFAULT);

    auto* toolbar = lvgl_toolbar_create(parent, ctx->ssid.c_str());
    // The global toolbar nav callback only knows how to stop old-model apps.
    lvgl_toolbar_set_nav_action(toolbar, LV_SYMBOL_CLOSE, onBackPressed, ctx);
    ctx->busySpinner = lvgl_toolbar_add_spinner_action(toolbar);

    auto* wrapper = lv_obj_create(parent);
    lv_obj_set_width(wrapper, LV_PCT(100));
    lv_obj_set_flex_grow(wrapper, 1);
    lv_obj_set_flex_flow(wrapper, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_border_width(wrapper, 0, LV_STATE_DEFAULT);
    lvgl::obj_set_style_bg_invisible(wrapper);

    auto* card = lvgl_card_create(wrapper);
    lv_obj_set_size(card, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(card, LV_FLEX_FLOW_COLUMN);

    ctx->disconnectButton = lv_button_create(card);
    lv_obj_set_width(ctx->disconnectButton, LV_PCT(100));
    lv_obj_add_event_cb(ctx->disconnectButton, onPressDisconnect, LV_EVENT_SHORT_CLICKED, ctx);
    auto* disconnect_label = lv_label_create(ctx->disconnectButton);
    lv_obj_align(disconnect_label, LV_ALIGN_CENTER, 0, 0);
    lv_label_set_text(disconnect_label, tr("Disconnect"));

    ctx->connectButton = lv_button_create(card);
    lv_obj_set_width(ctx->connectButton, LV_PCT(100));
    lv_obj_add_event_cb(ctx->connectButton, onPressConnect, LV_EVENT_SHORT_CLICKED, ctx);
    auto* connect_label = lv_label_create(ctx->connectButton);
    lv_obj_align(connect_label, LV_ALIGN_CENTER, 0, 0);
    lv_label_set_text(connect_label, tr("Connect"));

    // Forget

    ctx->forgetButton = lv_button_create(card);
    lv_obj_set_width(ctx->forgetButton, LV_PCT(100));
    lv_obj_add_event_cb(ctx->forgetButton, onPressForget, LV_EVENT_SHORT_CLICKED, ctx);
    auto* forget_button_label = lv_label_create(ctx->forgetButton);
    lv_obj_align(forget_button_label, LV_ALIGN_CENTER, 0, 0);
    lv_label_set_text(forget_button_label, tr("Forget"));
    lv_obj_set_hidden(ctx->forgetButton, true); // shown by updateAutoConnectSection()

    // Auto-connect

    ctx->autoConnectWrapper = lv_obj_create(card);
    lv_obj_set_size(ctx->autoConnectWrapper, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(ctx->autoConnectWrapper, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(ctx->autoConnectWrapper, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_scrollable(ctx->autoConnectWrapper, false);
    lvgl::obj_set_style_bg_invisible(ctx->autoConnectWrapper);
    lv_obj_set_style_pad_all(ctx->autoConnectWrapper, 0, LV_STATE_DEFAULT);
    lv_obj_set_style_border_width(ctx->autoConnectWrapper, 0, LV_STATE_DEFAULT);
    lv_obj_set_hidden(ctx->autoConnectWrapper, true); // shown by updateAutoConnectSection()

    auto* auto_connect_label = lv_label_create(ctx->autoConnectWrapper);
    lv_label_set_text(auto_connect_label, tr("Auto-connect"));
    lv_obj_set_flex_grow(auto_connect_label, 1);

    ctx->autoConnectSwitch = lv_switch_create(ctx->autoConnectWrapper);
    lv_obj_add_event_cb(ctx->autoConnectSwitch, onToggleAutoConnect, LV_EVENT_VALUE_CHANGED, ctx);
}

int32_t appMain(int argc, char* argv[]) {
    uint32_t appInstanceId = app_scheduler_current_app_id();

    Context ctx {};
    ctx.appInstanceId = appInstanceId;
    ctx.ssid = (argc > 0) ? argv[0] : std::string();

    TaskEventGroup event_group {};
    task_event_group_construct(&event_group);
    check(task_event_group_claim_bit(&event_group, &ctx.requestBit) == ERROR_NONE);
    ctx.eventGroup = &event_group;

    AppEventSubscription sub {};
    check(app_event_subscribe(&sub, &event_group) == ERROR_NONE);

    Device* wifi_device = nullptr;
    if (device_get_first_active_by_type(&WIFI_TYPE, &wifi_device) == ERROR_NONE) {
        if (event_subscribe_queue(wifi_event_channel(), wifi_device, &event_group, WIFI_EVENT_QUEUE_CAPACITY, &ctx.wifiSubscription) == ERROR_NONE) {
            ctx.wifiDevice = wifi_device;
        } else {
            LOG_W(TAG, "Failed to subscribe to WiFi events");
            device_put(wifi_device);
        }
    } else {
        LOG_W(TAG, "No WiFi device found");
    }

    WindowId window = window_manager_create_ext(appInstanceId, createWidgets, destroyWidgets, &ctx);

    requestViewUpdate(&ctx);

    bool shouldClose = false;
    while (!shouldClose) {
        TickType_t wait_timeout = (ctx.wifiDevice == nullptr) ? pdMS_TO_TICKS(500) : portMAX_DELAY;
        task_event_group_wait_any(&event_group, nullptr, wait_timeout);

        if (ctx.wifiDevice == nullptr) {
            Device* retry_device = nullptr;
            if (device_get_first_active_by_type(&WIFI_TYPE, &retry_device) == ERROR_NONE) {
                if (event_subscribe_queue(wifi_event_channel(), retry_device, &event_group, WIFI_EVENT_QUEUE_CAPACITY, &ctx.wifiSubscription) == ERROR_NONE) {
                    ctx.wifiDevice = retry_device;
                } else {
                    device_put(retry_device);
                }
            }
        }

        handleRequests(&ctx);

        if (ctx.forgetConfirmed.exchange(false)) {
            if (wifi_settings_remove(ctx.ssid.c_str()) != ERROR_NONE) {
                LOG_E(TAG, "Failed to remove SSID");
            } else {
                LOG_I(TAG, "Removed SSID");
                if (isConnectedToSsid(&ctx)) {
                    disconnectFromAp();
                }
                shouldClose = true;
            }
        }

        AppEvent event {};
        while (!shouldClose && app_event_poll(&sub, &event) == ERROR_NONE) {
            if (event.type == APP_EVENT_CLOSE) {
                shouldClose = true;
            }
        }
        if (shouldClose) break;

        if (ctx.wifiDevice != nullptr) {
            WifiEvent wifi_event {};
            bool wifi_event_received = false;
            while (event_poll(ctx.wifiSubscription, nullptr, &wifi_event, sizeof(wifi_event), nullptr) == ERROR_NONE) {
                wifi_event_received = true;
            }
            if (wifi_event_received) {
                requestViewUpdate(&ctx);
            }
        }
    }

    if (ctx.wifiDevice != nullptr) {
        event_unsubscribe(ctx.wifiSubscription);
        device_put(ctx.wifiDevice);
    }
    window_manager_remove(window);
    check(app_event_unsubscribe(&sub) == ERROR_NONE);
    task_event_group_release_bit(&event_group, ctx.requestBit);
    task_event_group_destruct(&event_group);

    return 0;
}

} // namespace

void start(const std::string& ssid) {
    const char* argv[] = { ssid.c_str() };
    uint32_t instanceId = 0;
    AppStartContext context = app_start_context_for_manifest(&manifest);
    app_start_context_set_arguments_ext(&context, 1, argv);
    app_start_with_context(&context, &instanceId);
}

extern const ::AppManifest manifest = {
    .id = "tactility.wifiapsettings",
    .name = "Wi-Fi AP Settings",
    .category = APP_CATEGORY_SYSTEM,
    .location = { APP_LOCATION_MEMORY, reinterpret_cast<void*>(appMain) },
    .flags = APP_MANIFEST_FLAG_HIDDEN,
    .stack = {}
};

} // namespace
