// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <app/instance.h>

#include <lvgl.h>

#include <tactility/error.h>
#include <tactility/event.h>
#include <tactility/freertos/freertos.h>

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef uint32_t WindowId;

enum WindowMode {
    /** Only the topmost window is shown. It fills the area between the system bars. */
    WINDOW_MODE_SINGLE,
    /**
     * All windows that aren't minimized are shown, from bottom to top. The user moves a window by its toolbar, resizes
     * it by its edges and maximizes it with a button. Windows with a toolbar of window_manager_toolbar_create() or a
     * header of window_manager_set_header() start smaller than the area, unless window_manager_set_open_maximized() is
     * set. The other ones get a title bar and start maximized.
     * Pressing a window puts it on top, which gives it the focus.
     */
    WINDOW_MODE_STACKED,
};

enum WindowState {
    /** id is shown and has live widgets, or they are being built. */
    WINDOW_STATE_GRANTED,
    /** id has no widgets - either it's buried under a newer window (it may resurface and get
     * rebuilt if everything above it is removed), it's minimized, its widgets weren't built yet since it was shown,
     * or it no longer exists at all (removed). */
    WINDOW_STATE_REVOKED,
};

/**
 * Called once by window_manager_start(), given the real root widget (a raw, full-size
 * container created directly under the default display's active screen). May add extra chrome
 * (e.g. a statusbar) as children of @a root_widget.
 * @param[in] root_widget the real root widget; owned by this module, deleted automatically
 * (along with everything added under it) by window_manager_stop()
 * @return the widget windows should actually be placed into - @a root_widget itself, or a
 * child of it. Returning NULL falls back to @a root_widget.
 * @warning Called on the LVGL task with the LVGL lock already held.
 * @warning Also called with window-manager's internal lifecycle_mutex held (non-recursive) -
 * do NOT call window_manager_start()/window_manager_stop()/window_manager_create()/
 * window_manager_remove() or any other window-manager API from this callback, that would
 * deadlock.
 */
typedef lv_obj_t* (*WindowManagerScreenInitFn)(lv_obj_t* root_widget);

/**
 * Configures the screen-init callback window_manager_start() invokes to build the root/content
 * widgets. Pass NULL to restore the default (no chrome - the raw root widget is used directly).
 * @warning Must be called before window_manager_start(); has no effect once already started.
 */
void window_manager_configure(WindowManagerScreenInitFn screen_init);

/**
 * Creates the root widget (under the default display's active screen) and, via the configured
 * screen-init callback, whatever chrome/content widget it wants around it. Idempotent - a
 * second call while already started is a no-op.
 * @retval ERROR_RESOURCE no default display is active (lv_screen_active() returned NULL)
 * @retval ERROR_NONE on success (including if already started)
 */
error_t window_manager_start(void);

/**
 * Deletes the root widget created by window_manager_start() (and everything under it - any
 * chrome plus whatever the topmost window had drawn), removing it from the display, and drops
 * every tracked window. Idempotent - a second call while already stopped is a no-op.
 */
error_t window_manager_stop(void);

/**
 * Changes how the windows are shown, which is WINDOW_MODE_SINGLE at first. The apps build their windows again.
 * @warning Don't call it with the LVGL lock held, such as from an LVGL event callback.
 * @retval ERROR_NONE on success, also when the window manager isn't started
 * @retval ERROR_RESOURCE the mode changed, but not all windows could be shown
 */
error_t window_manager_set_mode(enum WindowMode mode);

enum WindowMode window_manager_get_mode(void);

/**
 * Sets whether all windows start maximized in WINDOW_MODE_STACKED, which is false at first.
 * Windows that are open already keep their size.
 */
void window_manager_set_open_maximized(bool maximized);

/**
 * Called to populate a window's widgets: once by window_manager_create() when the window is
 * first created, and again later by window_manager_remove() if this window resurfaces as the
 * new topmost after whatever was above it is removed. Only the current topmost window ever has
 * live widgets - everything below it in the stack exists as tracked state only.
 * @param[in] root a fresh, full-size container created directly under the content widget for
 * this window; deleted automatically once this window stops being topmost
 * @param[in] user_data whatever was passed to window_manager_create() for this window
 * @warning Called on the LVGL task with the LVGL lock already held.
 * @warning May run on a different kernel thread than the one that called window_manager_create()
 * for this window - the rebuild-on-remove path runs on whichever thread called
 * window_manager_remove() for the window that used to be on top (e.g. a dialog's own thread as
 * it closes). Do NOT rely on thread_local state set by this window's own app thread; use
 * @a user_data instead.
 * @warning Also called with window-manager's internal lifecycle_mutex held (non-recursive) -
 * do NOT call window_manager_start()/window_manager_stop()/window_manager_create()/
 * window_manager_remove() or any other window-manager API from this callback, that would
 * deadlock.
 */
