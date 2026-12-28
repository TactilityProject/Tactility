// SPDX-License-Identifier: Apache-2.0
#include <lvgl_window_manager/window_manager.h>

#include "system_bars_internal.h"
#include "window_manager_internal.h"

#include <app/instance.h>
#include <app/resources.h>
#include <app/scheduler.h>

#include <lvgl/devices/indev.h>
#include <lvgl/devices/keyboard.h>
#include <lvgl/grid_navigation.h>
#include <lvgl/lvgl.h>
#include <lvgl_private.h>

#include <tactility/check.h>
#include <tactility/code_range.h>
#include <tactility/concurrent/mutex.h>
#include <tactility/freertos/semphr.h>

#include <algorithm>
#include <new>
#include <vector>

constexpr auto* TAG = "window_manager";

/** How long the display keeps its old contents while an app builds its window */
constexpr uint32_t HOLD_DISPLAY_MS = 200;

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

struct WindowRecord {
    WindowId id = 0;
    uint32_t app_instance_id = 0;
    WindowCreateWidgetsFn create_widgets = nullptr;
    WindowDestroyWidgetsFn destroy_widgets = nullptr;
    void* user_data = nullptr;

    /** Set by window_manager_await_state_change() when a task is blocked waiting on this
     * window (see that function's @warning: at most one concurrent awaiter per window).
     * Per-window rather than a single manager-wide slot, because a stacked window manager
     * serving several app tasks can have more than one window with a live await() call
     * outstanding, even though only one is ever topmost/GRANTED at a time. */
    WindowWaitSignal* waiting_signal = nullptr;

    /** The app builds the widgets itself, see window_manager_open() */
    bool built_by_app = false;
    /** Only for windows that are built by the app */
    EventSubscription* events = nullptr;
};

struct WindowManagerState {
    /** Mutex for read/write operations. Shortly held. */
    Mutex mutex {};

    /** Serializes the full start()/stop()/create()/remove() transitions against each other,
     * including LVGL work done after `mutex` is released, such as a create_widgets() or
     * screen_init() callback. Without it, window_manager_stop() could free
     * real_root_widget/content_root_widget/top_widget out from under a concurrent create() or
     * remove() that captured one of those pointers under `mutex` but only uses it afterward,
     * via build_window_widget()/delete_widget(). */
    Mutex lifecycle_mutex {};

    bool started = false;
    WindowManagerScreenInitFn screen_init = nullptr;

    /** The raw, full-size container window_manager_start() creates; owns (and deletion
     * cascades to) whatever the screen-init callback added under it. */
    lv_obj_t* real_root_widget = nullptr;
    /** The stable parent each window's own widget is created under. Normally
     * real_root_widget itself, but the screen-init callback may return a nested content
     * widget to use instead. */
    lv_obj_t* content_root_widget = nullptr;

    WindowId next_id = 1;
    /** windows.back() is topmost; only it ever has a live widget (top_widget). */
    std::vector<WindowRecord> windows;
    lv_obj_t* top_widget = nullptr;
    /** The window whose widgets were built or are being built, or 0. Its widgets are gone when it isn't the topmost one. */
    WindowId built_id = 0;

    WindowManagerState() {
        mutex_construct(&mutex);
        mutex_construct(&lifecycle_mutex);
    }
};

WindowManagerState& state() {
    static WindowManagerState instance;
    return instance;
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
    bool is_new = false;
};

Access current_access;

