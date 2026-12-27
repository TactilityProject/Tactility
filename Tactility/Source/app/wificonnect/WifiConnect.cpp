#define L10N_APP "wificonnect"
#include <Tactility/i18n/AppDomain.h>
#include <Tactility/app/wificonnect/WifiConnect.h>

#include <lvgl_window_manager/system_bars.h>

#include <app/event.h>
#include <app/manager.h>
#include <app/manifest.h>
#include <app/scheduler.h>
#include <app/start.h>

#include <lvgl_window_manager/window_manager.h>

#include <wifi/wifi_settings.h>

#include <lvgl/grid_navigation.h>
#include <lvgl/lvgl.h>
#include <lvgl/theme.h>
#include <lvgl/widgets/card.h>
#include <lvgl/widgets/spinner.h>

#include <tactility/check.h>
#include <tactility/device.h>
#include <tactility/drivers/wifi.h>
#include <tactility/file_ops.h>
#include <tactility/log.h>

#include <lvgl.h>
#include <atomic>
#include <cstring>
#include <new>

namespace tt::app::wificonnect {

constexpr auto* TAG = "WifiConnect";
constexpr auto* HIDE_STATUSBAR_ARGUMENT = "--hide-statusbar";

extern const ::AppManifest manifest;

namespace {

struct Context {
    uint32_t appInstanceId;

    std::string initialSsid;
    std::string initialPassword;
    bool hideStatusbar = false;

    // From starting the connection attempt until its result. Only used by the app task.
    bool connecting = false;
    bool connectionError = false;
    // The access point of the pending connection attempt, saved when it succeeds and rememberAp is set
    WifiApSettings pendingAp;
    bool rememberAp = false;

    lv_obj_t* ssid_textarea = nullptr;
    lv_obj_t* ssid_error = nullptr;
    lv_obj_t* password_textarea = nullptr;
    lv_obj_t* password_error = nullptr;
    lv_obj_t* connect_button = nullptr;
    lv_obj_t* remember_checkbox = nullptr;
    lv_obj_t* connecting_spinner = nullptr;
    lv_obj_t* connection_error = nullptr;

    // Set once in appMain() before subscribing, left null if this device has no WiFi driver
    Device* wifiDevice = nullptr;
    EventSubscription* wifiSubscription = nullptr;

