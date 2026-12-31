// SPDX-License-Identifier: Apache-2.0
#include <lvgl_window_manager/window_manager.h>

#include "system_bars_internal.h"
#include "window_manager_internal.h"

#include <app/instance.h>
#include <app/manager.h>
#include <app/resources.h>
#include <app/scheduler.h>
#include <app/start.h>

#include <lvgl/devices/indev.h>
#include <lvgl/devices/keyboard.h>
#include <lvgl/grid_navigation.h>
#include <lvgl/lvgl.h>
#include <lvgl_private.h>
#include <lvgl/widgets/window_private.h>

#include <tactility/check.h>
#include <tactility/code_range.h>
#include <tactility/concurrent/mutex.h>
#include <tactility/freertos/semphr.h>
#include <tactility/kernel_worker.h>

#include <algorithm>
#include <new>
#include <utility>
#include <vector>

constexpr auto* TAG = "window_manager";

/** How long the display keeps its old contents while an app builds its window */
constexpr uint32_t HOLD_DISPLAY_MS = 200;

/** Every new window is placed this much lower and further to the right than the previous one */
constexpr int32_t CASCADE_STEP_DP = 28;
constexpr int32_t CASCADE_COUNT = 5;
/** What stays in view of a window that is moved over the edge, so it can be moved back */
constexpr int32_t VISIBLE_SIZE_DP = 64;
/** How far outside of a window its edges can be pressed to resize it */
constexpr int32_t RESIZE_AREA_DP = 14;

namespace {

/**
 * Completion signal for a single window_manager_await_state_change() call.
 *
 * Heap-allocated with its own refcount, protected by WindowManagerState::mutex (not atomic).
 * It can't be owned solely by the WindowRecord: window_manager_create()/remove() claim
 * (read + clear) a window's signal under the lock, then give it after releasing that lock.
 * The refcount lets whichever side finishes last - the waiting task waking up, or the
 * claimer after giving the semaphore - safely delete it.
 */
struct WindowWaitSignal {
    SemaphoreHandle_t semaphore;
    /** Starts at 1, owned by window_manager_await_state_change() until it's done waiting.
     * Whoever claims this signal from a WindowRecord (see claim_waiter_locked()) takes an
     * extra reference for as long as it takes to give the semaphore. Reaching 0 deletes it. */
    int refcount = 1;
};

/** What exists while a window is live. Only used with the LVGL lock held. */
struct LiveWindow {
    /** The focus group of a stacked window. In single mode, the window uses the shared group. */
    lv_group_t* group = nullptr;
    SystemBarsPage page;
};

struct Geometry {
    int32_t x;
    int32_t y;
    /** 0 when the window wasn't placed yet */
    int32_t width;
    int32_t height;
};

struct WindowRecord {
    WindowId id = 0;
    uint32_t app_instance_id = 0;
    WindowCreateWidgetsFn create_widgets = nullptr;
    WindowDestroyWidgetsFn destroy_widgets = nullptr;
    void* user_data = nullptr;

    /** Set by window_manager_await_state_change() when a task is blocked waiting on this
     * window (see that function's @warning: at most one concurrent awaiter per window).
     * Per-window rather than a single manager-wide slot, because several windows can be live. */
    WindowWaitSignal* waiting_signal = nullptr;

    /** The app builds the widgets itself, see window_manager_open() */
    bool built_by_app = false;
    /** Only for windows that are built by the app */
    EventSubscription* events = nullptr;

    bool minimized = false;
    /** NULL while the window isn't live */
    lv_obj_t* widget = nullptr;
    /** What the app fills. The widget itself in single mode, and a child of it in stacked mode. */
    lv_obj_t* content = nullptr;
    /** Moves the window when the app has no header. NULL when there is none. */
    lv_obj_t* title_bar = nullptr;
    /** Exists as long as the widget */
    LiveWindow* live = nullptr;
    /** The contents of the widget were built or are being built */
    bool built = false;

    /** The app has a toolbar or another header to move its window with */
    bool has_header = false;
    /** Fills the whole area in stacked mode. Windows with a header follow open_maximized when they're first shown. */
    bool maximized = true;
    /** A system app that isn't in the launcher, such as the launcher itself. Without a header it stays below the other windows, and fills the area. */
    bool background = false;
    /** Where the user wants a window that isn't maximized. It is shown there as far as the area allows. */
    Geometry geometry {};
};

struct WindowManagerState {
    /** Mutex for read/write operations. Shortly held. */
    Mutex mutex {};

    /** Serializes the full start()/stop()/create()/remove() transitions against each other,
     * including LVGL work done after `mutex` is released, such as a create_widgets() or
     * screen_init() callback. Without it, window_manager_stop() could free
     * real_root_widget/content_root_widget or the widget of a window out from under a concurrent
     * create() or remove() that captured one of those pointers under `mutex` but only uses it
     * afterward, via build_window()/delete_widget(). Windows are only added and removed while it is held.
     * Raising a window only changes their order, which needs the LVGL lock and `mutex` instead. */
    Mutex lifecycle_mutex {};

    bool started = false;
    WindowMode mode = WINDOW_MODE_SINGLE;
    bool open_maximized = false;
    WindowManagerScreenInitFn screen_init = nullptr;

    /** The raw, full-size container window_manager_start() creates; owns (and deletion
     * cascades to) whatever the screen-init callback added under it. */
    lv_obj_t* real_root_widget = nullptr;
    /** The stable parent each window's own widget is created under. Normally
     * real_root_widget itself, but the screen-init callback may return a nested content
     * widget to use instead. */
    lv_obj_t* content_root_widget = nullptr;

    WindowId next_id = 1;
    /** From bottom to top. The topmost window is the last one that isn't minimized. There is always one when there are windows.
     * Only the topmost window has a live widget in single mode, and all windows that aren't minimized have one in stacked mode. */
    std::vector<WindowRecord> windows;

