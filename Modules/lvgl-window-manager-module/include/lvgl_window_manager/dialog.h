// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <app/instance.h>
#include <tactility/error.h>

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * The result of a dialog that was closed without pressing one of its buttons: a click outside of the dialog, the Escape key,
 * or the window of the app that was buried.
 */
#define WINDOW_DIALOG_DISMISSED (-1)

/**
 * @param[in] button_index the index of the pressed button, or WINDOW_DIALOG_DISMISSED
 * @param[in] user_data the value that was passed when the dialog was shown
 */
typedef void (*WindowAlertDialogResultFn)(int32_t button_index, void* user_data);

/**
 * @param[in] confirmed true when OK was pressed, or Enter was pressed in the text field
 * @param[in] text the entered text, valid during the call. An empty string when the dialog wasn't confirmed.
 * @param[in] user_data the value that was passed when the dialog was shown
 */
typedef void (*WindowInputDialogResultFn)(bool confirmed, const char* text, void* user_data);

/**
 * @param[in] item_index the index of the selected item, or WINDOW_DIALOG_DISMISSED
 * @param[in] user_data the value that was passed when the dialog was shown
 */
typedef void (*WindowSelectionDialogResultFn)(int32_t item_index, void* user_data);

/**
 * @param[in] paths the picked paths, valid during the call. NULL when the dialog was dismissed.
 * @param[in] path_count the number of paths, 0 when the dialog was dismissed
 * @param[in] user_data the value that was passed when the dialog was shown
 */
typedef void (*WindowFileDialogResultFn)(const char* const* paths, uint32_t path_count, void* user_data);

/**
 * @param[in] emoji the picked emoji as UTF-8, valid during the call. NULL when the dialog was dismissed.
 * @param[in] user_data the value that was passed when the dialog was shown
 */
typedef void (*WindowEmojiDialogResultFn)(const char* emoji, void* user_data);

/** How a colour dialog was closed */
typedef enum {
    /** A click outside of the dialog, the close button, the Escape key, or the window of the app that was buried */
    WINDOW_COLOR_DIALOG_DISMISSED,
    /** OK was pressed */
    WINDOW_COLOR_DIALOG_PICKED,
    /** The Default button was pressed */
    WINDOW_COLOR_DIALOG_DEFAULT,
} WindowColorDialogResult;

/**
 * @param[in] result how the dialog was closed
 * @param[in] color the picked colour as 0xRRGGBB. Only meaningful for WINDOW_COLOR_DIALOG_PICKED.
 * @param[in] user_data the value that was passed when the dialog was shown
 */
typedef void (*WindowColorDialogResultFn)(WindowColorDialogResult result, uint32_t color, void* user_data);

/** The options of window_manager_color_dialog() */
struct WindowColorDialogOptions {
    /** The title, e.g. what the colour is for */
    const char* title;
    /** The colour that is selected when the dialog opens, as 0xRRGGBB */
    uint32_t color;
    /** Shows a Default button, e.g. to go back to the colour of the theme */
    bool show_default_button;
};

/** Identifies a progress dialog. 0 is never a valid id. */
typedef uint32_t WindowProgressDialogId;

/**
 * @param[in] id the dialog that was canceled, which tells it apart from a dialog that was shown after it
 * @param[in] user_data the value that was passed when the dialog was shown
 */
typedef void (*WindowProgressDialogCancelFn)(WindowProgressDialogId id, void* user_data);

/** Allows picking a path that doesn't exist yet, for "save as" flows */
#define WINDOW_FILE_DIALOG_NEW_FILE (1U << 0)
/** Allows picking a folder: the folder that is shown */
#define WINDOW_FILE_DIALOG_FOLDER (1U << 1)
/** Doesn't allow picking files */
#define WINDOW_FILE_DIALOG_NO_FILES (1U << 2)
/** Allows picking more than one file */
#define WINDOW_FILE_DIALOG_MULTIPLE (1U << 3)