typedef void (*WindowCreateWidgetsFn)(lv_obj_t* root, void* user_data);

/**
 * Called whenever this window's live widgets are about to be deleted while the window record
 * itself survives - i.e. its owning app is still running and may see this window resurface
 * later.
 * Always paired 1:1 with a prior @a create_widgets call that actually ran.
 * Never called for a window whose widgets were never built.
 * @param[in] user_data whatever was passed to window_manager_create_ext() for this window
 * @warning Called on the LVGL task with the LVGL lock already held (same as
 * WindowCreateWidgetsFn) - do NOT call window_manager_start()/stop()/create()/create_ext()/
 * remove() from this callback, that would deadlock.
 * @warning Do NOT acquire any other lock from this callback either. It runs while a thread
 * elsewhere may already be holding that lock and blocked waiting for the LVGL lock this
 * callback is running under - acquiring it here would deadlock against that thread. Only touch
 * memory that needs no other synchronization, e.g. null out this window's own cached
 * lv_obj_t* pointers (they're only ever otherwise touched under the LVGL lock anyway) so a
 * stale update arriving after this call can detect the window is gone instead of using freed
 * widgets.
 */
typedef void (*WindowDestroyWidgetsFn)(void* user_data);

/**
 * @deprecated Use window_manager_open() and build the widgets on the app's own task.
 *
 * Creates a new window on top of the stack (last created = topmost). Deletes the previously
 * topmost window's widgets (if any) and builds this window's widgets immediately via
 * @a create_widgets - only the topmost window ever has live widgets.
 * @param[in] app_instance_id the application instance this window belongs to, should not be 0
 * @param[in] user_data opaque; passed back to @a create_widgets on every call, including a
 * later rebuild triggered by window_manager_remove() - see its @warning about which thread that
 * can run on. Typically the calling app's own Context*.
 * @return the new window's id, or 0 if window_manager_start() hasn't been called
 */
[[deprecated("Use window_manager_open()")]]
WindowId window_manager_create(AppInstanceId app_instance_id, WindowCreateWidgetsFn create_widgets, void* user_data);

/**
 * @deprecated Use window_manager_open() and build the widgets on the app's own task.
 *
 * Same as window_manager_create(), but also registers @a destroy_widgets - see its docs.
 * @param[in] destroy_widgets may be NULL to opt out (equivalent to window_manager_create())
 */
[[deprecated("Use window_manager_open()")]]
WindowId window_manager_create_ext(AppInstanceId app_instance_id, WindowCreateWidgetsFn create_widgets, WindowDestroyWidgetsFn destroy_widgets, void* user_data);

/** @deprecated Use window_manager_close(), which does the same. */
[[deprecated("Use window_manager_close()")]]
void window_manager_remove(WindowId id);

enum WindowEventType {
    /** The window is shown: it became the topmost one, or it isn't minimized in stacked mode. It has no widgets yet, or was built already by window_manager_create(). */
    WINDOW_EVENT_SHOWN,
    /** The window isn't shown anymore: another one covers it in single mode, it was minimized, or it was removed. Its widgets are deleted. */
    WINDOW_EVENT_HIDDEN,
};

struct WindowEvent {
    enum WindowEventType type;
    WindowId window;
};

/**
 * The events of all windows, with a WindowEvent as data. Their source is the WindowId as a pointer.
 * Apps get the events of their own window from window_manager_open().
 */
struct EventChannel* window_event_channel(void);

/** What window_manager_begin() gives access to. Only valid until window_manager_end(). */
struct WindowContent {
    /** A container without padding that fills the window. Take the size of the app from it instead of from the display, as it can change. */
    lv_obj_t* root;
    /** True the first time after the window was shown: the container is empty and must be filled */
    bool is_new;
};