    WindowManagerState() {
        mutex_construct(&mutex);
        mutex_construct(&lifecycle_mutex);
    }
};

WindowManagerState& state() {
    static WindowManagerState instance;
    return instance;
}

/** Call while holding WindowManagerState::mutex. @return NULL when the window doesn't exist */
WindowRecord* find_window_locked(WindowId id) {
    auto& windows = state().windows;
    const auto iterator = std::ranges::find(windows, id, &WindowRecord::id);
    return iterator != windows.end() ? &*iterator : nullptr;
}

/** Call while holding WindowManagerState::mutex. @return NULL when there are no windows */
WindowRecord* find_top_locked() {
    auto& windows = state().windows;
    const auto iterator = std::find_if(windows.rbegin(), windows.rend(), [](const WindowRecord& window) { return !window.minimized; });
    return iterator != windows.rend() ? &*iterator : nullptr;
}

/** Call while holding WindowManagerState::mutex. @return whether the window has widgets, or gets them when the current transition ends */
bool is_shown_locked(const WindowRecord& window) {
    return state().mode == WINDOW_MODE_STACKED ? !window.minimized : &window == find_top_locked();
}

/** Call while holding WindowManagerState::mutex. @return the live window that contains the widget, or NULL */
WindowRecord* find_window_of_locked(const lv_obj_t* obj) {
    auto& windows = state().windows;
    for (const lv_obj_t* current = obj; current != nullptr; current = lv_obj_get_parent(current)) {
        const auto iterator = std::ranges::find(windows, current, &WindowRecord::widget);
        if (iterator != windows.end()) {
            return &*iterator;
        }
    }
    return nullptr;
}

/** Guarded by the LVGL lock instead of WindowManagerState's mutexes, so the overlay can be shown
 * and hidden from LVGL event callbacks. */
struct OverlayState {
    lv_obj_t* widget = nullptr;
    /** The app that shows it, 0 for the system */
    AppInstanceId app_instance_id = 0;
    lv_group_t* group = nullptr;
    /** The group that was active before the overlay, which is active again after it */
    lv_group_t* previous_group = nullptr;
    WindowDestroyWidgetsFn destroy_widgets = nullptr;
    void* user_data = nullptr;
};

OverlayState overlay;

EventChannel event_channel = { .name = "window", .max_size = sizeof(WindowEvent), .internal = nullptr };

const void* get_event_source(WindowId id) {
    return reinterpret_cast<const void*>(static_cast<uintptr_t>(id));
}

/** Call without locks. Does nothing when the id is 0. */
void emit_event(WindowId id, WindowEventType type) {
    if (id != 0) {
        const WindowEvent event { type, id };
        event_emit(&event_channel, get_event_source(id), &event, sizeof(event));
    }
}

/** The window between window_manager_begin() and window_manager_end(). Guarded by the LVGL lock, which is held all that time. */
struct Access {
    WindowId window = 0;
    lv_group_t* previous_group = nullptr;
    SystemBarsPage* previous_page = nullptr;
    bool is_new = false;
};

Access current_access;

// Call while holding the LVGL lock
void end_access_locked() {
    lv_group_set_default(current_access.previous_group);
    system_bars_set_target_page(current_access.previous_page);
    current_access = {};
}

/**
 * What the functions of an app allocate and free belongs to that app, also when the task of another app calls them.
 * E.g. a window is built again on the task of the app that was on top of it.
 */
class AppResourceScope {
public:
    explicit AppResourceScope(AppInstanceId app_instance_id) : previous(app_resources_set_thread_app(app_instance_id)) {}
    ~AppResourceScope() { app_resources_set_thread_app(previous); }
    AppResourceScope(const AppResourceScope&) = delete;
    AppResourceScope& operator=(const AppResourceScope&) = delete;

private:
    AppInstanceId previous;
};

/** The display that keeps its old contents. Guarded by the LVGL lock. */
struct DisplayHold {
    lv_display_t* display = nullptr;
    lv_timer_t* timeout = nullptr;
};

DisplayHold display_hold;

// Call while holding the LVGL lock
void release_display_locked() {
    if (display_hold.display == nullptr) {
        return;
    }
    lv_timer_delete(display_hold.timeout);
    lv_display_enable_invalidation(display_hold.display, true);
    lv_timer_resume(lv_display_get_refr_timer(display_hold.display));
    lv_obj_invalidate(lv_display_get_screen_active(display_hold.display));
    display_hold = {};
}

// Call while holding the LVGL lock
void hold_display_locked(lv_obj_t* content) {
    if (display_hold.display != nullptr) {
        lv_timer_reset(display_hold.timeout);
        return;
    }
    lv_display_t* display = lv_obj_get_display(content);
    lv_timer_t* refresh = lv_display_get_refr_timer(display);
    if (refresh == nullptr) {
        return;
    }
    lv_timer_t* timeout = lv_timer_create([](lv_timer_t*) { release_display_locked(); }, HOLD_DISPLAY_MS, nullptr);
    if (timeout == nullptr) {
        return;
    }
    display_hold = { display, timeout };
    // The timer is paused for the areas that are invalid already. Invalidating an area would resume it.
    lv_timer_pause(refresh);
    lv_display_enable_invalidation(display, false);
}

void hold_display(lv_obj_t* content) {
    lvgl_lock();
    hold_display_locked(content);
    lvgl_unlock();
}

/** Guarded by the LVGL lock: hidden overlays that still have their widgets, with their apps */
std::vector<std::pair<lv_obj_t*, AppInstanceId>> hidden_overlays;

void delete_overlay_widget(void* widget) {
    const auto hidden = std::ranges::find_if(hidden_overlays, [widget](const auto& entry) { return entry.first == widget; });
    // The app can have LV_EVENT_DELETE callbacks on its widgets
    const AppResourceScope scope(hidden->second);
    lv_obj_delete(static_cast<lv_obj_t*>(widget));
}

// A pending deletion must not run for a widget that was deleted along with the root widget
void on_overlay_widget_deleted(lv_event_t* event) {
    lv_obj_t* widget = lv_event_get_current_target_obj(event);
    lv_async_call_cancel(delete_overlay_widget, widget);
    std::erase_if(hidden_overlays, [widget](const auto& hidden) { return hidden.first == widget; });
}

// Call while holding the LVGL lock
void hide_overlay_locked() {
    if (overlay.widget == nullptr) {
        return;
    }
    if (overlay.destroy_widgets != nullptr) {
        const AppResourceScope scope(overlay.app_instance_id);
        overlay.destroy_widgets(overlay.user_data);
    }
    // The keyboard goes back to a dialog that was shown before the overlay, and otherwise to the app
    lvgl_keyboard_set_active_group(overlay.previous_group != nullptr && overlay.previous_group == dialog_get_group_locked() ? overlay.previous_group : nullptr);
    lv_group_delete(overlay.group);
    // Deleted asynchronously, as this may run inside an event of one of the overlay's widgets
    lv_obj_set_hidden(overlay.widget, true);
    hidden_overlays.emplace_back(overlay.widget, overlay.app_instance_id);
    lv_async_call(delete_overlay_widget, overlay.widget);
    overlay = {};
}

void on_overlay_backdrop_clicked(lv_event_t* event) {
    if (lv_event_get_target_obj(event) == lv_event_get_current_target_obj(event)) {
        hide_overlay_locked();
    }
}

void on_overlay_key(lv_event_t* event) {
    if (lv_event_get_key(event) == LV_KEY_ESC) {
        hide_overlay_locked();
    }
}

// region Focus, order and place of the windows

/** The window that has the focus, or NULL. Guarded by the LVGL lock. */
LiveWindow* focused_window = nullptr;

lv_group_t* get_group(const LiveWindow* live) {
    return live != nullptr ? live->group : nullptr;
}

/**
 * LVGL calls event callbacks of apps while it changes widgets, so that is never done while holding WindowManagerState::mutex.
 * @return the widgets of the live windows, from bottom to top. Call while holding the LVGL lock.
 */
std::vector<lv_obj_t*> get_widgets() {
    auto& s = state();
    std::vector<lv_obj_t*> widgets;
    mutex_lock(&s.mutex);
    for (const auto& window : s.windows) {
        if (window.widget != nullptr) {
            widgets.push_back(window.widget);
        }
    }
    mutex_unlock(&s.mutex);
    return widgets;
}

/** Gives the focus to the topmost window, when that is a live one. Call while holding the LVGL lock. */
void focus_top_window_locked() {
    auto& s = state();
    mutex_lock(&s.mutex);
    const WindowRecord* top = find_top_locked();
    LiveWindow* live = top != nullptr ? top->live : nullptr;
    const lv_obj_t* top_widget = top != nullptr ? top->widget : nullptr;
    mutex_unlock(&s.mutex);
    for (lv_obj_t* widget : get_widgets()) {
        lv_obj_set_state(widget, LV_STATE_CHECKED, widget == top_widget);
    }
    if (live == focused_window) {
        return;
    }

    lv_group_t* const old_group = get_group(focused_window);
    lv_group_t* const new_group = get_group(live);
    focused_window = live;
    if (old_group != new_group) {
        lvgl_keyboard_set_app_group(new_group);
        system_bars_set_group(lvgl_keyboard_get_app_group());
        // Groups keep their focused widget, which must not look focused or show the on-screen keyboard while its window isn't.
        // This comes after moving the bars, as LVGL gives their focus to another widget of the old group.
        lv_obj_t* old_widget = old_group != nullptr ? lv_group_get_focused(old_group) : nullptr;
        if (old_widget != nullptr) {
            lv_obj_send_event(old_widget, LV_EVENT_DEFOCUSED, nullptr);
        }
        lv_obj_t* new_widget = new_group != nullptr ? lv_group_get_focused(new_group) : nullptr;
        // The on-screen keyboard would cover a window that is only raised, so it waits until the textarea is pressed
        if (new_widget != nullptr && !(lv_obj_check_type(new_widget, &lv_textarea_class) && lvgl_software_keyboard_is_enabled())) {
            lv_obj_send_event(new_widget, LV_EVENT_FOCUSED, nullptr);
        }
    }
    system_bars_show_page(live != nullptr ? &live->page : nullptr);
}

/** Places the widgets of the windows in the order of the records, below dialogs. Call while holding the LVGL lock. */
void order_widgets_locked() {
    int32_t index = 0;
    for (lv_obj_t* widget : get_widgets()) {
        if (lv_obj_get_index(widget) != index) {
            lv_obj_move_to_index(widget, index);
        }
        index++;
    }
}

/** Gives the widget of a window its size and position in stacked mode. Call while holding the LVGL lock. */
void place_widget_locked(lv_obj_t* widget) {
    auto& s = state();
    lv_obj_t* container = lv_obj_get_parent(widget);
    lv_obj_update_layout(container);
    const int32_t area_width = lv_obj_get_content_width(container);
    const int32_t area_height = lv_obj_get_content_height(container);

    mutex_lock(&s.mutex);
    WindowRecord* const record = find_window_of_locked(widget);
    if (record == nullptr) {
        // The window was closed or hidden, and its widget is about to be deleted
        mutex_unlock(&s.mutex);
        return;
    }
    WindowRecord& window = *record;
    const bool stacked = s.mode == WINDOW_MODE_STACKED;
    const bool floating = !window.maximized;
    if (stacked && floating && window.geometry.width == 0) {
        const bool landscape = area_width > area_height;
        const int32_t offset = LV_DPX(CASCADE_STEP_DP) * static_cast<int32_t>(window.id % CASCADE_COUNT);
        const int32_t width = area_width * (landscape ? 60 : 90) / 100;
        const int32_t height = area_height * (landscape ? 75 : 60) / 100;
        window.geometry = { std::min(offset, area_width - width), std::min(offset, area_height - height), width, height };
    }
    const Geometry geometry = window.geometry;
    mutex_unlock(&s.mutex);

    if (!stacked) {
        return;
    }
    // The container can be a layout, which must not place the windows next to each other
    lv_obj_set_ignore_layout(widget, true);
    lv_obj_set_ext_click_area(widget, floating ? LV_DPX(RESIZE_AREA_DP) : 0);
    if (!floating) {
        lv_obj_set_style_border_width(widget, 0, LV_STATE_DEFAULT);
        lv_obj_set_size(widget, LV_PCT(100), LV_PCT(100));
        lv_obj_set_pos(widget, 0, 0);
        return;
    }
    const int32_t width = std::min(geometry.width, area_width);
    const int32_t height = std::min(geometry.height, area_height);
    const int32_t visible = std::min<int32_t>(LV_DPX(VISIBLE_SIZE_DP), width);
    lv_obj_set_size(widget, width, height);
    lv_obj_set_pos(
        widget,
        std::clamp(geometry.x, visible - width, area_width - visible),
        // The toolbar is at the top of the window
        std::clamp<int32_t>(geometry.y, 0, std::max<int32_t>(area_height - visible, 0))
    );
    // Only the border that the theme gives to windows
    lv_obj_remove_local_style_prop(widget, LV_STYLE_BORDER_WIDTH, LV_PART_MAIN);
}

// The area changes with the rotation, the layout of the system bars and the on-screen keyboard
void on_content_size_changed(lv_event_t* /*event*/) {
    for (lv_obj_t* widget : get_widgets()) {
        place_widget_locked(widget);
    }
}

// endregion

struct BuildRequest {
    WindowId id;
    AppInstanceId app_instance_id;
    lv_obj_t* content;
    WindowCreateWidgetsFn create_widgets;
    void* user_data;
    bool stacked;
    bool has_title_bar;
    lv_obj_t* widget = nullptr;
};

lv_obj_t* create_container(lv_obj_t* parent) {
    lv_obj_t* container = lvgl_window_create(parent);
    lv_obj_set_size(container, LV_PCT(100), LV_PCT(100));
    lv_obj_set_style_pad_all(container, 0, LV_STATE_DEFAULT);
    lv_obj_set_style_border_width(container, 0, LV_STATE_DEFAULT);
    lv_obj_set_style_radius(container, 0, LV_STATE_DEFAULT);
    // Plain layout container, not meant to scroll on its own - every app already does this
    // for its own root object. Without it, a sub-pixel flex-layout overflow here can show the
    // theme's scrollbar styling as a thin line hugging this widget's edges.
    lv_obj_set_scrollable(container, false);
    return container;
}

// Runs with the LVGL lock held
void build_window_widget_locked(void* argument) {
    auto* request = static_cast<BuildRequest*>(argument);
    auto* live = tt::newObject<LiveWindow>();
    if (live == nullptr) {
        return;
    }
    if (request->stacked) {
        live->group = lv_group_create();
        if (live->group == nullptr) {
            tt::deleteObject(live);
            return;
        }
    }
    lv_obj_t* widget = create_container(request->content);
    lv_obj_t* content = widget;
    lv_obj_t* title_bar = nullptr;
    if (request->stacked) {
        lv_obj_set_flex_flow(widget, LV_FLEX_FLOW_COLUMN);
        lv_obj_set_style_pad_gap(widget, 0, LV_STATE_DEFAULT);
        if (request->has_title_bar) {
            title_bar = window_manager_title_bar_create(widget, request->app_instance_id, &live->page);
        }
        if (!request->has_title_bar) {
            // The content covers it, and can be transparent to show what is behind the window
            lv_obj_set_style_bg_opa(widget, LV_OPA_TRANSP, LV_STATE_DEFAULT);
        }
        content = create_container(widget);
        lv_obj_set_flex_grow(content, 1);
        window_manager_resize_add(widget);
    }

    auto& s = state();
    mutex_lock(&s.mutex);
    WindowRecord& window = *find_window_locked(request->id);
    window.widget = widget;
    window.content = content;
    window.title_bar = title_bar;
    window.live = live;
    window.built = request->create_widgets != nullptr;
    mutex_unlock(&s.mutex);
    place_widget_locked(widget);
    order_widgets_locked();
    focus_top_window_locked();

    if (request->create_widgets != nullptr) {
        // Windows belong to the app layer, also while the overlay is the active layer
        lv_group_t* default_group = lv_group_get_default();
        lv_group_set_default(live->group != nullptr ? live->group : lvgl_keyboard_get_app_group());
        SystemBarsPage* const previous_page = system_bars_set_target_page(&live->page);
        {
            const AppResourceScope scope(request->app_instance_id);
            request->create_widgets(content, request->user_data);
        }
        system_bars_set_target_page(previous_page);
        lv_group_set_default(default_group);
        system_bars_window_built();
        release_display_locked();
    }
    request->widget = widget;
}

/**
 * Creates the widget of a window and makes the window live. Call with only the lifecycle mutex held.
 * @return false when the build was canceled, because LVGL stopped before it ran, or when there was no memory
 */
bool build_window(WindowId id) {
    auto& s = state();
    mutex_lock(&s.mutex);
    const WindowRecord& window = *find_window_locked(id);
    const bool stacked = s.mode == WINDOW_MODE_STACKED;
    const bool has_title_bar = stacked && !window.has_header && !window.background;
    BuildRequest request { id, window.app_instance_id, s.content_root_widget, window.create_widgets, window.user_data, stacked, has_title_bar };
    mutex_unlock(&s.mutex);

    lvgl_run_on_task(build_window_widget_locked, &request);
    return request.widget != nullptr;
}

/** The widget of a window that is no longer live, with what is needed to delete it */
struct TakenWidget {
    WindowId id = 0;
    lv_obj_t* widget = nullptr;
    LiveWindow* live = nullptr;
    AppInstanceId app_instance_id = 0;
    WindowDestroyWidgetsFn destroy_widgets = nullptr;
    void* user_data = nullptr;
};

// Call while holding WindowManagerState::mutex, and pass the result to delete_widget() after releasing it
TakenWidget take_widget_locked(WindowRecord& window) {
    const TakenWidget taken { window.id, window.widget, window.live, window.app_instance_id, window.destroy_widgets, window.user_data };
    window.widget = nullptr;
    window.content = nullptr;
    window.title_bar = nullptr;
    window.live = nullptr;
    window.built = false;
    return taken;
}

// destroy_widgets, if set, is called inside the same LVGL-locked section as the deletion - see
// WindowDestroyWidgetsFn's warnings about what it may safely do from in here.
void delete_widget(const TakenWidget& taken) {
    if (taken.widget == nullptr) {
        return;
    }
    lvgl_lock();
    // What the app still sets in the system bars is gone with the window
    SystemBarsPage* const previous_page = system_bars_set_target_page(&taken.live->page);
    if (taken.destroy_widgets != nullptr) {
        const AppResourceScope scope(taken.app_instance_id);
        taken.destroy_widgets(taken.user_data);
    }
    // Takes the focus and the system bars from this window
    focus_top_window_locked();
    {
        // The app can have LV_EVENT_DELETE callbacks on its widgets
        const AppResourceScope scope(taken.app_instance_id);
        lv_obj_delete(taken.widget);
    }
    system_bars_set_target_page(previous_page);
    if (taken.live->group != nullptr) {
        lv_group_delete(taken.live->group);
    }
    tt::deleteObject(taken.live);
    lvgl_unlock();
}

// Call while holding WindowManagerState::mutex. Transfers ownership of `window`'s waiting
// signal, if any, to the caller, taking an extra reference on the caller's behalf. The
// caller must pass the result to give_and_release() exactly once, outside the lock.
WindowWaitSignal* claim_waiter_locked(WindowRecord& window) {
    WindowWaitSignal* signal = window.waiting_signal;
    window.waiting_signal = nullptr;
    if (signal != nullptr) {
        signal->refcount++;
    }
    return signal;
}

// Gives `signal`'s semaphore, waking window_manager_await_state_change() if it's still
// waiting, then releases the caller's reference from claim_waiter_locked(). Deletes the
// signal if that was the last reference. No-op if `signal` is NULL.
void give_and_release(WindowWaitSignal* signal) {
    if (signal == nullptr) {
        return;
    }

    xSemaphoreGive(signal->semaphore);

    auto& s = state();
    mutex_lock(&s.mutex);
    bool should_delete = (--signal->refcount == 0);
    mutex_unlock(&s.mutex);
    if (should_delete) {
        vSemaphoreDelete(signal->semaphore);
        delete signal;
    }
}

/** Call while holding WindowManagerState::mutex. Then give the waiters and delete the widgets after releasing it. */
void take_all_locked(std::vector<WindowWaitSignal*>& waiters, std::vector<TakenWidget>& widgets) {
    for (auto& window : state().windows) {
        if (WindowWaitSignal* signal = claim_waiter_locked(window); signal != nullptr) {
            waiters.push_back(signal);
        }
        if (window.widget != nullptr) {
            widgets.push_back(take_widget_locked(window));
        }
    }
}

/** What a transition did, to emit the events for after releasing the lifecycle mutex */
struct Transition {
    std::vector<WindowId> hidden;
    std::vector<WindowId> shown;
    /** Windows that couldn't be built. The next window_manager_start() builds them again. */
    std::vector<WindowId> failed;
};

void emit_events(const Transition& transition) {
    for (const WindowId id : transition.hidden) {
        emit_event(id, WINDOW_EVENT_HIDDEN);
    }
    for (const WindowId id : transition.shown) {
        emit_event(id, WINDOW_EVENT_SHOWN);
    }
}

/**
 * Deletes the widgets of windows that aren't shown anymore, and builds those of windows that are shown now.
 * Call after changing the records, with only the lifecycle mutex held.
 */
Transition update_windows() {
    auto& s = state();
    Transition transition;
    std::vector<WindowWaitSignal*> waiters;
    std::vector<TakenWidget> old_widgets;
    std::vector<WindowId> new_windows;
    lv_obj_t* hold_content = nullptr;

    mutex_lock(&s.mutex);
    if (!s.started) {
        mutex_unlock(&s.mutex);
        return transition;
    }
    for (auto& window : s.windows) {
        const bool shown = is_shown_locked(window);
        if (!shown && window.widget != nullptr) {
            waiters.push_back(claim_waiter_locked(window));
            old_widgets.push_back(take_widget_locked(window));
            transition.hidden.push_back(window.id);
        } else if (shown && window.widget == nullptr) {
            new_windows.push_back(window.id);
            if (window.built_by_app) {
                hold_content = s.content_root_widget;
            }
        }
    }
    mutex_unlock(&s.mutex);

    for (WindowWaitSignal* waiter : waiters) {
        give_and_release(waiter);
    }
    if (hold_content != nullptr) {
        hold_display(hold_content);
    }
    for (const auto& widget : old_widgets) {
        delete_widget(widget);
    }
    for (const WindowId id : new_windows) {
        if (build_window(id)) {
            transition.shown.push_back(id);
        } else {
            LOG_E(TAG, "Building the window failed");
            transition.failed.push_back(id);
        }
    }

    lvgl_lock();
    order_widgets_locked();
    focus_top_window_locked();
    lvgl_unlock();
    return transition;
}

/** The functions of apps that are called under the locks of the window manager must not end their task */
class ExitBlock {
public:
    ExitBlock() { app_scheduler_block_exit(); }
    ~ExitBlock() { app_scheduler_allow_exit(); }
    ExitBlock(const ExitBlock&) = delete;
    ExitBlock& operator=(const ExitBlock&) = delete;
};

// region Apps that end

// Only its address matters: it marks the LVGL timers of an app that ended, with the instance id as user data
void ended_app_timer(lv_timer_t*) {
}

bool is_code_of(const CodeRange& code, lv_timer_cb_t callback) {
    return code_range_contains(&code, reinterpret_cast<const void*>(callback));
}

void* get_timer_tag(AppInstanceId app_instance_id) {
    return reinterpret_cast<void*>(static_cast<uintptr_t>(app_instance_id));
}

/** Stops the LVGL timers, which are deleted after unloading, as static destructors of the app can still delete them. */
size_t stop_timers(const AppInstanceInfo& info) {
    size_t count = 0;
    lvgl_lock();
    for (lv_timer_t* timer = lv_timer_get_next(nullptr); timer != nullptr; timer = lv_timer_get_next(timer)) {
        if (is_code_of(info.code, timer->timer_cb)) {
            lv_timer_pause(timer);
            lv_timer_set_cb(timer, ended_app_timer);
            lv_timer_set_user_data(timer, get_timer_tag(info.id));
            count++;
        }
    }
    lvgl_unlock();
    return count;
}

void delete_stopped_timers(AppInstanceId app_instance_id) {
    lvgl_lock();
    lv_timer_t* timer = lv_timer_get_next(nullptr);
    while (timer != nullptr) {
        lv_timer_t* next = lv_timer_get_next(timer);
        if (timer->timer_cb == ended_app_timer && lv_timer_get_user_data(timer) == get_timer_tag(app_instance_id)) {
            lv_timer_delete(timer);
        }
        timer = next;
    }
    lvgl_unlock();
}

/** The functions and user data of the app aren't used, as the user data can be on the part of the stack that the app returned from. */
void hide_overlay_of(AppInstanceId app_instance_id) {
    lvgl_lock();
    if (overlay.widget != nullptr && overlay.app_instance_id == app_instance_id) {
        overlay.destroy_widgets = nullptr;
        hide_overlay_locked();
    }
    lvgl_unlock();
}

/** @return the lowest window of the app, or 0. Takes the functions out of all its windows, like hide_overlay_of(). */
WindowId prepare_window_removal(AppInstanceId app_instance_id) {
    auto& s = state();
    WindowId lowest = 0;
    mutex_lock(&s.mutex);
    for (auto& window : s.windows) {
        if (window.app_instance_id != app_instance_id) {
            continue;
        }
        window.create_widgets = nullptr;
        window.destroy_widgets = nullptr;
        if (lowest == 0) {
            lowest = window.id;
        }
    }
    mutex_unlock(&s.mutex);
    return lowest;
}

/** The event group of the subscriptions can be on the part of the stack that the app returned from */
void unsubscribe_windows_of(AppInstanceId app_instance_id) {
    auto& s = state();
    while (true) {
        EventSubscription* events = nullptr;
        mutex_lock(&s.mutex);
        for (auto& window : s.windows) {
            if (window.app_instance_id == app_instance_id && window.events != nullptr) {
                events = window.events;
                window.events = nullptr;
                break;
            }
        }
        mutex_unlock(&s.mutex);
        if (events == nullptr) {
            return;
        }
        event_subscription_detach_group(events);
        event_unsubscribe(events);
    }
}

// The windows are also kept while LVGL is stopped, and built again when it starts
void on_app_instance(const AppInstanceInfo* info, AppInstancePhase phase) {
    switch (phase) {
        case APP_INSTANCE_PHASE_STARTING:
            break;
        case APP_INSTANCE_PHASE_ENDING:
            lvgl_lock();
            // Nobody else can be between begin and end while this task holds the lock
            if (current_access.window != 0) {
                end_access_locked();
            }
            lvgl_unlock();
            unsubscribe_windows_of(info->id);
            // The app's own tasks could be waiting for it
            if (lvgl_unlock_all()) {
                LOG_W(TAG, "%s ended while it held the LVGL lock", info->app_id);
            }
            break;
        case APP_INSTANCE_PHASE_ENDED: {
            hide_overlay_of(info->id);
            size_t windows = 0;
            // From the bottom up, so none of them resurfaces when the one above it is removed
            while (const WindowId window = prepare_window_removal(info->id)) {
                window_manager_close(window);
                windows++;
            }
            const size_t timers = info->code.end != 0 && lvgl_is_running() ? stop_timers(*info) : 0;
            if (windows != 0 || timers != 0) {
                LOG_W(TAG, "Removed %u windows and %u LVGL timers that %s left behind", static_cast<unsigned>(windows), static_cast<unsigned>(timers), info->app_id);
            }
            break;
        }
        case APP_INSTANCE_PHASE_UNLOADED:
            if (lvgl_is_running()) {
                delete_stopped_timers(info->id);
            }
            break;
    }
}

// endregion

bool is_background_app(AppInstanceId app_instance_id) {
    AppId app_id;
    AppManifest manifest;
    return app_manager_get_app_id(app_instance_id, app_id, sizeof(app_id)) == ERROR_NONE &&
        app_manager_find_manifest(app_id, &manifest) == ERROR_NONE &&
        manifest.category == APP_CATEGORY_SYSTEM && (manifest.flags & APP_MANIFEST_FLAG_HIDDEN) != 0;
}

/** Puts a window on top. @param[in] record without an id and events @param[in] event_group gets the events of the window, or NULL */
error_t create_window(WindowRecord record, TaskEventGroup* event_group, WindowId* out_window, EventSubscription** out_events) {
    auto& s = state();
    const ExitBlock exit_block;
    record.background = is_background_app(record.app_instance_id);

    // See lifecycle_mutex's comment: blocks a concurrent window_manager_stop() (or another
    // create()/remove()) from touching real_root_widget/content_root_widget or the widget of
    // a window while this call still holds pointers to them.
    mutex_lock(&s.lifecycle_mutex);
    dialog_allow_for_app(record.app_instance_id);

    mutex_lock(&s.mutex);
    if (!s.started) {
        mutex_unlock(&s.mutex);
        mutex_unlock(&s.lifecycle_mutex);
        return ERROR_INVALID_STATE;
    }
    record.id = s.next_id++;
    mutex_unlock(&s.mutex);

    const WindowId new_id = record.id;
    if (event_group != nullptr) {
        // Subscribed before the window is shown, so the first event isn't missed
        const error_t error = event_subscribe_queue(&event_channel, get_event_source(new_id), event_group, 1, &record.events);
        if (error != ERROR_NONE) {
            mutex_unlock(&s.lifecycle_mutex);
            return error;
        }
    }
    EventSubscription* const events = record.events;

    mutex_lock(&s.mutex);
    s.windows.push_back(record);
    mutex_unlock(&s.mutex);

    const Transition transition = update_windows();
    // Older windows that failed again are kept, to build them later
    if (std::ranges::find(transition.failed, new_id) != transition.failed.end()) {
        // The window never became active
        mutex_lock(&s.mutex);
        std::erase_if(s.windows, [new_id](const WindowRecord& window) { return window.id == new_id; });
        mutex_unlock(&s.mutex);
        // The window without widgets took the focus from the one below it
        lvgl_lock();
        focus_top_window_locked();
        lvgl_unlock();
        mutex_unlock(&s.lifecycle_mutex);
        if (events != nullptr) {
            event_unsubscribe(events);
        }
        emit_events(transition);
        return ERROR_RESOURCE;
    }

    mutex_unlock(&s.lifecycle_mutex);

    *out_window = new_id;
    if (out_events != nullptr) {
        *out_events = events;
    }
    emit_events(transition);
    return ERROR_NONE;
}

WindowId create_window_with_callbacks(AppInstanceId app_instance_id, WindowCreateWidgetsFn create_widgets, WindowDestroyWidgetsFn destroy_widgets, void* user_data) {
    if (app_instance_id == 0) {
        return 0;
    }

    if (destroy_widgets != nullptr) {
        check(create_widgets != nullptr);
    }

    WindowId id = 0;
    create_window(WindowRecord { .app_instance_id = app_instance_id, .create_widgets = create_widgets, .destroy_widgets = destroy_widgets, .user_data = user_data }, nullptr, &id, nullptr);
    return id;
}

} // namespace

