// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <app/instance.h>
#include <lvgl.h>
#include <lvgl_window_manager/window_manager.h>
#include <tactility/Memory.hpp>
#include <tactility/error.h>

#include <memory>

/**
 * A dialog that builds its own widgets. It behaves like the other dialogs: one at a time, over the window of the app,
 * with its own focus group and task.
 */
class DialogContent {
public:
    virtual ~DialogContent() = default;

    /**
     * Builds the widgets in a card, which is a flex column. Called on the dialog task with the LVGL lock held.
     * @param[in] handle for dialog_content_post_work() and dialog_content_close_locked()
     * @param[in] group the focus group of the dialog
     */
    virtual void build(void* handle, lv_obj_t* card, lv_group_t* group) = 0;

    /** The dialog closed: forget the widgets, which are deleted next. Called with the LVGL lock held. */
    virtual void detach() = 0;

    /** Runs on the dialog task without the LVGL lock after dialog_content_post_work(), e.g. to access files */
    virtual void work() = 0;

    /** Runs on the dialog task after the widgets were deleted: waits for what could still use the content */
    virtual void release() = 0;

    /** Reports the result. Not called when the window of the app is removed. */
    virtual void deliver(bool confirmed) = 0;
};

/** For content that was created with tt::newObject() */
struct DialogContentDeleter {
    void operator()(DialogContent* content) const { tt::deleteObject(content); }
};

using DialogContentPtr = std::unique_ptr<DialogContent, DialogContentDeleter>;

/** Shows a dialog with the content, which is freed when the dialog is gone or on failure. Errors like the other dialogs. */
error_t dialog_start_content(AppInstanceId app_instance_id, DialogContentPtr content);

/** Makes the dialog task call DialogContent::work() */
void dialog_content_post_work(void* handle);

/** @warning Caller must hold the LVGL lock */
void dialog_content_close_locked(void* handle, bool confirmed);

/**
 * Lets the Escape key close the dialog while the object is focused. The objects that are in the focus group when
 * DialogContent::build() returns get this already, so it is for objects that join the group later.
 * @warning Caller must hold the LVGL lock
 */
void dialog_content_watch_keys_locked(void* handle, lv_obj_t* obj);

/**
 * @param[in] app_instance_id the app
 * @return the widget of the window of the app, or NULL when the app has no window that is shown
 * @warning Caller must hold the LVGL lock
 */
lv_obj_t* window_manager_get_app_widget_locked(AppInstanceId app_instance_id);

/**
 * @return the window that the widget is in, or 0. Finds nothing while window_manager_create() builds the window.
 * @warning Caller must hold the LVGL lock
 */
WindowId window_manager_find_window_locked(const lv_obj_t* obj);

struct SystemBarsPage;

/** @return what the window that has the widget shows in the page bar, or NULL. Caller must hold the LVGL lock. */
SystemBarsPage* window_manager_find_page_locked(const lv_obj_t* obj);

/** Puts the window that has the widget on top in stacked mode, and gives it the focus. Caller must hold the LVGL lock. */
void window_manager_raise_locked(lv_obj_t* obj);

/** The app moves its window with the widget, so the window needs no title bar and doesn't start maximized. Caller must hold the LVGL lock. */
void window_manager_use_header_locked(const lv_obj_t* obj);

/** @return whether the window that has the widget fills the whole area in stacked mode. Caller must hold the LVGL lock. */
bool window_manager_is_maximized_locked(const lv_obj_t* obj);

/** Maximizes the window that has the widget, or restores its size. Caller must hold the LVGL lock. */
void window_manager_toggle_maximized_locked(const lv_obj_t* obj);

/** Creates the header of a window whose app has none, with the buttons of its page. Caller must hold the LVGL lock. */
lv_obj_t* window_manager_title_bar_create(lv_obj_t* parent, AppInstanceId app_instance_id, SystemBarsPage* page);

/** Resizes a window when its edges are dragged. Caller must hold the LVGL lock. */
void window_manager_resize_add(lv_obj_t* window);

/** @return the window that has the widget, or NULL when it can't be moved. Caller must hold the LVGL lock. */
lv_obj_t* window_manager_find_movable_locked(const lv_obj_t* obj);

/** Moves what window_manager_find_movable_locked() returned, as far as it stays in view. Caller must hold the LVGL lock. */
void window_manager_move_locked(lv_obj_t* widget, int32_t x, int32_t y);

/** Changes the place and size of what window_manager_find_movable_locked() returned, relative to the area for windows. Caller must hold the LVGL lock. */
void window_manager_resize_locked(lv_obj_t* widget, const lv_area_t* area);

/**
 * @return the container that the windows are placed in, which is the area that an app can use, or NULL when the window manager isn't started
 * @warning Caller must hold the LVGL lock
 */
lv_obj_t* window_manager_get_content_widget_locked();

/**
 * Begins removing a window of the app: marks its active dialogs as canceled and prevents new
 * dialogs from being accepted until the removal is finished.
 */
void dialog_cancel_for_app(AppInstanceId app_instance_id);

/**
 * Re-enables dialogs for an app that is creating a window, unless one of its removals is still
 * active.
 */
void dialog_allow_for_app(AppInstanceId app_instance_id);

/** Returns whether the app's dialogs are currently canceled. */
bool dialog_is_app_canceled(AppInstanceId app_instance_id);

/**
 * Finishes one removal and re-enables dialogs when no other removal is active.
 */
void dialog_finish_remove_for_app(AppInstanceId app_instance_id);

/**
 * Waits up to the drain timeout for the app's dialog tasks to finish. Returns false on timeout;
 * callers that require callback-context safety must retry until it returns true. Call without
 * holding the LVGL or lifecycle locks.
 */
bool dialog_wait_for_app(AppInstanceId app_instance_id);

/** Frees the tasks of dialogs that have finished */
void dialog_reap_tasks();

/**
 * @return the focus group of the dialog that is shown, or NULL
 * @warning Caller must hold the LVGL lock
 */
lv_group_t* dialog_get_group_locked();
