#define L10N_APP "kernelsettings"
#include <Tactility/i18n/AppDomain.h>
#include <Tactility/app/appdetails/AppDetails.h>
#include <Tactility/app/dialog/Dialog.h>

#include <app/event.h>
#include <app/install.h>
#include <app/manager.h>
#include <app/manifest.h>
#include <app/scheduler.h>

#include <lvgl_window_manager/window_manager.h>

#include <tactility/check.h>
#include <tactility/error.h>
#include <tactility/module.h>

#include <lvgl.h>
#include <lvgl/fonts.h>
#include <lvgl/icons/shared.h>
#include <lvgl/lvgl.h>
#include <lvgl/widgets/card.h>
#include <lvgl/widgets/list.h>

#include <atomic>
#include <string>
#include <vector>

namespace tt::app::kernelsettings {

extern const ::AppManifest manifest;

namespace {

enum class Failure { None, LoadFailed, StartFailed, StopFailed };

struct Entry {
    std::string packageId;
    std::string name;
    bool started = false;
    Failure failure = Failure::None;
    error_t error = ERROR_NONE;
};

struct Context {
    uint32_t appInstanceId = 0;
    TaskEventGroup* eventGroup = nullptr;
    uint32_t actionBit = 0;
    // The module that the action dialog is shown for, until its result is handled
    std::atomic<int32_t> selectedIndex { -1 };
    // Set by the action dialog and applied by appMain, because starting and stopping modules can take the LVGL lock
    std::atomic<int32_t> toggleIndex { -1 };
    // Set by the action dialog and applied by appMain, because starting an app does file operations
    std::atomic<int32_t> infoIndex { -1 };

    // Only appMain writes this, together with the rows that refer to it
    std::vector<Entry> entries;