WindowId window_manager_find_window_locked(const lv_obj_t* obj) {
    auto& s = state();
    mutex_lock(&s.mutex);
    const WindowRecord* window = find_window_of_locked(obj);
    const WindowId id = window != nullptr ? window->id : 0;
    mutex_unlock(&s.mutex);
    return id;
}

SystemBarsPage* window_manager_find_page_locked(const lv_obj_t* obj) {
    auto& s = state();
    mutex_lock(&s.mutex);
    const WindowRecord* window = find_window_of_locked(obj);
    SystemBarsPage* page = window != nullptr ? &window->live->page : nullptr;
    mutex_unlock(&s.mutex);
    return page;
}

void window_manager_raise_locked(lv_obj_t* obj) {
    auto& s = state();
    mutex_lock(&s.mutex);
    WindowRecord* window = s.mode == WINDOW_MODE_STACKED ? find_window_of_locked(obj) : nullptr;
    const bool raise = window != nullptr && window != find_top_locked() && (window->has_header || !window->background);
    if (raise) {
        const auto iterator = s.windows.begin() + (window - s.windows.data());
        std::rotate(iterator, iterator + 1, s.windows.end());
    }
    mutex_unlock(&s.mutex);
    if (!raise) {
        return;
    }
    order_widgets_locked();
    focus_top_window_locked();
    // LVGL sends no event when the widget has the focus of its group already
    if (lv_obj_check_type(obj, &lv_textarea_class) && lv_group_get_focused(lv_obj_get_group(obj)) == obj && !lv_obj_has_state(obj, LV_STATE_FOCUSED)) {
        lv_obj_send_event(obj, LV_EVENT_FOCUSED, nullptr);
    }
}

