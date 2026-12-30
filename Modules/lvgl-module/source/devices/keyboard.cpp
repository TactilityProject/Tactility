// SPDX-License-Identifier: Apache-2.0
#define LV_USE_PRIVATE_API 1
#include <lvgl.h>

#include <lvgl/devices/keyboard.h>
#include <lvgl/devices/device_context.h>
#include <lvgl/devices/keyboard_private.h>
#include <lvgl/grid_navigation.h>
#include <lvgl/lvgl.h>

#include <tactility/drivers/keyboard.h>

#include <lvgl/widgets/textarea.h>

#include <tactility/log.h>

#include <vector>

constexpr auto* TAG = "lvgl_keyboard";

static LvglSoftwareKeyboard last_software_keyboard = {
    .object = nullptr
};

// The top-level object that is made shorter to keep the textarea above the software keyboard, and its height before that
static lv_obj_t* resized_object;
static int32_t resized_original_height;
// The top-level object that is moved up when making it shorter wasn't enough to show the textarea
static lv_obj_t* panned_object;
// The top-level object of the textarea that the keyboard is shown for
static lv_obj_t* active_top_object;

static lv_group_t* keyboard_group;
// keyboard_group, or the group of the window that has the focus
static lv_group_t* app_group;
// The group that keypad indevs are attached to: app_group, or the group of an overlay
static lv_group_t* active_group;

