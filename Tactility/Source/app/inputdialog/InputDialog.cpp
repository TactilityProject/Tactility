#include <Tactility/app/inputdialog/InputDialog.h>

#include <app/event.h>
#include <app/manager.h>
#include <app/manifest.h>
#include <app/scheduler.h>
#include <app/start.h>
#include <app/stream.h>

#include <lvgl_window_manager/window_manager.h>


#include <tactility/check.h>
#include <tactility/error.h>
#include <tactility/log.h>
#include <tactility/memory.h>

#include <lvgl.h>

#include <localisation/tr.h>

#include <unistd.h>

namespace tt::app::inputdialog {

constexpr auto* TAG = "InputDialog";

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
    int32_t resultCode = 1; // Cancelled - safety-net default if closed without pressing a button
    std::string resultText = {};
    /** Set by the first button or key that finishes the dialog, so later ones can't change the result */
    bool finished = false;
};

struct ButtonContext {
    Context* ctx;
    /** Non-null for OK (read at press time), NULL for Cancel. */
    lv_obj_t* textarea;
};

void onButtonDeleted(lv_event_t* e) {
    delete static_cast<ButtonContext*>(lv_event_get_user_data(e));
}

void confirm(Context* ctx, lv_obj_t* textarea) {
    if (ctx->finished) {
        return;
    }
    ctx->finished = true;
    LOG_I(TAG, "OK pressed");
    ctx->resultText = lv_textarea_get_text(textarea);
    ctx->resultCode = 0;
    app_event_emit_close(ctx->appInstanceId);
}

/** The Enter key in the text field acts as the first button */
void onTextareaReady(lv_event_t* e) {
    confirm(static_cast<Context*>(lv_event_get_user_data(e)), lv_event_get_target_obj(e));
}

void onButtonPressed(lv_event_t* e) {
    auto* btnCtx = static_cast<ButtonContext*>(lv_event_get_user_data(e));
    if (btnCtx->textarea != nullptr) {
        confirm(btnCtx->ctx, btnCtx->textarea);
    } else {
        if (btnCtx->ctx->finished) {
            return;
        }
        btnCtx->ctx->finished = true;
        LOG_I(TAG, "Cancel pressed");
        btnCtx->ctx->resultCode = 1;
        app_event_emit_close(btnCtx->ctx->appInstanceId);
    }
}

void createButton(Context* ctx, lv_obj_t* parent, const std::string& text, lv_obj_t* textarea) {
    lv_obj_t* button = lv_button_create(parent);
    lv_obj_t* button_label = lv_label_create(button);
    lv_obj_align(button_label, LV_ALIGN_CENTER, 0, 0);
    lv_label_set_text(button_label, text.c_str());
    auto* btnCtx = new ButtonContext { ctx, textarea };
    lv_obj_add_event_cb(button, onButtonPressed, LV_EVENT_SHORT_CLICKED, btnCtx);
    lv_obj_add_event_cb(button, onButtonDeleted, LV_EVENT_DELETE, btnCtx);
}

void createWidgets(lv_obj_t* parent, Context* ctx) {
    // argv layout: [0]=title, [1]=message, [2]=prefilled.
    char** argv = ctx->argv;

    auto* toolbar = window_manager_toolbar_create(parent, ctx->appInstanceId, argv[0]);
    lv_obj_align(toolbar, LV_ALIGN_TOP_MID, 0, 0);

    auto* message_label = lv_label_create(parent);
    lv_obj_align(message_label, LV_ALIGN_CENTER, 0, -20);
    lv_obj_set_width(message_label, LV_PCT(80));
    lv_label_set_text(message_label, argv[1]);
    lv_label_set_long_mode(message_label, LV_LABEL_LONG_WRAP);

    auto* textarea = lv_textarea_create(parent);
    // Ensures showing selection state for keyboard/encoder devices
    lv_obj_set_style_margin_hor(textarea, 4, LV_STATE_DEFAULT);
    lv_obj_set_width(textarea, LV_PCT(80));
    lv_obj_align_to(textarea, message_label, LV_ALIGN_OUT_BOTTOM_MID, 0, 4);
    lv_textarea_set_one_line(textarea, true);
    lv_obj_add_event_cb(textarea, onTextareaReady, LV_EVENT_READY, ctx);
    if (argv[2][0] != '\0') {
        lv_textarea_set_text(textarea, argv[2]);
    }

    auto* button_wrapper = lv_obj_create(parent);
    lv_obj_set_flex_flow(button_wrapper, LV_FLEX_FLOW_ROW);
    lv_obj_set_size(button_wrapper, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_style_pad_all(button_wrapper, 0, 0);
    lv_obj_set_flex_align(button_wrapper, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_border_width(button_wrapper, 0, 0);
    lv_obj_align(button_wrapper, LV_ALIGN_BOTTOM_MID, 0, -4);
    // Ensures showing selection state for keyboard/encoder devices
    lv_obj_set_style_pad_column(button_wrapper, 12, LV_STATE_DEFAULT);
    lv_obj_set_style_pad_ver(button_wrapper, 6, LV_STATE_DEFAULT);

    createButton(ctx, button_wrapper, tr("OK"), textarea);
    createButton(ctx, button_wrapper, tr("Cancel"), nullptr);

    lv_group_focus_obj(textarea);
}

int32_t appMain(int argc, char* argv[]) {
    LOG_W(TAG, "This app is deprecated and will be removed: use window_manager_input_dialog()");
    if (argc < 3) {
        LOG_E(TAG, "The title, message and text are missing");
        return -1;
    }
    uint32_t appInstanceId = app_scheduler_current_app_id();
    Context ctx { .appInstanceId = appInstanceId };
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

    if (ctx.resultCode == 0) {
        // The caller captures this via an AppStream bound to our stdout (see start()); see
        // Modules/app-posix-module/source/stdio_wrap.cpp for how printf() itself gets routed there on POSIX.
        printf("%s", ctx.resultText.c_str());
    }
    return ctx.resultCode;
}

} // namespace

uint32_t start(uint32_t callerAppInstanceId, const std::string& title, const std::string& message, const std::string& prefilled, AppStream& stream, void* buffer, size_t bufferCapacity, TaskEventGroup* eventGroup) {
    const char* argv[] = { title.c_str(), message.c_str(), prefilled.c_str() };
    AppStreamBinding binding = {
        .producer_fd = STDOUT_FILENO,
        .stream = &stream,
        .buffer = buffer,
        .buffer_capacity = bufferCapacity,
        .event_group = eventGroup,
        .window_size = {},
        .alias_fd = -1,
    };
    uint32_t instanceId = 0;
    AppStartContext context = app_start_context_for_manifest(&manifest);
    app_start_context_set_arguments_ext(&context, 3, argv);
    app_start_context_set_streams(&context, &binding, 1);
    app_start_context_set_parent(&context, callerAppInstanceId);
    app_start_with_context(&context, &instanceId);
    return instanceId;
}

extern const ::AppManifest manifest = {
    .id = "tactility.inputdialog",
    .name = "Input Dialog",
    .category = APP_CATEGORY_SYSTEM,
    .location = { .type = APP_LOCATION_MEMORY, .location = reinterpret_cast<void*>(appMain) },
    .flags = APP_MANIFEST_FLAG_HIDDEN,
    .stack = { .depth =  6144, .desired_memory_capability = MEMORY_CAPABILITY_EXTERNAL },
};

}
