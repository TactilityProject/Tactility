// SPDX-License-Identifier: Apache-2.0
#define LV_USE_PRIVATE_API 1 // For actual lv_obj_t declaration

#include <lvgl/widgets/toolbar.h>
#include <lvgl/widgets/toolbar_private.h>

#include <lvgl/fonts.h>
#include <lvgl/grid_navigation.h>
#include <lvgl/icons/shared.h>
#include <lvgl/insets.h>
#include <lvgl/lvgl.h>
#include <lvgl/theme.h>
#include <lvgl/widgets/icon_button.h>
#include <lvgl/widgets/spinner.h>

#include <tactility/check.h>
#include <tactility/drivers/touch.h>
#include <tactility/log.h>

#include <cstring>

constexpr auto* TAG = "lvgl_toolbar";

/** After the close button and the title */
constexpr int32_t FIRST_WINDOW_BUTTON_INDEX = 2;

static uint32_t getToolbarHeight(uint8_t size) {
    return lvgl_theme_lerp(lvgl_get_text_font_height(FONT_SIZE_DEFAULT) * 1.6f, lvgl_get_text_font_height(FONT_SIZE_LARGE) * 2.2f, size);
}

static const _lv_font_t* getToolbarFont(uint8_t size) {
    if (size < 50) {
        return lvgl_get_text_font(FONT_SIZE_DEFAULT);
    } else {
        return lvgl_get_text_font(FONT_SIZE_LARGE);
    }
}

/** The size of icon buttons, which leaves room for the theme's focus indicator */
static uint32_t getActionButtonSize(uint8_t size) {
    auto toolbar_height = getToolbarHeight(size);
    auto padding = lvgl_theme_lerp(8, (uint32_t)(toolbar_height * 0.2f), LV_MIN(size, 100));
    return toolbar_height - padding;
}

typedef struct {
    lv_obj_t obj;
    lv_obj_t* title_label;
    lv_obj_t* close_button;
    lv_obj_t* close_button_image;
    uint8_t action_count;
    lv_event_cb_t nav_action_callback;
    uint8_t window_button_count;
    uint8_t page_button_count;
} Toolbar;