    WindowId window = 0;
    // Only valid while the window is shown
    lv_obj_t* list = nullptr;
};

void collectEntry(const AppModuleInfo* info, void* context) {
    auto* entries = static_cast<std::vector<Entry>*>(context);
    entries->push_back({ info->package_id, info->module->name, module_is_started(info->module) });
}

void collectFailure(const AppModuleFailure* failure, void* context) {
    auto* entries = static_cast<std::vector<Entry>*>(context);
    entries->push_back({ failure->package_id, failure->binary, false, Failure::LoadFailed, failure->error });
}

std::string statusText(const Entry& entry) {
    switch (entry.failure) {
        case Failure::LoadFailed:
            return i18n::format(tr("Failed to load: {}"), { error_to_string(entry.error) });
        case Failure::StartFailed:
            return i18n::format(tr("Failed to start: {}"), { error_to_string(entry.error) });
        case Failure::StopFailed:
            return i18n::format(tr("Failed to stop: {}"), { error_to_string(entry.error) });
        case Failure::None:
            break;
    }
    return entry.started ? tr("Started") : tr("Stopped");
}

// Runs on the dialog's task
void onActionSelected(int32_t actionIndex, void* userData) {
    auto* ctx = static_cast<Context*>(userData);
    const int32_t index = ctx->selectedIndex.exchange(-1);
    if (actionIndex == 0) {
        ctx->toggleIndex = index;
    } else if (actionIndex == 1) {
        ctx->infoIndex = index;
    } else {
        return;
    }
    task_event_group_signal(ctx->eventGroup, ctx->actionBit);
}

void onModulePressed(lv_event_t* event) {
    auto* ctx = static_cast<Context*>(lv_event_get_user_data(event));
    auto* row = static_cast<lv_obj_t*>(lv_event_get_current_target(event));
    const auto index = reinterpret_cast<uintptr_t>(lv_obj_get_user_data(row));
    const auto& entry = ctx->entries[index];

    // The dialog disappears before its result arrives
    if (ctx->selectedIndex >= 0) {
        return;
    }

    // There is no module to start or stop
    if (entry.failure == Failure::LoadFailed) {
        ctx->infoIndex = static_cast<int32_t>(index);
        task_event_group_signal(ctx->eventGroup, ctx->actionBit);
        return;
    }

    const std::vector<std::string> labels { entry.started ? tr("Stop") : tr("Start"), tr("Package info") };
    const std::vector<const char*> icons { entry.started ? LVGL_ICON_SHARED_POWER_SETTINGS_NEW : LVGL_ICON_SHARED_PLAY_ARROW, LVGL_ICON_SHARED_INFO };
    ctx->selectedIndex = static_cast<int32_t>(index);
    if (dialog::selection(ctx->appInstanceId, entry.name, labels, icons, onActionSelected, ctx) != ERROR_NONE) {
        ctx->selectedIndex = -1;
    }
}

void createRow(lv_obj_t* list, Context* ctx, size_t index) {
    const auto& entry = ctx->entries[index];

    auto* row = lvgl_list_add_button(list, nullptr, nullptr);
    lv_obj_set_user_data(row, reinterpret_cast<void*>(index));
    lv_obj_add_event_cb(row, onModulePressed, LV_EVENT_SHORT_CLICKED, ctx);

    auto* text = lv_obj_create(row);
    // Without the theme's styles, the text color of the row applies, which follows its focused and pressed states
    lv_obj_remove_style_all(text);
    lv_obj_set_height(text, LV_SIZE_CONTENT);
    lv_obj_set_flex_grow(text, 1);
    lv_obj_set_flex_flow(text, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_clickable(text, false);
    lv_obj_set_scrollable(text, false);

    auto* nameLabel = lv_label_create(text);
    lv_label_set_text(nameLabel, entry.name.c_str());
    lv_obj_set_width(nameLabel, LV_PCT(100));
    lv_label_set_long_mode(nameLabel, LV_LABEL_LONG_MODE_SCROLL_CIRCULAR);

    auto* statusLabel = lv_label_create(text);
    lv_label_set_text(statusLabel, statusText(entry).c_str());
    lv_obj_set_width(statusLabel, LV_PCT(100));
    lv_obj_set_style_text_font(statusLabel, lvgl_get_text_font(FONT_SIZE_SMALL), LV_STATE_DEFAULT);
    lv_label_set_long_mode(statusLabel, LV_LABEL_LONG_MODE_SCROLL_CIRCULAR);
}

// Must be called while the widgets exist
void populate(Context* ctx) {
    // The rows are replaced, so the keys continue from the row that had the focus
    int32_t focusedIndex = -1;
    bool focusedByKey = false;
    for (uint32_t i = 0; i < lv_obj_get_child_count(ctx->list); i++) {
        auto* row = lv_obj_get_child(ctx->list, static_cast<int32_t>(i));
        if (lv_obj_has_state(row, LV_STATE_FOCUSED)) {
            focusedIndex = static_cast<int32_t>(i);
            focusedByKey = lv_obj_has_state(row, LV_STATE_FOCUS_KEY);
        }
    }

    lv_obj_clean(ctx->list);

    if (ctx->entries.empty()) {
        lvgl_list_add_text(ctx->list, tr("No installed modules"));
    }
    for (size_t i = 0; i < ctx->entries.size(); i++) {
        createRow(ctx->list, ctx, i);
    }
    lvgl_list_hide_last_divider(ctx->list);

    if (focusedIndex >= 0 && static_cast<size_t>(focusedIndex) < ctx->entries.size()) {
        auto* row = lv_obj_get_child(ctx->list, focusedIndex);
        lv_group_focus_obj(row);
        if (focusedByKey) {
            lv_obj_add_state(row, LV_STATE_FOCUS_KEY);
        }
    }
}

void createWidgets(lv_obj_t* parent, Context* ctx) {
    lv_obj_set_flex_flow(parent, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(parent, 0, LV_STATE_DEFAULT);

    window_manager_toolbar_create(parent, ctx->appInstanceId, tr("Kernel"));

    auto* wrapper = lv_obj_create(parent);
    lv_obj_set_style_border_width(wrapper, 0, LV_STATE_DEFAULT);
    lv_obj_set_flex_flow(wrapper, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_width(wrapper, LV_PCT(100));
    lv_obj_set_flex_grow(wrapper, 1);

    auto* title = lv_label_create(wrapper);
    lv_label_set_text(title, tr("Modules"));

    auto* card = lvgl_card_create(wrapper);
    lv_obj_set_size(card, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_style_pad_all(card, 0, LV_STATE_DEFAULT);

    // The card provides the background
    ctx->list = lvgl_list_create(card);
    lv_obj_set_size(ctx->list, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_style_pad_all(ctx->list, 0, LV_STATE_DEFAULT);
    lv_obj_set_style_bg_opa(ctx->list, LV_OPA_TRANSP, LV_STATE_DEFAULT);
    lv_obj_set_style_border_width(ctx->list, 0, LV_STATE_DEFAULT);

    populate(ctx);
}

// Reads the installed modules again and keeps the failures of the entries that are still there
void reload(Context* ctx, const Entry* failedEntry) {
    std::vector<Entry> entries;
    app_module_for_each(collectEntry, &entries);

    for (auto& entry : entries) {
        const Entry* previous = nullptr;
        if (failedEntry != nullptr && failedEntry->packageId == entry.packageId && failedEntry->name == entry.name) {
            previous = failedEntry;
        } else {
            for (const auto& old : ctx->entries) {
                if (old.packageId == entry.packageId && old.name == entry.name) {
                    previous = &old;
                    break;
                }
            }
        }
        if (previous != nullptr && previous->failure != Failure::LoadFailed) {
            entry.failure = previous->failure;
            entry.error = previous->error;
        }
    }
    app_module_for_each_failure(collectFailure, &entries);

    // Without a window no row uses the entries
    WindowContent content {};
    const bool shown = window_manager_begin(ctx->window, &content);
    ctx->entries = std::move(entries);
    if (shown) {
        if (content.is_new) {
            createWidgets(content.root, ctx);
        } else {
            populate(ctx);
        }
        window_manager_end(ctx->window);
    }
}

void toggle(Context* ctx, int32_t index) {
    if (index < 0 || static_cast<size_t>(index) >= ctx->entries.size()) {
        return;
    }

    Entry result = ctx->entries[index];

    // The loader does the lookup and the start or stop under its lock, because an uninstall unloads the module's binary
    const bool start = !result.started;
    result.error = app_module_set_started(result.packageId.c_str(), result.name.c_str(), start);
    if (result.error == ERROR_NOT_FOUND) {
        // The package was uninstalled in the meantime
        reload(ctx, nullptr);
        return;
    }

    if (result.error == ERROR_NONE) {
        result.failure = Failure::None;
    } else {
        result.failure = start ? Failure::StartFailed : Failure::StopFailed;
    }

    reload(ctx, &result);
}

void showPackage(const Context& ctx, int32_t index) {
    if (index < 0 || static_cast<size_t>(index) >= ctx.entries.size()) {
        return;
    }

    struct Search {
        const std::string& packageId;
        std::string id;
    } search { ctx.entries[index].packageId, {} };
    app_manager_for_each_package([](const AppPackage* package, void* context) {
        auto* search = static_cast<Search*>(context);
        if (search->packageId == package->package.id) {
            search->id = package->app_id_count > 0 ? package->app_ids[0] : package->package.id;
        }
    }, &search);

    if (!search.id.empty()) {
        appdetails::start(search.id);
    }
}

int32_t appMain(int argc, char* argv[]) {
    Context ctx {};
    ctx.appInstanceId = app_scheduler_current_app_id();

    TaskEventGroup event_group {};
    task_event_group_construct(&event_group);
    ctx.eventGroup = &event_group;
    check(task_event_group_claim_bit(&event_group, &ctx.actionBit) == ERROR_NONE);

    AppEventSubscription sub {};
    check(app_event_subscribe(&sub, &event_group) == ERROR_NONE);

    app_module_for_each(collectEntry, &ctx.entries);
    app_module_for_each_failure(collectFailure, &ctx.entries);

    // Without a window the app has no way to close, so it ends
    bool shouldClose = window_manager_open(ctx.appInstanceId, &event_group, &ctx.window, nullptr) != ERROR_NONE;
    bool built = false;
    while (!shouldClose) {
        task_event_group_wait_any(&event_group, nullptr, portMAX_DELAY);

        toggle(&ctx, ctx.toggleIndex.exchange(-1));
        showPackage(ctx, ctx.infoIndex.exchange(-1));

        AppEvent event {};
        while (app_event_poll(&sub, &event) == ERROR_NONE) {
            if (event.type == APP_EVENT_CLOSE) {
                shouldClose = true;
                break;
            }
        }

        bool resurfaced = false;
        WindowContent content {};
        if (!shouldClose && window_manager_begin(ctx.window, &content)) {
            if (content.is_new) {
                createWidgets(content.root, &ctx);
                resurfaced = built;
                built = true;
            }
            window_manager_end(ctx.window);
        }
        if (resurfaced) {
            // A package can be uninstalled while the window is covered
            reload(&ctx, nullptr);
        }
    }

    window_manager_close(ctx.window);
    check(app_event_unsubscribe(&sub) == ERROR_NONE);
    task_event_group_release_bit(&event_group, ctx.actionBit);
    task_event_group_destruct(&event_group);

    return 0;
}

} // namespace

extern const ::AppManifest manifest = {
    .id = "tactility.kernelsettings",
    .name = "Kernel",
    .category = APP_CATEGORY_SETTINGS,
    .location = { APP_LOCATION_MEMORY, reinterpret_cast<void*>(appMain) },
    .flags = APP_MANIFEST_FLAG_SINGLE_INSTANCE,
    .stack = {}
};

} // namespace
