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
// The group that keypad indevs are attached to: keyboard_group, or the group of an overlay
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
    active_group = nullptr;
}

void lvgl_keyboard_set_active_group(lv_group_t* group) {
    active_group = group != nullptr ? group : keyboard_group;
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
    return keyboard_group;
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

// ==================== Mobile keyboard long-press pop-over ====================
//
// Pressing and holding a key that has alternate characters (the number row -> the symbols reached
// with Shift, the top letter row -> the digits above those keys, vowels and a few consonants ->
// common Western-European accents) shows them in a small
// pop-over above the key, like a mobile keyboard, so the layouts don't have to be switched to
// reach them. Tapping an alternate types it instead of the key's own character. A key with
// alternates is never typed on press: a quick tap types it on release, while a hold reveals the
// pop-over without typing the key. Gated by the "Mobile keyboard" setting
// (settings::keyboard::KeyboardSettings.mobileKeyboardEnabled); while disabled, pressing and
// holding behaves like a normal press.

namespace {

// One alternate per digit: the symbol reached with Shift on a US layout.
const char* const ALT_1[] = { "!", nullptr };
const char* const ALT_2[] = { "@", nullptr };
const char* const ALT_3[] = { "#", nullptr };
const char* const ALT_4[] = { "$", nullptr };
const char* const ALT_5[] = { "%", nullptr };
const char* const ALT_6[] = { "^", nullptr };
const char* const ALT_7[] = { "&", nullptr };
const char* const ALT_8[] = { "*", nullptr };
const char* const ALT_9[] = { "(", nullptr };
const char* const ALT_0[] = { ")", nullptr };

// Top letter row (q..p): long-press reveals the digit that sits above the key on a US number row.
// The vowels and y keep their accented variants after the digit, so those stay reachable on a
// device that has no other way to type them.
const char* const ALT_Q[] = { "1", nullptr };
const char* const ALT_W[] = { "2", nullptr };
const char* const ALT_E[] = { "3", "\u00E8", "\u00E9", "\u00EA", "\u00EB", nullptr }; // 3 then e-grave e-acute e-circumflex e-diaeresis
const char* const ALT_R[] = { "4", nullptr };
const char* const ALT_T[] = { "5", nullptr };
const char* const ALT_Y[] = { "6", "\u00FD", nullptr }; // 6 then y-acute
const char* const ALT_U[] = { "7", "\u00F9", "\u00FA", "\u00FB", "\u00FC", nullptr }; // 7 then u-grave u-acute u-circumflex u-diaeresis
const char* const ALT_I[] = { "8", "\u00EC", "\u00ED", "\u00EE", "\u00EF", nullptr }; // 8 then i-grave i-acute i-circumflex i-diaeresis
const char* const ALT_O[] = { "9", "\u00F2", "\u00F3", "\u00F4", "\u00F6", nullptr }; // 9 then o-grave o-acute o-circumflex o-diaeresis
const char* const ALT_P[] = { "0", nullptr };

// Accented variants for the letters outside the top row.
const char* const ALT_A[] = { "\u00E0", "\u00E1", "\u00E2", "\u00E4", nullptr }; // a-grave a-acute a-circumflex a-diaeresis
const char* const ALT_C[] = { "\u00E7", nullptr }; // c-cedilla
const char* const ALT_N[] = { "\u00F1", nullptr }; // n-tilde

struct KeyAlternates {
    char key;                        // Lower-case key character; letters are matched case-insensitively
    const char* const* alternates;   // NULL-terminated list shown in the pop-over
};

const KeyAlternates KEY_ALTERNATES[] = {
    // Number row of the ?123 layout: the symbols reached with Shift.
    { '1', ALT_1 }, { '2', ALT_2 }, { '3', ALT_3 }, { '4', ALT_4 }, { '5', ALT_5 },
    { '6', ALT_6 }, { '7', ALT_7 }, { '8', ALT_8 }, { '9', ALT_9 }, { '0', ALT_0 },
    // Top row of the letter layout: the digit above each key; the vowels and y also keep accents.
    { 'q', ALT_Q }, { 'w', ALT_W }, { 'e', ALT_E }, { 'r', ALT_R }, { 't', ALT_T },
    { 'y', ALT_Y }, { 'u', ALT_U }, { 'i', ALT_I }, { 'o', ALT_O }, { 'p', ALT_P },
    // Accented letters outside the top row.
    { 'a', ALT_A }, { 'c', ALT_C }, { 'n', ALT_N },
};

// Returns the alternate characters for a single-character key's text, or nullptr when the key has
// none (only those keys get a pop-over).
const char* const* lookup_alternates(const char* key_text) {
    if (key_text == nullptr || key_text[0] == '\0' || key_text[1] != '\0') {
        return nullptr;
    }
    char c = key_text[0];
    if (c >= 'A' && c <= 'Z') {
        c = static_cast<char>(c - 'A' + 'a');
    }
    for (const auto& entry : KEY_ALTERNATES) {
        if (entry.key == c) {
            return entry.alternates;
        }
    }
    return nullptr;
}

// State for one keyboard the pop-over was installed on. Kept in a small linked list so the pop-over
// can be found again when the keyboard is hidden (to dismiss a lingering pop-over) or deleted (to
// free the state and its pop-over).
struct PopoverState {
    lv_obj_t* keyboard;
    lv_obj_t* popup;                 // button-matrix listing the alternates; sibling of the keyboard
    bool suppress_next;              // the next value-changed is a long-press release: don't type the key's own character
    bool popup_open;
    uint32_t popover_button;         // the key whose pop-over is showing; tells its auto-repeat from a press on another key
    uint32_t pending_button;         // key whose typing is deferred to the release (it has alternates); LV_BUTTONMATRIX_BUTTON_NONE when none
    uint32_t popover_count;          // number of alternates listed in the pop-over (for slide hit-testing)
    lv_indev_t* slide_indev;         // the pointer holding a key open in slide mode; releasing it completes the slide
    lvgl_keyboard_popover_type_cb type_cb;
    void* user_data;
    PopoverState* next;
};

PopoverState* popover_states = nullptr;
bool mobile_popover_enabled = false; // mirrors the "Mobile keyboard" setting; applied by the caller
bool mobile_popover_slide = false;   // mirrors the pop-over mode setting: slide mode picks an alternate by sliding; applied by the caller

void popover_hide(PopoverState* state) {
    state->slide_indev = nullptr; // the pop-over is going away: any in-progress slide is over
    if (state->popup_open && state->popup != nullptr) {
        lv_obj_set_hidden(state->popup, true);
        lv_obj_set_press_lock(state->keyboard, false); // release the slide-mode press lock
        state->popup_open = false;
    }
}

// Shows the pop-over above the pressed key, listing the key's alternate characters.
void popover_show(PopoverState* state, const char* key_text, lv_event_t* event) {
    const char* const* alternates = lookup_alternates(key_text);
    if (alternates == nullptr) {
        return; // the key has no alternates: behave like a normal press
    }
    lv_indev_t* indev = lv_event_get_indev(event);
    if (indev == nullptr) {
        return;
    }

    lv_obj_t* popup = state->popup;
    lv_buttonmatrix_set_map(popup, alternates);

    // Size the pop-over to fit the alternates in a single row, capped to the keyboard's width.
    uint32_t count = 0;
    while (alternates[count] != nullptr) {
        count++;
    }
    state->popover_count = count;
    lv_obj_t* parent = lv_obj_get_parent(state->keyboard);
    int32_t available_width = lv_obj_get_width(parent);
    int32_t width = static_cast<int32_t>(count) * LV_DPX(46);
    if (width > available_width) {
        width = available_width;
    }
    lv_obj_set_size(popup, width, LV_DPX(52));

    // Centre it above the pressed key (the pointer's current position), falling back to below the
    // key when there is no room above.
    lv_area_t parent_area;
    lv_obj_get_coords(parent, &parent_area);
    lv_point_t point;
    lv_indev_get_point(indev, &point);
    int32_t local_x = point.x - parent_area.x1;
    int32_t local_y = point.y - parent_area.y1;
    int32_t x = local_x - width / 2;
    int32_t y = local_y - LV_DPX(52) - LV_DPX(10);
    if (x < 0) {
        x = 0;
    } else if (x + width > available_width) {
        x = available_width - width;
    }
    if (y < 0) {
        y = local_y + LV_DPX(10);
    }
    lv_obj_set_pos(popup, x, y);

    lv_obj_set_hidden(popup, false);
    lv_obj_move_foreground(popup);
    state->popup_open = true;
    state->suppress_next = true; // the release of this long-press must not type the key's own character
    if (mobile_popover_slide) {
        state->slide_indev = indev; // remember the holding pointer: releasing it completes the slide
        // Keep the press on the keyboard while the finger slides onto the pop-over: LVGL otherwise
        // moves the press to the object under the finger mid-gesture (the keyboard gets a press-lost
        // and the release goes to the pop-over), so it would never reach the slide handler. Tap mode
        // never press-locks, so its behaviour is unchanged.
        lv_obj_set_press_lock(state->keyboard, true);
    }
}

void popover_popup_value_changed(lv_event_t* event) {
    PopoverState* state = static_cast<PopoverState*>(lv_event_get_user_data(event));
    lv_obj_t* popup = static_cast<lv_obj_t*>(lv_event_get_current_target_obj(event));
    uint32_t button = lv_buttonmatrix_get_selected_button(popup);
    if (button == LV_BUTTONMATRIX_BUTTON_NONE) {
        return;
    }
    const char* text = lv_buttonmatrix_get_button_text(popup, button);
    popover_hide(state);
    if (text == nullptr || text[0] == '\0') {
        return;
    }
    if (state->type_cb != nullptr) {
        state->type_cb(text, state->user_data);
    } else {
        // Default: insert into the keyboard's textarea, like a normal key press.
        lv_obj_t* textarea = lv_keyboard_get_textarea(state->keyboard);
        if (textarea != nullptr) {
            lv_textarea_add_text(textarea, text);
        }
    }
}

void popover_key_pressed(lv_event_t* event) {
    PopoverState* state = static_cast<PopoverState*>(lv_event_get_user_data(event));
    popover_hide(state); // a new press dismisses any pop-over left showing, so the next key types
    // A new press ends the previous interaction: if the pointer slid off the key after a long-press
    // (no value-changed fires on release), the stale suppress flag must not swallow the next key.
    state->suppress_next = false;
}

void popover_key_long_pressed(lv_event_t* event) {
    PopoverState* state = static_cast<PopoverState*>(lv_event_get_user_data(event));
    popover_hide(state); // dismiss any pop-over left over from a previous long-press
    state->pending_button = LV_BUTTONMATRIX_BUTTON_NONE; // this is a hold: the deferred key must not type on the release
    if (!mobile_popover_enabled) {
        return; // setting disabled: a press-and-hold behaves like a normal press
    }
    lv_obj_t* keyboard = static_cast<lv_obj_t*>(lv_event_get_current_target_obj(event));
    uint32_t button = lv_buttonmatrix_get_selected_button(keyboard);
    if (button == LV_BUTTONMATRIX_BUTTON_NONE) {
        return;
    }
    state->popover_button = button; // remember which key owns the pop-over, to tell its repeats from other presses
    popover_show(state, lv_buttonmatrix_get_button_text(keyboard, button), event);
}

// Replaces lv_keyboard_def_event_cb (removed on install) so the keyboard keeps its normal behaviour,
// while a key with alternates has its typing deferred to the release (so holding it for the pop-over
// never types it) and any other press first dismisses a lingering pop-over.
void popover_key_value_changed(lv_event_t* event) {
    PopoverState* state = static_cast<PopoverState*>(lv_event_get_user_data(event));
    if (state->suppress_next) {
        state->suppress_next = false;
        return; // the release of a long-press: the pop-over is showing an alternate instead
    }
    if (state->popup_open) {
        if (mobile_popover_slide && state->slide_indev != nullptr) {
            return; // slide mode: the holding finger is still down; only its release completes the selection
        }
        // Holding a key sends LV_EVENT_LONG_PRESSED_REPEAT every ~100ms and the button-matrix re-types
        // it on each, so swallow the value-changes belonging to the key that owns the pop-over (its
        // repeats and its release). A value-change for any *other* key falls through instead: it
        // dismisses the pop-over and types that key in the same tap, so switching keys never costs a
        // second press. The selected button is tracked by the button-matrix itself, so this is correct
        // even if the press handler above hasn't run yet.
        uint32_t btn = lv_buttonmatrix_get_selected_button(state->keyboard);
        if (btn == state->popover_button) {
            return;
        }
    }
    if (!state->popup_open && mobile_popover_enabled) {
        // The button-matrix fires value-changed on press, but this press may turn into a long-press
        // that reveals the pop-over. Hold the typing until the release instead: a quick tap types in
        // popover_key_released, a hold clears the pending key (see popover_key_long_pressed), so the
        // held key is never sent to the text.
        uint32_t btn = lv_buttonmatrix_get_selected_button(state->keyboard);
        if (btn != LV_BUTTONMATRIX_BUTTON_NONE &&
            lookup_alternates(lv_buttonmatrix_get_button_text(state->keyboard, btn)) != nullptr) {
            state->pending_button = btn;
            return;
        }
    }
    state->pending_button = LV_BUTTONMATRIX_BUTTON_NONE;
    popover_hide(state);
    lv_keyboard_def_event_cb(event);
}

// Returns the index of the pop-over button under a display-coordinate point, or
// LV_BUTTONMATRIX_BUTTON_NONE when the point is not over the pop-over. The pop-over lists its
// alternates as a single even row, so the column follows from the point's x within the pop-over.
uint32_t popover_hit_test(PopoverState* state, lv_point_t* point) {
    lv_obj_t* popup = state->popup;
    if (popup == nullptr || state->popover_count == 0) {
        return LV_BUTTONMATRIX_BUTTON_NONE;
    }
    lv_area_t area;
    lv_obj_get_coords(popup, &area);
    if (point->x < area.x1 || point->x > area.x2 || point->y < area.y1 || point->y > area.y2) {
        return LV_BUTTONMATRIX_BUTTON_NONE;
    }
    int32_t width = lv_area_get_width(&area) + 1;
    int32_t column = (point->x - area.x1) * static_cast<int32_t>(state->popover_count) / width;
    if (column < 0) {
        column = 0;
    } else if (column >= static_cast<int32_t>(state->popover_count)) {
        column = static_cast<int32_t>(state->popover_count) - 1;
    }
    return static_cast<uint32_t>(column);
}

// Completes the release of a key that has alternates: in slide mode, the finger that held the key
// open is lifted (typing the alternate under it, if any); otherwise a quick tap on a key whose
// typing was deferred on press types that key (only a tap reaches here with a pending key; a hold
// clears it), so the pop-over never coincides with the key's own character being typed.
void popover_key_released(lv_event_t* event) {
    PopoverState* state = static_cast<PopoverState*>(lv_event_get_user_data(event));
    if (mobile_popover_slide && state->slide_indev != nullptr &&
        lv_event_get_indev(event) == state->slide_indev) {
        // Slide mode: the finger that held the key open is being lifted. Type the alternate it is
        // over (if any), then dismiss the pop-over. Releasing without sliding over one types nothing.
        lv_indev_t* indev = state->slide_indev;
        lv_point_t point;
        lv_indev_get_point(indev, &point);
        uint32_t target = popover_hit_test(state, &point);
        popover_hide(state);
        if (target != LV_BUTTONMATRIX_BUTTON_NONE) {
            const char* text = lv_buttonmatrix_get_button_text(state->popup, target);
            if (text != nullptr && text[0] != '\0') {
                if (state->type_cb != nullptr) {
                    state->type_cb(text, state->user_data);
                } else {
                    lv_obj_t* textarea = lv_keyboard_get_textarea(state->keyboard);
                    if (textarea != nullptr) {
                        lv_textarea_add_text(textarea, text);
                        if (!lv_obj_is_hidden(state->keyboard)) {
                            lvgl_software_keyboard_follow_cursor(&last_software_keyboard, textarea);
                        }
                    }
                }
            }
        }
        return;
    }
    uint32_t button = state->pending_button;
    state->pending_button = LV_BUTTONMATRIX_BUTTON_NONE;
    if (button == LV_BUTTONMATRIX_BUTTON_NONE) {
        return; // not a deferred tap: normal keys typed on press, holds typed nothing
    }
    const char* text = lv_buttonmatrix_get_button_text(state->keyboard, button);
    if (text == nullptr || text[0] == '\0') {
        return;
    }
    lv_obj_t* textarea = lv_keyboard_get_textarea(state->keyboard);
    if (textarea != nullptr) {
        lv_textarea_add_text(textarea, text);
        if (!lv_obj_is_hidden(state->keyboard)) {
            lvgl_software_keyboard_follow_cursor(&last_software_keyboard, textarea);
        }
    }
}

void popover_popup_deleted(lv_event_t* event) {
    PopoverState* state = static_cast<PopoverState*>(lv_event_get_user_data(event));
    state->popup = nullptr; // the pop-over is being destroyed; don't try to delete it again
}

void popover_keyboard_deleted(lv_event_t* event) {
    PopoverState* state = static_cast<PopoverState*>(lv_event_get_user_data(event));
    // The pop-over is a sibling of the keyboard, so it outlives the keyboard's own deletion unless it
    // is removed here. Free it and unlink the state from the list.
    if (state->popup != nullptr) {
        lv_obj_delete(state->popup);
    }
    PopoverState** link = &popover_states;
    while (*link != nullptr && *link != state) {
        link = &((*link)->next);
    }
    if (*link == state) {
        *link = state->next;
    }
    delete state;
}

PopoverState* popover_find_state(lv_obj_t* keyboard) {
    for (PopoverState* state = popover_states; state != nullptr; state = state->next) {
        if (state->keyboard == keyboard) {
            return state;
        }
    }
    return nullptr;
}

// Dismisses a lingering pop-over when its keyboard is hidden (e.g. the textarea lost focus).
void popover_hide_for_keyboard(lv_obj_t* keyboard) {
    PopoverState* state = popover_find_state(keyboard);
    if (state != nullptr) {
        popover_hide(state);
    }
}

} // namespace

void lvgl_keyboard_set_mobile_popover_enabled(bool enabled) {
    mobile_popover_enabled = enabled;
}

void lvgl_keyboard_set_mobile_popover_slide(bool slide) {
    mobile_popover_slide = slide;
}

void lvgl_keyboard_install_mobile_popover(lv_obj_t* keyboard, lvgl_keyboard_popover_type_cb type_cb, void* user_data) {
    if (keyboard == nullptr) {
        return;
    }

    PopoverState* state = new PopoverState{};
    state->keyboard = keyboard;
    state->type_cb = type_cb;
    state->user_data = user_data;
    state->pending_button = LV_BUTTONMATRIX_BUTTON_NONE;
    state->slide_indev = nullptr;

    // The pop-over is a sibling of the keyboard (child of the same parent) so it is not clipped by the
    // keyboard and can extend above it, like the mobile keyboards it imitates.
    lv_obj_t* parent = lv_obj_get_parent(keyboard);
    state->popup = lv_buttonmatrix_create(parent);
    // The keyboard sets click_focusable=false on itself so clicking its keys never moves focus off the
    // textarea (lv_keyboard.c does the same). The pop-over must do the same: it is a sibling that
    // auto-joins the default group, so with the default click_focusable=true, clicking it would focus
    // it, defocus the textarea, and hide the keyboard out from under the user's finger.
    lv_obj_set_click_focusable(state->popup, false);
    lv_obj_set_hidden(state->popup, true);
    lv_obj_set_style_bg_opa(state->popup, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(state->popup, LV_DPX(8), 0);
    lv_obj_add_event_cb(state->popup, popover_popup_value_changed, LV_EVENT_VALUE_CHANGED, state);
    lv_obj_add_event_cb(state->popup, popover_popup_deleted, LV_EVENT_DELETE, state);

    // Replace the keyboard's default value-changed handler (which types the pressed key) with one that
    // preserves it, and watch press/long-press/release to drive the pop-over and the deferred typing.
    // Registered before the keyboard's own handlers so those still run after the default handling.
    lv_obj_remove_event_cb(keyboard, lv_keyboard_def_event_cb);
    lv_obj_add_event_cb(keyboard, popover_key_value_changed, LV_EVENT_VALUE_CHANGED, state);
    lv_obj_add_event_cb(keyboard, popover_key_pressed, LV_EVENT_PRESSED, state);
    lv_obj_add_event_cb(keyboard, popover_key_long_pressed, LV_EVENT_LONG_PRESSED, state);
    lv_obj_add_event_cb(keyboard, popover_key_released, LV_EVENT_RELEASED, state);
    lv_obj_add_event_cb(keyboard, popover_keyboard_deleted, LV_EVENT_DELETE, state);

    state->next = popover_states;
    popover_states = state;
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
    lvgl_keyboard_install_mobile_popover(keyboard->object, nullptr, nullptr);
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
    popover_hide_for_keyboard(keyboard->object);
    lvgl_software_keyboard_unpan();
}

bool lvgl_software_keyboard_is_enabled() {
    // The "Mobile keyboard" addon, when enabled, makes the on-screen keyboard available even when a
    // hardware keyboard is present — that's the point of a mobile-style keyboard, and it's the only
    // way to reach the long-press pop-over on a device that also has a physical keyboard. Otherwise
    // the on-screen keyboard is used only when no hardware keyboard exists (default behaviour).
    return mobile_popover_enabled || !lvgl_hardware_keyboard_is_available();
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
    lv_group_add_obj(keyboard_group, textarea);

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