extern "C" {

void lvgl_keyboard_on_start_lvgl() {
    lvgl_lock();
    keyboard_group = lv_group_create();
    check(keyboard_group);
    // We currently set this group as the default, so it doesn't only get (manually added) textareas,
    // but gets all widgets by default. This is a temporary work-around until a proper default group is
    // created to fix the trackball issue (see ideas.md, search for "group")
    lv_group_set_default(keyboard_group);
    app_group = keyboard_group;
    active_group = keyboard_group;
    lvgl_unlock();
}

void lvgl_keyboard_on_stop_lvgl() {
    last_software_keyboard = {
        .object = nullptr
    };

    lvgl_lock();
    lv_group_delete(keyboard_group);
    lvgl_unlock();

    keyboard_group = nullptr;
    app_group = nullptr;
    active_group = nullptr;
}

void lvgl_keyboard_set_active_group(lv_group_t* group) {
    active_group = group != nullptr ? group : app_group;
    lv_group_set_default(active_group);
    auto* indev = lv_indev_get_next(nullptr);
    while (indev != nullptr) {
        const lv_indev_type_t type = lv_indev_get_type(indev);
        lv_group_t* previous_group = lv_indev_get_group(indev);
        if ((type == LV_INDEV_TYPE_KEYPAD || type == LV_INDEV_TYPE_ENCODER) && previous_group != nullptr) {
            // The release of a held key would go to the new group, so the widget it pressed would stay pressed
            if (previous_group != active_group && lv_indev_get_state(indev) == LV_INDEV_STATE_PRESSED) {
                lv_obj_t* pressed = lv_group_get_focused(previous_group);
                if (pressed != nullptr && lv_obj_has_state(pressed, LV_STATE_PRESSED)) {
                    lv_obj_remove_state(pressed, LV_STATE_PRESSED);
                    lv_obj_send_event(pressed, LV_EVENT_PRESS_LOST, indev);
                }
                lv_indev_wait_release(indev);
            }
            lv_indev_set_group(indev, active_group);
        }
        indev = lv_indev_get_next(indev);
    }
}

lv_group_t* lvgl_keyboard_get_app_group() {
    return app_group;
}

void lvgl_keyboard_set_app_group(lv_group_t* group) {
    lv_group_t* const previous = app_group;
    app_group = group != nullptr ? group : keyboard_group;
    // An overlay keeps the keyboard
    if (active_group == previous && app_group != previous) {
        lvgl_keyboard_set_active_group(nullptr);
    }
}

// KeyboardKeyData::key is always a Unicode codepoint (see its doc comment / the CodePoint enum) -
// drivers never emit LV_KEY_* directly, including for pure focus-navigation concepts that have no
// ordinary character of their own. LVGL itself hardcodes specific sentinel values in its own
// indev/group/textarea code that don't match the real Unicode codepoint chosen for the same key,
// so those are translated here rather than each driver having to know about LVGL's internals.
// CODEPOINT_BACKSPACE/TAB/ESCAPE/DELETE already equal their LV_KEY_* counterpart numerically, so
// they need no case below - they fall through `default` unchanged.
static uint32_t codepoint_to_lv_key(const struct KeyboardKeyData* key_data) {
    switch (key_data->key) {
        case CODEPOINT_ENTER: return LV_KEY_ENTER;
        case CODEPOINT_ARROW_UP: return LV_KEY_PREV;
        case CODEPOINT_ARROW_DOWN: return LV_KEY_NEXT;
        case CODEPOINT_ARROW_LEFT: return LV_KEY_LEFT;
        case CODEPOINT_ARROW_RIGHT: return LV_KEY_RIGHT;
        case CODEPOINT_TAB: return (key_data->modifiers & KEYBOARD_MODIFIER_SHIFT) ? LV_KEY_PREV : LV_KEY_NEXT;
        // case CODEPOINT_ARROW_UP: return LV_KEY_PREV;
        case CODEPOINT_HOME: return LV_KEY_HOME;
        case CODEPOINT_END: return LV_KEY_END;
        default: return key_data->key;
    }
}

bool lvgl_container_is_textarea(const lv_obj_t* obj) {
    if (obj == nullptr) {
        return false;
    }
    // Grid navigation containers are the objects with this module's focus handler
    auto* container = const_cast<lv_obj_t*>(obj);
    if (container->class_p == nullptr || container->class_p->name == nullptr) {
        return false;
    }
    return strcmp(container->class_p->name, "lv_textarea") == 0;
}

uint32_t lvgl_keyboard_translate_key(lv_indev_t* indev, const struct KeyboardKeyData* key_data) {
    lv_group_t* group = lv_indev_get_group(indev);
    lv_obj_t* focused = group != nullptr ? lv_group_get_focused(group) : nullptr;
    // The bounds of an lv_textarea ensure that up/down arrow keys can jump out and focus the prev/next widget.
    // This way, devices don't get stuck if they navigate with only a keyboard and lack a tab key.
    if (lvgl_container_is_textarea(focused)) {
        auto pos = lv_textarea_get_cursor_pos(focused);
        auto text = lv_textarea_get_text(focused);
        auto max_pos = lv_text_get_encoded_length(text);

        // Cursor at start and pressing up selects the previous widget.
        // This allows a keyboard-only user to escape the textarea with a keyboard in case they don't have a tab key.
        if (pos == 0 && key_data->key == CODEPOINT_ARROW_UP) {
            return LV_KEY_PREV;
        }

        // Cursor at end and pressing down selects the next widget.
        // This allows a keyboard-only user to escape the textarea with a keyboard in case they don't have a tab key.
        if (pos == max_pos && key_data->key == CODEPOINT_ARROW_DOWN) {
            return LV_KEY_NEXT;
        }

        // Cursor at first line (not index 0) and pressing up arrow makes the cursor go to index 0.
        // This makes quick navigation possible without having home/end keys.
        if (key_data->key == CODEPOINT_ARROW_UP && lvgl_textarea_is_cursor_on_first_line(focused)) {
            return LV_KEY_HOME;
        }

        // Cursor at last line (not max index) and pressing down arrow makes the cursor go to max index.
        // This makes quick navigation possible without having home/end keys.
        if (key_data->key == CODEPOINT_ARROW_DOWN && lvgl_textarea_is_cursor_on_last_line(focused)) {
            return LV_KEY_END;
        }

        // Arrow Up is translated as LV_KEY_PREV by default, so we override it to navigate within the textarea
        if (key_data->key == CODEPOINT_ARROW_UP) {
            return LV_KEY_UP;
        }

        // Arrow down is translated as LV_KEY_NEXT by default, so we override it to navigate within the textarea
        if (key_data->key == CODEPOINT_ARROW_DOWN) {
            return LV_KEY_DOWN;
        }
    }

    // A widget that is being edited, e.g. a list the user entered to select its items, gets the arrow keys
    if (focused != nullptr && lv_group_get_editing(group)) {
        if (key_data->key == CODEPOINT_ARROW_UP) {
            return LV_KEY_UP;
        } else if (key_data->key == CODEPOINT_ARROW_DOWN) {
            return LV_KEY_DOWN;
        }
    }

    if (lvgl_grid_navigation_is_container(focused)) {
        // Grid navigation moves the focus in two dimensions with the arrow keys
        // The default maps to prev/next, so we must override it
        if (key_data->key == CODEPOINT_ARROW_UP) {
            return LV_KEY_UP;
        } else if (key_data->key == CODEPOINT_ARROW_DOWN) {
            return LV_KEY_DOWN;
        }
    }

    return codepoint_to_lv_key(key_data);
}

static void lvgl_keyboard_read_cb(lv_indev_t* indev, lv_indev_data_t* data) {
    auto* wrapper = static_cast<LvglDeviceContext*>(lv_indev_get_driver_data(indev));

    KeyboardKeyData key_data = {};
    if (keyboard_read_key(wrapper->device, &key_data) != ERROR_NONE) {
        data->state = LV_INDEV_STATE_RELEASED;
        data->continue_reading = false;
        return;
    }

    lv_group_t* group = lv_indev_get_group(indev);
    if (key_data.key == CODEPOINT_FOCUS_NEXT || key_data.key == CODEPOINT_FOCUS_PREVIOUS) {
        // Devices that can only step through widgets also visit the children of grid navigation containers.
        // LVGL doesn't see these keys: the group would skip the children, as only the container is in the group.
        if (key_data.pressed && group != nullptr) {
            lvgl_grid_navigation_step(group, key_data.key == CODEPOINT_FOCUS_NEXT);
        }
        data->state = LV_INDEV_STATE_RELEASED;
        data->continue_reading = key_data.continue_reading;
        return;
    }

    data->key = key_data.key != 0 ? lvgl_keyboard_translate_key(indev, &key_data) : 0;
    data->state = key_data.pressed ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;
    data->continue_reading = key_data.continue_reading;
}

error_t lvgl_keyboard_add(struct Device* device, lv_display_t* display, lv_indev_t** out_indev) {
    if (device == NULL || out_indev == NULL) {
        return ERROR_INVALID_ARGUMENT;
    }
    if (device_get_type(device) != &KEYBOARD_TYPE) {
        return ERROR_INVALID_ARGUMENT;
    }

    // A device can reach here twice: the boot scan in lvgl_devices_attach() binds every
    // KEYBOARD_TYPE device, and a device that wasn't started yet then fires DEVICE_EVENT_STARTED
    // later. A second indev for the same device would be left dangling when the device stops.
    lv_indev_t* existing = lvgl_keyboard_find_by_device(device);
    if (existing != NULL) {
        *out_indev = existing;
        return ERROR_NONE;
    }

    auto* wrapper = new(std::nothrow) LvglDeviceContext(nullptr);
    if (wrapper == NULL) {
        return ERROR_OUT_OF_MEMORY;
    }
    wrapper->bind(device);

    lv_indev_t* indev = lv_indev_create();
    if (indev == NULL) {
        delete wrapper;
        return ERROR_OUT_OF_MEMORY;
    }

    lv_indev_set_type(indev, LV_INDEV_TYPE_KEYPAD);
    lv_indev_set_read_cb(indev, lvgl_keyboard_read_cb);
    lv_indev_set_driver_data(indev, wrapper);
    if (display != NULL) {
        lv_indev_set_display(indev, display);
    }

    lvgl_keyboard_enable(indev);

    *out_indev = indev;
    return ERROR_NONE;
}

void lvgl_keyboard_remove(lv_indev_t* indev) {
    if (indev == NULL) {
        return;
    }

    auto* wrapper = static_cast<LvglDeviceContext*>(lv_indev_get_driver_data(indev));
    lv_indev_delete(indev);
    delete wrapper;
}

lv_indev_t* lvgl_keyboard_find_by_device(Device* device) {
    lv_indev_t* indev = lv_indev_get_next(nullptr);
    while (indev != nullptr) {
        if (lv_indev_get_type(indev) == LV_INDEV_TYPE_KEYPAD) {
            auto* wrapper = static_cast<LvglDeviceContext*>(lv_indev_get_driver_data(indev));
            if (wrapper != nullptr && wrapper->device == device) {
                return indev;
            }
        }
        indev = lv_indev_get_next(indev);
    }
    return nullptr;
}

void lvgl_keyboard_enable(lv_indev_t* indev) {
    check(active_group != nullptr);
    lv_indev_set_group(indev, active_group);
}

void lvgl_keyboard_disable(lv_indev_t* indev) {
    lv_indev_set_group(indev, nullptr);
}

static bool lvgl_hardware_keyboard_check_present(Device* device, void* context) {
    bool ready = device_is_ready(device);
    bool present = ready && !keyboard_has_capability(device, KEYBOARD_CAPABILITY_RESTRICTED);
    LOG_D(TAG, "keyboard device %s: ready=%d present=%d", device->name, (int)ready, (int)present);
    if (!present) {
        return true; // keep looking
    }
    *static_cast<bool*>(context) = true;
    return false; // found one, stop iterating
}

bool lvgl_hardware_keyboard_is_available() {
    // TODO: Refactor the driver subsystem to so it does proper probing/releasing of such devices
    // This work-around exists for the Tab5 keyboard driver.
    bool present = false;
    device_for_each_of_type(&KEYBOARD_TYPE, &present, lvgl_hardware_keyboard_check_present);
    LOG_D(TAG, "lvgl_hardware_keyboard_is_available() -> %d", (int)present);
    return present;
}

void lvgl_hardware_keyboard_add_custom(lv_indev_t* indev) {
    auto* wrapper = new(std::nothrow) LvglDeviceContext(nullptr);
    if (wrapper == nullptr) {
        return;
    }

    lv_indev_set_driver_data(indev, wrapper);

    lvgl_keyboard_enable(indev);
}

void lvgl_hardware_keyboard_remove_custom(lv_indev_t* indev) {
    lvgl_keyboard_disable(indev);
    auto* wrapper = static_cast<LvglDeviceContext*>(lv_indev_get_driver_data(indev));
    lv_indev_set_driver_data(indev, nullptr);
    delete wrapper;
}

static void lvgl_software_keyboard_unpan();
static void lvgl_software_keyboard_pan(LvglSoftwareKeyboard* keyboard, lv_obj_t* textarea);
static void lvgl_software_keyboard_follow_cursor(LvglSoftwareKeyboard* keyboard, lv_obj_t* textarea);

static void textarea_show_keyboard(lv_event_t* event) {
    // Re-checked here rather than gated once at lvgl_keyboard_add_textarea() time, so a hardware
    // keyboard that connects/disconnects after the textarea was created is honored immediately.
    if (!lvgl_software_keyboard_is_enabled()) {
        return;
    }
    lv_obj_t* target = lv_event_get_current_target_obj(event);
    if (last_software_keyboard.object != nullptr) {
        lv_obj_scroll_to_view_recursive(target, LV_ANIM_OFF);
        lvgl_software_keyboard_show(&last_software_keyboard, target);
    }
}

// A multi-line textarea can be as high as the screen, so it is the line with the cursor that has to stay above the keyboard
static void textarea_cursor_moved(lv_event_t* event) {
    if (last_software_keyboard.object == nullptr || lv_obj_is_hidden(last_software_keyboard.object)) {
        return;
    }
    lv_obj_t* target = lv_event_get_current_target_obj(event);
    if (lv_keyboard_get_textarea(last_software_keyboard.object) != target) {
        return;
    }
    lvgl_software_keyboard_follow_cursor(&last_software_keyboard, target);
}

static void textarea_hide_keyboard(lv_event_t* event) {
    if (last_software_keyboard.object == nullptr) {
        return;
    }
    // Only hide if the keyboard is actually bound to the textarea that triggered this
    lv_obj_t* target = lv_event_get_current_target_obj(event);
    if (lv_keyboard_get_textarea(last_software_keyboard.object) != target) {
        return;
    }
    lvgl_software_keyboard_hide(&last_software_keyboard);
}

// The keyboard outlives the textarea, and LVGL keeps the pointer to it
static void textarea_deleted(lv_event_t* event) {
    if (last_software_keyboard.object == nullptr) {
        return;
    }
    lv_obj_t* target = lv_event_get_current_target_obj(event);
    if (lv_keyboard_get_textarea(last_software_keyboard.object) != target) {
        return;
    }
    lvgl_software_keyboard_hide(&last_software_keyboard);
    lv_keyboard_set_textarea(last_software_keyboard.object, nullptr);
}

// Registered after the keyboard's own handler, so it runs once the arrow buttons moved the cursor
static void keyboard_key_pressed(lv_event_t* event) {
    lv_obj_t* keyboard = lv_event_get_current_target_obj(event);
    lv_obj_t* textarea = lv_keyboard_get_textarea(keyboard);
    if (textarea != nullptr && !lv_obj_is_hidden(keyboard)) {
        lvgl_software_keyboard_follow_cursor(&last_software_keyboard, textarea);
    }
}

void lvgl_software_keyboard_construct(LvglSoftwareKeyboard* keyboard, lv_obj_t* parent) {
    keyboard->object = lv_keyboard_create(parent);
    lv_obj_add_event_cb(keyboard->object, keyboard_key_pressed, LV_EVENT_VALUE_CHANGED, nullptr);
    lv_obj_set_hidden(keyboard->object, true);
    last_software_keyboard = *keyboard;
}

void lvgl_software_keyboard_destruct(LvglSoftwareKeyboard* keyboard) {
    check(keyboard->object);

    lv_obj_delete(keyboard->object);
    keyboard->object = nullptr;
    panned_object = nullptr;
    resized_object = nullptr;
    active_top_object = nullptr;

    last_software_keyboard = *keyboard;
}

// The bottom of the area of the textarea that has to be visible: the line with the cursor, or the whole textarea when it is smaller
static int32_t textarea_visible_bottom(lv_obj_t* textarea) {
    lv_area_t textarea_area;
    lv_obj_get_coords(textarea, &textarea_area);
    lv_obj_t* label = lv_textarea_get_label(textarea);
    if (label == nullptr) {
        return textarea_area.y2;
    }

    lv_point_t cursor_position;
    lv_label_get_letter_pos(label, lv_textarea_get_cursor_pos(textarea), &cursor_position);
    lv_area_t label_area;
    lv_obj_get_coords(label, &label_area);
    const lv_font_t* font = lv_obj_get_style_text_font(label, LV_PART_MAIN);
    const int32_t line_bottom = label_area.y1 + cursor_position.y + lv_font_get_line_height(font) + lv_obj_get_style_pad_bottom(textarea, LV_PART_MAIN);
    return LV_MIN(textarea_area.y2, line_bottom);
}

static void lvgl_software_keyboard_pan(LvglSoftwareKeyboard* keyboard, lv_obj_t* textarea) {
    lvgl_software_keyboard_unpan();

    lv_obj_t* keyboard_parent = lv_obj_get_parent(keyboard->object);
    lv_obj_t* top = textarea;
    while (lv_obj_get_parent(top) != nullptr && lv_obj_get_parent(top) != keyboard_parent) {
        top = lv_obj_get_parent(top);
    }
    if (lv_obj_get_parent(top) == nullptr) {
        return;
    }

    lv_obj_update_layout(keyboard->object);
    lv_area_t keyboard_area;
    lv_obj_get_coords(keyboard->object, &keyboard_area);

    // The app gets shorter, so it keeps its layout and the statusbar stays in view
    lv_area_t top_area;
    lv_obj_get_coords(top, &top_area);
    const int32_t shorter_height = keyboard_area.y1 - top_area.y1;
    if (shorter_height > 0 && shorter_height < lv_obj_get_height(top)) {
        resized_original_height = lv_obj_get_style_height(top, LV_PART_MAIN);
        resized_object = top;
        lv_obj_set_height(top, shorter_height);
        lv_obj_update_layout(top);
        // A scrollable parent of the textarea shows it again, in the shorter space
        lv_obj_scroll_to_view_recursive(textarea, LV_ANIM_OFF);
    }

    active_top_object = top;
    lvgl_software_keyboard_follow_cursor(keyboard, textarea);
}

// An app with a fixed layout can still have the cursor below the keyboard, so then the app is moved up.
// The height is not changed again while typing, as that lays out the app and scrolls the textarea.
static void lvgl_software_keyboard_follow_cursor(LvglSoftwareKeyboard* keyboard, lv_obj_t* textarea) {
    if (active_top_object == nullptr) {
        return;
    }
    if (panned_object != nullptr) {
        lv_obj_set_style_translate_y(panned_object, 0, LV_STATE_DEFAULT);
        panned_object = nullptr;
    }

    lv_obj_update_layout(keyboard->object);
    lv_area_t keyboard_area;
    lv_obj_get_coords(keyboard->object, &keyboard_area);
    const int32_t overlap = textarea_visible_bottom(textarea) + LV_DPX(4) - keyboard_area.y1;
    if (overlap > 0) {
        lv_obj_set_style_translate_y(active_top_object, -overlap, LV_STATE_DEFAULT);
        panned_object = active_top_object;
    }
}

void lvgl_software_keyboard_show(LvglSoftwareKeyboard* keyboard, lv_obj_t* textarea) {
    assert(keyboard->object != nullptr);
    lv_obj_set_hidden(keyboard->object, false);
    // The textarea can be in an overlay, which is on top of its siblings
    lv_obj_move_foreground(keyboard->object);
    lv_keyboard_set_textarea(keyboard->object, textarea);
    lvgl_software_keyboard_pan(keyboard, textarea);
}

static void lvgl_software_keyboard_unpan() {
    if (panned_object != nullptr) {
        lv_obj_set_style_translate_y(panned_object, 0, LV_STATE_DEFAULT);
        panned_object = nullptr;
    }
    if (resized_object != nullptr) {
        lv_obj_set_height(resized_object, resized_original_height);
        resized_object = nullptr;
    }
    active_top_object = nullptr;
}

void lvgl_software_keyboard_hide(LvglSoftwareKeyboard* keyboard) {
    assert(keyboard->object != nullptr);
    lv_obj_set_hidden(keyboard->object, true);
    lvgl_software_keyboard_unpan();
}

bool lvgl_software_keyboard_is_enabled() {
    return !lvgl_hardware_keyboard_is_available();
}

LvglSoftwareKeyboard* lvgl_software_keyboard_get_last() {
    return &last_software_keyboard;
}

void lvgl_keyboard_add_textarea(LvglSoftwareKeyboard* keyboard, lv_obj_t* textarea) {
    lv_obj_add_event_cb(textarea, textarea_show_keyboard, LV_EVENT_FOCUSED, nullptr);
    lv_obj_add_event_cb(textarea, textarea_cursor_moved, LV_EVENT_VALUE_CHANGED, nullptr);
    lv_obj_add_event_cb(textarea, textarea_cursor_moved, LV_EVENT_KEY, nullptr);
    lv_obj_add_event_cb(textarea, textarea_hide_keyboard, LV_EVENT_DEFOCUSED, nullptr);
    lv_obj_add_event_cb(textarea, textarea_hide_keyboard, LV_EVENT_READY, nullptr);
    lv_obj_add_event_cb(textarea, textarea_deleted, LV_EVENT_DELETE, nullptr);
    lv_obj_add_event_cb(textarea, textarea_hide_keyboard, LV_EVENT_DELETE, nullptr);

    // lv_obj_t auto-remove themselves from the group when they are destroyed (last checked in LVGL 8.3)
    // The default group differs from the active one while a window without the focus is built
    lv_group_t* default_group = lv_group_get_default();
    lv_group_add_obj(default_group != active_group ? default_group : app_group, textarea);

    lvgl_software_keyboard_activate(keyboard);
}

void lvgl_software_keyboard_activate(LvglSoftwareKeyboard* keyboard) {
    auto* indev = lv_indev_get_next(nullptr);
    check(active_group);
    while (indev) {
        if (lv_indev_get_type(indev) == LV_INDEV_TYPE_KEYPAD) {
            lv_indev_set_group(indev, active_group);
        }
        indev = lv_indev_get_next(indev);
    }
}

void lvgl_software_keyboard_deactivate(LvglSoftwareKeyboard* keyboard) {
    auto* indev = lv_indev_get_next(nullptr);
    while (indev) {
        if (lv_indev_get_type(indev) == LV_INDEV_TYPE_KEYPAD) {
            lv_indev_set_group(indev, nullptr);
        }
        indev = lv_indev_get_next(indev);
    }
}

}