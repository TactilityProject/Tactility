#define L10N_APP "notes"
#include <Tactility/i18n/AppDomain.h>
#include <Tactility/app/notes/Notes.h>


#include <Tactility/app/dialog/Dialog.h>
#include <Tactility/file/File.h>

#include <app/event.h>
#include <app/manifest.h>
#include <app/scheduler.h>
#include <app/start.h>

#include <lvgl_window_manager/dialog.h>
#include <lvgl_window_manager/window_manager.h>

#include <lvgl.h>
#include <lvgl/fonts.h>
#include <lvgl/icons/shared.h>
#include <lvgl/lvgl.h>
#include <lvgl/widgets/toolbar.h>
#include <tactility/check.h>
#include <tactility/file_ops.h>
#include <tactility/log.h>

#include <atomic>
#include <vector>

// Included last, as it makes std:: resolve to tt::std
#include <tactility/std/string.hpp>
#include <tactility/std/vector.hpp>

namespace tt::app::notes {

constexpr auto* TAG = "Notes";

extern const ::AppManifest manifest;

namespace {

struct Context {
    uint32_t appInstanceId;
    TaskEventGroup* eventGroup = nullptr;

    // Null while the window has no widgets. Accessed with the LVGL lock held.
    lv_obj_t* uiToolbar = nullptr;
    lv_obj_t* uiNoteText = nullptr;

    // Accessed with the LVGL lock held
    tt::std::string filePath;
    /** The text while the window has no widgets, and new text that the window doesn't show yet */
    tt::std::string text;
    /** Whether the window has to show the text and the title again */
    bool textChanged = false;
    tt::std::string saveBuffer;

    /** Signalled when the menu dialog closed, as its result arrives on the dialog's task */
    uint32_t menuBit = 0;
    int32_t menuResult = WINDOW_DIALOG_DISMISSED;
    /** The actions of the items of the menu that is shown */
    tt::std::vector<int> menuActions;
    /** Set from showing the menu until its result was read, so that no other menu replaces the result or the actions */
    ::std::atomic<bool> menuPending = false;