/** A zeroed struct picks one existing file, starting at the root of the data */
struct WindowFileDialogOptions {
    /** WINDOW_FILE_DIALOG_* */
    uint32_t flags;
    /** The directory that is shown first, or NULL for the root of the data */
    const char* path;
    /** The text that the name field starts with, or NULL. Only used with WINDOW_FILE_DIALOG_NEW_FILE. */
    const char* name;
    /** The allowed file extensions, with or without leading dot, case-insensitive */
    const char* const* extensions;
    /** The number of extensions. 0 allows every file. */
    uint32_t extension_count;
};

/*
 * Dialogs are modals over the root container of an app. They have their own focus group while they are shown,
 * so the keyboard and encoder can't reach the widgets of the app, and a pointer can't reach them through the dimmed backdrop.
 * The widgets of the app stay as they are: unlike a window, a dialog doesn't bury the window of the app.
 *
 * Only one dialog is shown at a time. A dialog is closed when a button is pressed, when the backdrop is clicked, when Escape is
 * pressed, or when the window of the app stops being topmost.
 *
 * Every dialog runs on a task of its own. The result function is called on that task, after the dialog is gone and the keyboard
 * focus is back with the app. The LVGL lock isn't held then, so the function may take it, show another dialog, or do slow work.
 * When a window of the app is removed, a result function that hasn't started is suppressed; if it is already running,
 * window_manager_remove() waits for it to return before the app can release its callback context.
 * @warning A result function must not synchronously call window_manager_remove() for a window of its app, because removal
 * waits for the result function to finish. Do not hold locks needed by the result function while removing the window.
 */

/**
 * Shows a dialog with a title, a message and buttons.
 * Doesn't block, so it can be called from any task, including LVGL event callbacks.
 * @param[in] app_instance_id the app that the dialog is shown over. It must have a window that is topmost.
 * @param[in] title the title. It is copied.
 * @param[in] message the message, which scrolls when it doesn't fit. It is copied.
 * @param[in] button_labels the texts of the buttons. They are copied.
 * @param[in] button_count the number of buttons, at least 1
 * @param[in] on_result called when the dialog is closed. May be NULL.
 * @param[in] user_data passed to @a on_result
 * @retval ERROR_NONE the dialog is being shown
 * @retval ERROR_INVALID_ARGUMENT no buttons or a missing text
 * @retval ERROR_INVALID_STATE the app has no topmost window
 * @retval ERROR_RESOURCE_BUSY a dialog is already shown
 * @retval ERROR_OUT_OF_MEMORY there is no memory for the dialog or its task
 */
error_t window_manager_alert_dialog(
    AppInstanceId app_instance_id,
    const char* title,
    const char* message,
    const char* const* button_labels,
    uint32_t button_count,
    WindowAlertDialogResultFn on_result,
    void* user_data
);

/**
 * Shows a dialog with a title, a message, a text field and the buttons OK and Cancel.
 * Pressing Enter in the text field acts as OK. Doesn't block, so it can be called from any task, including LVGL event callbacks.
 * @param[in] app_instance_id the app that the dialog is shown over. It must have a window that is topmost.
 * @param[in] title the title. It is copied.
 * @param[in] message the message. It is copied.
 * @param[in] prefilled the text that the field starts with, or NULL. It is copied.
 * @param[in] ok_label the text of the OK button. It is copied.
 * @param[in] cancel_label the text of the Cancel button. It is copied.
 * @param[in] on_result called when the dialog is closed. May be NULL.
 * @param[in] user_data passed to @a on_result
 * @retval ERROR_NONE the dialog is being shown
 * @retval ERROR_INVALID_ARGUMENT a missing text
 * @retval ERROR_INVALID_STATE the app has no topmost window
 * @retval ERROR_RESOURCE_BUSY a dialog is already shown
 * @retval ERROR_OUT_OF_MEMORY there is no memory for the dialog or its task
 */