/** The large font when the title fits in it, else the regular font, in which it is cut off with an ellipsis when it doesn't fit */
static void fitTitle(Toolbar* toolbar) {
    lv_obj_t* label = toolbar->title_label;
    const int32_t width = lv_obj_get_content_width(label);
    if (width <= 0) {
        // Not laid out yet: the size change fits it
        return;
    }
    const lv_font_t* preferred = getToolbarFont(lvgl_theme_get_size());
    const lv_font_t* regular = lvgl_get_text_font(FONT_SIZE_DEFAULT);
    const lv_font_t* font = preferred;
    if (preferred != regular) {
        lv_point_t size;
        const char* text = lv_label_get_text(label);
        const int32_t letter_space = lv_obj_get_style_text_letter_space(label, LV_PART_MAIN);
        lv_text_get_size(&size, text, preferred, letter_space, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
        if (size.x > width) {
            font = regular;
        }
    }
    // Only depends on the width, so the resize that a new font causes doesn't change it again
    if (lv_obj_get_style_text_font(label, LV_PART_MAIN) != font) {
        lv_obj_set_style_text_font(label, font, LV_STATE_DEFAULT);
        lv_obj_set_height(label, lv_font_get_line_height(font));
    }
}

static void onTitleSizeChanged(lv_event_t* event) {
    fitTitle(static_cast<Toolbar*>(lv_event_get_user_data(event)));
}

/** The keys always enter the toolbar at the close button, whatever side or row they came from */
static void onToolbarFocused(lv_event_t* event) {
    lv_indev_t* indev = lv_indev_active();
    const lv_indev_type_t type = indev != nullptr ? lv_indev_get_type(indev) : LV_INDEV_TYPE_NONE;
    if (type != LV_INDEV_TYPE_KEYPAD && type != LV_INDEV_TYPE_ENCODER) {
        return;
    }
    lv_obj_t* obj = lv_event_get_current_target_obj(event);
    auto* toolbar = reinterpret_cast<Toolbar*>(obj);
    if (toolbar->close_button != nullptr && !lv_obj_is_hidden(toolbar->close_button) && lvgl_grid_navigation_get_focused(obj) != toolbar->close_button) {
        lv_gridnav_set_focused(obj, toolbar->close_button, LV_ANIM_OFF);
    }
}


static void toolbar_constructor(const lv_obj_class_t* class_p, lv_obj_t* obj);

// Not static: the theme styles toolbars by this class
extern "C" const lv_obj_class_t lvgl_toolbar_class = {
    .base_class = &lv_obj_class,
    .constructor_cb = &toolbar_constructor,
    .destructor_cb = nullptr,
    .event_cb = nullptr,
    .user_data = nullptr,
    .name = nullptr,
    .width_def = LV_PCT(100),
    .height_def = LV_SIZE_CONTENT,
    .editable = false,
    .group_def = LV_OBJ_CLASS_GROUP_DEF_TRUE,
    .instance_size = sizeof(Toolbar),
    .theme_inheritable = false
};

static lv_event_cb_t nav_action_callback = nullptr;

void lvgl_toolbar_configure(const ToolbarConfig* config) {
    nav_action_callback = config->nav_action_callback;
}

static void default_nav_action(lv_event_t* event) {
    if (nav_action_callback != nullptr) {
        nav_action_callback(event);
    }
}

static void toolbar_constructor(const lv_obj_class_t* class_p, lv_obj_t* obj) {
    LV_UNUSED(class_p);
    lv_obj_set_scrollable(obj, false);
    lv_obj_set_scroll_on_focus(obj, true);
}

static lv_obj_t* create_action_button(lv_obj_t* parent, uint8_t size) {
    auto button_size = getActionButtonSize(size);
    lv_obj_t* button = lvgl_icon_button_create(parent);
    lv_obj_set_size(button, button_size, button_size);
    return button;
}

lv_obj_t* lvgl_toolbar_create_base(lv_obj_t* parent, const char* title) {
    const uint8_t size = lvgl_theme_get_size();
    lv_obj_t* obj = lv_obj_class_create_obj(&lvgl_toolbar_class, parent);
    lv_obj_class_init_obj(obj);
    lv_obj_set_height(obj, getToolbarHeight(size));

    auto* toolbar = reinterpret_cast<Toolbar*>(obj);
    toolbar->nav_action_callback = nullptr;

    lv_obj_center(obj);

    lvgl_obj_add_edge_padding(obj);

    lv_obj_set_flex_flow(obj, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(obj, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    // The arrow keys move between the close button and the actions, and up and down leave the toolbar
    lvgl_grid_navigation_add(obj);
    // Added after grid navigation's own handlers, so it has the last word on where the focus enters
    lv_obj_add_event_cb(obj, onToolbarFocused, LV_EVENT_FOCUSED, nullptr);

    toolbar->close_button = create_action_button(obj, size);
    // A larger touch area than the visible button. LVGL only looks for a touched child inside the
    // toolbar, so the area never exceeds the toolbar's own height.
    lv_obj_set_ext_click_area(toolbar->close_button, getActionButtonSize(size) / 2);
    toolbar->close_button_image = lv_label_create(toolbar->close_button);
    lv_obj_set_style_text_font(toolbar->close_button_image, lvgl_get_shared_icon_default_font(), LV_STATE_DEFAULT);
    lv_obj_align(toolbar->close_button_image, LV_ALIGN_CENTER, 0, 0);

    toolbar->title_label = lv_label_create(obj);
    lv_obj_set_style_text_font(toolbar->title_label, getToolbarFont(size), LV_STATE_DEFAULT);
    lv_label_set_text(toolbar->title_label, title);
    // One line, so a long title is cut off instead of wrapped
    lv_obj_set_height(toolbar->title_label, lv_font_get_line_height(getToolbarFont(size)));
    lv_label_set_long_mode(toolbar->title_label, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_set_flex_grow(toolbar->title_label, 1);
    lv_obj_add_event_cb(toolbar->title_label, onTitleSizeChanged, LV_EVENT_SIZE_CHANGED, toolbar);

    lvgl_toolbar_set_nav_action(obj, LV_SYMBOL_CLOSE, nullptr, nullptr);

    // If we don't have a touch device, we assume there's some other kind of input like a keyboard, an encoder or button control
    // In that scenario we want to automatically have the close button selected so the user doesn't have to press the widget selection
    // an extra time for every screen.
    if (!device_has_active_by_type(&TOUCH_TYPE)) {
        lv_obj_update_layout(obj); // Resolve flex layout first, so focus/state invalidate against final coords
        lv_group_focus_obj(obj);
        lv_gridnav_set_focused(obj, toolbar->close_button, LV_ANIM_OFF);
    }

    return obj;
}

lv_obj_t* lvgl_toolbar_create(lv_obj_t* parent, const char* title) {
    lv_obj_t* obj = lvgl_toolbar_create_base(parent, title);
    lvgl_toolbar_set_nav_action(obj, LV_SYMBOL_CLOSE, &default_nav_action, nullptr);
    return obj;
}

void lvgl_toolbar_set_title(lv_obj_t* obj, const char* title) {
    auto* toolbar = reinterpret_cast<Toolbar*>(obj);
    lv_label_set_text(toolbar->title_label, title);
    fitTitle(toolbar);
}

void lvgl_toolbar_set_nav_action(lv_obj_t* obj, const char* icon, lv_event_cb_t callback, void* user_data) {
    auto* toolbar = reinterpret_cast<Toolbar*>(obj);
    if (toolbar->nav_action_callback != nullptr) {
        lv_obj_remove_event_cb(toolbar->close_button, toolbar->nav_action_callback);
    }
    toolbar->nav_action_callback = callback;
    if (callback != nullptr) {
        lv_obj_add_event_cb(toolbar->close_button, callback, LV_EVENT_SHORT_CLICKED, user_data);
    }
    // The LVGL symbols are drawn with the shared icon font, which scales with the default font size
    if (strcmp(icon, LV_SYMBOL_CLOSE) == 0) {
        icon = LVGL_ICON_SHARED_CLOSE;
    } else if (strcmp(icon, LV_SYMBOL_LEFT) == 0) {
        icon = LVGL_ICON_SHARED_KEYBOARD_ARROW_LEFT;
    }
    lv_label_set_text(toolbar->close_button_image, icon);
}

static lv_obj_t* create_system_button(lv_obj_t* obj, const char* icon) {
    lv_obj_t* button = create_action_button(obj, lvgl_theme_get_size());
    lv_obj_t* image = lv_label_create(button);
    lv_obj_set_style_text_font(image, lvgl_get_shared_icon_default_font(), LV_STATE_DEFAULT);
    lv_label_set_text(image, icon);
    lv_obj_center(image);
    return button;
}

lv_obj_t* lvgl_toolbar_add_page_button(lv_obj_t* obj, const char* icon) {
    auto* toolbar = reinterpret_cast<Toolbar*>(obj);
    lv_obj_t* button = create_system_button(obj, icon);
    lv_obj_move_to_index(button, FIRST_WINDOW_BUTTON_INDEX + toolbar->window_button_count + toolbar->page_button_count);
    toolbar->page_button_count++;
    return button;
}

lv_obj_t* lvgl_toolbar_add_window_button(lv_obj_t* obj, const char* icon, lv_event_cb_t callback, void* user_data) {
    auto* toolbar = reinterpret_cast<Toolbar*>(obj);
    lv_obj_t* button = create_system_button(obj, icon);
    // Before the actions. The close button and the title stay the first two children, as apps use them by their index.
    lv_obj_move_to_index(button, FIRST_WINDOW_BUTTON_INDEX + toolbar->window_button_count);
    // Shown next to the close button, whose margin keeps the room free that the layout doesn't give to the button
    lv_obj_set_ignore_layout(button, true);
    const int32_t button_size = getActionButtonSize(lvgl_theme_get_size());
    const int32_t step = button_size + lv_obj_get_style_pad_column(obj, LV_PART_MAIN);
    toolbar->window_button_count++;
    const int32_t room = toolbar->window_button_count * step;
    lv_obj_align(button, LV_ALIGN_LEFT_MID, lv_obj_get_style_margin_left(toolbar->close_button, LV_PART_MAIN) + room, 0);
    lv_obj_set_style_margin_right(toolbar->close_button, room, LV_STATE_DEFAULT);
    lv_obj_add_event_cb(button, callback, LV_EVENT_SHORT_CLICKED, user_data);
    return button;
}

static lv_obj_t* toolbar_add_button_action(lv_obj_t* obj, const char* imageOrButton, bool isImage, lv_event_cb_t callback, void* user_data) {
    auto* toolbar = reinterpret_cast<Toolbar*>(obj);
    check(toolbar->action_count < TOOLBAR_ACTION_LIMIT, "max actions reached");
    toolbar->action_count++;

    lv_obj_t* action_button = create_action_button(obj, lvgl_theme_get_size());
    lv_obj_add_event_cb(action_button, callback, LV_EVENT_SHORT_CLICKED, user_data);
    lv_obj_t* button_content;
    if (isImage) {
        button_content = lv_image_create(action_button);
        lv_image_set_src(button_content, imageOrButton);
    } else {
        button_content = lv_label_create(action_button);
        lv_label_set_text(button_content, imageOrButton);
    }
    lv_obj_align(button_content, LV_ALIGN_CENTER, 0, 0);

    return action_button;
}

lv_obj_t* lvgl_toolbar_add_image_button_action(lv_obj_t* obj, const char* imagePath, lv_event_cb_t callback, void* user_data) {
    return toolbar_add_button_action(obj, imagePath, true, callback, user_data);
}

lv_obj_t* lvgl_toolbar_add_text_button_action(lv_obj_t* obj, const char* text, lv_event_cb_t callback, void* user_data) {
    return toolbar_add_button_action(obj, text, false, callback, user_data);
}

lv_obj_t* lvgl_toolbar_add_switch_action(lv_obj_t* obj) {
    auto* toolbar = reinterpret_cast<Toolbar*>(obj);
    check(toolbar->action_count < TOOLBAR_ACTION_LIMIT, "max actions reached");
    toolbar->action_count++;

    return lv_switch_create(obj);
}

lv_obj_t* lvgl_toolbar_add_dropdown_action(lv_obj_t* obj, const char* options, lv_coord_t width, const char* text) {
    auto* toolbar = reinterpret_cast<Toolbar*>(obj);
    check(toolbar->action_count < TOOLBAR_ACTION_LIMIT, "max actions reached");
    toolbar->action_count++;

    // The arrow keys can't both navigate the toolbar and the opened dropdown
    LOG_W(TAG, "Dropdown actions are deprecated: the toolbar can't be navigated with the arrow keys when it has one");
    lvgl_grid_navigation_remove(obj);

    lv_obj_t* widget = lv_dropdown_create(obj);
    lv_dropdown_set_options(widget, options);
    lv_dropdown_set_selected_highlight(widget, false);
    if (width > 0) {
        lv_obj_set_width(widget, width);
    }
    if (text != nullptr) {
        lv_dropdown_set_text(widget, text);
    }

    return widget;
}

lv_obj_t* lvgl_toolbar_add_spinner_action(lv_obj_t* obj) {
    auto* toolbar = reinterpret_cast<Toolbar*>(obj);
    check(toolbar->action_count < TOOLBAR_ACTION_LIMIT, "max actions reached");
    toolbar->action_count++;

    auto* spinner = lvgl_spinner_create(obj);

    if (lv_display_get_color_format(lv_obj_get_display(obj)) == LV_COLOR_FORMAT_L8) {
        lv_obj_set_style_image_recolor(spinner, lv_theme_get_color_secondary(obj), LV_STATE_DEFAULT);
        lv_obj_set_style_image_recolor_opa(spinner, LV_OPA_COVER, LV_STATE_DEFAULT);
    }

    return spinner;
}

void lvgl_toolbar_clear_actions(lv_obj_t* obj) {
    auto* toolbar = reinterpret_cast<Toolbar*>(obj);
    const int32_t first_action = FIRST_WINDOW_BUTTON_INDEX + toolbar->window_button_count + toolbar->page_button_count;
    while (lv_obj_t* action = lv_obj_get_child(obj, first_action)) {
        lv_obj_delete(action);
    }
    toolbar->action_count = 0;
}
