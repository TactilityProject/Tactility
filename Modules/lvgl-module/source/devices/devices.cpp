#include <lvgl/devices/display.h>
#include <lvgl/devices/device_context.h>
#include <lvgl/devices/devices_private.h>
#include <lvgl/devices/keyboard.h>
#include <lvgl/devices/mouse.h>
#include <lvgl/devices/pointer.h>
#include <lvgl/devices/touchbar.h>
#include <lvgl/listener_private.h>
#include <lvgl/lvgl.h>
#include <lvgl/module.h>
#include <tactility/check.h>
#include <tactility/concurrent/mutex.h>
#include <tactility/concurrent/thread.h>
#include <tactility/device.h>
#include <tactility/device_event.h>
#include <tactility/drivers/display.h>
#include <tactility/drivers/keyboard.h>
#include <tactility/drivers/mouse.h>
#include <tactility/drivers/touch.h>
#include <tactility/drivers/touchbar.h>
#include <tactility/log.h>
#include <tactility/memory.h>

#include <tactility/Memory.hpp>

#include <lvgl.h>

#include <lvgl/theme_private.h>

#include <cstddef>

#ifdef ESP_PLATFORM
#include <sdkconfig.h>
#endif

// Lines per draw buffer from lvgl.drawBufferLines in device.properties, 0 to choose per display
#ifdef CONFIG_TT_LVGL_DRAW_BUFFER_LINES
constexpr uint16_t DRAW_BUFFER_LINES = CONFIG_TT_LVGL_DRAW_BUFFER_LINES;
#elif !defined(ESP_PLATFORM)
// Memory is plentiful on POSIX, and a full height buffer draws a frame in one flush
constexpr uint16_t DRAW_BUFFER_LINES = UINT16_MAX;
#else
constexpr uint16_t DRAW_BUFFER_LINES = 0;
#endif

constexpr auto* TAG = "lvgl";

/** The task that builds the widgets of the UI and reads its settings */
constexpr size_t UI_TASK_STACK_SIZE = 8192;

extern "C" LvglModuleConfig lvgl_module_config;

// Boards are not expected to expose more devices of a single type than this; device_for_each_of_type()
// callbacks run under the device ledger lock, so devices are collected here and processed afterwards.
constexpr auto LVGL_DEVICES_MAX_PER_TYPE = 8;
// Pointer and touch devices are collected in one list
constexpr auto LVGL_DEVICES_MAX_COMBINED_INPUT = LVGL_DEVICES_MAX_PER_TYPE * 2;

struct LvglDeviceList {
    struct Device* devices[LVGL_DEVICES_MAX_COMBINED_INPUT];
    size_t count;
    size_t limit;
    /** Collected although it's stopping, for a device that failed to stop. Nullable. */
    struct Device* stop_failed;
};

/**
 * Fires periodically while a slow-refresh display (e.g. e-paper) is bound. Once
 * lv_display_get_inactive_time(), the time since the last real input event tracked in lv_indev.c,
 * crosses this threshold, invalidates the whole active screen so LVGL redraws every widget
 * through its own draw_bitmap() calls, clearing ghosting that normal partial redraws leave behind
 * over time. Checking real input activity rather than time since last draw means a redraw during
 * active use, such as a blinking cursor, never resets the timer, so this only ever acts once
 * genuinely idle.
 */
constexpr uint32_t IDLE_REPAINT_MS = 5000;

/** Render period of DISPLAY_CAPABILITY_SLOW_REFRESH displays */
constexpr uint32_t SLOW_REFRESH_PERIOD_MS = 100;

constexpr uint32_t ACTIVITY_MARGIN_MS = 20;
constexpr uint32_t MAX_ACTIVITY_READ_SKEW_MS = 5;

struct IdleRepaintContext {
    lv_display_t* lvgl_display;
    struct Device* kernel_display_device;
    lv_timer_t* timer;
    // Tick of the last input that the flags below already account for
    uint32_t handled_activity_at;
    // Set once the invalidate+lv_refr_now() repaint has run for the current idle stretch, so it
    // isn't redone every tick while still idle.
    bool repaint_done_since_activity;
    // Set only once display_refresh() itself returns ERROR_NONE, tracked separately from
    // repaint_done_since_activity so a failed refresh (e.g. ERROR_RESOURCE) keeps getting retried
    // on later idle ticks instead of being silently skipped for the rest of the idle stretch.
    bool refresh_done_since_activity;
};

