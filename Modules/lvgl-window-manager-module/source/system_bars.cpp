// SPDX-License-Identifier: Apache-2.0
#include "system_bars_internal.h"
#include "window_manager_internal.h"

#include <lvgl_window_manager/system_bars.h>
#include <lvgl_window_manager/window_manager.h>

#include <lvgl/devices/pointer_private.h>
#include <lvgl/fonts.h>
#include <lvgl/grid_navigation.h>
#include <lvgl/icons/shared.h>
#include <lvgl/insets.h>
#include <lvgl/theme.h>
#include <lvgl/widgets/icon_button.h>
#include <lvgl/widgets/statusbar.h>

#include <tactility/Memory.hpp>

#include <algorithm>

namespace {

// Where the press of a pointer device started, for swipes from the top edge
struct PointerPress {
    lv_indev_t* indev;
    lv_point_t point;
    /** The height of the swipe zone at the top edge for this press */
    int32_t zoneHeight;
};

constexpr size_t POINTER_PRESS_COUNT = 4;

// How much of the background the taskbar or the strip covers. Its text must stay readable on every background.
constexpr lv_opa_t BAR_OPACITY = LV_OPA_60;
// The state of the statusbar as a taskbar or a strip, which the theme gives a background
constexpr lv_state_t BAR_STATE = LV_STATE_USER_1;

// The state of the system bars while the root layout exists. Guarded by the LVGL lock.
struct SystemBarsState {
    /** Behind everything else, hidden while there is no image */
    lv_obj_t* background = nullptr;
    lv_obj_t* container = nullptr;
    lv_obj_t* statusbar = nullptr;
    lv_obj_t* appContainer = nullptr;
    lv_obj_t* pageBar = nullptr;
    lv_obj_t* mainButton = nullptr;
    lv_obj_t* mainIcon = nullptr;
    /** Shown instead of the main icon while the button opens the start menu. NULL when there is no image for it. */
    lv_obj_t* startMenuImage = nullptr;
    lv_obj_t* previousButton = nullptr;
    lv_obj_t* previousIcon = nullptr;
    lv_obj_t* nextButton = nullptr;
    lv_obj_t* nextIcon = nullptr;
    lv_obj_t* notificationButton = nullptr;
    lv_obj_t* notificationIcon = nullptr;
    lv_display_t* display = nullptr;
    SystemBarsLayout layout = SYSTEM_BARS_LAYOUT_SPLIT;
    SystemBarsAlignment alignment = SYSTEM_BARS_ALIGNMENT_LEFT;
    bool applied = false;
    /** The main button opens the start menu */
    bool hasStartMenu = false;
    PointerPress presses[POINTER_PRESS_COUNT] = {};
    /** The page of the window that has the focus, or NULL */
    SystemBarsPage* windowPage = nullptr;
    /** Shown when no window has the focus */
    SystemBarsPage emptyPage;
    SystemBarsPage dialogPage;
    bool dialogPageShown = false;
};

// Set before the window manager starts, and small
SystemBarsConfig config = {};

// Kept here, as the button is created later than the first request to show it
bool notificationVisible = false;
bool notificationUnread = false;

// Allocated when the root layout is created and freed when it's detached, so it takes no memory while the system bars aren't shown
SystemBarsState* state = nullptr;

// The page that is changed instead of the shown one, or NULL. Guarded by the LVGL lock.
SystemBarsPage* targetPage = nullptr;

// Call these two only while the state exists
SystemBarsPage& getShownPage() {
    if (state->dialogPageShown) {
        return state->dialogPage;
    }
    return state->windowPage != nullptr ? *state->windowPage : state->emptyPage;
}

SystemBarsPage& getTargetPage() {
    return targetPage != nullptr ? *targetPage : getShownPage();
}

bool isInside(lv_obj_t* obj, lv_obj_t* ancestor) {
    for (lv_obj_t* current = obj; current != nullptr; current = lv_obj_get_parent(current)) {
        if (current == ancestor) {
            return true;
        }
    }
    return false;
}

// The distance from the display's edge along its curved corner where the curve has moved inward by at most the given amount
int32_t cornerClearance(int32_t maxInset, int32_t radius) {
    for (int32_t y = 0; y <= radius; y++) {
        if (lvgl_display_get_row_inset(state->display, y) <= maxInset) {
            return y;
        }
    }
    return radius;
}

// On rounded displays the bars are made thick enough to cover the corners, so the apps get a rectangular area:
// the top and page bar in the split layout, and the strip and a margin on the opposite side in the side layout.
void applyRoundedInsets() {
    DisplayShape shape;
    lvgl_display_get_shape(state->display, &shape);
    int32_t radius = 0;
    if (shape.shape == DISPLAY_SHAPE_ROUNDED) {
        radius = std::min<int32_t>(shape.corner_radius, std::min(lv_display_get_horizontal_resolution(state->display), lv_display_get_vertical_resolution(state->display)) / 2);
    }

    lv_obj_remove_local_style_prop(state->statusbar, LV_STYLE_MIN_WIDTH, LV_PART_MAIN);
    lv_obj_remove_local_style_prop(state->statusbar, LV_STYLE_MIN_HEIGHT, LV_PART_MAIN);
    lv_obj_set_height(state->pageBar, LV_SIZE_CONTENT);
    lv_obj_set_style_pad_left(state->container, 0, LV_STATE_DEFAULT);
    lv_obj_set_style_pad_right(state->container, 0, LV_STATE_DEFAULT);
    lv_obj_set_style_pad_top(state->container, 0, LV_STATE_DEFAULT);
    lv_obj_set_style_pad_bottom(state->container, 0, LV_STATE_DEFAULT);
    lvgl_statusbar_set_side_insets(state->statusbar, 0, 0);
    if (radius == 0) {
        return;
    }

    if (state->layout == SYSTEM_BARS_LAYOUT_SIDE) {
        lv_obj_set_style_min_width(state->statusbar, radius, LV_STATE_DEFAULT);
        // The corners on the strip's side cut off the top and bottom of its content,
        // so it starts where the curve has moved in as far as the strip's own padding
        const int32_t clearance = cornerClearance(LV_DPX(2), radius);
        lvgl_statusbar_set_side_insets(state->statusbar, clearance, clearance);
        LvglInsets insets;
        lvgl_display_get_insets(state->display, &insets);
        // The apps keep the diagonal inset from the opposite edge, which is enough to keep their corners inside the curve
        if (state->alignment == SYSTEM_BARS_ALIGNMENT_RIGHT) {
            lv_obj_set_style_pad_left(state->container, insets.top, LV_STATE_DEFAULT);
        } else {
            lv_obj_set_style_pad_right(state->container, insets.top, LV_STATE_DEFAULT);
        }
    } else {
        // The apps' corners may stay slightly inside the curve, which keeps the bars thinner than the radius
        const int32_t thickness = cornerClearance(LV_DPX(8), radius);
        lv_obj_set_style_min_height(state->statusbar, thickness, LV_STATE_DEFAULT);
        // Keeps the clock and the icons clear of the curve along the whole bar. The spacer in the bar absorbs the width.
        lv_obj_set_style_pad_hor(state->statusbar, LV_DPX(2) + radius, LV_STATE_DEFAULT);
        if (state->layout == SYSTEM_BARS_LAYOUT_BOTTOM) {
            lv_obj_set_style_pad_top(state->container, thickness, LV_STATE_DEFAULT);
        } else if (lv_obj_is_hidden(state->pageBar)) {
            lv_obj_set_style_pad_bottom(state->container, thickness, LV_STATE_DEFAULT);
        } else {
            // A fixed height keeps the buttons vertically centered in the bar
            lv_obj_update_layout(state->pageBar);
            lv_obj_set_height(state->pageBar, std::max(thickness, lv_obj_get_height(state->pageBar)));
        }
    }
}

// The page bar is only shown when it has a button to show
void updatePageBarVisibility() {
    if (state->pageBar == nullptr) {
        return;
    }
    bool hasButton = false;
    const uint32_t count = lv_obj_get_child_count(state->pageBar);
    for (uint32_t i = 0; i < count && !hasButton; i++) {
        lv_obj_t* child = lv_obj_get_child(state->pageBar, static_cast<int32_t>(i));
        hasButton = !lv_obj_is_hidden(child) && lv_obj_is_clickable(child);
    }
    lv_obj_set_hidden(state->pageBar, !hasButton);
    applyRoundedInsets();
}

void applyToButtons(const SystemBarsPage& page, bool visible, lv_obj_t* main, lv_obj_t* previous, lv_obj_t* next) {
    if (!page.mainIcon.empty()) {
        lv_label_set_text(lv_obj_get_child(main, 0), page.mainIcon.c_str());
    }
    lv_obj_set_hidden(main, !visible || page.mainIcon.empty());
    lv_obj_set_hidden(previous, !visible || !page.pageButtonsVisible);
    lv_obj_set_hidden(next, !visible || !page.pageButtonsVisible);
}

void applyShownPage() {
    const auto& page = getShownPage();
    applyToButtons(page, page.headerMainButton == nullptr, state->mainButton, state->previousButton, state->nextButton);
    if (state->hasStartMenu) {
        lv_label_set_text(state->mainIcon, LVGL_ICON_SHARED_APPS);
        lv_obj_set_hidden(state->mainButton, false);
    }
    if (state->startMenuImage != nullptr) {
        lv_obj_set_hidden(state->startMenuImage, !state->hasStartMenu);
        lv_obj_set_hidden(state->mainIcon, state->hasStartMenu);
    }
    updatePageBarVisibility();
}

void applyPage(const SystemBarsPage& page) {
    if (page.headerMainButton != nullptr) {
        applyToButtons(page, true, page.headerMainButton, page.headerPreviousButton, page.headerNextButton);
    }
    if (&page == &getShownPage()) {
        applyShownPage();
    }
}

// The buttons in the header of a window have its page as their user data
const SystemBarsPage& getPressedPage(lv_event_t* event) {
    const auto* page = static_cast<const SystemBarsPage*>(lv_event_get_user_data(event));
    return page != nullptr ? *page : getShownPage();
}

void onHeaderButtonDeleted(lv_event_t* event) {
    auto* page = static_cast<SystemBarsPage*>(lv_event_get_user_data(event));
    const lv_obj_t* button = lv_event_get_target_obj(event);
    // The window can have a newer header
    if (button != page->headerMainButton && button != page->headerPreviousButton && button != page->headerNextButton) {
        return;
    }
    page->headerMainButton = nullptr;
    page->headerPreviousButton = nullptr;
    page->headerNextButton = nullptr;
    if (state != nullptr) {
        applyPage(*page);
    }
}

void onMainPressed(lv_event_t* event) {
    if (lv_event_get_user_data(event) == nullptr && state->hasStartMenu) {
        config.show_start_menu();
        return;
    }
    const auto& page = getPressedPage(event);
    if (page.onMain != nullptr) {
        page.onMain(page.mainUserData);
    }
}

// The bar remembers a focused button that was hidden since, so a hidden button can still receive a key
void onPreviousPressed(lv_event_t* event) {
    const auto& page = getPressedPage(event);
    if (page.onPrevious != nullptr && page.pageButtonsVisible) {
        page.onPrevious(page.pageUserData);
    }
}

void onNotificationPressed(lv_event_t* /*event*/) {
    if (config.show_notifications != nullptr && !lv_obj_is_hidden(state->notificationButton)) {
        config.show_notifications();
    }
}

void onNextPressed(lv_event_t* event) {
    const auto& page = getPressedPage(event);
    if (page.onNext != nullptr && page.pageButtonsVisible) {
        page.onNext(page.pageUserData);
    }
}

lv_obj_t* findFirstButton(lv_obj_t* bar) {
    const uint32_t count = lv_obj_get_child_count(bar);
    for (uint32_t i = 0; i < count; i++) {
        lv_obj_t* child = lv_obj_get_child(bar, static_cast<int32_t>(i));
        if (!lv_obj_is_hidden(child) && lv_obj_is_clickable(child)) {
            return child;
        }
    }
    return nullptr;
}

// Keys enter the page bar on the previous page button, or on the first visible button when it's hidden.
// In the strip they enter on its first button, which is the notifications button, so the keys go down the strip in order.
void onPageBarFocused(lv_event_t* /*event*/) {
    // Deleting the window's widgets after the system bars were detached still moves the focus, onto the page bar too
    if (state == nullptr) {
        return;
    }
    lv_obj_t* current = lvgl_grid_navigation_get_focused(state->pageBar);
    const bool strip = state->layout == SYSTEM_BARS_LAYOUT_SIDE;
    lv_obj_t* target = (strip || lv_obj_is_hidden(state->previousButton)) ? findFirstButton(state->pageBar) : state->previousButton;
    if (current == nullptr || target == nullptr || target == current) {
        return;
    }
    // Only keys show the selection, the bar's previously focused child can be stale
    lv_indev_t* indev = lv_indev_active();
    const lv_indev_type_t type = indev != nullptr ? lv_indev_get_type(indev) : LV_INDEV_TYPE_NONE;
    const bool showSelection = type == LV_INDEV_TYPE_KEYPAD || type == LV_INDEV_TYPE_ENCODER;
    lv_gridnav_set_focused(state->pageBar, target, LV_ANIM_OFF);
    if (!showSelection) {
        lv_obj_remove_state(target, LV_STATE_FOCUS_KEY);
    }
}

// In the strip, the key towards the app moves the focus to the first widget outside of the strip, and the other key stays at the screen's edge
void onStripKey(lv_event_t* event) {
    if (state == nullptr) {
        return;
    }
    const uint32_t key = lv_event_get_key(event);
    const bool right = state->alignment == SYSTEM_BARS_ALIGNMENT_RIGHT;
    if (key == (right ? LV_KEY_LEFT : LV_KEY_RIGHT)) {
        lv_group_t* group = lv_obj_get_group(state->pageBar);
        if (group != nullptr) {
            const uint32_t count = lv_group_get_obj_count(group);
            for (uint32_t i = 0; i < count; i++) {
                lv_group_focus_next(group);
                if (!isInside(lv_group_get_focused(group), state->statusbar)) {
                    break;
                }
            }
        }
        lv_event_stop_processing(event);
    } else if (key == (right ? LV_KEY_RIGHT : LV_KEY_LEFT)) {
        lv_event_stop_processing(event);
    }
}

// The keys visit the page bar after the window's widgets, except in a strip on the left, where they visit it before them
void placePageBarInGroup() {
    lv_group_t* group = lv_obj_get_group(state->pageBar);
    if (group == nullptr) {
        return;
    }
    const uint32_t count = lv_group_get_obj_count(group);
    int32_t current = -1;
    for (uint32_t i = 0; i < count; i++) {
        if (lv_group_get_obj_by_index(group, i) == state->pageBar) {
            current = static_cast<int32_t>(i);
            break;
        }
    }
    if (current < 0) {
        return;
    }
    int32_t target = static_cast<int32_t>(count) - 1;
    if (state->layout == SYSTEM_BARS_LAYOUT_SIDE && state->alignment == SYSTEM_BARS_ALIGNMENT_LEFT) {
        // Before the first widget that isn't in the statusbar
        int32_t index = 0;
        for (uint32_t i = 0; i < count; i++) {
            lv_obj_t* obj = lv_group_get_obj_by_index(group, i);
            if (obj == state->pageBar) {
                continue;
            }
            if (!isInside(obj, state->statusbar)) {
                break;
            }
            index++;
        }
        target = index;
    }
    // Swapping also swaps the focus
    lv_obj_t* focused = lv_group_get_focused(group);
    while (current != target) {
        const int32_t next = current < target ? current + 1 : current - 1;
        lv_group_swap_obj(state->pageBar, lv_group_get_obj_by_index(group, static_cast<uint32_t>(next)));
        current = next;
    }
    if (focused != nullptr && lv_group_get_focused(group) != focused) {
        lv_group_focus_obj(focused);
    }
}

// The target of a pointer device's own events is the device
lv_indev_t* getEventIndev(lv_event_t* event) {
    return static_cast<lv_indev_t*>(lv_event_get_current_target(event));
}

// A swipe down that starts within about 5 mm of the top edge opens the system menu. One dp is 1/160 inch, so 5 mm is 31.5 dp.
int32_t getMenuSwipeZoneHeight() {
    return LV_DPX(32);
}

// A window at the top edge can be moved by the part of its toolbar below this
int32_t getMenuSwipeZoneHeightOnWindow() {
    return getMenuSwipeZoneHeight() / 2;
}

// The split layout has the statusbar at the top edge
bool hasMenuSwipeZone() {
    return state->layout != SYSTEM_BARS_LAYOUT_SPLIT;
}

// The origin of the press of a pointer device, kept until that device presses again
PointerPress* findPress(lv_indev_t* indev) {
    for (auto& press : state->presses) {
        if (press.indev == indev) {
            return &press;
        }
    }
    return nullptr;
}

void onPointerPressed(lv_event_t* event) {
    lv_indev_t* indev = getEventIndev(event);
    PointerPress* press = findPress(indev);
    if (press == nullptr) {
        press = findPress(nullptr);
    }
    if (press != nullptr) {
        auto* target = static_cast<lv_obj_t*>(lv_event_get_param(event));
        press->indev = indev;
        lv_indev_get_point(indev, &press->point);
        press->zoneHeight = window_manager_find_movable_locked(target) != nullptr ? getMenuSwipeZoneHeightOnWindow() : getMenuSwipeZoneHeight();
        window_manager_raise_locked(target);
    }
}

// Another device can get the same address later
void onPointerDeleted(lv_event_t* event) {
    if (PointerPress* press = findPress(getEventIndev(event)); press != nullptr) {
        *press = {};
    }
}

// Without a statusbar at the top edge to swipe down from, so a swipe down that starts there opens the system menu
void onPointerReleased(lv_event_t* event) {
    lv_indev_t* indev = getEventIndev(event);
    PointerPress* press = findPress(indev);
    if (press == nullptr) {
        return;
    }
    if (!hasMenuSwipeZone() || window_manager_get_active_layer() != WINDOW_LAYER_APP || config.show_menu == nullptr) {
        return;
    }
    lv_point_t point;
    lv_indev_get_point(indev, &point);
    const int32_t edge = getMenuSwipeZoneHeight();
    const int32_t dy = point.y - press->point.y;
    const int32_t dx = point.x - press->point.x;
    if (press->point.y <= press->zoneHeight && dy >= edge * 2 && dy > 2 * LV_ABS(dx)) {
        // The release must not click the widget below the pointer
        lv_indev_reset(indev, nullptr);
        config.show_menu(press->point.x);
    }
}

void forEachPointer(void (*action)(lv_indev_t* indev)) {
    for (lv_indev_t* indev = lv_indev_get_next(nullptr); indev != nullptr; indev = lv_indev_get_next(indev)) {
        if (lv_indev_get_type(indev) == LV_INDEV_TYPE_POINTER) {
            action(indev);
        }
    }
}

void removePointerCallbacks(lv_indev_t* indev) {
    lv_indev_remove_event_cb_with_user_data(indev, onPointerPressed, nullptr);
    lv_indev_remove_event_cb_with_user_data(indev, onPointerReleased, nullptr);
    lv_indev_remove_event_cb_with_user_data(indev, onPointerDeleted, nullptr);
}

void addPointerCallbacks(lv_indev_t* indev) {
    removePointerCallbacks(indev);
    lv_indev_add_event_cb(indev, onPointerPressed, LV_EVENT_PRESSED, nullptr);
    lv_indev_add_event_cb(indev, onPointerReleased, LV_EVENT_RELEASED, nullptr);
    lv_indev_add_event_cb(indev, onPointerDeleted, LV_EVENT_DELETE, nullptr);
}

void onResolutionChanged(lv_event_t* /*event*/) {
    system_bars_refresh();
}

// The monochrome theme has no tints, so a line separates the strip or the taskbar from the app
void applySeparator(SystemBarsLayout layout) {
    lv_obj_remove_local_style_prop(state->statusbar, LV_STYLE_BORDER_SIDE, LV_PART_MAIN);
    lv_obj_remove_local_style_prop(state->statusbar, LV_STYLE_BORDER_WIDTH, LV_PART_MAIN);
    lv_obj_remove_local_style_prop(state->statusbar, LV_STYLE_BORDER_COLOR, LV_PART_MAIN);
    lv_obj_remove_local_style_prop(state->statusbar, LV_STYLE_BORDER_OPA, LV_PART_MAIN);
    if (layout != SYSTEM_BARS_LAYOUT_SPLIT && lvgl_theme_is_mono()) {
        const lv_border_side_t stripSide = state->alignment == SYSTEM_BARS_ALIGNMENT_RIGHT ? LV_BORDER_SIDE_LEFT : LV_BORDER_SIDE_RIGHT;
        lv_obj_set_style_border_side(state->statusbar, layout == SYSTEM_BARS_LAYOUT_BOTTOM ? LV_BORDER_SIDE_TOP : stripSide, LV_STATE_DEFAULT);
        lv_obj_set_style_border_width(state->statusbar, 1, LV_STATE_DEFAULT);
        lv_obj_set_style_border_color(state->statusbar, lv_obj_get_style_text_color(state->statusbar, LV_PART_MAIN), LV_STATE_DEFAULT);
        lv_obj_set_style_border_opa(state->statusbar, LV_OPA_COVER, LV_STATE_DEFAULT);
    }
}

// The page buttons point left and right in a row, and up and down in the strip
void applyPageButtonIcons(bool side) {
    lv_label_set_text(state->previousIcon, side ? LVGL_ICON_SHARED_KEYBOARD_ARROW_UP : LVGL_ICON_SHARED_KEYBOARD_ARROW_LEFT);
    lv_label_set_text(state->nextIcon, side ? LVGL_ICON_SHARED_KEYBOARD_ARROW_DOWN : LVGL_ICON_SHARED_KEYBOARD_ARROW_RIGHT);
}

// The page bar is below the app container in the split layout, at the bottom of the statusbar strip in the side layout, and
// at the start of the taskbar in the bottom layout
void applyPageBarLayout(SystemBarsLayout layout) {
    lv_obj_t* bar = state->pageBar;
    const bool side = layout == SYSTEM_BARS_LAYOUT_SIDE;
    const bool bottom = layout == SYSTEM_BARS_LAYOUT_BOTTOM;
    applyPageButtonIcons(side);
    if (side) {
        lv_obj_set_parent(bar, lvgl_statusbar_get_action_container(state->statusbar));
        lv_obj_set_size(bar, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
        lv_obj_set_flex_flow(bar, LV_FLEX_FLOW_COLUMN);
        // The strip has its own background
        lv_obj_set_style_bg_opa(bar, LV_OPA_TRANSP, LV_STATE_DEFAULT);
        // The buttons are close together, like the statusbar's icons above them
        lv_obj_set_style_pad_row(bar, 2, LV_STATE_DEFAULT);
        // The notifications are above the page buttons, and the main action is below them
        lv_obj_move_to_index(state->notificationButton, 0);
        lv_obj_move_to_index(state->mainButton, -1);
        lv_obj_remove_event_cb(bar, onStripKey);
        lv_obj_add_event_cb(bar, onStripKey, static_cast<lv_event_code_t>(LV_EVENT_KEY | LV_EVENT_PREPROCESS), nullptr);
    } else {
        if (bottom) {
            lv_obj_set_parent(bar, lvgl_statusbar_get_action_container(state->statusbar));
        } else {
            lv_obj_set_parent(bar, state->container);
            lv_obj_move_to_index(bar, lv_obj_get_index(state->appContainer) + 1);
        }
        lv_obj_set_size(bar, bottom ? LV_SIZE_CONTENT : LV_PCT(100), LV_SIZE_CONTENT);
        const bool right = state->alignment == SYSTEM_BARS_ALIGNMENT_RIGHT;
        lv_obj_set_flex_flow(bar, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(bar, right ? LV_FLEX_ALIGN_END : LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_remove_local_style_prop(bar, LV_STYLE_BG_OPA, LV_PART_MAIN);
        if (bottom) {
            // The taskbar has its own background
            lv_obj_set_style_bg_opa(bar, LV_OPA_TRANSP, LV_STATE_DEFAULT);
        }
        lv_obj_remove_local_style_prop(bar, LV_STYLE_PAD_ROW, LV_PART_MAIN);
        // Aligned to the left: the main action, the page buttons, then the notifications.
        // Aligned to the right the row is mirrored: the notifications, the page buttons, then the main action.
        lv_obj_move_to_index(state->notificationButton, right ? 0 : -1);
        lv_obj_move_to_index(state->mainButton, right ? -1 : 0);
        lv_obj_remove_event_cb(bar, onStripKey);
    }
    updatePageBarVisibility();
}

// The statusbar is the container's first child, on top in the split layout and on the left in the side layout, and its last one in the bottom layout
void applyLayout(SystemBarsLayout layout, SystemBarsAlignment alignment) {
    const bool side = layout == SYSTEM_BARS_LAYOUT_SIDE;
    const bool right = alignment == SYSTEM_BARS_ALIGNMENT_RIGHT;
    state->alignment = alignment;
    const bool bottom = layout == SYSTEM_BARS_LAYOUT_BOTTOM;
    if (!bottom) {
        lvgl_statusbar_set_bottom(state->statusbar, false, false);
    }
    lvgl_statusbar_set_side(state->statusbar, side);
    if (bottom) {
        lvgl_statusbar_set_bottom(state->statusbar, true, right);
    }
    lvgl_statusbar_set_side_right(state->statusbar, side && right);
    // The strip is the last child of the container when it's on the right
    lv_obj_move_to_index(state->statusbar, bottom || (side && right) ? -1 : 0);
    applySeparator(layout);
    if (side) {
        lv_obj_set_flex_flow(state->container, LV_FLEX_FLOW_ROW);
        lv_obj_set_size(state->appContainer, LV_SIZE_CONTENT, LV_PCT(100));
    } else {
        lv_obj_set_flex_flow(state->container, LV_FLEX_FLOW_COLUMN);
        lv_obj_set_size(state->appContainer, LV_PCT(100), LV_SIZE_CONTENT);
    }
    lv_obj_set_flex_grow(state->appContainer, 1);
    state->layout = layout;
    applyPageBarLayout(layout);
    lv_obj_t* windows = lvgl_statusbar_get_window_container(state->statusbar);
    if (windows != nullptr) {
        lv_obj_remove_event_cb(windows, onStripKey);
        if (side) {
            lv_obj_add_event_cb(windows, onStripKey, static_cast<lv_event_code_t>(LV_EVENT_KEY | LV_EVENT_PREPROCESS), nullptr);
        }
    }
    placePageBarInGroup();
}

// The mono theme grows the border of a pressed or selected button, which would resize the button and move the buttons next to it.
// A fixed size, taken from the icon, keeps the border inside the button.
void fixButtonSize(lv_obj_t* button) {
    lv_point_t size;
    lv_text_get_size(&size, LVGL_ICON_SHARED_KEYBOARD_ARROW_UP, lvgl_get_shared_icon_default_font(), 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
    const int32_t border = lv_obj_get_style_border_width(button, LV_PART_MAIN);
    lv_obj_set_size(
        button,
        size.x + lv_obj_get_style_pad_left(button, LV_PART_MAIN) + lv_obj_get_style_pad_right(button, LV_PART_MAIN) + 2 * border,
        size.y + lv_obj_get_style_pad_top(button, LV_PART_MAIN) + lv_obj_get_style_pad_bottom(button, LV_PART_MAIN) + 2 * border
    );
}

// The colors of the theme can change while the image is shown
void onMainButtonStyleChanged(lv_event_t* event) {
    lv_obj_set_style_image_recolor(lv_obj_get_child(lv_event_get_current_target_obj(event), 1), lv_obj_get_style_text_color(lv_event_get_current_target_obj(event), LV_PART_MAIN), LV_STATE_DEFAULT);
}

void createStartMenuImage() {
    lv_obj_t* image = lv_image_create(state->mainButton);
    lv_image_set_src(image, config.start_menu_icon);
    lv_obj_center(image);
    if (config.start_menu_icon_recolor) {
        lv_obj_set_style_image_recolor(image, lv_obj_get_style_text_color(state->mainButton, LV_PART_MAIN), LV_STATE_DEFAULT);
        lv_obj_set_style_image_recolor_opa(image, LV_OPA_COVER, LV_STATE_DEFAULT);
        lv_obj_add_event_cb(state->mainButton, onMainButtonStyleChanged, LV_EVENT_STYLE_CHANGED, nullptr);
    }
    state->startMenuImage = image;
}

lv_obj_t* createPageBar(lv_obj_t* parent) {
    lv_obj_t* bar = lv_obj_create(parent);
    lv_obj_set_size(bar, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_style_pad_all(bar, 0, LV_STATE_DEFAULT);
    lv_obj_set_style_border_width(bar, 0, LV_STATE_DEFAULT);
    lv_obj_set_flex_flow(bar, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(bar, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_scrollable(bar, false);
    lvgl_obj_add_edge_padding(bar);
    lv_obj_set_hidden(bar, true);

    state->mainButton = lvgl_icon_button_create(bar);
    state->mainIcon = lv_label_create(state->mainButton);
    lv_obj_set_style_text_font(state->mainIcon, lvgl_get_shared_icon_default_font(), LV_STATE_DEFAULT);
    lv_obj_add_event_cb(state->mainButton, onMainPressed, LV_EVENT_SHORT_CLICKED, nullptr);
    lv_obj_set_hidden(state->mainButton, true);
    if (config.start_menu_icon != nullptr) {
        createStartMenuImage();
    }

    state->previousButton = lvgl_icon_button_create(bar);
    state->previousIcon = lv_label_create(state->previousButton);
    lv_obj_set_style_text_font(state->previousIcon, lvgl_get_shared_icon_default_font(), LV_STATE_DEFAULT);
    lv_obj_add_event_cb(state->previousButton, onPreviousPressed, LV_EVENT_SHORT_CLICKED, nullptr);
    lv_obj_set_hidden(state->previousButton, true);

    state->nextButton = lvgl_icon_button_create(bar);
    state->nextIcon = lv_label_create(state->nextButton);
    lv_obj_set_style_text_font(state->nextIcon, lvgl_get_shared_icon_default_font(), LV_STATE_DEFAULT);
    lv_obj_add_event_cb(state->nextButton, onNextPressed, LV_EVENT_SHORT_CLICKED, nullptr);
    lv_obj_set_hidden(state->nextButton, true);

    state->notificationButton = lvgl_icon_button_create(bar);
    lv_obj_t* notificationIcon = lv_label_create(state->notificationButton);
    state->notificationIcon = notificationIcon;
    lv_obj_set_style_text_font(notificationIcon, lvgl_get_shared_icon_default_font(), LV_STATE_DEFAULT);
    lv_label_set_text(notificationIcon, notificationUnread ? LVGL_ICON_SHARED_NOTIFICATIONS_UNREAD : LVGL_ICON_SHARED_NOTIFICATIONS);
    lv_obj_add_event_cb(state->notificationButton, onNotificationPressed, LV_EVENT_SHORT_CLICKED, nullptr);
    lv_obj_set_hidden(state->notificationButton, !notificationVisible);

    // Focusing a button must not scroll the bar or the strip it is in
    for (lv_obj_t* obj : { bar, state->mainButton, state->previousButton, state->nextButton, state->notificationButton }) {
        lv_obj_set_scroll_on_focus(obj, false);
    }
    for (lv_obj_t* button : { state->mainButton, state->previousButton, state->nextButton, state->notificationButton }) {
        fixButtonSize(button);
    }
    // The icon stays in the middle when the border grows
    for (lv_obj_t* icon : { state->mainIcon, state->previousIcon, state->nextIcon, notificationIcon }) {
        lv_obj_center(icon);
    }

    // The arrow keys move between all buttons of the bar as one row
    lvgl_grid_navigation_add(bar);
    lv_obj_add_event_cb(bar, onPageBarFocused, LV_EVENT_FOCUSED, nullptr);
    return bar;
}

void attach(lv_obj_t* container, lv_obj_t* statusbar, lv_obj_t* appContainer, lv_obj_t* pageBar) {
    state->container = container;
    state->statusbar = statusbar;
    state->appContainer = appContainer;
    state->pageBar = pageBar;
    state->display = lv_obj_get_display(container);
    state->applied = false;
    lv_display_add_event_cb(state->display, onResolutionChanged, LV_EVENT_RESOLUTION_CHANGED, nullptr);
    lvgl_pointer_set_added_callback(addPointerCallbacks);
    system_bars_refresh();
}

lv_obj_t* screenInit(lv_obj_t* root) {
    state = tt::newObject<SystemBarsState>();
    if (state == nullptr) {
        // The windows use the root widget without a statusbar
        return nullptr;
    }
    state->background = lv_image_create(root);
    lv_obj_set_size(state->background, LV_PCT(100), LV_PCT(100));
    lv_image_set_inner_align(state->background, LV_IMAGE_ALIGN_CENTER);
    lv_obj_set_hidden(state->background, true);
    lv_obj_t* container = lv_obj_create(root);
    lv_obj_set_size(container, LV_PCT(100), LV_PCT(100));
    lv_obj_set_flex_flow(container, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_all(container, 0, LV_STATE_DEFAULT);
    lv_obj_set_style_pad_gap(container, 0, LV_STATE_DEFAULT);
    lv_obj_set_style_bg_opa(container, LV_OPA_TRANSP, LV_STATE_DEFAULT);
    lv_obj_set_style_border_width(container, 0, LV_STATE_DEFAULT);
    lv_obj_set_style_radius(container, 0, LV_STATE_DEFAULT);
    lv_obj_set_scrollable(container, false);

    lv_obj_t* statusbar = lvgl_statusbar_create(container);
    if (lv_obj_t* windows = lvgl_statusbar_get_window_container(statusbar); windows != nullptr) {
        lvgl_grid_navigation_add(windows);
    }

    lv_obj_t* appContainer = lv_obj_create(container);
    lv_obj_set_style_pad_all(appContainer, 0, LV_STATE_DEFAULT);
    lv_obj_set_style_border_width(appContainer, 0, LV_STATE_DEFAULT);
    lv_obj_set_width(appContainer, LV_PCT(100));
    lv_obj_set_flex_grow(appContainer, 1);
    lv_obj_set_flex_flow(appContainer, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_scrollable(appContainer, false);

    // Keeps the apps inside the visible area of round displays.
    // On rounded displays, the widgets along the edges move their content inward from the corners instead.
    lv_display_t* display = lv_obj_get_display(root);
    DisplayShape shape;
    lvgl_display_get_shape(display, &shape);
    if (shape.shape == DISPLAY_SHAPE_CIRCLE) {
        LvglInsets insets;
        lvgl_display_get_insets(display, &insets);
        lv_obj_update_layout(statusbar);
        lv_obj_set_style_pad_top(appContainer, std::max<int32_t>(0, insets.top - lv_obj_get_height(statusbar)), LV_STATE_DEFAULT);
        lv_obj_set_style_pad_bottom(appContainer, insets.bottom, LV_STATE_DEFAULT);
        lv_obj_set_style_pad_left(appContainer, insets.left, LV_STATE_DEFAULT);
        lv_obj_set_style_pad_right(appContainer, insets.right, LV_STATE_DEFAULT);
    }

    lv_obj_t* pageBar = createPageBar(container);
    attach(container, statusbar, appContainer, pageBar);

    if (config.on_screen_created != nullptr) {
        config.on_screen_created(root);
    }
    return appContainer;
}

} // namespace

bool system_bars_is_swipe_zone_on_window(const lv_point_t& point) {
    return state != nullptr && hasMenuSwipeZone() && config.show_menu != nullptr && point.y <= getMenuSwipeZoneHeightOnWindow();
}

void system_bars_window_built() {
    if (state != nullptr) {
        placePageBarInGroup();
    }
}

void system_bars_show_page(SystemBarsPage* page) {
    if (state == nullptr || state->windowPage == page) {
        return;
    }
    state->windowPage = page;
    state->emptyPage = {};
    applyShownPage();
}

SystemBarsPage* system_bars_set_target_page(SystemBarsPage* page) {
    SystemBarsPage* const previous = targetPage;
    targetPage = page;
    return previous;
}

void system_bars_set_header_buttons(SystemBarsPage* page, lv_obj_t* main, lv_obj_t* previous, lv_obj_t* next) {
    if (state == nullptr) {
        return;
    }
    page->headerMainButton = main;
    page->headerPreviousButton = previous;
    page->headerNextButton = next;
    lv_obj_add_event_cb(main, onMainPressed, LV_EVENT_SHORT_CLICKED, page);
    lv_obj_add_event_cb(previous, onPreviousPressed, LV_EVENT_SHORT_CLICKED, page);
    lv_obj_add_event_cb(next, onNextPressed, LV_EVENT_SHORT_CLICKED, page);
    for (lv_obj_t* button : { main, previous, next }) {
        lv_obj_add_event_cb(button, onHeaderButtonDeleted, LV_EVENT_DELETE, page);
    }
    applyPage(*page);
}

void system_bars_show_dialog_page(bool shown) {
    if (state == nullptr) {
        return;
    }
    state->dialogPageShown = shown;
    state->dialogPage = {};
    applyShownPage();
}

static void addToFrontOfGroup(lv_group_t* group, lv_obj_t* obj) {
    lv_group_add_obj(group, obj);
    for (uint32_t i = lv_group_get_obj_count(group) - 1; i > 0; i--) {
        lv_group_swap_obj(obj, lv_group_get_obj_by_index(group, i - 1));
    }
}

void system_bars_set_group(lv_group_t* group) {
    if (state == nullptr || lv_obj_get_group(state->pageBar) == group) {
        return;
    }
    // When a bar has the focus of the old group, the next widget of the old window must not get it
    lv_group_t* const oldGroup = lv_obj_get_group(state->pageBar);
    if (oldGroup != nullptr) {
        lv_group_focus_freeze(oldGroup, true);
    }
    // The keys visit the statusbar before the window
    addToFrontOfGroup(group, lvgl_statusbar_get_icon_container(state->statusbar));
    if (lv_obj_t* windows = lvgl_statusbar_get_window_container(state->statusbar); windows != nullptr) {
        addToFrontOfGroup(group, windows);
    }
    lv_group_add_obj(group, state->pageBar);
    if (oldGroup != nullptr) {
        lv_group_focus_freeze(oldGroup, false);
    }
    placePageBarInGroup();
}

void system_bars_detach() {
    if (state == nullptr) {
        return;
    }
    lvgl_pointer_set_added_callback(nullptr);
    if (state->display != nullptr) {
        lv_display_remove_event_cb_with_user_data(state->display, onResolutionChanged, nullptr);
        forEachPointer(removePointerCallbacks);
    }
    tt::deleteObject(state);
    state = nullptr;
}

extern "C" {

void system_bars_configure(const struct SystemBarsConfig* newConfig) {
    config = *newConfig;
    window_manager_configure(screenInit);
}

lv_obj_t* system_bars_get_statusbar(void) {
    return state != nullptr ? state->statusbar : nullptr;
}

void system_bars_set_background(const lv_image_dsc_t* image) {
    if (state == nullptr) {
        return;
    }
    lv_image_set_src(state->background, image);
    lv_obj_set_hidden(state->background, image == nullptr);
    lv_obj_remove_local_style_prop(state->appContainer, LV_STYLE_BG_OPA, LV_PART_MAIN);
    lv_obj_remove_local_style_prop(state->statusbar, LV_STYLE_BG_OPA, BAR_STATE);
    if (image != nullptr) {
        lv_obj_set_style_bg_opa(state->appContainer, LV_OPA_TRANSP, LV_STATE_DEFAULT);
        lv_obj_set_style_bg_opa(state->statusbar, BAR_OPACITY, BAR_STATE);
    }
}

void system_bars_refresh(void) {
    if (state == nullptr) {
        return;
    }
    // Also picks up pointer devices that were added since the last refresh
    forEachPointer(addPointerCallbacks);
    const auto width = lv_display_get_horizontal_resolution(state->display);
    const auto height = lv_display_get_vertical_resolution(state->display);
    auto layout = config.resolve_layout != nullptr ? config.resolve_layout(width, height) : SYSTEM_BARS_LAYOUT_SPLIT;
    // Circular displays only have room for the statusbar at the top
    if (lvgl_statusbar_get_action_container(state->statusbar) == nullptr) {
        layout = SYSTEM_BARS_LAYOUT_SPLIT;
    }
    const bool hasStartMenu = config.show_start_menu != nullptr && window_manager_get_mode() == WINDOW_MODE_STACKED;
    if (hasStartMenu && layout == SYSTEM_BARS_LAYOUT_SPLIT && lvgl_statusbar_get_action_container(state->statusbar) != nullptr) {
        layout = SYSTEM_BARS_LAYOUT_BOTTOM;
    }
    const auto alignment = config.resolve_alignment != nullptr ? config.resolve_alignment() : SYSTEM_BARS_ALIGNMENT_LEFT;
    if (state->applied && layout == state->layout && alignment == state->alignment && hasStartMenu == state->hasStartMenu) {
        return;
    }
    state->hasStartMenu = hasStartMenu;
    applyLayout(layout, alignment);
    applyShownPage();
    state->applied = true;
}

void system_bars_add_pointer(lv_indev_t* indev) {
    if (state != nullptr) {
        addPointerCallbacks(indev);
    }
}

void system_bars_set_statusbar_visible(bool visible) {
    if (state != nullptr) {
        lv_obj_set_hidden(state->statusbar, !visible);
    }
}

enum SystemBarsLayout system_bars_get_layout(void) {
    return state != nullptr ? state->layout : SYSTEM_BARS_LAYOUT_SPLIT;
}

enum SystemBarsAlignment system_bars_get_alignment(void) {
    return state != nullptr ? state->alignment : SYSTEM_BARS_ALIGNMENT_LEFT;
}

void system_bars_set_main_action(const char* icon, SystemBarsCallback on_pressed, void* user_data) {
    if (state == nullptr) {
        return;
    }
    auto& page = getTargetPage();
    page.onMain = on_pressed;
    page.mainUserData = user_data;
    page.mainIcon = icon != nullptr ? icon : "";
    applyPage(page);
}

void system_bars_set_page_button_callbacks(SystemBarsCallback on_previous, SystemBarsCallback on_next, void* user_data) {
    if (state == nullptr) {
        return;
    }
    auto& page = getTargetPage();
    page.onPrevious = on_previous;
    page.onNext = on_next;
    page.pageUserData = user_data;
}

void system_bars_set_widget_page_buttons(lv_obj_t* obj, SystemBarsCallback on_previous, SystemBarsCallback on_next, bool visible) {
    if (state == nullptr) {
        return;
    }
    SystemBarsPage* windowPage = window_manager_find_page_locked(obj);
    // A window that is being deleted isn't found, but then its page is the target
    auto& page = windowPage != nullptr ? *windowPage : getTargetPage();
    const bool remove = on_previous == nullptr && on_next == nullptr;
    if (remove && page.pageUserData != obj) {
        return;
    }
    page.onPrevious = on_previous;
    page.onNext = on_next;
    page.pageUserData = remove ? nullptr : obj;
    page.pageButtonsVisible = visible && !remove;
    applyPage(page);
}

bool system_bars_is_menu_swipe_zone_pressed(void) {
    if (state == nullptr || !hasMenuSwipeZone()) {
        return false;
    }
    const PointerPress* press = findPress(lv_indev_active());
    return press != nullptr && press->point.y <= press->zoneHeight;
}

void system_bars_set_notification_visible(bool visible) {
    notificationVisible = visible;
    if (state == nullptr || state->notificationButton == nullptr) {
        return;
    }
    lv_obj_set_hidden(state->notificationButton, !visible);
    updatePageBarVisibility();
}

void system_bars_set_notification_unread(bool unread) {
    notificationUnread = unread;
    if (state == nullptr || state->notificationIcon == nullptr) {
        return;
    }
    lv_label_set_text(state->notificationIcon, unread ? LVGL_ICON_SHARED_NOTIFICATIONS_UNREAD : LVGL_ICON_SHARED_NOTIFICATIONS);
}

void system_bars_set_page_buttons_visible(bool visible) {
    if (state == nullptr) {
        return;
    }
    auto& page = getTargetPage();
    page.pageButtonsVisible = visible;
    applyPage(page);
}

}