error_t window_manager_input_dialog(
    AppInstanceId app_instance_id,
    const char* title,
    const char* message,
    const char* prefilled,
    const char* ok_label,
    const char* cancel_label,
    WindowInputDialogResultFn on_result,
    void* user_data
);

/**
 * Shows a dialog with a title and a list of items to choose from.
 * With one item, nothing is shown and the result is that item. Doesn't block, so it can be called from any task, including LVGL event callbacks.
 * @param[in] app_instance_id the app that the dialog is shown over. It must have a window that is topmost.
 * @param[in] title the title. It is copied.
 * @param[in] items the texts of the items. They are copied.
 * @param[in] item_count the number of items, at least 1
 * @param[in] on_result called when the dialog is closed. May be NULL.
 * @param[in] user_data passed to @a on_result
 * @retval ERROR_NONE the dialog is being shown
 * @retval ERROR_INVALID_ARGUMENT no items or a missing text
 * @retval ERROR_INVALID_STATE the app has no topmost window
 * @retval ERROR_RESOURCE_BUSY a dialog is already shown
 * @retval ERROR_OUT_OF_MEMORY there is no memory for the dialog or its task
 */
error_t window_manager_selection_dialog(
    AppInstanceId app_instance_id,
    const char* title,
    const char* const* items,
    uint32_t item_count,
    WindowSelectionDialogResultFn on_result,
    void* user_data
);

/**
 * Shows a dialog with a title and a list of items to choose from, each with an optional icon in front of its text.
 * Behaves like window_manager_selection_dialog().
 * @param[in] icons a glyph of the shared icon font per item (LVGL_ICON_SHARED_* from <lvgl/icons/shared.h>), or NULL for no icon.
 * The array may be NULL for no icons at all. They are copied.
 */
error_t window_manager_selection_dialog_with_icons(
    AppInstanceId app_instance_id,
    const char* title,
    const char* const* items,
    const char* const* icons,
    uint32_t item_count,
    WindowSelectionDialogResultFn on_result,
    void* user_data
);

/**
 * Shows a dialog to pick files or folders, or to name a new file.
 * While it is shown, it uses the page buttons of the system bars.
 * Doesn't block, so it can be called from any task, including LVGL event callbacks.
 * @param[in] app_instance_id the app that the dialog is shown over. It must have a window that is topmost.
 * @param[in] options what can be picked, or NULL for one existing file. It is copied.
 * @param[in] on_result called when the dialog is closed. May be NULL.
 * @param[in] user_data passed to @a on_result
 * @retval ERROR_NONE the dialog is being shown
 * @retval ERROR_INVALID_ARGUMENT no app or a missing extension
 * @retval ERROR_INVALID_STATE the app has no topmost window
 * @retval ERROR_RESOURCE_BUSY a dialog is already shown
 * @retval ERROR_OUT_OF_MEMORY there is no memory for the dialog or its task
 */
error_t window_manager_file_dialog(
    AppInstanceId app_instance_id,
    const struct WindowFileDialogOptions* options,
    WindowFileDialogResultFn on_result,
    void* user_data
);

/**
 * Shows a dialog to pick one of the emojis of lvgl_emoji_codepoints (<lvgl/emoji.h>).
 * Doesn't block, so it can be called from any task, including LVGL event callbacks.
 * @param[in] app_instance_id the app that the dialog is shown over. It must have a window that is topmost.
 * @param[in] on_result called when the dialog is closed. May be NULL.
 * @param[in] user_data passed to @a on_result
 * @retval ERROR_NONE the dialog is being shown
 * @retval ERROR_INVALID_ARGUMENT no app
 * @retval ERROR_INVALID_STATE the app has no topmost window
 * @retval ERROR_RESOURCE_BUSY a dialog is already shown
 * @retval ERROR_OUT_OF_MEMORY there is no memory for the dialog or its task
 */
error_t window_manager_emoji_dialog(AppInstanceId app_instance_id, WindowEmojiDialogResultFn on_result, void* user_data);