/**
 * Creates a window on top of the others, whose widgets the app builds on its own task.
 * Whenever @a event_group is signaled, the app calls window_manager_begin(). When that returns true, it builds the
 * widgets if they're new, updates them, and calls window_manager_end().
 * The display keeps its old contents until the first window_manager_end(), for at most 200 ms.
 * @param[in] app_instance_id the app that the window belongs to
 * @param[in] event_group signaled when the window is shown or hidden, starting with the first time that it's shown.
 * It must outlive the window.
 * @param[out] out_window the window, which is closed with window_manager_close()
 * @param[out] out_events a queue that keeps the latest WindowEvent, or NULL when not needed. The window owns it.
 * Reading it isn't needed, as window_manager_begin() has the current state.
 * @warning Don't call it with the LVGL lock held, such as from an LVGL event callback.
 * @retval ERROR_NONE on success
 * @retval ERROR_INVALID_ARGUMENT @a app_instance_id is 0
 * @retval ERROR_INVALID_STATE the window manager isn't started
 * @retval ERROR_RESOURCE @a event_group has no free bit
 * @retval ERROR_OUT_OF_MEMORY the subscription couldn't be allocated
 */
error_t window_manager_open(AppInstanceId app_instance_id, struct TaskEventGroup* event_group, WindowId* out_window, struct EventSubscription** out_events);

/**
 * Starts working with the widgets of a window, which exist until window_manager_end(). Takes the LVGL lock.
 * exit() and abort() end only the app here.
 * @param[in] id the window
 * @param[out] out_content the contents of the window
 * @return false when the window isn't shown, in which case the lock isn't held and window_manager_end() must not be called
 */
bool window_manager_begin(WindowId id, struct WindowContent* out_content);

/** Ends what a successful window_manager_begin() started, on the same task */
void window_manager_end(WindowId id);

/**
 * Closes a window, wherever it is in the stack, and frees its event queue. If it was the topmost one, its widgets are
 * deleted and the window below it is shown. Waits until a running result function of a dialog of the app has returned,
 * so the app can free the state that the function uses.
 * @warning Don't call it from a result function of a dialog of the app, or while holding a lock that one needs.
 * @warning Don't call it between window_manager_begin() and window_manager_end().
 */
void window_manager_close(WindowId id);

/**
 * Minimizes a window: its widgets are deleted, and the window below it is shown. The app keeps running and gets the
 * same events as when its window is covered. The window only comes back with window_manager_show().
 * @param[in] id the window
 * @warning Don't call it with the LVGL lock held, such as from an LVGL event callback.
 * @retval ERROR_NONE on success, also when it was minimized already
 * @retval ERROR_NOT_FOUND the window doesn't exist
 * @retval ERROR_INVALID_STATE all other windows are minimized, or the window manager isn't started
 * @retval ERROR_RESOURCE it was minimized, but the window below it couldn't be shown
 */
error_t window_manager_minimize(WindowId id);

/**
 * Puts a window that is minimized or covered on top of the others.
 * @param[in] id the window
 * @warning Don't call it with the LVGL lock held, such as from an LVGL event callback.
 * @retval ERROR_NONE on success, also when it was the topmost window already
 * @retval ERROR_NOT_FOUND the window doesn't exist
 * @retval ERROR_INVALID_STATE the window manager isn't started
 * @retval ERROR_RESOURCE it is the topmost window now, but it couldn't be shown
 */
error_t window_manager_show(WindowId id);

/**
 * Opens an app for the user, e.g. from a launcher. When the app has APP_MANIFEST_FLAG_SINGLE_INSTANCE and it is running,
 * its window is put on top. Otherwise a new instance starts.
 * @param[in] app_id the manifest id of the app
 * @warning Starting an app can load it from a file, so don't call it on the LVGL thread for apps that can be installed.
 * @retval ERROR_NONE on success, also when the running app has no window yet. The window is shown later, on another task.
 * @retval ERROR_NOT_FOUND no app with this id is registered
 */
error_t window_manager_start_app(const char* app_id);

struct WindowInfo {
    WindowId id;
    AppInstanceId app_instance_id;
    bool minimized;
};

/**
 * Lists the windows from bottom to top. The topmost window is the last one that isn't minimized.
 * @param[out] out_windows can be NULL when @a capacity is 0
 * @param[in] capacity the size of @a out_windows. Windows that don't fit are left out.
 * @return the number of windows, which can be more than @a capacity
 */
