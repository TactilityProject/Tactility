#define L10N_APP "keyboard"
#include <Tactility/i18n/AppDomain.h>
#include <Tactility/Tactility.h>

#include <Tactility/settings/KeyboardSettings.h>

#include <app/event.h>
#include <app/manager.h>
#include <app/manifest.h>
#include <app/scheduler.h>

#include <lvgl_window_manager/window_manager.h>

#include <tactility/check.h>
#include <tactility/device.h>
#include <tactility/drivers/backlight.h>
#include <tactility/file_ops.h>

#include <lvgl.h>
#include <lvgl/devices/indev.h>
#include <lvgl/devices/keyboard.h>

#include <new>

namespace tt::app::keyboardsettings {

extern const ::AppManifest manifest;

constexpr auto* TAG = "KeyboardSettings";

// Shared timeout values: 15s, 30s, 1m, 2m, 5m, Never (0)
static constexpr uint32_t TIMEOUT_VALUES_MS[] = {15000, 30000, 60000, 120000, 300000, 0};
static constexpr size_t TIMEOUT_DEFAULT_IDX = 2; // 1 minute

static uint32_t timeoutMsToIndex(uint32_t ms) {
    for (size_t i = 0; i < sizeof(TIMEOUT_VALUES_MS) / sizeof(TIMEOUT_VALUES_MS[0]); ++i) {
        if (TIMEOUT_VALUES_MS[i] == ms) return static_cast<uint32_t>(i);
    }
    return TIMEOUT_DEFAULT_IDX;
}

static void applyKeyboardBacklight(bool enabled, uint8_t brightness) {
    // TODO: Get keyboard backlight from (optional) keyboard child device
    Device* backlight;
    if (device_get_by_name("keyboard_backlight", &backlight) == ERROR_NONE) {
        backlight_set_brightness(backlight, enabled ? brightness : 0);
        device_put(backlight);
    }
}

namespace {

struct Context {
    uint32_t appInstanceId;
    settings::keyboard::KeyboardSettings kbSettings;
    bool updated = false;
    lv_obj_t* switchBacklight = nullptr;
    lv_obj_t* sliderBrightness = nullptr;
    lv_obj_t* switchTimeoutEnable = nullptr;
    lv_obj_t* timeoutDropdown = nullptr;
    lv_obj_t* switchMobileKeyboard = nullptr;
    lv_obj_t* modeDropdown = nullptr;
};


void onBacklightSwitch(lv_event_t* e) {
    auto* ctx = static_cast<Context*>(lv_event_get_user_data(e));
    bool enabled = lv_obj_has_state(ctx->switchBacklight, LV_STATE_CHECKED);
    ctx->kbSettings.backlightEnabled = enabled;
    ctx->updated = true;
    if (ctx->sliderBrightness) {
        if (enabled) lv_obj_clear_state(ctx->sliderBrightness, LV_STATE_DISABLED);
        else lv_obj_add_state(ctx->sliderBrightness, LV_STATE_DISABLED);
    }
    applyKeyboardBacklight(enabled, ctx->kbSettings.backlightBrightness);
}

void onBrightnessChanged(lv_event_t* e) {
    auto* ctx = static_cast<Context*>(lv_event_get_user_data(e));
    int32_t v = lv_slider_get_value(ctx->sliderBrightness);
    ctx->kbSettings.backlightBrightness = static_cast<uint8_t>(v);
    ctx->updated = true;
    if (ctx->kbSettings.backlightEnabled) {
        applyKeyboardBacklight(true, ctx->kbSettings.backlightBrightness);
    }
}

void onTimeoutEnableSwitch(lv_event_t* e) {
    auto* ctx = static_cast<Context*>(lv_event_get_user_data(e));
    bool enabled = lv_obj_has_state(ctx->switchTimeoutEnable, LV_STATE_CHECKED);
    ctx->kbSettings.backlightTimeoutEnabled = enabled;
    ctx->updated = true;
    if (ctx->timeoutDropdown) {
        if (enabled) {
            lv_obj_clear_state(ctx->timeoutDropdown, LV_STATE_DISABLED);
        } else {
            lv_obj_add_state(ctx->timeoutDropdown, LV_STATE_DISABLED);
        }
    }
}

void onTimeoutChanged(lv_event_t* event) {
    auto* ctx = static_cast<Context*>(lv_event_get_user_data(event));
    auto* dropdown = static_cast<lv_obj_t*>(lv_event_get_target(event));
    uint32_t idx = lv_dropdown_get_selected(dropdown);
    if (idx < (sizeof(TIMEOUT_VALUES_MS) / sizeof(TIMEOUT_VALUES_MS[0]))) {
        ctx->kbSettings.backlightTimeoutMs = TIMEOUT_VALUES_MS[idx];
        ctx->updated = true;
    }
}

void onMobileKeyboardSwitch(lv_event_t* e) {
    auto* ctx = static_cast<Context*>(lv_event_get_user_data(e));
    bool enabled = lv_obj_has_state(ctx->switchMobileKeyboard, LV_STATE_CHECKED);
    ctx->kbSettings.mobileKeyboardEnabled = enabled;
    ctx->updated = true;
    // Apply immediately so the change is visible without a restart (it is also persisted and
    // re-applied at start, see Lvgl.cpp).
    lvgl_keyboard_set_mobile_popover_enabled(enabled);
    if (ctx->modeDropdown) {
        if (enabled) {
            lv_obj_clear_state(ctx->modeDropdown, LV_STATE_DISABLED);
        } else {
            lv_obj_add_state(ctx->modeDropdown, LV_STATE_DISABLED);
        }
    }
}

void onMobileKeyboardModeChanged(lv_event_t* e) {
    auto* ctx = static_cast<Context*>(lv_event_get_user_data(e));
    uint32_t idx = lv_dropdown_get_selected(ctx->modeDropdown);
    ctx->kbSettings.mobileKeyboardSlide = (idx == 1);
    ctx->updated = true;
    lvgl_keyboard_set_mobile_popover_slide(ctx->kbSettings.mobileKeyboardSlide);
}

void createWidgets(lv_obj_t* parent, Context* ctx) {
    lv_obj_set_flex_flow(parent, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(parent, 0, LV_STATE_DEFAULT);

    window_manager_toolbar_create(parent, ctx->appInstanceId, tr("Keyboard"));

    auto* main_wrapper = lv_obj_create(parent);
    lv_obj_set_style_border_width(main_wrapper, 0, LV_STATE_DEFAULT);
    lv_obj_set_flex_flow(main_wrapper, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_width(main_wrapper, LV_PCT(100));
    lv_obj_set_flex_grow(main_wrapper, 1);

    // Keyboard backlight toggle
    auto* bl_wrapper = lv_obj_create(main_wrapper);
    lv_obj_set_size(bl_wrapper, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(bl_wrapper, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(bl_wrapper, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_scrollable(bl_wrapper, false);
    lv_obj_set_style_pad_all(bl_wrapper, 0, LV_STATE_DEFAULT);
    lv_obj_set_style_border_width(bl_wrapper, 0, LV_STATE_DEFAULT);

    auto* bl_label = lv_label_create(bl_wrapper);
    lv_label_set_text(bl_label, tr("Keyboard backlight"));
    lv_obj_set_flex_grow(bl_label, 1);
    ctx->switchBacklight = lv_switch_create(bl_wrapper);
    if (ctx->kbSettings.backlightEnabled) lv_obj_add_state(ctx->switchBacklight, LV_STATE_CHECKED);
    lv_obj_add_event_cb(ctx->switchBacklight, onBacklightSwitch, LV_EVENT_VALUE_CHANGED, ctx);

    // Brightness slider
    auto* br_wrapper = lv_obj_create(main_wrapper);
    lv_obj_set_size(br_wrapper, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_style_pad_all(br_wrapper, 0, LV_STATE_DEFAULT);
    lv_obj_set_style_border_width(br_wrapper, 0, LV_STATE_DEFAULT);

    auto* br_label = lv_label_create(br_wrapper);
    lv_label_set_text(br_label, tr("Brightness"));
    lv_obj_align(br_label, LV_ALIGN_LEFT_MID, 0, 0);
    ctx->sliderBrightness = lv_slider_create(br_wrapper);
    lv_obj_set_width(ctx->sliderBrightness, LV_PCT(50));
    lv_obj_align(ctx->sliderBrightness, LV_ALIGN_RIGHT_MID, 0, 0);
    lv_slider_set_range(ctx->sliderBrightness, 0, 255);
    lv_slider_set_value(ctx->sliderBrightness, ctx->kbSettings.backlightBrightness, LV_ANIM_OFF);
    if (!ctx->kbSettings.backlightEnabled) lv_obj_add_state(ctx->sliderBrightness, LV_STATE_DISABLED);
    lv_obj_add_event_cb(ctx->sliderBrightness, onBrightnessChanged, LV_EVENT_VALUE_CHANGED, ctx);

    // Backlight timeout enable
    auto* to_enable_wrapper = lv_obj_create(main_wrapper);
    lv_obj_set_size(to_enable_wrapper, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(to_enable_wrapper, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(to_enable_wrapper, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_scrollable(to_enable_wrapper, false);
    lv_obj_set_style_pad_all(to_enable_wrapper, 0, LV_STATE_DEFAULT);
    lv_obj_set_style_border_width(to_enable_wrapper, 0, LV_STATE_DEFAULT);

    auto* to_enable_label = lv_label_create(to_enable_wrapper);
    lv_label_set_text(to_enable_label, tr("Auto backlight off"));
    lv_obj_set_flex_grow(to_enable_label, 1);
    ctx->switchTimeoutEnable = lv_switch_create(to_enable_wrapper);
    if (ctx->kbSettings.backlightTimeoutEnabled) lv_obj_add_state(ctx->switchTimeoutEnable, LV_STATE_CHECKED);
    lv_obj_add_event_cb(ctx->switchTimeoutEnable, onTimeoutEnableSwitch, LV_EVENT_VALUE_CHANGED, ctx);

    auto* timeout_select_wrapper = lv_obj_create(main_wrapper);
    lv_obj_set_size(timeout_select_wrapper, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_style_pad_all(timeout_select_wrapper, 0, LV_STATE_DEFAULT);
    lv_obj_set_style_border_width(timeout_select_wrapper, 0, LV_STATE_DEFAULT);

    auto* timeout_value_label = lv_label_create(timeout_select_wrapper);
    lv_label_set_text(timeout_value_label, tr("Timeout"));
    lv_obj_align(timeout_value_label, LV_ALIGN_LEFT_MID, 0, 0);

    // Backlight timeout value (seconds)
    ctx->timeoutDropdown = lv_dropdown_create(timeout_select_wrapper);
    const std::string timeout_options = std::string(tr("15 seconds")) + "\n" + tr("30 seconds") + "\n" + tr("1 minute") + "\n" + tr("2 minutes") + "\n" + tr("5 minutes") + "\n" + tr("Never");
    lv_dropdown_set_options(ctx->timeoutDropdown, timeout_options.c_str());
    lv_obj_align(ctx->timeoutDropdown, LV_ALIGN_RIGHT_MID, 0, 0);
    lv_obj_add_event_cb(ctx->timeoutDropdown, onTimeoutChanged, LV_EVENT_VALUE_CHANGED, ctx);
    // Initialize dropdown selection from settings
    lv_dropdown_set_selected(ctx->timeoutDropdown, timeoutMsToIndex(ctx->kbSettings.backlightTimeoutMs));
    if (!ctx->kbSettings.backlightTimeoutEnabled) {
        lv_obj_add_state(ctx->timeoutDropdown, LV_STATE_DISABLED);
    }

    // The keyboard backlight controls only apply when the board has a keyboard backlight device that
    // actually started (e.g. the T-Deck). Boards that merely declare one disabled (T-Lora Pager,
    // T-Deck Pro, T-Deck Max) hide them, so only the mobile keyboard option is shown.
    Device* backlight_probe = nullptr;
    bool has_backlight = false;
    if (device_get_by_name("keyboard_backlight", &backlight_probe) == ERROR_NONE) {
        has_backlight = device_is_ready(backlight_probe);
        device_put(backlight_probe);
    }
    if (!has_backlight) {
        lv_obj_set_hidden(bl_wrapper, true);
        lv_obj_set_hidden(br_wrapper, true);
        lv_obj_set_hidden(to_enable_wrapper, true);
        lv_obj_set_hidden(timeout_select_wrapper, true);
    }

    // Mobile keyboard: long-press a key to reveal alternate characters (symbols/accents), like a
    // phone keyboard, instead of switching layouts.
    auto* mobile_wrapper = lv_obj_create(main_wrapper);
    lv_obj_set_size(mobile_wrapper, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(mobile_wrapper, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(mobile_wrapper, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_scrollable(mobile_wrapper, false);
    lv_obj_set_style_pad_all(mobile_wrapper, 0, LV_STATE_DEFAULT);
    lv_obj_set_style_border_width(mobile_wrapper, 0, LV_STATE_DEFAULT);

    auto* mobile_label = lv_label_create(mobile_wrapper);
    lv_label_set_text(mobile_label, tr("Mobile keyboard"));
    lv_obj_set_flex_grow(mobile_label, 1);
    ctx->switchMobileKeyboard = lv_switch_create(mobile_wrapper);
    if (ctx->kbSettings.mobileKeyboardEnabled) lv_obj_add_state(ctx->switchMobileKeyboard, LV_STATE_CHECKED);
    lv_obj_add_event_cb(ctx->switchMobileKeyboard, onMobileKeyboardSwitch, LV_EVENT_VALUE_CHANGED, ctx);

    // How the pop-over picks an alternate once it is open: tap a key after lifting the finger, or
    // slide onto the key and release over it. Only meaningful while the mobile keyboard is on.
    auto* mode_wrapper = lv_obj_create(main_wrapper);
    lv_obj_set_size(mode_wrapper, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(mode_wrapper, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(mode_wrapper, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_scrollable(mode_wrapper, false);
    lv_obj_set_style_pad_all(mode_wrapper, 0, LV_STATE_DEFAULT);
    lv_obj_set_style_border_width(mode_wrapper, 0, LV_STATE_DEFAULT);

    auto* mode_label = lv_label_create(mode_wrapper);
    lv_label_set_text(mode_label, tr("Hold behavior"));
    lv_obj_set_flex_grow(mode_label, 1);
    ctx->modeDropdown = lv_dropdown_create(mode_wrapper);
    const std::string mode_options = std::string(tr("Tap")) + "\n" + tr("Slide");
    lv_dropdown_set_options(ctx->modeDropdown, mode_options.c_str());
    lv_obj_align(ctx->modeDropdown, LV_ALIGN_RIGHT_MID, 0, 0);
    lv_dropdown_set_selected(ctx->modeDropdown, ctx->kbSettings.mobileKeyboardSlide ? 1 : 0);
    lv_obj_add_event_cb(ctx->modeDropdown, onMobileKeyboardModeChanged, LV_EVENT_VALUE_CHANGED, ctx);
    if (!ctx->kbSettings.mobileKeyboardEnabled) {
        lv_obj_add_state(ctx->modeDropdown, LV_STATE_DISABLED);
    }

    // The pop-over needs a pointer to be usable; without one these settings have no effect.
    if (!lvgl_indev_exists(LV_INDEV_TYPE_POINTER)) {
        lv_obj_set_hidden(mobile_wrapper, true);
        lv_obj_set_hidden(mode_wrapper, true);
    }
}

// Mirrors the old onHide() behaviour: persist the settings (regardless of whether the app is
// giving up its thread for a save/resume cycle, or closing for good) whenever they changed.
struct SaveSettingsJob {
    settings::keyboard::KeyboardSettings settings;
};

/** File operation: it runs on the file operations task, which frees the job */
void saveSettingsInBackground(void* context) {
    auto* job = static_cast<SaveSettingsJob*>(context);
    settings::keyboard::save(job->settings);
    delete job;
}

void persistIfUpdated(Context& ctx) {
    if (ctx.updated) {
        auto* job = new (::std::nothrow) SaveSettingsJob { ctx.kbSettings };
        if (job == nullptr || file_ops_queue(saveSettingsInBackground, job, nullptr) != ERROR_NONE) {
            LOG_E(TAG, "Failed to queue saving keyboard settings");
            delete job;
        }
        ctx.updated = false;
    }
}

int32_t appMain(int argc, char* argv[]) {
    uint32_t appInstanceId = app_scheduler_current_app_id();
    Context ctx {};
    ctx.appInstanceId = appInstanceId;
    ctx.kbSettings = settings::keyboard::loadOrGetDefault();

    TaskEventGroup event_group {};
    task_event_group_construct(&event_group);

    AppEventSubscription sub {};
    check(app_event_subscribe(&sub, &event_group) == ERROR_NONE);

    WindowId window = 0;
    // Without a window the app has no way to close, so it ends
    bool shouldClose = window_manager_open(appInstanceId, &event_group, &window, nullptr) != ERROR_NONE;
    while (!shouldClose) {
        task_event_group_wait_any(&event_group, nullptr, portMAX_DELAY);

        AppEvent event {};
        while (app_event_poll(&sub, &event) == ERROR_NONE) {
            switch (event.type) {
                case APP_EVENT_CLOSE:
                    persistIfUpdated(ctx);
                    shouldClose = true;
                    break;
                default:
                    break;
            }
            if (shouldClose) break;
        }

        WindowContent content {};
        if (!shouldClose && window_manager_begin(window, &content)) {
            if (content.is_new) {
                createWidgets(content.root, &ctx);
            }
            window_manager_end(window);
        }
    }

    window_manager_close(window);
    check(app_event_unsubscribe(&sub) == ERROR_NONE);
    task_event_group_destruct(&event_group);

    return 0;
}

} // namespace

extern const ::AppManifest manifest = {
    .id = "tactility.keyboardsettings",
    .name = "Keyboard",
    .category = APP_CATEGORY_SETTINGS,
    .location = { APP_LOCATION_MEMORY, reinterpret_cast<void*>(appMain) },
    .flags = APP_MANIFEST_FLAG_SINGLE_INSTANCE,
    .stack = {}
};

}