    // Requested from the LVGL callback, handled on the app task
    TaskEventGroup* eventGroup = nullptr;
    uint32_t connectBit = 0;
    std::atomic<bool> connectRequested = false;
};


void resetErrors(Context* ctx);
void setLoading(Context* ctx, bool loading);

struct SaveApJob {
    WifiApSettings ap;
};

/** File operation: it runs on the file operations task, which frees the job */
void saveApInBackground(void* context) {
    auto* job = static_cast<SaveApJob*>(context);
    if (wifi_settings_save(&job->ap) != ERROR_NONE) {
        LOG_E(TAG, "Failed to store credentials");
    }
    delete job;
}

/** File operation: it runs on the file operations task */
void saveEnabledInBackground(void* /*context*/) {
    if (wifi_settings_set_enable(true) != ERROR_NONE) {
        LOG_E(TAG, "Failed to save the Wi-Fi state");
    }
}

/**
 * Turns the radio on and connects. Blocks while the radio turns on, so it runs on the app task.
 * @return true when connecting started, which ends with a WIFI_EVENT_TYPE_STATION_CONNECTION_RESULT
 */
bool connectToAp(Context* ctx, const WifiApSettings& ap) {
    Device* wifi_device = nullptr;
    if (device_get_first_by_type(&WIFI_TYPE, &wifi_device) != ERROR_NONE) {
        LOG_W(TAG, "No WiFi device found");
        return false;
    }
    error_t result = wifi_set_radio_on(wifi_device);
    if (result == ERROR_NONE) {
        if (file_ops_queue(saveEnabledInBackground, nullptr, nullptr) != ERROR_NONE) {
            LOG_E(TAG, "Failed to queue saving the Wi-Fi state");
        }
        // Results that are in the queue belong to earlier attempts
        WifiEvent event {};
        while (ctx->wifiDevice != nullptr && event_poll(ctx->wifiSubscription, nullptr, &event, sizeof(event), nullptr) == ERROR_NONE) {
        }
        result = wifi_station_connect(wifi_device, ap.ssid, ap.password, ap.channel);
    }
    if (result != ERROR_NONE) {
        LOG_E(TAG, "Failed to connect (%s)", error_to_string(result));
    }
    device_put(wifi_device);
    return result == ERROR_NONE;
}

void onWifiEvent(Context* ctx, WifiEvent event) {
    if (event.type != WIFI_EVENT_TYPE_STATION_CONNECTION_RESULT || !ctx->connecting) {
        return;
    }
    ctx->connecting = false;
    bool shouldClose = false;

    // Something else can connect to another access point, which replaces this attempt
    char target_ssid[33] = {};
    wifi_station_get_target_ssid(ctx->wifiDevice, target_ssid);

    lvgl_lock();
    if (event.connection_error == WIFI_STATION_CONNECTION_ERROR_NONE && strcmp(target_ssid, ctx->pendingAp.ssid) == 0) {
        shouldClose = true;
        if (ctx->rememberAp) {
            // Queued, so file IO doesn't block the UI
            auto* job = new (::std::nothrow) SaveApJob { ctx->pendingAp };
            if (job == nullptr || file_ops_queue(saveApInBackground, job, nullptr) != ERROR_NONE) {
                LOG_E(TAG, "Failed to queue storing credentials");
                delete job;
            }
        }
    } else {
        ctx->connectionError = true;
    }
    lvgl_unlock();

    if (shouldClose) {
        app_event_emit_close(ctx->appInstanceId);
    }
}

void resetErrors(Context* ctx) {
    lv_obj_set_hidden(ctx->password_error, true);
    lv_obj_set_hidden(ctx->ssid_error, true);
    lv_obj_set_hidden(ctx->connection_error, true);
}

void setLoading(Context* ctx, bool loading) {
    if (loading) {
        lv_obj_set_hidden(ctx->connect_button, true);
        lv_obj_set_hidden(ctx->connecting_spinner, false);
        lv_obj_add_state(ctx->password_textarea, LV_STATE_DISABLED);
        lv_obj_add_state(ctx->ssid_textarea, LV_STATE_DISABLED);
        lv_obj_add_state(ctx->remember_checkbox, LV_STATE_DISABLED);
    } else {
        lv_obj_set_hidden(ctx->connect_button, false);
        lv_obj_set_hidden(ctx->connecting_spinner, true);
        lv_obj_remove_state(ctx->password_textarea, LV_STATE_DISABLED);
        lv_obj_remove_state(ctx->ssid_textarea, LV_STATE_DISABLED);
        lv_obj_remove_state(ctx->remember_checkbox, LV_STATE_DISABLED);
    }
}

/** Requires the LVGL lock */
void updateView(Context* ctx) {
    if (ctx->connectionError) {
        setLoading(ctx, false);
        resetErrors(ctx);
        lv_label_set_text(ctx->connection_error, tr("Connection failed"));
        lv_obj_set_hidden(ctx->connection_error, false);
    }
}

void onConnectPressed(lv_event_t* event) {
    auto* ctx = static_cast<Context*>(lv_event_get_user_data(event));

    ctx->connectionError = false;
    resetErrors(ctx);

    const char* ssid = lv_textarea_get_text(ctx->ssid_textarea);
    size_t ssid_len = strlen(ssid);
    if (ssid_len > WIFI_SETTINGS_SSID_LIMIT) {
        LOG_E(TAG, "SSID too long");
        lv_label_set_text(ctx->ssid_error, tr("SSID too long"));
        lv_obj_set_hidden(ctx->ssid_error, false);
        return;
    }

    const char* password = lv_textarea_get_text(ctx->password_textarea);
    size_t password_len = strlen(password);
    if (password_len > WIFI_SETTINGS_PASSWORD_LIMIT) {
        LOG_E(TAG, "Password too long");
        lv_label_set_text(ctx->password_error, tr("Password too long"));
        lv_obj_set_hidden(ctx->password_error, false);
        return;
    }

    bool store = lv_obj_get_state(ctx->remember_checkbox) & LV_STATE_CHECKED;

    setLoading(ctx, true);

    // Lengths were validated above
    WifiApSettings settings {};
    strcpy(settings.ssid, ssid);
    strcpy(settings.password, password);
    settings.channel = 0;
    settings.auto_connect = WIFI_SETTINGS_AUTO_CONNECT_DEFAULT; // No UI yet, so use global setting

    ctx->pendingAp = settings;
    ctx->rememberAp = store;

    ctx->connectRequested = true;
    task_event_group_signal(ctx->eventGroup, ctx->connectBit);
}

void createBottomButtons(Context* ctx, lv_obj_t* parent) {
    auto* button_container = lv_obj_create(parent);
    lv_obj_set_width(button_container, LV_PCT(100));
    lv_obj_set_height(button_container, LV_SIZE_CONTENT);
    lv_obj_set_style_pad_all(button_container, 0, LV_STATE_DEFAULT);
    lv_obj_set_style_pad_gap(button_container, 4, LV_STATE_DEFAULT);
    lv_obj_set_style_border_width(button_container, 0, LV_STATE_DEFAULT);
    lv_obj_set_style_bg_opa(button_container, LV_OPA_TRANSP, LV_STATE_DEFAULT);
    // "[x] Remember          [Connect]", with everything centered vertically
    lv_obj_set_flex_flow(button_container, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(button_container, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

    ctx->remember_checkbox = lv_checkbox_create(button_container);
    lv_checkbox_set_text(ctx->remember_checkbox, tr("Remember"));
    lv_obj_add_state(ctx->remember_checkbox, LV_STATE_CHECKED);

    ctx->connecting_spinner = lvgl_spinner_create(button_container);
    lv_obj_set_hidden(ctx->connecting_spinner, true);

    ctx->connect_button = lv_btn_create(button_container);
    auto* connect_label = lv_label_create(ctx->connect_button);
    lv_label_set_text(connect_label, tr("Connect"));
    lv_obj_add_event_cb(ctx->connect_button, onConnectPressed, LV_EVENT_SHORT_CLICKED, ctx);

    // The arrow keys move between the checkbox and the button as one row
    lvgl_grid_navigation_add(button_container);
}

void onWindowDeleted(lv_event_t*) {
    system_bars_set_statusbar_visible(true);
}

/** A transparent row: "Title          [content]" */
lv_obj_t* createRow(lv_obj_t* parent, const char* title) {
    auto* row = lv_obj_create(parent);
    lv_obj_set_size(row, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_all(row, 0, LV_STATE_DEFAULT);
    lv_obj_set_style_border_width(row, 0, LV_STATE_DEFAULT);
    lv_obj_set_style_bg_opa(row, LV_OPA_TRANSP, LV_STATE_DEFAULT);
    lv_obj_set_scrollable(row, false);
    auto* label = lv_label_create(row);
    lv_label_set_text(label, title);
    lv_obj_set_flex_grow(label, 1);
    return row;
}

/** A hidden label in the theme's error colour */
lv_obj_t* createErrorLabel(lv_obj_t* parent) {
    auto* label = lv_label_create(parent);
    lv_obj_set_width(label, LV_PCT(100));
    lv_label_set_long_mode(label, LV_LABEL_LONG_MODE_WRAP);
    // The monochrome theme has no error colour
    if (!lvgl_theme_is_mono()) {
        LvglThemeSettings theme_settings;
        lvgl_theme_get_settings(&theme_settings);
        lv_obj_set_style_text_color(label, theme_settings.color_error, LV_STATE_DEFAULT);
    }
    lv_obj_set_hidden(label, true);
    return label;
}

// TODO: Standardize dialogs
void createWidgets(lv_obj_t* parent, Context* ctx) {
    if (ctx->hideStatusbar) {
        system_bars_set_statusbar_visible(false);
        lv_obj_add_event_cb(parent, onWindowDeleted, LV_EVENT_DELETE, nullptr);
    }

    lv_obj_set_flex_flow(parent, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(parent, 0, LV_STATE_DEFAULT);

    window_manager_toolbar_create(parent, ctx->appInstanceId, tr("Wi-Fi Connect"));

    auto* wrapper = lv_obj_create(parent);
    lv_obj_set_style_border_width(wrapper, 0, LV_STATE_DEFAULT);
    lv_obj_set_width(wrapper, LV_PCT(100));
    lv_obj_set_flex_grow(wrapper, 1);
    lv_obj_set_flex_flow(wrapper, LV_FLEX_FLOW_COLUMN);

    auto* card = lvgl_card_create(wrapper);
    lv_obj_set_size(card, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(card, LV_FLEX_FLOW_COLUMN);

    // SSID

    auto* ssid_row = createRow(card, tr("Network"));
    ctx->ssid_textarea = lv_textarea_create(ssid_row);
    lv_textarea_set_one_line(ctx->ssid_textarea, true);
    lv_obj_set_width(ctx->ssid_textarea, LV_PCT(60));

    ctx->ssid_error = createErrorLabel(card);

    // Password

    auto* password_row = createRow(card, tr("Password"));
    ctx->password_textarea = lv_textarea_create(password_row);
    lv_textarea_set_one_line(ctx->password_textarea, true);
    lv_textarea_set_password_mode(ctx->password_textarea, true);
    lv_obj_set_width(ctx->password_textarea, LV_PCT(60));
    lv_obj_add_event_cb(ctx->password_textarea, onConnectPressed, LV_EVENT_READY, ctx);

    ctx->password_error = createErrorLabel(card);

    // Connection error
    ctx->connection_error = createErrorLabel(card);

    // Bottom buttons
    createBottomButtons(ctx, card);

    // Init from app parameters
    if (!ctx->initialSsid.empty()) {
        lv_textarea_set_text(ctx->ssid_textarea, ctx->initialSsid.c_str());
        lv_group_focus_obj(ctx->password_textarea);
    }
    if (!ctx->initialPassword.empty()) {
        lv_textarea_set_text(ctx->password_textarea, ctx->initialPassword.c_str());
    }
}

int32_t appMain(int argc, char* argv[]) {
    uint32_t appInstanceId = app_scheduler_current_app_id();

    Context ctx {};
    ctx.appInstanceId = appInstanceId;
    // Positional arguments are the SSID and the password
    int positional = 0;
    for (int i = 0; i < argc; i++) {
        if (strcmp(argv[i], HIDE_STATUSBAR_ARGUMENT) == 0) {
            ctx.hideStatusbar = true;
        } else if (positional++ == 0) {
            ctx.initialSsid = argv[i];
        } else {
            ctx.initialPassword = argv[i];
        }
    }

    TaskEventGroup event_group {};
    task_event_group_construct(&event_group);
    ctx.eventGroup = &event_group;
    check(task_event_group_claim_bit(&event_group, &ctx.connectBit) == ERROR_NONE);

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

    WindowId window = 0;
    // Without a window the app has no way to close, so it ends
    bool shouldClose = window_manager_open(appInstanceId, &event_group, &window, nullptr) != ERROR_NONE;
    while (!shouldClose) {
        TickType_t wait_timeout = (ctx.wifiDevice == nullptr) ? pdMS_TO_TICKS(500) : portMAX_DELAY;
        task_event_group_wait_any(&event_group, nullptr, wait_timeout);

        // Built before the radio turns on, which blocks
        WindowContent content {};
        if (window_manager_begin(window, &content)) {
            if (content.is_new) {
                createWidgets(content.root, &ctx);
            }
            window_manager_end(window);
        }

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

        if (ctx.connectRequested.exchange(false)) {
            lvgl_lock();
            const WifiApSettings ap = ctx.pendingAp;
            lvgl_unlock();
            ctx.connecting = connectToAp(&ctx, ap);
            if (!ctx.connecting) {
                lvgl_lock();
                ctx.connectionError = true;
                lvgl_unlock();
            }
        }

        AppEvent event {};
        while (app_event_poll(&sub, &event) == ERROR_NONE) {
            switch (event.type) {
                case APP_EVENT_CLOSE:
                    shouldClose = true;
                    break;
                default:
                    break;
            }
            if (shouldClose) break;
        }

        if (ctx.wifiDevice != nullptr) {
            WifiEvent wifi_event {};
            while (event_poll(ctx.wifiSubscription, nullptr, &wifi_event, sizeof(wifi_event), nullptr) == ERROR_NONE) {
                onWifiEvent(&ctx, wifi_event);
            }
        }

        if (!shouldClose && window_manager_begin(window, &content)) {
            if (content.is_new) {
                createWidgets(content.root, &ctx);
            }
            updateView(&ctx);
            window_manager_end(window);
        }
    }

    if (ctx.wifiDevice != nullptr) {
        event_unsubscribe(ctx.wifiSubscription);
        device_put(ctx.wifiDevice);
    }
    window_manager_close(window);
    check(app_event_unsubscribe(&sub) == ERROR_NONE);
    task_event_group_release_bit(&event_group, ctx.connectBit);
    task_event_group_destruct(&event_group);

    return 0;
}

} // namespace

void start(const std::string& ssid, const std::string& password, bool hideStatusbar) {
    const char* argv[] = { ssid.c_str(), password.c_str(), HIDE_STATUSBAR_ARGUMENT };
    uint32_t instanceId = 0;
    AppStartContext context = app_start_context_for_manifest(&manifest);
    app_start_context_set_arguments_ext(&context, hideStatusbar ? 3 : 2, argv);
    app_start_with_context(&context, &instanceId);
}

extern const ::AppManifest manifest = {
    .id = "tactility.wificonnect",
    .name = "Wi-Fi Connect",
    .category = APP_CATEGORY_SYSTEM,
    .location = { APP_LOCATION_MEMORY, reinterpret_cast<void*>(appMain) },
    .flags = APP_MANIFEST_FLAG_HIDDEN,
    .stack = {}
};

} // namespace
