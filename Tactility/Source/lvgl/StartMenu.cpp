#include <Tactility/lvgl/StartMenu.h>

#include <Tactility/app/launcher/Launcher.h>
#include <Tactility/app/launcher/LauncherMode.h>
#include <Tactility/lvgl/AppRow.h>
#include <Tactility/lvgl/SystemMenu.h>
#include <Tactility/lvgl/SystemMenuPower.h>

#include <app/manager.h>
#include <app/manifest.h>

#include <localisation/tr.h>

#include <lvgl/fonts.h>
#include <lvgl/grid_navigation.h>
#include <lvgl/icons/shared.h>
#include <lvgl/lvgl.h>
#include <lvgl/devices/keyboard.h>
#include <lvgl/widgets/card.h>
#include <lvgl/widgets/chip.h>
#include <lvgl/widgets/icon_button.h>
#include <lvgl/widgets/list.h>

#include <lvgl_window_manager/system_bars.h>
#include <lvgl_window_manager/window_manager.h>

#include <tactility/Memory.hpp>
#include <tactility/log.h>

#include <algorithm>
#include <cstring>
#include <string>
#include <strings.h>
#include <vector>

namespace tt::lvgl {

constexpr auto* TAG = "StartMenu";

constexpr auto* SETTINGS_APP_ID = "tactility.settings";

/** When the categories are next to the apps */
constexpr int32_t CATEGORIES_WIDTH = LV_PCT(35);

/** A tab of the menu */
struct Category {
    const char* name;
    /** Ignored for the favourites */
    AppMenuCategory id;
    bool favourites;
};

constexpr Category CATEGORIES[] = {
    { tr_noop("Favourites"), APP_MENU_CATEGORY_OTHER, true },
    { tr_noop("Games"), APP_MENU_CATEGORY_GAMES, false },
    { tr_noop("Network"), APP_MENU_CATEGORY_NETWORK, false },
    { tr_noop("Media"), APP_MENU_CATEGORY_MEDIA, false },
    { tr_noop("Productivity"), APP_MENU_CATEGORY_PRODUCTIVITY, false },
    { tr_noop("Tools"), APP_MENU_CATEGORY_TOOLS, false },
    { tr_noop("Development"), APP_MENU_CATEGORY_DEVELOPMENT, false },
    { tr_noop("Electronics"), APP_MENU_CATEGORY_ELECTRONICS, false },
    { tr_noop("System"), APP_MENU_CATEGORY_SYSTEM, false },
    { tr_noop("Other"), APP_MENU_CATEGORY_OTHER, false },
};

struct Entry {
    std::string id;
    std::string name;
    AppMenuCategory category;
    bool favourite;
    /** Only found by searching, as the settings app lists them */
    bool setting;
};

/** Exists while the menu is shown. Guarded by the LVGL lock. */
struct StartMenu {
    std::vector<Entry> entries;
    lv_display_t* display = nullptr;
    lv_obj_t* categories = nullptr;
    lv_obj_t* list = nullptr;
    size_t category = 0;
    std::string query;
};

static StartMenu* menu = nullptr;

static bool isInCategory(const Entry& entry, const Category& category) {
    return !entry.setting && (category.favourites ? entry.favourite : entry.category == category.id);
}

static bool isShown(const Entry& entry) {
    if (menu->query.empty()) {
        return isInCategory(entry, CATEGORIES[menu->category]);
    }
    return strcasestr(entry.name.c_str(), menu->query.c_str()) != nullptr;
}

static AppMenuCategory getCategory(const char* appId) {
    ::AppManifest manifest;
    if (app_manager_find_manifest(appId, &manifest) != ERROR_NONE || manifest.menu_category > APP_MENU_CATEGORY_ELECTRONICS) {
        return APP_MENU_CATEGORY_OTHER;
    }
    return manifest.menu_category;
}

static void collectEntries() {
    for (const auto& item : app::launcher::APPS_MODE.collect()) {
        menu->entries.push_back({ item.id, item.name, getCategory(item.id.c_str()), item.highlighted, false });
    }
    for (const auto& item : app::launcher::SETTINGS_MODE.collect()) {
        menu->entries.push_back({ item.id, item.name, APP_MENU_CATEGORY_OTHER, false, true });
    }
}

static const Entry& getEntry(lv_event_t* event) {
    return menu->entries[reinterpret_cast<uintptr_t>(lv_event_get_user_data(event))];
}

static void onEntryPressed(lv_event_t* event) {
    app::launcher::startAppFromMenu(getEntry(event).id.c_str());
    window_manager_overlay_hide();
}

static void showActions(const Entry& entry) {
    // The entry is gone once the menu is hidden
    const Entry copy = entry;
    lv_indev_wait_release(lv_indev_active());
    window_manager_overlay_hide();
    app::launcher::showAppActions(copy.id.c_str(), copy.name.c_str());
}

static void onEntryLongPressed(lv_event_t* event) {
    showActions(getEntry(event));
}

// Keyboards that can't report a held key open the actions with a key
static void onEntryKey(lv_event_t* event) {
    const uint32_t key = lv_event_get_key(event);
    if (key == 'm' || key == 'M') {
        showActions(getEntry(event));
    }
}

static void updateList() {
    lv_obj_clean(menu->list);
    lv_obj_scroll_to_y(menu->list, 0, LV_ANIM_OFF);
    for (size_t i = 0; i < menu->entries.size(); i++) {
        const auto& entry = menu->entries[i];
        if (!isShown(entry)) {
            continue;
        }
        lv_obj_t* row = createAppRow(menu->list, entry.id.c_str(), entry.name.c_str(), LV_DPX(32));
        lv_obj_add_event_cb(row, onEntryPressed, LV_EVENT_SHORT_CLICKED, reinterpret_cast<void*>(i));
        if (!entry.setting) {
            lv_obj_add_event_cb(row, onEntryLongPressed, LV_EVENT_LONG_PRESSED, reinterpret_cast<void*>(i));
            lv_obj_add_event_cb(row, onEntryKey, LV_EVENT_KEY, reinterpret_cast<void*>(i));
        }
    }
    if (lv_obj_get_child_count(menu->list) == 0) {
        lv_obj_t* label = lv_label_create(menu->list);
        lv_label_set_text(label, tr("No results"));
    } else {
        lvgl_list_hide_last_divider(menu->list);
    }
}

static void updateChips() {
    const uint32_t count = lv_obj_get_child_count(menu->categories);
    for (uint32_t i = 0; i < count; i++) {
        lv_obj_t* chip = lv_obj_get_child(menu->categories, static_cast<int32_t>(i));
        const auto category = reinterpret_cast<uintptr_t>(lv_obj_get_user_data(chip));
        lv_obj_set_state(chip, LV_STATE_CHECKED, menu->query.empty() && category == menu->category);
    }
}

static void onCategoryPressed(lv_event_t* event) {
    menu->category = reinterpret_cast<uintptr_t>(lv_obj_get_user_data(lv_event_get_current_target_obj(event)));
    menu->query.clear();
    lv_obj_t* search = static_cast<lv_obj_t*>(lv_event_get_user_data(event));
    if (lv_textarea_get_text(search)[0] != '\0') {
        // Updates the list
        lv_textarea_set_text(search, "");
        return;
    }
    updateChips();
    updateList();
}

static void onQueryChanged(lv_event_t* event) {
    menu->query = lv_textarea_get_text(lv_event_get_target_obj(event));
    updateChips();
    updateList();
}

static void onSettingsPressed(lv_event_t*) {
    app::launcher::startAppFromMenu(SETTINGS_APP_ID);
    window_manager_overlay_hide();
}

static void onPowerPressed(lv_event_t*) {
    // Replaces this menu
    systemMenuTogglePower();
}

static void onResolutionChanged(lv_event_t*) {
    window_manager_overlay_hide();
}

static lv_obj_t* createContainer(lv_obj_t* parent, lv_flex_flow_t flow) {
    lv_obj_t* container = lv_obj_create(parent);
    lv_obj_remove_style_all(container);
    lv_obj_set_flex_flow(container, flow);
    lv_obj_set_style_pad_gap(container, LV_DPX(6), LV_STATE_DEFAULT);
    return container;
}

static void createHeaderButton(lv_obj_t* parent, const char* icon, lv_event_cb_t onPressed) {
    lv_obj_t* button = lvgl_icon_button_create(parent);
    lv_obj_t* label = lv_label_create(button);
    lv_obj_set_style_text_font(label, lvgl_get_shared_icon_default_font(), LV_STATE_DEFAULT);
    lv_label_set_text(label, icon);
    lv_obj_center(label);
    lv_obj_add_event_cb(button, onPressed, LV_EVENT_SHORT_CLICKED, nullptr);
}

/** The buttons are above the categories and the search field is above the apps, when these are next to each other. @return the search field */
static lv_obj_t* createHeader(lv_obj_t* parent, bool wide) {
    lv_obj_t* header = createContainer(parent, LV_FLEX_FLOW_ROW);
    lv_obj_set_size(header, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_flex_align(header, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_scrollable(header, false);

    lv_obj_t* buttons = createContainer(header, LV_FLEX_FLOW_ROW);
    lv_obj_set_size(buttons, wide ? CATEGORIES_WIDTH : LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_scrollable(buttons, false);
    createHeaderButton(buttons, LVGL_ICON_SHARED_SETTINGS, onSettingsPressed);
    if (systemMenuHasPowerOptions()) {
        createHeaderButton(buttons, LVGL_ICON_SHARED_POWER_SETTINGS_NEW, onPowerPressed);
    }
    lvgl_grid_navigation_add(buttons);

    lv_obj_t* search = lv_textarea_create(header);
    lv_textarea_set_placeholder_text(search, tr("Search apps and settings"));
    lv_textarea_set_one_line(search, true);
    lv_obj_set_flex_grow(search, 1);
    lv_obj_add_event_cb(search, onQueryChanged, LV_EVENT_VALUE_CHANGED, nullptr);
    return search;
}

/** Categories without apps are left out */
static void createCategories(lv_obj_t* parent, lv_obj_t* search, bool wide) {
    menu->categories = createContainer(parent, wide ? LV_FLEX_FLOW_COLUMN : LV_FLEX_FLOW_ROW);
    if (wide) {
        lv_obj_set_size(menu->categories, CATEGORIES_WIDTH, LV_PCT(100));
        lv_obj_set_scroll_dir(menu->categories, LV_DIR_VER);
    } else {
        lv_obj_set_size(menu->categories, LV_PCT(100), LV_SIZE_CONTENT);
        lv_obj_set_scroll_dir(menu->categories, LV_DIR_HOR);
    }
    lv_obj_set_scrollbar_mode(menu->categories, LV_SCROLLBAR_MODE_OFF);
    // The chips have a margin for their focus ring
    lv_obj_set_style_pad_gap(menu->categories, 0, LV_STATE_DEFAULT);
    menu->category = std::size(CATEGORIES) - 1;
    for (size_t i = 0; i < std::size(CATEGORIES); i++) {
        if (std::ranges::none_of(menu->entries, [i](const Entry& entry) { return isInCategory(entry, CATEGORIES[i]); })) {
            continue;
        }
        menu->category = std::min(menu->category, i);
        lv_obj_t* chip = lvgl_chip_create(menu->categories);
        lv_obj_set_style_border_width(chip, 0, LV_STATE_DEFAULT);
        if (wide) {
            lv_obj_set_width(chip, LV_PCT(100));
        }
        lv_obj_set_user_data(chip, reinterpret_cast<void*>(i));
        lv_label_set_text(lv_label_create(chip), tr(CATEGORIES[i].name));
        lv_obj_add_event_cb(chip, onCategoryPressed, LV_EVENT_SHORT_CLICKED, search);
    }
    lvgl_grid_navigation_add(menu->categories);
}

/** Puts the menu next to the button that opens it, which is at the bottom of the strip or at the start of the taskbar */
static void placeCard(lv_obj_t* card, bool wide) {
    const int32_t margin = LV_DPX(6);
    int32_t x = margin;
    int32_t y = margin;
    const lv_obj_t* statusbar = system_bars_get_statusbar();
    if (system_bars_get_layout() == SYSTEM_BARS_LAYOUT_SIDE) {
        x += lv_obj_get_width(statusbar);
    } else {
        y += lv_obj_get_height(statusbar);
    }
    const bool right = system_bars_get_alignment() == SYSTEM_BARS_ALIGNMENT_RIGHT;
    const int32_t width = lv_display_get_horizontal_resolution(menu->display);
    const int32_t height = lv_display_get_vertical_resolution(menu->display);
    lv_obj_set_width(card, std::min<int32_t>(width - x - margin, LV_DPX(wide ? 480 : 400)));
    lv_obj_set_height(card, LV_PCT(100));
    // The overlay gets lower while the on-screen keyboard is shown
    lv_obj_set_style_max_height(card, std::min<int32_t>(height - y - margin, LV_DPX(440)), LV_STATE_DEFAULT);
    lv_obj_align(card, right ? LV_ALIGN_BOTTOM_RIGHT : LV_ALIGN_BOTTOM_LEFT, right ? -x : x, -y);
}

static void createWidgets(lv_obj_t* parent, void*) {
    menu = tt::newObject<StartMenu>();
    if (menu == nullptr) {
        LOG_E(TAG, "Out of memory");
        return;
    }
    menu->display = lv_obj_get_display(parent);
    collectEntries();

    const bool wide = lv_display_get_horizontal_resolution(menu->display) > lv_display_get_vertical_resolution(menu->display);
    lv_obj_t* card = lvgl_card_create(parent);
    lv_obj_set_flex_flow(card, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(card, LV_DPX(8), LV_STATE_DEFAULT);
    lv_obj_set_scrollable(card, false);
    placeCard(card, wide);

    lv_obj_t* search = createHeader(card, wide);
    lv_obj_t* content = createContainer(card, wide ? LV_FLEX_FLOW_ROW : LV_FLEX_FLOW_COLUMN);
    lv_obj_set_width(content, LV_PCT(100));
    lv_obj_set_flex_grow(content, 1);
    lv_obj_set_scrollable(content, false);
    createCategories(content, search, wide);

    menu->list = createContainer(content, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_gap(menu->list, 0, LV_STATE_DEFAULT);
    lv_obj_set_size(menu->list, LV_PCT(100), LV_PCT(100));
    lv_obj_set_flex_grow(menu->list, 1);
    lvgl_grid_navigation_add(menu->list);
    updateChips();
    updateList();

    // With a keyboard, the user can type to search right away. The on-screen keyboard only shows when the field is pressed.
    lv_group_focus_obj(lvgl_software_keyboard_is_enabled() ? menu->categories : search);
    lv_display_add_event_cb(menu->display, onResolutionChanged, LV_EVENT_RESOLUTION_CHANGED, nullptr);
}

static void destroyWidgets(void*) {
    if (menu != nullptr) {
        lv_display_remove_event_cb_with_user_data(menu->display, onResolutionChanged, nullptr);
        tt::deleteObject(menu);
        menu = nullptr;
    }
}

void startMenuShow() {
    app::launcher::refreshAppIcons();
    window_manager_overlay_show(createWidgets, destroyWidgets, nullptr);
}

}