// Call while holding the LVGL lock
void end_access_locked() {
    lv_group_set_default(current_access.previous_group);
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

struct BuildRequest {
    WindowId id;
    AppInstanceId app_instance_id;
    lv_obj_t* content;
    WindowCreateWidgetsFn create_widgets;
    void* user_data;
    lv_obj_t* widget = nullptr;
};

// Runs with the LVGL lock held
void build_window_widget_locked(void* argument) {
    auto* request = static_cast<BuildRequest*>(argument);
    lv_obj_t* widget = lv_obj_create(request->content);
    lv_obj_set_size(widget, LV_PCT(100), LV_PCT(100));
    lv_obj_set_style_pad_all(widget, 0, LV_STATE_DEFAULT);
    lv_obj_set_style_border_width(widget, 0, LV_STATE_DEFAULT);
    lv_obj_set_style_radius(widget, 0, LV_STATE_DEFAULT);
    // Plain layout container, not meant to scroll on its own - every app already does this
    // for its own root object. Without it, a sub-pixel flex-layout overflow here can show the
    // theme's scrollbar styling as a thin line hugging this widget's edges.
    lv_obj_set_scrollable(widget, false);
    if (request->create_widgets != nullptr) {
        auto& s = state();
        mutex_lock(&s.mutex);
        s.built_id = request->id;
        mutex_unlock(&s.mutex);
        // Windows belong to the app layer, also while the overlay is the active layer
        lv_group_t* default_group = lv_group_get_default();
        lv_group_set_default(lvgl_keyboard_get_app_group());
        {
            const AppResourceScope scope(request->app_instance_id);
            request->create_widgets(widget, request->user_data);
        }
        lv_group_set_default(default_group);
        system_bars_window_built();
        release_display_locked();
    }
    request->widget = widget;
}

lv_obj_t* build_window_widget(WindowId id, AppInstanceId app_instance_id, lv_obj_t* content, WindowCreateWidgetsFn create_widgets, void* user_data) {
    if (content == nullptr) {
        return nullptr;
    }
    BuildRequest request { id, app_instance_id, content, create_widgets, user_data };
    lvgl_run_on_task(build_window_widget_locked, &request);
    return request.widget;
}

// destroy_widgets, if set, is called inside the same LVGL-locked section as the deletion - see
// WindowDestroyWidgetsFn's warnings about what it may safely do from in here.
void delete_widget(lv_obj_t* widget, AppInstanceId app_instance_id, WindowDestroyWidgetsFn destroy_widgets, void* user_data) {
    if (widget == nullptr) {
        return;
    }
    lvgl_lock();
    if (destroy_widgets != nullptr) {
        const AppResourceScope scope(app_instance_id);
        destroy_widgets(user_data);
    }
    system_bars_window_deleted();
    {
        // The app can have LV_EVENT_DELETE callbacks on its widgets
        const AppResourceScope scope(app_instance_id);
        lv_obj_delete(widget);
    }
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

/** Puts a window on top. @param[in] record without an id and events @param[in] event_group gets the events of the window, or NULL */
error_t create_window(WindowRecord record, TaskEventGroup* event_group, WindowId* out_window, EventSubscription** out_events) {
    auto& s = state();
    const ExitBlock exit_block;

    // See lifecycle_mutex's comment: blocks a concurrent window_manager_stop() (or another
    // create()/remove()) from touching real_root_widget/content_root_widget/top_widget while
    // this call still holds pointers to them.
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
    lv_obj_t* content = s.content_root_widget;
    lv_obj_t* old_top_widget = s.top_widget;
    // The current topmost window, if any, is about to be superseded - claim its waiter here
    // so it gets notified below, and grab its destroy_widgets so it can be told its widget is
    // about to go away.
    WindowWaitSignal* waiter = nullptr;
    WindowDestroyWidgetsFn old_destroy_widgets = nullptr;
    void* old_user_data = nullptr;
    WindowId old_id = 0;
    AppInstanceId old_app_instance_id = 0;
    if (!s.windows.empty()) {
        waiter = claim_waiter_locked(s.windows.back());
        old_destroy_widgets = s.windows.back().destroy_widgets;
        old_user_data = s.windows.back().user_data;
        old_id = s.windows.back().id;
        old_app_instance_id = s.windows.back().app_instance_id;
    }
    s.top_widget = nullptr;
    s.built_id = 0;
    s.windows.push_back(record);
    mutex_unlock(&s.mutex);

    give_and_release(waiter);

    if (record.built_by_app) {
        hold_display(content);
    }
    delete_widget(old_top_widget, old_app_instance_id, old_destroy_widgets, old_user_data);
    lv_obj_t* new_widget = build_window_widget(new_id, record.app_instance_id, content, record.create_widgets, record.user_data);

    mutex_lock(&s.mutex);
    if (new_widget == nullptr) {
        // The build is canceled when LVGL stopped before it ran. The window never became active.
        auto failed = std::find_if(s.windows.begin(), s.windows.end(),
            [new_id](const WindowRecord& window) { return window.id == new_id; });
        if (failed != s.windows.end()) {
            s.windows.erase(failed);
        }
        mutex_unlock(&s.mutex);
        LOG_E(TAG, "Building the window failed");
        mutex_unlock(&s.lifecycle_mutex);
        if (events != nullptr) {
            event_unsubscribe(events);
        }
        return ERROR_RESOURCE;
    }
    bool still_topmost = !s.windows.empty() && s.windows.back().id == new_id;
    if (still_topmost) {
        s.top_widget = new_widget;
        new_widget = nullptr; // consumed
    }
    mutex_unlock(&s.mutex);

    // Another window became topmost while we were building, e.g. a concurrent create() from
    // another app thread - discard what we just made.
    delete_widget(new_widget, record.app_instance_id, record.destroy_widgets, record.user_data);

    mutex_unlock(&s.lifecycle_mutex);

    *out_window = new_id;
    if (out_events != nullptr) {
        *out_events = events;
    }
    emit_event(old_id, WINDOW_EVENT_HIDDEN);
    emit_event(new_id, WINDOW_EVENT_SHOWN);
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

lv_obj_t* window_manager_get_app_widget_locked(AppInstanceId app_instance_id) {
    auto& s = state();
    mutex_lock(&s.mutex);
    lv_obj_t* widget = (!s.windows.empty() && s.windows.back().app_instance_id == app_instance_id) ? s.top_widget : nullptr;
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
        // See build_window_widget()'s identical flag removal for why.
        lv_obj_set_scrollable(real_widget, false);

        content_widget = (screen_init != nullptr) ? screen_init(real_widget) : nullptr;
        if (content_widget == nullptr) {
            content_widget = real_widget;
        }
    }
    lvgl_unlock();

    if (real_widget == nullptr) {
        mutex_unlock(&s.lifecycle_mutex);
        return ERROR_RESOURCE;
    }

    // A previous stop() may have left window records behind for an app that's still running
    // (see window_manager_stop()'s comment). Rebuild the topmost one now, the same way
    // window_manager_remove() rebuilds when a buried window resurfaces. Otherwise that app's
    // task stays blocked in its own event loop forever, with no window and no signal telling
    // it to rebuild one.
    WindowCreateWidgetsFn top_create_widgets = nullptr;
    WindowDestroyWidgetsFn top_destroy_widgets = nullptr;
    void* top_user_data = nullptr;
    WindowId top_id = 0;
    AppInstanceId top_app_instance_id = 0;
    bool has_top = false;

    mutex_lock(&s.mutex);
    s.real_root_widget = real_widget;
    s.content_root_widget = content_widget;
    s.started = true;
    if (!s.windows.empty()) {
        top_create_widgets = s.windows.back().create_widgets;
        top_destroy_widgets = s.windows.back().destroy_widgets;
        top_user_data = s.windows.back().user_data;
        top_id = s.windows.back().id;
        top_app_instance_id = s.windows.back().app_instance_id;
        has_top = true;
    }
    mutex_unlock(&s.mutex);

    if (has_top) {
        lv_obj_t* new_widget = build_window_widget(top_id, top_app_instance_id, content_widget, top_create_widgets, top_user_data);

        // The build is canceled when LVGL stopped before it ran. Then the module isn't started.
        if (new_widget == nullptr) {
            LOG_E(TAG, "Building the topmost window failed");
            mutex_lock(&s.mutex);
            s.started = false;
            s.real_root_widget = nullptr;
            s.content_root_widget = nullptr;
            mutex_unlock(&s.mutex);
            mutex_unlock(&s.lifecycle_mutex);
            return ERROR_RESOURCE;
        }

        mutex_lock(&s.mutex);
        bool still_topmost = !s.windows.empty() && s.windows.back().id == top_id;
        if (still_topmost) {
            s.top_widget = new_widget;
            new_widget = nullptr; // consumed
        }
        mutex_unlock(&s.mutex);

        // The window stack changed while we were building, e.g. a concurrent remove() -
        // discard what we just made.
        delete_widget(new_widget, top_app_instance_id, top_destroy_widgets, top_user_data);
    }

    mutex_unlock(&s.lifecycle_mutex);
    emit_event(top_id, WINDOW_EVENT_SHOWN);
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
    lv_obj_t* root_widget = s.real_root_widget;
    lv_obj_t* top_widget = s.top_widget;
    // Claim every window's waiter before tearing down. Normally only the topmost window has
    // one set, but every window's widget is torn down here, so every one is checked.
    std::vector<WindowWaitSignal*> waiters;
    for (auto& window : s.windows) {
        if (auto* signal = claim_waiter_locked(window); signal != nullptr) {
            waiters.push_back(signal);
        }
    }
    // Only the topmost window has a live widget - it's the only one whose destroy_widgets needs
    // to fire.
    WindowDestroyWidgetsFn top_destroy_widgets = !s.windows.empty() ? s.windows.back().destroy_widgets : nullptr;
    void* top_user_data = !s.windows.empty() ? s.windows.back().user_data : nullptr;
    const WindowId top_id = !s.windows.empty() ? s.windows.back().id : 0;
    const AppInstanceId top_app_instance_id = !s.windows.empty() ? s.windows.back().app_instance_id : 0;
    s.real_root_widget = nullptr;
    s.content_root_widget = nullptr;
    s.top_widget = nullptr;
    s.built_id = 0;
    // Deliberately not s.windows.clear(): this tears down only the LVGL widget tree, not the
    // window records. On a real full shutdown every app has already removed its own window via
    // window_manager_remove(), so the list is empty anyway and this is a no-op. But a caller can
    // also stop()/start() this module on its own, temporarily, while apps keep running
    // underneath - for example one borrowing the display/touch hardware directly. Those apps'
    // tasks stay alive, blocked in their own event loops, with no way to know they need to call
    // window_manager_create() again. Keeping the records lets window_manager_start() rebuild the
    // topmost one automatically instead of leaving that app stuck with no window forever.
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

    delete_widget(top_widget, top_app_instance_id, top_destroy_widgets, top_user_data);
    lvgl_lock();
    system_bars_window_deleted();
    if (root_widget != nullptr) {
        lv_obj_delete(root_widget);
    }
    lvgl_unlock();
    dialog_reap_tasks();

    mutex_unlock(&s.lifecycle_mutex);
    emit_event(top_id, WINDOW_EVENT_HIDDEN);
    return ERROR_NONE;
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
    // create()/remove()) from touching real_root_widget/content_root_widget/top_widget while
    // this call still holds pointers to them.
    mutex_lock(&s.lifecycle_mutex);

    mutex_lock(&s.mutex);
    auto iterator = std::find_if(s.windows.begin(), s.windows.end(),
        [id](const WindowRecord& window) { return window.id == id; });
    if (iterator == s.windows.end()) {
        mutex_unlock(&s.mutex);
        mutex_unlock(&s.lifecycle_mutex);
        return;
    }
    const bool was_topmost = (iterator + 1 == s.windows.end());
    // The window being removed owns its own waiter, if any. A waiter is only ever registered
    // while its window is topmost (see window_manager_await_state_change()); if this window had
    // since stopped being topmost without being removed, window_manager_create() would already
    // have claimed and cleared it. So a buried window's waiting_signal is always already null.
    WindowWaitSignal* waiter = claim_waiter_locked(*iterator);
    WindowDestroyWidgetsFn removed_destroy_widgets = iterator->destroy_widgets;
    void* removed_user_data = iterator->user_data;
    EventSubscription* removed_events = iterator->events;
    const AppInstanceId removed_app_instance_id = iterator->app_instance_id;
    s.windows.erase(iterator);

    lv_obj_t* old_widget = nullptr;

    if (was_topmost) {
        old_widget = s.top_widget;
        s.top_widget = nullptr;
        s.built_id = 0;
    }
    const bool hold = was_topmost && s.started && !s.windows.empty() && s.windows.back().built_by_app;
    lv_obj_t* hold_content = hold ? s.content_root_widget : nullptr;
    mutex_unlock(&s.mutex);

    if (hold_content != nullptr) {
        hold_display(hold_content);
    }

    give_and_release(waiter);

    // The app is going away, so its dialog must not call back into it. This also drains dialogs
    // for a buried window, which has no widget deletion event to close its app's dialog.
    dialog_cancel_for_app(removed_app_instance_id);
    if (was_topmost) {
        delete_widget(old_widget, removed_app_instance_id, removed_destroy_widgets, removed_user_data);
    }

    // A result callback already in progress cannot be canceled. Do not retain lifecycle_mutex
    // while waiting for it: callbacks may need to call unrelated window-manager operations.
    mutex_unlock(&s.lifecycle_mutex);
    while (!dialog_wait_for_app(removed_app_instance_id)) {
        // Keep waiting after the warning timeout; removal cannot release app-owned callback data
        // while a result callback might still be using it.
    }
    mutex_lock(&s.lifecycle_mutex);

    mutex_lock(&s.mutex);
    const bool rebuild_topmost = s.started && s.top_widget == nullptr && !s.windows.empty();
    lv_obj_t* content = s.started ? s.content_root_widget : nullptr;
    WindowId next_id = 0;
    AppInstanceId next_app_instance_id = 0;
    WindowCreateWidgetsFn next_create_widgets = nullptr;
    WindowDestroyWidgetsFn next_destroy_widgets = nullptr;
    void* next_user_data = nullptr;
    if (rebuild_topmost) {
        const WindowRecord& next = s.windows.back();
        next_id = next.id;
        next_app_instance_id = next.app_instance_id;
        next_create_widgets = next.create_widgets;
        next_destroy_widgets = next.destroy_widgets;
        next_user_data = next.user_data;
    }
    mutex_unlock(&s.mutex);

    if (rebuild_topmost) {
        lv_obj_t* new_widget = build_window_widget(next_id, next_app_instance_id, content, next_create_widgets, next_user_data);
        if (new_widget == nullptr) {
            // The build is canceled when LVGL stopped before it ran. The window has no widget then, and the next
            // window_manager_start() builds it again.
            LOG_E(TAG, "Building the window that resurfaced failed");
        } else {
            mutex_lock(&s.mutex);
            const bool still_topmost = !s.windows.empty() && s.windows.back().id == next_id && s.top_widget == nullptr;
            if (still_topmost) {
                s.top_widget = new_widget;
                new_widget = nullptr; // consumed
            }
            mutex_unlock(&s.mutex);

            delete_widget(new_widget, next_app_instance_id, next_destroy_widgets, next_user_data);
        }
    }

    dialog_finish_remove_for_app(removed_app_instance_id);

    mutex_unlock(&s.lifecycle_mutex);

    if (removed_events != nullptr) {
        event_unsubscribe(removed_events);
    }
    emit_event(was_topmost ? id : 0, WINDOW_EVENT_HIDDEN);
    emit_event(next_id, WINDOW_EVENT_SHOWN);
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
    lv_obj_t* root = !s.windows.empty() && s.windows.back().id == id ? s.top_widget : nullptr;
    const bool is_new = root != nullptr && s.built_id != id;
    if (is_new) {
        s.built_id = id;
    }
    mutex_unlock(&s.mutex);

    if (root == nullptr) {
        lvgl_unlock();
        return false;
    }

    check(current_access.window == 0);
    current_access = { id, lv_group_get_default(), is_new };
    // Windows belong to the app layer, also while the overlay is the active layer
    lv_group_set_default(lvgl_keyboard_get_app_group());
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
    const bool found = !s.windows.empty();
    if (found) {
        *out_app_instance_id = s.windows.back().app_instance_id;
    }
    mutex_unlock(&s.mutex);
    return found ? ERROR_NONE : ERROR_NOT_FOUND;
}

WindowState window_manager_get_state(WindowId id) {
    auto& s = state();
    mutex_lock(&s.mutex);
    const bool has_widgets = !s.windows.empty() && s.windows.back().id == id && s.built_id == id;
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
    bool is_top = !s.windows.empty() && s.windows.back().id == id;
    if (!is_top) {
        mutex_unlock(&s.mutex);
        vSemaphoreDelete(signal->semaphore);
        delete signal;
        return WINDOW_STATE_REVOKED;
    }
    // At most one concurrent awaiter per window; see this function's @warning.
    check(s.windows.back().waiting_signal == nullptr);
    s.windows.back().waiting_signal = signal;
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