size_t window_manager_get_windows(struct WindowInfo* out_windows, size_t capacity);

/**
 * Finds the app of the topmost window. Apps without a window, such as shell commands, are never the topmost app.
 * Use app_manager_get_app_id() (app/manager.h) to get its manifest id.
 * @param[out] out_app_instance_id untouched on failure
 * @retval ERROR_NOT_FOUND there is no window
 * @retval ERROR_NONE on success
 */
error_t window_manager_get_topmost_app(AppInstanceId* out_app_instance_id);

/**
 * Creates a toolbar with a close button that sends a close event to an app.
 * In WINDOW_MODE_STACKED it has a button that maximizes the window, and dragging the toolbar moves the window.
 * Change what the close button does with lvgl_toolbar_set_nav_action() (lvgl/widgets/toolbar.h), which also has the
 * functions for the title and the actions.
 * @param[in] parent the parent object for the new toolbar
 * @param[in] app_instance_id the app that the close button closes
 * @param[in] title the toolbar title
 * @return the created toolbar
 * @warning The LVGL lock must be held. May be called from WindowCreateWidgetsFn.
 */
lv_obj_t* window_manager_toolbar_create(lv_obj_t* parent, AppInstanceId app_instance_id, const char* title);

/**
 * Gives a header that an app uses instead of window_manager_toolbar_create() the same functions in
 * WINDOW_MODE_STACKED: a button after its close button that maximizes the window, and dragging the header moves the window.
 * @param[in] header has the close button and all other widgets of the header already
 * @param[in] close_button an icon button in the header, in a container that lays out its children in a row
 * @warning The LVGL lock must be held
 */
void window_manager_set_header(lv_obj_t* header, lv_obj_t* close_button);

/** @return the current state of @a id; WINDOW_STATE_REVOKED if @a id is buried, not built yet or doesn't exist. */
enum WindowState window_manager_get_state(WindowId id);

/**
 * Blocks the calling task until @a id's state changes away from WINDOW_STATE_GRANTED, or
 * @a timeout elapses. Returns immediately with WINDOW_STATE_REVOKED if @a id isn't currently
 * topmost (nothing to wait for).
 * @warning At most one task may have an outstanding await() call per window at a time (each
 * window tracks a single waiter). A second concurrent call for the same @a id asserts. Calls
 * for different windows (e.g. from different app tasks in a stacked window manager) don't
 * conflict with each other.
 * @return the state after waking (or immediately, if there was nothing to wait for)
 */
enum WindowState window_manager_await_state_change(WindowId id, TickType_t timeout);

/**
 * Windows live in layers. Only the active layer receives input: its widgets form the group that
 * keypad indevs are attached to, and a shown overlay covers the app layer for pointer input.
 */
enum WindowLayer {
    /** The chrome created by the screen-init callback and the app windows. */
    WINDOW_LAYER_APP,
    /** A single overlay on top of the app layer. */
    WINDOW_LAYER_OVERLAY,
};

/**
 * Shows an overlay on top of the app layer and makes it the active layer. A shown overlay is
 * replaced. The overlay is a full-size backdrop: clicking the backdrop itself (outside of the
 * widgets created by @a create_widgets) or pressing ESC on a focused overlay widget hides it.
 * App windows that are created or rebuilt while the overlay is shown stay in the app layer.
 * When a pointer device exists, the widget that is focused first doesn't show as selected.
 * @param[in] create_widgets called once to populate the backdrop, with the LVGL lock held
 * @param[in] destroy_widgets may be NULL, called once when the overlay is hidden, with the LVGL
 * lock held
 * @param[in] user_data passed to both callbacks
 * @warning Only uses the LVGL lock, so it may be called from LVGL event callbacks.
 * @retval ERROR_INVALID_STATE the window manager isn't started
 * @retval ERROR_NONE on success
 */
error_t window_manager_overlay_show(WindowCreateWidgetsFn create_widgets, WindowDestroyWidgetsFn destroy_widgets, void* user_data);

/**
 * Hides the overlay, if any, and makes the app layer the active layer.
 * @warning Only uses the LVGL lock, so it may be called from LVGL event callbacks, including
 * the events of the overlay's own widgets.
 */
void window_manager_overlay_hide(void);

/** @return the layer that currently receives input */
enum WindowLayer window_manager_get_active_layer(void);

#ifdef __cplusplus
}
#endif