void window_manager_use_header_locked(const lv_obj_t* obj) {
    auto& s = state();
    mutex_lock(&s.mutex);
    WindowRecord* window = find_window_of_locked(obj);
    lv_obj_t* widget = nullptr;
    lv_obj_t* title_bar = nullptr;
    if (window != nullptr && !window->has_header) {
        window->has_header = true;
        window->maximized = s.open_maximized;
        widget = window->widget;
        title_bar = std::exchange(window->title_bar, nullptr);
    }
    mutex_unlock(&s.mutex);
    if (title_bar != nullptr) {
        lv_obj_delete(title_bar);
    }
    if (widget != nullptr) {
        place_widget_locked(widget);
    }
}

bool window_manager_is_maximized_locked(const lv_obj_t* obj) {
    auto& s = state();
    mutex_lock(&s.mutex);
    const WindowRecord* window = find_window_of_locked(obj);
    const bool maximized = window == nullptr || window->maximized;
    mutex_unlock(&s.mutex);
    return maximized;
}

void window_manager_toggle_maximized_locked(const lv_obj_t* obj) {
    auto& s = state();
    mutex_lock(&s.mutex);
    WindowRecord* window = find_window_of_locked(obj);
    lv_obj_t* widget = nullptr;
    if (window != nullptr) {
        window->maximized = !window->maximized;
        widget = window->widget;
    }
    mutex_unlock(&s.mutex);
    if (widget != nullptr) {
        place_widget_locked(widget);
    }
}

