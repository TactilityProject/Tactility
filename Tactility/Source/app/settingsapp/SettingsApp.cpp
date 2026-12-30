// SPDX-License-Identifier: Apache-2.0
#include <Tactility/app/launcher/Launcher.h>
#include <Tactility/app/launcher/LauncherMode.h>
#include <Tactility/lvgl/AppRow.h>

#include <app/event.h>
#include <app/manager.h>
#include <app/manifest.h>
#include <app/scheduler.h>

#include <localisation/tr.h>

#include <lvgl/fonts.h>
#include <lvgl/grid_navigation.h>
#include <lvgl/widgets/card.h>
#include <lvgl/widgets/list.h>

#include <lvgl_window_manager/window_manager.h>

#include <tactility/check.h>
#include <tactility/concurrent/task_event_group.h>

#include <algorithm>
#include <iterator>
#include <vector>

/** Lists the settings apps by subject. The start menu opens it, as the launcher shows the settings itself. */
namespace tt::app::settingsapp {

namespace {

struct Group {
    const char* name;
    /** In display order, unused places are NULL */
    const char* appIds[8];
};

// Apps that aren't in a group are listed below them
constexpr Group GROUPS[] = {
    { tr_noop("Connections"), { "tactility.wifimanage", "tactility.btmanage", "tactility.usbsettings", "tactility.meshsettings", "tactility.locationsettings", "tactility.grovesettings" } },
    { tr_noop("Display and sound"), { "tactility.display", "tactility.appearance", "tactility.soundsettings", "tactility.notificationsettings", "tactility.vibrationsettings", "tactility.ledstripsettings" } },
    { tr_noop("Input"), { "tactility.keyboardsettings", "tactility.trackballsettings", "tactility.touchcalibration" } },
    { tr_noop("System"), { "tactility.languagesettings", "tactility.timedatesettings", "tactility.power", "tactility.standbysettings", "tactility.softwaresettings", "tactility.development", "tactility.kernelsettings" } },
};

using Items = std::vector<TileGridItem>;

void onItemPressed(lv_event_t* event) {
    launcher::startAppFromMenu(static_cast<const char*>(lv_obj_get_user_data(lv_event_get_current_target_obj(event))));
}

/** @param[in] items they outlive the widgets */
void createGroup(lv_obj_t* parent, const char* name, const std::vector<const TileGridItem*>& items) {
    if (items.empty()) {
        return;
    }
    auto* title = lv_label_create(parent);
    lv_obj_set_style_text_font(title, lvgl_get_text_font(FONT_SIZE_SMALL), LV_STATE_DEFAULT);
    lv_label_set_text(title, name);

    auto* card = lvgl_card_create(parent);
    lv_obj_set_size(card, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_style_pad_all(card, 0, LV_STATE_DEFAULT);

    auto* list = lvgl_list_create(card);
    lv_obj_set_size(list, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_style_bg_opa(list, LV_OPA_TRANSP, LV_STATE_DEFAULT);
    lv_obj_set_style_border_width(list, 0, LV_STATE_DEFAULT);
    // As high as a row without an icon
    const int32_t iconSize = lv_font_get_line_height(lvgl_get_text_font(FONT_SIZE_DEFAULT));
    for (const auto* item : items) {
        auto* row = lvgl::createAppRow(list, item->id.c_str(), item->name.c_str(), iconSize);
        lv_obj_set_user_data(row, const_cast<char*>(item->id.c_str()));
        lv_obj_add_event_cb(row, onItemPressed, LV_EVENT_SHORT_CLICKED, nullptr);
    }
    lvgl_list_hide_last_divider(list);
    lvgl_grid_navigation_add(list);
}

void createWidgets(lv_obj_t* parent, AppInstanceId appInstanceId, const Items& items) {
    lv_obj_set_flex_flow(parent, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(parent, 0, LV_STATE_DEFAULT);
    window_manager_toolbar_create(parent, appInstanceId, tr("Settings"));

    auto* wrapper = lv_obj_create(parent);
    lv_obj_set_style_border_width(wrapper, 0, LV_STATE_DEFAULT);
    lv_obj_set_flex_flow(wrapper, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_width(wrapper, LV_PCT(100));
    lv_obj_set_flex_grow(wrapper, 1);

    std::vector<const TileGridItem*> remaining;
    for (const auto& item : items) {
        remaining.push_back(&item);
    }
    for (const auto& group : GROUPS) {
        std::vector<const TileGridItem*> members;
        for (const char* appId : group.appIds) {
            const auto iterator = std::ranges::find_if(remaining, [appId](const auto* item) { return appId != nullptr && item->id == appId; });
            if (iterator != remaining.end()) {
                members.push_back(*iterator);
                remaining.erase(iterator);
            }
        }
        createGroup(wrapper, tr(group.name), members);
    }
    createGroup(wrapper, tr("Other"), remaining);
}

int32_t appMain(int, char*[]) {
    const AppInstanceId appInstanceId = app_scheduler_current_app_id();
    TaskEventGroup eventGroup {};
    task_event_group_construct(&eventGroup);
    AppEventSubscription appEvents {};
    check(app_event_subscribe(&appEvents, &eventGroup) == ERROR_NONE);

    // Replaced while there are no widgets, which refer to it
    Items items;
    WindowId window = 0;
    const bool opened = window_manager_open(appInstanceId, &eventGroup, &window, nullptr) == ERROR_NONE;
    bool shouldClose = !opened;
    while (!shouldClose) {
        task_event_group_wait_any(&eventGroup, nullptr, portMAX_DELAY);
        AppEvent event {};
        while (app_event_poll(&appEvents, &event) == ERROR_NONE) {
            shouldClose |= event.type == APP_EVENT_CLOSE;
        }
        WindowContent content {};
        if (!shouldClose && window_manager_begin(window, &content)) {
            if (content.is_new) {
                items = launcher::SETTINGS_MODE.collect();
                createWidgets(content.root, appInstanceId, items);
            }
            window_manager_end(window);
        }
    }

    if (opened) {
        window_manager_close(window);
    }
    check(app_event_unsubscribe(&appEvents) == ERROR_NONE);
    task_event_group_destruct(&eventGroup);
    return opened ? 0 : -1;
}

} // namespace

extern const ::AppManifest manifest = {
    .id = "tactility.settings",
    .name = "Settings",
    .category = APP_CATEGORY_SYSTEM,
    .location = { APP_LOCATION_MEMORY, reinterpret_cast<void*>(appMain) },
    .flags = APP_MANIFEST_FLAG_HIDDEN | APP_MANIFEST_FLAG_SINGLE_INSTANCE,
    .stack = {}
};

} // namespace tt::app::settingsapp
