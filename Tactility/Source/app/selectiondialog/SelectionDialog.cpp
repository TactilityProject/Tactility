#define L10N_APP "selectiondialog"
#include <Tactility/i18n/AppDomain.h>
#include <Tactility/app/selectiondialog/SelectionDialog.h>

#include <app/event.h>
#include <app/manager.h>
#include <app/manifest.h>
#include <app/scheduler.h>
#include <app/start.h>

#include <lvgl_window_manager/window_manager.h>

#include <tactility/check.h>
#include <tactility/log.h>
#include <tactility/memory.h>

#include <lvgl.h>
#include <lvgl/widgets/card.h>
#include <lvgl/widgets/list.h>

namespace tt::app::selectiondialog {

constexpr auto* TAG = "SelectionDialog";
constexpr auto* DEFAULT_TITLE = tr_noop("Select...");

extern const ::AppManifest manifest;

namespace {

struct Context {
    uint32_t appInstanceId;
    // The arguments of appMain()
    int argc = 0;
    char** argv = nullptr;
    // The eventual appMain() return value - see AlertDialog.cpp's Context::result for why this
    // is a plain (non-atomic) field safely shared between the LVGL thread (writer, before
    // emitting APP_EVENT_CLOSE) and this dialog's own thread (reader, after waking from it).
    int32_t result = -2; // Cancelled - safety-net default if closed without selecting an item
};

struct ItemContext {
    Context* ctx;
    int32_t index;
};

void onItemDeleted(lv_event_t* e) {
    delete static_cast<ItemContext*>(lv_event_get_user_data(e));
}

void onItemSelected(lv_event_t* e) {
    auto* itemCtx = static_cast<ItemContext*>(lv_event_get_user_data(e));
    LOG_I(TAG, "Selected item at index %d", (int)itemCtx->index);
    itemCtx->ctx->result = itemCtx->index;
    app_event_emit_close(itemCtx->ctx->appInstanceId);
}

void createChoiceItem(Context* ctx, lv_obj_t* list, const std::string& title, int32_t index) {
    lv_obj_t* btn = lvgl_list_add_button(list, nullptr, title.c_str());
    auto* itemCtx = new ItemContext { ctx, index };
    lv_obj_add_event_cb(btn, onItemSelected, LV_EVENT_SHORT_CLICKED, itemCtx);
    lv_obj_add_event_cb(btn, onItemDeleted, LV_EVENT_DELETE, itemCtx);
}

// Closes the dialog immediately with a fixed result, without ever showing a choice list -
// mirrors the original's 0-items (error) and 1-item (auto-select) shortcuts.
void closeWithResult(Context* ctx, int32_t result) {
    ctx->result = result;
    app_event_emit_close(ctx->appInstanceId);
}

void createWidgets(lv_obj_t* parent, Context* ctx) {
    // argv layout: [0]=title, [1..argc)=items.
    int argc = ctx->argc;
    char** argv = ctx->argv;
    int itemCount = argc - 1;

    lv_obj_set_flex_flow(parent, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(parent, 0, LV_STATE_DEFAULT);

    const char* title = (argv[0][0] != '\0') ? argv[0] : tr(DEFAULT_TITLE);
    window_manager_toolbar_create(parent, ctx->appInstanceId, title);

    // Scrolls the card when the items don't fit
    auto* wrapper = lv_obj_create(parent);
    lv_obj_set_width(wrapper, LV_PCT(100));
    lv_obj_set_flex_grow(wrapper, 1);
    lv_obj_set_style_border_width(wrapper, 0, LV_STATE_DEFAULT);
    lv_obj_set_style_bg_opa(wrapper, LV_OPA_TRANSP, LV_STATE_DEFAULT);

    auto* card = lvgl_card_create(wrapper);
    lv_obj_set_size(card, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_style_pad_all(card, 0, LV_STATE_DEFAULT);

    // The card provides the background
    auto* list = lvgl_list_create(card);
    lv_obj_set_size(list, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_style_bg_opa(list, LV_OPA_TRANSP, LV_STATE_DEFAULT);
    lv_obj_set_style_border_width(list, 0, LV_STATE_DEFAULT);

    if (itemCount <= 0 || argv[1][0] == '\0') {
        LOG_E(TAG, "No items provided");
        closeWithResult(ctx, -1);
    } else if (itemCount == 1) {
        LOG_W(TAG, "Auto-selecting single item");
        closeWithResult(ctx, 0);
    } else {
        for (int32_t index = 0; index < itemCount; index++) {
            createChoiceItem(ctx, list, argv[1 + index], index);
        }
        lvgl_list_hide_last_divider(list);
    }
}

int32_t appMain(int argc, char* argv[]) {
    LOG_W(TAG, "This app is deprecated and will be removed: use window_manager_selection_dialog()");
    if (argc < 1) {
        LOG_E(TAG, "The title is missing");
        return -1;
    }
    AppInstanceId appInstanceId = app_scheduler_current_app_id();
    Context ctx { appInstanceId };
    ctx.argc = argc;
    ctx.argv = argv;

    TaskEventGroup event_group {};
    task_event_group_construct(&event_group);

    AppEventSubscription sub {};
    check(app_event_subscribe(&sub, &event_group) == ERROR_NONE);

    WindowId window = 0;
    // Without a window the app has no way to close, so it ends
    bool shouldClose = window_manager_open(appInstanceId, &event_group, &window, nullptr) != ERROR_NONE;
    while (!shouldClose) {
        task_event_group_wait_any(&event_group, nullptr, portMAX_DELAY);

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
            }
            window_manager_end(window);
        }
    }

    window_manager_close(window);
    check(app_event_unsubscribe(&sub) == ERROR_NONE);
    task_event_group_destruct(&event_group);

    return ctx.result;
}

} // namespace

namespace {

// Builds argv = [title, items...] for app_start_with_context().
std::vector<const char*> buildArgv(const std::string& title, const std::vector<std::string>& items) {
    std::vector<const char*> argv { title.c_str() };
    for (const auto& item: items) {
        argv.push_back(item.c_str());
    }
    return argv;
}

} // namespace

AppInstanceId start(AppInstanceId callerAppInstanceId, const std::string& title, const std::vector<std::string>& items) {
    auto argv = buildArgv(title, items);
    AppInstanceId instanceId = 0;
    AppStartContext context = app_start_context_for_manifest(&manifest);
    app_start_context_set_arguments_ext(&context, static_cast<int>(argv.size()), argv.data());
    app_start_context_set_parent(&context, callerAppInstanceId);
    app_start_with_context(&context, &instanceId);
    return instanceId;
}

extern const AppManifest manifest = {
    .id = "tactility.selectiondialog",
    .name = "Selection Dialog",
    .category = APP_CATEGORY_SYSTEM,
    .location = { APP_LOCATION_MEMORY, reinterpret_cast<void*>(appMain) },
    .flags = APP_MANIFEST_FLAG_HIDDEN,
    .stack = { .depth =  6144, .desired_memory_capability = MEMORY_CAPABILITY_EXTERNAL },
};

}