lv_obj_t* window_manager_find_movable_locked(const lv_obj_t* obj) {
    auto& s = state();
    mutex_lock(&s.mutex);
    const WindowRecord* window = find_window_of_locked(obj);
    lv_obj_t* widget = s.mode == WINDOW_MODE_STACKED && window != nullptr && !window->maximized ? window->widget : nullptr;
    mutex_unlock(&s.mutex);
    return widget;
}

static void set_position(const lv_obj_t* widget, int32_t x, int32_t y) {
    auto& s = state();
    mutex_lock(&s.mutex);
    if (WindowRecord* window = find_window_of_locked(widget); window != nullptr) {
        window->geometry.x = x;
        window->geometry.y = y;
    }
    mutex_unlock(&s.mutex);
}

/** Redraws what changes when a window moves between two areas of the same size */
static void invalidate_move(const lv_obj_t* container, const lv_area_t& before, const lv_area_t& after) {
    if (before.x1 == after.x1 && before.y1 == after.y1) {
        return;
    }
    lv_obj_invalidate_area(container, &after);
    if (!lv_area_is_on(&before, &after)) {
        lv_obj_invalidate_area(container, &before);
        return;
    }
    // The rows that the window left, over its whole width
    lv_area_t rows = before;
    if (after.y1 > before.y1) {
        rows.y2 = after.y1 - 1;
    } else {
        rows.y1 = after.y2 + 1;
    }
    if (rows.y1 <= rows.y2) {
        lv_obj_invalidate_area(container, &rows);
    }
    // The columns that it left, in the other rows
    lv_area_t columns = before;
    columns.y1 = std::max(before.y1, after.y1);
    columns.y2 = std::min(before.y2, after.y2);
    if (after.x1 > before.x1) {
        columns.x2 = after.x1 - 1;
    } else {
        columns.x1 = after.x2 + 1;
    }
    if (columns.x1 <= columns.x2) {
        lv_obj_invalidate_area(container, &columns);
    }
}

