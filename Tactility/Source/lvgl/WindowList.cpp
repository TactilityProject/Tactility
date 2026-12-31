#include <Tactility/lvgl/WindowList.h>

#include <Tactility/app/launcher/LauncherMode.h>
#include <Tactility/i18n/AppNames.h>

#include <app/manager.h>
#include <app/manifest.h>

#include <lvgl/fonts.h>
#include <lvgl/grid_navigation.h>
#include <lvgl/icons/shared.h>
#include <lvgl/lvgl.h>
#include <lvgl/theme.h>
#include <lvgl/widgets/card.h>
#include <lvgl/widgets/icon_button.h>
#include <lvgl/widgets/list.h>
#include <lvgl/widgets/statusbar.h>

#include <lvgl_window_manager/system_bars.h>
#include <lvgl_window_manager/window_manager.h>

#include <tactility/Memory.hpp>
#include <tactility/kernel_worker.h>
#include <tactility/log.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <string>
#include <vector>

namespace tt::lvgl {

constexpr auto* TAG = "WindowList";

/** How often the list is compared with the windows of the window manager */
constexpr uint32_t UPDATE_PERIOD_MS = 100;
/** Windows beyond this number aren't listed */
constexpr size_t WINDOW_LIMIT = 32;

/** These replace the whole screen, so the user doesn't switch to or from them */
constexpr const char* UNLISTED_APP_IDS[] = { "tactility.boot", "tactility.launcher", "tactility.setup", "tactility.touchcalibration" };

struct Icon {
    AppId appId;
    lv_draw_buf_t* image;
    bool recolor;
};

struct ListedWindow {
    WindowId id;
    AppId appId;
    bool minimized;
    bool topmost;
};

struct WindowList {
    lv_obj_t* statusbar = nullptr;
    lv_obj_t* container = nullptr;
    lv_timer_t* timer = nullptr;
    std::array<WindowInfo, WINDOW_LIMIT> infos {};
    size_t infoCount = 0;
    int32_t space = 0;
    /** In the order in which they were opened, so the buttons don't move when the user switches between windows */
    std::vector<ListedWindow> windows;
    std::vector<Icon> icons;
    /** The list of all windows is shown */
    bool overlayShown = false;
    /** The theme changed, and with it the colours of the icons */
    bool styleChanged = false;
};

/** Exists as long as the statusbar. Guarded by the LVGL lock. */
static WindowList* list = nullptr;

static uint32_t getIconSize() {
    return lvgl_get_statusbar_icon_font_height();
}

// The window manager must not be called with the LVGL lock held
static void requestWindow(kernel_worker_fn_t work, WindowId id) {
    if (kernel_worker_queue(work, reinterpret_cast<void*>(static_cast<uintptr_t>(id))) != ERROR_NONE) {
        LOG_E(TAG, "Failed to queue switching windows");
    }
}

static void showWindow(void* id) {
    window_manager_show(static_cast<WindowId>(reinterpret_cast<uintptr_t>(id)));
}

static void minimizeWindow(void* id) {
    window_manager_minimize(static_cast<WindowId>(reinterpret_cast<uintptr_t>(id)));
}

static const ListedWindow* findWindow(lv_event_t* event) {
    const auto id = static_cast<WindowId>(reinterpret_cast<uintptr_t>(lv_event_get_user_data(event)));
    const auto iterator = std::ranges::find(list->windows, id, &ListedWindow::id);
    return iterator != list->windows.end() ? &*iterator : nullptr;
}

static void onWindowPressed(lv_event_t* event) {
    if (const auto* window = findWindow(event); window != nullptr) {
        requestWindow(window->topmost ? minimizeWindow : showWindow, window->id);
    }
}

static const Icon* getIcon(const char* appId) {
    for (const auto& icon : list->icons) {
        if (strcmp(icon.appId, appId) == 0) {
            return &icon;
        }
    }
    Icon icon {};
    strncpy(icon.appId, appId, APP_MANIFEST_ID_LENGTH);
    icon.image = app::launcher::copyAppIcon(appId, getIconSize(), &icon.recolor);
    if (icon.image == nullptr) {
        return nullptr;
    }
    return &list->icons.emplace_back(icon);
}

static void createIcon(lv_obj_t* parent, const ListedWindow& window) {
    const Icon* icon = getIcon(window.appId);
    if (icon == nullptr) {
        lv_obj_t* label = lv_label_create(parent);
        lv_obj_set_style_text_font(label, lvgl_get_shared_icon_default_font(), LV_STATE_DEFAULT);
        lv_label_set_text(label, LVGL_ICON_SHARED_DEPLOYED_CODE);
        lv_obj_center(label);
        return;
    }
    lv_obj_t* image = lv_image_create(parent);
    lv_image_set_src(image, icon->image);
    lv_obj_center(image);
    if (icon->recolor) {
        lv_obj_set_style_image_recolor(image, lv_obj_get_style_text_color(parent, LV_PART_MAIN), LV_STATE_DEFAULT);
        lv_obj_set_style_image_recolor_opa(image, LV_OPA_COVER, LV_STATE_DEFAULT);
    }
    // Monochrome displays can't show a faded icon
    if (window.minimized && !lvgl_theme_is_mono()) {
        lv_obj_set_style_image_opa(image, LV_OPA_50, LV_STATE_DEFAULT);
    }
}

// region The list of all windows

static void onRowPressed(lv_event_t* event) {
    if (const auto* window = findWindow(event); window != nullptr && !window->topmost) {
        requestWindow(showWindow, window->id);
    }
    window_manager_overlay_hide();
}

static std::string getName(const char* appId) {
    ::AppManifest manifest;
    return app_manager_find_manifest(appId, &manifest) == ERROR_NONE ? i18n::getAppName(manifest) : std::string(appId);
}

static void createOverlay(lv_obj_t* parent, void*) {
    lv_obj_t* card = lvgl_card_create(parent);
    lv_obj_set_size(card, LV_PCT(80), LV_SIZE_CONTENT);
    lv_obj_set_style_max_width(card, LV_DPX(320), LV_STATE_DEFAULT);
    lv_obj_set_style_max_height(card, LV_PCT(90), LV_STATE_DEFAULT);
    lv_obj_set_flex_flow(card, LV_FLEX_FLOW_COLUMN);
    lv_obj_center(card);
    lvgl_grid_navigation_add(card);
    for (const auto& window : list->windows) {
        lv_obj_t* row = lvgl_list_add_button(card, nullptr, nullptr);
        lv_obj_set_style_pad_column(row, LV_DPX(8), LV_STATE_DEFAULT);
        createIcon(row, window);
        lv_obj_t* label = lv_label_create(row);
        lv_label_set_text(label, getName(window.appId).c_str());
        lv_label_set_long_mode(label, LV_LABEL_LONG_MODE_DOTS);
        lv_obj_set_flex_grow(label, 1);
        lv_obj_add_event_cb(row, onRowPressed, LV_EVENT_SHORT_CLICKED, reinterpret_cast<void*>(static_cast<uintptr_t>(window.id)));
    }
    lvgl_list_hide_last_divider(card);
}

static void onOverlayHidden(void*) {
    list->overlayShown = false;
}

static void onOverflowPressed(lv_event_t*) {
    list->overlayShown = window_manager_overlay_show(createOverlay, onOverlayHidden, nullptr) == ERROR_NONE;
}

// endregion

// region The buttons in the statusbar

struct ButtonSize {
    int32_t width;
    int32_t height;
};

static ButtonSize getButtonSize() {
    const auto iconSize = static_cast<int32_t>(getIconSize());
    if (system_bars_get_layout() == SYSTEM_BARS_LAYOUT_SIDE) {
        return { lv_obj_get_content_width(list->statusbar), iconSize + 2 * LV_DPX(5) };
    }
    if (system_bars_get_layout() == SYSTEM_BARS_LAYOUT_BOTTOM) {
        const int32_t size = lv_obj_get_content_height(list->statusbar);
        return { size, size };
    }
    return { iconSize + 2 * LV_DPX(5), lvgl_statusbar_get_height() };
}

static lv_obj_t* createButton(bool highlighted, lv_event_cb_t callback, WindowId id) {
    lv_obj_t* button = lvgl_icon_button_create_variant(list->container, highlighted ? LVGL_ICON_BUTTON_TONAL : LVGL_ICON_BUTTON_STANDARD);
    const auto size = getButtonSize();
    lv_obj_set_size(button, size.width, size.height);
    lv_obj_set_style_pad_all(button, 0, LV_STATE_DEFAULT);
    lv_obj_set_scroll_on_focus(button, false);
    // The container clips a ring around the button, so it is drawn inside of the button
    lv_obj_set_style_outline_pad(button, -LV_DPX(3), LV_STATE_FOCUS_KEY);
    lv_obj_add_event_cb(button, callback, LV_EVENT_SHORT_CLICKED, reinterpret_cast<void*>(static_cast<uintptr_t>(id)));
    return button;
}

/** @return how many buttons fit. The windows get half of the space that they share with the status icons, and at least one button. */
static size_t getButtonLimit() {
    const auto size = getButtonSize();
    const int32_t length = system_bars_get_layout() == SYSTEM_BARS_LAYOUT_SIDE ? size.height : size.width;
    if (list->space < length) {
        return 0;
    }
    const int32_t gap = lv_obj_get_style_pad_row(list->container, LV_PART_MAIN);
    return std::max<size_t>((list->space / 2 + gap) / (length + gap), 1);
}

static void createButtons() {
    lv_group_t* group = lv_obj_get_group(list->container);
    const bool focused = group != nullptr && lv_group_get_focused(group) == list->container;
    lv_obj_t* focusedButton = focused ? lvgl_grid_navigation_get_focused(list->container) : nullptr;
    const int32_t focusedIndex = focusedButton != nullptr ? lv_obj_get_index(focusedButton) : 0;
    const bool showSelection = focusedButton != nullptr && lv_obj_has_state(focusedButton, LV_STATE_FOCUS_KEY);

    lv_obj_clean(list->container);
    const size_t limit = getButtonLimit();
    const bool overflow = list->windows.size() > limit;
    const size_t shown = overflow ? (limit > 0 ? limit - 1 : 0) : list->windows.size();
    const auto topmost = static_cast<size_t>(std::ranges::find(list->windows, true, &ListedWindow::topmost) - list->windows.begin());
    for (size_t i = 0; i < shown; i++) {
        // The topmost window always has a button, in the last place when it doesn't fit
        const bool replaced = i + 1 == shown && topmost > i && topmost < list->windows.size();
        const auto& window = list->windows[replaced ? topmost : i];
        createIcon(createButton(window.topmost, onWindowPressed, window.id), window);
    }
    if (overflow && limit > 0) {
        lv_obj_t* label = lv_label_create(createButton(false, onOverflowPressed, 0));
        lv_obj_set_style_text_font(label, lvgl_get_shared_icon_default_font(), LV_STATE_DEFAULT);
        lv_label_set_text(label, LVGL_ICON_SHARED_SELECT_WINDOW_2);
        lv_obj_center(label);
    }
    const auto count = static_cast<int32_t>(lv_obj_get_child_count(list->container));
    lv_obj_set_hidden(list->container, count == 0);

    if (focused && count == 0) {
        lv_group_focus_next(group);
    } else if (focused) {
        lv_obj_t* button = lv_obj_get_child(list->container, std::min(focusedIndex, count - 1));
        lv_gridnav_set_focused(list->container, button, LV_ANIM_OFF);
        if (!showSelection) {
            lv_obj_remove_state(button, LV_STATE_FOCUS_KEY);
        }
    }
}

// endregion

static bool isListed(const char* appId) {
    return std::ranges::none_of(UNLISTED_APP_IDS, [appId](const char* unlisted) { return strcmp(unlisted, appId) == 0; });
}

static void updateWindows() {
    list->windows.clear();
    WindowId topmost = 0;
    for (size_t i = 0; i < list->infoCount; i++) {
        const auto& info = list->infos[i];
        if (!info.minimized) {
            topmost = info.id;
        }
        ListedWindow window { info.id, {}, info.minimized, false };
        // An app that was started from a file has no id
        app_manager_get_app_id(info.app_instance_id, window.appId, sizeof(window.appId));
        if (isListed(window.appId)) {
            list->windows.push_back(window);
        }
    }
    for (auto& window : list->windows) {
        window.topmost = window.id == topmost;
    }
    std::ranges::sort(list->windows, {}, &ListedWindow::id);
}

// No widget may show the icons that this deletes
static void deleteUnusedIcons() {
    std::erase_if(list->icons, [](const Icon& icon) {
        const bool used = std::ranges::any_of(list->windows, [&icon](const ListedWindow& window) { return strcmp(window.appId, icon.appId) == 0; });
        if (!used) {
            lv_draw_buf_destroy(icon.image);
        }
        return !used;
    });
}

// No widget may show the icons
static void deleteIcons() {
    for (const auto& icon : list->icons) {
        lv_draw_buf_destroy(icon.image);
    }
    list->icons.clear();
}

static bool isEqual(const WindowInfo& a, const WindowInfo& b) {
    return a.id == b.id && a.minimized == b.minimized;
}

static void onTimer(lv_timer_t*) {
    std::array<WindowInfo, WINDOW_LIMIT> infos;
    const size_t count = std::min(window_manager_get_windows(infos.data(), infos.size()), infos.size());
    const int32_t space = lvgl_statusbar_get_window_space(list->statusbar);
    const bool changed = count != list->infoCount || !std::equal(infos.begin(), infos.begin() + count, list->infos.begin(), isEqual);
    const bool styleChanged = list->styleChanged;
    if (!changed && !styleChanged && space == list->space) {
        return;
    }
    // Its rows refer to windows and icons that can be gone
    if ((changed || styleChanged) && list->overlayShown) {
        window_manager_overlay_hide();
    }
    if (changed) {
        list->infos = infos;
        list->infoCount = count;
        updateWindows();
    }
    list->space = space;
    if (styleChanged) {
        lv_obj_clean(list->container);
        deleteIcons();
        list->styleChanged = false;
    }
    createButtons();
    deleteUnusedIcons();
}

static void onStyleChanged(lv_event_t*) {
    list->styleChanged = true;
}

static void onContainerDeleted(lv_event_t*) {
    lv_timer_delete(list->timer);
    lv_obj_clean(list->container);
    deleteIcons();
    tt::deleteObject(list);
    list = nullptr;
}

void windowListCreate() {
    lv_obj_t* statusbar = system_bars_get_statusbar();
    lv_obj_t* container = statusbar != nullptr ? lvgl_statusbar_get_window_container(statusbar) : nullptr;
    if (container == nullptr) {
        return;
    }
    list = tt::newObject<WindowList>();
    if (list == nullptr) {
        LOG_E(TAG, "Out of memory");
        return;
    }
    list->statusbar = statusbar;
    list->container = container;
    list->timer = lv_timer_create(onTimer, UPDATE_PERIOD_MS, nullptr);
    lv_obj_add_event_cb(container, onStyleChanged, LV_EVENT_STYLE_CHANGED, nullptr);
    lv_obj_add_event_cb(container, onContainerDeleted, LV_EVENT_DELETE, nullptr);
}

}