/**
 * Shows a dialog to pick a colour: from a palette, or with hue, saturation and brightness, or as RGB hex text.
 * The dialog is only as large as its content, and scrolls on displays that are smaller.
 * Doesn't block, so it can be called from any task, including LVGL event callbacks.
 * @param[in] app_instance_id the app that the dialog is shown over. It must have a window that is topmost.
 * @param[in] options the title and the colour to start with. They are copied.
 * @param[in] on_result called when the dialog is closed. May be NULL.
 * @param[in] user_data passed to @a on_result
 * @retval ERROR_NONE the dialog is being shown
 * @retval ERROR_INVALID_ARGUMENT no app, no options or no title
 * @retval ERROR_INVALID_STATE the app has no topmost window
 * @retval ERROR_RESOURCE_BUSY a dialog is already shown
 * @retval ERROR_OUT_OF_MEMORY there is no memory for the dialog or its task
 */
error_t window_manager_color_dialog(
    AppInstanceId app_instance_id,
    const struct WindowColorDialogOptions* options,
    WindowColorDialogResultFn on_result,
    void* user_data
);

/**
 * Shows a dialog with a title, a spinner, an optional progress bar and an optional cancel button, for work that the app does
 * meanwhile. The app updates it with window_manager_progress_dialog_set_*() and closes it with
 * window_manager_progress_dialog_close() when the work is done. Clicking the backdrop doesn't close it.
 * The calls with the id do nothing once the dialog is gone, so the app doesn't have to track whether it still is shown.
 * Doesn't block, so it can be called from any task, including LVGL event callbacks.
 * @param[in] app_instance_id the app that the dialog is shown over. It must have a window that is topmost.
 * @param[in] title the title, e.g. what is being done. It is copied.
 * @param[in] cancel_label the text of the cancel button, or NULL for none. It is copied.
 * @param[in] on_cancel called when the cancel button or the Escape key was pressed, after the dialog is gone. Not called when
 * the app closes the dialog or its window stops being topmost. May be NULL.
 * @param[in] user_data passed to @a on_cancel
 * @param[out] out_id the id of the dialog
 * @retval ERROR_NONE the dialog is being shown
 * @retval ERROR_INVALID_ARGUMENT no app or a missing text
 * @retval ERROR_INVALID_STATE the app has no topmost window
 * @retval ERROR_RESOURCE_BUSY a dialog is already shown
 * @retval ERROR_OUT_OF_MEMORY there is no memory for the dialog or its task
 */
error_t window_manager_progress_dialog(
    AppInstanceId app_instance_id,
    const char* title,
    const char* cancel_label,
    WindowProgressDialogCancelFn on_cancel,
    void* user_data,
    WindowProgressDialogId* out_id
);

/**
 * Sets the progress of a progress dialog.
 * @param[in] id the dialog
 * @param[in] percent the progress from 0 to 100, or a negative value to hide the progress bar, which is how the dialog starts
 * @warning Only uses the LVGL lock, so it can be called from LVGL event callbacks.
 */
void window_manager_progress_dialog_set_progress(WindowProgressDialogId id, int32_t percent);

/**
 * Sets the title of a progress dialog, e.g. when the work moves to its next step.
 * @param[in] id the dialog
 * @param[in] title the title. It is copied.
 * @warning Only uses the LVGL lock, so it can be called from LVGL event callbacks.
 */
void window_manager_progress_dialog_set_title(WindowProgressDialogId id, const char* title);

/**
 * Closes a progress dialog. Its cancel function isn't called.
 * @param[in] id the dialog
 * @warning Only uses the LVGL lock, so it can be called from LVGL event callbacks.
 */
void window_manager_progress_dialog_close(WindowProgressDialogId id);

/**
 * Closes the dialog that is shown, as if it was dismissed. Does nothing when no dialog is shown.
 * @warning Only uses the LVGL lock, so it can be called from LVGL event callbacks.
 */
void window_manager_dialog_dismiss(void);

#ifdef __cplusplus
}
#endif