void window_manager_move_locked(lv_obj_t* widget, int32_t x, int32_t y) {
    set_position(widget, x, y);
    // LVGL would redraw the old and the new area as one, with everything below the window. The window covers what is below
    // its new area, so that is redrawn apart from the strips that the window leaves.
    lv_obj_update_layout(widget);
    lv_area_t before;
    lv_obj_get_coords(widget, &before);
    lv_display_t* display = lv_obj_get_display(widget);
    lv_display_enable_invalidation(display, false);
    place_widget_locked(widget);
    lv_obj_update_layout(widget);
    lv_display_enable_invalidation(display, true);
    lv_area_t after;
    lv_obj_get_coords(widget, &after);
    invalidate_move(lv_obj_get_parent(widget), before, after);
    // Where it could be placed, so a larger area doesn't move it later
    set_position(widget, lv_obj_get_style_x(widget, LV_PART_MAIN), lv_obj_get_style_y(widget, LV_PART_MAIN));
}

void window_manager_resize_locked(lv_obj_t* widget, const lv_area_t* area) {
    auto& s = state();
    mutex_lock(&s.mutex);
    if (WindowRecord* window = find_window_of_locked(widget); window != nullptr) {
        window->geometry = { area->x1, area->y1, lv_area_get_width(area), lv_area_get_height(area) };
    }
    mutex_unlock(&s.mutex);
    place_widget_locked(widget);
}

lv_obj_t* window_manager_get_app_widget_locked(AppInstanceId app_instance_id) {
    auto& s = state();
    mutex_lock(&s.mutex);
    const auto window = std::find_if(s.windows.rbegin(), s.windows.rend(), [app_instance_id](const WindowRecord& record) {
        return record.app_instance_id == app_instance_id && record.widget != nullptr;
    });
    lv_obj_t* widget = window != s.windows.rend() ? window->widget : nullptr;
    mutex_unlock(&s.mutex);
    return widget;
}

lv_obj_t* window_manager_get_content_widget_locked() {
    auto& s = state();
    mutex_lock(&s.mutex);
    lv_obj_t* widget = s.started ? s.content_root_widget : nullptr;
    mutex_unlock(&s.mutex);
    return widget;
}

/**
 * Deletes the widgets of all windows and the root widget. Call with only the lifecycle mutex held.
 * @return what was deleted, to emit the events for
 */
static std::vector<TakenWidget> tear_down() {
    auto& s = state();
    mutex_lock(&s.mutex);
    lv_obj_t* root_widget = s.real_root_widget;
    std::vector<WindowWaitSignal*> waiters;
    std::vector<TakenWidget> widgets;
    take_all_locked(waiters, widgets);
    s.real_root_widget = nullptr;
    s.content_root_widget = nullptr;
    // Deliberately not s.windows.clear(): this tears down only the LVGL widget tree, not the
    // window records. On a real full shutdown every app has already removed its own window via
    // window_manager_remove(), so the list is empty anyway and this is a no-op. But a caller can
    // also stop()/start() this module on its own, temporarily, while apps keep running
    // underneath - for example one borrowing the display/touch hardware directly. Those apps'
    // tasks stay alive, blocked in their own event loops, with no way to know they need to call
    // window_manager_create() again. Keeping the records lets window_manager_start() rebuild the
    // shown ones automatically instead of leaving that app stuck with no window forever.
    s.started = false;
    mutex_unlock(&s.mutex);

    for (WindowWaitSignal* waiter : waiters) {
        give_and_release(waiter);
    }

    lvgl_lock();
    release_display_locked();
    hide_overlay_locked();
    // The widgets of each app are deleted for that app, before the root widget
    while (!hidden_overlays.empty()) {
        delete_overlay_widget(hidden_overlays.back().first);
    }
    system_bars_detach();
    lvgl_unlock();

    for (const auto& widget : widgets) {
        delete_widget(widget);
    }
    lvgl_lock();
    if (root_widget != nullptr) {
        lv_obj_delete(root_widget);
    }
    lvgl_unlock();
    dialog_reap_tasks();
    return widgets;
}

