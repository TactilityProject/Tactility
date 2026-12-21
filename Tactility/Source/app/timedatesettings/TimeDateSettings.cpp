#define L10N_APP "timedatesettings"
#include <Tactility/i18n/AppDomain.h>
#include <Tactility/app/dialog/Dialog.h>
#include <Tactility/app/timedatesettings/TimeDateSettings.h>
#include <Tactility/app/timezone/TimeZone.h>
#include <Tactility/settings/SystemSettings.h>
#include <Tactility/settings/Time.h>

#include <app/event.h>
#include <app/manager.h>
#include <app/manifest.h>
#include <app/scheduler.h>
#include <app/start.h>

#include <lvgl_window_manager/window_manager.h>

#include <tactility/check.h>
#include <gps/gps.h>
#include <location/location.h>
#include <tactility/concurrent/task_event_group.h>
#include <tactility/device.h>
#include <tactility/log.h>

#include <lvgl/fonts.h>
#include <lvgl/grid_navigation.h>
#include <lvgl/icons/shared.h>
#include <lvgl/lvgl.h>
#include <lvgl/widgets/card.h>
#include <lvgl/widgets/toolbar.h>

#include <string>
#include <vector>

namespace tt::app::timedatesettings {

constexpr auto* TAG = "TimeDate";

extern const ::AppManifest manifest;

namespace {

constexpr const char* DATE_FORMATS[] = { "MM/DD/YYYY", "DD/MM/YYYY", "YYYY-MM-DD", "YYYY/MM/DD" };

struct Context {
    uint32_t appInstanceId;
    TaskEventGroup* eventGroup = nullptr;
    uint32_t selectDateFormatBit = 0;
    uint32_t gpsSyncChangedBit = 0;
    uint32_t timeFormatChangedBit = 0;
    // Read when the app starts, as widgets can't read files
    bool hasGps = false;
    bool gpsSyncAtBoot = false;
    bool timeFormat24h = true;
    // Guarded by the LVGL lock, and refreshed by the app's task
    bool locationEnabled = false;
    std::string timeZoneName;
    uint32_t pendingTimeZoneDialogId = 0;
    /** Signaled by the date format dialog, which stores the selected index in dateFormatResult first */
    uint32_t dateFormatResultBit = 0;
    int32_t dateFormatResult = WINDOW_DIALOG_DISMISSED;
    // Valid while the window is shown
    lv_obj_t* timeZoneLabel = nullptr;
    lv_obj_t* dateFormatLabel = nullptr;
    lv_obj_t* gpsSyncLabel = nullptr;
};

constexpr uint32_t LOCATION_REFRESH_MS = 1000;

void updateGpsSyncText(Context* ctx) {
    if (ctx->gpsSyncLabel != nullptr) {
        lv_label_set_text(ctx->gpsSyncLabel, ctx->locationEnabled ? tr("Sets the clock once after boot") : tr("Requires location services"));
    }
}

std::string getDateFormat() {
    settings::SystemSettings sysSettings;
    if (settings::loadSystemSettings(sysSettings)) {
        for (const auto* format : DATE_FORMATS) {
            if (sysSettings.dateFormat == format) {
                return format;
            }
        }
    }
    return DATE_FORMATS[0];
}


void onBackPressed(lv_event_t* event) {
    auto* ctx = static_cast<Context*>(lv_event_get_user_data(event));
    app_event_emit_close(ctx->appInstanceId);
}

void onTimeFormatChanged(lv_event_t* event) {
    auto* ctx = static_cast<Context*>(lv_event_get_user_data(event));
    ctx->timeFormat24h = lv_obj_has_state(lv_event_get_target_obj(event), LV_STATE_CHECKED);
    task_event_group_signal(ctx->eventGroup, ctx->timeFormatChangedBit);
}

void onGpsSyncChanged(lv_event_t* event) {
    auto* ctx = static_cast<Context*>(lv_event_get_user_data(event));
    ctx->gpsSyncAtBoot = lv_obj_has_state(lv_event_get_target_obj(event), LV_STATE_CHECKED);
    task_event_group_signal(ctx->eventGroup, ctx->gpsSyncChangedBit);
}

void onTimeZonePressed(lv_event_t* event) {
    auto* ctx = static_cast<Context*>(lv_event_get_user_data(event));
    ctx->pendingTimeZoneDialogId = timezone::start(ctx->appInstanceId, true);
}

void onSelectDateFormatPressed(lv_event_t* event) {
    auto* ctx = static_cast<Context*>(lv_event_get_user_data(event));
    task_event_group_signal(ctx->eventGroup, ctx->selectDateFormatBit);
}

void startDateFormatSelection(Context* ctx) {
    const std::vector<std::string> items(std::begin(DATE_FORMATS), std::end(DATE_FORMATS));
    dialog::selection(ctx->appInstanceId, tr("Date format"), items, [](int32_t selected, void* userData) {
        auto* ctx = static_cast<Context*>(userData);
        ctx->dateFormatResult = selected;
        task_event_group_signal(ctx->eventGroup, ctx->dateFormatResultBit);
    }, ctx);
}

void onDateFormatSelectionResult(Context* ctx) {
    // Other results mean that the dialog was dismissed
    const int32_t selected = ctx->dateFormatResult;
    if (selected >= 0 && selected < static_cast<int32_t>(std::size(DATE_FORMATS))) {
        settings::updateSystemSettings([selected](settings::SystemSettings& sysSettings) {
            sysSettings.dateFormat = DATE_FORMATS[selected];
            return true;
        });
        lvgl_lock();
        if (ctx->dateFormatLabel != nullptr) {
            lv_label_set_text(ctx->dateFormatLabel, getDateFormat().c_str());
        }
        lvgl_unlock();
    }
}

/**
 * Creates a title with the setting's value below it, which take the width that the row's button leaves.
 * Texts that don't fit scroll.
 * @return the value label
 */
lv_obj_t* createTitleAndValue(lv_obj_t* row, const char* title) {
    auto* texts = lv_obj_create(row);
    lv_obj_set_height(texts, LV_SIZE_CONTENT);
    lv_obj_set_flex_grow(texts, 1);
    lv_obj_set_flex_flow(texts, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_all(texts, 0, LV_STATE_DEFAULT);
    lv_obj_set_style_pad_row(texts, 0, LV_STATE_DEFAULT);
    lv_obj_set_style_border_width(texts, 0, LV_STATE_DEFAULT);
    lv_obj_set_style_bg_opa(texts, LV_OPA_TRANSP, LV_STATE_DEFAULT);
    lv_obj_set_scrollable(texts, false);

    auto* title_label = lv_label_create(texts);
    lv_obj_set_width(title_label, LV_PCT(100));
    lv_label_set_long_mode(title_label, LV_LABEL_LONG_MODE_SCROLL_CIRCULAR);
    lv_label_set_text(title_label, title);

    auto* value_label = lv_label_create(texts);
    lv_obj_set_width(value_label, LV_PCT(100));
    lv_obj_set_style_text_font(value_label, lvgl_get_text_font(FONT_SIZE_SMALL), LV_STATE_DEFAULT);
    lv_label_set_long_mode(value_label, LV_LABEL_LONG_MODE_SCROLL_CIRCULAR);
    return value_label;
}

void createWidgets(lv_obj_t* parent, void* userData) {
    auto* ctx = static_cast<Context*>(userData);

    lv_obj_set_flex_flow(parent, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(parent, 0, LV_STATE_DEFAULT);

    auto* toolbar = lvgl_toolbar_create(parent, tr("Time & Date"));
    lvgl_toolbar_set_nav_action(toolbar, LV_SYMBOL_CLOSE, onBackPressed, ctx);

    auto* main_wrapper = lv_obj_create(parent);
    lv_obj_set_style_border_width(main_wrapper, 0, LV_STATE_DEFAULT);
    lv_obj_set_flex_flow(main_wrapper, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_width(main_wrapper, LV_PCT(100));
    lv_obj_set_flex_grow(main_wrapper, 1);

    // The rows are transparent, so the card provides the background
    auto* card = lvgl_card_create(main_wrapper);
    lv_obj_set_size(card, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(card, LV_FLEX_FLOW_COLUMN);

    // 24-hour format toggle

    auto* time_format_row = lv_obj_create(card);
    lv_obj_set_size(time_format_row, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(time_format_row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(time_format_row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_border_width(time_format_row, 0, LV_STATE_DEFAULT);
    lv_obj_set_style_pad_all(time_format_row, 0, LV_STATE_DEFAULT);
    lv_obj_set_style_bg_opa(time_format_row, LV_OPA_TRANSP, LV_STATE_DEFAULT);
    lv_obj_set_scrollable(time_format_row, false);

    auto* time_24h_label = lv_label_create(time_format_row);
    lv_label_set_text(time_24h_label, tr("24-hour format"));
    lv_obj_set_flex_grow(time_24h_label, 1);

    auto* time_24h_switch = lv_switch_create(time_format_row);
    lv_obj_add_event_cb(time_24h_switch, onTimeFormatChanged, LV_EVENT_VALUE_CHANGED, ctx);
    lv_obj_set_state(time_24h_switch, LV_STATE_CHECKED, ctx->timeFormat24h);

    // "Date format        MM/DD/YYYY [Select]"

    auto* date_format_row = lv_obj_create(card);
    lv_obj_set_size(date_format_row, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(date_format_row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(date_format_row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_border_width(date_format_row, 0, LV_STATE_DEFAULT);
    lv_obj_set_style_pad_all(date_format_row, 0, LV_STATE_DEFAULT);
    lv_obj_set_style_bg_opa(date_format_row, LV_OPA_TRANSP, LV_STATE_DEFAULT);
    lv_obj_set_scrollable(date_format_row, false);

    ctx->dateFormatLabel = createTitleAndValue(date_format_row, tr("Date format"));
    lv_label_set_text(ctx->dateFormatLabel, getDateFormat().c_str());

    auto* date_format_button = lv_button_create(date_format_row);
    auto* date_format_icon = lv_label_create(date_format_button);
    lv_obj_set_style_text_font(date_format_icon, lvgl_get_shared_icon_default_font(), LV_STATE_DEFAULT);
    lv_label_set_text(date_format_icon, LVGL_ICON_SHARED_LIST_ALT);
    lv_obj_add_event_cb(date_format_button, onSelectDateFormatPressed, LV_EVENT_SHORT_CLICKED, ctx);

    // "Satellite sync at boot          [switch]"

    if (ctx->hasGps) {
        auto* gps_sync_row = lv_obj_create(card);
        lv_obj_set_size(gps_sync_row, LV_PCT(100), LV_SIZE_CONTENT);
        lv_obj_set_flex_flow(gps_sync_row, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(gps_sync_row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_set_style_border_width(gps_sync_row, 0, LV_STATE_DEFAULT);
        lv_obj_set_style_pad_all(gps_sync_row, 0, LV_STATE_DEFAULT);
        lv_obj_set_style_bg_opa(gps_sync_row, LV_OPA_TRANSP, LV_STATE_DEFAULT);
        lv_obj_set_scrollable(gps_sync_row, false);

        ctx->gpsSyncLabel = createTitleAndValue(gps_sync_row, tr("Satellite sync at boot"));
        updateGpsSyncText(ctx);

        auto* gps_sync_switch = lv_switch_create(gps_sync_row);
        lv_obj_set_state(gps_sync_switch, LV_STATE_CHECKED, ctx->gpsSyncAtBoot);
        lv_obj_add_event_cb(gps_sync_switch, onGpsSyncChanged, LV_EVENT_VALUE_CHANGED, ctx);
        lvgl_grid_navigation_add(gps_sync_row);
    }

    // "Timezone           Europe/Brussels [Change]"

    auto* timezone_row = lv_obj_create(card);
    lv_obj_set_size(timezone_row, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(timezone_row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(timezone_row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_border_width(timezone_row, 0, LV_STATE_DEFAULT);
    lv_obj_set_style_pad_all(timezone_row, 0, LV_STATE_DEFAULT);
    lv_obj_set_style_bg_opa(timezone_row, LV_OPA_TRANSP, LV_STATE_DEFAULT);
    lv_obj_set_scrollable(timezone_row, false);

    ctx->timeZoneLabel = createTitleAndValue(timezone_row, tr("Timezone"));
    lv_label_set_text(ctx->timeZoneLabel, ctx->timeZoneName.empty() ? tr("not set") : ctx->timeZoneName.c_str());

    auto* timezone_button = lv_button_create(timezone_row);
    auto* timezone_icon = lv_label_create(timezone_button);
    lv_obj_set_style_text_font(timezone_icon, lvgl_get_shared_icon_default_font(), LV_STATE_DEFAULT);
    lv_label_set_text(timezone_icon, LVGL_ICON_SHARED_LIST_ALT);
    lv_obj_add_event_cb(timezone_button, onTimeZonePressed, LV_EVENT_SHORT_CLICKED, ctx);
}

void destroyWidgets(void* userData) {
    auto* ctx = static_cast<Context*>(userData);
    ctx->timeZoneLabel = nullptr;
    ctx->dateFormatLabel = nullptr;
    ctx->gpsSyncLabel = nullptr;
}

/** Saves the switches that changed, for the event group bits in @a flags */
void saveSwitches(Context* ctx, uint32_t flags) {
    if (flags & ctx->gpsSyncChangedBit) {
        settings::setGpsTimeSyncAtBoot(ctx->gpsSyncAtBoot);
    }
    if (flags & ctx->timeFormatChangedBit) {
        settings::setTimeFormat24Hour(ctx->timeFormat24h);
    }
}

int32_t appMain(int argc, char* argv[]) {
    uint32_t appInstanceId = app_scheduler_current_app_id();
    Context ctx {};
    ctx.appInstanceId = appInstanceId;

    TaskEventGroup event_group {};
    task_event_group_construct(&event_group);
    ctx.eventGroup = &event_group;
    check(task_event_group_claim_bit(&event_group, &ctx.selectDateFormatBit) == ERROR_NONE);
    check(task_event_group_claim_bit(&event_group, &ctx.dateFormatResultBit) == ERROR_NONE);
    check(task_event_group_claim_bit(&event_group, &ctx.gpsSyncChangedBit) == ERROR_NONE);
    check(task_event_group_claim_bit(&event_group, &ctx.timeFormatChangedBit) == ERROR_NONE);

    ctx.timeZoneName = settings::getTimeZoneName();
    ctx.timeFormat24h = settings::isTimeFormat24Hour();
    ctx.hasGps = device_exists_of_type(&GPS_TYPE);
    if (ctx.hasGps) {
        ctx.gpsSyncAtBoot = settings::isGpsTimeSyncAtBoot();
        ctx.locationEnabled = location_is_enabled();
    }

    AppEventSubscription sub {};
    check(app_event_subscribe(&sub, &event_group) == ERROR_NONE);

    WindowId window = window_manager_create_ext(appInstanceId, createWidgets, destroyWidgets, &ctx);

    bool shouldClose = false;
    while (!shouldClose) {
        uint32_t flags = 0;
        // Location settings can change while this app is buried, so the explanation of the GPS row is refreshed regularly
        task_event_group_wait_any(&event_group, &flags, ctx.hasGps ? pdMS_TO_TICKS(LOCATION_REFRESH_MS) : portMAX_DELAY);

        if (ctx.hasGps) {
            const bool locationEnabled = location_is_enabled();
            lvgl_lock();
            if (locationEnabled != ctx.locationEnabled) {
                ctx.locationEnabled = locationEnabled;
                updateGpsSyncText(&ctx);
            }
            lvgl_unlock();
        }

        if (flags & ctx.selectDateFormatBit) {
            startDateFormatSelection(&ctx);
        }
        if (flags & ctx.dateFormatResultBit) {
            onDateFormatSelectionResult(&ctx);
        }
        saveSwitches(&ctx, flags);

        AppEvent event {};
        while (app_event_poll(&sub, &event) == ERROR_NONE) {
            switch (event.type) {
                case APP_EVENT_CLOSE:
                    shouldClose = true;
                    break;
                case APP_EVENT_RESULT:
                    if (event.result.launch_id == ctx.pendingTimeZoneDialogId) {
                        ctx.pendingTimeZoneDialogId = 0;
                        if (event.result.result == 0 /* Ok */) {
                            const auto name = timezone::getLastName();
                            LOG_I(TAG, "Result name=%s code=%s", name.c_str(), timezone::getLastCode().c_str());
                            if (!name.empty()) {
                                lvgl_lock();
                                ctx.timeZoneName = name;
                                if (ctx.timeZoneLabel != nullptr) {
                                    lv_label_set_text(ctx.timeZoneLabel, name.c_str());
                                }
                                lvgl_unlock();
                            }
                        }
                    }
                    app_manager_stop(event.result.launch_id);
                    break;
                default:
                    break;
            }
            if (shouldClose) break;
        }
    }

    window_manager_remove(window);
    // A switch can change between the last wait and the removal of the window
    uint32_t flags = 0;
    task_event_group_wait_any(&event_group, &flags, 0);
    saveSwitches(&ctx, flags);

    check(app_event_unsubscribe(&sub) == ERROR_NONE);
    task_event_group_destruct(&event_group);

    return 0;
}

} // namespace

uint32_t start() {
    uint32_t instanceId = 0;
    AppStartContext context = app_start_context_for_manifest(&manifest);
    app_start_with_context(&context, &instanceId);
    return instanceId;
}

extern const ::AppManifest manifest = {
    .id = "tactility.timedatesettings",
    .name = "Time & Date",
    .category = APP_CATEGORY_SETTINGS,
    .location = { APP_LOCATION_MEMORY, reinterpret_cast<void*>(appMain) },
    .flags = 0,
    .stack = {}
};

} // namespace tt::app::timedatesettings