    /** Signalled when the file dialog closed, with the picked path or an empty one */
    uint32_t fileBit = 0;
    /** Whether the file dialog picks where to save, instead of what to open */
    bool fileSaving = false;
    tt::std::string pickedPath;
    /** Set from showing the file dialog until its result was used, so that the mode and the save buffer stay. Only used by the app task. */
    bool filePending = false;
};


/** The toolbar shows the name of the file, without its directory */
void updateTitle(Context* ctx) {
    const auto name = ctx->filePath.empty() ? ::std::string(tr("Untitled")) : file::getLastPathSegment(ctx->filePath.c_str());
    lvgl_toolbar_set_title(ctx->uiToolbar, name.c_str());
}

/** Requires the LVGL lock */
void setText(Context* ctx, const char* text, const char* path) {
    ctx->filePath = path;
    ctx->text = text;
    ctx->textChanged = true;
}

/** Requires the LVGL lock */
const char* getText(const Context* ctx) {
    return ctx->uiNoteText != nullptr && !ctx->textChanged ? lv_textarea_get_text(ctx->uiNoteText) : ctx->text.c_str();
}

bool openFile(Context* ctx, const ::std::string& path) {
    auto data = file::readString(path);
    if (data != nullptr) {
        lvgl_lock();
        setText(ctx, reinterpret_cast<const char*>(data.get()), path.c_str());
        lvgl_unlock();
        LOG_I(TAG, "Loaded from %s", path.c_str());
    }
    return data != nullptr;
}

bool saveFile(Context* ctx, const ::std::string& path) {
    bool result = false;
    if (file::writeString(path, ctx->saveBuffer.c_str())) {
        LOG_I(TAG, "Saved to %s", path.c_str());
        lvgl_lock();
        ctx->filePath = path.c_str();
        lvgl_unlock();
        result = true;
    }
    return result;
}

void showSaveError(Context* ctx) {
    dialog::alert(ctx->appInstanceId, tr("Error"), tr("The note couldn't be saved."));
}

enum MenuAction { MENU_NEW, MENU_SAVE, MENU_SAVE_AS, MENU_OPEN };

void newFile(Context* ctx) {
    lvgl_lock();
    setText(ctx, "", "");
    ctx->saveBuffer = "";
    lvgl_unlock();
}

void save(Context* ctx) {
    lvgl_lock();
    struct Job {
        const ::std::string path;
        const ::std::string content;
        bool saved;
    } job { ctx->filePath.c_str(), getText(ctx), false };
    lvgl_unlock();
    const error_t error = file_ops_run([](void* context) {
        auto* job = static_cast<Job*>(context);
        job->saved = file::writeString(job->path, job->content);
    }, &job);
    if (error == ERROR_NONE && job.saved) {
        LOG_I(TAG, "Saved to %s", job.path.c_str());
    } else {
        LOG_E(TAG, "Failed to save to %s", job.path.c_str());
        showSaveError(ctx);
    }
}

/** Runs on the dialog's task */
void onFileDialogClosed(const char* const* paths, uint32_t pathCount, void* userData) {
    auto* ctx = static_cast<Context*>(userData);
    ctx->pickedPath = pathCount > 0 ? paths[0] : "";
    task_event_group_signal(ctx->eventGroup, ctx->fileBit);
}

void selectFile(Context* ctx, bool saving) {
    const WindowFileDialogOptions options = {
        .flags = saving ? WINDOW_FILE_DIALOG_NEW_FILE : 0U,
        .path = nullptr,
        .name = nullptr,
        .extensions = nullptr,
        .extension_count = 0,
    };
    ctx->fileSaving = saving;
    ctx->filePending = true;
    if (window_manager_file_dialog(ctx->appInstanceId, &options, onFileDialogClosed, ctx) != ERROR_NONE) {
        ctx->filePending = false;
        LOG_E(TAG, "Failed to show the file dialog");
    }
}

void saveAs(Context* ctx) {
    if (ctx->filePending) {
        return;
    }
    lvgl_lock();
    ctx->saveBuffer = getText(ctx);
    lvgl_unlock();
    selectFile(ctx, true);
}

void open(Context* ctx) {
    if (!ctx->filePending) {
        selectFile(ctx, false);
    }
}

/** Runs on the app task */
void onFileResult(Context* ctx) {
    const ::std::string path = ctx->pickedPath.c_str();
    ctx->filePending = false;
    if (path.empty()) {
        return;
    }
    LOG_I(TAG, "Path: '%s'", path.c_str());
    if (!ctx->fileSaving) {
        if (!openFile(ctx, path)) {
            dialog::alert(ctx->appInstanceId, tr("Error"), tr("The note couldn't be opened."));
        }
    } else if (!saveFile(ctx, path)) {
        LOG_E(TAG, "Failed to save to %s", path.c_str());
        showSaveError(ctx);
    }
}

/** Runs on the dialog's task */
void onMenuClosed(int32_t item, void* userData) {
    auto* ctx = static_cast<Context*>(userData);
    ctx->menuResult = item;
    task_event_group_signal(ctx->eventGroup, ctx->menuBit);
}

/** Runs on the app task */
void onMenuResult(Context* ctx) {
    const int32_t result = ctx->menuResult;
    const bool selected = result >= 0 && static_cast<size_t>(result) < ctx->menuActions.size();
    const int action = selected ? ctx->menuActions[result] : -1;
    ctx->menuPending = false;
    switch (action) {
        case MENU_NEW:
            newFile(ctx);
            break;
        case MENU_SAVE:
            save(ctx);
            break;
        case MENU_SAVE_AS:
            saveAs(ctx);
            break;
        case MENU_OPEN:
            open(ctx);
            break;
        default:
            break;
    }
}

void onOverflowPressed(lv_event_t* e) {
    auto* ctx = static_cast<Context*>(lv_event_get_user_data(e));
    if (ctx->menuPending) {
        return;
    }
    ::std::vector<::std::string> labels;
    ::std::vector<const char*> icons;
    ctx->menuActions.clear();
    auto add = [&](MenuAction action, const char* label, const char* icon) {
        ctx->menuActions.push_back(action);
        labels.emplace_back(label);
        icons.push_back(icon);
    };
    add(MENU_NEW, tr("New"), LVGL_ICON_SHARED_NOTE_ADD);
    // Saving needs a file, which "save as" picks
    if (!ctx->filePath.empty()) {
        add(MENU_SAVE, tr("Save"), LVGL_ICON_SHARED_SAVE);
    }
    add(MENU_SAVE_AS, tr("Save as"), LVGL_ICON_SHARED_SAVE_AS);
    add(MENU_OPEN, tr("Open"), LVGL_ICON_SHARED_FOLDER_OPEN);
    ctx->menuPending = true;
    if (dialog::selection(ctx->appInstanceId, tr("Notes"), labels, icons, onMenuClosed, ctx) != ERROR_NONE) {
        ctx->menuPending = false;
        LOG_E(TAG, "Failed to show the menu");
    }
}

/** Requires the LVGL lock */
void updateWidgets(Context* ctx) {
    updateTitle(ctx);
    if (ctx->textChanged) {
        lv_textarea_set_text(ctx->uiNoteText, ctx->text.c_str());
        ctx->text = {};
        ctx->textChanged = false;
    }
}

/** Keeps the text for when the window is shown again */
void onWindowDeleted(lv_event_t* event) {
    auto* ctx = static_cast<Context*>(lv_event_get_user_data(event));
    ctx->text = lv_textarea_get_text(ctx->uiNoteText);
    ctx->uiToolbar = nullptr;
    ctx->uiNoteText = nullptr;
}

void createWidgets(lv_obj_t* parent, Context* ctx) {
    // A new window has to show the text
    ctx->textChanged = true;
    lv_obj_add_event_cb(parent, onWindowDeleted, LV_EVENT_DELETE, ctx);
    lv_obj_set_scrollable(parent, false);
    lv_obj_set_flex_flow(parent, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(parent, 0, LV_STATE_DEFAULT);

    ctx->uiToolbar = window_manager_toolbar_create(parent, ctx->appInstanceId, "");
    lv_obj_align(ctx->uiToolbar, LV_ALIGN_TOP_MID, 0, 0);
    lv_obj_t* overflow_button = lvgl_toolbar_add_text_button_action(ctx->uiToolbar, LVGL_ICON_SHARED_MORE_VERT, onOverflowPressed, ctx);
    lv_obj_set_style_text_font(overflow_button, lvgl_get_shared_icon_default_font(), LV_STATE_DEFAULT);

    ctx->uiNoteText = lv_textarea_create(parent);
    lv_obj_set_width(ctx->uiNoteText, LV_PCT(100));
    lv_obj_set_flex_grow(ctx->uiNoteText, 1);
    lv_textarea_set_password_mode(ctx->uiNoteText, false);
    lv_textarea_set_placeholder_text(ctx->uiNoteText, tr("Notes..."));

    updateWidgets(ctx);
}

int32_t appMain(int argc, char* argv[]) {
    uint32_t appInstanceId = app_scheduler_current_app_id();

    Context ctx {};
    ctx.appInstanceId = appInstanceId;
    // Without the file name, "Save" can't replace a file that wasn't read with an empty note
    if (argc > 0 && argv[0][0] != '\0') {
        openFile(&ctx, argv[0]);
    }

    TaskEventGroup event_group {};
    task_event_group_construct(&event_group);
    ctx.eventGroup = &event_group;
    check(task_event_group_claim_bit(&event_group, &ctx.menuBit) == ERROR_NONE);
    check(task_event_group_claim_bit(&event_group, &ctx.fileBit) == ERROR_NONE);

    AppEventSubscription sub {};
    check(app_event_subscribe(&sub, &event_group) == ERROR_NONE);

    WindowId window = 0;
    // Without a window the app has no way to close, so it ends
    bool shouldClose = window_manager_open(appInstanceId, &event_group, &window, nullptr) != ERROR_NONE;
    while (!shouldClose) {
        uint32_t flags = 0;
        task_event_group_wait_any(&event_group, &flags, portMAX_DELAY);

        if (flags & ctx.menuBit) {
            onMenuResult(&ctx);
        }
        if (flags & ctx.fileBit) {
            onFileResult(&ctx);
        }

        AppEvent event {};
        while (app_event_poll(&sub, &event) == ERROR_NONE) {
            if (event.type == APP_EVENT_CLOSE) {
                shouldClose = true;
                break;
            }
        }

        WindowContent content {};
        if (!shouldClose && window_manager_begin(window, &content)) {
            if (content.is_new) {
                createWidgets(content.root, &ctx);
            } else {
                updateWidgets(&ctx);
            }
            window_manager_end(window);
        }
    }

    window_manager_close(window);
    check(app_event_unsubscribe(&sub) == ERROR_NONE);
    task_event_group_release_bit(&event_group, ctx.menuBit);
    task_event_group_release_bit(&event_group, ctx.fileBit);
    task_event_group_destruct(&event_group);

    return 0;
}

} // namespace

void start(const ::std::string& filePath) {
    const char* argv[] = { filePath.c_str() };
    uint32_t instanceId = 0;
    AppStartContext context = app_start_context_for_manifest(&manifest);
    app_start_context_set_arguments_ext(&context, 1, argv);
    app_start_with_context(&context, &instanceId);
}

extern const ::AppManifest manifest = {
    .id = "tactility.notes",
    .name = "Notes",
    .category = APP_CATEGORY_USER,
    .location = { APP_LOCATION_MEMORY, reinterpret_cast<void*>(appMain) },
    .flags = 0,
    .stack = {}
};

} // namespace tt::app::notes