extern "C" {

void window_manager_configure(WindowManagerScreenInitFn screen_init) {
    auto& s = state();

    // Serializes against window_manager_start()/stop()
    mutex_lock(&s.lifecycle_mutex);

    mutex_lock(&s.mutex);
    if (!s.started) {
        s.screen_init = screen_init;
    } else {
        LOG_W(TAG, "Ignoring window_manager_configure: module is already started");
    }
    mutex_unlock(&s.mutex);

    mutex_unlock(&s.lifecycle_mutex);
}

error_t window_manager_start(void) {
    auto& s = state();
    const ExitBlock exit_block;

    if (app_scheduler_add_listener(on_app_instance) != ERROR_NONE) {
        return ERROR_RESOURCE;
    }

    // Held for the whole transition, including the LVGL work below done with `mutex`
    // released. Blocks a concurrent start() from also passing the `started` check and
    // building its own root widget, and blocks a concurrent stop() from running while this
    // start is still mid-flight.
    mutex_lock(&s.lifecycle_mutex);

    mutex_lock(&s.mutex);
    if (s.started) {
        mutex_unlock(&s.mutex);
        mutex_unlock(&s.lifecycle_mutex);
        return ERROR_NONE;
    }
    WindowManagerScreenInitFn screen_init = s.screen_init;
    mutex_unlock(&s.mutex);

    lv_obj_t* real_widget = nullptr;
    lv_obj_t* content_widget = nullptr;

    lvgl_lock();
    lv_obj_t* screen = lv_screen_active();
    if (screen != nullptr) {
        real_widget = lv_obj_create(screen);
        lv_obj_set_size(real_widget, LV_PCT(100), LV_PCT(100));
        lv_obj_set_style_pad_all(real_widget, 0, LV_STATE_DEFAULT);
        lv_obj_set_style_border_width(real_widget, 0, LV_STATE_DEFAULT);
        lv_obj_set_style_radius(real_widget, 0, LV_STATE_DEFAULT);
        // See build_window_widget_locked()'s identical flag removal for why.
        lv_obj_set_scrollable(real_widget, false);

        content_widget = (screen_init != nullptr) ? screen_init(real_widget) : nullptr;
        if (content_widget == nullptr) {
            content_widget = real_widget;
        }
        lv_obj_add_event_cb(content_widget, on_content_size_changed, LV_EVENT_SIZE_CHANGED, nullptr);
    }
    lvgl_unlock();

    if (real_widget == nullptr) {
        mutex_unlock(&s.lifecycle_mutex);
        return ERROR_RESOURCE;
    }

    // A previous stop() may have left window records behind for an app that's still running
    // (see window_manager_stop()'s comment). Rebuild the shown ones now, the same way
    // window_manager_remove() rebuilds when a buried window resurfaces. Otherwise that app's
    // task stays blocked in its own event loop forever, with no window and no signal telling
    // it to rebuild one.
    mutex_lock(&s.mutex);
    s.real_root_widget = real_widget;
    s.content_root_widget = content_widget;
    s.started = true;
    mutex_unlock(&s.mutex);

    // The build is canceled when LVGL stopped before it ran. Then the module isn't started.
    const Transition transition = update_windows();
    if (!transition.failed.empty()) {
        tear_down();
        mutex_unlock(&s.lifecycle_mutex);
        return ERROR_RESOURCE;
    }

    mutex_unlock(&s.lifecycle_mutex);
    emit_events(transition);
    return ERROR_NONE;
}

error_t window_manager_stop(void) {
    auto& s = state();
    const ExitBlock exit_block;

    // See window_manager_start(): blocks until any in-flight start() has finished, or failed,
    // before this stop observes or tears down state.
    mutex_lock(&s.lifecycle_mutex);

    mutex_lock(&s.mutex);
    if (!s.started) {
        mutex_unlock(&s.mutex);
        mutex_unlock(&s.lifecycle_mutex);
        return ERROR_NONE;
    }
    mutex_unlock(&s.mutex);

    const std::vector<TakenWidget> widgets = tear_down();

    mutex_unlock(&s.lifecycle_mutex);
    for (const auto& widget : widgets) {
        emit_event(widget.id, WINDOW_EVENT_HIDDEN);
    }
    return ERROR_NONE;
}

error_t window_manager_set_mode(WindowMode mode) {
    auto& s = state();
    const ExitBlock exit_block;
    mutex_lock(&s.lifecycle_mutex);

    mutex_lock(&s.mutex);
    if (s.mode == mode) {
        mutex_unlock(&s.mutex);
        mutex_unlock(&s.lifecycle_mutex);
        return ERROR_NONE;
    }
    // A window keeps its focus group while it's live, so all of them are built again
    std::vector<WindowWaitSignal*> waiters;
    std::vector<TakenWidget> widgets;
    take_all_locked(waiters, widgets);
    s.mode = mode;
    mutex_unlock(&s.mutex);

    for (WindowWaitSignal* waiter : waiters) {
        give_and_release(waiter);
    }
    for (const auto& widget : widgets) {
        delete_widget(widget);
    }
    lvgl_lock();
    system_bars_refresh();
    lvgl_unlock();
    const Transition transition = update_windows();
    mutex_unlock(&s.lifecycle_mutex);

    for (const auto& widget : widgets) {
        emit_event(widget.id, WINDOW_EVENT_HIDDEN);
    }
    emit_events(transition);
    return transition.failed.empty() ? ERROR_NONE : ERROR_RESOURCE;
}

WindowMode window_manager_get_mode(void) {
    auto& s = state();
    mutex_lock(&s.mutex);
    const WindowMode mode = s.mode;
    mutex_unlock(&s.mutex);
    return mode;
}

void window_manager_set_open_maximized(bool maximized) {
    auto& s = state();
    mutex_lock(&s.mutex);
    s.open_maximized = maximized;
    mutex_unlock(&s.mutex);
}

WindowId window_manager_create(AppInstanceId app_instance_id, WindowCreateWidgetsFn create_widgets, void* user_data) {
    return create_window_with_callbacks(app_instance_id, create_widgets, nullptr, user_data);
}

WindowId window_manager_create_ext(AppInstanceId app_instance_id, WindowCreateWidgetsFn create_widgets, WindowDestroyWidgetsFn destroy_widgets, void* user_data) {
    return create_window_with_callbacks(app_instance_id, create_widgets, destroy_widgets, user_data);
}

void window_manager_close(WindowId id) {
    auto& s = state();
    const ExitBlock exit_block;

    // See lifecycle_mutex's comment: blocks a concurrent window_manager_stop() (or another
    // create()/remove()) from touching real_root_widget/content_root_widget or the widget of
    // a window while this call still holds pointers to them.
    mutex_lock(&s.lifecycle_mutex);

    mutex_lock(&s.mutex);
    auto iterator = std::find_if(s.windows.begin(), s.windows.end(),
        [id](const WindowRecord& window) { return window.id == id; });
    if (iterator == s.windows.end()) {
        mutex_unlock(&s.mutex);
        mutex_unlock(&s.lifecycle_mutex);
        return;
    }
    const bool was_shown = is_shown_locked(*iterator);
    // The window being removed owns its own waiter, if any. A waiter is only ever registered
    // while its window is shown (see window_manager_await_state_change()), and claimed when it's hidden.
    WindowWaitSignal* waiter = claim_waiter_locked(*iterator);
    const TakenWidget removed_widget = take_widget_locked(*iterator);
    EventSubscription* removed_events = iterator->events;
    const AppInstanceId removed_app_instance_id = iterator->app_instance_id;
    s.windows.erase(iterator);
    if (!s.windows.empty() && find_top_locked() == nullptr) {
        s.windows.back().minimized = false;
    }

    const WindowRecord* new_top = find_top_locked();
    const bool hold = was_shown && s.started && new_top != nullptr && new_top->widget == nullptr && new_top->built_by_app;
    lv_obj_t* hold_content = hold ? s.content_root_widget : nullptr;
    mutex_unlock(&s.mutex);

    if (hold_content != nullptr) {
        hold_display(hold_content);
    }

    give_and_release(waiter);

    // The app is going away, so its dialog must not call back into it. This also drains dialogs
    // for a buried window, which has no widget deletion event to close its app's dialog.
    dialog_cancel_for_app(removed_app_instance_id);
    delete_widget(removed_widget);

    // A result callback already in progress cannot be canceled. Do not retain lifecycle_mutex
    // while waiting for it: callbacks may need to call unrelated window-manager operations.
    mutex_unlock(&s.lifecycle_mutex);
    while (!dialog_wait_for_app(removed_app_instance_id)) {
        // Keep waiting after the warning timeout; removal cannot release app-owned callback data
        // while a result callback might still be using it.
    }
    mutex_lock(&s.lifecycle_mutex);

    const Transition transition = update_windows();

    dialog_finish_remove_for_app(removed_app_instance_id);

    mutex_unlock(&s.lifecycle_mutex);

    if (removed_events != nullptr) {
        event_unsubscribe(removed_events);
    }
    emit_event(was_shown ? id : 0, WINDOW_EVENT_HIDDEN);
    emit_events(transition);
}

error_t window_manager_minimize(WindowId id) {
    auto& s = state();
    const ExitBlock exit_block;
    mutex_lock(&s.lifecycle_mutex);

    mutex_lock(&s.mutex);
    WindowRecord* window = find_window_locked(id);
    error_t error = ERROR_NONE;
    if (window == nullptr) {
        error = ERROR_NOT_FOUND;
    } else if (!s.started || (!window->minimized && std::ranges::count(s.windows, false, &WindowRecord::minimized) == 1)) {
        error = ERROR_INVALID_STATE;
    }
    if (error == ERROR_NONE) {
        window->minimized = true;
    }
    mutex_unlock(&s.mutex);
    if (error != ERROR_NONE) {
        mutex_unlock(&s.lifecycle_mutex);
        return error;
    }
    const Transition transition = update_windows();
    mutex_unlock(&s.lifecycle_mutex);
    emit_events(transition);
    return transition.failed.empty() ? ERROR_NONE : ERROR_RESOURCE;
}

error_t window_manager_show(WindowId id) {
    auto& s = state();
    const ExitBlock exit_block;
    mutex_lock(&s.lifecycle_mutex);

    mutex_lock(&s.mutex);
    const auto iterator = std::ranges::find(s.windows, id, &WindowRecord::id);
    if (iterator == s.windows.end() || !s.started || (iterator->widget != nullptr && &*iterator == find_top_locked())) {
        const error_t error = iterator == s.windows.end() ? ERROR_NOT_FOUND : (s.started ? ERROR_NONE : ERROR_INVALID_STATE);
        mutex_unlock(&s.mutex);
        mutex_unlock(&s.lifecycle_mutex);
        return error;
    }
    iterator->minimized = false;
    std::rotate(iterator, iterator + 1, s.windows.end());
    mutex_unlock(&s.mutex);

    const Transition transition = update_windows();
    mutex_unlock(&s.lifecycle_mutex);
    emit_events(transition);
    return transition.failed.empty() ? ERROR_NONE : ERROR_RESOURCE;
}

error_t window_manager_start_app(const char* app_id) {
    AppManifest manifest;
    error_t error = app_manager_find_manifest(app_id, &manifest);
    if (error != ERROR_NONE) {
        return error;
    }

    AppInstanceId instance = 0;
    if ((manifest.flags & APP_MANIFEST_FLAG_SINGLE_INSTANCE) == 0 || app_manager_find_running_instance(app_id, &instance) != ERROR_NONE) {
        AppStartContext context = app_start_context_for_manifest(&manifest);
        return app_start_with_context(&context, &instance);
    }

    auto& s = state();
    mutex_lock(&s.mutex);
    const auto window = std::ranges::find(s.windows, instance, &WindowRecord::app_instance_id);
    const WindowId id = window != s.windows.end() ? window->id : 0;
    mutex_unlock(&s.mutex);
    if (id == 0) {
        return ERROR_NONE;
    }
    // The caller can hold the LVGL lock, and showing a window can build it on the calling task
    const auto show = [](void* context) { window_manager_show(static_cast<WindowId>(reinterpret_cast<uintptr_t>(context))); };
    return kernel_worker_queue(show, reinterpret_cast<void*>(static_cast<uintptr_t>(id)));
}

size_t window_manager_get_windows(WindowInfo* out_windows, size_t capacity) {
    auto& s = state();
    mutex_lock(&s.mutex);
    const size_t count = s.windows.size();
    for (size_t i = 0; i < std::min(count, capacity); i++) {
        const WindowRecord& window = s.windows[i];
        out_windows[i] = { window.id, window.app_instance_id, window.minimized };
    }
    mutex_unlock(&s.mutex);
    return count;
}

EventChannel* window_event_channel(void) {
    return &event_channel;
}

error_t window_manager_open(AppInstanceId app_instance_id, TaskEventGroup* event_group, WindowId* out_window, EventSubscription** out_events) {
    if (app_instance_id == 0) {
        return ERROR_INVALID_ARGUMENT;
    }
    return create_window(WindowRecord { .app_instance_id = app_instance_id, .built_by_app = true }, event_group, out_window, out_events);
}

bool window_manager_begin(WindowId id, WindowContent* out_content) {
    auto& s = state();
    lvgl_lock();
    mutex_lock(&s.mutex);
    WindowRecord* window = find_window_locked(id);
    lv_obj_t* root = window != nullptr ? window->content : nullptr;
    LiveWindow* live = window != nullptr ? window->live : nullptr;
    const bool is_new = root != nullptr && !window->built;
    if (is_new) {
        window->built = true;
    }
    mutex_unlock(&s.mutex);

    if (root == nullptr) {
        lvgl_unlock();
        return false;
    }

    check(current_access.window == 0);
    current_access = { id, lv_group_get_default(), system_bars_set_target_page(&live->page), is_new };
    // Windows belong to the app layer, also while the overlay is the active layer
    lv_group_set_default(live->group != nullptr ? live->group : lvgl_keyboard_get_app_group());
    *out_content = { root, is_new };
    return true;
}

void window_manager_end(WindowId id) {
    check(current_access.window == id);
    const bool is_new = current_access.is_new;
    end_access_locked();
    if (is_new) {
        system_bars_window_built();
        release_display_locked();
    }
    lvgl_unlock();
}

void window_manager_remove(WindowId id) {
    window_manager_close(id);
}

error_t window_manager_get_topmost_app(AppInstanceId* out_app_instance_id) {
    auto& s = state();
    mutex_lock(&s.mutex);
    const WindowRecord* top = find_top_locked();
    const bool found = top != nullptr;
    if (found) {
        *out_app_instance_id = top->app_instance_id;
    }
    mutex_unlock(&s.mutex);
    return found ? ERROR_NONE : ERROR_NOT_FOUND;
}

WindowState window_manager_get_state(WindowId id) {
    auto& s = state();
    mutex_lock(&s.mutex);
    const WindowRecord* window = find_window_locked(id);
    const bool has_widgets = window != nullptr && window->built;
    mutex_unlock(&s.mutex);
    return has_widgets ? WINDOW_STATE_GRANTED : WINDOW_STATE_REVOKED;
}

WindowState window_manager_await_state_change(WindowId id, TickType_t timeout) {
    auto& s = state();

    // Uses a dedicated semaphore rather than this task's default FreeRTOS notification.
    // Other subsystems, e.g. app_event.cpp's AppEventSubscription, share that same slot - an
    // unrelated notification delivered to this task could otherwise wake this wait early.
    auto* signal = new (std::nothrow) WindowWaitSignal();
    if (signal == nullptr) {
        return window_manager_get_state(id);
    }
    signal->semaphore = xSemaphoreCreateBinary();
    if (signal->semaphore == nullptr) {
        delete signal;
        return window_manager_get_state(id);
    }

    mutex_lock(&s.mutex);
    WindowRecord* window = find_window_locked(id);
    if (window == nullptr || !is_shown_locked(*window)) {
        mutex_unlock(&s.mutex);
        vSemaphoreDelete(signal->semaphore);
        delete signal;
        return WINDOW_STATE_REVOKED;
    }
    // At most one concurrent awaiter per window; see this function's @warning.
    check(window->waiting_signal == nullptr);
    window->waiting_signal = signal;
    mutex_unlock(&s.mutex);

    xSemaphoreTake(signal->semaphore, timeout);

    // Deregister ourselves if a create()/remove() hasn't already claimed us. This is the
    // ordinary, intended wakeup path; without it, a later create()/remove() could read a
    // signal that's already been given away here. Re-locate the record by id, since it may
    // have been erased by window_manager_remove() while we waited. Either way, release our
    // own reference - whichever side finishes last, us or a claimer, is the one that deletes
    // it.
    mutex_lock(&s.mutex);
    auto iterator = std::find_if(s.windows.begin(), s.windows.end(),
        [id](const WindowRecord& window) { return window.id == id; });
    if (iterator != s.windows.end() && iterator->waiting_signal == signal) {
        iterator->waiting_signal = nullptr;
    }
    bool should_delete = (--signal->refcount == 0);
    mutex_unlock(&s.mutex);
    if (should_delete) {
        vSemaphoreDelete(signal->semaphore);
        delete signal;
    }

    return window_manager_get_state(id);
}

error_t window_manager_overlay_show(WindowCreateWidgetsFn create_widgets, WindowDestroyWidgetsFn destroy_widgets, void* user_data) {
    auto& s = state();

    lvgl_lock();

    mutex_lock(&s.mutex);
    lv_obj_t* root = s.started ? s.real_root_widget : nullptr;
    mutex_unlock(&s.mutex);

    if (root == nullptr) {
        lvgl_unlock();
        return ERROR_INVALID_STATE;
    }

    hide_overlay_locked();

    lv_group_t* group = lv_group_create();
    if (group == nullptr) {
        lvgl_unlock();
        return ERROR_OUT_OF_MEMORY;
    }
    const lv_group_t* previous_group = lv_group_get_default();
    // Widgets created from here on join the overlay's group
    lvgl_keyboard_set_active_group(group);

    // Created as the last child of the root widget, so it covers everything else
    lv_obj_t* widget = lv_obj_create(root);
    lv_obj_set_size(widget, LV_PCT(100), LV_PCT(100));
    lv_obj_set_style_pad_all(widget, 0, LV_STATE_DEFAULT);
    lv_obj_set_style_border_width(widget, 0, LV_STATE_DEFAULT);
    lv_obj_set_style_radius(widget, 0, LV_STATE_DEFAULT);
    // Monochrome displays can't dim the app layer, so the overlay draws over it as-is
    const bool monochrome = lv_display_get_color_format(lv_obj_get_display(root)) == LV_COLOR_FORMAT_I1;
    lv_obj_set_style_bg_color(widget, lv_color_black(), LV_STATE_DEFAULT);
    lv_obj_set_style_bg_opa(widget, monochrome ? LV_OPA_TRANSP : LV_OPA_50, LV_STATE_DEFAULT);
    lv_obj_set_scrollable(widget, false);
    lv_obj_add_event_cb(widget, on_overlay_backdrop_clicked, LV_EVENT_CLICKED, nullptr);
    lv_obj_add_event_cb(widget, on_overlay_widget_deleted, LV_EVENT_DELETE, nullptr);

    overlay = OverlayState { widget, app_scheduler_current_app_id(), group, const_cast<lv_group_t*>(previous_group), destroy_widgets, user_data };

    if (create_widgets != nullptr) {
        create_widgets(widget, user_data);
    }

    // The first widget in the new group is focused automatically. With a pointer device, that shouldn't show as selected.
    if (lvgl_indev_exists(LV_INDEV_TYPE_POINTER)) {
        lvgl_focus_hide_key_selection(group);
    }

    const uint32_t object_count = lv_group_get_obj_count(group);
    for (uint32_t i = 0; i < object_count; i++) {
        lv_obj_add_event_cb(lv_group_get_obj_by_index(group, i), on_overlay_key, LV_EVENT_KEY, nullptr);
    }

    lvgl_unlock();
    return ERROR_NONE;
}

void window_manager_overlay_hide(void) {
    lvgl_lock();
    hide_overlay_locked();
    lvgl_unlock();
}

WindowLayer window_manager_get_active_layer(void) {
    lvgl_lock();
    WindowLayer layer = overlay.widget != nullptr ? WINDOW_LAYER_OVERLAY : WINDOW_LAYER_APP;
    lvgl_unlock();
    return layer;
}

} // extern "C"