// One slot per bound display that is DISPLAY_CAPABILITY_SLOW_REFRESH. A slot without a timer is free.
struct IdleRepaintContexts {
    IdleRepaintContext slots[LVGL_DEVICES_MAX_PER_TYPE] = {};
};

// Allocated once in external memory when available
static IdleRepaintContext* idle_repaint_contexts() {
    static IdleRepaintContexts* instance = tt::newObject<IdleRepaintContexts>();
    check(instance != nullptr);
    return instance->slots;
}

extern "C" {

static bool lvgl_device_list_collect(struct Device* device, void* context) {
    struct LvglDeviceList* list = (struct LvglDeviceList*)context;
    // Devices that start later are bound by lvgl_on_device_event()
    const bool usable = device_is_ready(device) && (!device_is_stopping(device) || device == list->stop_failed);
    if (list->count < list->limit && usable && device_get(device) == ERROR_NONE) {
        list->devices[list->count++] = device;
    }
    return true;
}

static void lvgl_device_list_release(struct LvglDeviceList* list) {
    for (size_t i = 0; i < list->count; i++) {
        device_put(list->devices[i]);
    }
}

// Only touched with the LVGL lock held. Keeps a callback that waits for the lock during
// lvgl_devices_detach() from binding a device after the indevs were torn down.
static bool devices_attached = false;
static EventSubscription* device_subscription = nullptr;
/** Set by lvgl_pause_rendering_at_start(), until lvgl_resume_rendering() */
static bool rendering_paused = false;

void lvgl_pause_rendering_at_start(void) {
    rendering_paused = true;
}

void lvgl_resume_rendering(void) {
    if (!rendering_paused) {
        return;
    }
    rendering_paused = false;
    for (lv_display_t* display = lv_display_get_next(NULL); display != NULL; display = lv_display_get_next(display)) {
        lv_display_enable_invalidation(display, true);
        lv_timer_t* timer = lv_display_get_refr_timer(display);
        if (timer != NULL) {
            lv_timer_resume(timer);
        }
        lv_obj_invalidate(lv_display_get_screen_active(display));
    }
}

static lv_indev_t* lvgl_find_indev_by_device(struct Device* device) {
    for (lv_indev_t* indev = lv_indev_get_next(NULL); indev != NULL; indev = lv_indev_get_next(indev)) {
        auto* context = static_cast<LvglDeviceContext*>(lv_indev_get_driver_data(indev));
        if (context != nullptr && context->device == device) {
            return indev;
        }
    }
    return nullptr;
}

// Slow panels cause taps to be missed due to the long update time, prevent that
// Scroll momentum is disabled because every step of it redraws the scrolled area
static void lvgl_pointer_apply_display_timing(lv_display_t* display, lv_indev_t* const* slots) {
    auto* wrapper = static_cast<struct LvglDeviceContext*>(lv_display_get_driver_data(display));
    if (wrapper == nullptr || !display_has_capability(wrapper->device, DISPLAY_CAPABILITY_SLOW_REFRESH)) {
        return;
    }
    for (uint8_t slot = 0; slot < LVGL_POINTER_MAX_SLOTS; slot++) {
        lv_indev_set_long_press_time(slots[slot], 2000);
        lv_indev_set_scroll_throw(slots[slot], 100);
    }
}

static void lvgl_bind_input_device(struct Device* device, lv_display_t* display) {
    if (lvgl_find_indev_by_device(device) != nullptr) {
        return;
    }
    const struct DeviceType* type = device_get_type(device);
    if (type == &KEYBOARD_TYPE) {
        lv_indev_t* indev;
        if (lvgl_keyboard_add(device, display, &indev) != ERROR_NONE) {
            LOG_E(TAG, "Failed to bind %s to LVGL", device->name);
        }
    } else if (type == &TOUCHBAR_TYPE) {
        lv_indev_t* indev;
        if (lvgl_touchbar_add(device, display, &indev) != ERROR_NONE) {
            LOG_E(TAG, "Failed to bind %s to LVGL", device->name);
        }
    } else if (type == &MOUSE_TYPE) {
        lv_indev_t* indev;
        if (lvgl_mouse_add(device, display, &indev) != ERROR_NONE) {
            LOG_E(TAG, "Failed to bind %s to LVGL", device->name);
        }
    } else if (type == &TOUCH_TYPE) {
        if (device_get_driver(device)->api == NULL) {
            return;
        }
        lv_indev_t* indevs[LVGL_POINTER_MAX_SLOTS];
        if (lvgl_pointer_add(device, display, LVGL_POINTER_MAX_SLOTS, indevs) != ERROR_NONE) {
            LOG_E(TAG, "Failed to bind %s to LVGL", device->name);
        } else if (display != nullptr) {
            lvgl_pointer_apply_display_timing(display, indevs);
        }
    }
}

static void lvgl_unbind_input_device(struct Device* device) {
    lv_indev_t* indev = lvgl_find_indev_by_device(device);
    if (indev == nullptr) {
        return;
    }
    const struct DeviceType* type = device_get_type(device);
    if (type == &KEYBOARD_TYPE) {
        lvgl_keyboard_remove(indev);
    } else if (type == &TOUCHBAR_TYPE) {
        lvgl_touchbar_remove(indev);
    } else if (type == &MOUSE_TYPE) {
        lvgl_mouse_remove(indev);
    } else if (type == &TOUCH_TYPE) {
        lvgl_pointer_remove(indev);
    }
}

// Reads the tick of the last input, which the display only exposes as time since then.
// Fails when the task was preempted during the read, which would skew the result beyond ACTIVITY_MARGIN_MS.
static bool read_activity(lv_display_t* display, uint32_t* inactive_ms, uint32_t* activity_at) {
    const uint32_t start = lv_tick_get();
    *inactive_ms = lv_display_get_inactive_time(display);
    if (lv_tick_get() - start > MAX_ACTIVITY_READ_SKEW_MS) {
        return false;
    }
    *activity_at = start - *inactive_ms;
    return true;
}

static void idle_repaint_timer_cb(lv_timer_t* timer) {
    auto* ctx = static_cast<IdleRepaintContext*>(lv_timer_get_user_data(timer));
    uint32_t inactive_ms;
    uint32_t activity_at;
    if (!read_activity(ctx->lvgl_display, &inactive_ms, &activity_at)) {
        return;
    }
    // Any difference beyond the margin is new input, also when the tick counter wrapped in between
    const uint32_t activity_delta = activity_at - ctx->handled_activity_at;
    if (activity_delta > ACTIVITY_MARGIN_MS && activity_delta < 0U - ACTIVITY_MARGIN_MS) {
        ctx->handled_activity_at = activity_at;
        ctx->repaint_done_since_activity = false;
        ctx->refresh_done_since_activity = false;
    }
    if (inactive_ms < IDLE_REPAINT_MS) {
        return;
    }
    if (!ctx->repaint_done_since_activity) {
        ctx->repaint_done_since_activity = true;
        lv_obj_invalidate(lv_display_get_screen_active(ctx->lvgl_display));
        // lv_refr_now() runs the redraw synchronously, so display_refresh() below sees the
        // now-current framebuffer instead of stale content from before the invalidate.
        lv_refr_now(ctx->lvgl_display);
    }
    if (ctx->refresh_done_since_activity) {
        return;
    }
    // Under PARTIAL render mode the repaint above still tiles into ordinary sub-threshold
    // draw_bitmap() calls that stay in fast MODE_DU, which alone never fully clears prior
    // ghosting even when it draws the correct pixels. This forces the quality pass that clears
    // it. Tracked separately from the repaint so a failure here (e.g. ERROR_RESOURCE) retries on
    // the next idle tick instead of also repeating the repaint, which succeeded already.
    if (display_refresh(ctx->kernel_display_device) == ERROR_NONE) {
        ctx->refresh_done_since_activity = true;
    }
}

// A rotation redraws the whole screen. Clearing the panel first draws the new content without ghosting of the old one.
static void slow_refresh_rotation_cb(lv_event_t* event) {
    display_clear(static_cast<struct Device*>(lv_event_get_user_data(event)));
}

// From lvgl.preferExternalRam in device.properties, chosen per display when it's absent
static bool get_prefer_external_ram(struct Device* display) {
#if defined(CONFIG_TT_LVGL_PREFER_EXTERNAL_RAM)
    return true;
#elif defined(CONFIG_TT_LVGL_PREFER_INTERNAL_RAM)
    return false;
#else
    // Slow refresh drivers never DMA from the draw buffer (ADR 0035)
    return memory_external_total() > 0 && display_has_capability(display, DISPLAY_CAPABILITY_SLOW_REFRESH);
#endif
}

static uint16_t get_buffer_height(struct Device* display, uint16_t vres, bool prefer_external_ram) {
    if (DRAW_BUFFER_LINES > 0) {
        return DRAW_BUFFER_LINES < vres ? DRAW_BUFFER_LINES : vres;
    }
    // Slow refresh drivers start a panel update shortly after the first strip of a redraw. When rendering
    // the other strips takes longer than that, the screen updates in two visible steps. A full height
    // buffer delivers a redraw in one draw_bitmap() call (ADR 0035).
    if (prefer_external_ram && memory_external_total() > 0 && display_has_capability(display, DISPLAY_CAPABILITY_SLOW_REFRESH)) {
        return vres;
    }
    return vres > 10 ? vres / 10 : vres;
}

/** @return the slot of a bound display, or a free one for nullptr. Returns nullptr when there is none. */
static IdleRepaintContext* find_idle_repaint_context(lv_display_t* display) {
    for (size_t i = 0; i < LVGL_DEVICES_MAX_PER_TYPE; i++) {
        IdleRepaintContext* ctx = &idle_repaint_contexts()[i];
        if (ctx->lvgl_display == display) {
            return ctx;
        }
    }
    return nullptr;
}

static lv_display_t* lvgl_find_display_by_device(struct Device* device) {
    for (lv_display_t* display = lv_display_get_next(nullptr); display != nullptr; display = lv_display_get_next(display)) {
        auto* context = static_cast<LvglDeviceContext*>(lv_display_get_driver_data(display));
        if (context != nullptr && context->device == device) {
            return display;
        }
    }
    return nullptr;
}

static void lvgl_bind_display(struct Device* kernel_display_device) {
    if (lvgl_find_display_by_device(kernel_display_device) != nullptr) {
        return;
    }

    // Placeholder drivers (boards not yet migrated to the kernel display driver) register with a
    // NULL api: they exist so the devicetree node resolves, but have nothing for LVGL to bind to.
    if (device_get_driver(kernel_display_device)->api == NULL) {
        return;
    }

    uint16_t vres = display_get_resolution_y(kernel_display_device);
    enum DisplayColorFormat color_format = display_get_color_format(kernel_display_device);
    bool swap_bytes = color_format == DISPLAY_COLOR_FORMAT_RGB565_SWAPPED ||
        color_format == DISPLAY_COLOR_FORMAT_BGR565_SWAPPED ||
        color_format == DISPLAY_COLOR_FORMAT_BGR565;
    bool display_requires_full_frame = display_has_capability(kernel_display_device, DISPLAY_CAPABILITY_REQUIRES_FULL_FRAME);
    // Without CAP_SWAP_XY the driver can't rotate 90/270 in hardware (display_swap_xy() is
    // null and silently skipped by lvgl_display_apply_rotation()). LVGL would still switch
    // its own logical w/h for those rotations, mismatching the panel's fixed physical
    // orientation (e.g. RGB/DPI panels, whose video timing is fixed at panel-init time).
    // sw_rotate makes LVGL rotate the rendered pixels in software instead, so the driver
    // itself is never asked to do something it can't.
    bool can_hw_rotate = display_has_capability(kernel_display_device, DISPLAY_CAPABILITY_CAP_SWAP_XY) &&
        display_has_capability(kernel_display_device, DISPLAY_CAPABILITY_CAP_MIRROR);
    bool prefer_external_ram = get_prefer_external_ram(kernel_display_device);
    struct LvglDisplayConfig lvgl_display_config = {
        .buffer_height = get_buffer_height(kernel_display_device, vres, prefer_external_ram),
        .double_buffer = false,
        .sw_rotate = !can_hw_rotate,
        .swap_bytes = swap_bytes,
        .force_full_frame = display_requires_full_frame,
        .prefer_external_ram = prefer_external_ram
    };
    lv_disp_t* added_display = NULL;
    if (lvgl_display_add(kernel_display_device, &lvgl_display_config, &added_display) == ERROR_NONE) {
        LOG_I(TAG, "Bound %s to LVGL", kernel_display_device->name);
        // Under the same lock as the creation of the display, so its first frame isn't drawn yet.
        // Without invalidation, a change to a widget doesn't resume the refresh timer either.
        if (rendering_paused) {
            lv_display_enable_invalidation(added_display, false);
            lv_timer_t* timer = lv_display_get_refr_timer(added_display);
            if (timer != NULL) {
                lv_timer_pause(timer);
            }
        }
        // Slow-refresh panels accumulate ghosting from normal partial redraws over time, and
        // worse from content an app drew directly via draw_bitmap() outside LVGL's own screen
        // model, which LVGL has no way to know needs repainting. This function runs both at
        // boot and whenever an app that stopped LVGL closes, so clearing here covers both
        // cases without extra plumbing at app-close time specifically.
        if (display_has_capability(kernel_display_device, DISPLAY_CAPABILITY_SLOW_REFRESH)) {
            // The first attach follows the boot logo, which the first LVGL render overdraws completely
            static bool first_attach = true;
            if (!first_attach) {
                display_clear(kernel_display_device);
            }
            first_attach = false;
            lv_display_add_event_cb(added_display, slow_refresh_rotation_cb, LV_EVENT_RESOLUTION_CHANGED, kernel_display_device);
            // Fewer redraws while scrolling, so content moves in bigger steps
            lv_timer_t* refresh_timer = lv_display_get_refr_timer(added_display);
            if (refresh_timer != NULL) {
                lv_timer_set_period(refresh_timer, SLOW_REFRESH_PERIOD_MS);
            }
            IdleRepaintContext* ctx = find_idle_repaint_context(nullptr);
            if (ctx != nullptr) {
                ctx->lvgl_display = added_display;
                ctx->kernel_display_device = kernel_display_device;
                // The panel was just cleared or fully drawn, so the first idle stretch needs no repaint
                uint32_t inactive_ms;
                while (!read_activity(added_display, &inactive_ms, &ctx->handled_activity_at)) {}
                ctx->repaint_done_since_activity = true;
                ctx->refresh_done_since_activity = true;
                ctx->timer = lv_timer_create(idle_repaint_timer_cb, 1000, ctx);
            }
        }
    } else {
        LOG_E(TAG, "Failed to bind %s to LVGL", kernel_display_device->name);
    }
}

static void lvgl_unbind_display(lv_display_t* display) {
    if (IdleRepaintContext* ctx = find_idle_repaint_context(display); ctx != nullptr) {
        lv_timer_delete(ctx->timer);
        *ctx = {};
    }
    lvgl_display_remove(display);
}

/** Requires the LVGL lock. @param[in] stop_failed a device to bind although it's stopping, nullable */
static void lvgl_bind_all(struct Device* stop_failed) {
    struct LvglDeviceList display_devices = { .devices = {}, .count = 0, .limit = LVGL_DEVICES_MAX_PER_TYPE, .stop_failed = stop_failed };
    device_for_each_of_type(&DISPLAY_TYPE, &display_devices, lvgl_device_list_collect);
    for (size_t i = 0; i < display_devices.count; i++) {
        lvgl_bind_display(display_devices.devices[i]);
    }
    // The input devices belong to the first display
    lv_display_t* lvgl_display = lv_display_get_default();

    struct LvglDeviceList pointer_devices = { .devices = {}, .count = 0, .limit = LVGL_DEVICES_MAX_COMBINED_INPUT, .stop_failed = nullptr };
    device_for_each_of_type(&TOUCH_TYPE, &pointer_devices, lvgl_device_list_collect);
    for (size_t i = 0; i < pointer_devices.count; i++) {
        struct Device* kernel_pointer_device = pointer_devices.devices[i];
        if (device_get_driver(kernel_pointer_device)->api == NULL) {
            continue;
        }

        // Each physical touch device gets up to LVGL_POINTER_MAX_SLOTS independent indevs (a
        // "pool", see lvgl_pointer_add()) so LVGL can track that many simultaneous touch points -
        // touch controllers report multiple points but expose no per-point hardware max, so this
        // is a fixed ceiling rather than a per-device query.
        lv_indev_t* lvgl_pointer_slots[LVGL_POINTER_MAX_SLOTS];
        if (lvgl_pointer_add(kernel_pointer_device, lvgl_display, LVGL_POINTER_MAX_SLOTS, lvgl_pointer_slots) == ERROR_NONE) {
            LOG_I(TAG, "Bound %s to LVGL (%d touch slots)", kernel_pointer_device->name, (int)LVGL_POINTER_MAX_SLOTS);
            if (lvgl_display != NULL) {
                lvgl_pointer_apply_display_timing(lvgl_display, lvgl_pointer_slots);
            }
        } else {
            LOG_E(TAG, "Failed to bind %s to LVGL", kernel_pointer_device->name);
        }
    }

    struct LvglDeviceList keyboard_devices = { .devices = {}, .count = 0, .limit = LVGL_DEVICES_MAX_PER_TYPE, .stop_failed = nullptr };
    device_for_each_of_type(&KEYBOARD_TYPE, &keyboard_devices, lvgl_device_list_collect);
    for (size_t i = 0; i < keyboard_devices.count; i++) {
        struct Device* kernel_keyboard_device = keyboard_devices.devices[i];
        lv_indev_t* lvgl_keyboard_device;
        if (lvgl_keyboard_add(kernel_keyboard_device, lvgl_display, &lvgl_keyboard_device) == ERROR_NONE) {
            LOG_I(TAG, "Bound %s to LVGL", kernel_keyboard_device->name);
        } else {
            LOG_E(TAG, "Failed to bind %s to LVGL", kernel_keyboard_device->name);
        }
    }

    struct LvglDeviceList touchbar_devices = { .devices = {}, .count = 0, .limit = LVGL_DEVICES_MAX_PER_TYPE, .stop_failed = nullptr };
    // So touchbars are special, they *are* (treated as) keyboards but they need to be treated differently.
    device_for_each_of_type(&TOUCHBAR_TYPE, &touchbar_devices, lvgl_device_list_collect);
    for (size_t i = 0; i < touchbar_devices.count; i++) {
        struct Device* kernel_touchbar_device = touchbar_devices.devices[i];
        lv_indev_t* lvgl_touchbar_device;
        if (lvgl_touchbar_add(kernel_touchbar_device, lvgl_display, &lvgl_touchbar_device) == ERROR_NONE) {
            LOG_I(TAG, "Bound %s to LVGL", kernel_touchbar_device->name);
        } else {
            LOG_E(TAG, "Failed to bind %s to LVGL", kernel_touchbar_device->name);
        }
    }

    struct LvglDeviceList mouse_devices = { .devices = {}, .count = 0, .limit = LVGL_DEVICES_MAX_PER_TYPE, .stop_failed = nullptr };
    device_for_each_of_type(&MOUSE_TYPE, &mouse_devices, lvgl_device_list_collect);
    for (size_t i = 0; i < mouse_devices.count; i++) {
        struct Device* kernel_mouse_device = mouse_devices.devices[i];
        lv_indev_t* lvgl_mouse_device;
        if (lvgl_mouse_add(kernel_mouse_device, lvgl_display, &lvgl_mouse_device) == ERROR_NONE) {
            LOG_I(TAG, "Bound %s to LVGL", kernel_mouse_device->name);
        } else {
            LOG_E(TAG, "Failed to bind %s to LVGL", kernel_mouse_device->name);
        }
    }

    lvgl_device_list_release(&display_devices);
    lvgl_device_list_release(&pointer_devices);
    lvgl_device_list_release(&keyboard_devices);
    lvgl_device_list_release(&touchbar_devices);
    lvgl_device_list_release(&mouse_devices);
}

/** Requires the LVGL lock */
static void lvgl_unbind_all() {
    lv_indev_t* indev = lv_indev_get_next(NULL);
    while (indev != NULL) {
        lv_indev_type_t type = lv_indev_get_type(indev);
        if (type == LV_INDEV_TYPE_POINTER || type == LV_INDEV_TYPE_ENCODER) {
            bool handled = false;
            void* driver_data = lv_indev_get_driver_data(indev);
            if (driver_data != nullptr) {
                LvglDeviceContext* context = static_cast<LvglDeviceContext*>(driver_data);
                if (context->device != nullptr) {
                    const DeviceType* device_type = device_get_type(context->device);
                    if (device_type == &TOUCH_TYPE) {
                        lvgl_pointer_remove(indev);
                        handled = true;
                    } else if (device_type == &MOUSE_TYPE) {
                        lvgl_mouse_remove(indev);
                        handled = true;
                    } else {
                        LOG_E(TAG, "Unknown pointer device with possible memory leak of driver data");
                    }
                } else {
                    LOG_W(TAG, "Unknown pointer device (no data attached)");
                }
            }
            if (!handled) {
                lv_indev_delete(indev);
            }
        } else if (type == LV_INDEV_TYPE_KEYPAD) {
            auto* wrapper = static_cast<LvglDeviceContext*>(lv_indev_get_driver_data(indev));
            if (wrapper != nullptr && wrapper->device != nullptr && device_get_type(wrapper->device) == &TOUCHBAR_TYPE) {
                lvgl_touchbar_remove(indev);
            } else {
                lvgl_keyboard_remove(indev);
            }
        } else {
            lv_indev_delete(indev);
        }
        // Always get the first item, because getting the next one doesn't work as the current pointer just became corrupt
        indev = lv_indev_get_next(NULL);
    }

    lv_disp_t* display = lv_disp_get_next(NULL);
    while (display != NULL) {
        lvgl_unbind_display(display);
        display = lv_disp_get_next(NULL);
    }

    lvgl_theme_deinit();
}

static Mutex& lifecycle_mutex() {
    static Mutex* instance = [] {
        static Mutex mutex {};
        mutex_construct(&mutex);
        return &mutex;
    }();
    return *instance;
}

void lvgl_lifecycle_lock(void) {
    mutex_lock(&lifecycle_mutex());
}

void lvgl_lifecycle_unlock(void) {
    mutex_unlock(&lifecycle_mutex());
}

/** Guarded by the LVGL lock: the task that runs on_start or on_stop, which already runs as part of a lifecycle operation */
static TaskHandle_t callback_task = nullptr;
/** Guarded by the LVGL lock: on_start changed the default display, so the UI is built again after it */
static bool restart_after_callback = false;

static void run_callback(void (*callback)(void)) {
    if (callback == nullptr) {
        return;
    }
    lvgl_lock();
    callback_task = xTaskGetCurrentTaskHandle();
    lvgl_unlock();
    callback();
    lvgl_lock();
    callback_task = nullptr;
    lvgl_unlock();
}

void lvgl_call_on_stop(void) {
    run_callback(lvgl_module_config.on_stop);
    // The devices are bound again or detached after this
    lvgl_lock();
    restart_after_callback = false;
    lvgl_unlock();
}

void lvgl_call_on_start(void) {
    run_callback(lvgl_module_config.on_start);
    while (true) {
        lvgl_lock();
        const bool restart = restart_after_callback;
        lvgl_unlock();
        if (!restart) {
            return;
        }
        lvgl_call_on_stop();
        lvgl_lock();
        lvgl_unbind_all();
        lvgl_bind_all(nullptr);
        lvgl_unlock();
        run_callback(lvgl_module_config.on_start);
    }
}

/** Starting and stopping the UI needs a larger stack than callers can have, such as apps and the kernel worker */
static void run_on_ui_task(thread_main_fn_t function, void* context) {
    Thread* thread = thread_alloc_full("lvgl_ui", UI_TASK_STACK_SIZE, function, context, -1);
    check(thread != nullptr);
    check(thread_start(thread) == ERROR_NONE);
    check(thread_join(thread, portMAX_DELAY, 1) == ERROR_NONE);
    thread_free(thread);
}

void lvgl_start_ui(void) {
    run_on_ui_task([](void*) -> int32_t { lvgl_call_on_start(); return 0; }, nullptr);
}

void lvgl_stop_ui(void) {
    run_on_ui_task([](void*) -> int32_t { lvgl_call_on_stop(); return 0; }, nullptr);
}

/** @return false when the device stopped since it sent the event. A device that failed to stop is only ready after the event. */
static bool can_bind(const struct Device* device, enum DeviceEvent event) {
    return event == DEVICE_EVENT_STOP_FAILED || device_is_ready(device);
}

/**
 * Handles a display that on_start or on_stop starts or stops. Waiting for the lifecycle lock would wait for the callback itself.
 * @return false when another task sent the event
 */
static bool handle_display_event_of_callback(struct Device* device, enum DeviceEvent event) {
    lvgl_lock();
    if (callback_task != xTaskGetCurrentTaskHandle()) {
        lvgl_unlock();
        return false;
    }
    if (devices_attached) {
        lv_display_t* display = lvgl_find_display_by_device(device);
        if (event == DEVICE_EVENT_STOPPING) {
            if (display != nullptr) {
                restart_after_callback |= display == lv_display_get_default();
                lvgl_unbind_display(display);
            }
        } else if (can_bind(device, event)) {
            if (lv_display_get_default() == nullptr) {
                restart_after_callback = true;
            } else {
                lvgl_bind_display(device);
            }
        }
    }
    lvgl_unlock();
    return true;
}

/** @return false when the devices were detached, which waits for the callback that calls this */
static bool lock_lifecycle_while_attached() {
    while (!mutex_try_lock(&lifecycle_mutex(), pdMS_TO_TICKS(10))) {
        lvgl_lock();
        const bool attached = devices_attached;
        lvgl_unlock();
        if (!attached) {
            return false;
        }
    }
    return true;
}

/**
 * Stops the UI, binds the devices again and starts the UI, as every object on the default display is deleted along with it.
 * @param[in] context a device to bind although it's stopping, nullable
 */
static int32_t restart_ui(void* context) {
    lvgl_listeners_notify_stopping();
    lvgl_call_on_stop();

    lvgl_lock();
    lvgl_unbind_all();
    lvgl_bind_all(static_cast<struct Device*>(context));
    lvgl_unlock();

    lvgl_call_on_start();
    lvgl_listeners_notify_started();
    return 0;
}

static void lvgl_on_display_event(struct Device* device, enum DeviceEvent event) {
    if (handle_display_event_of_callback(device, event) || !lock_lifecycle_while_attached()) {
        return;
    }
    lvgl_lock();
    bool restart = false;
    if (devices_attached) {
        lv_display_t* display = lvgl_find_display_by_device(device);
        if (event == DEVICE_EVENT_STOPPING) {
            restart = display != nullptr && display == lv_display_get_default();
            if (display != nullptr && !restart) {
                lvgl_unbind_display(display);
            }
        } else if (can_bind(device, event)) {
            restart = lv_display_get_default() == nullptr;
            if (!restart) {
                lvgl_bind_display(device);
            }
        }
    }
    lvgl_unlock();

    if (restart) {
        LOG_I(TAG, "Restarting the UI, as %s %s", device->name, event == DEVICE_EVENT_STOPPING ? "stops" : "started");
        run_on_ui_task(restart_ui, event == DEVICE_EVENT_STOP_FAILED ? device : nullptr);
    }
    lvgl_lifecycle_unlock();
}

// Binds devices that start while LVGL runs (e.g. a Bluetooth or USB keyboard or mouse).
// Detaches on STOPPING because the device's resources are gone once STOPPED fires.
static void lvgl_on_device_event(const void*, const void* data, size_t, void*) {
    const auto& [device, event] = *static_cast<const DeviceEventInfo*>(data);
    if (event != DEVICE_EVENT_STARTED && event != DEVICE_EVENT_STOPPING && event != DEVICE_EVENT_STOP_FAILED) {
        return;
    }
    const struct DeviceType* type = device_get_type(device);
    if (type == &DISPLAY_TYPE) {
        lvgl_on_display_event(device, event);
        return;
    }
    if (type != &KEYBOARD_TYPE && type != &TOUCHBAR_TYPE && type != &MOUSE_TYPE && type != &TOUCH_TYPE) {
        return;
    }

    lvgl_lock();
    if (devices_attached) {
        if (event == DEVICE_EVENT_STOPPING) {
            lvgl_unbind_input_device(device);
        } else if (can_bind(device, event)) {
            lvgl_bind_input_device(device, lv_display_get_default());
        }
    }
    lvgl_unlock();
}

void lvgl_devices_attach() {
    lvgl_lock();

    // Subscribed before the devices are collected, so a device that stops meanwhile is unbound once the lock is released
    devices_attached = true;
    if (event_subscribe_callback(device_event_channel(), nullptr, lvgl_on_device_event, nullptr, &device_subscription) != ERROR_NONE) {
        LOG_E(TAG, "Failed to subscribe to device events");
    }

    lvgl_bind_all(nullptr);

    lvgl_unlock();
}

void lvgl_devices_detach() {
    lvgl_lock();
    devices_attached = false;
    lvgl_unbind_all();
    lvgl_unlock();

    // Without the lock, as this waits for a callback that can be waiting for it
    if (device_subscription != nullptr) {
        event_unsubscribe(device_subscription);
        device_subscription = nullptr;
    }
}

} // extern C
